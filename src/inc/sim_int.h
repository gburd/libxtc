/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/sim_int.h
 *	The simulator's internal hooks: the seams the runtime itself calls
 *	(the seeded stream draws, the determinism guard, the I/O and network
 *	fault models, the virtual-clock read).  Split out of xtc_sim.h so
 *	the installed header carries only the API a test of an application
 *	uses, and no __-prefixed name.  Library code and libxtc's own DST
 *	tests include this; an application uses xtc_sim.h alone (its
 *	xtc_sim_is_active and xtc_sim_rand cover what a test needs from here).
 */

#ifndef XTC_SIM_INT_H
#define XTC_SIM_INT_H

#include "xtc_sim.h"

/* Well-known PRNG streams.  Each scheduler-relevant random draw site
 * owns a stream so adding a draw in one site cannot shift another. */
enum xtc_sim_stream {
	XTC_SIM_RNG_SCHED   = 0,   /* which runnable loop advances next */
	XTC_SIM_RNG_STEAL   = 1,   /* work-stealing victim selection */
	XTC_SIM_RNG_PLACE   = 2,   /* round-robin proc/task placement */
	XTC_SIM_RNG_LOCKVIC = 3,   /* lock-manager deadlock victim */
	XTC_SIM_RNG_IO      = 4,   /* simulated I/O latency / completion order */
	XTC_SIM_RNG_FAULT   = 5,   /* fault-injection toggles */
	XTC_SIM_RNG_APP     = 6,   /* application/test draws (xtc_sim_rand) */
	XTC_SIM_RNG_BUGGIFY = 7,   /* buggify per-call activation coins */
	XTC_SIM_RNG_RAND    = 8,   /* xtc_rand_u64 on an un-seeded thread */
	XTC_SIM_RNG_EXT     = 9,   /* xtc_sim_external_begin delays */
	XTC_SIM_RNG_PAR     = 10,  /* xtc_par's virtual workers (par.c) */
	XTC_SIM_RNG_NSTREAMS
};

/* 1 while a deterministic simulation run is active (the public
 * xtc_sim_is_active reads the same flag).  Hot-path call sites branch on
 * this to decide between seeded and ad-hoc randomness. */
XTC_API int      __xtc_sim_active(void);

/* Determinism guard.  A sim-reachable primitive that would break seed
 * replay (real clock, env read, raw thread id) calls
 * __xtc_sim_nondeterminism(what); during a sim run it records the
 * violation and, in strict mode (default), aborts naming the source. */
XTC_API void     __xtc_sim_nondeterminism(const char *what);

/* Draw the next 64-bit value from stream `s` (0..XTC_SIM_RNG_NSTREAMS-1).
 * Deterministic given the activation seed.  Undefined if sim inactive
 * (callers must gate on __xtc_sim_active()). */
XTC_API uint64_t __xtc_sim_rng(int s);

/* Convenience: a uniform value in [0, bound) from stream `s`.  bound==0
 * returns 0. */
XTC_API uint64_t __xtc_sim_rng_range(int s, uint64_t bound);

/* The I/O fault models' draws (xtc_sim_io_faults_enable and friends in
 * xtc_sim.h arm them; io_sim.c consumes them). */
XTC_API int      __xtc_sim_io_faults_active(void);
XTC_API int64_t  __xtc_sim_io_latency(void);
XTC_API int      __xtc_sim_io_should_fault(void);
XTC_API int      __xtc_sim_io_corrupt_active(void);
XTC_API int      __xtc_sim_io_torn_prefix(int full_len);
XTC_API int      __xtc_sim_io_flip_byte(int len);
XTC_API int      __xtc_sim_io_enospc(void);
XTC_API void     __xtc_sim_io_stale_record(int fd, uint64_t off, int len);
XTC_API int      __xtc_sim_io_stale_read(int fd, uint64_t off, void *buf,
                     int len);
XTC_API void     __xtc_sim_io_wb_wrote(int fd, uint64_t end_off);
XTC_API void     __xtc_sim_io_wb_synced(int fd);

/* The namespace crash model (xtc_sim_io_ns_enable): io_sim.c reports a
 * create, rename or unlink before it runs (to save what undoing it
 * needs) and once it took effect, and every fsync of an fd. */
enum {
	XTC_SIM_NS_CREATE = 1,
	XTC_SIM_NS_RENAME = 2,
	XTC_SIM_NS_UNLINK = 3
};
XTC_API void     __xtc_sim_io_ns_before(int kind, const char *a,
                     const char *b);
XTC_API void     __xtc_sim_io_ns_done(int kind, const char *a,
                     const char *b);
XTC_API void     __xtc_sim_io_ns_synced(int fd);
XTC_API int      __xtc_sim_io_ns_eio_applies(void);

/* The per-file table (sim.c), keyed by device and inode: io_sim.c
 * reports each xtc_aio open, write, fsync, rename and unlink; the
 * directory watch hashes a path's change generation instead of its real
 * modification time, and the namespace crash truncates each named file
 * to its fsynced extent while the write-back model is armed. */
XTC_API void     __xtc_sim_io_file_open(int fd, const char *path,
                     int created, int trunc);
XTC_API void     __xtc_sim_io_file_wrote(int fd, uint64_t end);
XTC_API void     __xtc_sim_io_file_synced(int fd);
XTC_API void     __xtc_sim_io_file_renamed(const char *from,
                     const char *to);
XTC_API uint64_t __xtc_sim_io_path_gen(const char *path);

/* The sector crash model (xtc_sim_io_sector_crash_enable): io_sim.c and
 * xtc_fs_pwrite report each write before it lands, and io_sim.c, the
 * aio offload and xtc_fs_fsync / xtc_fs_fdatasync each successful
 * sync. */
XTC_API void     __xtc_sim_io_sect_before(int fd, uint64_t off,
                     uint64_t len);
XTC_API void     __xtc_sim_io_sect_synced(int fd);
/* A write through an XTC_FS_DSYNC descriptor returned: it is durable
 * (io_sim.c, the aio offload and xtc_fs_pwrite report each one). */
XTC_API void     __xtc_sim_io_dsync_wrote(int fd, uint64_t off,
                     uint64_t len);

/* The network model's draws (proc.c's cross-loop delivery). */
XTC_API int      __xtc_sim_partition_blocked(int src_loop_id,
                     int dst_loop_id);
XTC_API int64_t  __xtc_sim_net_latency(void);

/* Query the virtual clock: returns 1 and writes *out_ns when active,
 * 0 otherwise.  The single seam __os_clock_mono consults. */
XTC_API int      __xtc_sim_vclock(int64_t *out_ns);

/* The adversarial-scheduler and swizzle settings (exec.c, io_sim.c). */
XTC_API int      __xtc_sim_sched_pessimal_pct(void);
XTC_API int      __xtc_sim_swizzle_pct(void);

/* Run the consistency check xtc_sim_set_consistency_check installed
 * (xtc_sim_exec_run, at quiescence). */
XTC_API int      __xtc_sim_run_consistency_check(void);

/* The readiness xtc_sim_fd_ready_at scheduled for fd: returns 1 and its
 * due time and revents, or 0 when none is scheduled (io_sim.c). */
XTC_API int      __xtc_sim_fd_ready(int fd, int64_t *out_due_ns,
                     uint32_t *out_revents);

/* 1 on the simulator's own thread, off any fiber, during a run (an
 * xtc_sim_external_complete delivery fn): a blocking wait there can never
 * end, since no fiber runs and no virtual time passes while it blocks.
 * __xtc_sim_cond_deadline is the absolute pthread_cond_timedwait
 * deadline for a plain-thread wait of timeout_ns >= 0: there, 1 and an
 * already-passed deadline (the wait expires at once, no clock read);
 * elsewhere, 0 and the wall clock plus timeout_ns.  Every timed
 * plain-thread wait in the library takes its deadline from it (sim.c). */
struct timespec;
XTC_API int __xtc_sim_offloop_wait(void);
/* 1 on the thread that called xtc_sim_activate while it is active, in
 * every build (sim.c). */
XTC_API int __xtc_sim_thread(void);
/* The number of xtc_sim_activate calls so far: the current activation's
 * identity while the simulator is active (sim.c). */
XTC_API uint64_t __xtc_sim_activation(void);
XTC_API int __xtc_sim_cond_deadline(int64_t timeout_ns, struct timespec *ts);

/* XTC_OK during a run, XTC_E_STATE (said once on stderr) outside one on
 * a sim build: the entry guard of xtc_loop_run and xtc_exec_run, which
 * the sim backend cannot drive on real fds (sim.c). */
XTC_API int      __xtc_sim_require_run(const char *what);

/*
 * Buggify inside the library: XTC_SIM_BUGGIFY tests the enable flag
 * inline and calls xtc_sim_buggify only when buggify is on, so a site on
 * a native hot path costs a load and a not-taken branch instead of a
 * call (every send reaches the mailbox's spurious-full site).
 * xtc_sim_buggify still makes every decision and tests the flag again
 * itself, with acquire ordering, so the inline test only skips calls
 * that would have returned 0.  A thread that has not yet seen
 * xtc_sim_buggify_enable's store skips a site the call would also have
 * skipped.  Code outside the library keeps xtc_sim.h's plain call.
 */
#if (defined(__GNUC__) || defined(__clang__)) && !defined(_WIN32)
extern int __xtc_sim_bug_on __attribute__((visibility("hidden")));
#else
extern int __xtc_sim_bug_on;
#endif
#undef XTC_SIM_BUGGIFY
#if defined(XTC_INJECT_DISABLE)
# define XTC_SIM_BUGGIFY(name)  (0)
#else
# define XTC_SIM_BUGGIFY(name) \
	(XTC_UNLIKELY(xtc_atomic_load_i32(&__xtc_sim_bug_on, \
	    xtc_mo_relaxed) != 0) && xtc_sim_buggify(name))
#endif

#endif /* XTC_SIM_INT_H */
