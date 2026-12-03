/*
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef CAS_CMODE_EVAL_H
#define CAS_CMODE_EVAL_H

#include <stddef.h>
#include <stdint.h>

/* One existing IO class. Arrays are passed in ascending id order. */
struct cmode_class {
	unsigned id;
	const char *rule;	/* class name = classifier rule; class 0 has none */
	int mode;		/* cache-mode override, or -1 for none */
};

/* Mode a class contributes: a class with allocation 0 (@max_size 0) passes
 * all its I/O through (@pt_mode) whatever its @override, else @override. */
int cmode_class_mode(int override, uint32_t max_size, int pt_mode);

/* Cache modes that I/O to core @core_id can get, as a bit set (bit m = mode
 * m; modes are below 32), following the kernel classifier
 * (modules/cas_cache/classifier.c) and OCF: the last matching class wins
 * unless an earlier one hit "done"; its override applies, else @cache_wide.
 * core_id, io_class and done are evaluated. Every other condition depends on
 * the single I/O and is taken as able to match or not, independently of the
 * others, so the set never misses a mode but may hold one that no I/O gets
 * when two such conditions depend on each other. Rules with only core_id,
 * io_class and done give one mode. A mode outside 0..31 (such as a bad
 * @cache_wide) is dropped, so the set can be empty. */
unsigned cmode_possible(const struct cmode_class *cls, size_t n,
			uint64_t core_id, int cache_wide);

/* @modes as text: the names in ascending mode value, '/'-separated. */
void cmode_format(unsigned modes, const char *(*name)(uint8_t mode),
		  char *buf, size_t size);

#endif
