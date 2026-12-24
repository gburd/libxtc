/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/ptc/par.c
 *	xtc_par: the data-parallel fork-join pool (xtc_par.h, xtc_par(3)).
 *
 *	The work.  A dispatch splits [0, n) into nchunks chunks of `chunk`
 *	items and gives worker w the slice [w * nchunks / N, (w + 1) *
 *	nchunks / N) of them.  A slice is one 64-bit word, {lo:32, hi:32}
 *	in chunk numbers: its owner claims from the bottom (lo++), and a
 *	worker whose own slice is empty steals from the top of another's
 *	(hi--), both by CAS on that word, so a chunk is claimed exactly
 *	once.  Worker w gets the same rows every dispatch (its cache keeps
 *	them), and a slow worker's rows move to the fast ones.
 *
 *	The gate.  `gate` packs {epoch:32, closed:1, count:31}.  The caller
 *	publishes the dispatch (fn, arg, slices), then stores a new epoch
 *	with the gate open and the count 0.  A pool thread that sees the new
 *	epoch JOINS by a CAS that adds 1 to the count only while the gate is
 *	open and the epoch unchanged, claims and runs chunks until it finds
 *	none, and LEAVES by subtracting 1.  The caller works too; when it
 *	finds no chunk left it closes the gate (no more joins) and waits for
 *	the count to reach 0.  Every chunk was claimed by the caller or by a
 *	joined thread, and a joined thread runs what it claimed before it
 *	leaves, so count 0 after the close means every chunk has run.  A
 *	thread that wakes after the close (late) skips the dispatch: the
 *	caller never waits for a thread that did not take part, so one whose
 *	core went to another process costs its rows, not the step.  Only
 *	joined threads read the dispatch, so the next one may overwrite it
 *	once the count is 0.  (davros's own pool, report 21.1, is this gate
 *	over one shared chunk counter.)
 *
 *	Waiting.  Between dispatches a thread polls the epoch for spin_ns,
 *	then sleeps on the futex word `seq` (the epoch's low 32 bits); the
 *	caller stores seq after the gate and wakes every sleeper with one
 *	futex wake if any is counted in `sleepers`.  The caller's own wait
 *	for the joined threads polls the same budget, then sleeps on
 *	`done_seq`; the last thread out bumps and wakes it when the caller
 *	says it sleeps (`caller_parked`).  Both hand-offs are Dekker-style
 *	(store own word, then load the other side's, every access seq_cst;
 *	see par_moved), and the futex re-checks the word, so a wake is
 *	never lost.
 *
 *	The contended window.  A thread that polls long on a core another
 *	process wants competes with it for the core and loses the
 *	scheduler's wake credit, where one that sleeps quickly costs the
 *	other process little and runs soon after a wake (davros report
 *	33); on a quiet core the long poll is what catches the next
 *	dispatch without a futex round trip.  So each THREAD tells the two
 *	apart for itself: a poller that sees PAR_PREEMPT_NS between two
 *	clock reads lost its core, and when a second such gap of its own
 *	lands inside the arming band after the first, its window opens
 *	until now + contended_ns (a deadline in its par_worker, `win_to`),
 *	and while that is in the future it polls spin_contended_ns instead
 *	of spin_ns.  The window is a LEASE: while it is open the thread
 *	reads its own run delay (time runnable but not running, from the
 *	kernel) at most once per half lease, and renews the lease only
 *	while that grew by PAR_CONTENDED_RENEW_PCT of the elapsed time.  A
 *	false opening (an interrupt burst, a competitor that came and went)
 *	therefore costs one thread one lease, not the pool a fixed window.
 *	An unpinned pool that asked for it (contended_pool, kept as
 *	`poolwide`) opens every worker's lease on an arming instead, and
 *	each thread still renews its own.  par_preempted says why the scope
 *	is the caller's choice and why the trigger needs two gaps and a
 *	band, par_renew why run delay and not the gaps keeps the lease, and
 *	KNOWN_ISSUES has the measurement behind each choice.  A deadline,
 *	not a flag, is the state: a read past it is already the
 *	uncontended answer, so nothing has to clear it.  Every field of it
 *	is written only by the thread that is that worker (worker 0's by
 *	the caller, one dispatch at a time), except that a `poolwide`
 *	pool's arming also stores every worker's `win_to`; so `win_to` is
 *	read and written with relaxed atomics, and the rest is plain.
 *
 *	The two machines.  A pool worker is par_worker_step (wait for a
 *	new epoch, read it, join, claim, run, leave) and the caller is
 *	par_caller_step (claim and run, close, drain).  A pool thread
 *	drives its worker's machine and spins or parks when it is idle;
 *	par_run_threads drives the caller's.
 *
 *	The simulator.  A pool made in a sim build, or while the simulator
 *	is active, has no threads.  xtc_par_run then drives the same two
 *	machines on the calling thread, one step per turn, choosing who
 *	moves next from the run's XTC_SIM_RNG_PAR stream (par_run_virtual).
 *	A virtual worker keeps its machine across dispatches, parks and is
 *	woken by the same par_park_enter and par_wake, wakes after a seeded
 *	delay (one in eight sleeps past the dispatch), and takes turns
 *	between dispatches, so late joins, steals, the close race and a
 *	worker straddling two dispatches all happen under DST, from the
 *	seed.  A state where the caller waits and no worker can move is a
 *	dispatch that would hang on threads, reported (par_violation).
 *	The machines carry across the dispatches of one activation only: a
 *	pool used under a later one starts it as a new pool would
 *	(par_virt_renew), so a run depends on its seed alone.
 *
 *	Kills, exits and faults.  On a proc, xtc_par_run masks kills and
 *	holds a pre-unwind recovery record (par_abandon).  A kill fires
 *	once the dispatch drained.  An xtc_exit_self inside fn runs the
 *	record BEFORE it unwinds the proc's stack: the record empties the
 *	slices and waits until every joined worker has left fn, so no pool
 *	thread touches arg, or any other frame of the dispatching proc,
 *	once that stack is reused.  A fault inside fn is not contained, on
 *	the caller as on a pool thread (the fault guard escalates while a
 *	pre-unwind record is held): a siglongjmp would leave the threads on
 *	a dead frame.  A forked child's pool has no threads: run is refused
 *	and destroy frees without joining.
 */

#include "xtc_int.h"
#include "xtc_par.h"
#include "xtc_thread.h" /* XTC_LAYER_OK: xtc_thread_set_qos for the pool threads */
#include "xtc_proc.h" /* xtc_thread_register */
#include "proc_int.h" /* __xtc_proc_recovery_track_pre, __xtc_proc_not_proc */
#include "sim_int.h"
#include "xtc_dst_inject.h"
#include "os_thread.h"
#include "loop_int.h" /* __xtc_current_loop_get, struct xtc_task */
#include "coro_int.h" /* __xtc_current_task */
#include "xtc_dump.h" /* XTC_PANIC */

#include <limits.h>
#include <stdio.h>
#include <string.h>
#if !defined(_WIN32)
#include <unistd.h> /* getpid */
#endif

#define PAR_MAX_WORKERS 1024
#define PAR_DFLT_SPIN_NS (100 * 1000)
#define PAR_DFLT_CPW 8
#define PAR_POLLS 64                /* polls between clock reads */
#define PAR_PREEMPT_NS (200 * 1000) /* a gap this long: lost the core */
#define PAR_CONTENDED_SPIN_DIV 6    /* spin_ns / this, while contended */
/*
 * The default lease, where the kernel reports run delay: long enough to
 * be renewed at a half-lease check (a 20 ms lease kept only half the
 * shared-core gain, measured), short enough that a false opening costs
 * one thread 50 ms of short polls.
 */
#define PAR_DFLT_CONTENDED_NS (50 * 1000 * 1000)
/*
 * A lease is renewed when the thread's run delay grew by at least this
 * share (percent) of the time since the last sample.  A thread pinned
 * opposite a busy loop shows about 50%; a busy host whose competitors
 * come and go shows 20-50% for a while and then stops, and a 10% bar
 * kept leases alive through that tail (measured: 10% put 3 of 50 runs
 * below the window-off band, 30% none, 40% started to lose the gain).
 */
#define PAR_CONTENDED_RENEW_PCT 30
/*
 * The arming pair's interval, a BAND: two gaps arm the window only when
 * they are at least PAR_CONTENDED_ARM_MIN_NS and at most
 * PAR_CONTENDED_ARM_NS apart.  par_preempted says why a band and not a
 * ceiling.
 */
#define PAR_CONTENDED_ARM_NS (50 * 1000 * 1000)
#define PAR_CONTENDED_ARM_MIN_NS (5 * 1000 * 1000)
/*
 * The bound xtc_par_create puts on the window's two options: one hour,
 * far past any poll or window a compute pool can use, and small enough
 * that `now + ns` cannot overflow on a monotonic clock of any plausible
 * uptime.  spin_ns is NOT bounded (2.4 accepted any value and refusing
 * one now would break a caller); par_deadline saturates instead, so no
 * value of it can overflow either.
 */
#define PAR_MAX_NS (INT64_C(3600) * 1000 * 1000 * 1000)

#define GATE_CLOSED (UINT64_C(1) << 31)
#define GATE_COUNT (GATE_CLOSED - 1)
#define GATE_EPOCH(g) ((uint32_t)((g) >> 32))

#define RANGE(lo, hi) (((uint64_t)(uint32_t)(hi) << 32) | (uint32_t)(lo))
#define RANGE_LO(r) ((uint32_t)(r))
#define RANGE_HI(r) ((uint32_t)((r) >> 32))

/* One worker's slice and counters, on its own cache lines. */
struct par_worker {
	_Alignas(XTC_CACHE_LINE) uint64_t range; /* {lo, hi} chunk numbers */
	_Alignas(XTC_CACHE_LINE) uint64_t chunks;
	uint64_t steals;
	uint64_t joins;
	uint64_t late;
	uint64_t spin_hits;
	uint64_t parks;
	int64_t busy_ns;
	int state; /* xtc_par_state_t */
	int cpu;
	int pin_rc; /* set before `started` */
	__os_thread_t thr;
	struct xtc_par *pool;
	int id;
	/* The worker machine (par_worker_step); its driver's alone. */
	int phase;     /* PW_* */
	uint32_t seen; /* the epoch it last read */
	int chunk;     /* claimed, not yet run */
	int left;      /* left the gate before running `chunk` (plant 100) */
	int vdelay;    /* simulator: turns before it runs; -1 asleep on seq */
	int vparked;   /* simulator: still counted in `sleepers` */
	int64_t t0;    /* start of the joined dispatch (busy_ns) */
	/* The contended window (par_preempted, par_renew), on the pool
	 * clock: written only by the thread that is this worker, but for
	 * win_to. */
	int64_t win_to;   /* the lease's end; at or past it: closed
	                   * (atomic: any thread of a poolwide pool) */
	int64_t last_gap; /* the arming strike */
	int64_t rd_at;    /* the last run-delay sample's time; 0: none */
	int64_t rd;       /* ... and its value; -1: not reported */
	int rd_fd;        /* the thread's run-delay counter; -1: none */
#if XTC_DST_BUG(XTC_DST_BUG_PAR_STRADDLE)
	int snap_n, snap_chunk; /* plant 103 */
#endif
};

struct xtc_par {
	_Alignas(XTC_CACHE_LINE) uint64_t gate;
	_Alignas(XTC_CACHE_LINE) uint32_t seq; /* futex: the epoch */
	uint32_t sleepers;
	uint32_t shutdown;
	_Alignas(XTC_CACHE_LINE) uint32_t done_seq; /* futex: the caller */
	uint32_t caller_parked;
	_Alignas(XTC_CACHE_LINE) xtc_par_fn fn; /* the dispatch */
	void *arg;
	int n;
	int chunk;
	int nchunks;
	int running; /* one dispatch at a time */
	xtc_loop_t *home; /* a fiber's dispatch: the fiber's loop (atomic) */
	int n_workers;
	int cpw;
	int qos;          /* xtc_qos_t for the pool threads */
	int sched;        /* xtc_thread_sched_t for the pool threads */
	int virt;         /* no threads (simulator) */
	uint64_t sim_act; /* virtual: the activation it last stepped under */
	int caller_phase; /* PC_* (par_caller_step) */
	int64_t t_own;    /* the caller ran out of chunks (join_ns) */
	long owner_pid;   /* the creating process (fork) */
	int64_t spin_ns;
	int64_t spin_contended_ns; /* the poll while a thread is contended */
	int64_t contended_ns;      /* the lease's length; 0: off */
	int poolwide;              /* contended_pool and no pool thread
	                            * pinned: an arming opens every
	                            * worker's lease */
	_Alignas(XTC_CACHE_LINE) uint64_t preempts; /* gaps a poller saw
	                            * (stats); every pool thread writes it */
	uint64_t windows;          /* armings (stats), likewise */
	int64_t sim_rd; /* a virtual pool's run delay (__xtc_par_sim_window) */
	uint32_t started; /* futex: threads up */
	char name[XTC_PAR_NAME_MAX];
	uint64_t id;
	/* The caller's counters (it is worker 0 for chunks and steals). */
	uint64_t dispatches;
	uint64_t loop_dispatches; /* made on a loop thread */
	uint64_t inline_runs;
	uint64_t caller_parks;
	int64_t run_ns;
	int64_t join_ns;
	struct xtc_par *next; /* the registry */
	struct par_worker *w; /* [n_workers] */
};

/* The registry xtc_inspect_pars walks. */
static __os_mutex_t g_par_lock = XTC_OS_MUTEX_INIT;
static struct xtc_par *g_par_head;
static uint64_t g_par_ids;
/* The process that last registered a pool (0: none yet).  A forked
 * child that has made no pool of its own sees its parent's pid here. */
static long g_par_reg_pid;

/*
 * now + ns as a deadline on the pool clock, saturating at INT64_MAX.
 * NB: both arguments must be non-negative (par_now returns a monotonic
 * value or 0, and xtc_par_create refuses an ns over PAR_MAX_NS), so the
 * subtraction cannot overflow either.
 */
static int64_t
par_deadline(int64_t now, int64_t ns)
{
	return ns > INT64_MAX - now ? INT64_MAX : now + ns;
}

/* Count one on a counter only its owner writes (readers: stats). */
static void
par_inc(uint64_t *c)
{
	xtc_atomic_store_u64(c, xtc_atomic_load_u64(c, xtc_mo_relaxed) + 1,
	    xtc_mo_relaxed);
}

/* Count one on a counter SEVERAL threads write (readers: stats). */
static void
par_inc_shared(uint64_t *c)
{
	(void)xtc_atomic_fetch_add_u64(c, 1, xtc_mo_relaxed);
}

/* ---- the protocol: join, claim, leave ---- */

/* Take the bottom chunk of slice v; 1 and *out if there was one, and
 * *last when it was the slice's last. */
static int
par_take_own(struct par_worker *v, int *out, int *last)
{
	uint64_t r = xtc_atomic_load_u64(&v->range, xtc_mo_relaxed);
	uint32_t lo, hi;

	for (;;) {
		lo = RANGE_LO(r);
		hi = RANGE_HI(r);
		if (lo >= hi)
			return 0;
		if (xtc_atomic_cas_weak_u64(&v->range, &r, RANGE(lo + 1, hi),
		        xtc_mo_relaxed, xtc_mo_relaxed)) {
			*out = (int)lo;
			*last = lo + 1 == hi;
			return 1;
		}
	}
}

/* Steal the top chunk of slice v; 1 and *out if there was one. */
static int
par_take_top(struct par_worker *v, int *out)
{
	uint64_t r = xtc_atomic_load_u64(&v->range, xtc_mo_relaxed);
	uint32_t lo, hi;

	for (;;) {
		lo = RANGE_LO(r);
		hi = RANGE_HI(r);
		if (lo >= hi)
			return 0;
		if (xtc_atomic_cas_weak_u64(&v->range, &r, RANGE(lo, hi - 1),
		        xtc_mo_relaxed, xtc_mo_relaxed)) {
			*out = (int)hi - 1;
			return 1;
		}
	}
}

/*
 * Claim a chunk for worker w: its own slice first, then the others'
 * from w + 1 on.  Returns 1 and *chunk, or 0 when every slice is empty.
 * *last is 1 when the chunk was the last of w's own slice.
 */
static int
par_claim(struct xtc_par *p, int w, int *chunk, int *last)
{
	int i, v;

	*last = 0;
	if (par_take_own(&p->w[w], chunk, last))
		return 1;
	for (i = 1; i < p->n_workers; i++) {
		v = (w + i) % p->n_workers;
		if (par_take_top(&p->w[v], chunk)) {
			par_inc(&p->w[w].steals);
			return 1;
		}
	}
	return 0;
}

/* Run chunk c of the dispatch as worker w. */
static void
par_run_chunk(struct xtc_par *p, int w, int c)
{
	int start = c * p->chunk;
	int end = p->n - start < p->chunk ? p->n : start + p->chunk;

	par_inc(&p->w[w].chunks);
	p->fn(p->arg, w, start, end);
}

/*
 * Leave a joined dispatch.  The last one out after the close wakes a
 * sleeping caller.
 */
static void
par_leave(struct xtc_par *p)
{
	uint64_t g = xtc_atomic_fetch_sub_u64(&p->gate, 1, xtc_mo_seq_cst) - 1;

	if ((g & GATE_COUNT) == 0 && (g & GATE_CLOSED) &&
	    xtc_atomic_exchange_u32(&p->caller_parked, 0, xtc_mo_seq_cst)) {
		(void)xtc_atomic_fetch_add_u32(&p->done_seq, 1, xtc_mo_seq_cst);
		if (!p->virt)
			__os_futex_wake(&p->done_seq, 1);
	}
}

/* ---- waiting ---- */

/*
 * The pool's clock: the host's, never the simulator's.  Only a thread
 * pool reads it (its threads, and a caller the simulator is not
 * running), and a pool thread may poll while a simulation runs on
 * another thread.  __os_clock_mono would trip the determinism guard
 * there; a test of __xtc_sim_active() before it would race with the
 * activation.
 */
static int64_t
par_now(void)
{
	int64_t t = 0;

	(void)__os_clock_host(&t);
	return t;
}

/*
 * The two sleep hand-offs are store-buffer (Dekker) pairs:
 *
 *   worker:  RMW sleepers += 1;      then load seq (par_moved)
 *   caller:  store seq = new epoch;  then load sleepers (par_wake_all)
 *
 *   caller:  store caller_parked = 1; then load gate (par_drained)
 *   leaver:  RMW gate -= 1;           then RMW caller_parked = 0
 *
 * Every one of these is seq_cst, so all of them sit in the single
 * order S (C11 7.17.3, as strengthened by P0668).  Whichever of a
 * pair's two writes comes first in S, the other side's later read sees
 * it: either the sleeper's re-check sees the new value and does not
 * sleep, or the waker sees the sleeper and wakes it.  Both reads
 * missing would need each read to precede the other side's write in
 * S, a cycle.  The re-check loads must be seq_cst, not acquire: an
 * acquire load may be satisfied before an earlier seq_cst store is
 * visible (arm64 RCpc emits stlr then ldapr; riscv64 clang 18 emits
 * sw then ld with no fence between), and then both sides miss and the
 * sleeper waits forever.  The polls in par_spin share these loads; a
 * seq_cst load costs the same as an acquire one on x86 and one ldar
 * instead of ldapr on arm64.
 */

/* A new dispatch, or shutdown, since epoch `seen`. */
static int
par_moved(struct xtc_par *p, uint32_t seen)
{
	return xtc_atomic_load_u32(&p->shutdown, xtc_mo_seq_cst) ||
	    xtc_atomic_load_u32(&p->seq, xtc_mo_seq_cst) != seen;
}

/* The joined threads of the closed dispatch have all left. */
static int
par_drained(struct xtc_par *p, uint32_t unused)
{
	(void)unused;
	return (xtc_atomic_load_u64(&p->gate, xtc_mo_seq_cst) & GATE_COUNT) ==
	    0;
}

/*
 * Sample the calling thread's run delay at `now` into worker me's
 * window state; 0 when there is none to sample (the lease then simply
 * expires).  A virtual pool has no threads and must not read the host
 * scheduler: its run delay is the one __xtc_par_sim_window supplied.
 */
static int
par_rd_sample(const struct xtc_par *p, struct par_worker *me, int64_t now)
{
	int64_t rd = p->sim_rd;

	if (!p->virt && __os_thread_run_delay(me->rd_fd, &rd) != XTC_OK)
		rd = -1;
	me->rd_at = now;
	me->rd = rd;
	return rd >= 0;
}

/*
 * Keep worker w's open lease while its core is still shared.  Called at
 * the start of each wait while the lease is open; at most once per half
 * lease it reads the thread's run delay, and when the delay grew by at
 * least PAR_CONTENDED_RENEW_PCT of the time since the last sample the
 * lease runs to now + contended_ns again.  Otherwise it is left to
 * expire.
 *
 * Run delay, and not the gaps that opened the lease, because the lease
 * suppresses the gaps: a thread polling spin_ns / 6 rarely sees one,
 * so renewing on a gap kept about half the shared-core gain, measured.
 * Run delay is the kernel's own count of the time the thread was
 * runnable and not running, and a short poll does not hide it: a woken
 * thread on a shared core still waits for its CPU.  An involuntary-
 * switch count does not work either: a thread that sleeps quickly is
 * not preempted, so the count falls with the lease open exactly as the
 * gaps do (236 to 10 on one hogged thread, measured).
 * Note that worker 0 is the CALLER, and its counter belongs to no
 * thread of the pool: the caller may be any thread, so worker 0 has no
 * descriptor (rd_fd -1), samples nothing, and a lease it opens simply
 * expires.  The caller polls only to drain a dispatch, briefly.
 */
static void
par_renew(struct xtc_par *p, struct par_worker *me, int64_t now)
{
	int64_t rd, dt = now - me->rd_at;

#if XTC_DST_BUG(XTC_DST_BUG_PAR_LEASE_STICKY)
	xtc_atomic_store_i64(&me->win_to, par_deadline(now, p->contended_ns),
	    xtc_mo_relaxed); /* planted bug */
	return;
#endif
	if (dt < p->contended_ns / 2)
		return;
	rd = me->rd;
	if (!par_rd_sample(p, me, now) || rd < 0)
		return;
#if XTC_DST_BUG(XTC_DST_BUG_PAR_LEASE_NORENEW)
	return; /* planted bug: a shared core's lease is never renewed */
#endif
	/* dt / 100 first: both are non-negative, so nothing overflows. */
	if (me->rd - rd >= dt / 100 * PAR_CONTENDED_RENEW_PCT)
		xtc_atomic_store_i64(&me->win_to,
		    par_deadline(now, p->contended_ns), xtc_mo_relaxed);
}

/*
 * The poll budget for worker w's wait starting now: spin_contended_ns
 * while its lease is open (the deadline is in the future), spin_ns
 * otherwise.  `now` is the pool clock, already read by the caller.
 */
static int64_t
par_budget(struct xtc_par *p, struct par_worker *me, int64_t now)
{
	if (p->contended_ns == 0)
		return p->spin_ns;
#if XTC_DST_BUG(XTC_DST_BUG_PAR_CONTENDED_STICKY)
	/* planted bug: the window never expires */
	if (xtc_atomic_load_i64(&me->win_to, xtc_mo_relaxed) != 0)
		return p->spin_contended_ns;
#endif
	if (now >= xtc_atomic_load_i64(&me->win_to, xtc_mo_relaxed))
		return p->spin_ns;
	par_renew(p, me, now);
	return now < xtc_atomic_load_i64(&me->win_to, xtc_mo_relaxed) ?
	    p->spin_contended_ns :
	    p->spin_ns;
}

/*
 * Worker w's poller saw a gap that means it lost its core.  Count it,
 * and when a SECOND gap of its own lands inside the arming band after
 * the previous one, open its lease until now + contended_ns, so it
 * shortens its own polls; in a `poolwide` pool, open every worker's.
 *
 * Per thread by default, and not for the whole pool as davros's own
 * pool did, because in a pinned pool the other threads are on cores
 * nobody else wants: a pool-wide window parked all eight threads
 * between dispatches (about ten times the futex sleeps of a per-thread
 * one, measured) and so made every dispatch pay the wakes on seven
 * quiet cores to help one shared one.  Per thread the shared-core gain
 * doubled (+47% against +23% at 100 us of work per dispatch), a
 * pool-wide window's LOSS below 50 us per dispatch became a gain (+16%
 * against -15% at 20 us), and a false opening costs one thread's polls
 * instead of every thread's.
 *
 * In an unpinned pool that premise can fail: the scheduler moves the
 * threads, so the one beside the other process changes, and a thread
 * that lands there with its lease closed polls the full spin_ns against
 * it until it has seen two gaps of its own.  An unpinned decode on a
 * core shared with a busy loop ran about 4% slower per thread than with
 * 2.6's pool-wide window, and about 1% slower pool-wide (davros report
 * 43).  But pool-wide, a false opening on a busy host opens every
 * thread's lease, which cost an unpinned bench pool there about what it
 * cost 2.6, and at the 50 ms default lease the decode gained 0.4%.  So
 * pool-wide is the caller's choice (contended_pool), and only an
 * unpinned pool takes it.  Renewal stays
 * each thread's own: a thread whose run delay says its core is no
 * longer shared lets its lease lapse, and any thread's next arming
 * opens them all again.  A thread's run-delay sample is its own to
 * write, so an opening leaves the others' alone: a thread whose lease
 * another thread opened measures, at its first renewal check, the run
 * delay since its own last sample, which may renew the lease but never
 * closes it early.
 *
 * Two gaps and not one because an isolated gap must not buy a lease:
 * an idle host produces them (an interrupt, a kernel thread, another
 * process waking once).
 *
 * The pair's interval is a BAND, not a ceiling.  A single 2 ms stray
 * burst on a pool CPU is OBSERVED as two or more gaps, because the
 * thread it displaced polls again inside the same burst, so a pure
 * ceiling arms on one stray event.  The second gap must also be at
 * least PAR_CONTENDED_ARM_MIN_NS after the first.  A gap inside that
 * minimum does not arm and does not move the strike, so a burst that
 * keeps producing gaps arms once its own span passes the minimum (at
 * +5 ms for any burst longer than that).  Neither the band nor any rate
 * rule can tell a shared core from a burst train or a competitor that
 * comes and goes, since both ARE a core lost over and over for a while
 * (a 3-in-1-s rule still opened on a train of five 2 ms bursts, at
 * -20%, measured); what differs is how long it lasts, and that is what
 * the lease and par_renew decide.
 *
 * `windows` counts every ARMING, not every opening from a closed state:
 * a lease merges the armings inside it, so counting openings saturates
 * and cannot tell a badly shared core from an occasional stray.  An
 * open lease shortens the polls that observe the gaps, so the count is
 * read with the window off to size the contention (see xtc_par.h).
 */
static void
par_preempted(struct xtc_par *p, struct par_worker *me, int64_t now)
{
	int64_t prev, to;
	int all, i;

	/* Several threads lose their cores at once on a shared core, which
	 * is the case these counters exist to report, so they are
	 * fetch-adds and not par_inc's load-modify-store. */
	par_inc_shared(&p->preempts);
	prev = me->last_gap;
#if XTC_DST_BUG(XTC_DST_BUG_PAR_CONTENDED_HAIRTRIGGER)
	prev = now - PAR_CONTENDED_ARM_MIN_NS; /* planted bug: one gap arms */
#endif
	if (prev > 0 && now - prev < PAR_CONTENDED_ARM_MIN_NS)
		return;
	me->last_gap = now;
	if (prev <= 0 || now - prev > PAR_CONTENDED_ARM_NS)
		return;
	par_inc_shared(&p->windows);
	if (p->contended_ns == 0)
		return;
#if XTC_DST_BUG(XTC_DST_BUG_PAR_CONTENDED_NOSET)
	return; /* planted bug: the gap is counted, the window never opens */
#endif
	/* An opening starts the run-delay clock, so the first renewal
	 * measures the lease's own first half. */
	if (now >= xtc_atomic_load_i64(&me->win_to, xtc_mo_relaxed))
		(void)par_rd_sample(p, me, now);
	to = par_deadline(now, p->contended_ns);
	all = p->poolwide;
	if (XTC_DST_BUG(XTC_DST_BUG_PAR_UNPINNED_ONE))
		all = 0; /* planted bug: a poolwide pool opens one lease */
	if (XTC_DST_BUG(XTC_DST_BUG_PAR_POOLWIDE))
		all = 1; /* planted bug: every pool opens every lease */
	if (!all) {
		xtc_atomic_store_i64(&me->win_to, to, xtc_mo_relaxed);
		return;
	}
	for (i = 0; i < p->n_workers; i++)
		xtc_atomic_store_i64(&p->w[i].win_to, to, xtc_mo_relaxed);
}

/*
 * Poll until done(p, arg) or the poll budget passes; 1 if it holds.
 *
 * The clock is read every PAR_POLLS polls, and ALSO on the way out of a
 * poll that found its dispatch after the first batch: a gap of
 * PAR_PREEMPT_NS between two reads means the thread lost its core to
 * something else, and the thread that lost it is usually the one whose
 * next done() check succeeds (it comes back to a dispatch that was
 * published while it was off the core), so a check only on the timeout
 * path sees almost none of them -- measured on a 32-vCPU x86-64 host
 * with a busy loop pinned to a pool CPU, 0 of 2000 dispatches, where the
 * gaps themselves happen hundreds of times.  Reading it on the way out costs
 * one clock read per poll that lasted longer than PAR_POLLS, which is
 * what buys the signal the contended window needs.
 *
 * A thread that saw the gap stops polling (one that sleeps quickly is
 * the one the kernel runs soon after a wake), and a second gap of its
 * own in the arming band opens its lease, which shortens its later
 * polls (par_preempted).
 */
static int
par_spin(struct xtc_par *p, struct par_worker *me,
    int (*done)(struct xtc_par *, uint32_t), uint32_t arg)
{
	int64_t now, end, budget, t;
	int i;

	if (done(p, arg))
		return 1;
	if (p->spin_ns <= 0)
		return 0;
	now = par_now();
	budget = par_budget(p, me, now);
	if (budget <= 0)
		return 0;
	end = par_deadline(now, budget);
	for (;;) {
		for (i = 0; i < PAR_POLLS; i++) {
			if (done(p, arg)) {
				t = par_now();
				if (t - now > PAR_PREEMPT_NS)
					par_preempted(p, me, t);
				return 1;
			}
			XTC_CPU_RELAX();
		}
		t = par_now();
		if (t - now > PAR_PREEMPT_NS) {
			par_preempted(p, me, t);
			return done(p, arg);
		}
		if (t >= end)
			return done(p, arg);
		now = t;
	}
}

static int par_virt_delay(struct xtc_par *p);

/*
 * Wake up to n workers parked on seq: one futex wake for a thread pool;
 * under the simulator, the first n parked virtual workers run again
 * after a seeded delay (par_virt_delay).
 */
static void
par_wake(struct xtc_par *p, int n)
{
	int i;

	if (!p->virt) {
		__os_futex_wake(&p->seq, n);
		return;
	}
	for (i = 1; i < p->n_workers && n > 0; i++)
		if (p->w[i].vdelay < 0) {
			p->w[i].vdelay = par_virt_delay(p);
			n--;
		}
}

/* Wake every worker parked on seq, after seq was stored, when any is
 * counted in `sleepers`. */
static void
par_wake_all(struct xtc_par *p)
{
	if (xtc_atomic_load_u32(&p->sleepers, xtc_mo_seq_cst) == 0)
		return;
#if XTC_DST_BUG(XTC_DST_BUG_PAR_STOP_WAKE_ONE)
	par_wake(p, 1); /* planted bug: wake one sleeper, not all */
#else
	par_wake(p, INT_MAX);
#endif
}

/*
 * A worker about to sleep on seq: count it in `sleepers`, then re-check
 * (the Dekker pair above).  1 when it must sleep (the caller wakes it),
 * 0 when a dispatch or shutdown came first; the caller of this then
 * calls par_park_leave either way, after the sleep.
 */
static int
par_park_enter(struct xtc_par *p, struct par_worker *me)
{
	(void)xtc_atomic_fetch_add_u32(&p->sleepers, 1, xtc_mo_seq_cst);
	if (par_moved(p, me->seen))
		return 0;
	par_inc(&me->parks);
	return 1;
}

static void
par_park_leave(struct xtc_par *p)
{
	(void)xtc_atomic_fetch_sub_u32(&p->sleepers, 1, xtc_mo_seq_cst);
}

/*
 * The caller about to sleep on done_seq: announce it in caller_parked,
 * then re-check the drain (the Dekker pair above).  Returns 1 and the
 * done_seq to sleep on when it must sleep, 0 when the drain is done.
 */
static int
par_caller_park_enter(struct xtc_par *p, uint32_t *d)
{
	*d = xtc_atomic_load_u32(&p->done_seq, xtc_mo_seq_cst);
	xtc_atomic_store_u32(&p->caller_parked, 1, xtc_mo_seq_cst);
	if (par_drained(p, 0)) {
		/* A leaver may have seen the flag and bumped done_seq anyway:
		 * harmless, every sleep re-tests. */
		xtc_atomic_store_u32(&p->caller_parked, 0, xtc_mo_seq_cst);
		return 0;
	}
	par_inc(&p->caller_parks);
	return 1;
}

/* ---- the two machines ---- */

/*
 * One pool worker (w >= 1).  A pool thread and the simulator's stepper
 * both drive it through par_worker_step, so DST runs the code the
 * threads run.  The machine lives in the worker, not in one dispatch:
 * a worker that read epoch E and was then descheduled takes its next
 * step whenever it next runs, which may be after E closed or E+1 opened.
 *
 *   PW_IDLE   no dispatch since `seen`: the driver waits (spin, park)
 *   PW_SEEN   seq moved: read it into `seen` (or see shutdown)
 *   PW_JOIN   try to join epoch `seen`; late if it is gone or closed
 *   PW_CLAIM  joined: claim a chunk, or leave when none is left
 *   PW_RUN    run the claimed chunk
 *   PW_EXIT   shutdown seen: the thread returns
 *
 * PW_SEEN and PW_JOIN are two steps, so the simulator can run a whole
 * dispatch, and the publish of the next, between a worker's read of
 * seq and its join: the straddle the gate's epoch and closed bit exist
 * for.  A pool thread takes the two back to back.
 */
enum { PW_IDLE, PW_SEEN, PW_JOIN, PW_CLAIM, PW_RUN, PW_EXIT };

/* Simulator joins tried for an epoch a later dispatch replaced (a
 * worker straddling two dispatches); test-only, see below. */
static uint64_t g_par_sim_straddles;

/*
 * 1 when the gate word lets `epoch` be joined.  The closed bit is the
 * guard that matters (plant 101).  The epoch test is defence in depth:
 * a worker reads the dispatch's shape only after it joins, so joining
 * E+1 with a stale `seen` of E would run E+1's chunks correctly, and no
 * test can fail without it.  Keep it anyway; plant 103 shows what a
 * shape read before the join costs.
 */
static int
par_gate_open(uint64_t g, uint32_t epoch)
{
#if XTC_DST_BUG(XTC_DST_BUG_PAR_JOIN_CLOSED)
	/* planted bug: ignore the closed bit */
	return GATE_EPOCH(g) == epoch;
#elif XTC_DST_BUG(XTC_DST_BUG_PAR_STRADDLE)
	/* planted bug: join whatever epoch is open */
	(void)epoch;
	return !(g & GATE_CLOSED);
#else
	return GATE_EPOCH(g) == epoch && !(g & GATE_CLOSED);
#endif
}

/*
 * Advance worker w by one step.  Returns 1 when it moved, 0 when it is
 * idle (nothing to do until seq moves).
 */
static int
par_worker_step(struct xtc_par *p, int w)
{
	struct par_worker *me = &p->w[w];
	uint64_t g;
	int last;

	switch (me->phase) {
	case PW_IDLE:
		if (!par_moved(p, me->seen))
			return 0;
		me->phase = PW_SEEN;
		return 1;
	case PW_SEEN:
		if (xtc_atomic_load_u32(&p->shutdown, xtc_mo_seq_cst)) {
			me->phase = PW_EXIT;
			return 1;
		}
		me->seen = xtc_atomic_load_u32(&p->seq, xtc_mo_seq_cst);
#if XTC_DST_BUG(XTC_DST_BUG_PAR_STRADDLE)
		/* planted bug: take the dispatch's shape before the join */
		me->snap_n = p->n;
		me->snap_chunk = p->chunk;
#endif
		me->phase = PW_JOIN;
		return 1;
	case PW_JOIN:
		g = xtc_atomic_load_u64(&p->gate, xtc_mo_relaxed);
		for (;;) {
			if (!par_gate_open(g, me->seen)) {
				par_inc(&me->late);
				if (p->virt && GATE_EPOCH(g) != me->seen)
					g_par_sim_straddles++;
				me->phase = PW_IDLE;
				return 1;
			}
			if (xtc_atomic_cas_weak_u64(&p->gate, &g, g + 1,
			        xtc_mo_acquire, xtc_mo_relaxed))
				break;
		}
		par_inc(&me->joins);
		xtc_atomic_store_i32(&me->state, XTC_PAR_STATE_RUNNING,
		    xtc_mo_relaxed);
		me->t0 = p->virt ? 0 : par_now();
		me->left = 0;
		me->phase = PW_CLAIM;
		return 1;
	case PW_CLAIM:
		if (!par_claim(p, w, &me->chunk, &last)) {
			par_leave(p);
			me->phase = PW_IDLE;
			break;
		}
		me->phase = PW_RUN;
#if XTC_DST_BUG(XTC_DST_BUG_PAR_LEAVE_EARLY)
		/* planted bug: leave once the own slice is empty, before the
		 * chunk just taken has run */
		if (last) {
			par_leave(p);
			me->left = 1;
		}
#endif
		return 1;
	case PW_RUN:
		/* The next phase is set before fn runs: under the simulator an
		 * exit inside fn drains the dispatch from inside this call
		 * (par_abandon), and must not run the chunk again. */
		me->phase = me->left ? PW_IDLE : PW_CLAIM;
		/* A virtual worker runs fn on the caller's fiber; on threads
		 * it is a pool thread, which is no proc. */
		if (p->virt)
			__xtc_proc_not_proc(1);
#if XTC_DST_BUG(XTC_DST_BUG_PAR_STRADDLE)
		par_inc(&me->chunks);
		p->fn(p->arg, w, me->chunk * me->snap_chunk,
		    me->snap_n - me->chunk * me->snap_chunk < me->snap_chunk ?
		        me->snap_n :
		        me->chunk * me->snap_chunk + me->snap_chunk);
#else
		par_run_chunk(p, w, me->chunk);
#endif
		if (p->virt)
			__xtc_proc_not_proc(0);
		if (me->phase == PW_CLAIM)
			return 1;
		break;
	default:
		return 0;
	}
	/* Left the dispatch. */
	xtc_atomic_store_i32(&me->state, XTC_PAR_STATE_IDLE, xtc_mo_relaxed);
	if (!p->virt)
		xtc_atomic_store_i64(&me->busy_ns,
		    me->busy_ns + par_now() - me->t0, xtc_mo_relaxed);
	return 1;
}

/*
 * The caller of a dispatch, worker 0, driven by par_run_threads or the
 * stepper:
 *
 *   PC_CLAIM  claim and run a chunk; none left: close the gate
 *   PC_DRAIN  wait for the joined workers to leave
 *   PC_DONE   every chunk has run
 *
 * Returns 1 when it moved, 0 while it waits in PC_DRAIN.
 */
enum { PC_CLAIM, PC_DRAIN, PC_DONE };

static int
par_caller_step(struct xtc_par *p)
{
	int c, last;

	switch (p->caller_phase) {
	case PC_CLAIM:
		if (par_claim(p, 0, &c, &last)) {
			par_run_chunk(p, 0, c);
			return 1;
		}
		p->t_own = p->virt ? 0 : par_now();
		(void)xtc_atomic_fetch_or_u64(&p->gate, GATE_CLOSED,
		    xtc_mo_seq_cst);
		p->caller_phase = PC_DRAIN;
		return 1;
	case PC_DRAIN:
		if (!par_drained(p, 0))
			return 0;
		p->caller_phase = PC_DONE;
		return 1;
	default:
		return 0;
	}
}

/* ---- the pool threads ---- */

/* Wait (poll, then sleep) until seq moves past me->seen; 1 if it was
 * found while polling. */
static int
par_wait_dispatch(struct xtc_par *p, struct par_worker *me)
{
	if (par_spin(p, me, par_moved, me->seen))
		return 1;
	xtc_atomic_store_i32(&me->state, XTC_PAR_STATE_PARKED, xtc_mo_relaxed);
	while (!par_moved(p, me->seen)) {
		if (par_park_enter(p, me))
			(void)__os_futex_wait(&p->seq, me->seen, -1);
		par_park_leave(p);
	}
	xtc_atomic_store_i32(&me->state, XTC_PAR_STATE_IDLE, xtc_mo_relaxed);
	return 0;
}

static void *
par_thread(void *arg)
{
	struct par_worker *me = arg;
	struct xtc_par *p = me->pool;
	char nm[XTC_PAR_NAME_MAX + 8];

	/*
	 * A fault in the caller's fn runs HERE, on a thread that starts with
	 * every signal blocked, and a blocked synchronous fault is
	 * force-delivered with the default action: the process died without
	 * xtc_crash_handler_install's dump (davros, report 34).  Not the
	 * preemption signal: a worker runs no fibers, so a tick directed
	 * here has nothing to redirect.
	 */
	__os_thread_open_fault_signals(0);
	(void)snprintf(nm, sizeof nm, "%s/%d", p->name, me->id);
	(void)__os_thread_setname(nm);
	(void)xtc_thread_register(nm, NULL);
	me->pin_rc = me->cpu >= 0 ? __os_thread_set_cpus(&me->cpu, 1) : XTC_OK;
	/* Each worker classes ITSELF: both platform calls act on the
	 * calling thread (see xtc_thread_set_qos). */
	if (p->qos != XTC_QOS_DEFAULT)
		(void)xtc_thread_set_qos(p->qos);
	/* A refused policy fails the create, like a refused pin. */
	if (me->pin_rc == XTC_OK && p->sched != XTC_THREAD_SCHED_NORMAL)
		me->pin_rc = xtc_thread_set_sched(p->sched);
	/* The thread's own run-delay counter, for its contended lease; a
	 * kernel that has none leaves -1 and the lease simply expires. */
	if (p->contended_ns > 0)
		(void)__os_thread_run_delay_open(&me->rd_fd);
	(void)xtc_atomic_fetch_add_u32(&p->started, 1, xtc_mo_seq_cst);
	__os_futex_wake(&p->started, INT_MAX);
	while (me->phase != PW_EXIT) {
		if (par_worker_step(p, me->id))
			continue;
		if (par_wait_dispatch(p, me))
			par_inc(&me->spin_hits);
	}
	__os_thread_run_delay_close(me->rd_fd);
	me->rd_fd = -1;
	return NULL;
}

/* Stop and join the first `started` threads. */
static void
par_stop(struct xtc_par *p, int started)
{
	int i;

	xtc_atomic_store_u32(&p->shutdown, 1, xtc_mo_seq_cst);
	(void)xtc_atomic_fetch_add_u32(&p->seq, 1, xtc_mo_seq_cst);
	par_wake_all(p);
	for (i = 1; i <= started; i++)
		(void)__os_thread_join(&p->w[i].thr, NULL);
}

/* Start the pool threads and wait until each has pinned itself. */
static int
par_start(struct xtc_par *p, const int *cpus)
{
	uint32_t s;
	int i, rc;

	for (i = 1; i < p->n_workers; i++) {
		p->w[i].cpu = cpus != NULL ? cpus[i - 1] : -1;
		if ((rc = __os_thread_create(&p->w[i].thr, par_thread,
		         &p->w[i])) != XTC_OK) {
			par_stop(p, i - 1);
			return rc;
		}
	}
	while ((s = xtc_atomic_load_u32(&p->started, xtc_mo_seq_cst)) <
	    (uint32_t)(p->n_workers - 1))
		(void)__os_futex_wait(&p->started, s, -1);
	for (i = 1; i < p->n_workers; i++)
		if (p->w[i].pin_rc != XTC_OK) {
			rc = p->w[i].pin_rc;
			par_stop(p, p->n_workers - 1);
			return rc;
		}
	return XTC_OK;
}

/* ---- the simulator's stepper ---- */

static void par_open(struct xtc_par *p);

/*
 * A protocol failure the stepper found (a dispatch or a destroy that
 * would hang on threads), and the straddles it ran.  Test-only (not
 * PUBLIC): test_sim_par reads both after each seed.  The simulator runs
 * one thread, so plain counters do.
 */
static int g_par_sim_violations;

int __xtc_par_sim_violations(void);

int
__xtc_par_sim_violations(void)
{
	return xtc_atomic_load_i32(&g_par_sim_violations, xtc_mo_relaxed);
}

uint64_t __xtc_par_sim_straddles(void);

uint64_t
__xtc_par_sim_straddles(void)
{
	return g_par_sim_straddles;
}

/*
 * The contended window's state machine, for DST.  The window is driven
 * by the POOL clock, which par_now deliberately reads from the host and
 * never from the simulator (the comment on par_now says why: a pool
 * thread may poll while a simulation runs on another thread), and by
 * the thread's run delay, which is the host scheduler's; and par_spin
 * does not run under the simulator at all -- a pool there has no
 * threads.  The machine itself is a pure function of (worker w's last
 * gap, its lease, its last run-delay sample, now, the run delay now),
 * so the test drives it through this seam with values drawn from the
 * run's seed: set the run delay a sample would read to `rd` (a virtual
 * pool reads that and never the kernel; -1: not reported), apply the
 * event (a gap at `now` on worker w when preempt), then answer the poll
 * budget worker w's wait starting at `now` would take, renewal included.
 * Test-only (not PUBLIC): test_sim_par is the only caller.
 */
int64_t __xtc_par_sim_window(xtc_par_t *p, int w, int64_t now, int64_t rd,
    int preempt);

int64_t
__xtc_par_sim_window(xtc_par_t *p, int w, int64_t now, int64_t rd,
    int preempt)
{
	if (w < 0 || w >= p->n_workers)
		return -1;
	p->sim_rd = rd;
	if (preempt)
		par_preempted(p, &p->w[w], now);
	return par_budget(p, &p->w[w], now);
}

static void
par_violation(struct xtc_par *p, const char *what)
{
	(void)xtc_atomic_fetch_add_i32(&g_par_sim_violations, 1,
	    xtc_mo_relaxed);
	(void)fprintf(stderr,
	    "xtc_par DST: %s (pool %s, epoch %u, gate count %u)\n", what,
	    p->name, (unsigned)xtc_atomic_load_u32(&p->seq, xtc_mo_relaxed),
	    (unsigned)(xtc_atomic_load_u64(&p->gate, xtc_mo_relaxed) &
	        GATE_COUNT));
}

/* A uniform draw in [0, bound): the run's seed, or 0 off a run. */
static int
par_draw(int bound)
{
	if (!__xtc_sim_active() || bound <= 1)
		return 0;
	return (int)__xtc_sim_rng_range(XTC_SIM_RNG_PAR, (uint64_t)bound);
}

/*
 * The seeded time a woken virtual worker sleeps on before it runs.  One
 * in eight sleeps past the dispatch, so it acts during a later one.
 */
static int
par_virt_delay(struct xtc_par *p)
{
	if (par_draw(8) == 0)
		return 4 * (p->nchunks + p->n_workers) +
		    par_draw(p->nchunks + 1);
	return par_draw(2 * p->nchunks + 2);
}

/*
 * One turn of virtual worker w: what a thread would do next.  1 when
 * it moved, 0 when it is blocked (parked, or exited).  vdelay > 0 is a
 * worker the kernel has not run yet, < 0 one asleep on seq (par_wake_all
 * sets a delay), and vparked says it is still counted in `sleepers`.
 */
static int
par_virt_turn(struct xtc_par *p, int w)
{
	struct par_worker *me = &p->w[w];

	if (me->phase == PW_EXIT || me->vdelay < 0)
		return 0;
	if (me->vdelay > 0) {
		me->vdelay--;
		return 1;
	}
	if (me->vparked) {
		par_park_leave(p);
		me->vparked = 0;
		return 1;
	}
	if (par_worker_step(p, w))
		return 1;
	/* Idle: park, as par_wait_dispatch does once its poll is spent. */
	if (par_park_enter(p, me)) {
		me->vparked = 1;
		me->vdelay = -1;
	} else {
		par_park_leave(p);
	}
	return 1;
}

/*
 * The caller's turn: a step of par_caller_step, and when that waits in
 * PC_DRAIN, a wait like par_run_threads': on a seeded coin it parks on
 * done_seq (par_caller_park_enter), and a parked caller moves only once
 * a leaver bumped done_seq.
 */
static int
par_virt_caller_turn(struct xtc_par *p, int *parked, uint32_t *d)
{
	if (*parked) {
		/* Asleep on done_seq: only a leaver's bump wakes it, as the
		 * futex would. */
		if (xtc_atomic_load_u32(&p->done_seq, xtc_mo_seq_cst) == *d)
			return 0;
		*parked = 0;
		return 1;
	}
	if (par_caller_step(p))
		return 1;
	/* Draining: poll (no move until a worker leaves) or park. */
	if (par_draw(2) == 0)
		return 0;
	*parked = par_caller_park_enter(p, d);
	return 1;
}

/*
 * Turns of the virtual workers in the gap between two dispatches: a
 * worker the last dispatch left mid-way acts before the next publish.
 */
static void
par_virt_gap(struct xtc_par *p)
{
	int k;

	for (k = par_draw(2 * p->n_workers + 1); k > 0; k--)
		(void)par_virt_turn(p, 1 + par_draw(p->n_workers - 1));
}

/*
 * 1 when some participant can move; turns them in order to find out.
 * Run when the drawn one could not: if nobody can, threads would wait
 * forever.
 */
static int
par_virt_any(struct xtc_par *p, int with_caller, int *parked, uint32_t *d)
{
	int w;

	if (with_caller && par_virt_caller_turn(p, parked, d))
		return 1;
	for (w = 1; w < p->n_workers; w++)
		if (par_virt_turn(p, w))
			return 1;
	return 0;
}

/*
 * A dispatch under the simulator: the caller (worker 0) and the N-1
 * virtual workers take seeded turns on this thread through the same
 * par_caller_step and par_worker_step the threads run, until the caller
 * is done.  XTC_E_INTERNAL when the dispatch would hang on threads.
 */
static int
par_run_virtual(struct xtc_par *p)
{
	uint32_t d = 0;
	int w, parked = 0;

	par_open(p);
	while (p->caller_phase != PC_DONE) {
		w = par_draw(p->n_workers);
		if (w == 0 ? par_virt_caller_turn(p, &parked, &d) :
		             par_virt_turn(p, w))
			continue;
		if (!par_virt_any(p, 1, &parked, &d)) {
			par_violation(p, "a dispatch would hang");
			return XTC_E_INTERNAL;
		}
	}
	return XTC_OK;
}

/*
 * Put a virtual pool's machines back as xtc_par_create left them when
 * the simulator was activated since they last moved, before anything
 * steps them.  Within one activation they carry from dispatch to
 * dispatch, which is what lets a worker straddle two; across two they
 * would make a run depend on the runs before it in the process (davros
 * report 51), since a pool made in one run and used in the next would
 * start with the old run's parked, late and mid-dispatch workers and
 * draw its seeded turns from there.  Restarting, and not refusing the
 * pool, keeps a long-lived pool usable: one made before a run, or kept
 * from run to run, replays each seed as a new pool would.  The counters
 * (xtc_par_stat) and the options are kept.  Called only between
 * dispatches: xtc_par_run holds `running`, and destroy refuses a
 * running pool.
 */
static void
par_virt_renew(struct xtc_par *p)
{
	struct par_worker *me;
	uint64_t act = __xtc_sim_activation();
	int i;

	if (p->sim_act == act)
		return;
	p->sim_act = act;
#if XTC_DST_BUG(XTC_DST_BUG_PAR_SIM_CARRY)
	return; /* planted bug: the new run starts from the old one's state */
#endif
	xtc_atomic_store_u64(&p->gate, 0, xtc_mo_relaxed);
	xtc_atomic_store_u32(&p->seq, 0, xtc_mo_relaxed);
	xtc_atomic_store_u32(&p->sleepers, 0, xtc_mo_relaxed);
	xtc_atomic_store_u32(&p->done_seq, 0, xtc_mo_relaxed);
	xtc_atomic_store_u32(&p->caller_parked, 0, xtc_mo_relaxed);
	/* A woken worker's delay is drawn from the last dispatch's shape. */
	p->fn = NULL;
	p->arg = NULL;
	p->n = p->chunk = p->nchunks = 0;
	p->sim_rd = 0;
	for (i = 0; i < p->n_workers; i++) {
		me = &p->w[i];
		xtc_atomic_store_u64(&me->range, 0, xtc_mo_relaxed);
		xtc_atomic_store_i32(&me->state, XTC_PAR_STATE_IDLE,
		    xtc_mo_relaxed);
		me->phase = PW_IDLE;
		me->seen = 0;
		me->chunk = me->left = 0;
		me->vdelay = me->vparked = 0;
		xtc_atomic_store_i64(&me->win_to, 0, xtc_mo_relaxed);
		me->last_gap = me->rd_at = me->rd = 0;
	}
}

/*
 * Shut the virtual workers down; 0 when a thread pool would hang: no
 * worker can move, or they keep moving without exiting.  A worker
 * needs its wake delay plus a few steps to exit, so PAR_STOP_TURNS per
 * worker is far more than any correct shutdown takes.
 */
#define PAR_STOP_TURNS (1L << 16)

static int
par_stop_virtual(struct xtc_par *p)
{
	long turns;
	int w, live;

	xtc_atomic_store_u32(&p->shutdown, 1, xtc_mo_seq_cst);
	(void)xtc_atomic_fetch_add_u32(&p->seq, 1, xtc_mo_seq_cst);
	par_wake_all(p);
	for (turns = 0; turns < PAR_STOP_TURNS * p->n_workers; turns++) {
		live = 0;
		for (w = 1; w < p->n_workers; w++)
			live += p->w[w].phase != PW_EXIT;
		if (live == 0)
			return 1;
		w = 1 + par_draw(p->n_workers - 1);
		if (!par_virt_turn(p, w) && !par_virt_any(p, 0, NULL, NULL))
			return 0;
	}
	return 0;
}

/* ---- create / destroy ---- */

/* This process's id, to tell a forked child from the pool's creator. */
static long
par_pid(void)
{
#if defined(_WIN32)
	return 0; /* no fork */
#else
	return (long)getpid();
#endif
}

static void
par_free(struct xtc_par *p)
{
	__os_aligned_free(p->w);
	__os_aligned_free(p);
}

/*
 * The lease a pool gets when its caller did not choose (contended_ns
 * 0, which is what XTC_PAR_OPTS_INIT and every opts struct from before
 * the field leave there): PAR_DFLT_CONTENDED_NS where the window can
 * tell a shared core from a stray, off where it cannot.  It can where
 * the kernel reports a thread's run delay, which is what renews a
 * lease: Linux, with /proc/thread-self/schedstat readable, probed here
 * on the creating thread.  Elsewhere there is nothing to renew a lease
 * with, and on FreeBSD the trigger did not arm even on a core shared
 * with a busy loop (0 armings in 18 runs, measured), so a window would
 * have nothing to do.  A virtual pool gets the answer a thread pool gets
 * on the same platform, without the probe (it has no threads and reads
 * its run delay from the seam), so a DST run takes the code path
 * production does.
 *
 * Note that at the default spin_ns the window barely arms anywhere: a
 * 100 us poll rarely contains a 200 us gap (no arming in 112 runs, a
 * busy loop on a pool CPU included, measured).
 */
static int64_t
par_lease_default(int virt)
{
#if defined(__linux__)
	int fd;

	if (virt)
		return PAR_DFLT_CONTENDED_NS;
	if (__os_thread_run_delay_open(&fd) == XTC_OK) {
		__os_thread_run_delay_close(fd);
		return PAR_DFLT_CONTENDED_NS;
	}
#endif
	(void)virt;
	return 0;
}

int
xtc_par_create(const xtc_par_opts_t *opts, xtc_par_t **out)
{
	static const xtc_par_opts_t dflt = XTC_PAR_OPTS_INIT;
	xtc_par_opts_t o;
	struct xtc_par *p;
	int rc, i;

	if (opts == NULL || out == NULL)
		return XTC_E_INVAL;
	if ((rc = __xtc_sized_in(&o, &dflt, sizeof o, opts,
	         offsetof(xtc_par_opts_t, n_workers) + sizeof o.n_workers)) !=
	    XTC_OK)
		return rc;
	if (o.n_workers < 1 || o.n_workers > PAR_MAX_WORKERS ||
	    o.chunks_per_worker < 0)
		return XTC_E_INVAL;
	/* The window's two options become deadlines on the pool clock: a
	 * value over PAR_MAX_NS is nonsense a caller should hear about,
	 * and unbounded it would overflow the addition. */
	if (o.contended_ns > PAR_MAX_NS || o.spin_contended_ns > PAR_MAX_NS)
		return XTC_E_INVAL;
	if (o.contended_pool != 0 && o.contended_pool != 1)
		return XTC_E_INVAL;
	if (o.qos != XTC_QOS_DEFAULT && o.qos != XTC_QOS_EFFICIENT &&
	    o.qos != XTC_QOS_PERFORMANCE)
		return XTC_E_INVAL;
	/* The policy is checked here, on the caller, so an unknown one or a
	 * platform without it is refused before any thread starts (and in
	 * a virtual pool, which starts none). */
	if ((rc = __os_thread_sched_check(o.sched)) != XTC_OK)
		return rc;
	if ((rc = __os_aligned_alloc(XTC_CACHE_LINE, sizeof *p, (void **)&p)) !=
	    XTC_OK)
		return rc;
	memset(p, 0, sizeof *p);
	if ((rc = __os_aligned_alloc(XTC_CACHE_LINE,
	         sizeof *p->w * (size_t)o.n_workers, (void **)&p->w)) !=
	    XTC_OK) {
		__os_aligned_free(p);
		return rc;
	}
	memset(p->w, 0, sizeof *p->w * (size_t)o.n_workers);
	p->n_workers = o.n_workers;
	p->cpw = o.chunks_per_worker > 0 ? o.chunks_per_worker : PAR_DFLT_CPW;
	p->spin_ns = o.spin_ns < 0 ? PAR_DFLT_SPIN_NS : o.spin_ns;
	p->spin_contended_ns = o.spin_contended_ns < 0 ?
	    p->spin_ns / PAR_CONTENDED_SPIN_DIV :
	    o.spin_contended_ns;
	p->qos = o.qos;
	p->sched = o.sched;
	p->owner_pid = par_pid();
	p->caller_phase = PC_DONE;
	(void)xtc_strlcpy(p->name, o.name != NULL ? o.name : "par",
	    sizeof p->name);
#if defined(XTC_IO_BACKEND_SIM)
	p->virt = 1;
#else
	p->virt = __xtc_sim_active();
#endif
	p->sim_act = __xtc_sim_activation();
	/* contended_ns < 0 is OFF, as 2.6 documented it; 0 the default. */
	p->contended_ns = o.contended_ns > 0 ? o.contended_ns :
	    o.contended_ns < 0 ? 0 : par_lease_default(p->virt);
	/* Decided from opts, not from the threads, so a virtual pool (which
	 * starts none) takes the scope a thread pool would. */
	p->poolwide = o.contended_pool == 1;
	for (i = 0; o.cpus != NULL && i < o.n_workers - 1; i++)
		if (o.cpus[i] >= 0)
			p->poolwide = 0;
	for (i = 0; i < p->n_workers; i++) {
		p->w[i].pool = p;
		p->w[i].id = i;
		p->w[i].cpu = -1;
		p->w[i].phase = PW_IDLE;
		p->w[i].rd_fd = -1;
	}
	if (!p->virt && (rc = par_start(p, o.cpus)) != XTC_OK) {
		par_free(p);
		return rc;
	}
	(void)__os_mutex_lock(&g_par_lock);
	p->id = ++g_par_ids;
	p->next = g_par_head;
	g_par_head = p;
	xtc_atomic_store_long(&g_par_reg_pid, p->owner_pid, xtc_mo_relaxed);
	(void)__os_mutex_unlock(&g_par_lock);
	*out = p;
	return XTC_OK;
}

/* Take p off the registry; 0 if the lock could not be had (fork). */
static int
par_unregister(struct xtc_par *p, int child)
{
	struct xtc_par **pp;

	if (child) {
		/* A thread of the parent may have held the lock at the fork,
		 * and it is not there to release it. */
		if (__os_mutex_trylock(&g_par_lock) != XTC_OK)
			return 0;
	} else {
		(void)__os_mutex_lock(&g_par_lock);
	}
	for (pp = &g_par_head; *pp != NULL; pp = &(*pp)->next)
		if (*pp == p) {
			*pp = p->next;
			break;
		}
	(void)__os_mutex_unlock(&g_par_lock);
	return 1;
}

void
xtc_par_destroy(xtc_par_t *p)
{
	int child;

	if (p == NULL)
		return;
	child = p->owner_pid != par_pid();
	if (!child && xtc_atomic_load_i32(&p->running, xtc_mo_acquire))
		XTC_PANIC("xtc_par_destroy: pool %s is running a dispatch",
		    p->name);
	if (!par_unregister(p, child))
		return; /* a forked child that cannot unlink: leak it */
	if (child) {
		/* The threads are the parent's: free without joining.  Their
		 * run-delay descriptors stay open in the child, which may have
		 * closed those numbers and reused them for something else. */
		par_free(p);
		return;
	}
	if (p->virt) {
		par_virt_renew(p);
		if (!par_stop_virtual(p))
			par_violation(p,
			    "xtc_par_destroy would hang (a "
			    "sleeping worker was never woken)");
	} else {
		par_stop(p, p->n_workers - 1);
	}
	par_free(p);
}

/* ---- the dispatch ---- */

/* Lay out the slices of a dispatch of nchunks chunks. */
static void
par_publish(struct xtc_par *p, xtc_par_fn fn, void *arg, int n, int chunk)
{
	int64_t nc;
	int i;

	p->fn = fn;
	p->arg = arg;
	p->n = n;
	p->chunk = chunk;
	p->nchunks = (int)(((int64_t)n + chunk - 1) / chunk);
	nc = p->nchunks;
	for (i = 0; i < p->n_workers; i++)
		xtc_atomic_store_u64(&p->w[i].range,
		    RANGE(nc * i / p->n_workers, nc * (i + 1) / p->n_workers),
		    xtc_mo_relaxed);
}

/* Open the gate of a new epoch and wake the sleeping workers. */
static void
par_open(struct xtc_par *p)
{
	uint32_t epoch =
	    GATE_EPOCH(xtc_atomic_load_u64(&p->gate, xtc_mo_relaxed)) + 1;

	p->caller_phase = PC_CLAIM;
	xtc_atomic_store_u64(&p->gate, (uint64_t)epoch << 32, xtc_mo_seq_cst);
	xtc_atomic_store_u32(&p->seq, epoch, xtc_mo_seq_cst);
	par_wake_all(p);
}

/* A dispatch on the pool's threads. */
static void
par_run_threads(struct xtc_par *p)
{
	uint32_t d;

	par_open(p);
	while (p->caller_phase != PC_DONE) {
		if (par_caller_step(p))
			continue;
		/* Draining: poll, then sleep until the last leaver wakes us. */
		if (par_spin(p, &p->w[0], par_drained, 0))
			continue;
		if (par_caller_park_enter(p, &d))
			(void)__os_futex_wait(&p->done_seq, d, -1);
	}
	xtc_atomic_store_i64(&p->join_ns, p->join_ns + par_now() - p->t_own,
	    xtc_mo_relaxed);
}

/*
 * The virtual workers of an abandoned dispatch finish as threads would:
 * a worker that holds a chunk runs it, and every joined worker then
 * finds the slices empty and leaves.  Seeded turns, as in a dispatch.
 */
static void
par_abandon_virtual(struct xtc_par *p)
{
	int w;

	while (!par_drained(p, 0)) {
		w = 1 + par_draw(p->n_workers - 1);
		if (!par_virt_turn(p, w) && !par_virt_any(p, 0, NULL, NULL)) {
			par_violation(p, "an abandoned dispatch would hang");
			return;
		}
	}
}

/*
 * The dispatching proc exits (xtc_exit_self) inside fn, and xtc_exit_self
 * runs this before it unwinds the proc's stack: drop the chunks nobody
 * claimed, close the gate, wait for the joined workers to leave (a
 * worker finishes the chunk it holds, while arg is still alive), and
 * free the pool for the next run.
 */
static void
par_abandon(void *arg)
{
	struct xtc_par *p = arg;
	uint32_t d;
	int i;

	for (i = 0; i < p->n_workers; i++)
		xtc_atomic_store_u64(&p->w[i].range, RANGE(0, 0),
		    xtc_mo_relaxed);
	if (p->caller_phase == PC_CLAIM && p->n_workers > 1 && p->nchunks > 1) {
		p->t_own = 0;
		(void)xtc_atomic_fetch_or_u64(&p->gate, GATE_CLOSED,
		    xtc_mo_seq_cst);
		p->caller_phase = PC_DRAIN;
	}
	if (p->virt) {
		par_abandon_virtual(p);
	} else {
		while (!par_drained(p, 0))
			if (!par_spin(p, &p->w[0], par_drained, 0) &&
			    par_caller_park_enter(p, &d))
				(void)__os_futex_wait(&p->done_seq, d, -1);
	}
	p->caller_phase = PC_DONE;
	xtc_atomic_store_ptr(&p->home, NULL, xtc_mo_relaxed);
	xtc_atomic_store_i32(&p->running, 0, xtc_mo_release);
}

/*
 * xtc_loop_destroy, before it frees any task: abandon every dispatch a
 * fiber of `loop` holds while parked inside fn (the loop was stopped
 * under it), so the pool threads leave fn while the fiber's frames, and
 * arg with them, still exist, and the pool can run again.  Unlike
 * __xtc_blocking_loop_fini, which waits for work that finishes by
 * itself, this ends the dispatch on the destroying thread: the fiber
 * never resumes to end it.  A proc's pre-unwind record goes with the
 * proc, unrun.  One pool per pass, with g_par_lock dropped: a worker
 * still in fn may call xtc_inspect_pars.
 *
 * In a forked child the inherited pools' threads are gone, so their
 * dispatches are left as they are (xtc_par_run refuses there anyway).
 * A child that made no pool returns at once, without the lock, which a
 * thread of the parent may have held at the fork.
 */
void
__xtc_par_loop_fini(xtc_loop_t *loop)
{
	struct xtc_par *p;

	if (XTC_DST_BUG(XTC_DST_BUG_PAR_LOOP_FINI))
		return; /* planted bug: the dispatch outlives the fiber */
	if (xtc_atomic_load_long(&g_par_reg_pid, xtc_mo_relaxed) != par_pid())
		return;
	for (;;) {
		(void)__os_mutex_lock(&g_par_lock);
		for (p = g_par_head; p != NULL; p = p->next)
			if (p->owner_pid == par_pid() &&
			    xtc_atomic_load_ptr(&p->home, xtc_mo_relaxed) ==
			        loop)
				break;
		if (p != NULL)
			xtc_atomic_store_ptr(&p->home, NULL, xtc_mo_relaxed);
		(void)__os_mutex_unlock(&g_par_lock);
		if (p == NULL)
			return;
		par_abandon(p);
	}
}

/*
 * Track par_abandon to run before an exit unwinds the stack.  Plant 105
 * tracks it as an ordinary record instead, which runs after the unwind,
 * with the workers still in fn on the dead frames.
 */
static int
par_track(struct xtc_par *p)
{
#if XTC_DST_BUG(XTC_DST_BUG_PAR_ABANDON_LATE)
	return xtc_proc_recovery_track(par_abandon, p);
#else
	return __xtc_proc_recovery_track_pre(par_abandon, p);
#endif
}

/*
 * Run the dispatch.  On a proc, kills are masked for its length, and a
 * pre-unwind recovery record (par_abandon) is held, so an exit inside
 * fn leaves the pool usable and a fault escalates.  The caller drops
 * the mask.
 */
static int
par_dispatch(xtc_par_t *p, xtc_par_fn fn, void *arg, int n, int chunk)
{
	int64_t t0;
	int rc = XTC_OK, c, last;

	t0 = p->virt ? 0 : par_now();
	if (p->virt)
		par_virt_renew(p);
	/* Counted at the start: an exit inside fn does not come back. */
	par_inc(&p->dispatches);
	if (__xtc_current_loop_get() != NULL)
		par_inc(&p->loop_dispatches);
	if (chunk == 0) {
		int64_t per = (int64_t)p->n_workers * p->cpw;
		chunk = (int)(((int64_t)n + per - 1) / per);
	}
	if (p->virt && p->n_workers > 1)
		par_virt_gap(p);
	par_publish(p, fn, arg, n, chunk);
	if (p->n_workers == 1 || p->nchunks == 1) {
		/* One participant or one chunk: no hand-off is worth it. */
		p->caller_phase = PC_CLAIM;
		while (par_claim(p, 0, &c, &last))
			par_run_chunk(p, 0, c);
		p->caller_phase = PC_DONE;
		par_inc(&p->inline_runs);
	} else if (p->virt) {
		rc = par_run_virtual(p);
	} else {
		par_run_threads(p);
	}
	if (!p->virt)
		xtc_atomic_store_i64(&p->run_ns, p->run_ns + par_now() - t0,
		    xtc_mo_relaxed);
	return rc;
}

int
xtc_par_run(xtc_par_t *p, xtc_par_fn fn, void *arg, int n, int chunk)
{
	xtc_task_t *t;
	int busy = 0, rc, masked, tracked;

	if (p == NULL || fn == NULL || n < 0 || chunk < 0)
		return XTC_E_INVAL;
	if (p->owner_pid != par_pid())
		return XTC_E_STATE; /* a forked child: the threads are gone */
	if (!p->virt && __xtc_sim_active())
		return XTC_E_STATE; /* threads would run outside the seed */
#if !defined(XTC_IO_BACKEND_SIM)
	if (p->virt && !__xtc_sim_active())
		return XTC_E_STATE; /* made under the simulator: no threads */
#endif
	if (!xtc_atomic_cas_i32(&p->running, &busy, 1, xtc_mo_acquire,
	        xtc_mo_relaxed))
		return XTC_E_STATE;
	if (n == 0) {
		xtc_atomic_store_i32(&p->running, 0, xtc_mo_release);
		return XTC_OK;
	}
	/* On a proc: a kill waits for the drain, an exit inside fn runs
	 * par_abandon before the unwind, and a fault inside fn escalates
	 * (a pre-unwind record is held), since a contained one would
	 * unwind the stack under the workers. */
	masked = xtc_mask_enter() == XTC_OK;
	tracked = 0;
	if (masked && !XTC_DST_BUG(XTC_DST_BUG_PAR_EXIT_WEDGE)) {
		if ((rc = par_track(p)) != XTC_OK) {
			xtc_atomic_store_i32(&p->running, 0, xtc_mo_release);
			(void)xtc_mask_leave();
			return rc;
		}
		tracked = 1;
	}
	/* A fiber's loop, for __xtc_par_loop_fini: a destroy of that loop
	 * while the fiber is parked in fn frees its stack. */
	t = __xtc_current_task();
	xtc_atomic_store_ptr(&p->home, t != NULL ? t->loop : NULL,
	    xtc_mo_relaxed);
	rc = par_dispatch(p, fn, arg, n, chunk);
	xtc_atomic_store_ptr(&p->home, NULL, xtc_mo_relaxed);
	if (tracked)
		(void)xtc_proc_recovery_untrack(par_abandon, p);
	xtc_atomic_store_i32(&p->running, 0, xtc_mo_release);
	if (masked)
		(void)xtc_mask_leave(); /* a kill that waited fires here */
	return rc;
}

/* ---- stats and inspection ---- */

int
xtc_par_stat(xtc_par_t *p, xtc_par_stat_t *out)
{
	xtc_par_stat_t s;
	struct par_worker *w;
	int i;

	if (p == NULL || !__XTC_SIZED_OUT_OK(out))
		return XTC_E_INVAL;
	memset(&s, 0, sizeof s);
	s.size = sizeof s;
	s.dispatches = xtc_atomic_load_u64(&p->dispatches, xtc_mo_relaxed);
	s.inline_runs = xtc_atomic_load_u64(&p->inline_runs, xtc_mo_relaxed);
	s.loop_dispatches =
	    xtc_atomic_load_u64(&p->loop_dispatches, xtc_mo_relaxed);
	s.caller_parks = xtc_atomic_load_u64(&p->caller_parks, xtc_mo_relaxed);
	s.preempts = xtc_atomic_load_u64(&p->preempts, xtc_mo_relaxed);
	s.windows = xtc_atomic_load_u64(&p->windows, xtc_mo_relaxed);
	s.run_ns = xtc_atomic_load_i64(&p->run_ns, xtc_mo_relaxed);
	s.join_ns = xtc_atomic_load_i64(&p->join_ns, xtc_mo_relaxed);
	for (i = 0; i < p->n_workers; i++) {
		w = &p->w[i];
		s.chunks += xtc_atomic_load_u64(&w->chunks, xtc_mo_relaxed);
		s.steals += xtc_atomic_load_u64(&w->steals, xtc_mo_relaxed);
		s.joins += xtc_atomic_load_u64(&w->joins, xtc_mo_relaxed);
		s.late += xtc_atomic_load_u64(&w->late, xtc_mo_relaxed);
		s.spin_hits +=
		    xtc_atomic_load_u64(&w->spin_hits, xtc_mo_relaxed);
		s.parks += xtc_atomic_load_u64(&w->parks, xtc_mo_relaxed);
		s.busy_ns += xtc_atomic_load_i64(&w->busy_ns, xtc_mo_relaxed);
	}
	return __xtc_sized_out(out, &s, sizeof s);
}

/* Fill one worker's snapshot (under g_par_lock). */
static void
par_info(struct xtc_par *p, int i, xtc_par_info_t *out)
{
	struct par_worker *w = &p->w[i];

	memset(out, 0, sizeof *out);
	out->size = sizeof *out;
	memcpy(out->name, p->name, sizeof out->name);
	out->pool_id = p->id;
	out->worker = i;
	out->n_workers = p->n_workers;
	out->cpu = w->cpu;
	if (i == 0)
		out->state = xtc_atomic_load_i32(&p->running, xtc_mo_relaxed) ?
		    XTC_PAR_STATE_RUNNING :
		    XTC_PAR_STATE_IDLE;
	else
		out->state = xtc_atomic_load_i32(&w->state, xtc_mo_relaxed);
	out->chunks = xtc_atomic_load_u64(&w->chunks, xtc_mo_relaxed);
	out->steals = xtc_atomic_load_u64(&w->steals, xtc_mo_relaxed);
	out->parks = xtc_atomic_load_u64(&w->parks, xtc_mo_relaxed);
	out->busy_ns = xtc_atomic_load_i64(&w->busy_ns, xtc_mo_relaxed);
}

/*
 * xtc_dump's walk: cb per worker, oldest pool last, UNDER g_par_lock and
 * without allocating (the dump may run on a corrupt heap).  cb must not
 * call into xtc_par.  Not PUBLIC; dump.c only.
 */
void
__xtc_par_walk_locked(xtc_inspect_par_fn cb, void *user)
{
	xtc_par_info_t info;
	struct xtc_par *p;
	int i;

	if (__os_mutex_trylock(&g_par_lock) != XTC_OK)
		return; /* a crash while a pool was being made: skip */
	for (p = g_par_head; p != NULL; p = p->next)
		for (i = 0; i < p->n_workers; i++) {
			par_info(p, i, &info);
			(void)cb(&info, user);
		}
	(void)__os_mutex_unlock(&g_par_lock);
}

int
xtc_inspect_pars(xtc_inspect_par_fn cb, void *user)
{
	xtc_par_info_t *buf = NULL;
	struct xtc_par *p;
	size_t n = 0, k = 0;
	int i, rc;

	if (cb == NULL)
		return XTC_E_INVAL;
	(void)__os_mutex_lock(&g_par_lock);
	for (p = g_par_head; p != NULL; p = p->next)
		n += (size_t)p->n_workers;
	if (n > 0 &&
	    (rc = __os_malloc(n * sizeof *buf, (void **)&buf)) != XTC_OK) {
		(void)__os_mutex_unlock(&g_par_lock);
		return rc;
	}
	/* The registry is newest first; show pools oldest first. */
	for (p = g_par_head; p != NULL; p = p->next)
		k += (size_t)p->n_workers;
	for (p = g_par_head; p != NULL; p = p->next) {
		k -= (size_t)p->n_workers;
		for (i = 0; i < p->n_workers; i++)
			par_info(p, i, &buf[k + (size_t)i]);
	}
	(void)__os_mutex_unlock(&g_par_lock);
	for (k = 0; k < n; k++)
		if (cb(&buf[k], user) != 0) {
			k++;
			break;
		}
	__os_free(buf);
	return (int)k;
}
