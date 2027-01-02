/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * docs/_includes/snippets/34_fault_restart.c -- a supervised worker that
 * dereferences a bad pointer, dies alone, and is restarted.
 *
 * The call that makes it so is xtc_fault_guard_install: without it the
 * same fault ends the whole process, supervisor included.
 *
 * Compiled AND run by test/docs/test_doc_snippets.sh (a release gate):
 * it must exit 0.
 */

/* !region full */
#include <stdio.h>

#include "xtc.h"
#include "xtc_app.h"
#include "xtc_orc.h"
#include "xtc_proc.h"

static xtc_app_t *app;
static int        runs;

static void
worker(void *arg)
{
	(void)arg;
	/* On the thread that runs this worker's loop, before anything can
	 * fault.  A second call on a thread is harmless.  This is enough
	 * because the worker stays on its loop; one with .migratable set
	 * may not, and then every loop thread should make the call. */
	if (xtc_fault_guard_install() != XTC_OK)
		return;

	if (++runs == 1) {
		volatile uintptr_t bad = 0x10;
		*(volatile int *)bad = 1;            /* the bug */
	}
	printf("worker: run %d is fine\n", runs);
	xtc_app_stop(app);
}

static void
on_down(xtc_supervisor_t *sup, const xtc_child_spec_t *child,
    const xtc_down_info_t *info, void *user)
{
	(void)sup;
	(void)user;
	if (info->kind == XTC_DOWN_KIND_SIGNAL)
		printf("%s: killed by a fault\n", child->name);
}

int
main(void)
{
	xtc_app_opts_t   o = XTC_APP_OPTS_INIT;
	xtc_sup_opts_t   s = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t kid = XTC_CHILD_SPEC_INIT;
	int              rc;

	s.on_child_down = on_down;
	o.sup = &s;
	kid.name = "worker";
	kid.fn = worker;
	if (xtc_app_create(&o, &app) != XTC_OK)
		return 1;
	if ((rc = xtc_app_start(app, &kid, 1)) == XTC_OK)
		rc = xtc_app_run(app);
	xtc_app_destroy(app);
	return rc == XTC_OK && runs == 2 ? 0 : 1;
}
/* !endregion full */
