/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * docs/_includes/snippets/29_recovery_untrack.c -- release a plain
 * mutex when a contained fault interrupts the critical section.
 *
 * A contained fault unwinds the faulting fiber but releases nothing the
 * process held, so a plain mutex it was holding stays locked and the
 * next contender blocks for good.  Tracking the unlock in the recovery
 * registry on acquire and untracking it on release costs no allocation
 * and keeps the containment: the fault releases the lock, and a normal
 * unlock withdraws the record so the process's exit does not unlock a
 * second time.
 *
 * Compiled AND run by test/docs/test_doc_snippets.sh (a release gate):
 * it must exit 0.
 */

/* !region full */
#include <pthread.h>
#include <stdio.h>

#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_proc.h"

/* State a reader can validate: the fault may interrupt an update, so
 * the pair must be re-checkable rather than assumed consistent. */
struct hub {
	pthread_mutex_t lock;
	int             generation;
	int             faults_contained;
};

static struct hub g_hub = { PTHREAD_MUTEX_INITIALIZER, 0, 0 };

static void
hub_unlock(void *arg)
{
	struct hub *h = arg;

	(void)pthread_mutex_unlock(&h->lock);
}

/* Publishes one update under the lock.  `boom` stands for a latent bug
 * in the critical section: with the tracked unlock a fault there is
 * contained AND the lock comes back, so the peers keep running. */
static void
publish(void *arg)
{
	int boom = (int)(intptr_t)arg;

	xtc_proc_recovery_arm_clean();   /* cleanup + exit on a fault */

	(void)pthread_mutex_lock(&g_hub.lock);
	(void)xtc_proc_recovery_track(hub_unlock, &g_hub);

	g_hub.generation++;
	if (boom) {
		volatile uintptr_t bad = 0x10;
		*(volatile int *)bad = 1;   /* the registry unlocks for us */
	}

	/* The normal path withdraws the record BEFORE unlocking: left
	 * tracked, it would run again at exit and release a lock this
	 * process no longer holds. */
	(void)xtc_proc_recovery_untrack(hub_unlock, &g_hub);
	(void)pthread_mutex_unlock(&g_hub.lock);
}

/* 1 iff the lock is free; leaves it free. */
static int
hub_lock_is_free(void)
{
	if (pthread_mutex_trylock(&g_hub.lock) != 0)
		return 0;
	(void)pthread_mutex_unlock(&g_hub.lock);
	return 1;
}

int
main(void)
{
	xtc_loop_t *loop = NULL;
	int         i;

	if (xtc_fault_guard_install() != XTC_OK) {
		printf("fault containment unavailable\n");
		return 0;
	}
	if (xtc_loop_create(&loop) != XTC_OK)
		return 1;

	/* A clean update, then one that faults mid-section, then another
	 * clean one: the third proves the lock was really released. */
	for (i = 0; i < 3; i++)
		if (xtc_proc_spawn(loop, publish,
		        (void *)(intptr_t)(i == 1), NULL, NULL) != XTC_OK)
			return 1;
	if (xtc_loop_run(loop) != XTC_OK)
		return 1;
	xtc_loop_destroy(loop);

	printf("lock free after a contained fault: %s\n",
	    hub_lock_is_free() ? "yes" : "no");
	printf("generations published: %d\n", g_hub.generation);
	return hub_lock_is_free() ? 0 : 1;
}
/* !endregion full */
