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
 *	The simulator.  A pool made in a sim build, or while the simulator
 *	is active, has no threads.  xtc_par_run then steps the caller and
 *	N-1 virtual workers through the same join, claim and leave functions
 *	on the calling thread, choosing who moves next from the run's
 *	XTC_SIM_RNG_PAR stream, and gives each virtual worker a seeded wake
 *	delay (one in eight never wakes).  So late joins, steals and the
 *	close race all happen under DST, from the seed.
 */

#include "xtc_int.h"
#include "xtc_par.h"
#include "xtc_proc.h" /* xtc_thread_register */
#include "sim_int.h"
#include "xtc_dst_inject.h"
#include "os_thread.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

#define PAR_MAX_WORKERS 1024
#define PAR_DFLT_SPIN_NS (100 * 1000)
#define PAR_DFLT_CPW 8
#define PAR_POLLS 64                /* polls between clock reads */
#define PAR_PREEMPT_NS (200 * 1000) /* a gap this long: lost the core */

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
	int n_workers;
	int cpw;
	int virt; /* no threads (simulator) */
	int64_t spin_ns;
	uint32_t started; /* futex: threads up */
	char name[XTC_PAR_NAME_MAX];
	uint64_t id;
	/* The caller's counters (it is worker 0 for chunks and steals). */
	uint64_t dispatches;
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

/* Count one on a counter only its owner writes (readers: stats). */
static void
par_inc(uint64_t *c)
{
	xtc_atomic_store_u64(c, xtc_atomic_load_u64(c, xtc_mo_relaxed) + 1,
	    xtc_mo_relaxed);
}

/* ---- the protocol: join, claim, leave ---- */

/* Join epoch `epoch` if its gate is still open; 1 if joined. */
static int
par_join(struct xtc_par *p, uint32_t epoch)
{
	uint64_t g = xtc_atomic_load_u64(&p->gate, xtc_mo_relaxed);

	for (;;) {
		if (GATE_EPOCH(g) != epoch || (g & GATE_CLOSED))
			return 0;
		if (xtc_atomic_cas_weak_u64(&p->gate, &g, g + 1, xtc_mo_acquire,
		        xtc_mo_relaxed))
			return 1;
	}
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
		__os_futex_wake(&p->done_seq, 1);
	}
}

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
 * A joined pool thread's dispatch: claim and run until no chunk is
 * left, then leave.  Returns with the thread no longer counted.
 */
static void
par_work(struct xtc_par *p, int w)
{
	int c, last;

	while (par_claim(p, w, &c, &last)) {
#if XTC_DST_BUG(XTC_DST_BUG_PAR_LEAVE_EARLY)
		/* planted bug: leave once the own slice is empty, before the
		 * chunk just taken has run */
		if (last) {
			par_leave(p);
			par_run_chunk(p, w, c);
			return;
		}
#endif
		par_run_chunk(p, w, c);
	}
	par_leave(p);
}

/* ---- waiting ---- */

static int64_t
par_now(void)
{
	int64_t t = 0;

	(void)__os_clock_mono(&t);
	return t;
}

/*
 * Poll until done(p, arg) or the spin budget passes; 1 if it holds.
 * The clock is read every PAR_POLLS polls; a gap of PAR_PREEMPT_NS
 * between two reads means the thread lost its core to something else,
 * and it stops polling (a thread that sleeps quickly is the one the
 * kernel runs soon after a wake).
 */
static int
par_spin(struct xtc_par *p, int (*done)(struct xtc_par *, uint32_t),
    uint32_t arg)
{
	int64_t now, end, t;
	int i;

	if (done(p, arg))
		return 1;
	if (p->spin_ns <= 0)
		return 0;
	now = par_now();
	end = now + p->spin_ns;
	for (;;) {
		for (i = 0; i < PAR_POLLS; i++) {
			if (done(p, arg))
				return 1;
			XTC_CPU_RELAX();
		}
		t = par_now();
		if (t - now > PAR_PREEMPT_NS || t >= end)
			return done(p, arg);
		now = t;
	}
}

/*
 * The two sleep hand-offs are store-buffer (Dekker) pairs:
 *
 *   worker:  RMW sleepers += 1;      then load seq (par_moved)
 *   caller:  store seq = new epoch;  then load sleepers (par_open)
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

/* Wait (poll, then sleep) for a dispatch after `seen`; 1 if it was
 * found while polling. */
static int
par_wait_dispatch(struct xtc_par *p, struct par_worker *me, uint32_t seen)
{
	if (par_spin(p, par_moved, seen))
		return 1;
	xtc_atomic_store_i32(&me->state, XTC_PAR_PARKED, xtc_mo_relaxed);
	while (!par_moved(p, seen)) {
		(void)xtc_atomic_fetch_add_u32(&p->sleepers, 1, xtc_mo_seq_cst);
		if (!par_moved(p, seen)) {
			par_inc(&me->parks);
			(void)__os_futex_wait(&p->seq, seen, -1);
		}
		(void)xtc_atomic_fetch_sub_u32(&p->sleepers, 1, xtc_mo_seq_cst);
	}
	return 0;
}

/* The caller: wait for the joined threads to leave the closed gate. */
static void
par_wait_drained(struct xtc_par *p)
{
	uint32_t d;

	if (par_spin(p, par_drained, 0))
		return;
	for (;;) {
		d = xtc_atomic_load_u32(&p->done_seq, xtc_mo_seq_cst);
		xtc_atomic_store_u32(&p->caller_parked, 1, xtc_mo_seq_cst);
		if (par_drained(p, 0)) {
			/* A leaver may have seen the flag and bumped done_seq
			 * anyway: harmless, every sleep re-tests. */
			xtc_atomic_store_u32(&p->caller_parked, 0,
			    xtc_mo_seq_cst);
			return;
		}
		par_inc(&p->caller_parks);
		(void)__os_futex_wait(&p->done_seq, d, -1);
	}
}

/* ---- the pool threads ---- */

static void *
par_thread(void *arg)
{
	struct par_worker *me = arg;
	struct xtc_par *p = me->pool;
	char nm[XTC_PAR_NAME_MAX + 8];
	uint32_t seen = 0;
	int64_t t0;

	(void)snprintf(nm, sizeof nm, "%s/%d", p->name, me->id);
	(void)__os_thread_setname(nm);
	(void)xtc_thread_register(nm, NULL);
	me->pin_rc = me->cpu >= 0 ? __os_thread_set_cpus(&me->cpu, 1) : XTC_OK;
	(void)xtc_atomic_fetch_add_u32(&p->started, 1, xtc_mo_seq_cst);
	__os_futex_wake(&p->started, INT_MAX);
	for (;;) {
		xtc_atomic_store_i32(&me->state, XTC_PAR_IDLE, xtc_mo_relaxed);
		if (par_wait_dispatch(p, me, seen))
			par_inc(&me->spin_hits);
		if (xtc_atomic_load_u32(&p->shutdown, xtc_mo_acquire))
			return NULL;
		seen = xtc_atomic_load_u32(&p->seq, xtc_mo_acquire);
		if (!par_join(p, seen)) {
			par_inc(&me->late);
			continue;
		}
		xtc_atomic_store_i32(&me->state, XTC_PAR_RUNNING,
		    xtc_mo_relaxed);
		par_inc(&me->joins);
		t0 = par_now();
		par_work(p, me->id);
		xtc_atomic_store_i64(&me->busy_ns, me->busy_ns + par_now() - t0,
		    xtc_mo_relaxed);
	}
}

/* Stop and join the first `started` threads. */
static void
par_stop(struct xtc_par *p, int started)
{
	int i;

	xtc_atomic_store_u32(&p->shutdown, 1, xtc_mo_seq_cst);
	(void)xtc_atomic_fetch_add_u32(&p->seq, 1, xtc_mo_seq_cst);
	__os_futex_wake(&p->seq, INT_MAX);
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

/* ---- create / destroy ---- */

static void
par_free(struct xtc_par *p)
{
	__os_aligned_free(p->w);
	__os_aligned_free(p);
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
	(void)xtc_strlcpy(p->name, o.name != NULL ? o.name : "par",
	    sizeof p->name);
#if defined(XTC_IO_BACKEND_SIM)
	p->virt = 1;
#else
	p->virt = __xtc_sim_active();
#endif
	for (i = 0; i < p->n_workers; i++) {
		p->w[i].pool = p;
		p->w[i].id = i;
		p->w[i].cpu = -1;
	}
	if (!p->virt && (rc = par_start(p, o.cpus)) != XTC_OK) {
		par_free(p);
		return rc;
	}
	(void)__os_mutex_lock(&g_par_lock);
	p->id = ++g_par_ids;
	p->next = g_par_head;
	g_par_head = p;
	(void)__os_mutex_unlock(&g_par_lock);
	*out = p;
	return XTC_OK;
}

void
xtc_par_destroy(xtc_par_t *p)
{
	struct xtc_par **pp;

	if (p == NULL)
		return;
	(void)__os_mutex_lock(&g_par_lock);
	for (pp = &g_par_head; *pp != NULL; pp = &(*pp)->next)
		if (*pp == p) {
			*pp = p->next;
			break;
		}
	(void)__os_mutex_unlock(&g_par_lock);
	if (!p->virt)
		par_stop(p, p->n_workers - 1);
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

/* Open the gate of a new epoch and wake the sleeping threads. */
static void
par_open(struct xtc_par *p)
{
	uint32_t epoch =
	    GATE_EPOCH(xtc_atomic_load_u64(&p->gate, xtc_mo_relaxed)) + 1;

	xtc_atomic_store_u64(&p->gate, (uint64_t)epoch << 32, xtc_mo_seq_cst);
	xtc_atomic_store_u32(&p->seq, epoch, xtc_mo_seq_cst);
	if (xtc_atomic_load_u32(&p->sleepers, xtc_mo_seq_cst) > 0)
		__os_futex_wake(&p->seq, INT_MAX);
}

/* The caller's share: run chunks as worker 0 until none is left. */
static void
par_caller_work(struct xtc_par *p)
{
	int c, last;

	while (par_claim(p, 0, &c, &last))
		par_run_chunk(p, 0, c);
}

/* A dispatch on the pool's threads. */
static void
par_run_threads(struct xtc_par *p)
{
	int64_t t_own;

	par_open(p);
	par_caller_work(p);
	t_own = par_now();
	(void)xtc_atomic_fetch_or_u64(&p->gate, GATE_CLOSED, xtc_mo_seq_cst);
	par_wait_drained(p);
	xtc_atomic_store_i64(&p->join_ns, p->join_ns + par_now() - t_own,
	    xtc_mo_relaxed);
}

/*
 * A virtual worker of a simulated dispatch: how many of its steps pass
 * before it wakes (-1: never), and where it is.
 */
enum { PV_ASLEEP, PV_CLAIM, PV_RUN, PV_DONE };
struct par_virt {
	int delay;
	int phase;
	int chunk;
	int left; /* left the gate before running `chunk` (plant 100) */
};

/* A uniform draw in [0, bound): the run's seed, or 0 off a run. */
static int
par_draw(int bound)
{
	if (!__xtc_sim_active() || bound <= 1)
		return 0;
	return (int)__xtc_sim_rng_range(XTC_SIM_RNG_PAR, (uint64_t)bound);
}

/* One step of virtual worker w (>= 1). */
static void
par_virt_step(struct xtc_par *p, struct par_virt *v, int w, uint32_t epoch)
{
	int last;

	switch (v->phase) {
	case PV_ASLEEP:
		if (v->delay-- > 0)
			return;
		if (!par_join(p, epoch)) {
			par_inc(&p->w[w].late);
			v->phase = PV_DONE;
			return;
		}
		par_inc(&p->w[w].joins);
		v->phase = PV_CLAIM;
		return;
	case PV_CLAIM:
		if (!par_claim(p, w, &v->chunk, &last)) {
			par_leave(p);
			v->phase = PV_DONE;
			return;
		}
		v->phase = PV_RUN;
#if XTC_DST_BUG(XTC_DST_BUG_PAR_LEAVE_EARLY)
		/* planted bug: as par_work */
		if (last) {
			par_leave(p);
			v->left = 1;
		}
#endif
		return;
	case PV_RUN:
		par_run_chunk(p, w, v->chunk);
		v->phase = v->left ? PV_DONE : PV_CLAIM;
		return;
	default:
		return;
	}
}

/*
 * A dispatch under the simulator: the caller (worker 0) and N-1 virtual
 * workers take seeded turns on this thread.  The caller claims and runs
 * one chunk per turn; once none is left it closes the gate, and the
 * dispatch ends when the joined workers have left.  Workers still
 * asleep then wake late.
 */
static int
par_run_virtual(struct xtc_par *p)
{
	struct par_virt *v;
	uint32_t epoch;
	int w, rc, caller_closed = 0, c, last;

	if ((rc = __os_calloc((size_t)p->n_workers, sizeof *v, (void **)&v)) !=
	    XTC_OK)
		return rc;
	for (w = 1; w < p->n_workers; w++)
		v[w].delay =
		    par_draw(8) == 0 ? INT_MAX : par_draw(2 * p->nchunks + 2);
	par_open(p);
	epoch = GATE_EPOCH(xtc_atomic_load_u64(&p->gate, xtc_mo_relaxed));
	while (!caller_closed || !par_drained(p, 0)) {
		w = par_draw(p->n_workers);
		if (w == 0) {
			if (caller_closed)
				continue;
			if (par_claim(p, 0, &c, &last))
				par_run_chunk(p, 0, c);
			else {
				(void)xtc_atomic_fetch_or_u64(&p->gate,
				    GATE_CLOSED, xtc_mo_seq_cst);
				caller_closed = 1;
			}
			continue;
		}
		par_virt_step(p, &v[w], w, epoch);
	}
	for (w = 1; w < p->n_workers; w++)
		if (v[w].phase == PV_ASLEEP)
			par_inc(&p->w[w].late);
	__os_free(v);
	return XTC_OK;
}

int
xtc_par_run(xtc_par_t *p, xtc_par_fn fn, void *arg, int n, int chunk)
{
	int64_t t0;
	int busy = 0, rc = XTC_OK, c, last;

	if (p == NULL || fn == NULL || n < 0 || chunk < 0)
		return XTC_E_INVAL;
	if (!p->virt && __xtc_sim_active())
		return XTC_E_STATE; /* threads would run outside the seed */
	if (!xtc_atomic_cas_i32(&p->running, &busy, 1, xtc_mo_acquire,
	        xtc_mo_relaxed))
		return XTC_E_STATE;
	if (n == 0) {
		xtc_atomic_store_i32(&p->running, 0, xtc_mo_release);
		return XTC_OK;
	}
	t0 = p->virt ? 0 : par_now();
	if (chunk == 0) {
		int64_t per = (int64_t)p->n_workers * p->cpw;
		chunk = (int)(((int64_t)n + per - 1) / per);
	}
	par_publish(p, fn, arg, n, chunk);
	if (p->n_workers == 1 || p->nchunks == 1) {
		/* One participant or one chunk: no hand-off is worth it. */
		while (par_claim(p, 0, &c, &last))
			par_run_chunk(p, 0, c);
		par_inc(&p->inline_runs);
	} else if (p->virt) {
		rc = par_run_virtual(p);
	} else {
		par_run_threads(p);
	}
	par_inc(&p->dispatches);
	if (!p->virt)
		xtc_atomic_store_i64(&p->run_ns, p->run_ns + par_now() - t0,
		    xtc_mo_relaxed);
	xtc_atomic_store_i32(&p->running, 0, xtc_mo_release);
	return rc;
}

/* ---- stats and inspection ---- */

int
xtc_par_stats(xtc_par_t *p, xtc_par_stats_t *out)
{
	xtc_par_stats_t s;
	struct par_worker *w;
	int i;

	if (p == NULL || !__XTC_SIZED_OUT_OK(out))
		return XTC_E_INVAL;
	memset(&s, 0, sizeof s);
	s.size = sizeof s;
	s.dispatches = xtc_atomic_load_u64(&p->dispatches, xtc_mo_relaxed);
	s.inline_runs = xtc_atomic_load_u64(&p->inline_runs, xtc_mo_relaxed);
	s.caller_parks = xtc_atomic_load_u64(&p->caller_parks, xtc_mo_relaxed);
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
		    XTC_PAR_RUNNING :
		    XTC_PAR_IDLE;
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
