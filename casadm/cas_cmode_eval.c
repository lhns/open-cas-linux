/*
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cas_cmode_eval.h"

/* Possible (match, stop) outcomes of a rule, as a bit set */
#define OUT(yes, stop) (1u << ((yes) * 2 + (stop)))

enum tri { T_NO, T_YES, T_EITHER };

/* [op:]N against @val, as _cas_cls_numeric_ctr() and _cas_cls_numeric_test_u()
 * do it; anything malformed can go either way */
static enum tri numeric_cond(const char *operand, uint64_t val)
{
	const char *num = operand;
	char op[3] = "eq";
	char *end;
	uint64_t v;

	if (!operand || !*operand)
		return T_EITHER;
	if (strchr(operand, ':')) {
		if (strlen(operand) < 3 || operand[2] != ':')
			return T_EITHER;
		memcpy(op, operand, 2);
		op[2] = '\0';
		num = operand + 3;
	}
	if (*num < '0' || *num > '9')
		return T_EITHER;
	errno = 0;
	v = strtoull(num, &end, 10);
	if (errno || *end)
		return T_EITHER;

	if (!strcmp(op, "eq"))
		return val == v ? T_YES : T_NO;
	if (!strcmp(op, "ne"))
		return val != v ? T_YES : T_NO;
	if (!strcmp(op, "lt"))
		return val < v ? T_YES : T_NO;
	if (!strcmp(op, "gt"))
		return val > v ? T_YES : T_NO;
	if (!strcmp(op, "le"))
		return val <= v ? T_YES : T_NO;
	if (!strcmp(op, "ge"))
		return val >= v ? T_YES : T_NO;
	return T_EITHER;
}

/* Mirror of cas_cls_process_rule() for I/O to core @core whose class so far
 * is @part: conditions combine left to right with no precedence, an '&'
 * while the result is false ends the rule, and "done" (yes + stop) ends it
 * when reached. Tracks every outcome the per-I/O conditions allow. */
static unsigned rule_outcomes(const char *rule, uint64_t core, unsigned part)
{
	char *buf = strdup(rule), *p = buf;
	unsigned live = OUT(0, 0), fin = 0;	/* running / finished states */
	char lop = '|';

	if (!buf)
		return OUT(0, 0) | OUT(0, 1) | OUT(1, 0) | OUT(1, 1);

	while (*p && live) {
		char *tok = p, *operand = NULL, *q = strpbrk(p, ":&|");
		char next = 0;
		enum tri t = T_EITHER;
		unsigned nlive = 0;
		bool is_done;

		if (q && *q == ':') {
			*q = '\0';
			operand = q + 1;
			q = strpbrk(operand, "&|");
		}
		if (q) {
			next = *q;
			*q = '\0';
			if (!q[1]) {	/* kernel rejects a trailing operator */
				fin |= OUT(0, 0) | OUT(0, 1) | OUT(1, 0) |
				       OUT(1, 1);
				live = 0;
				break;
			}
		}

		is_done = !strcmp(tok, "done");
		if (!strcmp(tok, "core_id"))
			t = numeric_cond(operand, core);
		else if (!strcmp(tok, "io_class"))
			t = numeric_cond(operand, part);

		for (unsigned y = 0; y < 2; y++) {
			if (!(live & OUT(y, 0)))
				continue;
			if (lop == '&' && !y) {
				fin |= OUT(0, 0);
				continue;
			}
			if (is_done) {
				fin |= OUT(1, 1);	/* done: yes + stop */
				continue;
			}
			for (unsigned r = 0; r < 2; r++) {
				if ((r && t == T_NO) || (!r && t == T_YES))
					continue;
				nlive |= OUT(lop == '&' ? (r && y) : (r || y), 0);
			}
		}
		live = nlive;
		lop = next;
		p = q ? q + 1 : p + strlen(p);
	}

	free(buf);
	return fin | live;
}

int cmode_class_mode(int override, uint32_t max_size, int pt_mode)
{
	return max_size ? override : pt_mode;
}

unsigned cmode_possible(const struct cmode_class *cls, size_t n,
			uint64_t core_id, int cache_wide)
{
	/* possible winners so far: index into cls[], or n = unclassified */
	bool run[n + 1], done[n + 1];
	int unclassified = -1;	/* override of class 0 */
	unsigned modes = 0;
	size_t w, k;

	memset(run, 0, sizeof(run));
	memset(done, 0, sizeof(done));
	run[n] = true;

	for (k = 0; k < n; k++) {
		bool nrun[n + 1];

		if (!cls[k].id) {
			unclassified = cls[k].mode;
			continue;
		}
		if (!cls[k].rule || !*cls[k].rule)
			continue;	/* no rule object in the kernel */
		memset(nrun, 0, sizeof(nrun));
		for (w = 0; w <= n; w++) {
			unsigned out;

			if (!run[w])
				continue;
			out = rule_outcomes(cls[k].rule, core_id,
					    w < n ? cls[w].id : 0);
			if (out & OUT(0, 0))
				nrun[w] = true;
			if (out & OUT(0, 1))
				done[w] = true;
			if (out & OUT(1, 0))
				nrun[k] = true;
			if (out & OUT(1, 1))
				done[k] = true;
		}
		memcpy(run, nrun, sizeof(run));
	}

	for (w = 0; w <= n; w++) {
		int mode;

		if (!run[w] && !done[w])
			continue;
		mode = w < n ? cls[w].mode : unclassified;
		if (mode < 0)
			mode = cache_wide;
		if (mode >= 0 && mode < 32)
			modes |= 1u << mode;
	}
	return modes;
}

void cmode_format(unsigned modes, const char *(*name)(uint8_t mode),
		  char *buf, size_t size)
{
	size_t len = 0;

	if (size)
		buf[0] = '\0';
	for (unsigned m = 0; m < 32 && len < size; m++)
		if (modes & (1u << m))
			len += snprintf(buf + len, size - len, "%s%s",
					len ? "/" : "", name(m));
}
