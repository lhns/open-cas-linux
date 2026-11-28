#
# SPDX-License-Identifier: BSD-3-Clause
#

# Unit test of the casadm per-core cache mode evaluator: "make" builds and runs it.

CASADM := ../../../casadm

test: cmode_eval_test
	./cmode_eval_test

cmode_eval_test: cmode_eval_test.c $(CASADM)/cas_cmode_eval.c $(CASADM)/cas_cmode_eval.h
	$(CC) -Wall -Werror -I$(CASADM) -o $@ cmode_eval_test.c $(CASADM)/cas_cmode_eval.c

clean:
	rm -f cmode_eval_test

.PHONY: test clean
