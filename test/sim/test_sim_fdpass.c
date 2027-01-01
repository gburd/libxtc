/*
 * test_sim_fdpass -- DST of the ENVELOPE's fd ownership (report 27).
 *
 * The xtc_xproc channel itself is not sim-reachable: xtc_osproc_spawn
 * declines a control socket under the simulator (no real fork, no real
 * socketpair), which is the same reason the native AIO backends and the
 * thread pool are not DST-reachable.  But the piece that decides whether
 * a passed descriptor LEAKS is not in the channel at all -- it is in the
 * envelope (src/ptc/proc.c), and that is ordinary in-process code the
 * simulator drives completely.
 *
 * So this test puts fd-carrying messages into mailboxes directly, the way
 * the relays do (__xtc_send_owned_fd, the internal delivery call), under
 * the seeded scheduler, and checks the one invariant that matters: a
 * descriptor is open afterwards if and only if a receiver TOOK ownership
 * of it.  Every other outcome -- a plain xtc_recv, an out_info too small
 * to hold the field, a refused send, a receiver that exits with the
 * message still queued, a loop torn down with mailboxes full -- must
 * leave none open.
 *
 * Per seed, on a 3-loop executor, with the mix of cases chosen by the
 * run's RNG:
 *
 *   TAKE    the receiver takes the message through xtc_recv_match_info with
 *           a full-size out_info, so the fd is ITS, and it must be
 *           readable (the sender wrote a byte through the other end).
 *   PLAIN   the receiver takes it with xtc_recv, which cannot be told
 *           about a descriptor: the library must close it.
 *   NARROW  the receiver uses an out_info sized as the 2.4 struct was
 *           (48 bytes, no fd field), which must behave exactly as PLAIN:
 *           a caller that cannot SEE the field does not get the fd.
 *   ABANDON the receiver exits without receiving, so the mailbox drain
 *           closes what is queued.
 *   FULL    the mailbox is at its cap, so the delivery is refused and the
 *           SENDER still owns the fd (it closes it itself).
 *
 * The invariant is checked by counting the process's open descriptors
 * (/proc/self/fd where it exists, else an fcntl scan) before and after,
 * and by pipe-identity: a taken fd must still name the sender's pipe.
 * Every seed runs twice and must replay (the case mix, the per-case
 * verdicts, the final count).
 *
 * Planted bugs (src/inc/xtc_dst_inject.h):
 *   192 FDPASS_PLAIN_RECV_LEAK  __env_free forgets the descriptor, so
 *                               PLAIN and NARROW leak one each.
 *   193 FDPASS_MBOX_DRAIN_LEAK  a dying proc's mailbox drain frees its
 *                               envelopes without closing their
 *                               descriptors, so ABANDON leaks.
 *   194 FDPASS_REJECT_CLOSES    a refused delivery CLOSES the fd instead
 *                               of detaching it, so FULL's sender closes
 *                               an fd the library already closed -- a
 *                               double close, which with a reused number
 *                               closes an unrelated descriptor.
 *   195 FDPASS_NARROW_OWNS      an out_info too small to hold the field
 *                               is given the fd anyway, so a 2.4 caller
 *                               is handed a descriptor it cannot see and
 *                               will never close: NARROW leaks.
 *
 * Usage: test_sim_fdpass [base [count]]
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "xtc.h"
#include "xtc_exec.h"
#include "xtc_fs.h"
#include "xtc_proc.h"
#include "xtc_sim.h"

/* The relays' delivery call (src/ptc/proc.c, declared in proc_int.h).
 * Declared here rather than including the internal header, as the other
 * sim tests that reach an internal entry point do. */
int __xtc_send_owned_fd(xtc_pid_t to, void *buf, size_t size, int fd,
    int fd_sock, int kind);

#define N_LOOPS   3
#define N_CASES   5
#define MS (1000LL * 1000)

/* The 2.4 xtc_msg_info_t ended after data_size, at 48 bytes: what a
 * caller built against that library passes as its out_info.  Spelled as
 * the offset of our fd field so it cannot drift if the struct changes. */
#define MSG_INFO_2_4_SIZE  offsetof(xtc_msg_info_t, fd)

enum fd_case { C_TAKE, C_PLAIN, C_NARROW, C_ABANDON, C_FULL };

static const char *const case_name[N_CASES] = {
	"TAKE", "PLAIN", "NARROW", "ABANDON", "FULL"
};

struct fd_case_state {
	enum fd_case kind;
	int pipe_w;        /* the sender's end: it keeps this */
	int sent_fd;       /* what was handed to the delivery */
	int send_rc;
	int took_fd;       /* the fd the receiver was given, or -1 */
	int read_ok;       /* a taken fd still names the sender's pipe */
	int still_live;    /* C_FULL: a refused send left the fd ours */
	int verdict;       /* 1 = this case behaved as contracted */
};

struct run {
	xtc_exec_t *e;
	struct fd_case_state c[N_CASES];
	int n_cases;
	int fd_before;
	int fd_after;
	int done;
	uint64_t hash;     /* the replay check: case mix + verdicts */
};

static struct run g_r;

/* How many descriptors this process has open. */
static int
fd_count(void)
{
	int n = 0;
	int fd;

#if defined(__linux__) || defined(__sun)
	xtc_fs_dir_t *d = NULL;
	const char *name = NULL;
	if (xtc_fs_dir_open("/proc/self/fd", &d) == XTC_OK) {
		while (xtc_fs_dir_next(d, &name) == XTC_OK && name != NULL)
			if (name[0] != '.')
				n++;
		xtc_fs_dir_close(d);
		return n;
	}
#endif
	for (fd = 0; fd < 1024; fd++)
		if (fcntl(fd, F_GETFD) >= 0)
			n++;
	return n;
}

/* Fold a value into the run's replay hash. */
static void
hash_in(uint64_t v)
{
	g_r.hash = (g_r.hash ^ v) * 0x100000001B3ull;
}

/*
 * The receiver for one case.  Its arg is its case; it takes the message
 * the way its case prescribes and records what it was given.
 */
static void
receiver(void *arg)
{
	struct fd_case_state *c = arg;
	void *m = NULL;
	size_t n = 0;

	c->took_fd = -1;
	switch (c->kind) {
	case C_TAKE: {
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi, 50 * MS) ==
		    XTC_OK) {
			c->took_fd = mi.fd;
			if (m) xtc_free(m);
		}
		break;
	}
	case C_NARROW: {
		/* A 2.4-sized out_info: the library may write only the
		 * fields that fit, and must NOT hand over a descriptor the
		 * caller has no field to read. */
		union {
			xtc_msg_info_t mi;
			unsigned char raw[sizeof(xtc_msg_info_t)];
		} u;
		memset(&u, 0, sizeof u);
		u.mi.size = MSG_INFO_2_4_SIZE;
		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &u.mi,
		    50 * MS) == XTC_OK) {
			if (m) xtc_free(m);
		}
		break;
	}
	case C_PLAIN:
	case C_FULL:
		/* A receive that cannot be told about a descriptor at all.
		 * (C_FULL's delivery was refused, so there may be nothing
		 * here; the timeout is the point.) */
		if (xtc_recv(&m, &n, 50 * MS) == XTC_OK && m)
			xtc_free(m);
		break;
	case C_ABANDON:
		/*
		 * Never receive -- but stay alive long enough for the
		 * delivery to be QUEUED, then exit with it sitting there, so
		 * the mailbox drain is what has to close the descriptor.
		 * Exiting at once instead (which this case did at first)
		 * makes the delivery fail outright with XTC_E_INVAL: there
		 * is then no queued message, nothing for the drain to leak,
		 * and the case cannot catch planted bug 193.
		 */
		(void)xtc_proc_sleep(30 * MS);
		break;
	}
	g_r.done++;
}

/* A receiver whose mailbox is already full, for C_FULL: it fills its own
 * mailbox and then does not read, so the fd delivery is refused. */
static void
full_receiver(void *arg)
{
	struct fd_case_state *c = arg;
	char byte = 'x';
	int i;

	/* cap is 1 (set at spawn), so one message fills it. */
	for (i = 0; i < 4; i++)
		(void)xtc_send(xtc_self(), &byte, 1);
	(void)xtc_proc_sleep(40 * MS);   /* stay alive while we deliver */
	g_r.done++;
	(void)c;
}

/*
 * The driver: for each case make a pipe, deliver its read end to a
 * receiver spawned on a seeded loop, and record what happened.  Runs as a
 * proc so the deliveries are ordered by the seeded scheduler.
 */
static void
driver(void *arg)
{
	struct run *r = arg;
	xtc_pid_t rp[N_CASES];
	int k;

	/* The case ORDER is the seed's, so different seeds interleave the
	 * deliveries differently.  Drawn here, inside the run, because a
	 * draw outside one is not part of the replayed stream. */
	for (k = r->n_cases - 1; k > 0; k--) {
		int j = (int)xtc_sim_rand((unsigned)(k + 1));
		enum fd_case t = r->c[k].kind;
		r->c[k].kind = r->c[j].kind;
		r->c[j].kind = t;
	}
	for (k = 0; k < r->n_cases; k++) {
		struct fd_case_state *c = &r->c[k];
		xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
		int pfd[2];
		void *payload = NULL;

		c->pipe_w = -1;
		c->sent_fd = -1;
		c->took_fd = -1;
		if (pipe(pfd) != 0)
			continue;
		c->pipe_w = pfd[1];
		c->sent_fd = pfd[0];
		if (c->kind == C_FULL) {
			po.mailbox_cap = 1;
			(void)xtc_proc_spawn(xtc_exec_loop(r->e,
			    (int)xtc_sim_rand(N_LOOPS)), full_receiver, c, &po,
			    &rp[k]);
		} else {
			(void)xtc_proc_spawn(xtc_exec_loop(r->e,
			    (int)xtc_sim_rand(N_LOOPS)), receiver, c, NULL,
			    &rp[k]);
		}
		/* Let the receiver reach its receive (or fill its mailbox)
		 * before the delivery, so the case is the one we meant. */
		(void)xtc_proc_sleep((int64_t)(1 + xtc_sim_rand(4)) * MS);
		/* Put a byte in the pipe BEFORE handing the read end over,
		 * so a receiver that owns the fd can prove it still names
		 * this pipe.  Before, not after: every case but C_TAKE has
		 * the read end closed by the library, and writing into a
		 * pipe with no reader raises SIGPIPE (it killed this test
		 * outright the first time). */
		if (write(c->pipe_w, "x", 1) != 1)
			continue;
		/* The payload is an owned block, as a relay's frame is. */
		if ((payload = xtc_malloc(4)) == NULL)
			continue;
		memcpy(payload, "r27", 4);
		c->send_rc =
		    __xtc_send_owned_fd(rp[k], payload, 4, c->sent_fd, 0, 0);
		if (c->send_rc != XTC_OK) {
			/*
			 * Refused: both the buffer and the descriptor are
			 * still OURS.  Test that the descriptor is still live
			 * BEFORE closing it: a library that closed it on the
			 * refusal (planted bug 194) leaves us about to close
			 * it a second time, and a double close of a number the
			 * kernel has reused takes an unrelated descriptor with
			 * it.  A before/after count cannot see that -- the
			 * number is free either way -- so this is the only
			 * check that catches it.
			 */
			c->still_live = fcntl(c->sent_fd, F_GETFD) >= 0;
			xtc_free(payload);
			if (c->still_live)
				(void)xtc_fs_close(c->sent_fd);
			c->sent_fd = -1;
		}
	}
	/* Wait for every receiver to finish (or abandon). */
	for (k = 0; k < 60 && g_r.done < r->n_cases; k++)
		(void)xtc_proc_sleep(10 * MS);
	/* Now judge each case, and release what the TAKE receiver handed
	 * back to us by leaving it open. */
	for (k = 0; k < r->n_cases; k++) {
		struct fd_case_state *c = &r->c[k];
		switch (c->kind) {
		case C_TAKE:
			/* Owned by the receiver: it must have been given a
			 * live descriptor naming our pipe. */
			if (c->took_fd >= 0) {
				char b = 0;
				c->read_ok = read(c->took_fd, &b, 1) == 1 &&
				    b == 'x';
				(void)xtc_fs_close(c->took_fd);
			}
			c->verdict = c->took_fd >= 0 && c->read_ok;
			break;
		case C_PLAIN:
		case C_NARROW:
		case C_ABANDON:
			/* The library closed it: nothing was handed over, and
			 * the count check below proves it did not leak. */
			c->verdict = c->took_fd < 0;
			break;
		case C_FULL:
			/* Refused, and the descriptor was still ours to
			 * close when it came back. */
			c->verdict = c->send_rc != XTC_OK && c->still_live;
			break;
		}
		if (c->pipe_w >= 0)
			(void)xtc_fs_close(c->pipe_w);
		hash_in((uint64_t)c->kind);
		hash_in((uint64_t)c->verdict);
	}
	r->done = -1;   /* the driver is finished */
}

/*
 * One seeded run.  Returns 0 when every case held and nothing leaked,
 * with the replay digest in *out_hash; else 1, with the first violated
 * property named in `why`.
 */
static int
run_once(uint64_t seed, uint64_t *out_hash, char *why, size_t whysz)
{
	int k, rc;

	memset(&g_r, 0, sizeof g_r);
	g_r.hash = 0xcbf29ce484222325ull;
	g_r.n_cases = N_CASES;
	for (k = 0; k < N_CASES; k++)
		g_r.c[k].kind = (enum fd_case)k;

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS },
	    &g_r.e) != XTC_OK) {
		(void)snprintf(why, whysz, "exec_create failed");
		return 1;
	}
	g_r.fd_before = fd_count();
	(void)xtc_proc_spawn(xtc_exec_loop(g_r.e, 0), driver, &g_r, NULL,
	    NULL);
	rc = xtc_sim_exec_run(g_r.e, seed, 2000000);
	hash_in(xtc_sim_state_hash(g_r.e));
	xtc_exec_destroy(g_r.e);
	g_r.e = NULL;
	g_r.fd_after = fd_count();

	for (k = 0; k < N_CASES; k++)
		if (!g_r.c[k].verdict) {
			(void)snprintf(why, whysz, "case %s did not hold",
			    case_name[g_r.c[k].kind]);
			return 1;
		}
	/*
	 * THE invariant: a descriptor is open after the run only if a
	 * receiver took ownership of it, and the driver closed every one it
	 * was handed, so the count must return to where it started.  A
	 * library that forgot one close shows up here and nowhere else.
	 */
	if (g_r.fd_after != g_r.fd_before) {
		(void)snprintf(why, whysz,
		    "leaked %d descriptor(s): %d -> %d",
		    g_r.fd_after - g_r.fd_before, g_r.fd_before,
		    g_r.fd_after);
		return 1;
	}
	if (rc != XTC_OK) {
		(void)snprintf(why, whysz, "the run did not quiesce (rc=%d)",
		    rc);
		return 1;
	}
	*out_hash = g_r.hash;
	return 0;
}

int
main(int argc, char **argv)
{
	uint64_t base = argc > 1 ? strtoull(argv[1], NULL, 0) : 0;
	long count = argc > 2 ? strtol(argv[2], NULL, 0) : 24;
	long s;
	int fails = 0;

	printf("== envelope fd ownership DST: %ld seeds from base %llu ==\n",
	    count, (unsigned long long)base);
	for (s = 0; s < count; s++) {
		uint64_t seed = 0x9E3779B97F4A7C15ull * (base + (uint64_t)s + 1);
		uint64_t h1 = 0, h2 = 0;
		char why[160] = "";

		if (run_once(seed, &h1, why, sizeof why) != 0) {
			printf("  seed offset %ld (0x%016llx): FAIL %s\n",
			    base + s, (unsigned long long)seed, why);
			fails++;
			continue;
		}
		/* Replay: the same seed must produce the same case order and
		 * the same verdicts, which is what makes a failure above a
		 * reproducer rather than an anecdote. */
		if (run_once(seed, &h2, why, sizeof why) != 0) {
			printf("  seed offset %ld: FAIL on replay: %s\n",
			    base + s, why);
			fails++;
			continue;
		}
		if (h1 != h2) {
			printf("  seed offset %ld: FAIL replay diverged "
			    "(%016llx vs %016llx)\n", base + s,
			    (unsigned long long)h1, (unsigned long long)h2);
			fails++;
		}
	}
	if (fails == 0)
		printf("OK: envelope fd ownership DST -- %ld seeds x %d cases "
		    "(take, plain recv, a 2.4-sized out_info, abandoned, "
		    "refused): a descriptor survives only where a receiver "
		    "took it, all replay\n", count, N_CASES);
	return fails != 0;
}
