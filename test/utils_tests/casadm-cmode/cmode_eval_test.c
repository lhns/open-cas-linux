/*
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Unit test for casadm/cas_cmode_eval.c ("make" in this directory).
 */
#include <stdio.h>
#include <string.h>
#include "cas_cmode_eval.h"

/* ocf_cache_mode_t values, so the order of the names is the real one */
enum { WT, WB, WA, PT, WI, WO, NONE = -1 };
#define CW PT	/* cache-wide mode used by all cases */

static const char *name(uint8_t mode)
{
	static const char *const names[] = { "wt", "wb", "wa", "pt", "wi", "wo" };

	return mode < sizeof(names) / sizeof(names[0]) ? names[mode] : "?";
}

struct tcase {
	const char *what;
	struct cmode_class cls[16];
	size_t n;
	uint64_t core;
	const char *want;
};

#define C0(m) { 0, "unclassified", m }
#define N(a) (sizeof(a) / sizeof((a)[0]))

/* utils/ioclass-config.csv with override @m on the metadata class */
#define DEFAULT_CONFIG(m) { C0(NONE), {1, "metadata&done", m}, \
	{11, "file_size:le:4096&done", NONE}, {12, "file_size:le:16384&done", NONE}, \
	{13, "file_size:le:65536&done", NONE}, {14, "file_size:le:262144&done", NONE}, \
	{15, "file_size:le:1048576&done", NONE}, {16, "file_size:le:4194304&done", NONE}, \
	{17, "file_size:le:16777216&done", NONE}, {18, "file_size:le:67108864&done", NONE}, \
	{19, "file_size:le:268435456&done", NONE}, {20, "file_size:le:1073741824&done", NONE}, \
	{21, "file_size:gt:1073741824&done", NONE}, {22, "direct&done", NONE} }, 14

static const struct tcase cases[] = {
	/* production style: several "cN|cM&done" classes plus class 0 */
	{ "prod: core 2 in class 1", { C0(WT), {1, "core_id:eq:2|core_id:eq:6&done", WB},
	  {2, "core_id:eq:3|core_id:eq:7&done", PT} }, 3, 2, "wb" },
	{ "prod: core 6 in class 1", { C0(WT), {1, "core_id:eq:2|core_id:eq:6&done", WB},
	  {2, "core_id:eq:3|core_id:eq:7&done", PT} }, 3, 6, "wb" },
	{ "prod: core 7 in class 2", { C0(WT), {1, "core_id:eq:2|core_id:eq:6&done", WB},
	  {2, "core_id:eq:3|core_id:eq:7&done", PT} }, 3, 7, "pt" },
	{ "prod: core 9 unclassified -> class 0", { C0(WT), {1, "core_id:eq:2|core_id:eq:6&done", WB},
	  {2, "core_id:eq:3|core_id:eq:7&done", PT} }, 3, 9, "wt" },
	{ "prod: no class 0 override -> cache-wide", { C0(NONE), {1, "core_id:eq:2|core_id:eq:6&done", WB} },
	  2, 9, "pt" },
	{ "no class 0 at all -> cache-wide", { {1, "core_id:eq:1&done", WB} }, 1, 2, "pt" },
	/* later match wins when there is no done */
	{ "later match without done wins", { C0(NONE), {1, "core_id:eq:2", WB},
	  {2, "core_id:eq:2", WT} }, 3, 2, "wt" },
	{ "done stops before later match", { C0(NONE), {1, "core_id:eq:2&done", WB},
	  {2, "core_id:eq:2", WT} }, 3, 2, "wb" },
	/* core id above 65535 must not alias */
	{ "core 65538 does not alias 2", { C0(NONE), {1, "core_id:eq:65538&done", WB} },
	  2, 2, "pt" },
	/* left to right, no precedence: (c2 & done) | c6 */
	{ "c2&done|c6: core 2 stops", { C0(NONE), {1, "core_id:eq:2&done|core_id:eq:6", WB},
	  {2, "core_id:eq:2", WT} }, 3, 2, "wb" },
	{ "c2&done|c6: core 6 not matched", { C0(NONE), {1, "core_id:eq:2&done|core_id:eq:6", WB} },
	  2, 6, "pt" },
	/* a class without override still captures the I/O */
	{ "override-less class captures core", { C0(WT), {1, "core_id:eq:4&done", NONE} },
	  2, 4, "pt" },
	{ "override-less class captures, later class loses", { C0(NONE), {1, "core_id:eq:4&done", NONE},
	  {2, "core_id:eq:4", WB} }, 3, 4, "pt" },
	/* other numeric operators */
	{ "core_id:lt:3", { C0(NONE), {1, "core_id:lt:3&done", WB} }, 2, 2, "wb" },
	{ "core_id:ge:3", { C0(NONE), {1, "core_id:ge:3&done", WB} }, 2, 2, "pt" },
	{ "core_id:5 plain number is eq", { C0(NONE), {1, "core_id:5&done", WB} }, 2, 5, "wb" },

	/* per-I/O conditions (metadata, direct, extension, ...): every class
	 * that can win contributes its mode */
	{ "metadata&done before the core class (nix VM test)", { C0(NONE), {1, "metadata&done", WB},
	  {10, "core_id:eq:1&done", WT} }, 3, 1, "wt/wb" },
	{ "metadata&done: other core falls to cache-wide", { C0(NONE), {1, "metadata&done", WB},
	  {10, "core_id:eq:1&done", WT} }, 3, 2, "wb/pt" },
	{ "metadata&done: other core falls to class 0", { C0(WT), {1, "metadata&done", WB},
	  {10, "core_id:eq:1&done", WA} }, 3, 2, "wt/wb" },
	{ "two possible classes with the same mode give one mode", { C0(NONE), {1, "metadata&done", WB},
	  {10, "core_id:eq:1&done", WB} }, 3, 1, "wb" },
	{ "metadata class without override contributes cache-wide", { C0(NONE), {1, "metadata&done", NONE},
	  {2, "core_id:eq:1&done", WB} }, 3, 1, "wb/pt" },
	{ "class 0 or a per-I/O class", { C0(WT), {1, "core_id:eq:2&done", WB},
	  {2, "metadata", WA} }, 3, 5, "wt/wa" },
	{ "per-I/O class after a stopping class is unreachable", { C0(NONE), {1, "core_id:eq:4&done", WB},
	  {2, "metadata", WT} }, 3, 4, "wb" },
	{ "per-I/O class before a stopping class loses", { C0(NONE), {1, "metadata", WT},
	  {2, "core_id:eq:4&done", WB} }, 3, 4, "wb" },
	{ "per-I/O class before a stopping class, other core", { C0(WT), {1, "metadata", WA},
	  {2, "core_id:eq:4&done", WB} }, 3, 5, "wt/wa" },
	{ "per-I/O class after a core class, other core", { C0(NONE), {1, "core_id:eq:4&done", WB},
	  {2, "extension:tmp", WT} }, 3, 5, "wt/pt" },
	{ "per-I/O conjunct: core_id:eq:4&metadata&done", { C0(WT), {1, "core_id:eq:4&metadata&done", WB} },
	  2, 4, "wt/wb" },
	{ "per-I/O conjunct, other core is certain", { C0(WT), {1, "core_id:eq:4&metadata&done", WB} },
	  2, 5, "wt" },
	{ "per-I/O disjunct with a matching core_id", { C0(WT), {1, "metadata|core_id:eq:4&done", WB} },
	  2, 4, "wb" },
	{ "per-I/O disjunct, other core", { C0(WT), {1, "metadata|core_id:eq:4&done", WB} },
	  2, 5, "wt/wb" },
	{ "direct&done", { C0(WT), {1, "direct&done", WB} }, 2, 1, "wt/wb" },
	/* the kernel refuses to load these two; a condition this code does
	 * not know (say, from a newer module) is followed both ways too */
	{ "unknown condition counts as per-I/O", { C0(WT), {1, "nosuchcond&done", WB} }, 2, 1, "wt/wb" },
	{ "condition with a stray operand counts as per-I/O", { C0(WT), {1, "metadata:x", WB} }, 2, 1, "wt/wb" },
	{ "default ioclass-config.csv, no override", DEFAULT_CONFIG(NONE), 1, "pt" },
	{ "default ioclass-config.csv, metadata wb", DEFAULT_CONFIG(WB), 1, "wb/pt" },

	/* short operand must not be read past its end */
	{ "core_id:: (short operand) is per-I/O", { C0(WT), {1, "core_id::&done", WB} }, 2, 1, "wt/wb" },
	{ "core_id:e (short operand) is per-I/O", { C0(WT), {1, "core_id:e&done", WB} }, 2, 1, "wt/wb" },

	/* io_class tests the class chosen so far */
	{ "io_class:1 refines class 1", { C0(WT), {1, "core_id:eq:2", WB},
	  {2, "io_class:1&done", PT} }, 3, 2, "pt" },
	{ "io_class:1 does not match unclassified I/O", { C0(WT), {1, "core_id:eq:2", WB},
	  {2, "io_class:1&done", PT} }, 3, 3, "wt" },
	{ "io_class:0 matches unclassified I/O", { C0(NONE), {1, "core_id:eq:2&done", WB},
	  {2, "io_class:0&done", WA} }, 3, 3, "wa" },
	{ "io_class:0 is not reached after done", { C0(NONE), {1, "core_id:eq:2&done", WB},
	  {2, "io_class:0&done", WA} }, 3, 2, "wb" },
	{ "io_class after a per-I/O class: class 1 never stays", { C0(WT), {1, "metadata", WB},
	  {2, "io_class:1&done", WA} }, 3, 1, "wt/wa" },

	/* documented limit: per-I/O conditions count as independent, so a
	 * mode no I/O gets can be listed (never the other way round) */
	{ "read/write classes still list class 0", { C0(WT), {1, "io_direction:read&done", WA},
	  {2, "io_direction:write&done", WB} }, 3, 1, "wt/wb/wa" },
	{ "repeated condition lists the shadowed class", { C0(WT), {1, "metadata&done", WB},
	  {2, "metadata&done", WA} }, 3, 1, "wt/wb/wa" },
};

int main(void)
{
	int failed = 0;
	char got[32];

	for (size_t i = 0; i < N(cases); i++) {
		const struct tcase *t = &cases[i];

		cmode_format(cmode_possible(t->cls, t->n, t->core, CW), name,
			     got, sizeof(got));
		if (strcmp(got, t->want)) {
			printf("FAIL %s: got %s, want %s\n", t->what, got, t->want);
			failed++;
		}
	}

	/* names come in ascending mode value, whatever the bit order of use */
	cmode_format(0x3f, name, got, sizeof(got));
	if (strcmp(got, "wt/wb/wa/pt/wi/wo")) {
		printf("FAIL format all modes: got %s\n", got);
		failed++;
	}
	cmode_format(1u << WO | 1u << WT, name, got, 6);	/* room for "wt/wo" */
	if (strcmp(got, "wt/wo")) {
		printf("FAIL format exact fit: got %s\n", got);
		failed++;
	}

	/* allocation 0 passes through, whatever the override */
	if (cmode_class_mode(WB, 0, PT) != PT || cmode_class_mode(NONE, 0, PT) != PT ||
	    cmode_class_mode(WB, 1, PT) != WB || cmode_class_mode(NONE, 100, PT) != NONE) {
		printf("FAIL cmode_class_mode\n");
		failed++;
	}
	{
		const struct cmode_class c[] = { C0(NONE), {1, "core_id:eq:1&done", PT} };

		/* cache-wide mode out of range: no mode, no shift overflow */
		if (cmode_possible(c, 2, 2, 40) || cmode_possible(c, 2, 2, -1)) {
			printf("FAIL out-of-range cache-wide mode\n");
			failed++;
		}
	}

	printf("%zu cases, %d failed\n", N(cases) + 4, failed);
	return failed != 0;
}
