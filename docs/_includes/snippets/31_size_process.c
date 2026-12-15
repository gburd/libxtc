/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * docs/_includes/snippets/31_size_process.c -- sizing a process's
 * threads together: loops, the blocking pool, and a compute pool.
 *
 * The three default to their own sizes, each from the CPU count, so on
 * their own they oversubscribe the host.  This plan gives the loops one
 * CPU per physical core, keeps the blocking pool off those CPUs, and
 * lets a batch compute pool share the loops' cores under SCHED_IDLE, so
 * it uses only time the loops leave.  On a host with one CPU per core
 * (or one core) the blocking pool shares the loops' CPUs; where the
 * platform has no topology (macOS) or no idle policy, the snippet says
 * which part it skipped and the defaults stay.
 *
 * Compiled AND run by test/docs/test_doc_snippets.sh (a release gate): it
 * must exit 0.
 */

/* !region full */
#include <stdio.h>

#include "xtc.h"
#include "xtc_exec.h"
#include "xtc_par.h"
#include "xtc_runtime.h"
#include "xtc_thread.h"

#define MAXCPU 1024

static void
batch_step(void *arg, int worker, int start, int end)
{
	(void)arg;
	(void)worker;
	(void)start;
	(void)end;
}

int
main(void)
{
	static xtc_topology_cpu_t t[MAXCPU];
	static int loop_cpus[MAXCPU], other[MAXCPU];
	xtc_exec_opts_t eo = XTC_EXEC_OPTS_INIT;
	xtc_par_opts_t po = XTC_PAR_OPTS_INIT;
	xtc_exec_t *e;
	xtc_par_t *batch;
	int n, i, cores = 0, rest = 0, rc;

	/* 1. The plan: the first CPU of each core runs a loop; the rest
	 * (the SMT siblings) take the blocking pool. */
	t[0].size = sizeof t[0];
	n = xtc_topology(t, MAXCPU);
	if (n == XTC_E_NOSYS) {
		printf("no topology here: every default kept\n");
		return 0;
	}
	if (n < 1)
		return 1;
	if (n > MAXCPU)
		n = MAXCPU;
	for (i = 0; i < n; i++) {
		if (t[i].core == t[i].cpu || t[i].core < 0)
			loop_cpus[cores++] = t[i].cpu;
		else
			other[rest++] = t[i].cpu;
	}

	/* 2. The blocking pool: off the loop CPUs, before its first use. */
	if (xtc_runtime_set_blocking_cpus(rest > 0 ? other : loop_cpus,
	        rest > 0 ? rest : cores) != XTC_OK)
		return 1;

	/* 3. The loops: one per core, each pinned as it starts. */
	eo.place = XTC_EXEC_PLACE_CORES;
	if (xtc_exec_create(&eo, &e) != XTC_OK ||
	    xtc_exec_n_loops(e) != cores)
		return 1;
	printf("one loop per core\n");

	/* 4. A batch pool on the loops' cores, yielding to them. */
	po.n_workers = cores;
	po.sched = XTC_THREAD_SCHED_IDLE;
	rc = xtc_par_create(&po, &batch);
	if (rc == XTC_E_NOSYS) {
		po.sched = XTC_THREAD_SCHED_NORMAL;   /* no idle policy here */
		rc = xtc_par_create(&po, &batch);
	}
	if (rc != XTC_OK || xtc_par_run(batch, batch_step, NULL, 64, 0) !=
	        XTC_OK)
		return 1;
	printf("batch pool ran\n");
	xtc_par_destroy(batch);
	xtc_exec_destroy(e);
	/* !endregion full */
	return 0;
}
