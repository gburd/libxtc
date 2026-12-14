/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * docs/_includes/snippets/32_udp_batch.c -- a UDP echo service that moves
 * datagrams in batches.
 *
 * The service proc takes whatever has arrived, up to 32 datagrams, with
 * one xtc_net_udp_recvn, and answers them all with one xtc_net_udp_sendn:
 * each reply goes to the address its request came from, copied from the
 * received datagram as it is (an xtc_net_addr_t, no printing or parsing
 * on the way).  A client proc sends 100 requests in batches and checks
 * the replies.  On Linux and FreeBSD a batch is one recvmmsg(2) or
 * sendmmsg(2); elsewhere the calls loop, with the same results.
 */

/* !region full */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

#include "xtc.h"
#include "xtc_net.h"
#include "xtc_proc.h"

#define BATCH 32
#define REQS  100

static int g_srv, g_cli, g_port;
static int g_replies, g_wrong, g_foreign;

static void
service(void *arg)
{
	xtc_net_dgram_t d[BATCH];
	xtc_net_dgram_t init = XTC_NET_DGRAM_INIT;
	static char buf[BATCH][512];
	size_t n = 0, sent = 0;
	int i, served = 0;

	(void)arg;
	while (served < REQS) {
		for (i = 0; i < BATCH; i++) {
			d[i] = init;
			d[i].buf = buf[i];
			d[i].len = sizeof buf[i];
		}
		/* Everything that has arrived, up to BATCH, in one call. */
		if (xtc_net_udp_recvn(g_srv, d, BATCH, 2000000000LL, &n) !=
		    XTC_OK)
			return;
		/* The replies reuse the request's buffer and its addr; the
		 * address is printed only to check where it came from. */
		for (i = 0; i < (int)n; i++) {
			char host[64];
			if (xtc_net_addr_get(&d[i].addr, host, sizeof host,
			    NULL) != XTC_OK || strcmp(host, "127.0.0.1") != 0)
				g_foreign++;
			d[i].len = d[i].n;
		}
		if (xtc_net_udp_sendn(g_srv, d, (int)n, &sent) != XTC_OK)
			return;
		served += (int)n;
	}
}

static void
client(void *arg)
{
	xtc_net_dgram_t d[BATCH];
	xtc_net_dgram_t init = XTC_NET_DGRAM_INIT;
	static char req[REQS][32], rep[BATCH][32];
	size_t n = 0;
	int i, k = 0;

	(void)arg;
	while (k < REQS) {
		int m = REQS - k < BATCH ? REQS - k : BATCH;
		for (i = 0; i < m; i++) {
			d[i] = init;
			(void)snprintf(req[k + i], sizeof req[0], "req %d", k + i);
			d[i].buf = req[k + i];
			d[i].len = strlen(req[k + i]);
			(void)xtc_net_addr_set(&d[i].addr, "127.0.0.1", g_port);
		}
		if (xtc_net_udp_sendn(g_cli, d, m, &n) != XTC_OK)
			return;
		k += m;
	}
	while (g_replies < REQS) {
		for (i = 0; i < BATCH; i++) {
			d[i] = init;
			d[i].buf = rep[i];
			d[i].len = sizeof rep[i];
		}
		if (xtc_net_udp_recvn(g_cli, d, BATCH, 2000000000LL, &n) !=
		    XTC_OK)
			return;
		for (i = 0; i < (int)n; i++)
			g_wrong += strncmp(rep[i], "req ", 4) != 0;
		g_replies += (int)n;
	}
}

int
main(void)
{
	xtc_loop_t *loop = NULL;
	struct sockaddr_in sa;
	socklen_t sl = sizeof sa;

	if (xtc_net_udp_socket(XTC_NET_INET, "127.0.0.1", 0, &g_srv) != XTC_OK ||
	    xtc_net_udp_socket(XTC_NET_INET, "127.0.0.1", 0, &g_cli) != XTC_OK ||
	    getsockname(g_srv, (struct sockaddr *)&sa, &sl) != 0)
		return 1;
	g_port = ntohs(sa.sin_port);   /* the kernel-assigned port */
	if (xtc_loop_create(&loop) != XTC_OK ||
	    xtc_proc_spawn(loop, service, NULL, NULL, NULL) != XTC_OK ||
	    xtc_proc_spawn(loop, client, NULL, NULL, NULL) != XTC_OK ||
	    xtc_loop_run(loop) != XTC_OK)
		return 1;
	xtc_loop_destroy(loop);
	printf("%d replies, %d wrong, %d from elsewhere\n", g_replies, g_wrong,
	    g_foreign);
	xtc_net_close(g_srv);
	xtc_net_close(g_cli);
	return g_replies == REQS && g_wrong == 0 && g_foreign == 0 ? 0 : 1;
}
/* !endregion full */
