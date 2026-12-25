/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/sim/test_sim_netbatch.c
 *	xtc_net_sendfile, xtc_net_send_zc and xtc_net_udp_sendn/_recvn
 *	under the simulator, which runs all of them as copies: sendfile
 *	reads the file through xtc_aio_pread (so the sim's seeded short
 *	reads and its completion latency reach it), send_zc is a copying
 *	send, and the UDP batches move one datagram per system call.
 *
 *	Per seed, on one loop, over socketpairs (real kernel sockets,
 *	with small buffers, so the writers fill them and park):
 *	  FILE   a sender proc streams a seeded-size range of a file with
 *	         xtc_net_sendfile while a reader proc drains the other end;
 *	         the reader must get exactly the range, byte for byte.  The
 *	         file read takes seeded short transfers.
 *	  ZC     the sender then sends a block with xtc_net_send_zc and
 *	         overwrites it at once; the reader must see the block.
 *	  DGRAM  a client sends a seeded number of datagrams with
 *	         xtc_net_udp_sendn in seeded batch sizes; the server takes
 *	         them with xtc_net_udp_recvn in seeded batch sizes and must
 *	         see each one once, in order, with its own length and bytes.
 *	  REPLAY the same seed gives the same counts and the same batch
 *	         boundaries.
 *
 *	Planted bugs (src/inc/xtc_dst_inject.h):
 *	  266 SENDFILE_SHORT_EOF  a short file read taken for the end of the
 *	                          file: "sendfile sent"
 *	  267 RECVN_COUNT_ALL     recvn counts datagrams it did not receive:
 *	                          "recvn reported"
 *
 *	usage: test_sim_netbatch [base [count]]   (default 0 32)
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "xtc.h"
#include "xtc_exec.h"
#include "xtc_net.h"
#include "xtc_proc.h"
#include "xtc_sim.h"

#define FILE_SZ   (200 * 1024)
#define ZC_SZ     (96 * 1024)
#define DG_MAX    64          /* datagrams per seed, at most */
#define DG_BATCH  16

static char g_path[600];
static int g_file = -1;
static int g_bad;

/* One run's inputs, drawn from the seed before the run, and its trace. */
static struct {
	int64_t  off;
	size_t   len;
	int      n_dg;
	int      sbatch[DG_MAX], rbatch[DG_MAX];
	int      tcp[2], udp[2];
	xtc_pid_t tcp_tx, udp_tx;   /* the writers, which the readers wake */
	/* results */
	int      sf_rc, zc_rc, sn_rc, rn_rc;
	size_t   sf_n, got, bad, dg_got, dg_bad;
	int      batches;
	uint64_t trace;    /* the recvn batch boundaries, hashed */
} g;

#define FAILF(...) do { printf("  FAIL: " __VA_ARGS__); printf("\n"); \
	g_bad++; } while (0)

static uint8_t
file_byte(size_t i)
{
	return (uint8_t)(i * 7u + (i >> 9));
}

/* The bytes of the range the file holds: it may run past the end. */
static size_t
file_part(void)
{
	return (size_t)g.off + g.len > FILE_SZ ? FILE_SZ - (size_t)g.off :
	    g.len;
}

static void
tcp_sender(void *arg)
{
	static uint8_t block[ZC_SZ];
	size_t n = 0;
	(void)arg;
	g.sf_rc = xtc_net_sendfile(g.tcp[0], g_file, g.off, g.len, &g.sf_n);
	memset(block, 'z', sizeof block);
	g.zc_rc = xtc_net_send_zc(g.tcp[0], block, sizeof block, &n);
	memset(block, '!', sizeof block);
	(void)shutdown(g.tcp[0], SHUT_WR);
}

static void
tcp_reader(void *arg)
{
	static uint8_t buf[8192];
	size_t i, want;
	(void)arg;
	for (;;) {
		ssize_t r = recv(g.tcp[1], buf, sizeof buf, 0);
		if (r == 0)
			return;
		if (r < 0) {
			(void)xtc_proc_sleep(20000);   /* 20 us, virtual */
			continue;
		}
		for (i = 0; i < (size_t)r; i++) {
			size_t at = g.got + i;
			want = at < file_part() ? file_byte((size_t)g.off + at) :
			    'z';
			g.bad += buf[i] != want;
		}
		g.got += (size_t)r;
		(void)xtc_proc_wake(g.tcp_tx);
	}
}

static void
dg_client(void *arg)
{
	xtc_net_dgram_t d[DG_BATCH];
	xtc_net_dgram_t init = XTC_NET_DGRAM_INIT;
	static uint8_t pay[DG_MAX][40];
	size_t n;
	int k = 0, b = 0, i;
	(void)arg;
	while (k < g.n_dg) {
		int m = g.sbatch[b++];
		if (m > g.n_dg - k)
			m = g.n_dg - k;
		for (i = 0; i < m; i++) {
			d[i] = init;
			memset(pay[k + i], k + i, sizeof pay[0]);
			d[i].buf = pay[k + i];
			d[i].len = 1 + (size_t)(k + i) % sizeof pay[0];
		}
		if ((g.sn_rc = xtc_net_udp_sendn(g.udp[0], d, m, &n)) != XTC_OK)
			return;
		k += m;
	}
}

static void
dg_server(void *arg)
{
	xtc_net_dgram_t d[DG_BATCH];
	xtc_net_dgram_t init = XTC_NET_DGRAM_INIT;
	static uint8_t buf[DG_BATCH][64];
	size_t n = 0, j;
	int b = 0, i;
	(void)arg;
	while ((int)g.dg_got < g.n_dg) {
		int m = g.rbatch[b % DG_MAX];
		for (i = 0; i < m; i++) {
			d[i] = init;
			d[i].buf = buf[i];
			d[i].len = sizeof buf[i];
			d[i].n = 9999;   /* a datagram not received keeps this */
		}
		g.rn_rc = xtc_net_udp_recvn(g.udp[1], d, m, XTC_NOWAIT, &n);
		if (g.rn_rc == XTC_E_AGAIN) {
			g.rn_rc = XTC_OK;
			(void)xtc_proc_sleep(20000);
			continue;
		}
		if (g.rn_rc != XTC_OK)
			return;
		b++;
		g.batches++;
		g.trace = g.trace * 1000003u + n;
		for (i = 0; i < (int)n; i++) {
			size_t k = g.dg_got + (size_t)i;
			if (d[i].n != 1 + k % 40)
				g.dg_bad++;
			for (j = 0; j < d[i].n && j < sizeof buf[i]; j++)
				g.dg_bad += buf[i][j] != (uint8_t)k;
		}
		g.dg_got += n;
		(void)xtc_proc_wake(g.udp_tx);
	}
}

/* One run; 0, or -1 if the harness failed. */
static int
run(uint64_t seed)
{
	xtc_exec_t *e = NULL;
	xtc_loop_t *l;
	uint64_t r = seed;
	int i, rc, small = 8192;

	memset(&g, 0, sizeof g);
	/* The inputs, from the seed (a splitmix step per draw). */
	for (i = 0; i < 2 * DG_MAX + 3; i++) {
		uint64_t z;
		r += 0x9E3779B97F4A7C15ull;
		z = r;
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
		z ^= z >> 31;
		if (i == 0)
			g.off = (int64_t)(z % (FILE_SZ / 2));
		else if (i == 1)
			g.len = (size_t)(z % FILE_SZ);   /* may run past EOF */
		else if (i == 2)
			g.n_dg = 1 + (int)(z % DG_MAX);
		else if (i < DG_MAX + 3)
			g.sbatch[i - 3] = 1 + (int)(z % DG_BATCH);
		else
			g.rbatch[i - DG_MAX - 3] = 1 + (int)(z % DG_BATCH);
	}
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, g.tcp) != 0 ||
	    socketpair(AF_UNIX, SOCK_DGRAM, 0, g.udp) != 0)
		return -1;
	/*
	 * The simulator does not watch the kernel's sockets: a writer parked
	 * on a full one wakes only by its timeout (here none) or by
	 * xtc_proc_wake.  So the readers poll with a virtual-time sleep in
	 * between, and after each read wake their writer, which is the
	 * writable edge a kernel poller would deliver.  No buffer may be
	 * assumed to hold a whole stream: illumos fills an AF_UNIX stream at
	 * 128 KiB or less whatever SO_SNDBUF says.  The buffers are small,
	 * so the writers can fill them and park (measured on Linux and
	 * illumos).  The seeded schedule and the file reads' seeded
	 * latency and short transfers decide the interleaving.
	 */
	for (i = 0; i < 2; i++)
		if (xtc_net_setnonblock(g.tcp[i]) != XTC_OK ||
		    xtc_net_setnonblock(g.udp[i]) != XTC_OK ||
		    setsockopt(g.tcp[i], SOL_SOCKET, SO_SNDBUF, &small,
		    sizeof small) != 0 ||
		    setsockopt(g.tcp[i], SOL_SOCKET, SO_RCVBUF, &small,
		    sizeof small) != 0 ||
		    setsockopt(g.udp[i], SOL_SOCKET, SO_SNDBUF, &small,
		    sizeof small) != 0)
			return -1;
	if (xtc_exec_create(&(xtc_exec_opts_t){ .size = sizeof(xtc_exec_opts_t),
	    .n_loops = 1 }, &e) != XTC_OK)
		return -1;
	l = xtc_exec_loop(e, 0);
	xtc_sim_io_faults_enable(1000, 50000, 300);
	(void)xtc_proc_spawn(l, tcp_reader, NULL, NULL, NULL);
	(void)xtc_proc_spawn(l, tcp_sender, NULL, NULL, &g.tcp_tx);
	(void)xtc_proc_spawn(l, dg_server, NULL, NULL, NULL);
	(void)xtc_proc_spawn(l, dg_client, NULL, NULL, &g.udp_tx);
	rc = xtc_sim_exec_run(e, seed, 1000000);
	xtc_sim_io_faults_disable();
	xtc_exec_destroy(e);
	for (i = 0; i < 2; i++) {
		xtc_net_close(g.tcp[i]);
		xtc_net_close(g.udp[i]);
	}
	return rc == XTC_OK ? 0 : -1;
}

static void
check(uint64_t seed)
{
	size_t want = file_part();

	if (g.sf_rc != XTC_OK || g.sf_n != want)
		FAILF("seed 0x%016llx FILE: sendfile sent %zu of %zu "
		    "(rc %d)", (unsigned long long)seed, g.sf_n, want, g.sf_rc);
	if (g.zc_rc != XTC_OK || g.got != want + ZC_SZ || g.bad != 0)
		FAILF("seed 0x%016llx ZC: reader got %zu of %zu, %zu wrong "
		    "(send_zc rc %d)", (unsigned long long)seed, g.got,
		    want + ZC_SZ, g.bad, g.zc_rc);
	if (g.sn_rc != XTC_OK || g.rn_rc != XTC_OK ||
	    (int)g.dg_got != g.n_dg || g.dg_bad != 0)
		FAILF("seed 0x%016llx DGRAM: recvn reported %zu of %d "
		    "datagrams, %zu wrong (sendn rc %d, recvn rc %d)",
		    (unsigned long long)seed, g.dg_got, g.n_dg, g.dg_bad,
		    g.sn_rc, g.rn_rc);
}

int
main(int argc, char **argv)
{
	uint64_t base = argc > 1 ? strtoull(argv[1], NULL, 0) : 0, seed;
	int count = argc > 2 ? atoi(argv[2]) : 32, i;
	const char *td = getenv("TMPDIR");
	static uint8_t chunk[FILE_SZ];
	size_t k, batches = 0, bytes = 0;
	uint64_t trace;

	snprintf(g_path, sizeof g_path, "%s/sim_netbatch_XXXXXX",
	    td != NULL && *td != '\0' ? td : "/tmp");
	if ((g_file = mkstemp(g_path)) < 0) {
		printf("FAIL: cannot create %s\n", g_path);
		return 1;
	}
	for (k = 0; k < FILE_SZ; k++)
		chunk[k] = file_byte(k);
	if (write(g_file, chunk, FILE_SZ) != FILE_SZ)
		return 1;
	printf("== net batches and copies under the simulator: %d seeds "
	    "from %llu ==\n", count, (unsigned long long)base);
	for (i = 0; i < count; i++) {
		seed = 0x9E3779B97F4A7C15ull * (base + (uint64_t)i + 1);
		if (run(seed) != 0) {
			FAILF("seed 0x%016llx: run failed",
			    (unsigned long long)seed);
			continue;
		}
		check(seed);
		batches += (size_t)g.batches;
		bytes += g.got;
		trace = g.trace;
		if (run(seed) != 0 || g.trace != trace)
			FAILF("seed 0x%016llx REPLAY: a second run gave other "
			    "recvn batches", (unsigned long long)seed);
	}
	(void)close(g_file);
	(void)unlink(g_path);
	if (g_bad != 0) {
		printf("FAIL: %d violation(s)\n", g_bad);
		return 1;
	}
	printf("OK: %d seeds x2 (replayed), %zu stream bytes, %zu recvn "
	    "batches\n", count, bytes, batches);
	return 0;
}
