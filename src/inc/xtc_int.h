/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_int.h
 *	Internal umbrella header.  Pulls in the headers an internal
 *	source file needs in 90% of cases.
 */

#ifndef XTC_INT_H
#define XTC_INT_H

/*
 * Feature-test macros -- must come before any system header.  We aim
 * for POSIX.1-2008 with BSD/illumos extensions enabled, since we
 * touch mmap flags, ucontext, pthread_setname_np, and a handful of
 * other extensions.
 */
#ifndef _XOPEN_SOURCE
# define _XOPEN_SOURCE 700
#endif
#ifndef _DEFAULT_SOURCE
# define _DEFAULT_SOURCE 1
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
/* Expose the Darwin/BSD extensions xtc uses: pthread_setname_np (1-arg),
 * sysconf(_SC_NPROCESSORS_ONLN), and friends.  _XOPEN_SOURCE alone
 * hides them on macOS. */
# define _DARWIN_C_SOURCE 1
#endif
#if defined(__FreeBSD__) || defined(__DragonFly__) || \
    defined(__NetBSD__) || defined(__OpenBSD__)
# ifndef __BSD_VISIBLE
#  define __BSD_VISIBLE 1
# endif
#endif
#if defined(__sun) || defined(__illumos__)
# ifndef __EXTENSIONS__
#  define __EXTENSIONS__ 1
# endif
#endif

#if defined(__has_include)
# if __has_include("xtc_config.h")
#  include "xtc_config.h"
# endif
#endif

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#include "xtc_base.h"
#include "os_atomic.h"
#include "os_alloc.h"
#include "os_thread.h"
#include "os_time.h"
#include "os_cpu.h"

/*
 * XTC_CACHE_LINE, XTC_LIKELY / XTC_UNLIKELY, XTC_THREAD_LOCAL and the bit
 * scans are public now (xtc_compiler.h, through xtc_base.h).  The older
 * internal bit-scan names stay as aliases.
 */
#define XTC_CTZLL(v) xtc_ctz64(v)
#define XTC_CLZLL(v) xtc_clz64(v)

/*
 * Cache-line padding helper.  Embeds explicit padding bytes to push
 * the next field onto a new cache line.
 */
#define XTC_CACHELINE_PAD  \
	char __pad_##__LINE__[XTC_CACHE_LINE]

/*
 * printf-format checking.  GCC and clang accept the format attribute;
 * MSVC has no equivalent that attaches to a prototype, so it expands
 * to nothing there (MSVC's /analyze provides its own checking).
 */
#if defined(__GNUC__) || defined(__clang__)
#  define XTC_PRINTF_FMT(fmt_idx, va_idx) \
      __attribute__((format(printf, fmt_idx, va_idx)))
#else
#  define XTC_PRINTF_FMT(fmt_idx, va_idx)
#endif

/*
 * XTC_HOT -- a function on the message round trip: the send, the receive,
 * the loop step and the fiber switch between them, which run every few
 * hundred nanoseconds on a busy loop.  gcc and clang put such a function
 * in a .text.hot section and the GNU linkers place every .text.hot input
 * section together near the start of .text, so the marked functions form
 * one block of about 20 KiB instead of being spread over the whole
 * library.
 *
 * Why: an L1 instruction cache of 32 KiB and 8 ways (every recent x86-64
 * core) holds at most 8 lines whose addresses agree in bits 6-11.  Spread
 * out, the round trip's hot lines land on those 64 sets by the accident
 * of what precedes them, so growth anywhere earlier in the library moves
 * them.  In 2.5 about 0x200 bytes of unrelated new text put more than 8
 * of them in one set; micro_proc_send_recv went from 709 to 738 ns with
 * 0.5% more instructions and 180 times the L1i misses.  Over eight link
 * layouts that cell ranged 706-734 ns before 2.5, 708-733 ns after, and
 * 689-700 ns with the round trip marked.
 *
 * The attribute is not placement alone: gcc also optimizes a hot
 * function for speed and inlines more into it.  On the round trip that
 * removes about 130 of 7,000 instructions a round, for about 1 KiB more
 * text in total.  __proc_reanchor stays unmarked: inlined into __do_recv
 * it draws a false -Wstringop-overflow from gcc 14.
 *
 * The list is the library functions with at least 0.1% of the retired
 * instructions in either round-trip cell of bench/PERF_GATE.md
 * (hop_cross_2x64 and micro_proc_send_recv), each of which therefore runs
 * every round.  To regenerate it, sample both cells of a build:
 *
 *     perf record -e instructions:pp -- ./bench_hop 2 64 20000 0
 *     perf record -e instructions:pp -- timeout -s INT 10 ./bench_micro 1
 *     perf report --stdio --sort dso,sym --percent-limit 0.1
 *
 * (bench_micro's first case is proc_send_recv, which runs longer than 10
 * seconds), and mark what is listed and not yet marked.  Nothing checks
 * the list.
 * bench/PERF_GATE.md says how to tell this kind of layout effect from a
 * code regression.
 *
 * Empty off ELF (Mach-O and PE have no .text.hot convention) and off gcc
 * and clang.  NB: lld gathers the block only with -z
 * keep-text-section-prefix; without it the hot functions of each object
 * stay together but the objects do not.
 */
#if (defined(__GNUC__) || defined(__clang__)) && defined(__ELF__)
#  define XTC_HOT  __attribute__((hot))
#else
#  define XTC_HOT
#endif

/*
 * Struct packing.  GCC and clang use a trailing
 * __attribute__((packed)); MSVC uses #pragma pack around the
 * declaration.  Wrap a packed struct as:
 *
 *     XTC_PACK_PUSH
 *     struct foo { ... } XTC_PACKED;
 *     XTC_PACK_POP
 *
 * The XTC_PACKED suffix carries the attribute on GCC/clang and is
 * empty on MSVC; the PUSH/POP carry the pragma on MSVC and are empty
 * on GCC/clang.  Using both makes one source form work everywhere.
 */
#if defined(_MSC_VER)
#  define XTC_PACK_PUSH  __pragma(pack(push, 1))
#  define XTC_PACK_POP   __pragma(pack(pop))
#  define XTC_PACKED
#else
#  define XTC_PACK_PUSH
#  define XTC_PACK_POP
#  define XTC_PACKED  __attribute__((packed))
#endif

/*
 * A library frame that puts a header ahead of a user payload (xtc_fsm's
 * event and call, xtc_svr's call and cast) pads the header to a multiple
 * of XTC_MSG_ALIGN, so the payload a callback is handed starts as aligned
 * as the received block: an allocator block, aligned for max_align_t.
 * Then a callback's natural `*(const int64_t *)msg` is an aligned load
 * and not undefined behaviour (a fault on a strict-alignment host).  16
 * is max_align_t's alignment on every 64-bit target libxtc builds for.
 */
#define XTC_MSG_ALIGN   16u
#define XTC_MSG_HDR(n)  (((size_t)(n) + XTC_MSG_ALIGN - 1) & \
                         ~(size_t)(XTC_MSG_ALIGN - 1))

/*
 * Size-first public structs (2.0 ABI; docs/abi-stability.md).  Every
 * caller-allocated option/info struct starts with `size_t size`, set by
 * the caller to sizeof ITS view of the struct.  These two helpers are the
 * only place the library interprets that size.
 *
 * __xtc_sized_in: copy a caller's INPUT struct into `dst` (the library's
 * full view, `full` bytes): `dflt` (or zeroes) first, then the caller's
 * first `size` bytes over it, so a field the caller did not allocate reads
 * as its default -- never as whatever follows the caller's object.
 *   size == 0 or size < min          XTC_E_INVAL
 *   size > full, unknown tail != 0   XTC_E_VERSION (a newer caller set a
 *                                    field this library does not know)
 * `min` is the end of the struct's last required field (sizeof(size_t)
 * when every field is optional).
 *
 * __xtc_sized_out: write the library's full `src` into a caller's OUTPUT
 * struct, at most dst->size bytes; bytes of a larger (newer) caller view
 * past `full` are zeroed.  dst->size is left as the caller set it.
 */
static inline int
__xtc_sized_in(void *dst, const void *dflt, size_t full, const void *src,
    size_t min)
{
	const unsigned char *tail;
	size_t sz, i;

	memcpy(&sz, src, sizeof sz);
	if (sz < sizeof(size_t) || sz < min)
		return XTC_E_INVAL;
	if (sz > full) {
		tail = (const unsigned char *)src + full;
		for (i = 0; i < sz - full; i++)
			if (tail[i] != 0)
				return XTC_E_VERSION;
		sz = full;
	}
	if (dflt != NULL)
		memcpy(dst, dflt, full);
	else
		memset(dst, 0, full);
	memcpy(dst, src, sz);
	memcpy(dst, &full, sizeof full);
	return XTC_OK;
}

static inline int
__xtc_sized_out(void *dst, const void *src, size_t full)
{
	size_t sz;

	memcpy(&sz, dst, sizeof sz);
	if (sz < sizeof(size_t))
		return XTC_E_INVAL;
	memcpy((unsigned char *)dst + sizeof sz,
	    (const unsigned char *)src + sizeof sz,
	    (sz < full ? sz : full) - sizeof sz);
	if (sz > full)
		memset((unsigned char *)dst + full, 0, sz - full);
	return XTC_OK;
}

/* Validate an OUTPUT struct's size before doing the work that fills it. */
#define __XTC_SIZED_OUT_OK(p) ((p) != NULL && (p)->size >= sizeof(size_t))

/*
 * XTC_STRICT_CONTEXT (configure --enable-strict-context, meson
 * -Dstrict_context=true; on in a DIAGNOSTIC build): report a call made
 * where its @context tag does not allow it, so a consumer finds its
 * off-context calls before 3.0 makes every such refusal XTC_E_STATE
 * (docs/upgrading-3.0.md).
 *
 * __XTC_CTX_REFUSED(rc, fn, tag) is `rc`, the code public function `fn`
 * (a string) returns for a wrong context, in every build; under the
 * option it first logs one WARN line naming fn, its tag, and rc.  Use it
 * in the return statement of a refusal.  __XTC_CTX_BLOCKS(fn) goes
 * where FIBER call `fn` is about to block an OS thread that is running a
 * loop outside any fiber (a step task, a callback): that wait stalls
 * everything else on the loop.  A plain thread blocking in a FIBER call
 * is the tag's documented fallback and is not reported.  A call that
 * waits through another (xtc_svr_join through xtc_notify_wait) is
 * reported under the one that blocks.
 *
 * Each (fn, call site) pair reports once; the site is the return
 * address of the function holding the macro, so a hook inside a shared
 * helper names the helper's caller.  Records go to the default logger
 * (xtc_log_set_default); with none installed nothing is written, and
 * never to stderr.  The code a call returns never changes.
 */
#if defined(XTC_DIAGNOSTIC) && !defined(XTC_STRICT_CONTEXT)
# define XTC_STRICT_CONTEXT 1
#endif
#if defined(XTC_STRICT_CONTEXT)
# if defined(__GNUC__) || defined(__clang__)
#  define __XTC_CTX_SITE() __builtin_return_address(0)
# else
#  define __XTC_CTX_SITE() ((void *)0) /* MSVC: once per function */
# endif
int __xtc_ctx_report(const char *fn, const char *tag, int rc, void *site);
void __xtc_ctx_blocks(const char *fn, void *site);
# define __XTC_CTX_REFUSED(rc, fn, tag) \
	__xtc_ctx_report((fn), (tag), (rc), __XTC_CTX_SITE())
# define __XTC_CTX_BLOCKS(fn) __xtc_ctx_blocks((fn), __XTC_CTX_SITE())
#else
# define __XTC_CTX_REFUSED(rc, fn, tag) (rc)
# define __XTC_CTX_BLOCKS(fn) ((void)0)
#endif

#endif /* XTC_INT_H */
