/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/msvc/test_schannel_sni.c
 *	xtc_tls_set_hostname on the SChannel backend sends the name in the
 *	ClientHello's server_name extension, a cleared name sends none, and
 *	the call is refused once the handshake has started.  SChannel takes
 *	the name as InitializeSecurityContext's pszTargetName, which is also
 *	the name it checks the server's certificate against, so this proves
 *	the name reaches the call that enforces it.  The check itself needs
 *	a server certificate SChannel can be given, which this backend does
 *	not load from files yet, so it is not exercised here.
 *
 *	The peer is a plain loopback socket that reads the client's first
 *	TLS record and parses the ClientHello by hand, so no server side is
 *	needed.  dist\build_msvc.bat step 4c builds this with
 *	tls_schannel.c and XTC_TLS_BACKEND_SCHANNEL, also in the default
 *	build, whose library has no TLS backend.  Exit 0 pass, 1 fail.
 */

#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
#include <string.h>

#include "xtc.h"
#include "xtc_tls.h"

/* A connected loopback pair: *cli non-blocking (the TLS side), *srv
 * blocking (the peer that reads the ClientHello). */
static int
loopback_pair(SOCKET *cli, SOCKET *srv)
{
	struct sockaddr_in a;
	int alen = sizeof a;
	u_long nb = 1;
	SOCKET l;

	l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (l == INVALID_SOCKET)
		return -1;
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(l, (struct sockaddr *)&a, sizeof a) != 0 ||
	    getsockname(l, (struct sockaddr *)&a, &alen) != 0 ||
	    listen(l, 1) != 0) {
		closesocket(l);
		return -1;
	}
	*cli = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (*cli == INVALID_SOCKET ||
	    connect(*cli, (struct sockaddr *)&a, sizeof a) != 0) {
		closesocket(l);
		return -1;
	}
	*srv = accept(l, NULL, NULL);
	closesocket(l);
	if (*srv == INVALID_SOCKET)
		return -1;
	return ioctlsocket(*cli, FIONBIO, &nb) == 0 ? 0 : -1;
}

/* Read exactly n bytes from the blocking peer, 5 s at most. */
static int
read_n(SOCKET s, unsigned char *buf, int n)
{
	int got = 0, r;
	DWORD to = 5000;

	(void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to,
	    sizeof to);
	while (got < n) {
		r = recv(s, (char *)buf + got, n - got, 0);
		if (r <= 0)
			return -1;
		got += r;
	}
	return 0;
}

static unsigned
be16(const unsigned char *p)
{
	return ((unsigned)p[0] << 8) | p[1];
}

/*
 * Read the client's first TLS record and find its SNI host name.
 * Returns 1 with the name in host, 0 when the ClientHello carries no
 * server_name extension, -1 when the record is not a ClientHello.
 */
static int
read_sni(SOCKET s, char *host, size_t hostsz)
{
	static unsigned char rec[16384 + 5];
	unsigned len, off, end, n, ext_end, type, elen;

	if (read_n(s, rec, 5) != 0 || rec[0] != 0x16)
		return -1;            /* not a handshake record */
	len = be16(rec + 3);
	if (len < 4 || len > 16384 || read_n(s, rec + 5, (int)len) != 0)
		return -1;
	end = 5 + len;
	off = 5;
	if (rec[off] != 0x01)
		return -1;            /* not a ClientHello */
	off += 4;                     /* type, 24-bit length */
	off += 2 + 32;                /* client_version, random */
	if (off >= end)
		return -1;
	off += 1 + rec[off];          /* session_id */
	if (off + 2 > end)
		return -1;
	off += 2 + be16(rec + off);   /* cipher_suites */
	if (off >= end)
		return -1;
	off += 1 + rec[off];          /* compression_methods */
	if (off + 2 > end)
		return 0;             /* no extensions at all */
	ext_end = off + 2 + be16(rec + off);
	off += 2;
	if (ext_end > end)
		return -1;
	while (off + 4 <= ext_end) {
		type = be16(rec + off);
		elen = be16(rec + off + 2);
		off += 4;
		if (off + elen > ext_end)
			return -1;
		if (type == 0) {      /* server_name: list, type 0, name */
			if (elen < 5 || rec[off + 2] != 0)
				return -1;
			n = be16(rec + off + 3);
			if (5 + n > elen || n + 1 > hostsz)
				return -1;
			memcpy(host, rec + off + 5, n);
			host[n] = '\0';
			return 1;
		}
		off += elen;
	}
	return 0;
}

/*
 * One client connection: set `first' then `second' (NULL = no call),
 * run the first handshake step, and report the SNI the peer saw.
 * Returns what read_sni returns, or -2 when the client side failed.
 */
static int
client_sni(xtc_tls_ctx_t *ctx, const char *first, const char *second,
    char *host, size_t hostsz)
{
	xtc_tls_t *tls = NULL;
	SOCKET cli, srv;
	int rc, sni;

	if (loopback_pair(&cli, &srv) != 0)
		return -2;
	if (xtc_tls_create(ctx, (int)cli, &tls) != XTC_OK) {
		closesocket(cli);
		closesocket(srv);
		return -2;
	}
	if ((first != NULL && xtc_tls_set_hostname(tls, first) != XTC_OK) ||
	    (second != NULL && xtc_tls_set_hostname(tls, second) != XTC_OK)) {
		xtc_tls_destroy(tls);
		closesocket(cli);
		closesocket(srv);
		return -2;
	}
	/* The first step sends the ClientHello and waits for the server. */
	rc = xtc_tls_handshake(tls);
	if (rc != XTC_E_AGAIN || !xtc_tls_wants_read(tls)) {
		printf("  first handshake step returned %d (want AGAIN)\n", rc);
		sni = -2;
	} else {
		sni = read_sni(srv, host, hostsz);
	}
	/* Once the handshake has started the name is fixed. */
	if (sni != -2 && xtc_tls_set_hostname(tls, "late.example") !=
	    XTC_E_INVAL) {
		printf("  set_hostname after the first step was accepted\n");
		sni = -2;
	}
	xtc_tls_destroy(tls);
	closesocket(cli);
	closesocket(srv);
	return sni;
}

int
main(void)
{
	xtc_tls_opts_t opts;
	xtc_tls_ctx_t *ctx = NULL;
	WSADATA wsa;
	char host[300];
	int r, fail = 0;

	(void)WSAStartup(MAKEWORD(2, 2), &wsa);
	memset(&opts, 0, sizeof opts);
	opts.size = sizeof opts;
	opts.verify_peer_mode = XTC_TLS_VERIFY_NONE;
	if (xtc_tls_ctx_create(XTC_TLS_CLIENT, &opts, &ctx) != XTC_OK) {
		printf("FAIL: client xtc_tls_ctx_create\n");
		return 1;
	}

	/* A name is sent as the SNI. */
	r = client_sni(ctx, "a.example", NULL, host, sizeof host);
	if (r != 1 || strcmp(host, "a.example") != 0) {
		printf("FAIL: set name: read_sni=%d host=\"%s\"\n", r,
		    r == 1 ? host : "");
		fail = 1;
	}
	/* A second call replaces the first. */
	r = client_sni(ctx, "b.example", "a.example", host, sizeof host);
	if (r != 1 || strcmp(host, "a.example") != 0) {
		printf("FAIL: replaced name: read_sni=%d host=\"%s\"\n", r,
		    r == 1 ? host : "");
		fail = 1;
	}
	/* "" clears it: no server_name extension at all. */
	r = client_sni(ctx, "a.example", "", host, sizeof host);
	if (r != 0) {
		printf("FAIL: cleared name: read_sni=%d (want 0, no SNI)\n", r);
		fail = 1;
	}
	/* NULL clears it too. */
	r = client_sni(ctx, "a.example", NULL, host, sizeof host);
	if (r == 1 && strcmp(host, "a.example") == 0) {
		xtc_tls_t *tls = NULL;
		SOCKET cli, srv;
		if (loopback_pair(&cli, &srv) == 0 &&
		    xtc_tls_create(ctx, (int)cli, &tls) == XTC_OK &&
		    xtc_tls_set_hostname(tls, "a.example") == XTC_OK &&
		    xtc_tls_set_hostname(tls, NULL) == XTC_OK &&
		    xtc_tls_handshake(tls) == XTC_E_AGAIN) {
			r = read_sni(srv, host, sizeof host);
			if (r != 0) {
				printf("FAIL: NULL-cleared name: read_sni=%d\n",
				    r);
				fail = 1;
			}
		} else {
			printf("FAIL: NULL clear setup\n");
			fail = 1;
		}
		xtc_tls_destroy(tls);
		closesocket(cli);
		closesocket(srv);
	}
	/* Never set: no SNI. */
	r = client_sni(ctx, NULL, NULL, host, sizeof host);
	if (r != 0) {
		printf("FAIL: no name: read_sni=%d (want 0, no SNI)\n", r);
		fail = 1;
	}
	if (xtc_tls_set_hostname(NULL, "a.example") != XTC_E_INVAL) {
		printf("FAIL: set_hostname(NULL tls) not XTC_E_INVAL\n");
		fail = 1;
	}
	xtc_tls_ctx_destroy(ctx);
	if (fail)
		return 1;
	printf("schannel_sni OK: the name reaches the ClientHello, a clear "
	    "sends none, a late call is refused\n");
	return 0;
}
