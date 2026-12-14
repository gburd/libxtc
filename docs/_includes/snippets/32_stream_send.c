/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * docs/_includes/snippets/32_stream_send.c -- three ways to stream bytes
 * to a socket, and the buffer rule of the one that does not copy.
 *
 * A server proc sends a file region with xtc_net_sendfile (the page
 * cache goes to the socket without passing through user space), then an
 * in-memory block with xtc_net_send_zc (the network card reads the block
 * itself).  xtc_net_send_zc returns only once the kernel no longer
 * references the block, so the server reuses it at once: the reader sees
 * the bytes that were sent, not the ones written afterwards.  A reader
 * proc on the same loop counts what arrives.
 *
 * Over loopback, as here, the kernel copies both: the calls still work
 * and keep their contracts, and the saving shows up only on a network
 * card (see xtc_net(3) for the measured numbers).
 */

/* !region full */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "xtc.h"
#include "xtc_net.h"
#include "xtc_proc.h"

#define FILE_SZ  (256 * 1024)
#define BLOCK_SZ (1024 * 1024)

static int g_sv[2], g_file = -1;
static size_t g_got, g_bad;

static void
server(void *arg)
{
	char *block = arg;
	size_t n = 0;

	/* A file region: the page cache goes straight to the socket. */
	if (xtc_net_sendfile(g_sv[0], g_file, 0, FILE_SZ, &n) != XTC_OK ||
	    n != FILE_SZ)
		printf("sendfile failed\n");
	/* A block in memory, without the kernel copying it.  Nothing may
	 * write block while the call runs; once it returns, block is ours. */
	memset(block, 'z', BLOCK_SZ);
	if (xtc_net_send_zc(g_sv[0], block, BLOCK_SZ, &n) != XTC_OK)
		printf("send_zc failed\n");
	memset(block, '!', BLOCK_SZ);          /* reuse it at once */
	(void)shutdown(g_sv[0], SHUT_WR);
}

static void
reader(void *arg)
{
	static char buf[65536];
	uint32_t rev;
	(void)arg;
	for (;;) {
		ssize_t r = recv(g_sv[1], buf, sizeof buf, 0);
		ssize_t i;
		if (r == 0)
			return;
		if (r < 0) {
			if (xtc_proc_wait_fd(g_sv[1], XTC_IO_READABLE,
			    XTC_FOREVER, &rev) != XTC_OK)
				return;
			continue;
		}
		for (i = 0; i < r; i++)   /* the file is 'f', the block 'z' */
			g_bad += buf[i] != (g_got + (size_t)i < FILE_SZ ? 'f' : 'z');
		g_got += (size_t)r;
	}
}

int
main(void)
{
	char path[] = "./stream_send_XXXXXX";
	char *block = xtc_malloc(BLOCK_SZ);
	char *fill = xtc_malloc(FILE_SZ);
	xtc_loop_t *loop = NULL;

	if (block == NULL || fill == NULL ||
	    socketpair(AF_UNIX, SOCK_STREAM, 0, g_sv) != 0 ||
	    xtc_net_setnonblock(g_sv[0]) != XTC_OK ||
	    xtc_net_setnonblock(g_sv[1]) != XTC_OK ||
	    xtc_fs_mkstemp(path, &g_file) != XTC_OK)
		return 1;
	(void)unlink(path);
	memset(fill, 'f', FILE_SZ);
	if (write(g_file, fill, FILE_SZ) != FILE_SZ)
		return 1;
	if (xtc_loop_create(&loop) != XTC_OK ||
	    xtc_proc_spawn(loop, reader, NULL, NULL, NULL) != XTC_OK ||
	    xtc_proc_spawn(loop, server, block, NULL, NULL) != XTC_OK ||
	    xtc_loop_run(loop) != XTC_OK)
		return 1;
	xtc_loop_destroy(loop);
	printf("received %zu bytes, %zu wrong\n", g_got, g_bad);
	xtc_net_close(g_sv[0]);
	xtc_net_close(g_sv[1]);
	(void)close(g_file);
	xtc_free(block);
	xtc_free(fill);
	return g_got == FILE_SZ + BLOCK_SZ && g_bad == 0 ? 0 : 1;
}
/* !endregion full */
