/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_pdict.h
 *	Per-process dictionary -- string-keyed kv store local to each
 *	xtc_proc.  Models Erlang's `put/2`, `get/1`, `erase/1`,
 *	`get_keys/0`.  Used for:
 *	  - per-proc tracing / debug names
 *	  - request context (correlation ids, span ids) carried with
 *	    a proc as it processes work
 *	  - test-time per-proc state injection
 *
 *	Implementation: a side table keyed by pid, one linked list of
 *	entries per proc.  Linear lookup; entries usually <16 per proc.
 *
 *	All entries live in process memory and are freed at proc exit,
 *	after the proc's xtc_proc_at_exit hooks (or by xtc_loop_destroy for
 *	a proc still alive then).  Values are caller-owned `void *`; the
 *	store stores the pointer verbatim (no deep copy).  If a value's
 *	lifetime should match the proc, register a destructor via
 *	`xtc_pdict_put_with_dtor`.  Destructors run under the dictionary's
 *	lock: a destructor must not call xtc_pdict_*.
 */

#ifndef XTC_PDICT_H
#define XTC_PDICT_H

#include "xtc_export.h"

#include <stddef.h>

#include "xtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*xtc_pdict_dtor_fn)(void *value);

/*
 * PUBLIC: int  xtc_pdict_put __P((const char *, void *));
 * PUBLIC: int  xtc_pdict_put_with_dtor __P((const char *, void *, xtc_pdict_dtor_fn));
 * PUBLIC: int  xtc_pdict_get __P((const char *, void **));
 * PUBLIC: int  xtc_pdict_erase __P((const char *));
 * PUBLIC: int  xtc_pdict_count __P((void));
 * PUBLIC: int  xtc_pdict_clear __P((void));
 */

/* All operations apply to the calling proc's dict.  When called
 * outside any proc, all but xtc_pdict_count return XTC_E_STATE. */

/* Store value under key.  XTC_E_STATE off a proc.
 *
 * @context PROC
 */
XTC_API int  xtc_pdict_put(const char *key, void *value);
/* As xtc_pdict_put, with a destructor.  XTC_E_STATE off a proc.
 *
 * @context PROC
 */
XTC_API int  xtc_pdict_put_with_dtor(const char *key, void *value,
                                     xtc_pdict_dtor_fn dtor);

/* Retrieve.  Sets *value if found; returns XTC_E_INVAL if no entry,
 * and XTC_E_STATE off a proc.
 *
 * @context PROC
 */
XTC_API int  xtc_pdict_get(const char *key, void **value);

/* Remove (and run destructor if any).  Returns XTC_OK if erased,
 * XTC_E_INVAL if absent, and XTC_E_STATE off a proc.
 *
 * @context PROC
 */
XTC_API int  xtc_pdict_erase(const char *key);

/* The number of entries; 0 off a proc.
 *
 * @context PROC
 */
XTC_API int  xtc_pdict_count(void);
/* Remove every entry.  XTC_E_STATE off a proc.
 *
 * @context PROC
 */
XTC_API int  xtc_pdict_clear(void);

#ifdef __cplusplus
}
#endif

#endif /* XTC_PDICT_H */
