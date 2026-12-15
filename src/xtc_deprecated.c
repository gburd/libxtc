/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/xtc_deprecated.c
 *	The frozen lock-layer alias that 3.0 has not yet folded.  Every
 *	other 2.x bridge was removed in 3.0 (docs/deprecations.md).
 */
#include "xtc.h"
#include "xtc_lwlock.h"

/* Frozen (the lock layer): an alias with no deprecation mark.  3.0 keeps
 * only xtc_lwlock_try_acquire. */
int
xtc_lwlock_acquire_cond(xtc_lwlock_t *lock, xtc_lwlock_mode_t mode)
{
	return xtc_lwlock_try_acquire(lock, mode);
}
