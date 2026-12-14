/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * bench/bench_net_zc.c -- what a streaming send and a datagram send cost
 * the SENDER's CPU, over a real network.
 *
 * Loopback cannot answer this: the kernel copies a zero-copy send on
 * loopback, and no network card reads the pages.  Run the sink on one
 * host and the sender on another.
 *
 *   bench_net_zc sink PORT
 *       Accept TCP connections on PORT, one at a time, and read each to
 *       EOF; also receive UDP datagrams on PORT and print the count after
 *       each burst.  Runs until killed.
 *   bench_net_zc tcp MODE HOST PORT MIB WRITE [FILE]
 *       Dial HOST:PORT and send MIB MiB in calls of WRITE bytes:
 *         copy      send(2), parking on a full socket (the baseline)
 *         zc        xtc_net_send_zc
 *         sendfile  xtc_net_sendfile from FILE (created, MIB MiB, and
 *                   read once first so it is in the page cache)
 *   bench_net_zc udp MODE HOST PORT COUNT SIZE
 *       Send COUNT datagrams of SIZE bytes to HOST:PORT:
 *         sendto    xtc_net_udp_sendto, one call per datagram
 *         sendn1    xtc_net_udp_sendn, one datagram per call
 *         sendn32   xtc_net_udp_sendn, 32 datagrams per call
 *
 * The sender runs as one proc on one loop (one thread) and prints one
 * line: mode, size, bytes or datagrams, seconds, MB/s or datagrams/s,
 * and the process's user and system CPU (getrusage) per GB or per
 * million datagrams.
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "xtc.h"
#include "xtc_net.h"
#include "xtc_proc.h"

struct job {
	int         tcp;          /* 1 tcp, 0 udp */
	const char *mode;
	const char *host;
	int         port;
	uint64_t    total;        /* tcp: bytes; udp: datagrams */
	size_t      size;         /* tcp: bytes per call; udp: datagram */
	const char *file;
	int         rc;
};

static double
cpu_s(const struct rusage *a, const struct rusage *b, int sys)
{
	const struct timeval *x = sys ? &a->ru_stime : &a->ru_utime;
	const struct timeval *y = sys ? &b->ru_stime : &b->ru_utime;
	return (double)(y->tv_sec - x->tv_sec) +
	    (double)(y->tv_usec - x->tv_usec) / 1e6;
}

/* send(2) of all len bytes, parking on a full socket: the copy baseline. */
static int
send_copy(int fd, const uint8_t *p, size_t len)
{
	size_t off = 0;
	uint32_t rev;
	while (off < len) {
		ssize_t w = send(fd, p + off, len - off, MSG_NOSIGNAL);
		if (w > 0) {
			off += (size_t)w;
			continue;
		}
		if (w < 0 && errno == EAGAIN) {
			if (xtc_proc_wait_fd(fd, XTC_IO_WRITABLE, XTC_FOREVER,
			    &rev) != XTC_OK)
				return -1;
			continue;
		}
		if (w < 0 && errno == EINTR)
			continue;
		return -1;
	}
	return 0;
}

static int
make_file(const char *path, uint64_t bytes, size_t chunk, uint8_t *buf)
{
	uint64_t off;
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return -1;
	for (off = 0; off < bytes; off += chunk)
		if (write(fd, buf, chunk) != (ssize_t)chunk)
			return -1;
	/* Read it back once so sendfile serves from the page cache. */
	for (off = 0; off < bytes; off += chunk)
		if (pread(fd, buf, chunk, (off_t)off) != (ssize_t)chunk)
			return -1;
	return fd;
}

static int
run_tcp(struct job *j, uint8_t *buf, int fd, int ffd)
{
	uint64_t off;
	size_t n;
	for (off = 0; off < j->total; off += j->size) {
		int rc = 0;
		if (strcmp(j->mode, "copy") == 0)
			rc = send_copy(fd, buf, j->size);
		else if (strcmp(j->mode, "zc") == 0)
			rc = xtc_net_send_zc(fd, buf, j->size, &n);
		else
			rc = xtc_net_sendfile(fd, ffd, (int64_t)off, j->size, &n);
		if (rc != 0)
			return rc;
	}
	return 0;
}

static int
run_udp(struct job *j, uint8_t *buf, int fd)
{
	xtc_net_dgram_t d[32];
	xtc_net_dgram_t init = XTC_NET_DGRAM_INIT;
	uint64_t i;
	size_t n;
	int k, batch = strcmp(j->mode, "sendn32") == 0 ? 32 : 1, rc;

	for (k = 0; k < 32; k++) {
		d[k] = init;
		d[k].buf = buf;
		d[k].len = j->size;
		if ((rc = xtc_net_addr_set(&d[k].addr, j->host, j->port)) != 0)
			return rc;
	}
	for (i = 0; i < j->total; i += (uint64_t)batch) {
		if (strcmp(j->mode, "sendto") == 0) {
			while ((rc = xtc_net_udp_sendto(fd, buf, j->size, j->host,
			    j->port)) == XTC_E_AGAIN) {
				uint32_t rev;
				(void)xtc_proc_wait_fd(fd, XTC_IO_WRITABLE,
				    XTC_FOREVER, &rev);
			}
		} else {
			rc = xtc_net_udp_sendn(fd, d, batch, &n);
		}
		if (rc != 0)
			return rc;
	}
	return 0;
}

static void
sender(void *arg)
{
	struct job *j = arg;
	struct rusage r0, r1;
	int64_t t0, t1;
	uint8_t *buf;
	double secs, us, sy, unit;
	int fd = -1, ffd = -1;
	size_t bsz = j->size < 65536 ? 65536 : j->size;
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;

	buf = malloc(bsz);
	memset(buf, 0x5a, bsz);
	if (j->tcp && strcmp(j->mode, "sendfile") == 0 &&
	    (ffd = make_file(j->file, j->total, j->size, buf)) < 0) {
		j->rc = -2;
		return;
	}
	if (j->tcp) {
		if (xtc_net_dial_deadline(XTC_NET_INET, j->host, j->port, &opts,
		    xtc_clock_mono() + 5000000000LL, &fd) != XTC_OK) {
			j->rc = -3;
			return;
		}
	} else if (xtc_net_udp_socket(XTC_NET_INET, NULL, 0, &fd) != XTC_OK) {
		j->rc = -3;
		return;
	}
	getrusage(RUSAGE_SELF, &r0);
	t0 = xtc_clock_mono();
	j->rc = j->tcp ? run_tcp(j, buf, fd, ffd) : run_udp(j, buf, fd);
	if (j->tcp)
		(void)shutdown(fd, SHUT_WR);
	t1 = xtc_clock_mono();
	getrusage(RUSAGE_SELF, &r1);
	secs = (double)(t1 - t0) / 1e9;
	us = cpu_s(&r0, &r1, 0);
	sy = cpu_s(&r0, &r1, 1);
	if (j->tcp) {
		unit = (double)j->total / 1e9;
		printf("tcp %s %zu bytes %llu secs %.3f MB/s %.1f "
		    "user_s/GB %.4f sys_s/GB %.4f cpu_s/GB %.4f rc %d\n",
		    j->mode, j->size, (unsigned long long)j->total, secs,
		    (double)j->total / secs / 1e6, us / unit, sy / unit,
		    (us + sy) / unit, j->rc);
	} else {
		unit = (double)j->total / 1e6;
		printf("udp %s %zu dgrams %llu secs %.3f dgram/s %.0f "
		    "user_s/M %.4f sys_s/M %.4f cpu_us/dgram %.3f rc %d\n",
		    j->mode, j->size, (unsigned long long)j->total, secs,
		    (double)j->total / secs, us / unit, sy / unit,
		    (us + sy) / unit, j->rc);
	}
	fflush(stdout);
	xtc_net_close(fd);
	if (ffd >= 0)
		(void)close(ffd);
	free(buf);
}

/* The sink: plain threads and blocking calls, the same for every mode. */
static void
sink(int port)
{
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	static uint8_t b[1 << 20];
	struct pollfd p[2];
	uint64_t dgrams = 0;
	int lfd, ufd;

	if (xtc_net_listen(XTC_NET_INET, NULL, port, &opts, &lfd) != XTC_OK ||
	    xtc_net_udp_socket(XTC_NET_INET, NULL, port, &ufd) != XTC_OK) {
		fprintf(stderr, "sink: cannot bind port %d\n", port);
		exit(1);
	}
	for (;;) {
		int n;
		p[0].fd = lfd; p[0].events = POLLIN;
		p[1].fd = ufd; p[1].events = POLLIN;
		n = poll(p, 2, 1000);
		if (n == 0 && dgrams > 0) {
			printf("udp burst %llu dgrams\n", (unsigned long long)dgrams);
			fflush(stdout);
			dgrams = 0;
		}
		if (n > 0 && (p[1].revents & POLLIN) != 0)
			while (recv(ufd, b, sizeof b, MSG_DONTWAIT) >= 0)
				dgrams++;
		if (n > 0 && (p[0].revents & POLLIN) != 0) {
			int c = accept(lfd, NULL, NULL);
			int fl;
			if (c < 0)
				continue;
			fl = fcntl(c, F_GETFL);
			(void)fcntl(c, F_SETFL, fl & ~O_NONBLOCK);
			while (recv(c, b, sizeof b, 0) > 0)
				;
			(void)close(c);
		}
	}
}

int
main(int argc, char **argv)
{
	struct job j;
	xtc_loop_t *loop = NULL;

	signal(SIGPIPE, SIG_IGN);
	memset(&j, 0, sizeof j);
	if (argc >= 3 && strcmp(argv[1], "sink") == 0) {
		sink(atoi(argv[2]));
		return 0;
	}
	if (argc >= 7 && (strcmp(argv[1], "tcp") == 0 ||
	    strcmp(argv[1], "udp") == 0)) {
		j.tcp = strcmp(argv[1], "tcp") == 0;
		j.mode = argv[2];
		j.host = argv[3];
		j.port = atoi(argv[4]);
		j.total = strtoull(argv[5], NULL, 10);
		j.size = strtoul(argv[6], NULL, 10);
		j.file = argc >= 8 ? argv[7] : "bench_net_zc.dat";
		if (j.tcp)
			j.total *= 1024ull * 1024ull;
		if (j.size == 0 || (j.tcp && j.total % j.size != 0)) {
			fprintf(stderr, "bench_net_zc: WRITE must divide MIB\n");
			return 2;
		}
		if (xtc_loop_create(&loop) != XTC_OK ||
		    xtc_proc_spawn(loop, sender, &j, NULL, NULL) != XTC_OK ||
		    xtc_loop_run(loop) != XTC_OK)
			return 1;
		xtc_loop_destroy(loop);
		return j.rc == 0 ? 0 : 1;
	}
	fprintf(stderr, "usage: see bench/bench_net_zc.c\n");
	return 2;
}
