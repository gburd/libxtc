/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * docs/_includes/snippets/28_par_sum.c -- a data-parallel fork-join
 * dispatch.
 *
 * Squaring a million elements over four workers: each worker keeps its
 * partial in a slot indexed by its own worker number, which needs no
 * lock because two calls with one worker index never overlap.  The
 * snippet checks the total against the closed form.
 *
 * Compiled AND run by test/docs/test_doc_snippets.sh (a release gate): it
 * must exit 0.
 */

/* !region full */
#include <stdio.h>

#include "xtc.h"
#include "xtc_par.h"

#define N       1000000
#define WORKERS 4

struct job {
	const int32_t *in;
	int64_t        partial[WORKERS]; /* one slot per worker: no lock */
};

/* Runs items [start, end) as `worker`.  One call per chunk; two calls
 * with the same worker index never overlap. */
static void
square_and_sum(void *arg, int worker, int start, int end)
{
	struct job *j = arg;
	int         i;

	for (i = start; i < end; i++)
		j->partial[worker] += (int64_t)j->in[i] * j->in[i];
}

int
main(void)
{
	static int32_t      in[N];
	static struct job   j;
	xtc_par_opts_t      po = XTC_PAR_OPTS_INIT;
	xtc_par_t          *pool;
	int64_t             total = 0;
	int                 i;

	for (i = 0; i < N; i++)
		in[i] = i % 1000;
	j.in = in;

	/* n_workers counts the caller, so this starts three threads. */
	po.n_workers = WORKERS;
	po.name = "sum";
	if (xtc_par_create(&po, &pool) != XTC_OK)
		return 1;

	/* chunk 0 picks n / (n_workers * chunks_per_worker).  The caller
	 * works as worker 0 and blocks here until every item has run. */
	if (xtc_par_run(pool, square_and_sum, &j, N, 0) != XTC_OK)
		return 1;

	for (i = 0; i < WORKERS; i++)
		total += j.partial[i];
	printf("sum of squares: %lld\n", (long long)total);
	xtc_par_destroy(pool);
	/* !endregion full */

	/* 1000 repeats of 0^2 + ... + 999^2 = 1000 * 332833500. */
	return total == 332833500000LL ? 0 : 1;
}
