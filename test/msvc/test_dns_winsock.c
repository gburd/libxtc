/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/msvc/test_dns_winsock.c
 *	xtc_dns_resolve must start Winsock itself (report 29.2).  Every
 *	other Winsock-using entry in src/io/io_net.c calls WSA_INIT_ONCE
 *	first, but through 2.4 xtc_dns_resolve went straight to
 *	getaddrinfo, so a process whose FIRST network call it is got
 *	WSANOTINITIALISED and saw XTC_E_INVAL -- the same code an unknown
 *	name returns, so a caller could not tell the two apart.
 *
 *	Winsock start-up is process-wide and one-way, so this has to be
 *	its own process with no network call before the one under test:
 *	hence a standalone MSVC driver (dist\build_msvc.bat step 4c)
 *	rather than a case in a munit suite, where an earlier test in the
 *	same binary would have started Winsock already.
 *
 *	This program makes NO WSAStartup call of its own and resolves
 *	"localhost", which every Windows host answers from its hosts file
 *	without a nameserver.  Exit 0 pass, 1 fail.
 */

#include <stdio.h>
#include <string.h>

#include "xtc.h"
#include "xtc_net.h"

int
main(void)
{
	char addr[64];
	int rc;

	memset(addr, 0, sizeof addr);
	rc = xtc_dns_resolve("localhost", 0, XTC_NET_INET, addr, sizeof addr);
	if (rc != XTC_OK) {
		printf("FAIL: xtc_dns_resolve(\"localhost\") = %d (%s); "
		    "Winsock was not started\n", rc, xtc_strerror(rc));
		return 1;
	}
	/* A resolved IPv4 address, not merely a non-failing call. */
	if (strcmp(addr, "127.0.0.1") != 0) {
		printf("FAIL: resolved localhost to \"%s\", want 127.0.0.1\n",
		    addr);
		return 1;
	}
	printf("dns_winsock OK: localhost -> %s\n", addr);
	return 0;
}
