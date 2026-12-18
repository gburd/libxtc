/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/ptc/tail.c
 *	The runtime microscope (xtc_tail): a bounded ring of individual
 *	runtime events, gated by a source mask.  See src/inc/xtc_tail.h.
 *
 *	Hot path: __xtc_tail_emit is one relaxed-atomic mask load + early
 *	return when the source is disabled, so a build with tail off pays a
 *	single predictable branch.  When on, a record is appended under a
 *	small lock (correctness over the last few ns; the microscope is a
 *	debug tool, not a steady-state tax).
 */

#include "xtc_int.h"
#include "xtc_tail.h"
#include "tail_int.h"        /* __xtc_tail_emit / __xtc_tail_on (internal) */
#include "preempt_int.h"   /* __xtc_mtx_lock/unlock */
#include "os_time.h"
#include "os_sharp.h"    /* __os_env_get */
#include "xtc_fs.h"       /* xtc_fs_open/close (portable file open) */

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define XTC_TAIL_RING 16384u
#define XTC_TAIL_THREADS 512u /* registered threads whose names are kept */
#define XTC_TAIL_LIVE_MAX 4096u /* live names one dial9 dump carries */
#define XTC_TAIL_APP_KINDS 256u
#define XTC_TAIL_APP_NAME_MAX 32u

static unsigned __tail_mask; /* enabled sources; 0 = off */
static pthread_mutex_t  __tail_lock = PTHREAD_MUTEX_INITIALIZER;
static xtc_tail_rec_t   __tail_ring[XTC_TAIL_RING];
static uint64_t         __tail_seq;     /* total records ever written */

/* The string a record carries (a SPAWN's proc or thread name, a LABEL's
 * label), by ring slot; "" for a record without one.  Allocated by the
 * first xtc_tail_enable, so a process that never enables the tail pays
 * nothing; NULL if that allocation failed (records then carry no
 * string).  Under __tail_lock, like the ring. */
static char (*__tail_str)[XTC_TAIL_STR_MAX];

/* xtc_tail_app_name's table, under __tail_lock. */
static char __tail_app_names[XTC_TAIL_APP_KINDS][XTC_TAIL_APP_NAME_MAX];

/* The names of the registered threads that are still running, under
 * __tail_lock; an unused entry has a none pid.  xtc_thread_register
 * fills an entry whether or not the tail is on, and the thread's exit
 * clears it.  When all are in use a newly registered thread's name is
 * carried by its SPAWN record alone. */
static struct __xtc_tail_name __tail_threads[XTC_TAIL_THREADS];

/* Serializes dial9 dumps, which share one static copy of the app-name
 * table (8 KiB: too big for a fiber stack) and of the live names. */
static pthread_mutex_t __tail_dump_lock = PTHREAD_MUTEX_INITIALIZER;
static struct __xtc_tail_name __tail_live[XTC_TAIL_LIVE_MAX];

static uint64_t
__tail_now_ns(void)
{
	int64_t ns = 0;
	(void)__os_clock_mono(&ns);
	return (uint64_t)ns;
}

/*
 * Internal emit, called from the runtime hook points.  `source` is a
 * single XTC_TAIL_* bit; the event is dropped unless that source is
 * enabled.  Never fails, never blocks a fiber.
 */
XTC_HOT
void
__xtc_tail_emit_str(unsigned source, unsigned kind, xtc_pid_t pid,
    uint64_t detail, const char *str)
{
	unsigned mask = xtc_atomic_load_u32(&__tail_mask, xtc_mo_relaxed);
	xtc_tail_rec_t *r;
	uint64_t slot;

	if ((mask & source) == 0)
		return;                 /* source off: one branch, done */

	(void)__xtc_mtx_lock(&__tail_lock);
	slot = __tail_seq % XTC_TAIL_RING;
	r = &__tail_ring[slot];
	r->ts_ns = __tail_now_ns();
	r->source = source;
	r->kind = kind;
	r->pid = pid;
	r->detail = detail;
	if (__tail_str != NULL)
		(void)xtc_strlcpy(__tail_str[slot], str != NULL ? str : "",
		    XTC_TAIL_STR_MAX);
	__tail_seq++;
	(void)__xtc_mtx_unlock(&__tail_lock);
}

XTC_HOT
void
__xtc_tail_emit(unsigned source, unsigned kind, xtc_pid_t pid, uint64_t detail)
{
	__xtc_tail_emit_str(source, kind, pid, detail, NULL);
}

unsigned
xtc_tail_enable(unsigned source_mask)
{
	void *strs;

	/* The string table, once: off every hot path, and a failure only
	 * means records carry no names. */
	if ((source_mask & XTC_TAIL_ALL) != 0 &&
	    xtc_atomic_load_ptr(&__tail_str, xtc_mo_relaxed) == NULL &&
	    __os_calloc(XTC_TAIL_RING, XTC_TAIL_STR_MAX, &strs) == XTC_OK) {
		(void)__xtc_mtx_lock(&__tail_lock);
		if (__tail_str == NULL) {
			xtc_atomic_store_ptr(&__tail_str, strs, xtc_mo_relaxed);
			strs = NULL;
		}
		(void)__xtc_mtx_unlock(&__tail_lock);
		if (strs != NULL)
			__os_free(strs);
	}
	return xtc_atomic_exchange_u32(&__tail_mask, source_mask & XTC_TAIL_ALL,
	    xtc_mo_release);
}

/* PUBLIC: int xtc_tail_app __P((unsigned, uint64_t)); */
int
xtc_tail_app(unsigned kind, uint64_t detail)
{
	if (kind >= XTC_TAIL_APP_KINDS)
		return XTC_E_INVAL;
	__xtc_tail_emit(XTC_TAIL_APP, kind, __xtc_sender_pid(), detail);
	return XTC_OK;
}

/* Clear a registered thread's entry when the thread exits. */
static void
__tail_thread_exit(void *arg)
{
	size_t i = (size_t)(uintptr_t)arg;

	(void)__xtc_mtx_lock(&__tail_lock);
	__tail_threads[i].pid = XTC_PID_NONE;
	(void)__xtc_mtx_unlock(&__tail_lock);
}

void
__xtc_tail_thread_name(xtc_pid_t pid, const char *name)
{
	size_t i;

	if (name == NULL || name[0] == '\0')
		return;
	(void)__xtc_mtx_lock(&__tail_lock);
	for (i = 0; i < XTC_TAIL_THREADS; i++)
		if (xtc_pid_is_none(__tail_threads[i].pid))
			break;
	if (i < XTC_TAIL_THREADS) {
		__tail_threads[i].pid = pid;
		(void)xtc_strlcpy(__tail_threads[i].name, name,
		    XTC_TAIL_STR_MAX);
	}
	(void)__xtc_mtx_unlock(&__tail_lock);
	/* An entry nothing would clear would name a dead thread. */
	if (i < XTC_TAIL_THREADS &&
	    __os_thread_atexit(__tail_thread_exit, (void *)(uintptr_t)i) !=
	        XTC_OK)
		__tail_thread_exit((void *)(uintptr_t)i);
}

/* PUBLIC: int xtc_tail_app_name __P((unsigned, const char *)); */
int
xtc_tail_app_name(unsigned kind, const char *name)
{
	if (kind >= XTC_TAIL_APP_KINDS)
		return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&__tail_lock);
	(void)xtc_strlcpy(__tail_app_names[kind], name != NULL ? name : "",
	    XTC_TAIL_APP_NAME_MAX);
	(void)__xtc_mtx_unlock(&__tail_lock);
	return XTC_OK;
}

/* Fast predicate for hook points that must do extra work (e.g. read a
 * clock) ONLY when a source is enabled -- so a disabled tail is a single
 * relaxed load + branch and perturbs nothing (crucially, it keeps the
 * clock-reads out of the deterministic-sim recv path unless tail is on). */
XTC_HOT
int
__xtc_tail_on(unsigned source)
{
	return (xtc_atomic_load_u32(&__tail_mask, xtc_mo_relaxed) & source) !=
	    0;
}

void
xtc_tail_disable(void)
{
	xtc_atomic_store_u32(&__tail_mask, 0u, xtc_mo_release);
}

int
xtc_tail_reset(void)
{
	(void)__xtc_mtx_lock(&__tail_lock);
	__tail_seq = 0;
	(void)__xtc_mtx_unlock(&__tail_lock);
	return XTC_OK;
}

size_t
xtc_tail_count(void)
{
	uint64_t n;
	(void)__xtc_mtx_lock(&__tail_lock);
	n = __tail_seq < XTC_TAIL_RING ? __tail_seq : XTC_TAIL_RING;
	(void)__xtc_mtx_unlock(&__tail_lock);
	return (size_t)n;
}

/* Snapshot the ring (oldest first) into a caller-provided visitor.  The
 * snapshot is taken under the lock, then visited outside it. */
static int
__tail_snapshot_ex(xtc_tail_rec_t **out, size_t *out_n,
    char (**out_str)[XTC_TAIL_STR_MAX],
    char (*app_names)[XTC_TAIL_APP_NAME_MAX])
{
	xtc_tail_rec_t *snap;
	char(*str)[XTC_TAIL_STR_MAX] = NULL;
	uint64_t n, start, i;
	int rc;

	(void)__xtc_mtx_lock(&__tail_lock);
	if (app_names != NULL)
		memcpy(app_names, __tail_app_names, sizeof __tail_app_names);
	n = __tail_seq < XTC_TAIL_RING ? __tail_seq : XTC_TAIL_RING;
	start = __tail_seq < XTC_TAIL_RING ? 0 : __tail_seq % XTC_TAIL_RING;
	if (n == 0) {
		(void)__xtc_mtx_unlock(&__tail_lock);
		*out = NULL; *out_n = 0;
		if (out_str != NULL)
			*out_str = NULL;
		return XTC_OK;
	}
	if ((rc = __os_malloc((size_t)n * sizeof(*snap), (void **)&snap))
	    != XTC_OK) {
		(void)__xtc_mtx_unlock(&__tail_lock);
		return rc;
	}
	if (out_str != NULL && __tail_str != NULL &&
	    __os_malloc((size_t)n * XTC_TAIL_STR_MAX, (void **)&str) != XTC_OK)
		str = NULL; /* the dump goes out without names */
	for (i = 0; i < n; i++) {
		snap[i] = __tail_ring[(start + i) % XTC_TAIL_RING];
		if (str != NULL)
			memcpy(str[i], __tail_str[(start + i) % XTC_TAIL_RING],
			    XTC_TAIL_STR_MAX);
	}
	(void)__xtc_mtx_unlock(&__tail_lock);
	*out = snap;
	*out_n = (size_t)n;
	if (out_str != NULL)
		*out_str = str;
	return XTC_OK;
}

static int
__tail_snapshot(xtc_tail_rec_t **out, size_t *out_n)
{
	return __tail_snapshot_ex(out, out_n, NULL, NULL);
}

int
xtc_tail_read(xtc_tail_fn cb, void *user)
{
	xtc_tail_rec_t *snap = NULL;
	size_t n = 0, i;
	int rc;

	if (cb == NULL) return XTC_E_INVAL;
	if ((rc = __tail_snapshot(&snap, &n)) != XTC_OK) return rc;
	for (i = 0; i < n; i++)
		if (cb(&snap[i], user) != 0)
			break;
	if (snap != NULL) __os_free(snap);
	return XTC_OK;
}

/* Write all `len` bytes to fd, retrying short writes. */
static int
__tail_write_all(int fd, const void *buf, size_t len)
{
	const char *p = buf;
	size_t off = 0;
	while (off < len) {
		ssize_t w = write(fd, p + off, len - off); /* XTC_BLOCKING_OK: explicit user-invoked diagnostic dump to a caller-chosen fd */
		if (w < 0) return XTC_E_IO;
		if (w == 0) return XTC_E_IO;
		off += (size_t)w;
	}
	return XTC_OK;
}

/* Append an unsigned value as LEB128 varint to buf[*off].  buf must have
 * room for 10 bytes.  1 byte for values < 128, growing 7 bits at a time. */
static void
__leb128(uint8_t *buf, size_t *off, uint64_t v)
{
	do {
		uint8_t b = (uint8_t)(v & 0x7Fu);
		v >>= 7;
		if (v != 0) b |= 0x80u;
		buf[(*off)++] = b;
	} while (v != 0);
}

/* Store a u32/u64 little-endian into buf. */
static void
__tail_le32(uint8_t *b, uint32_t v)
{
	b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8);
	b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24);
}
static void
__tail_le64(uint8_t *b, uint64_t v)
{
	__tail_le32(b, (uint32_t)v);
	__tail_le32(b + 4, (uint32_t)(v >> 32));
}

/* PUBLIC: uint64_t xtc_tail_dropped __P((void)); */
uint64_t
xtc_tail_dropped(void)
{
	uint64_t seq;

	(void)__xtc_mtx_lock(&__tail_lock);
	seq = __tail_seq;
	(void)__xtc_mtx_unlock(&__tail_lock);
	return seq > (uint64_t)XTC_TAIL_RING ? seq - (uint64_t)XTC_TAIL_RING : 0;
}

int
xtc_tail_dump(int fd)
{
	xtc_tail_rec_t *snap = NULL;
	size_t n = 0, i;
	uint8_t hdr[24];   /* magic4 + version4 + flags4 + count4 + base_ts8 */
	uint64_t prev_ts = 0;
	int rc;

	if (fd < 0) return XTC_E_INVAL;
	if ((rc = __tail_snapshot(&snap, &n)) != XTC_OK) return rc;

	/* Portable little-endian header (no struct memcpy). */
	__tail_le32(hdr + 0, XTC_TAIL_MAGIC);
	__tail_le32(hdr + 4, XTC_TAIL_VERSION);
	__tail_le32(hdr + 8, XTC_TAIL_FLAG_LE);
	__tail_le32(hdr + 12, (uint32_t)n);
	__tail_le64(hdr + 16, n > 0 ? snap[0].ts_ns : 0);
	rc = __tail_write_all(fd, hdr, sizeof hdr);
	if (rc != XTC_OK) goto out;

	prev_ts = n > 0 ? snap[0].ts_ns : 0;
	for (i = 0; i < n; i++) {
		/* Worst case per event: 2 fixed bytes + 5 varints * 10 = 52. */
		uint8_t buf[64];
		size_t off = 0;
		uint64_t dts = snap[i].ts_ns >= prev_ts ?
		    snap[i].ts_ns - prev_ts : 0;
		prev_ts = snap[i].ts_ns;
		buf[off++] = (uint8_t)snap[i].kind;
		buf[off++] = (uint8_t)snap[i].source;
		__leb128(buf, &off, dts);
		__leb128(buf, &off, (uint64_t)snap[i].pid.loop_id);
		__leb128(buf, &off, (uint64_t)snap[i].pid.local_id);
		__leb128(buf, &off, (uint64_t)snap[i].pid.gen);
		__leb128(buf, &off, snap[i].detail);
		if ((rc = __tail_write_all(fd, buf, off)) != XTC_OK)
			goto out;
	}
out:
	if (snap != NULL) __os_free(snap);
	return rc;
}

/* ------------------------------------------------------------------ *
 * dial9 trace format (TRC\0 v1) emission.
 *
 * xtc_tail_dump writes the native XTCL format for tools/xtc-tail.py.
 * xtc_tail_dump_dial9 writes the dial9 wire format so a libxtc trace opens
 * in the dial9 GUI viewer unchanged -- see .agent/dial9-SPEC-v1.md for the
 * spec and .agent/XTC_TAIL_DIAL9_PLAN_2026-09-12.md for the plan.  The
 * viewer dispatches on the SCHEMA NAME string, so a libxtc event kind is
 * registered under a dial9 BUILT-IN name where a runtime analogue exists
 * (PollStartEvent, TaskSpawnEvent, TaskTerminateEvent, WakeEventEvent) --
 * which lights up the viewer's native worker/poll/wake timeline -- and
 * under a libxtc-specific Xtc* name otherwise (the io_uring reap/submit
 * chain), which the viewer shows as a custom event pinned to the right
 * worker and task.
 *
 * Field layouts match dial9's built-ins EXACTLY (Phase 2): worker_id and
 * task_id wire as Varint(u64), local_queue as u8, spawn_loc/runtime_name as
 * a PooledString (u32 pool id resolved by a String Pool frame).  libxtc's
 * proc identity {loop_id, local_id, gen} is packed into one u64 task_id so
 * the GUI groups a proc's events (see __xtc_d9_task_id); worker_id is the
 * loop's id (pid.loop_id, process-wide since 2.2).  SegmentMetadataEvent.xtc_format versions libxtc's
 * layout inside the container (XTC_TAIL_VERSION).
 *
 * Streams over the SAME per-event snapshot the XTCL dump takes (no extra
 * allocator on the write path); all values little-endian, LEB128 varints.
 * ------------------------------------------------------------------ */

#define XTC_D9_MAGIC0 0x54  /* 'T' */
#define XTC_D9_MAGIC1 0x52  /* 'R' */
#define XTC_D9_MAGIC2 0x43  /* 'C' */
#define XTC_D9_MAGIC3 0x00  /* '\0' */
#define XTC_D9_VERSION 0x01

/* Frame tags. */
#define XTC_D9_FRAME_SCHEMA   0x01
#define XTC_D9_FRAME_EVENT    0x02
#define XTC_D9_FRAME_STRPOOL  0x03
#define XTC_D9_FRAME_TS_RESET 0x05

/* Field type tags (SPEC Field Types table). */
#define XTC_D9_FT_I64          1
#define XTC_D9_FT_BOOL         3
#define XTC_D9_FT_POOLED_STR   7
#define XTC_D9_FT_VARINT       9
#define XTC_D9_FT_U8          11
#define XTC_D9_FT_U32         13

#define XTC_D9_DELTA_MAX 16777215u   /* u24 max before a reset frame */

/*
 * Dense type_id assignment.  The wire type_id is arbitrary (the viewer keys
 * on the NAME), so we reuse the enum xtc_tail_kind value as the type_id for
 * SCHED kinds, and reserve high ids for the framing schemas we synthesize.
 */
#define XTC_D9_TID_CLOCK_SYNC   200
#define XTC_D9_TID_SEG_META     201
#define XTC_D9_TID_APP 202 /* every XTC_TAIL_APP kind */
#define XTC_D9_MAX_KIND 16 /* one past XTC_TAIL_LABEL */

/* One field of a schema: wire name + field-type tag. */
struct xtc_d9_field { const char *name; uint8_t type; };

/*
 * The schema for a given kind: viewer-facing name + its field list.  Field
 * order here is the exact wire order the event frame must follow.  The
 * dial9 built-ins (poll/spawn/terminate/wake) match dial9's own layouts so
 * the GUI renders them natively; the Xtc* customs carry loop_id + task_id +
 * a kind-specific detail so they still pin to a worker/task on the timeline.
 */
struct xtc_d9_schema_def {
	const char           *name;
	const struct xtc_d9_field *fields;
	unsigned              nfields;
};

/* dial9 built-in field lists. */
static const struct xtc_d9_field XTC_D9_F_POLL_START[] = {
	{ "worker_id",   XTC_D9_FT_VARINT },
	{ "local_queue", XTC_D9_FT_U8 },
	{ "task_id",     XTC_D9_FT_VARINT },
	{ "spawn_loc",   XTC_D9_FT_POOLED_STR },
};
static const struct xtc_d9_field XTC_D9_F_TASK_SPAWN[] = {
	{ "task_id",      XTC_D9_FT_VARINT },
	{ "spawn_loc",    XTC_D9_FT_POOLED_STR },
	{ "instrumented", XTC_D9_FT_BOOL },
};
static const struct xtc_d9_field XTC_D9_F_TASK_TERM[] = {
	{ "task_id", XTC_D9_FT_VARINT },
};
static const struct xtc_d9_field XTC_D9_F_WAKE[] = {
	{ "waker_task_id", XTC_D9_FT_VARINT },
	{ "woken_task_id", XTC_D9_FT_VARINT },
	{ "target_worker", XTC_D9_FT_U8 },
};
/* libxtc-specific custom events: worker + task + a kind detail. */
static const struct xtc_d9_field XTC_D9_F_XTC[] = {
	{ "worker_id", XTC_D9_FT_VARINT },
	{ "task_id",   XTC_D9_FT_VARINT },
	{ "detail",    XTC_D9_FT_I64 },
};
/* A proc's label (xtc_proc_set_label). */
static const struct xtc_d9_field XTC_D9_F_LABEL[] = {
	{ "worker_id", XTC_D9_FT_VARINT },
	{ "task_id", XTC_D9_FT_VARINT },
	{ "label", XTC_D9_FT_POOLED_STR },
};
/* An application event (xtc_tail_app): its kind, the kind's registered
 * name, and the caller's detail. */
static const struct xtc_d9_field XTC_D9_F_APP[] = {
	{ "worker_id", XTC_D9_FT_VARINT },
	{ "task_id", XTC_D9_FT_VARINT },
	{ "kind", XTC_D9_FT_U32 },
	{ "name", XTC_D9_FT_POOLED_STR },
	{ "detail", XTC_D9_FT_I64 },
};
/* framing schemas. */
static const struct xtc_d9_field XTC_D9_F_CLOCK[] = {
	{ "realtime_ns", XTC_D9_FT_VARINT },
};
static const struct xtc_d9_field XTC_D9_F_SEGMETA[] = {
	{ "service",    XTC_D9_FT_POOLED_STR },
	{ "backend",    XTC_D9_FT_POOLED_STR },
	/* libxtc's own layout version inside dial9's v1 container (which
	 * the viewer pins): XTC_TAIL_VERSION, so 3 = the 2.0 pid (u32
	 * worker_id with 0xFFFFFFFF = no loop, 32-bit task slot). */
	{ "xtc_format", XTC_D9_FT_VARINT },
};

#define XTC_D9_NF(a) ((unsigned)(sizeof (a) / sizeof (a)[0]))

/* Kind -> schema definition, or NULL to skip. */
static const struct xtc_d9_schema_def *
__xtc_d9_kind_schema(unsigned kind)
{
	static const struct xtc_d9_schema_def poll_start =
	    { "PollStartEvent", XTC_D9_F_POLL_START, XTC_D9_NF(XTC_D9_F_POLL_START) };
	static const struct xtc_d9_schema_def task_spawn =
	    { "TaskSpawnEvent", XTC_D9_F_TASK_SPAWN, XTC_D9_NF(XTC_D9_F_TASK_SPAWN) };
	static const struct xtc_d9_schema_def task_term =
	    { "TaskTerminateEvent", XTC_D9_F_TASK_TERM, XTC_D9_NF(XTC_D9_F_TASK_TERM) };
	static const struct xtc_d9_schema_def wake =
	    { "WakeEventEvent", XTC_D9_F_WAKE, XTC_D9_NF(XTC_D9_F_WAKE) };
	static const struct xtc_d9_schema_def xtc_park =
	    { "XtcParkEvent", XTC_D9_F_XTC, XTC_D9_NF(XTC_D9_F_XTC) };
	static const struct xtc_d9_schema_def xtc_send =
	    { "XtcSendEvent", XTC_D9_F_XTC, XTC_D9_NF(XTC_D9_F_XTC) };
	static const struct xtc_d9_schema_def xtc_recv =
	    { "XtcRecvEvent", XTC_D9_F_XTC, XTC_D9_NF(XTC_D9_F_XTC) };
	static const struct xtc_d9_schema_def xtc_hwm =
	    { "XtcMailboxHwmEvent", XTC_D9_F_XTC, XTC_D9_NF(XTC_D9_F_XTC) };
	static const struct xtc_d9_schema_def xtc_lp =
	    { "XtcLoopPollEvent", XTC_D9_F_XTC, XTC_D9_NF(XTC_D9_F_XTC) };
	static const struct xtc_d9_schema_def xtc_pt =
	    { "XtcParkTaskEvent", XTC_D9_F_XTC, XTC_D9_NF(XTC_D9_F_XTC) };
	static const struct xtc_d9_schema_def xtc_reap =
	    { "XtcReapEvent", XTC_D9_F_XTC, XTC_D9_NF(XTC_D9_F_XTC) };
	static const struct xtc_d9_schema_def xtc_sub =
	    { "XtcSubmitEvent", XTC_D9_F_XTC, XTC_D9_NF(XTC_D9_F_XTC) };
	static const struct xtc_d9_schema_def xtc_subf =
	    { "XtcSubmitFailEvent", XTC_D9_F_XTC, XTC_D9_NF(XTC_D9_F_XTC) };
	static const struct xtc_d9_schema_def xtc_pf =
	    { "XtcPollFullEvent", XTC_D9_F_XTC, XTC_D9_NF(XTC_D9_F_XTC) };
	static const struct xtc_d9_schema_def xtc_lcd =
	    { "XtcLifecycleDropEvent", XTC_D9_F_XTC, XTC_D9_NF(XTC_D9_F_XTC) };
	static const struct xtc_d9_schema_def xtc_label = { "XtcLabelEvent",
		XTC_D9_F_LABEL, XTC_D9_NF(XTC_D9_F_LABEL) };
	switch (kind) {
	case XTC_TAIL_RUN:        return &poll_start;
	case XTC_TAIL_SPAWN:      return &task_spawn;
	case XTC_TAIL_EXIT:       return &task_term;
	case XTC_TAIL_WAKE:       return &wake;
	case XTC_TAIL_PARK:       return &xtc_park;
	case XTC_TAIL_SEND:       return &xtc_send;
	case XTC_TAIL_RECV:       return &xtc_recv;
	case XTC_TAIL_MBOX_HWM:   return &xtc_hwm;
	case XTC_TAIL_LOOP_POLL:  return &xtc_lp;
	case XTC_TAIL_PARK_TASK:  return &xtc_pt;
	case XTC_TAIL_REAP:       return &xtc_reap;
	case XTC_TAIL_SUBMIT:     return &xtc_sub;
	case XTC_TAIL_SUBMIT_FAIL:return &xtc_subf;
	case XTC_TAIL_POLL_FULL:  return &xtc_pf;
	case XTC_TAIL_LIFECYCLE_DROP: return &xtc_lcd;
	case XTC_TAIL_LABEL:
		return &xtc_label;
	default:                  return NULL;
	}
}

/* Pack a proc pid into dial9's single u64 task_id so the GUI groups a
 * proc's events: (gen & 0xFFFF) << 48 | (loop & 0xFFFF) << 32 | local.
 * The 16-byte pid (2.0) does not fit, so this keeps the full 32-bit slot,
 * the low 16 bits of the loop (worker_id carries it whole) and the low 16
 * bits of the generation: two incarnations of one slot collide only if
 * 65,536 spawns of that slot fall between them, more events than one
 * ring snapshot holds.  A grouping key, not a pid: the XTCL dump is the
 * lossless form. */
static uint64_t
__xtc_d9_task_id(xtc_pid_t p)
{
	return ((p.gen & 0xFFFFu) << 48) |
	       ((uint64_t)(p.loop_id & 0xFFFFu) << 32) |
	       (uint64_t)p.local_id;
}

/* Append a u16-length-prefixed name (schema/field names). */
static void
__xtc_d9_put_name(uint8_t *buf, size_t *off, const char *s)
{
	size_t l = strlen(s);
	buf[(*off)++] = (uint8_t)(l & 0xff);
	buf[(*off)++] = (uint8_t)(l >> 8);
	memcpy(buf + *off, s, l); *off += l;
}

/* Write a schema frame from a schema_def. */
static int
__xtc_d9_write_schema(int fd, uint16_t type_id,
    const struct xtc_d9_schema_def *def)
{
	uint8_t buf[512];
	size_t off = 0;
	unsigned f;

	buf[off++] = XTC_D9_FRAME_SCHEMA;
	buf[off++] = (uint8_t)(type_id & 0xff);
	buf[off++] = (uint8_t)(type_id >> 8);
	__xtc_d9_put_name(buf, &off, def->name);
	buf[off++] = 1;                              /* has_timestamp */
	buf[off++] = (uint8_t)(def->nfields & 0xff); /* field_count u16 */
	buf[off++] = (uint8_t)(def->nfields >> 8);
	for (f = 0; f < def->nfields; f++) {
		__xtc_d9_put_name(buf, &off, def->fields[f].name);
		buf[off++] = def->fields[f].type;
	}
	return __tail_write_all(fd, buf, off);
}

/* Write a one-entry String Pool frame (pool_id -> string). */
static int
__xtc_d9_write_strpool(int fd, uint32_t pool_id, const char *s)
{
	uint8_t buf[256];
	size_t off = 0, l = strlen(s);
	if (l > 200) l = 200;
	buf[off++] = XTC_D9_FRAME_STRPOOL;
	__tail_le32(buf + off, 1); off += 4;         /* count */
	__tail_le32(buf + off, pool_id); off += 4;
	__tail_le32(buf + off, (uint32_t)l); off += 4;
	memcpy(buf + off, s, l); off += l;
	return __tail_write_all(fd, buf, off);
}

/* Emit the event-frame header (tag, type_id, u24 delta) into buf. */
static size_t
__xtc_d9_evhdr(uint8_t *buf, uint16_t type_id, uint64_t delta)
{
	size_t off = 0;
	buf[off++] = XTC_D9_FRAME_EVENT;
	buf[off++] = (uint8_t)(type_id & 0xff);
	buf[off++] = (uint8_t)(type_id >> 8);
	buf[off++] = (uint8_t)(delta & 0xff);
	buf[off++] = (uint8_t)((delta >> 8) & 0xff);
	buf[off++] = (uint8_t)((delta >> 16) & 0xff);
	return off;
}

/* PUBLIC: int xtc_tail_dump_dial9 __P((int)); */
/*
 * The pool id of a record's string (a SPAWN's name, a LABEL's label) or
 * a live name, or `fallback` when it has none.  Each distinct string is
 * written once, as its own String Pool frame, before the first event
 * that references it; ids are dense from 3.  A linear search over the
 * strings already written: a dump is an explicit diagnostic call, and
 * holds at most XTC_TAIL_RING records and XTC_TAIL_LIVE_MAX live names.
 */
struct d9_pool {
	const char **first; /* per pool id - 3: the string written for it */
	size_t n;
};

/* The pool's strings, under __tail_dump_lock: static, so a dump from a
 * fault handler allocates nothing for them. */
static const char *__tail_pool[XTC_TAIL_RING + XTC_TAIL_LIVE_MAX];

static int
__d9_pool_id(int fd, struct d9_pool *pl, const char *s, uint32_t *out_id,
    uint32_t fallback)
{
	size_t k;
	int rc;

	if (s == NULL || s[0] == '\0') {
		*out_id = fallback;
		return XTC_OK;
	}
	for (k = 0; k < pl->n; k++)
		if (strcmp(pl->first[k], s) == 0) {
			*out_id = 3u + (uint32_t)k;
			return XTC_OK;
		}
	if ((rc = __xtc_d9_write_strpool(fd, 3u + (uint32_t)pl->n, s)) !=
	    XTC_OK)
		return rc;
	pl->first[pl->n] = s;
	*out_id = 3u + (uint32_t)pl->n++;
	return XTC_OK;
}

/*
 * Copy the names of the registered threads and the live named procs
 * into __tail_live (the caller holds __tail_dump_lock) and return how
 * many.  Threads first, so a process with more than XTC_TAIL_LIVE_MAX
 * named procs still names its threads.  Taken before the ring snapshot,
 * so every name is of a pid that existed when the snapshot was taken.
 *
 * Nothing is allocated.  The proc walk takes the proc table locks, as
 * the crash dump's xtc_inspect_procs does, so from a fault handler it is
 * best-effort in the same way: a fault taken while one of them was held
 * blocks here.
 */
static size_t
__d9_live_names(void)
{
	size_t nlive = 0, i;

	(void)__xtc_mtx_lock(&__tail_lock);
	for (i = 0; i < XTC_TAIL_THREADS; i++)
		if (!xtc_pid_is_none(__tail_threads[i].pid))
			__tail_live[nlive++] = __tail_threads[i];
	(void)__xtc_mtx_unlock(&__tail_lock);
	return nlive + __xtc_proc_names(__tail_live + nlive,
	    XTC_TAIL_LIVE_MAX - nlive);
}

/*
 * Write a TaskSpawnEvent, at the trace's base time, for each of the
 * nlive names in __tail_live whose pid has no SPAWN in the snapshot, so
 * a dump names a live proc or thread after the ring overwrote its SPAWN.
 * `seen` is the dump's per-kind "schema written" flags.
 */
static int
__d9_live_spawns(int fd, const xtc_tail_rec_t *snap, size_t n,
    size_t nlive, struct d9_pool *pl, uint8_t *seen)
{
	size_t i, k, off;
	uint8_t buf[32];
	uint32_t str_id;
	int rc;

	for (i = 0; i < n; i++) {
		if (snap[i].source != XTC_TAIL_SCHED ||
		    snap[i].kind != XTC_TAIL_SPAWN)
			continue;
		for (k = 0; k < nlive; k++)
			if (xtc_pid_eq(__tail_live[k].pid, snap[i].pid))
				__tail_live[k].name[0] = '\0';
	}
	for (k = 0; k < nlive; k++) {
		if (__tail_live[k].name[0] == '\0')
			continue;
		if (!seen[XTC_TAIL_SPAWN]) {
			if ((rc = __xtc_d9_write_schema(fd,
			         (uint16_t)XTC_TAIL_SPAWN,
			         __xtc_d9_kind_schema(XTC_TAIL_SPAWN))) != XTC_OK)
				return rc;
			seen[XTC_TAIL_SPAWN] = 1;
		}
		if ((rc = __d9_pool_id(fd, pl, __tail_live[k].name, &str_id,
		         1u)) != XTC_OK)
			return rc;
		off = __xtc_d9_evhdr(buf, (uint16_t)XTC_TAIL_SPAWN, 0);
		__leb128(buf, &off, __xtc_d9_task_id(__tail_live[k].pid));
		__tail_le32(buf + off, str_id);
		off += 4;
		buf[off++] = 0; /* instrumented */
		if ((rc = __tail_write_all(fd, buf, off)) != XTC_OK)
			return rc;
	}
	return XTC_OK;
}

int
xtc_tail_dump_dial9(int fd)
{
	xtc_tail_rec_t *snap = NULL;
	char(*strs)[XTC_TAIL_STR_MAX] = NULL;
	static char app_names[XTC_TAIL_APP_KINDS][XTC_TAIL_APP_NAME_MAX];
	uint32_t app_pool[XTC_TAIL_APP_KINDS];
	struct d9_pool pl;
	size_t n = 0, nlive, i;
	uint8_t hdr[5];
	uint8_t seen[XTC_D9_MAX_KIND];
	uint64_t base_ts = 0;
	int have_base = 0, app_seen = 0;
	int rc;
	/* Pool id 1 = the spawn_loc/service string for a proc with no name.
	 * Pool id 2 = the backend name.  Emitted up front.  Ids from 3 are
	 * the records' strings and the live names, then the app kinds'. */
	const uint32_t POOL_LOC = 1, POOL_BACKEND = 2;

	if (fd < 0) return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&__tail_dump_lock);
	nlive = __d9_live_names();
	if ((rc = __tail_snapshot_ex(&snap, &n, &strs, app_names)) != XTC_OK) {
		(void)__xtc_mtx_unlock(&__tail_dump_lock);
		return rc;
	}
	memset(seen, 0, sizeof seen);
	memset(app_pool, 0, sizeof app_pool);
	memset(&pl, 0, sizeof pl);
	pl.first = __tail_pool;

	/* Header. */
	hdr[0] = XTC_D9_MAGIC0; hdr[1] = XTC_D9_MAGIC1;
	hdr[2] = XTC_D9_MAGIC2; hdr[3] = XTC_D9_MAGIC3;
	hdr[4] = XTC_D9_VERSION;
	if ((rc = __tail_write_all(fd, hdr, sizeof hdr)) != XTC_OK) goto out;

	/* String pool: the interned strings the schemas reference. */
	if ((rc = __xtc_d9_write_strpool(fd, POOL_LOC, "xtc-proc")) != XTC_OK)
		goto out;
	{
		const char *bk = xtc_io_backend_name();
		if ((rc = __xtc_d9_write_strpool(fd, POOL_BACKEND,
		    bk != NULL ? bk : "unknown")) != XTC_OK) goto out;
	}

	/* ClockSync + SegmentMetadata framing at the trace base time, so the
	 * viewer can recover wall clock and show the service/backend.  Uses
	 * the FIRST event's monotonic stamp as the base and pairs it with a
	 * wall-clock read (xtc_clock_real is NOT determinism-guarded, but this
	 * dump is an explicit user call off any sim-reachable path). */
	{
		static const struct xtc_d9_schema_def clock_def =
		    { "ClockSyncEvent", XTC_D9_F_CLOCK, XTC_D9_NF(XTC_D9_F_CLOCK) };
		static const struct xtc_d9_schema_def seg_def =
		    { "SegmentMetadataEvent", XTC_D9_F_SEGMETA, XTC_D9_NF(XTC_D9_F_SEGMETA) };
		uint64_t t0 = (n > 0) ? snap[0].ts_ns : 0;
		uint64_t rt = (uint64_t)xtc_clock_real();
		uint8_t buf[64];
		size_t off;
		uint8_t rst[9];

		if ((rc = __xtc_d9_write_schema(fd, XTC_D9_TID_CLOCK_SYNC,
		    &clock_def)) != XTC_OK) goto out;
		if ((rc = __xtc_d9_write_schema(fd, XTC_D9_TID_SEG_META,
		    &seg_def)) != XTC_OK) goto out;
		/* base the timestamp stream at t0 */
		rst[0] = XTC_D9_FRAME_TS_RESET;
		__tail_le64(rst + 1, t0);
		if ((rc = __tail_write_all(fd, rst, sizeof rst)) != XTC_OK) goto out;
		base_ts = t0; have_base = 1;
		/* ClockSyncEvent { realtime_ns } */
		off = __xtc_d9_evhdr(buf, XTC_D9_TID_CLOCK_SYNC, 0);
		__leb128(buf, &off, rt);
		if ((rc = __tail_write_all(fd, buf, off)) != XTC_OK) goto out;
		/* SegmentMetadataEvent { service, backend, xtc_format } */
		off = __xtc_d9_evhdr(buf, XTC_D9_TID_SEG_META, 0);
		__tail_le32(buf + off, POOL_LOC); off += 4;
		__tail_le32(buf + off, POOL_BACKEND); off += 4;
		__leb128(buf, &off, (uint64_t)XTC_TAIL_VERSION);
		if ((rc = __tail_write_all(fd, buf, off)) != XTC_OK) goto out;
	}

	if ((rc = __d9_live_spawns(fd, snap, n, nlive, &pl, seen)) != XTC_OK)
		goto out;

	for (i = 0; i < n; i++) {
		unsigned kind = snap[i].kind;
		const struct xtc_d9_schema_def *def;
		uint8_t buf[96];
		size_t off;
		uint64_t ts = snap[i].ts_ns;
		uint64_t delta, task_id, worker_id;
		uint32_t str_id = POOL_LOC;

		if (snap[i].source == XTC_TAIL_APP) {
			static const struct xtc_d9_schema_def app_def = {
				"XtcAppEvent", XTC_D9_F_APP,
				XTC_D9_NF(XTC_D9_F_APP)
			};
			if (!app_seen) {
				if ((rc = __xtc_d9_write_schema(fd,
				         XTC_D9_TID_APP, &app_def)) != XTC_OK)
					goto out;
				app_seen = 1;
			}
			if (kind < XTC_TAIL_APP_KINDS && app_pool[kind] == 0 &&
			    app_names[kind][0] != '\0') {
				app_pool[kind] = 3u + XTC_TAIL_RING +
				    XTC_TAIL_LIVE_MAX + kind;
				if ((rc = __xtc_d9_write_strpool(fd,
				         app_pool[kind], app_names[kind])) !=
				    XTC_OK)
					goto out;
			}
			def = &app_def;
		} else {
			if (kind >= XTC_D9_MAX_KIND)
				continue;
			def = __xtc_d9_kind_schema(kind);
			if (def == NULL)
				continue;
			if (!seen[kind]) {
				if ((rc = __xtc_d9_write_schema(fd,
				         (uint16_t)kind, def)) != XTC_OK)
					goto out;
				seen[kind] = 1;
			}
		}
		if ((kind == XTC_TAIL_SPAWN || kind == XTC_TAIL_LABEL) &&
		    snap[i].source == XTC_TAIL_SCHED &&
		    (rc = __d9_pool_id(fd, &pl, strs != NULL ? strs[i] : NULL,
		         &str_id, POOL_LOC)) != XTC_OK)
			goto out;

		/* Timestamp base + reset (spec's three triggers). */
		if (!have_base || ts < base_ts ||
		    ts - base_ts > XTC_D9_DELTA_MAX) {
			uint8_t rst[9];
			rst[0] = XTC_D9_FRAME_TS_RESET;
			__tail_le64(rst + 1, ts);
			if ((rc = __tail_write_all(fd, rst, sizeof rst))
			    != XTC_OK) goto out;
			base_ts = ts; have_base = 1;
		}
		delta = ts - base_ts;
		base_ts = ts;

		task_id = __xtc_d9_task_id(snap[i].pid);
		worker_id = (uint64_t)snap[i].pid.loop_id;
		off = __xtc_d9_evhdr(buf,
		    snap[i].source == XTC_TAIL_APP ? (uint16_t)XTC_D9_TID_APP :
		                                     (uint16_t)kind,
		    delta);

		/* Fields in the exact schema order for this kind. */
		if (snap[i].source == XTC_TAIL_APP) {
			__leb128(buf, &off, worker_id);
			__leb128(buf, &off, task_id);
			__tail_le32(buf + off, kind);
			off += 4;
			__tail_le32(buf + off,
			    kind < XTC_TAIL_APP_KINDS && app_pool[kind] != 0 ?
			        app_pool[kind] :
			        POOL_LOC);
			off += 4;
			__tail_le64(buf + off, snap[i].detail);
			off += 8;
			if ((rc = __tail_write_all(fd, buf, off)) != XTC_OK)
				goto out;
			continue;
		}
		switch (kind) {
		case XTC_TAIL_RUN:   /* PollStartEvent */
			__leb128(buf, &off, worker_id);          /* worker_id */
			buf[off++] = 0;                          /* local_queue */
			__leb128(buf, &off, task_id);            /* task_id */
			__tail_le32(buf + off, POOL_LOC); off += 4; /* spawn_loc */
			break;
		case XTC_TAIL_SPAWN: /* TaskSpawnEvent */
			/* spawn_loc carries the proc's name (the viewer shows
			 * it as the task's origin), "xtc-proc" without one. */
			__leb128(buf, &off, task_id);            /* task_id */
			__tail_le32(buf + off, str_id);
			off += 4;                                /* spawn_loc */
			buf[off++] = 0;                          /* instrumented */
			break;
		case XTC_TAIL_LABEL: /* XtcLabelEvent */
			__leb128(buf, &off, worker_id);
			__leb128(buf, &off, task_id);
			__tail_le32(buf + off, str_id);
			off += 4;
			break;
		case XTC_TAIL_EXIT:  /* TaskTerminateEvent */
			__leb128(buf, &off, task_id);            /* task_id */
			break;
		case XTC_TAIL_WAKE:  /* WakeEventEvent */
			/* dispatch has no waker task; woken task ptr is in
			 * detail.  Use 0 for waker, the detail as woken. */
			__leb128(buf, &off, 0);                  /* waker_task_id */
			__leb128(buf, &off, snap[i].detail);     /* woken_task_id */
			buf[off++] = (uint8_t)(worker_id > 254 ? 255 :
			    worker_id);                          /* target_worker */
			break;
		default:             /* Xtc* custom: worker, task, detail */
			__leb128(buf, &off, worker_id);
			__leb128(buf, &off, task_id);
			__tail_le64(buf + off, snap[i].detail); off += 8;
			break;
		}
		if ((rc = __tail_write_all(fd, buf, off)) != XTC_OK) goto out;
	}
out:
	if (snap != NULL) __os_free(snap);
	if (strs != NULL)
		__os_free(strs);
	(void)__xtc_mtx_unlock(&__tail_dump_lock);
	return rc;
}

/* ------------------------------------------------------------------ *
 * Production deployment: env-driven enable + spill-to-directory.
 *
 * xtc_tail is off by default and lives in an in-memory ring; to run it in
 * a deployed application you (a) turn it on with no code change via the
 * XTC_TAIL_* environment (xtc_tail_from_env), and (b) get a trace off the
 * box by spilling a dial9 segment to a directory (xtc_tail_spill_dial9),
 * which a sidecar or scp then ships to wherever the dial9 viewer reads.
 *
 * Deliberately NO background thread (a thread is only warranted
 * once a consumer needs unattended periodic spill).  The caller decides
 * when to spill -- at shutdown, on a signal, on a health-check trigger, or
 * periodically from its own timer.  A crash-surviving trace is the caller
 * spilling from a fault handler; xtc_tail_spill_dial9 only writes and never
 * allocates beyond the one snapshot the dump already takes.  Naming the
 * live procs takes the proc table locks, as the crash dump's proc list
 * does (see __d9_live_names), so from a fault handler that part is
 * best-effort.
 * ------------------------------------------------------------------ */


/* PUBLIC: unsigned xtc_tail_from_env __P((void)); */
/*
 * Configure xtc_tail from the environment, mirroring dial9's DIAL9_*:
 *   XTC_TAIL_ENABLE -- "1"/"sched"/anything truthy turns on the SCHED
 *                      source; "all" turns on every source; "0"/"off"/
 *                      "false"/unset leaves it disabled.
 * Returns the enabled source mask (0 if disabled).  Zero-code: a deployed
 * binary linked against libxtc records nothing until the operator sets the
 * variable.  Reads through the guarded __os_env_get wrapper.
 */
unsigned
xtc_tail_from_env(void)
{
	char v[32];
	unsigned mask = 0;

	if (__os_env_get("XTC_TAIL_ENABLE", v, sizeof v) == XTC_OK &&
	    v[0] != '\0') {
		if (strcmp(v, "all") == 0)
			mask = XTC_TAIL_ALL;
		else if (strcmp(v, "0") != 0 && strcmp(v, "off") != 0 &&
		         strcmp(v, "false") != 0)
			mask = XTC_TAIL_SCHED;
	}
	if (mask != 0)
		(void)xtc_tail_enable(mask);
	return mask;
}

/* PUBLIC: int xtc_tail_spill_dial9 __P((const char *)); */
/*
 * Write the current ring to a new, uniquely-named dial9 segment file in
 * `dir` (which must exist): xtc-tail-<pid>-<monotonic-ns>.d9, so successive
 * spills never collide and sort by time.  Returns XTC_OK on success.
 *
 * Rotation/byte-budget is the operator's job (a directory plus a find/logrotate
 * rule), matching how dial9's DiskBuffer is ultimately bounded by the
 * deployment; the library side stays simple.  An in-library budget is a clean
 * addition when a consumer needs it.
 */
int
xtc_tail_spill_dial9(const char *dir)
{
	char path[512];
	int fd = -1, rc, n;

	if (dir == NULL) return XTC_E_INVAL;
	n = snprintf(path, sizeof path, "%s/xtc-tail-%ld-%llu.d9",
	    dir, (long)getpid(), (unsigned long long)__tail_now_ns());
	if (n < 0 || (size_t)n >= sizeof path) return XTC_E_INVAL;
	/* Portable open via the OS file wrapper (POSIX open + Win32 _open),
	 * so the spill compiles and runs on every target -- the raw open()
	 * the XTCL dump avoids by taking a caller fd is not portable here. */
	rc = xtc_fs_open(path, XTC_FS_WRITE | XTC_FS_CREATE | XTC_FS_TRUNC, &fd);
	if (rc != XTC_OK) return rc;
	rc = xtc_tail_dump_dial9(fd);
	(void)xtc_fs_close(fd);
	return rc;
}
