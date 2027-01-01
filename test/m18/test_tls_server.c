/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/m18/test_tls_server.c
 *	Server-side handshake smoke test (TLS-2).
 *
 *	Exercises the xtc_tls server path end-to-end:
 *	  - xtc_tls_ctx_create (SERVER role, cert + key)
 *	  - xtc_tls_create / xtc_tls_handshake (non-blocking, polled)
 *	  - xtc_tls_write / xtc_tls_read
 *	  - xtc_tls_shutdown / xtc_tls_destroy
 *
 *	The peer (client) side of the loopback connection is driven by the
 *	SAME xtc_tls API, in CLIENT role, inside a pthread.  Using xtc_tls
 *	for both halves keeps the test backend-agnostic: whatever TLS
 *	backend configure selected (OpenSSL/LibreSSL, mbedTLS, GnuTLS,
 *	wolfSSL, ...) is the backend actually being exercised on both
 *	sides.  Both fds are non-blocking and driven by poll(2), matching
 *	the event-loop discipline of the library.
 *
 *	A self-signed RSA-2048 certificate and matching private key are
 *	generated at runtime via the openssl CLI and written to /tmp files
 *	during test setup.  This avoids embedding private keys in source
 *	(which triggers GitHub secret scanners).
 *
 *	When no TLS backend is compiled in (--with-tls=none) every test in
 *	this suite returns MUNIT_SKIP cleanly.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* posix_openpt and friends, under -std=c11 */
#endif
#include "munit.h"

#include "xtc_int.h"
#include "xtc_tls.h"
#include "xtc_async.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#if defined(XTC_TLS_BACKEND_OPENSSL)
#include <openssl/ssl.h>   /* OPENSSL_IS_BORINGSSL */
#endif

/* The code a timed wait returns when it runs out: XTC_E_AGAIN through
 * 2.x, XTC_E_TIMEDOUT from 3.0 (docs/upgrading-3.0.md). */
#if XTC_VERSION_MAJOR >= 3
# define V3_RUNOUT XTC_E_TIMEDOUT
#else
# define V3_RUNOUT XTC_E_AGAIN
#endif

/* =========================================================================
 * TLS-enabled branch -- full implementation (any backend).
 * ======================================================================= */
#if defined(XTC_TLS_ENABLED)

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <signal.h>
#include <sys/ioctl.h>    /* TIOCSCTTY */
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <unistd.h>

/*
 * Per-process certificate paths.  They were fixed "/tmp/xtc-tls2-*.pem"
 * names, so two m18 runs at once (a parallel make check, CI matrix jobs on
 * one runner, or the several TLS backends qualified side by side) rewrote
 * each other's certificates mid-test: a handshake then failed against a
 * key that no longer matched (seen as rc -6 / -1 on 3 backends run
 * concurrently; each passed alone).  $TMPDIR is honored, and the pid
 * keeps concurrent runs apart.
 */
static char TEST_CERT_PATH_BUF[256];
#define TEST_CERT_PATH ((const char *)TEST_CERT_PATH_BUF)
static char TEST_KEY_PATH_BUF[256];
#define TEST_KEY_PATH ((const char *)TEST_KEY_PATH_BUF)

static char TEST_CLI_CERT_BUF[256];
static char TEST_CLI_KEY_BUF[256];
static char TEST_FAKE_CA_BUF[256];
static char TEST_FAKE_KEY_BUF[256];
static char TEST_SNI_CERT_BUF[256];
static char TEST_SNI_KEY_BUF[256];
static char TEST_PSS_CERT_BUF[256];
static char TEST_PSS_KEY_BUF[256];
static char TEST_ENC_CERT_BUF[256];
static char TEST_ENC_KEY_BUF[256];

static void
__m18_paths_init(void)
{
	const char *td = getenv("TMPDIR");
	long pid = (long)getpid();
	if (td == NULL || td[0] == '\0')
		td = "/tmp";
	(void)snprintf(TEST_CERT_PATH_BUF, sizeof TEST_CERT_PATH_BUF, "%s/xtc-tls2-%ld-test-cert.pem", td, pid);
	(void)snprintf(TEST_KEY_PATH_BUF, sizeof TEST_KEY_PATH_BUF, "%s/xtc-tls2-%ld-test-key.pem", td, pid);
	(void)snprintf(TEST_CLI_CERT_BUF, sizeof TEST_CLI_CERT_BUF, "%s/xtc-tls2-%ld-cli-cert.pem", td, pid);
	(void)snprintf(TEST_CLI_KEY_BUF, sizeof TEST_CLI_KEY_BUF, "%s/xtc-tls2-%ld-cli-key.pem", td, pid);
	(void)snprintf(TEST_FAKE_CA_BUF, sizeof TEST_FAKE_CA_BUF, "%s/xtc-tls2-%ld-fake-ca.pem", td, pid);
	(void)snprintf(TEST_FAKE_KEY_BUF, sizeof TEST_FAKE_KEY_BUF, "%s/xtc-tls2-%ld-fake-key.pem", td, pid);
	(void)snprintf(TEST_SNI_CERT_BUF, sizeof TEST_SNI_CERT_BUF, "%s/xtc-tls2-%ld-sni-cert.pem", td, pid);
	(void)snprintf(TEST_SNI_KEY_BUF, sizeof TEST_SNI_KEY_BUF, "%s/xtc-tls2-%ld-sni-key.pem", td, pid);
	(void)snprintf(TEST_PSS_CERT_BUF, sizeof TEST_PSS_CERT_BUF, "%s/xtc-tls2-%ld-pss-cert.pem", td, pid);
	(void)snprintf(TEST_PSS_KEY_BUF, sizeof TEST_PSS_KEY_BUF, "%s/xtc-tls2-%ld-pss-key.pem", td, pid);
	(void)snprintf(TEST_ENC_CERT_BUF, sizeof TEST_ENC_CERT_BUF, "%s/xtc-tls2-%ld-enc-cert.pem", td, pid);
	(void)snprintf(TEST_ENC_KEY_BUF, sizeof TEST_ENC_KEY_BUF, "%s/xtc-tls2-%ld-enc-key.pem", td, pid);
}

/* -------------------------------------------------------------------------
 * Runtime certificate generation.
 *
 * Instead of embedding PEM blobs (which trigger GitHub secret scanners),
 * we generate a fresh self-signed RSA-2048 cert+key via the openssl CLI
 * during suite_setup and remove them in suite_teardown.
 * ----------------------------------------------------------------------- */

#define TEST_CLI_CERT ((const char *)TEST_CLI_CERT_BUF)
#define TEST_CLI_KEY ((const char *)TEST_CLI_KEY_BUF)
/* Same subject DN as the client cert (CN=xtc-client), DIFFERENT key: a
 * trust anchor the client cert names as its issuer but does not chain
 * to.  Matching the DN matters: a GnuTLS client withholds its cert when
 * the server's CA list does not name its issuer. */
#define TEST_FAKE_CA ((const char *)TEST_FAKE_CA_BUF)
#define TEST_FAKE_KEY ((const char *)TEST_FAKE_KEY_BUF)
/* Second SERVER cert with a distinct CN, selected via the SNI callback. */
#define TEST_SNI_CERT ((const char *)TEST_SNI_CERT_BUF)
#define TEST_SNI_KEY ((const char *)TEST_SNI_KEY_BUF)
#define TEST_PSS_CERT ((const char *)TEST_PSS_CERT_BUF)
#define TEST_PSS_KEY ((const char *)TEST_PSS_KEY_BUF)
#define SNI_HOSTNAME    "tenant.example"
/* A certificate whose key file is encrypted with ENC_PASSPHRASE. */
#define TEST_ENC_CERT ((const char *)TEST_ENC_CERT_BUF)
#define TEST_ENC_KEY ((const char *)TEST_ENC_KEY_BUF)
#define ENC_PASSPHRASE  "xtc-test"

/* Generate a self-signed RSA-2048 cert+key via the openssl CLI, the key
 * file protected as `keyopt' says.  Returns 0 on success. */
static int
generate_cert_opt(const char *cert_path, const char *key_path, const char *cn,
                  const char *keyopt)
{
    char cmd[1024];
    char cnf_path[300];   /* path buffers are 256; +".cnf" */
    FILE *cnf_fp;
    snprintf(cnf_path, sizeof(cnf_path), "%s.cnf", cert_path);
    /* LibreSSL on Nix and some stripped distros ship `openssl' without
     * a default openssl.cnf, which makes `openssl req` fail before it
     * touches the key/cert.  Write a minimal config and pass -config
     * explicitly so the test is self-contained. */
    cnf_fp = fopen(cnf_path, "w");
    if (cnf_fp != NULL) {
        fprintf(cnf_fp,
            "[req]\nprompt = no\ndistinguished_name = dn\n"
            "[dn]\nCN = %s\n", cn);
        fclose(cnf_fp);
    }
    snprintf(cmd, sizeof(cmd),
             "openssl req -x509 -newkey rsa:2048 %s -days 1 "
             "-config %s -keyout %s -out %s -subj /CN=%s 2>/dev/null",
             keyopt, cnf_path, key_path, cert_path, cn);
    int rc = system(cmd);
    (void)unlink(cnf_path);
    return rc;
}

static int
generate_cert(const char *cert_path, const char *key_path, const char *cn)
{
    return generate_cert_opt(cert_path, key_path, cn, "-nodes");
}

/* Generate an RSA-PSS-signed self-signed cert whose message digest is
 * SHA-512 (NOT SHA-256).  This is the case that exposes the
 * channel-binding bug: X509_get_signature_nid() yields NID_rsassaPss
 * (the digest lives in the PSS parameters, not the sig OID), so the
 * portable OBJ_find_sigid_algs path returns NID_undef and wrongly falls
 * back to SHA-256.  RFC 5929 requires the cert's REAL digest (SHA-512
 * here).  Returns 0 on success, non-zero if the toolchain cannot build
 * a PSS cert (caller then skips). */
static int
generate_pss_cert(const char *cert_path, const char *key_path, const char *cn)
{
    char cmd[1024], cnf_path[256];
    FILE *cnf_fp;
    int rc;
    size_t cert_len = strlen(cert_path);
    if (cert_len > sizeof(cnf_path) - sizeof(".cnf"))
        return -1;
    memcpy(cnf_path, cert_path, cert_len);
    memcpy(cnf_path + cert_len, ".cnf", sizeof(".cnf"));
    cnf_fp = fopen(cnf_path, "w");
    if (cnf_fp != NULL) {
        fprintf(cnf_fp,
            "[req]\nprompt = no\ndistinguished_name = dn\n"
            "[dn]\nCN = %s\n", cn);
        fclose(cnf_fp);
    }
    /* rsa_pss_keygen_md sets the key's mandated digest; -sha512 signs
     * the cert with SHA-512 under RSASSA-PSS. */
    snprintf(cmd, sizeof(cmd),
             "openssl req -x509 -newkey rsa-pss "
             "-pkeyopt rsa_keygen_bits:2048 "
             "-pkeyopt rsa_pss_keygen_md:sha512 "
             "-sha512 -nodes -days 1 -config %s "
             "-keyout %s -out %s -subj /CN=%s 2>/dev/null",
             cnf_path, key_path, cert_path, cn);
    rc = system(cmd);
    (void)unlink(cnf_path);
    return rc;
}

/* -------------------------------------------------------------------------
 * Helpers -- drive xtc_tls operations to completion over a poll(2) loop.
 * Shared by both the system-under-test side and the peer thread.
 * ----------------------------------------------------------------------- */

/* Drive a single 0-arg xtc_tls op until it returns != XTC_E_AGAIN, or
 * timeout_ms elapses.  Returns the final xtc return code. */
static int
poll_until_done(xtc_tls_t *tls, int fd,
                int (*fn)(xtc_tls_t *), int timeout_ms)
{
    for (;;) {
        int rc = fn(tls);
        if (rc != XTC_E_AGAIN)
            return rc;

        struct pollfd pfd;
        pfd.fd      = fd;
        pfd.events  = xtc_tls_wants_write(tls) ? POLLOUT : POLLIN;
        pfd.revents = 0;

        if (poll(&pfd, 1, timeout_ms) <= 0)
            return XTC_E_INTERNAL;  /* timeout or poll error */
    }
}

/* Drive xtc_tls_write until all bytes are sent or error. */
static int
tls_write_all(xtc_tls_t *tls, int fd,
              const void *buf, size_t len, int timeout_ms)
{
    size_t total = 0;
    while (total < len) {
        size_t n = 0;
        int rc = xtc_tls_write(tls, (const char *)buf + total,
                               len - total, &n);
        if (rc == XTC_OK) {
            total += n;
        } else if (rc == XTC_E_AGAIN) {
            struct pollfd pfd;
            pfd.fd      = fd;
            pfd.events  = xtc_tls_wants_write(tls) ? POLLOUT : POLLIN;
            pfd.revents = 0;
            if (poll(&pfd, 1, timeout_ms) <= 0)
                return XTC_E_INTERNAL;
        } else {
            return rc;
        }
    }
    return XTC_OK;
}

/* Drive xtc_tls_read until exactly `len` bytes arrive or error. */
static int
tls_read_exact(xtc_tls_t *tls, int fd,
               void *buf, size_t len, int timeout_ms)
{
    size_t total = 0;
    while (total < len) {
        size_t n = 0;
        int rc = xtc_tls_read(tls, (char *)buf + total,
                              len - total, &n);
        if (rc == XTC_OK) {
            if (n == 0)
                return XTC_E_INTERNAL;  /* unexpected EOF */
            total += n;
        } else if (rc == XTC_E_AGAIN) {
            struct pollfd pfd;
            pfd.fd      = fd;
            pfd.events  = xtc_tls_wants_write(tls) ? POLLOUT : POLLIN;
            pfd.revents = 0;
            if (poll(&pfd, 1, timeout_ms) <= 0)
                return XTC_E_INTERNAL;
        } else {
            return rc;
        }
    }
    return XTC_OK;
}

static int
set_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1)
        return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* -------------------------------------------------------------------------
 * Client thread: connects via xtc_tls (CLIENT role) on the peer fd.
 *
 * Protocol:
 *   1. handshake
 *   2. Read exactly CLIENT_MSG_LEN bytes sent by the server.
 *   3. Echo them back.
 *   4. shutdown.
 * ----------------------------------------------------------------------- */

#define CLIENT_MSG_LEN 5

struct client_args {
    int   fd;         /* non-blocking socketpair peer fd */
    int   rc;         /* 0 = success; non-zero = error */
    char  echoed[CLIENT_MSG_LEN + 1];
};

static void *
client_thread(void *arg)
{
    struct client_args *a   = (struct client_args *)arg;
    xtc_tls_opts_t      opts;
    xtc_tls_ctx_t      *ctx = NULL;
    xtc_tls_t          *tls = NULL;
    char                buf[CLIENT_MSG_LEN];

    a->rc = 1;   /* assume failure */

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    /* Self-signed server cert: opt out of server verification.  Since
     * 1.50 a zeroed opts would verify it (and fail). */
    opts.verify_peer_mode = XTC_TLS_VERIFY_NONE;
    opts.min_version = XTC_TLS_VER_12;

    if (xtc_tls_ctx_create(XTC_TLS_CLIENT, &opts, &ctx) != XTC_OK)
        goto done;
    if (xtc_tls_create(ctx, a->fd, &tls) != XTC_OK)
        goto done;

    if (poll_until_done(tls, a->fd, xtc_tls_handshake, 5000) != XTC_OK)
        goto done;

    if (tls_read_exact(tls, a->fd, buf, CLIENT_MSG_LEN, 5000) != XTC_OK)
        goto done;

    if (tls_write_all(tls, a->fd, buf, CLIENT_MSG_LEN, 5000) != XTC_OK)
        goto done;

    (void)xtc_tls_shutdown(tls);

    memcpy(a->echoed, buf, CLIENT_MSG_LEN);
    a->echoed[CLIENT_MSG_LEN] = '\0';
    a->rc = 0;

done:
    if (tls != NULL) xtc_tls_destroy(tls);
    if (ctx != NULL) xtc_tls_ctx_destroy(ctx);
    return arg;
}

/* Client that PRESENTS a certificate (mutual TLS), so the server side can
 * read the peer-cert introspection accessors. */
static void *
client_thread_with_cert(void *arg)
{
    struct client_args *a   = (struct client_args *)arg;
    xtc_tls_opts_t      opts;
    xtc_tls_ctx_t      *ctx = NULL;
    xtc_tls_t          *tls = NULL;
    char                buf[CLIENT_MSG_LEN];

    a->rc = 1;

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.verify_peer_mode = XTC_TLS_VERIFY_NONE;   /* self-signed server */
    opts.min_version = XTC_TLS_VER_12;
    opts.cert_file   = TEST_CLI_CERT;     /* present our client cert */
    opts.key_file    = TEST_CLI_KEY;

    if (xtc_tls_ctx_create(XTC_TLS_CLIENT, &opts, &ctx) != XTC_OK)
        goto done;
    if (xtc_tls_create(ctx, a->fd, &tls) != XTC_OK)
        goto done;
    if (poll_until_done(tls, a->fd, xtc_tls_handshake, 5000) != XTC_OK)
        goto done;
    if (tls_read_exact(tls, a->fd, buf, CLIENT_MSG_LEN, 5000) != XTC_OK)
        goto done;
    if (tls_write_all(tls, a->fd, buf, CLIENT_MSG_LEN, 5000) != XTC_OK)
        goto done;
    (void)xtc_tls_shutdown(tls);
    memcpy(a->echoed, buf, CLIENT_MSG_LEN);
    a->echoed[CLIENT_MSG_LEN] = '\0';
    a->rc = 0;
done:
    if (tls != NULL) xtc_tls_destroy(tls);
    if (ctx != NULL) xtc_tls_ctx_destroy(ctx);
    return arg;
}

/* =========================================================================
 * Tests.
 * ======================================================================= */

/* -------------------------------------------------------------------------
 * test_server_ctx_create_destroy:
 *   Create a SERVER ctx with the runtime-generated cert+key.
 * ----------------------------------------------------------------------- */
static MunitResult
test_server_ctx_create_destroy(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t  opts;
    xtc_tls_ctx_t  *ctx = NULL;
    int             rc;

    (void)params;
    (void)data;

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.cert_file   = TEST_CERT_PATH;
    opts.key_file    = TEST_KEY_PATH;
    opts.min_version = XTC_TLS_VER_12;
    opts.verify_peer = 0;

    rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_ptr_not_null(ctx);

    xtc_tls_ctx_destroy(ctx);
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_handshake_roundtrip:
 *   Full loopback, server side under test, client side via xtc_tls:
 *     - socketpair -> both ends non-blocking
 *     - client thread: xtc_tls CLIENT handshake, read "hello", echo
 *     - server: xtc_tls_handshake loop, write "hello", read echo
 *     - assert echo == "hello"
 * ----------------------------------------------------------------------- */
static MunitResult
test_server_handshake_roundtrip(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t  opts;
    xtc_tls_ctx_t  *ctx   = NULL;
    xtc_tls_t      *tls   = NULL;
    struct client_args ca;
    pthread_t       tid;
    int             sv[2];
    int             rc;
    char            rbuf[CLIENT_MSG_LEN + 1];

    (void)params;
    (void)data;

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.cert_file   = TEST_CERT_PATH;
    opts.key_file    = TEST_KEY_PATH;
    opts.min_version = XTC_TLS_VER_12;
    opts.verify_peer = 0;

    rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_ptr_not_null(ctx);

    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int(set_nonblock(sv[1]), ==, 0);

    rc = xtc_tls_create(ctx, sv[0], &tls);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_ptr_not_null(tls);

    memset(&ca, 0, sizeof(ca));
    ca.fd = sv[1];
    ca.rc = 1;
    munit_assert_int(pthread_create(&tid, NULL, client_thread, &ca), ==, 0);

    rc = poll_until_done(tls, sv[0], xtc_tls_handshake, 5000);
    munit_assert_int(rc, ==, XTC_OK);

    rc = tls_write_all(tls, sv[0], "hello", CLIENT_MSG_LEN, 5000);
    munit_assert_int(rc, ==, XTC_OK);

    memset(rbuf, 0, sizeof(rbuf));
    rc = tls_read_exact(tls, sv[0], rbuf, CLIENT_MSG_LEN, 5000);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_memory_equal(CLIENT_MSG_LEN, rbuf, "hello");

    (void)xtc_tls_shutdown(tls);

    pthread_join(tid, NULL);
    munit_assert_int(ca.rc, ==, 0);
    munit_assert_memory_equal(CLIENT_MSG_LEN, ca.echoed, "hello");

    xtc_tls_destroy(tls);
    xtc_tls_ctx_destroy(ctx);
    close(sv[0]);
    close(sv[1]);

    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_handshake_deadline (2.4):
 *   xtc_tls_by_fd finds the session of an fd until it is destroyed, and
 *   xtc_tls_handshake_deadline drives a fiber's handshake to completion
 *   against a client thread, then times out against a peer that never
 *   speaks, at about its deadline, without blocking the loop.
 * ----------------------------------------------------------------------- */
struct hsd {
    xtc_tls_t *tls;
    int64_t    deadline;
    int        rc;
    int64_t    took;
    int        peer_ran;
};

static void
hsd_fiber(void *arg)
{
    struct hsd *h = arg;
    int64_t t0 = xtc_clock_mono();
    h->rc = xtc_tls_handshake_deadline(h->tls, t0 + h->deadline);
    h->took = xtc_clock_mono() - t0;
}

static void
hsd_peer(void *arg)
{
    struct hsd *h = arg;
    (void)xtc_proc_sleep(10 * 1000 * 1000);
    h->peer_ran = 1;
}

/* The coroutine forms: through 2.7 the wait asked for a pid, so a
 * coroutine polled on the loop thread and the peer could not run. */
static intptr_t
hsd_coro(void *arg)
{
    hsd_fiber(arg);
    return 0;
}

static intptr_t
hsd_coro_peer(void *arg)
{
    struct hsd *h = arg;
    while (h->took == 0) {
        h->peer_ran++;
        xtc_yield();
    }
    return 0;
}

static MunitResult
test_server_handshake_deadline(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t  opts;
    xtc_tls_ctx_t  *ctx = NULL;
    xtc_loop_t     *loop = NULL;
    struct client_args ca;
    struct hsd      h;
    pthread_t       tid;
    int             sv[2], rc;
    char            rbuf[CLIENT_MSG_LEN + 1];

    (void)params;
    (void)data;

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.cert_file   = TEST_CERT_PATH;
    opts.key_file    = TEST_KEY_PATH;
    opts.min_version = XTC_TLS_VER_12;
    munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx), ==,
                     XTC_OK);

    /* 1. Completes, from a fiber, with the session found by its fd. */
    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int(set_nonblock(sv[1]), ==, 0);
    memset(&h, 0, sizeof h);
    munit_assert_int(xtc_tls_create(ctx, sv[0], &h.tls), ==, XTC_OK);
    munit_assert_ptr_equal(xtc_tls_by_fd(sv[0]), h.tls);
    munit_assert_ptr_null(xtc_tls_by_fd(sv[1]));
    munit_assert_ptr_null(xtc_tls_by_fd(-1));
    memset(&ca, 0, sizeof(ca));
    ca.fd = sv[1];
    ca.rc = 1;
    munit_assert_int(pthread_create(&tid, NULL, client_thread, &ca), ==, 0);
    h.deadline = 5LL * 1000 * 1000 * 1000;
    munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
    munit_assert_int(xtc_proc_spawn(loop, hsd_fiber, &h, NULL, NULL), ==,
                     XTC_OK);
    munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
    munit_assert_int(h.rc, ==, XTC_OK);
    rc = tls_write_all(h.tls, sv[0], "hello", CLIENT_MSG_LEN, 5000);
    munit_assert_int(rc, ==, XTC_OK);
    memset(rbuf, 0, sizeof rbuf);
    munit_assert_int(tls_read_exact(xtc_tls_by_fd(sv[0]), sv[0], rbuf,
                     CLIENT_MSG_LEN, 5000), ==, XTC_OK);
    (void)xtc_tls_shutdown(h.tls);
    pthread_join(tid, NULL);
    munit_assert_int(ca.rc, ==, 0);
    xtc_tls_destroy(h.tls);
    munit_assert_ptr_null(xtc_tls_by_fd(sv[0]));
    close(sv[0]);
    close(sv[1]);

    /* 2. A peer that never speaks: the deadline ends it, and the loop
     * ran other work meanwhile. */
    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    memset(&h, 0, sizeof h);
    munit_assert_int(xtc_tls_create(ctx, sv[0], &h.tls), ==, XTC_OK);
    h.deadline = 100LL * 1000 * 1000;
    munit_assert_int(xtc_proc_spawn(loop, hsd_fiber, &h, NULL, NULL), ==,
                     XTC_OK);
    munit_assert_int(xtc_proc_spawn(loop, hsd_peer, &h, NULL, NULL), ==,
                     XTC_OK);
    munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
    xtc_loop_destroy(loop);
    munit_assert_int(h.rc, ==, XTC_E_TIMEDOUT);
    munit_assert_int64(h.took, >=, 90LL * 1000 * 1000);
    munit_assert_int64(h.took, <, 2000LL * 1000 * 1000);
    munit_assert_int(h.peer_ran, ==, 1);
    /* 3. The same from a coroutine: it parks, and the ticker runs. */
    h.took = 0;
    h.peer_ran = 0;
    munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
    munit_assert_int(xtc_coro_spawn(loop, hsd_coro, &h, NULL), ==, XTC_OK);
    munit_assert_int(xtc_coro_spawn(loop, hsd_coro_peer, &h, NULL), ==,
                     XTC_OK);
    munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
    xtc_loop_destroy(loop);
    munit_assert_int(h.rc, ==, XTC_E_TIMEDOUT);
    munit_assert_int64(h.took, >=, 90LL * 1000 * 1000);
    munit_assert_int(h.peer_ran, >, 1);
    /* Off a proc: poll(2), the same deadline. */
    munit_assert_int(xtc_tls_handshake_deadline(h.tls,
                     xtc_clock_mono() + 20 * 1000 * 1000), ==,
                     V3_RUNOUT); /* 3.0: xtc_tls_handshake_deadline */
    munit_assert_int(xtc_tls_handshake_deadline(NULL, -1), ==, XTC_E_INVAL);
    xtc_tls_destroy(h.tls);
    close(sv[0]);
    close(sv[1]);
    xtc_tls_ctx_destroy(ctx);
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_alpn:
 *   Create a SERVER ctx with ALPN h2 preference; exercise the ALPN path.
 * ----------------------------------------------------------------------- */
static MunitResult
test_server_alpn(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t  opts;
    xtc_tls_ctx_t  *ctx = NULL;
    int             rc;

    (void)params;
    (void)data;

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.cert_file   = TEST_CERT_PATH;
    opts.key_file    = TEST_KEY_PATH;
    opts.min_version = XTC_TLS_VER_12;
    opts.verify_peer = 0;
    /* Wire-form ALPN: h2 then http/1.1 */
    opts.alpn_protos = "\x02h2\x08http/1.1";

    rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_ptr_not_null(ctx);

    xtc_tls_ctx_destroy(ctx);
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_tls_create_bad_args:
 *   xtc_tls_create guard rails after ctx_create succeeded.
 * ----------------------------------------------------------------------- */
static MunitResult
test_server_tls_create_bad_args(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t  opts;
    xtc_tls_ctx_t  *ctx = NULL;
    xtc_tls_t      *tls = NULL;
    int             rc;

    (void)params;
    (void)data;

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.cert_file = TEST_CERT_PATH;
    opts.key_file  = TEST_KEY_PATH;

    rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx);
    munit_assert_int(rc, ==, XTC_OK);

    rc = xtc_tls_create(NULL, 3, &tls);
    munit_assert_int(rc, ==, XTC_E_INVAL);

    rc = xtc_tls_create(ctx, -1, &tls);
    munit_assert_int(rc, ==, XTC_E_INVAL);

    rc = xtc_tls_create(ctx, 3, NULL);
    munit_assert_int(rc, ==, XTC_E_INVAL);

    xtc_tls_ctx_destroy(ctx);
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_bad_cert_path:
 *   xtc_tls_ctx_create with non-existent cert returns XTC_E_INVAL.
 * ----------------------------------------------------------------------- */
/* -------------------------------------------------------------------------
 * test_server_extended_opts:
 *   Create a SERVER ctx using the v1.24.0 additions (cipher_list,
 *   ciphersuites_13, groups, prefer_server_ciphers, verify_peer_mode
 *   REQUEST), run a full loopback handshake, then exercise every
 *   post-handshake introspection accessor on the connected server side.
 * ----------------------------------------------------------------------- */
static MunitResult
test_server_extended_opts(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t  opts;
    xtc_tls_ctx_t  *ctx   = NULL;
    xtc_tls_t      *tls   = NULL;
    struct client_args ca;
    pthread_t       tid;
    int             sv[2];
    int             rc;
    char            rbuf[CLIENT_MSG_LEN + 1];
    const char     *ver, *cip;
    unsigned char   hash[64];
    size_t          hlen = 0;

    (void)params;
    (void)data;

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.cert_file        = TEST_CERT_PATH;
    opts.key_file         = TEST_KEY_PATH;
    opts.min_version      = XTC_TLS_VER_12;
    /* tri-state: request a client cert but do not require one */
    opts.verify_peer_mode = XTC_TLS_VERIFY_REQUEST;
#if defined(XTC_TLS_BACKEND_OPENSSL)
    /* The other backends refuse these (test_server_no_option_ignored). */
    opts.cipher_list      = "HIGH:!aNULL:!MD5";
#if !defined(OPENSSL_IS_BORINGSSL)
    opts.ciphersuites_13  = "TLS_AES_256_GCM_SHA384:TLS_AES_128_GCM_SHA256";
#endif
    opts.groups           = "X25519:prime256v1";
    opts.prefer_server_ciphers = 1;
#endif

    rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_ptr_not_null(ctx);

    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int(set_nonblock(sv[1]), ==, 0);

    rc = xtc_tls_create(ctx, sv[0], &tls);
    munit_assert_int(rc, ==, XTC_OK);

    memset(&ca, 0, sizeof(ca));
    ca.fd = sv[1];
    ca.rc = 1;
    munit_assert_int(pthread_create(&tid, NULL, client_thread, &ca), ==, 0);

    rc = poll_until_done(tls, sv[0], xtc_tls_handshake, 5000);
    munit_assert_int(rc, ==, XTC_OK);

    /*
     * --- introspection accessors (server side, post-handshake) ---
     * Only the OpenSSL backend implements these; the others stub them
     * to NULL / XTC_E_NOSYS.  Detect which contract applies from one
     * accessor and assert accordingly, so this test is meaningful on
     * OpenSSL and still passes (verifying the stub contract) elsewhere.
     */
    ver = xtc_tls_get_version(tls);
    if (ver == NULL) {
        /* Backend without introspection: assert the stub contract. */
        munit_assert_ptr_null((void *)xtc_tls_get_cipher(tls));
        munit_assert_int(xtc_tls_get_cipher_bits(tls), ==, 0);
        munit_assert_int(xtc_tls_get_server_cert_hash(tls, hash,
            sizeof(hash), &hlen), ==, XTC_E_NOSYS);
    } else {
        munit_assert_true(strncmp(ver, "TLS", 3) == 0);

        cip = xtc_tls_get_cipher(tls);
        munit_assert_ptr_not_null(cip);
        munit_assert_size(strlen(cip), >, 0);

        munit_assert_int(xtc_tls_get_cipher_bits(tls), >=, 128);

        /* The client presented no cert (REQUEST, not REQUIRE), so there
         * is no peer cert on the server side -- the query must say so,
         * not crash. */
        munit_assert_int(xtc_tls_has_peer_cert(tls), ==, 0);

        /* Channel binding: the server hashes its OWN certificate.  Must
         * succeed and produce a plausible digest length. */
        rc = xtc_tls_get_server_cert_hash(tls, hash, sizeof(hash), &hlen);
        munit_assert_int(rc, ==, XTC_OK);
        munit_assert_size(hlen, >=, 32);   /* >= SHA-256 */
        munit_assert_size(hlen, <=, sizeof(hash));

        /* A too-small buffer is a clean XTC_E_RANGE, not an overflow. */
        {
            unsigned char tiny[4];
            size_t tl = 0;
            munit_assert_int(
                xtc_tls_get_server_cert_hash(tls, tiny, sizeof(tiny), &tl),
                ==, XTC_E_RANGE);
        }

        /* NULL-arg guards. */
        munit_assert_ptr_null((void *)xtc_tls_get_version(NULL));
        munit_assert_int(xtc_tls_get_alpn_selected(tls, NULL, NULL),
            ==, XTC_E_INVAL);
    }

    /* Data still flows after all the introspection. */
    rc = tls_write_all(tls, sv[0], "hello", CLIENT_MSG_LEN, 5000);
    munit_assert_int(rc, ==, XTC_OK);
    memset(rbuf, 0, sizeof(rbuf));
    rc = tls_read_exact(tls, sv[0], rbuf, CLIENT_MSG_LEN, 5000);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_memory_equal(CLIENT_MSG_LEN, rbuf, "hello");

    (void)xtc_tls_shutdown(tls);
    pthread_join(tid, NULL);

    xtc_tls_destroy(tls);
    xtc_tls_ctx_destroy(ctx);
    close(sv[0]);
    close(sv[1]);
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_pss_channel_binding:
 *   RFC 5929 tls-server-end-point with an RSA-PSS-signed server cert
 *   whose real digest is SHA-512.  xtc_tls_get_server_cert_hash must
 *   return the SHA-512 (64-byte) hash -- NOT fall back to SHA-256 (32).
 *   Regression for the channel-binding bug where
 *   OBJ_find_sigid_algs(NID_rsassaPss) returns NID_undef.  Also exercises
 *   xtc_tls_get_verify_error's success contract.  Skips if the toolchain
 *   cannot mint a PSS cert or the backend has no introspection.
 * ----------------------------------------------------------------------- */
static MunitResult
test_server_pss_channel_binding(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t  opts;
    xtc_tls_ctx_t  *ctx = NULL;
    xtc_tls_t      *tls = NULL;
    struct client_args ca;
    pthread_t       tid;
    int             sv[2];
    int             rc;
    unsigned char   hash[64];
    size_t          hlen = 0;
    long            verr = 12345;
    char            vbuf[128];

    (void)params;
    (void)data;

    if (generate_pss_cert(TEST_PSS_CERT, TEST_PSS_KEY, "localhost") != 0)
        return MUNIT_SKIP;   /* toolchain cannot build an RSA-PSS cert */

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.cert_file   = TEST_PSS_CERT;
    opts.key_file    = TEST_PSS_KEY;
    opts.min_version = XTC_TLS_VER_12;

    rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx);
    if (rc != XTC_OK) {
        /* Some backends reject an RSA-PSS key; not this test's concern. */
        (void)unlink(TEST_PSS_CERT); (void)unlink(TEST_PSS_KEY);
        return MUNIT_SKIP;
    }

    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int(set_nonblock(sv[1]), ==, 0);
    rc = xtc_tls_create(ctx, sv[0], &tls);
    munit_assert_int(rc, ==, XTC_OK);

    memset(&ca, 0, sizeof(ca));
    ca.fd = sv[1];
    ca.rc = 1;
    munit_assert_int(pthread_create(&tid, NULL, client_thread, &ca), ==, 0);

    rc = poll_until_done(tls, sv[0], xtc_tls_handshake, 5000);
    if (rc != XTC_OK) {
        /* A backend that cannot handshake with an RSA-PSS server key
         * (e.g. the GnuTLS build path returns XTC_E_NOSYS here) has
         * nothing to test for PSS channel binding -- skip cleanly
         * rather than fail.  The OpenSSL backend, which this bug is
         * about, completes the handshake and runs the assertions below. */
        (void)xtc_tls_shutdown(tls);
        pthread_join(tid, NULL);
        xtc_tls_destroy(tls);
        xtc_tls_ctx_destroy(ctx);
        close(sv[0]);
        close(sv[1]);
        (void)unlink(TEST_PSS_CERT);
        (void)unlink(TEST_PSS_KEY);
        return MUNIT_SKIP;
    }
    /* If the backend stubs introspection (get_version == NULL: GnuTLS/
     * wolfSSL/etc. do not implement these accessors), assert the NOSYS
     * contract and skip the PSS-specific check.  Only OpenSSL, the
     * backend this bug concerns, exposes the real cert hash. */
    if (xtc_tls_get_version(tls) == NULL) {
        munit_assert_int(xtc_tls_get_server_cert_hash(tls, hash,
            sizeof(hash), &hlen), ==, XTC_E_NOSYS);
        (void)xtc_tls_shutdown(tls);
        pthread_join(tid, NULL);
        xtc_tls_destroy(tls);
        xtc_tls_ctx_destroy(ctx);
        close(sv[0]); close(sv[1]);
        (void)unlink(TEST_PSS_CERT); (void)unlink(TEST_PSS_KEY);
        return MUNIT_SKIP;
    }
    /* THE regression assertion: the PSS cert's true digest is
     * SHA-512, so the channel-binding hash MUST be 64 bytes.  The
     * old OBJ_find_sigid_algs path returned NID_undef for PSS and
     * fell back to SHA-256 (32 bytes) -- this asserts != that. */
    rc = xtc_tls_get_server_cert_hash(tls, hash, sizeof(hash), &hlen);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_size(hlen, ==, 64);   /* SHA-512, not SHA-256 */

    /* verify-error accessor: no client cert requested, so the
     * server-side verify result is X509_V_OK (0) with a readable
     * string, and the success contract holds. */
    rc = xtc_tls_get_verify_error(tls, &verr, vbuf, sizeof(vbuf));
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_long(verr, ==, 0);          /* X509_V_OK */
    munit_assert_size(strlen(vbuf), >, 0);
    /* NULL tls -> XTC_E_INVAL; NULL out-args are allowed. */
    munit_assert_int(xtc_tls_get_verify_error(NULL, &verr, vbuf,
        sizeof(vbuf)), ==, XTC_E_INVAL);
    munit_assert_int(xtc_tls_get_verify_error(tls, NULL, NULL, 0),
        ==, XTC_OK);

    (void)xtc_tls_shutdown(tls);
    pthread_join(tid, NULL);
    xtc_tls_destroy(tls);
    xtc_tls_ctx_destroy(ctx);
    close(sv[0]);
    close(sv[1]);
    (void)unlink(TEST_PSS_CERT);
    (void)unlink(TEST_PSS_KEY);
    return MUNIT_OK;
}

static MunitResult
test_server_bad_cert_path(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t  opts;
    xtc_tls_ctx_t  *ctx = NULL;
    int             rc;

    (void)params;
    (void)data;

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.cert_file = "/tmp/xtc-nonexistent-cert-89ab.pem";
    opts.key_file  = "/tmp/xtc-nonexistent-key-89ab.pem";

    rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx);
    munit_assert_int(rc, ==, XTC_E_INVAL);
    munit_assert_ptr_null(ctx);
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_no_cert: a SERVER context with no certificate is accepted
 * by xtc_tls_ctx_create and xtc_tls_create on every backend, and the
 * missing certificate fails the HANDSHAKE, with XTC_E_INTERNAL, as any
 * other hard TLS error does.  wolfSSL refused the xtc_tls_create instead,
 * with XTC_E_NOMEM, in every build without PSK; the others always
 * deferred.  The client (which verifies nothing, so only the missing
 * certificate can fail it) must fail too.
 * ----------------------------------------------------------------------- */
static MunitResult
test_server_no_cert(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t  opts;
    xtc_tls_ctx_t  *ctx = NULL;
    xtc_tls_t      *tls = NULL;
    struct client_args ca;
    pthread_t       tid;
    int             sv[2];
    int             rc;

    (void)params;
    (void)data;

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.min_version = XTC_TLS_VER_12;
    munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx), ==,
                     XTC_OK);
    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int(set_nonblock(sv[1]), ==, 0);
    munit_assert_int(xtc_tls_create(ctx, sv[0], &tls), ==, XTC_OK);
    munit_assert_ptr(xtc_tls_by_fd(sv[0]), ==, tls);

    memset(&ca, 0, sizeof(ca));
    ca.fd = sv[1];
    ca.rc = 1;
    munit_assert_int(pthread_create(&tid, NULL, client_thread, &ca), ==, 0);
    rc = poll_until_done(tls, sv[0], xtc_tls_handshake, 5000);
    munit_assert_int(rc, ==, XTC_E_INTERNAL);
    /* The client's handshake fails once the server end closes. */
    xtc_tls_destroy(tls);
    close(sv[0]);
    pthread_join(tid, NULL);
    munit_assert_int(ca.rc, !=, 0);

    xtc_tls_ctx_destroy(ctx);
    close(sv[1]);
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_peer_cert: mutual TLS.  A client that presents a cert with a
 * known CN lets the server read the peer-cert introspection accessors
 * (common name, subject DN, issuer DN, serial).  On a non-OpenSSL backend
 * these stub out; detect via xtc_tls_get_version like extended_opts does.
 * ----------------------------------------------------------------------- */
static MunitResult
test_server_peer_cert(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t  opts;
    xtc_tls_ctx_t  *ctx = NULL;
    xtc_tls_t      *tls = NULL;
    struct client_args ca;
    pthread_t       tid;
    int             sv[2];
    int             rc;
    char            rbuf[CLIENT_MSG_LEN + 1];

    (void)params; (void)data;

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.cert_file        = TEST_CERT_PATH;
    opts.key_file         = TEST_KEY_PATH;
    opts.min_version      = XTC_TLS_VER_12;
    opts.verify_peer_mode = XTC_TLS_VERIFY_REQUEST;   /* request client cert */
    /* Trust the client's self-signed cert as its own CA so REQUEST
     * verification passes and the peer cert is captured. */
    opts.ca_file          = TEST_CLI_CERT;

    rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx);
    munit_assert_int(rc, ==, XTC_OK);

    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int(set_nonblock(sv[1]), ==, 0);

    rc = xtc_tls_create(ctx, sv[0], &tls);
    munit_assert_int(rc, ==, XTC_OK);

    memset(&ca, 0, sizeof(ca));
    ca.fd = sv[1];
    ca.rc = 1;
    munit_assert_int(pthread_create(&tid, NULL, client_thread_with_cert,
        &ca), ==, 0);

    rc = poll_until_done(tls, sv[0], xtc_tls_handshake, 5000);
    munit_assert_int(rc, ==, XTC_OK);

    if (xtc_tls_get_version(tls) == NULL) {
        /* Backend without introspection: assert the stub contract, then
         * still drain the echo so the client thread completes. */
        char cn[256];
        munit_assert_int(
            xtc_tls_get_peer_common_name(tls, cn, sizeof cn),
            ==, XTC_E_NOSYS);
    } else {
        char cn[256], sub[512], iss[512], ser[128];
        /* The client presented a cert with CN=xtc-client. */
        munit_assert_int(xtc_tls_has_peer_cert(tls), ==, 1);
        munit_assert_int(
            xtc_tls_get_peer_common_name(tls, cn, sizeof cn), ==, XTC_OK);
        munit_assert_string_equal(cn, "xtc-client");
        munit_assert_int(
            xtc_tls_get_peer_subject_dn(tls, sub, sizeof sub), ==, XTC_OK);
        munit_assert_ptr_not_null(strstr(sub, "xtc-client"));
        munit_assert_int(
            xtc_tls_get_peer_issuer_dn(tls, iss, sizeof iss), ==, XTC_OK);
        munit_assert_size(strlen(iss), >, 0);
        munit_assert_int(
            xtc_tls_get_peer_serial(tls, ser, sizeof ser), ==, XTC_OK);
        munit_assert_size(strlen(ser), >, 0);

        /* NULL / zero-length guards. */
        munit_assert_int(
            xtc_tls_get_peer_common_name(NULL, cn, sizeof cn),
            ==, XTC_E_INVAL);
        munit_assert_int(
            xtc_tls_get_peer_common_name(tls, NULL, sizeof cn),
            ==, XTC_E_INVAL);
        munit_assert_int(
            xtc_tls_get_peer_common_name(tls, cn, 0), ==, XTC_E_INVAL);
    }

    /* Echo still flows. */
    rc = tls_write_all(tls, sv[0], "hello", CLIENT_MSG_LEN, 5000);
    munit_assert_int(rc, ==, XTC_OK);
    memset(rbuf, 0, sizeof(rbuf));
    rc = tls_read_exact(tls, sv[0], rbuf, CLIENT_MSG_LEN, 5000);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_memory_equal(CLIENT_MSG_LEN, rbuf, "hello");

    (void)xtc_tls_shutdown(tls);
    pthread_join(tid, NULL);
    munit_assert_int(ca.rc, ==, 0);

    xtc_tls_destroy(tls);
    xtc_tls_ctx_destroy(ctx);
    close(sv[0]);
    close(sv[1]);
    return MUNIT_OK;
}

/* =========================================================================
 * Suite setup / teardown -- write/remove temp PEM files.
 * ======================================================================= */

/* -------------------------------------------------------------------------
 * SNI-sending client thread: sets the SNI host via xtc_tls_set_hostname
 * so the server's ClientHello callback fires with SNI_HOSTNAME.
 * ----------------------------------------------------------------------- */
static void *
client_thread_sni(void *arg)
{
    struct client_args *a   = (struct client_args *)arg;
    xtc_tls_opts_t      opts;
    xtc_tls_ctx_t      *ctx = NULL;
    xtc_tls_t          *tls = NULL;
    char                buf[CLIENT_MSG_LEN];

    a->rc = 1;
    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.verify_peer_mode = XTC_TLS_VERIFY_NONE;   /* self-signed server */
    opts.min_version = XTC_TLS_VER_12;

    if (xtc_tls_ctx_create(XTC_TLS_CLIENT, &opts, &ctx) != XTC_OK)
        goto done;
    if (xtc_tls_create(ctx, a->fd, &tls) != XTC_OK)
        goto done;
    if (xtc_tls_set_hostname(tls, SNI_HOSTNAME) != XTC_OK)
        goto done;
    if (poll_until_done(tls, a->fd, xtc_tls_handshake, 5000) != XTC_OK)
        goto done;
    if (tls_read_exact(tls, a->fd, buf, CLIENT_MSG_LEN, 5000) != XTC_OK)
        goto done;
    if (tls_write_all(tls, a->fd, buf, CLIENT_MSG_LEN, 5000) != XTC_OK)
        goto done;
    (void)xtc_tls_shutdown(tls);
    memcpy(a->echoed, buf, CLIENT_MSG_LEN);
    a->echoed[CLIENT_MSG_LEN] = '\0';
    a->rc = 0;
done:
    if (tls != NULL) xtc_tls_destroy(tls);
    if (ctx != NULL) xtc_tls_ctx_destroy(ctx);
    return arg;
}

/* The SNI selector: fires with the requested host, returns the alternate
 * server context so the handshake presents the SNI cert.  Records the
 * host it saw so the test can assert the callback actually ran. */
static char        g_sni_seen[256];
static int         g_sni_fired;
static xtc_tls_ctx_t *g_sni_alt_ctx;

static xtc_tls_ctx_t *
sni_selector(xtc_tls_t *tls, const char *server_name, void *userdata)
{
    (void)tls;
    (void)userdata;
    g_sni_fired = 1;
    g_sni_seen[0] = '\0';
    if (server_name != NULL) {
        strncpy(g_sni_seen, server_name, sizeof(g_sni_seen) - 1);
        g_sni_seen[sizeof(g_sni_seen) - 1] = '\0';
        if (strcmp(server_name, SNI_HOSTNAME) == 0)
            return g_sni_alt_ctx;   /* swap to the tenant cert */
    }
    return NULL;   /* keep the default cert */
}

/* -------------------------------------------------------------------------
 * test_server_sni_select:
 *   Client sends SNI = SNI_HOSTNAME; the server's ClientHello callback
 *   fires, sees the host, and swaps in the alternate context.  Assert
 *   the callback ran with the right host and the handshake completed.
 * ----------------------------------------------------------------------- */
static MunitResult
test_server_sni_select(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t  opts, alt_opts;
    xtc_tls_ctx_t  *ctx = NULL;
    xtc_tls_t      *tls = NULL;
    struct client_args ca;
    pthread_t       tid;
    int             sv[2], rc;
    char            rbuf[CLIENT_MSG_LEN + 1];

    (void)params;
    (void)data;

    g_sni_fired = 0;
    g_sni_seen[0] = '\0';

    /* Alternate (tenant) context. */
    memset(&alt_opts, 0, sizeof(alt_opts));
    alt_opts.size = sizeof alt_opts;
    alt_opts.cert_file   = TEST_SNI_CERT;
    alt_opts.key_file    = TEST_SNI_KEY;
    alt_opts.min_version = XTC_TLS_VER_12;
    rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &alt_opts, &g_sni_alt_ctx);
    munit_assert_int(rc, ==, XTC_OK);

    /* Default context, with the SNI selector installed. */
    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.cert_file   = TEST_CERT_PATH;
    opts.key_file    = TEST_KEY_PATH;
    opts.min_version = XTC_TLS_VER_12;
    rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx);
    munit_assert_int(rc, ==, XTC_OK);
    rc = xtc_tls_ctx_set_sni_cb(ctx, sni_selector, NULL);
    if (rc == XTC_E_NOSYS) {
        /* Backend without ClientHello context selection (only OpenSSL
         * implements it); nothing to exercise here. */
        xtc_tls_ctx_destroy(ctx);
        xtc_tls_ctx_destroy(g_sni_alt_ctx);
        g_sni_alt_ctx = NULL;
        return MUNIT_SKIP;
    }
    munit_assert_int(rc, ==, XTC_OK);
    /* Registering on a CLIENT context is refused. */
    {
        xtc_tls_ctx_t *cli = NULL;
        xtc_tls_opts_t co = XTC_TLS_OPTS_INIT;
        co.verify_peer_mode = XTC_TLS_VERIFY_NONE;   /* no ca_file */
        munit_assert_int(xtc_tls_ctx_create(XTC_TLS_CLIENT, &co, &cli), ==, XTC_OK);
        munit_assert_int(xtc_tls_ctx_set_sni_cb(cli, sni_selector, NULL),
                         ==, XTC_E_NOSYS);
        xtc_tls_ctx_destroy(cli);
    }

    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int(set_nonblock(sv[1]), ==, 0);

    rc = xtc_tls_create(ctx, sv[0], &tls);
    munit_assert_int(rc, ==, XTC_OK);

    memset(&ca, 0, sizeof(ca));
    ca.fd = sv[1];
    ca.rc = 1;
    munit_assert_int(pthread_create(&tid, NULL, client_thread_sni, &ca), ==, 0);

    rc = poll_until_done(tls, sv[0], xtc_tls_handshake, 5000);
    munit_assert_int(rc, ==, XTC_OK);
    rc = tls_write_all(tls, sv[0], "hello", CLIENT_MSG_LEN, 5000);
    munit_assert_int(rc, ==, XTC_OK);
    memset(rbuf, 0, sizeof(rbuf));
    rc = tls_read_exact(tls, sv[0], rbuf, CLIENT_MSG_LEN, 5000);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_memory_equal(CLIENT_MSG_LEN, rbuf, "hello");
    (void)xtc_tls_shutdown(tls);
    pthread_join(tid, NULL);
    munit_assert_int(ca.rc, ==, 0);

    /* The callback fired with exactly the client's SNI host. */
    munit_assert_int(g_sni_fired, ==, 1);
    munit_assert_string_equal(g_sni_seen, SNI_HOSTNAME);

    xtc_tls_destroy(tls);
    xtc_tls_ctx_destroy(ctx);
    xtc_tls_ctx_destroy(g_sni_alt_ctx);
    g_sni_alt_ctx = NULL;
    close(sv[0]);
    close(sv[1]);
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * Custom-transport plumbing: a caller-owned fd wrapped in read/write
 * callbacks, exactly the shape a consumer uses to own recv/send.  A
 * pre-TLS pushback buffer is prepended to the read stream to exercise
 * the "bytes already read off the socket" case.
 * ----------------------------------------------------------------------- */
struct xport {
    int    fd;
    const unsigned char *pushback;   /* bytes to feed before the socket */
    size_t pushback_len;
    size_t pushback_off;
};

static int
xport_read(void *ud, void *buf, size_t len)
{
    struct xport *x = (struct xport *)ud;
    ssize_t n;
    /* Drain the pushback buffer first (the pre-TLS raw_buf case). */
    if (x->pushback_off < x->pushback_len) {
        size_t avail = x->pushback_len - x->pushback_off;
        size_t take  = len < avail ? len : avail;
        memcpy(buf, x->pushback + x->pushback_off, take);
        x->pushback_off += take;
        return (int)take;
    }
    n = read(x->fd, buf, len);
    if (n > 0)
        return (int)n;
    if (n == 0)
        return 0;   /* EOF */
    if (errno == EAGAIN || errno == EWOULDBLOCK)
        return XTC_E_AGAIN;
    return XTC_E_INTERNAL;
}

static int
xport_write(void *ud, const void *buf, size_t len)
{
    struct xport *x = (struct xport *)ud;
    ssize_t n = write(x->fd, buf, len);
    if (n > 0)
        return (int)n;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return XTC_E_AGAIN;
    return XTC_E_INTERNAL;
}

/* -------------------------------------------------------------------------
 * test_server_transport_roundtrip:
 *   The server drives its TLS state machine through a caller-supplied
 *   transport (BIO callbacks) instead of an fd, and completes a full
 *   handshake + echo against a normal xtc_tls client.
 * ----------------------------------------------------------------------- */
static MunitResult
test_server_transport_roundtrip(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t  opts;
    xtc_tls_ctx_t  *ctx = NULL;
    xtc_tls_t      *tls = NULL;
    struct client_args ca;
    struct xport    x;
    xtc_tls_transport_t xt = XTC_TLS_TRANSPORT_INIT;
    pthread_t       tid;
    int             sv[2], rc;
    char            rbuf[CLIENT_MSG_LEN + 1];

    (void)params;
    (void)data;

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.cert_file   = TEST_CERT_PATH;
    opts.key_file    = TEST_KEY_PATH;
    opts.min_version = XTC_TLS_VER_12;
    rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx);
    munit_assert_int(rc, ==, XTC_OK);

    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int(set_nonblock(sv[1]), ==, 0);

    /* Bad-arg guards on the new entry point.  A backend that does not
     * implement custom transport returns XTC_E_NOSYS for every call;
     * detect that and skip. */
    memset(&xt, 0, sizeof(xt));
    xt.size = sizeof xt;
    rc = xtc_tls_create_transport(NULL, &xt, &tls);
    if (rc == XTC_E_NOSYS) {
        xtc_tls_ctx_destroy(ctx);
        close(sv[0]);
        close(sv[1]);
        return MUNIT_SKIP;
    }
    munit_assert_int(rc, ==, XTC_E_INVAL);
    munit_assert_int(xtc_tls_create_transport(ctx, &xt, &tls), ==, XTC_E_INVAL);

    memset(&x, 0, sizeof(x));
    x.fd = sv[0];
    xt.read_cb  = xport_read;
    xt.write_cb = xport_write;
    xt.userdata = &x;
    rc = xtc_tls_create_transport(ctx, &xt, &tls);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_ptr_not_null(tls);

    memset(&ca, 0, sizeof(ca));
    ca.fd = sv[1];
    ca.rc = 1;
    munit_assert_int(pthread_create(&tid, NULL, client_thread, &ca), ==, 0);

    rc = poll_until_done(tls, sv[0], xtc_tls_handshake, 5000);
    munit_assert_int(rc, ==, XTC_OK);
    rc = tls_write_all(tls, sv[0], "hello", CLIENT_MSG_LEN, 5000);
    munit_assert_int(rc, ==, XTC_OK);
    memset(rbuf, 0, sizeof(rbuf));
    rc = tls_read_exact(tls, sv[0], rbuf, CLIENT_MSG_LEN, 5000);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_memory_equal(CLIENT_MSG_LEN, rbuf, "hello");
    (void)xtc_tls_shutdown(tls);
    pthread_join(tid, NULL);
    munit_assert_int(ca.rc, ==, 0);
    munit_assert_memory_equal(CLIENT_MSG_LEN, ca.echoed, "hello");

    xtc_tls_destroy(tls);
    xtc_tls_ctx_destroy(ctx);
    close(sv[0]);
    close(sv[1]);
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * One server handshake under `sopts' against `client' (a client_thread*
 * variant).  Returns the SERVER's handshake rc; on success the echo round
 * trip must also work.  *cli_rc gets the client thread's rc.
 * ----------------------------------------------------------------------- */
static int
serve_one(const xtc_tls_opts_t *sopts, void *(*client)(void *), int *cli_rc)
{
    xtc_tls_ctx_t  *ctx = NULL;
    xtc_tls_t      *tls = NULL;
    struct client_args ca;
    pthread_t       tid;
    int             sv[2], rc;
    char            rbuf[CLIENT_MSG_LEN + 1];

    munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, sopts, &ctx),
                     ==, XTC_OK);
    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int(set_nonblock(sv[1]), ==, 0);
    munit_assert_int(xtc_tls_create(ctx, sv[0], &tls), ==, XTC_OK);

    memset(&ca, 0, sizeof(ca));
    ca.fd = sv[1];
    ca.rc = 1;
    munit_assert_int(pthread_create(&tid, NULL, client, &ca), ==, 0);

    rc = poll_until_done(tls, sv[0], xtc_tls_handshake, 5000);
    if (rc == XTC_OK) {
        munit_assert_int(tls_write_all(tls, sv[0], "hello",
                         CLIENT_MSG_LEN, 5000), ==, XTC_OK);
        memset(rbuf, 0, sizeof(rbuf));
        munit_assert_int(tls_read_exact(tls, sv[0], rbuf,
                         CLIENT_MSG_LEN, 5000), ==, XTC_OK);
        munit_assert_memory_equal(CLIENT_MSG_LEN, rbuf, "hello");
        (void)xtc_tls_shutdown(tls);
    } else {
        /* A post-handshake reject sends no alert on every backend; EOF
         * the client's read instead of making it wait out its poll.
         * SHUT_WR only: the client may still write without SIGPIPE. */
        (void)shutdown(sv[0], SHUT_WR);
    }
    pthread_join(tid, NULL);
    *cli_rc = ca.rc;

    xtc_tls_destroy(tls);
    xtc_tls_ctx_destroy(ctx);
    close(sv[0]);
    close(sv[1]);
    return rc;
}

/* -------------------------------------------------------------------------
 * test_server_verify_modes (PLAN 19.27.8):
 *   The SERVER's verify_peer_mode must mean the same thing on every
 *   backend (before 1.50 GnuTLS, wolfSSL and mbedTLS ignored it and read
 *   only the legacy verify_peer int):
 *     REQUEST  -- ask for a client cert; accept a client that sends none;
 *                 reject one that sends a cert that does not verify.
 *     REQUIRE  -- also reject a client that sends none.
 *   The trusted-cert cases are the positive controls that keep the
 *   rejections from passing on an unrelated handshake failure.
 * ----------------------------------------------------------------------- */
static MunitResult
test_server_verify_modes(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t  opts;
    int             rc, cli_rc;

    (void)params;
    (void)data;

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.cert_file   = TEST_CERT_PATH;
    opts.key_file    = TEST_KEY_PATH;
    opts.min_version = XTC_TLS_VER_12;
    opts.ca_file     = TEST_CLI_CERT;   /* trusts the client's cert */

    /* REQUEST: no client cert -> accepted. */
    opts.verify_peer_mode = XTC_TLS_VERIFY_REQUEST;
    rc = serve_one(&opts, client_thread, &cli_rc);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_int(cli_rc, ==, 0);

    /* REQUEST: trusted client cert -> accepted. */
    rc = serve_one(&opts, client_thread_with_cert, &cli_rc);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_int(cli_rc, ==, 0);

    /* REQUIRE: trusted client cert -> accepted. */
    opts.verify_peer_mode = XTC_TLS_VERIFY_REQUIRE;
    rc = serve_one(&opts, client_thread_with_cert, &cli_rc);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_int(cli_rc, ==, 0);

    /* REQUIRE: no client cert -> REJECTED (the mode was a no-op on
     * GnuTLS / wolfSSL / mbedTLS before 1.50). */
    rc = serve_one(&opts, client_thread, &cli_rc);
    munit_assert_int(rc, !=, XTC_OK);
    munit_assert_int(cli_rc, !=, 0);

    /* REQUEST with a CA that did NOT issue the client cert: the client
     * presents a cert that does not verify -> REJECTED. */
    opts.verify_peer_mode = XTC_TLS_VERIFY_REQUEST;
    opts.ca_file          = TEST_FAKE_CA;
    rc = serve_one(&opts, client_thread_with_cert, &cli_rc);
    munit_assert_int(rc, !=, XTC_OK);
    munit_assert_int(cli_rc, !=, 0);

    /* Explicit NONE (and a zeroed opts: the SERVER default) does not
     * ask, so even the untrusted client cert is fine. */
    opts.verify_peer_mode = XTC_TLS_VERIFY_NONE;
    opts.verify_peer      = 1;   /* the mode wins over the legacy int */
    rc = serve_one(&opts, client_thread_with_cert, &cli_rc);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_int(cli_rc, ==, 0);
    opts.verify_peer_mode = XTC_TLS_VERIFY_DEFAULT;
    opts.verify_peer      = 0;
    rc = serve_one(&opts, client_thread_with_cert, &cli_rc);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_int(cli_rc, ==, 0);
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_first_io_checks_client:
 *   As test_tls_client's first_io_checks_name, for the server: a handshake
 *   that a read or a write runs must refuse the client certificates that
 *   xtc_tls_handshake refuses, in that same call: the read hands over
 *   nothing from a refused client, and the write sends it nothing.
 * ----------------------------------------------------------------------- */
struct talker {
    int    fd;
    size_t got;     /* bytes the server sent */
};

/* A client with a certificate that sends without being asked, as one whose
 * handshake went well may, and then takes what it gets. */
static void *
client_thread_talks(void *arg)
{
    struct talker *a = arg;
    xtc_tls_opts_t o = XTC_TLS_OPTS_INIT;
    xtc_tls_ctx_t *ctx = NULL;
    xtc_tls_t     *tls = NULL;
    struct pollfd  pfd;
    char           buf[CLIENT_MSG_LEN];
    size_t         n;
    int            rc;

    o.verify_peer_mode = XTC_TLS_VERIFY_NONE;
    o.cert_file = TEST_CLI_CERT;
    o.key_file  = TEST_CLI_KEY;
    if (xtc_tls_ctx_create(XTC_TLS_CLIENT, &o, &ctx) == XTC_OK &&
        xtc_tls_create(ctx, a->fd, &tls) == XTC_OK &&
        poll_until_done(tls, a->fd, xtc_tls_handshake, 5000) == XTC_OK &&
        tls_write_all(tls, a->fd, "hello", CLIENT_MSG_LEN, 5000) == XTC_OK)
        while (a->got < sizeof buf) {
            rc = xtc_tls_read(tls, buf, sizeof buf - a->got, &n);
            if (rc == XTC_OK && n > 0) {
                a->got += n;
                continue;
            }
            pfd.fd = a->fd;
            pfd.events = xtc_tls_wants_write(tls) ? POLLOUT : POLLIN;
            if (rc != XTC_E_AGAIN || poll(&pfd, 1, 5000) <= 0)
                break;
        }
    (void)shutdown(a->fd, SHUT_WR);   /* the server reads EOF */
    xtc_tls_destroy(tls);
    xtc_tls_ctx_destroy(ctx);
    return arg;
}

/* A server whose first call is a read or a write.  Returns its first
 * error; *took is what it read and *gave what reached the client. */
static int
serve_by_io(const xtc_tls_opts_t *o, int read_first, size_t *took,
            size_t *gave)
{
    xtc_tls_ctx_t *ctx = NULL;
    xtc_tls_t     *tls = NULL;
    struct talker  cli;
    struct pollfd  pfd;
    pthread_t      tid;
    char           rbuf[CLIENT_MSG_LEN];
    size_t         n;
    int            sv[2], i, rc = XTC_OK;

    munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, o, &ctx), ==,
                     XTC_OK);
    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int(set_nonblock(sv[1]), ==, 0);
    munit_assert_int(xtc_tls_create(ctx, sv[0], &tls), ==, XTC_OK);
    cli.fd = sv[1];
    cli.got = 0;
    *took = 0;
    munit_assert_int(pthread_create(&tid, NULL, client_thread_talks, &cli),
                     ==, 0);

    for (i = 0; i < 2 && rc == XTC_OK; i++) {
        if (i == read_first) {
            rc = tls_write_all(tls, sv[0], "hello", CLIENT_MSG_LEN, 5000);
            continue;
        }
        while ((rc = xtc_tls_read(tls, rbuf, sizeof rbuf, &n)) ==
               XTC_E_AGAIN) {
            pfd.fd = sv[0];
            pfd.events = xtc_tls_wants_write(tls) ? POLLOUT : POLLIN;
            if (poll(&pfd, 1, 5000) <= 0)
                break;
        }
        *took += n;
        if (rc == XTC_OK && n != CLIENT_MSG_LEN)
            rc = XTC_E_IO;
    }
    (void)shutdown(sv[0], SHUT_WR);   /* the client reads EOF */
    (void)pthread_join(tid, NULL);
    *gave = cli.got;
    xtc_tls_destroy(tls);
    xtc_tls_ctx_destroy(ctx);
    (void)close(sv[0]);
    (void)close(sv[1]);
    return rc;
}

static MunitResult
test_server_first_io_checks_client(const MunitParameter params[], void *data)
{
    static const xtc_tls_verify_mode_t vm[] = {
        XTC_TLS_VERIFY_REQUEST, XTC_TLS_VERIFY_REQUIRE
    };
    xtc_tls_opts_t o = XTC_TLS_OPTS_INIT;
    size_t took, gave;
    int i, ran = 0;

    (void)params;
    (void)data;
    o.cert_file = TEST_CERT_PATH;
    o.key_file  = TEST_KEY_PATH;
    for (i = 0; i < 8; i++) {
        o.verify_peer_mode = vm[i >> 2];
        o.max_version = i & 2 ? XTC_TLS_VER_12 : 0;
        o.ca_file = TEST_FAKE_CA;    /* did not issue the client's */
        munit_assert_int(serve_by_io(&o, i & 1, &took, &gave), !=, XTC_OK);
        munit_assert_size(took, ==, 0);
        munit_assert_size(gave, ==, 0);
        /* The control, where a read or a write runs the handshake. */
        o.ca_file = TEST_CLI_CERT;
        ran += serve_by_io(&o, i & 1, &took, &gave) == XTC_OK &&
               took == CLIENT_MSG_LEN && gave == CLIENT_MSG_LEN;
    }
#if defined(XTC_TLS_BACKEND_GNUTLS)
    munit_assert_int(ran, ==, 0);
    return MUNIT_SKIP;   /* it fails both calls: nothing to check */
#else
    munit_assert_int(ran, ==, 8);
    return MUNIT_OK;
#endif
}

/* -------------------------------------------------------------------------
 * test_server_version_floor:
 *   No backend's server accepts a TLS 1.0 or 1.1 client, and a version
 *   window is honoured at both ends.  Before, a GnuTLS server took both
 *   whatever min_version said, a wolfSSL one took 1.1 with min_version 0
 *   and ignored max_version, and a GnuTLS client with min_version 1.3
 *   completed a 1.1 handshake against a server whose maximum was 1.2.
 *   The old client is a raw ClientHello, since xtc_tls cannot be one.
 * ----------------------------------------------------------------------- */

/*
 * Send a server from `sopts' a ClientHello whose highest version is
 * 3.`minor' and return the type of the first record it answers with: 22
 * is a ServerHello (the version was accepted), 21 an alert, and 0 a
 * closed connection.
 */
static int
answer_to_hello_from(const xtc_tls_opts_t *sopts, unsigned char minor,
                     size_t first_suite)
{
    static const unsigned char exts[] = {
        0x00, 0x0a, 0, 6, 0, 4, 0, 0x17, 0, 0x1d,  /* P-256, X25519 */
        0x00, 0x0b, 0, 2, 1, 0,                    /* uncompressed */
        0x00, 0x0d, 0, 6, 0, 4, 4, 1, 8, 4,        /* RSA-SHA256, PSS */
        0xff, 0x01, 0, 1, 0                        /* renegotiation_info */
    };
    /* ECDHE-RSA and RSA, AES-CBC-SHA (1.0 on) and AES-GCM (1.2). */
    static const unsigned char suites[] = {
        0xc0, 0x2f, 0xc0, 0x30, 0xc0, 0x13, 0xc0, 0x14, 0, 0x2f, 0, 0x35
    };
    unsigned char h[128], r[5] = { 0 };
    xtc_tls_ctx_t *ctx = NULL;
    xtc_tls_t     *tls = NULL;
    size_t n = 0, body;
    int sv[2], i;

    h[n++] = 22; h[n++] = 3; h[n++] = 1; n += 2;       /* record */
    h[n++] = 1; h[n++] = 0; n += 2;                    /* ClientHello */
    h[n++] = 3; h[n++] = minor;
    for (i = 0; i < 32; i++)
        h[n++] = (unsigned char)(i + 1);               /* random */
    h[n++] = 0;                                        /* no session id */
    h[n++] = 0; h[n++] = (unsigned char)(sizeof suites - 2 * first_suite);
    memcpy(h + n, suites + 2 * first_suite, sizeof suites - 2 * first_suite);
    n += sizeof suites - 2 * first_suite;
    h[n++] = 1; h[n++] = 0;                            /* no compression */
    h[n++] = 0; h[n++] = sizeof exts;
    memcpy(h + n, exts, sizeof exts); n += sizeof exts;
    body = n - 5;
    h[3] = 0; h[4] = (unsigned char)body;
    h[7] = 0; h[8] = (unsigned char)(body - 4);

    munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, sopts, &ctx),
                     ==, XTC_OK);
    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int(set_nonblock(sv[1]), ==, 0);
    munit_assert_int(xtc_tls_create(ctx, sv[0], &tls), ==, XTC_OK);
    munit_assert_int((int)write(sv[1], h, n), ==, (int)n);
    /* The hello is already there, so a few steps reach the answer. */
    for (i = 0; i < 20; i++)
        if (xtc_tls_handshake(tls) != XTC_E_AGAIN)
            break;
    if (read(sv[1], r, sizeof r) <= 0)
        r[0] = 0;
    xtc_tls_destroy(tls);
    xtc_tls_ctx_destroy(ctx);
    close(sv[0]);
    close(sv[1]);
    return r[0];
}

static int
answer_to_hello(const xtc_tls_opts_t *sopts, unsigned char minor)
{
    return answer_to_hello_from(sopts, minor, 0);
}

/* client_thread, with a client that accepts nothing below TLS 1.3. */
static void *
client_thread_min13(void *arg)
{
    struct client_args *a = arg;
    xtc_tls_opts_t o = XTC_TLS_OPTS_INIT;
    xtc_tls_ctx_t *ctx = NULL;
    xtc_tls_t     *tls = NULL;

    a->rc = 1;
    o.verify_peer_mode = XTC_TLS_VERIFY_NONE;
    o.min_version = XTC_TLS_VER_13;
    if (xtc_tls_ctx_create(XTC_TLS_CLIENT, &o, &ctx) == XTC_OK &&
        xtc_tls_create(ctx, a->fd, &tls) == XTC_OK &&
        poll_until_done(tls, a->fd, xtc_tls_handshake, 5000) == XTC_OK &&
        tls_read_exact(tls, a->fd, a->echoed, CLIENT_MSG_LEN, 5000) ==
            XTC_OK &&
        tls_write_all(tls, a->fd, a->echoed, CLIENT_MSG_LEN, 5000) ==
            XTC_OK)
        a->rc = 0;
    if (a->rc != 0)
        (void)shutdown(a->fd, SHUT_WR);   /* the server reads EOF */
    if (tls != NULL) xtc_tls_destroy(tls);
    if (ctx != NULL) xtc_tls_ctx_destroy(ctx);
    return arg;
}

static MunitResult
test_server_version_floor(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t o = XTC_TLS_OPTS_INIT;
    xtc_tls_ctx_t *ctx = NULL;
    int i, cli_rc;

    (void)params;
    (void)data;

    o.cert_file = TEST_CERT_PATH;
    o.key_file  = TEST_KEY_PATH;
    for (i = 0; i < 2; i++) {
        o.min_version = i == 0 ? 0 : XTC_TLS_VER_12;
        munit_assert_int(answer_to_hello(&o, 1), !=, 22);   /* TLS 1.0 */
        munit_assert_int(answer_to_hello(&o, 2), !=, 22);   /* TLS 1.1 */
        /* The control: the same hello at TLS 1.2 is answered. */
        munit_assert_int(answer_to_hello(&o, 3), ==, 22);
    }
    o.min_version = XTC_TLS_VER_13;
    munit_assert_int(answer_to_hello(&o, 3), !=, 22);

    /* No version in common: a 1.2-only server and a 1.3-only client. */
    o.min_version = 0;
    o.max_version = XTC_TLS_VER_12;
    munit_assert_int(serve_one(&o, client_thread_min13, &cli_rc), !=,
                     XTC_OK);
    munit_assert_int(cli_rc, !=, 0);
    /* The controls: each end still works with one it shares a version
     * with. */
    munit_assert_int(serve_one(&o, client_thread, &cli_rc), ==, XTC_OK);
    munit_assert_int(cli_rc, ==, 0);
    o.max_version = 0;
    munit_assert_int(serve_one(&o, client_thread_min13, &cli_rc), ==,
                     XTC_OK);
    munit_assert_int(cli_rc, ==, 0);

    /* A version xtc_tls.h does not name is refused, not ignored, and so
     * is a window with nothing in it. */
    o.min_version = 0x7777;
    munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &ctx), ==,
                     XTC_E_INVAL);
    o.min_version = 0;
    o.max_version = 0x7777;
    munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &ctx), ==,
                     XTC_E_INVAL);
    o.min_version = XTC_TLS_VER_13;
    o.max_version = XTC_TLS_VER_12;
    munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &ctx), ==,
                     XTC_E_INVAL);
    munit_assert_ptr_null(ctx);
    return MUNIT_OK;
}

#if defined(XTC_TLS_BACKEND_GNUTLS)
/* From gnutls.h: NULL if the library is older than the argument. */
extern const char *gnutls_check_version(const char *);

static const char *g_self;      /* argv[0] */

/* The child of test_server_system_policy: exits 0 if the server answers a
 * hello that offers AES-CBC only, and 1 if it refuses it. */
static int
policy_child(const char *cert, const char *key)
{
    xtc_tls_opts_t o = XTC_TLS_OPTS_INIT;

    o.cert_file = cert;
    o.key_file  = key;
    if (answer_to_hello(&o, 3) != 22)
        return 2;               /* AES-GCM must work either way */
    return answer_to_hello_from(&o, 3, 2) == 22 ? 0 : 1;
}

/* GnuTLS reads the system's policy when it is loaded, hence a child. */
static MunitResult
test_server_system_policy(const MunitParameter params[], void *data)
{
    char path[300], cmd[1400];
    FILE *f;
    int i, st;

    (void)params;
    (void)data;
    if (gnutls_check_version("3.7.3") == NULL)
        return MUNIT_SKIP;      /* no allowlist mode */
    (void)snprintf(path, sizeof path, "%s.policy", TEST_CERT_PATH);
    munit_assert_not_null(f = fopen(path, "w"));
    fputs("[global]\noverride-mode = allowlist\n[overrides]\n"
          "secure-hash = SHA256\nsecure-hash = SHA384\n"
          "secure-sig = RSA-SHA256\nsecure-sig-for-cert = RSA-SHA256\n"
          "secure-sig = RSA-PSS-RSAE-SHA256\n"
          "enabled-curve = X25519\nenabled-curve = SECP256R1\n"
          "enabled-version = TLS1.2\nenabled-version = TLS1.3\n"
          "tls-enabled-cipher = AES-256-GCM\n"
          "tls-enabled-cipher = AES-128-GCM\ntls-enabled-mac = AEAD\n"
          "tls-enabled-group = GROUP-X25519\n"
          "tls-enabled-group = GROUP-SECP256R1\n"
          "tls-enabled-kx = ECDHE-RSA\n", f);
    munit_assert_int(fclose(f), ==, 0);
    for (i = 0; i < 2; i++) {
        (void)snprintf(cmd, sizeof cmd,
            "GNUTLS_SYSTEM_PRIORITY_FILE='%s' '%s' --policy-child '%s' '%s'",
            i == 0 ? "/nonexistent" : path, g_self, TEST_CERT_PATH,
            TEST_KEY_PATH);
        st = system(cmd);
        munit_assert_true(WIFEXITED(st));
        munit_assert_int(WEXITSTATUS(st), ==, i);
    }
    (void)unlink(path);
    return MUNIT_OK;
}
#endif

/* -------------------------------------------------------------------------
 * test_server_session_id_scope:
 *   A TLS 1.2 session ID one server context gave a client must not resume
 *   on another: here the first asks for no client certificate and the
 *   second requires one.  wolfSSL keeps one session cache for the whole
 *   process, so its second context accepted the client.  The client is
 *   the openssl command, which saves a session and offers it again.
 *   With the resumption knobs at 0 a server must issue no ticket either;
 *   wolfSSL's issued TLS 1.2 ones.
 * ----------------------------------------------------------------------- */

/* A listening TCP socket on a kernel-picked loopback port. */
static int
listen_loopback(int *port)
{
    struct sockaddr_in sa;
    socklen_t len = sizeof sa;
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    munit_assert_int(fd, >=, 0);
    munit_assert_int(bind(fd, (struct sockaddr *)&sa, sizeof sa), ==, 0);
    munit_assert_int(listen(fd, 4), ==, 0);
    munit_assert_int(getsockname(fd, (struct sockaddr *)&sa, &len), ==, 0);
    *port = ntohs(sa.sin_port);
    return fd;
}

static void *
run_command(void *cmd)
{
    return system(cmd) == 0 ? cmd : NULL;
}

/* Serve one `openssl s_client' run with the extra arguments `args' from
 * `ctx'.  Returns the server's handshake rc. */
static int
serve_s_client_ctx(xtc_tls_ctx_t *ctx, const char *args)
{
    xtc_tls_t     *tls = NULL;
    struct pollfd  pfd;
    pthread_t      tid;
    char           cmd[1024];
    int            lfd, fd, port, rc;

    lfd = listen_loopback(&port);
    (void)snprintf(cmd, sizeof cmd,
                   "openssl s_client -ign_eof "
                   "-connect 127.0.0.1:%d %s </dev/null >/dev/null 2>&1",
                   port, args);
    munit_assert_int(pthread_create(&tid, NULL, run_command, cmd), ==, 0);
    pfd.fd = lfd;
    pfd.events = POLLIN;
    munit_assert_int(poll(&pfd, 1, 10000), ==, 1);
    fd = accept(lfd, NULL, NULL);
    munit_assert_int(fd, >=, 0);
    munit_assert_int(set_nonblock(fd), ==, 0);
    munit_assert_int(xtc_tls_create(ctx, fd, &tls), ==, XTC_OK);
    rc = poll_until_done(tls, fd, xtc_tls_handshake, 5000);
    (void)xtc_tls_shutdown(tls);
    xtc_tls_destroy(tls);
    close(fd);
    close(lfd);
    (void)pthread_join(tid, NULL);
    return rc;
}

/* The same at TLS 1.2, from a context made of `o' for this one client. */
static int
serve_s_client(const xtc_tls_opts_t *o, const char *args)
{
    xtc_tls_ctx_t *ctx = NULL;
    char           all[800];
    int            rc;

    munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, o, &ctx), ==,
                     XTC_OK);
    (void)snprintf(all, sizeof all, "-tls1_2 %s", args);
    rc = serve_s_client_ctx(ctx, all);
    xtc_tls_ctx_destroy(ctx);
    return rc;
}

static MunitResult
test_server_session_id_scope(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t pub = XTC_TLS_OPTS_INIT, req;
    char sess[300], args[700];
    int i;

    (void)params;
    (void)data;

    pub.cert_file = TEST_CERT_PATH;
    pub.key_file  = TEST_KEY_PATH;
    (void)snprintf(sess, sizeof sess, "%s.sess", TEST_CERT_PATH);
    for (i = 0; i < 2; i++) {
        pub.session_tickets = i == 0 ? 0 : 300;
        req = pub;
        req.ca_file = TEST_CLI_CERT;
        req.verify_peer_mode = XTC_TLS_VERIFY_REQUIRE;

        /* The controls: the second context takes a client with the
         * certificate it asks for, and refuses one without. */
        (void)snprintf(args, sizeof args, "-cert %s -key %s", TEST_CLI_CERT,
                       TEST_CLI_KEY);
        munit_assert_int(serve_s_client(&req, args), ==, XTC_OK);
        munit_assert_int(serve_s_client(&req, ""), !=, XTC_OK);

        (void)unlink(sess);
        (void)snprintf(args, sizeof args, "-no_ticket -sess_out %s", sess);
        munit_assert_int(serve_s_client(&pub, args), ==, XTC_OK);
        /* No file: the server gave no session to save. */
        if (access(sess, R_OK) != 0)
            continue;
        (void)snprintf(args, sizeof args, "-no_ticket -sess_in %s", sess);
        munit_assert_int(serve_s_client(&req, args), !=, XTC_OK);
    }

    /* The same client, now asking for a ticket, with the knobs at 0. */
    (void)unlink(sess);
    pub.session_tickets = 0;
    (void)snprintf(args, sizeof args, "-sess_out %s", sess);
    munit_assert_int(serve_s_client(&pub, args), ==, XTC_OK);
    (void)snprintf(args, sizeof args,
                   "openssl sess_id -in %s -noout -text 2>/dev/null | "
                   "grep -q 'session ticket:'", sess);
    munit_assert_int(system(args), !=, 0);
    (void)unlink(sess);
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_sni_session_scope:
 *   An SNI swap keeps the listener's session cache and ticket keys, so a
 *   session the listener's own context gave a client reaches the tenant's
 *   too.  The tenant requires a client certificate and must still get
 *   one.
 * ----------------------------------------------------------------------- */
static MunitResult
test_server_sni_session_scope(const MunitParameter params[], void *data)
{
    static const char *const ver[] = { "-tls1_2", "-tls1_3" };
    xtc_tls_opts_t o = XTC_TLS_OPTS_INIT;
    xtc_tls_ctx_t *ctx = NULL;
    char sess[300], args[900];
    int i;

    (void)params;
    (void)data;

    o.cert_file = TEST_CERT_PATH;
    o.key_file  = TEST_KEY_PATH;
    o.session_tickets = 300;
    o.session_cache_size = 100;
    if (xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &ctx) != XTC_OK)
        return MUNIT_SKIP;   /* no settable session cache */
    if (xtc_tls_ctx_set_sni_cb(ctx, sni_selector, NULL) != XTC_OK) {
        xtc_tls_ctx_destroy(ctx);
        return MUNIT_SKIP;   /* no context selection */
    }
    o.cert_file = TEST_SNI_CERT;
    o.key_file  = TEST_SNI_KEY;
    o.ca_file   = TEST_CLI_CERT;
    o.verify_peer_mode = XTC_TLS_VERIFY_REQUIRE;
    munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &g_sni_alt_ctx),
                     ==, XTC_OK);

    (void)snprintf(sess, sizeof sess, "%s.sess", TEST_CERT_PATH);
    for (i = 0; i < 2; i++) {
        (void)unlink(sess);
        (void)snprintf(args, sizeof args,
                       "%s -servername other.example -sess_out %s", ver[i],
                       sess);
        munit_assert_int(serve_s_client_ctx(ctx, args), ==, XTC_OK);
        munit_assert_int(access(sess, R_OK), ==, 0);

        /* The controls: the tenant takes a client with its certificate
         * and refuses one without. */
        (void)snprintf(args, sizeof args,
                       "%s -servername " SNI_HOSTNAME " -cert %s -key %s",
                       ver[i], TEST_CLI_CERT, TEST_CLI_KEY);
        munit_assert_int(serve_s_client_ctx(ctx, args), ==, XTC_OK);
        (void)snprintf(args, sizeof args, "%s -servername " SNI_HOSTNAME,
                       ver[i]);
        munit_assert_int(serve_s_client_ctx(ctx, args), !=, XTC_OK);

        (void)snprintf(args, sizeof args,
                       "%s -servername " SNI_HOSTNAME " -sess_in %s", ver[i],
                       sess);
        munit_assert_int(serve_s_client_ctx(ctx, args), !=, XTC_OK);
    }
    (void)unlink(sess);
    xtc_tls_ctx_destroy(ctx);
    xtc_tls_ctx_destroy(g_sni_alt_ctx);
    g_sni_alt_ctx = NULL;
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_no_option_ignored:
 *   An option a backend cannot honour is XTC_E_NOSYS from
 *   xtc_tls_ctx_create, never dropped.  Where it can, a case sets a value
 *   that must fail or have an effect if the backend reads the option.
 * ----------------------------------------------------------------------- */
static int g_pass_calls;

static int
test_passphrase(char *buf, int size, void *userdata)
{
    (void)userdata;
    g_pass_calls++;
    return snprintf(buf, (size_t)size, "%s", ENC_PASSPHRASE);
}

/* xtc_tls_ctx_create's answer for a server with these options. */
static int
server_create_rc(const xtc_tls_opts_t *o)
{
    xtc_tls_ctx_t *ctx = NULL;
    int rc = xtc_tls_ctx_create(XTC_TLS_SERVER, o, &ctx);

    munit_assert_true((rc == XTC_OK) == (ctx != NULL));
    xtc_tls_ctx_destroy(ctx);
    return rc;
}

static MunitResult
test_server_no_option_ignored(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t o = XTC_TLS_OPTS_INIT, x;
    int rc;

    (void)params;
    (void)data;

    o.cert_file = TEST_CERT_PATH;
    o.key_file  = TEST_KEY_PATH;
    munit_assert_int(server_create_rc(&o), ==, XTC_OK);   /* the control */

    /* Values no library knows: refused one way or the other. */
    x = o; x.cipher_list = "NO-SUCH-CIPHER";
    munit_assert_int(server_create_rc(&x), !=, XTC_OK);
    x = o; x.ciphersuites_13 = "NO-SUCH-SUITE";
    munit_assert_int(server_create_rc(&x), !=, XTC_OK);
    x = o; x.groups = "NO-SUCH-GROUP";
    munit_assert_int(server_create_rc(&x), !=, XTC_OK);
    x = o; x.crl_file = "/nonexistent/xtc-crl.pem";
    munit_assert_int(server_create_rc(&x), !=, XTC_OK);

    /* A CRL directory is read at each verification, so any name is taken
     * where it is supported. */
    x = o; x.crl_dir = "/nonexistent";
#if defined(XTC_TLS_BACKEND_OPENSSL)
    munit_assert_int(server_create_rc(&x), ==, XTC_OK);
#else
    munit_assert_int(server_create_rc(&x), ==, XTC_E_NOSYS);
#endif

    /* An encrypted key: loaded with the callback, or refused as
     * unsupported, not as a bad key. */
    x = o;
    x.cert_file = TEST_ENC_CERT;
    x.key_file = TEST_ENC_KEY;
    x.passphrase_cb = test_passphrase;
    g_pass_calls = 0;
    rc = server_create_rc(&x);
    if (rc == XTC_OK)
        munit_assert_int(g_pass_calls, >, 0);
    else
        munit_assert_int(rc, ==, XTC_E_NOSYS);

    /* GnuTLS, and mbedTLS at TLS 1.3, follow the client's order. */
    x = o; x.prefer_server_ciphers = 1;
#if defined(XTC_TLS_BACKEND_GNUTLS) || defined(XTC_TLS_BACKEND_MBEDTLS)
    munit_assert_int(server_create_rc(&x), ==, XTC_E_NOSYS);
#else
    munit_assert_int(server_create_rc(&x), ==, XTC_OK);
#endif
    x.max_version = XTC_TLS_VER_12;
#if defined(XTC_TLS_BACKEND_GNUTLS)
    munit_assert_int(server_create_rc(&x), ==, XTC_E_NOSYS);
#else
    munit_assert_int(server_create_rc(&x), ==, XTC_OK);
#endif
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_encrypted_key_no_prompt:
 *   An encrypted key_file with no passphrase_cb fails the create.  It must
 *   not ask for the passphrase: a server started from a terminal would
 *   wait there for good.  A library asks on the controlling terminal, so
 *   the create runs in a child that has one, a pty nobody types on.
 * ----------------------------------------------------------------------- */
static MunitResult
test_server_encrypted_key_no_prompt(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t o = XTC_TLS_OPTS_INIT;
    xtc_tls_ctx_t *ctx = NULL;
    struct pollfd  pfd;
    const char    *tty;
    char           buf[256];
    pid_t          pid;
    int            m, s, st, rc, done[2];

    (void)params;
    (void)data;

    if ((m = posix_openpt(O_RDWR | O_NOCTTY)) < 0)
        return MUNIT_SKIP;   /* no ptys here */
    if (grantpt(m) != 0 || unlockpt(m) != 0 || (tty = ptsname(m)) == NULL) {
        (void)close(m);
        return MUNIT_SKIP;
    }
    munit_assert_int(pipe(done), ==, 0);
    o.cert_file = TEST_ENC_CERT;
    o.key_file  = TEST_ENC_KEY;
    if ((pid = fork()) == 0) {
        (void)close(done[0]);
        if (setsid() < 0 || (s = open(tty, O_RDWR)) < 0)
            _exit(3);
#if defined(TIOCSCTTY)
        (void)ioctl(s, TIOCSCTTY, 0);
#endif
        (void)dup2(s, 0);
        (void)dup2(s, 2);
        rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &ctx);
        _exit(rc == XTC_E_INVAL && ctx == NULL ? 0 : 4);
    }
    munit_assert_int(pid, >, 0);
    (void)close(done[1]);

    /* The child's end of the pipe closes when it exits. */
    pfd.fd = done[0];
    pfd.events = POLLIN;
    rc = poll(&pfd, 1, 10000);
    if (rc == 0)
        (void)kill(pid, SIGKILL);   /* it is waiting for a passphrase */
    munit_assert_int(waitpid(pid, &st, 0), ==, pid);
    /* ... and it wrote nothing to the terminal. */
    munit_assert_int(set_nonblock(m), ==, 0);
    munit_assert_int((int)read(m, buf, sizeof buf), <=, 0);
    (void)close(m);
    (void)close(done[0]);
    munit_assert_int(rc, ==, 1);
    munit_assert_true(WIFEXITED(st));
    munit_assert_int(WEXITSTATUS(st), ==, 0);
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_sni_version:
 *   A context chosen by SNI keeps its version limits, and cannot loosen
 *   the listener's.
 * ----------------------------------------------------------------------- */
static MunitResult
test_server_sni_version(const MunitParameter params[], void *data)
{
    /* listener min, tenant min and max, and whether the tenant's clients
     * get in at 1.2 and at 1.3. */
    static const struct {
        int lmin, tmin, tmax, ok12, ok13;
    } tc[] = {
        { 0, 0, 0, 1, 1 },                              /* the control */
        { 0, XTC_TLS_VER_13, 0, 0, 1 },
        { 0, 0, XTC_TLS_VER_12, 1, 0 },
        { XTC_TLS_VER_13, 0, 0, 0, 1 },
        { XTC_TLS_VER_13, XTC_TLS_VER_12, 0, 0, 1 },
    };
    xtc_tls_opts_t o = XTC_TLS_OPTS_INIT, t;
    xtc_tls_ctx_t *ctx;
    size_t i;

    (void)params;
    (void)data;

    o.cert_file = TEST_CERT_PATH;
    o.key_file  = TEST_KEY_PATH;
    t = o;
    t.cert_file = TEST_SNI_CERT;
    t.key_file  = TEST_SNI_KEY;
    for (i = 0; i < sizeof tc / sizeof tc[0]; i++) {
        ctx = NULL;
        o.min_version = tc[i].lmin;
        t.min_version = tc[i].tmin;
        t.max_version = tc[i].tmax;
        munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &ctx), ==,
                         XTC_OK);
        if (xtc_tls_ctx_set_sni_cb(ctx, sni_selector, NULL) != XTC_OK) {
            xtc_tls_ctx_destroy(ctx);
            return MUNIT_SKIP;   /* no context selection */
        }
        munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, &t,
                         &g_sni_alt_ctx), ==, XTC_OK);
        munit_assert_int(serve_s_client_ctx(ctx,
                         "-tls1_2 -servername " SNI_HOSTNAME) == XTC_OK, ==,
                         tc[i].ok12);
        munit_assert_int(serve_s_client_ctx(ctx,
                         "-tls1_3 -servername " SNI_HOSTNAME) == XTC_OK, ==,
                         tc[i].ok13);
        xtc_tls_ctx_destroy(ctx);
        xtc_tls_ctx_destroy(g_sni_alt_ctx);
        g_sni_alt_ctx = NULL;
    }
    return MUNIT_OK;
}

static void *
suite_setup(const MunitParameter params[], void *user_data)
{
    (void)params;
    (void)user_data;

    if (generate_cert(TEST_CERT_PATH, TEST_KEY_PATH, "localhost") != 0)
        return NULL;
    /* Client cert (distinct CN) for the mutual-TLS peer-cert test. */
    if (generate_cert(TEST_CLI_CERT, TEST_CLI_KEY, "xtc-client") != 0)
        return NULL;
    /* Second SERVER cert (CN = SNI host) for the SNI-selection test. */
    if (generate_cert(TEST_SNI_CERT, TEST_SNI_KEY, SNI_HOSTNAME) != 0)
        return NULL;
    if (generate_cert(TEST_FAKE_CA, TEST_FAKE_KEY, "xtc-client") != 0)
        return NULL;
    if (generate_cert_opt(TEST_ENC_CERT, TEST_ENC_KEY, "localhost",
                          "-passout pass:" ENC_PASSPHRASE) != 0)
        return NULL;
    return (void *)(uintptr_t)1;   /* non-NULL: setup succeeded */
}

static void
suite_teardown(void *fixture)
{
    (void)fixture;
    unlink(TEST_CERT_PATH);
    unlink(TEST_KEY_PATH);
    unlink(TEST_CLI_CERT);
    unlink(TEST_CLI_KEY);
    unlink(TEST_SNI_CERT);
    unlink(TEST_SNI_KEY);
    unlink(TEST_FAKE_CA);
    unlink(TEST_FAKE_KEY);
    unlink(TEST_ENC_CERT);
    unlink(TEST_ENC_KEY);
}

/* =========================================================================
 * Test array and suite.
 * ======================================================================= */

/* -------------------------------------------------------------------------
 * test_server_write_dead_peer_no_sigpipe:
 *   A TLS write to a peer that has closed must RETURN an error, not raise
 *   SIGPIPE.  Before 1.50 every backend wrote with write(2) (OpenSSL's
 *   stock socket BIO, GnuTLS/wolfSSL without their no-signal flags,
 *   mbedTLS's bio_send), so the process died with status 141 unless the
 *   embedder had ignored SIGPIPE itself.  Runs the scenario in a forked
 *   child with the DEFAULT SIGPIPE disposition restored, so a regression
 *   shows up as the child being killed by SIGPIPE rather than taking the
 *   test runner down with it.
 * ----------------------------------------------------------------------- */
struct dead_peer_args { int fd; };

static void *
dead_peer_client(void *arg)
{
    struct dead_peer_args *a = arg;
    xtc_tls_opts_t o;
    xtc_tls_ctx_t *ctx = NULL;
    xtc_tls_t     *tls = NULL;

    memset(&o, 0, sizeof o);
    o.size = sizeof o;
    o.verify_peer_mode = XTC_TLS_VERIFY_NONE;   /* self-signed test cert */
    if (xtc_tls_ctx_create(XTC_TLS_CLIENT, &o, &ctx) == XTC_OK &&
        xtc_tls_create(ctx, a->fd, &tls) == XTC_OK)
        (void)poll_until_done(tls, a->fd, xtc_tls_handshake, 5000);
    (void)close(a->fd);                          /* vanish abruptly */
    if (tls != NULL) xtc_tls_destroy(tls);
    if (ctx != NULL) xtc_tls_ctx_destroy(ctx);
    return NULL;
}

/* Child body: handshake, let the peer close, then write until the kernel
 * reports the dead peer.  Exit 0 = every write returned (no signal);
 * 2 = setup failed; 3 = a write never failed. */
static int
dead_peer_child(void)
{
    xtc_tls_opts_t o;
    xtc_tls_ctx_t *ctx = NULL;
    xtc_tls_t     *tls = NULL;
    struct dead_peer_args a;
    pthread_t th;
    char buf[4096];
    size_t n;
    int sv[2], i, rc = XTC_OK;

    (void)signal(SIGPIPE, SIG_DFL);   /* an embedder that did nothing */
    memset(&o, 0, sizeof o);
    o.size = sizeof o;
    o.cert_file = TEST_CERT_PATH;
    o.key_file  = TEST_KEY_PATH;
    if (xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &ctx) != XTC_OK)
        return 2;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 ||
        set_nonblock(sv[0]) != 0 || set_nonblock(sv[1]) != 0 ||
        xtc_tls_create(ctx, sv[0], &tls) != XTC_OK)
        return 2;
    a.fd = sv[1];
    if (pthread_create(&th, NULL, dead_peer_client, &a) != 0)
        return 2;
    /* The handshake result is NOT required to be OK: the client closes
     * the instant its own side completes, and on some backends/versions
     * (distro wolfSSL) the server's final handshake step then already
     * sees the dead peer and returns an error.  What this test asserts is
     * only that no write raises SIGPIPE -- so after any handshake outcome
     * it still writes into the closed socket below. */
    (void)poll_until_done(tls, sv[0], xtc_tls_handshake, 5000);
    (void)pthread_join(th, NULL);     /* the peer has closed */
    memset(buf, 'x', sizeof buf);
    for (i = 0; i < 64; i++) {
        rc = xtc_tls_write(tls, buf, sizeof buf, &n);
        if (rc != XTC_OK && rc != XTC_E_AGAIN)
            break;                    /* the error we want */
    }
    xtc_tls_destroy(tls);
    xtc_tls_ctx_destroy(ctx);
    (void)close(sv[0]);
    /* Surviving to here with the default SIGPIPE disposition IS the
     * property; the writes must also have reported the dead peer. */
    return (rc != XTC_OK && rc != XTC_E_AGAIN) ? 0 : 3;
}

static MunitResult
test_server_write_dead_peer_no_sigpipe(const MunitParameter params[],
                                       void *data)
{
    pid_t pid;
    int st = 0;

    (void)params;
    (void)data;
    pid = fork();
    munit_assert_int(pid, >=, 0);
    if (pid == 0)
        _exit(dead_peer_child());
    munit_assert_int(waitpid(pid, &st, 0), ==, pid);
    if (WIFSIGNALED(st))
        munit_errorf("TLS write to a closed peer KILLED the process with "
                     "signal %d (SIGPIPE=%d)", WTERMSIG(st), SIGPIPE);
    munit_assert_true(WIFEXITED(st));
    munit_assert_int(WEXITSTATUS(st), ==, 0);
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_error_isolation:
 *   One bad peer must not break a healthy connection served by the SAME
 *   thread.  OpenSSL keeps a per-THREAD error queue and SSL_get_error
 *   reports SSL_ERROR_SSL whenever it is non-empty, so a failed handshake
 *   that left its error queued made the next xtc_tls_read on any other
 *   connection on that thread fail (a WANT_READ reported as a hard
 *   error): one non-TLS client dropped every session on the loop.
 *   Here a healthy session completes its handshake, a second connection
 *   is fed a plain-text request instead of a ClientHello, and the
 *   healthy session must then still report XTC_E_AGAIN on an empty read
 *   and complete an echo round trip.
 * ----------------------------------------------------------------------- */
static int
poison_one(xtc_tls_ctx_t *ctx)
{
    static const char junk[] = "GET / HTTP/1.0\r\nHost: x\r\n\r\n";
    xtc_tls_t *bad = NULL;
    int        sv[2], rc;

    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int(xtc_tls_create(ctx, sv[0], &bad), ==, XTC_OK);
    munit_assert_int((int)write(sv[1], junk, sizeof junk - 1), ==,
                     (int)(sizeof junk - 1));
    (void)shutdown(sv[1], SHUT_WR);
    rc = poll_until_done(bad, sv[0], xtc_tls_handshake, 5000);
    xtc_tls_destroy(bad);
    close(sv[0]);
    close(sv[1]);
    return rc;
}

static MunitResult
test_server_error_isolation(const MunitParameter params[], void *data)
{
    xtc_tls_opts_t  opts;
    xtc_tls_ctx_t  *ctx = NULL;
    xtc_tls_t      *tls = NULL;
    struct client_args ca;
    pthread_t       tid;
    int             sv[2], rc, i;
    size_t          n;
    char            rbuf[CLIENT_MSG_LEN + 1];

    (void)params;
    (void)data;

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.cert_file   = TEST_CERT_PATH;
    opts.key_file    = TEST_KEY_PATH;
    opts.min_version = XTC_TLS_VER_12;
    munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx),
                     ==, XTC_OK);

    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int(set_nonblock(sv[1]), ==, 0);
    munit_assert_int(xtc_tls_create(ctx, sv[0], &tls), ==, XTC_OK);
    memset(&ca, 0, sizeof(ca));
    ca.fd = sv[1];
    ca.rc = 1;
    munit_assert_int(pthread_create(&tid, NULL, client_thread, &ca), ==, 0);
    munit_assert_int(poll_until_done(tls, sv[0], xtc_tls_handshake, 5000),
                     ==, XTC_OK);

    /* Several bad peers, each a hard handshake failure on this thread. */
    for (i = 0; i < 3; i++) {
        rc = poison_one(ctx);
        munit_assert_int(rc, !=, XTC_OK);
        munit_assert_int(rc, !=, XTC_E_AGAIN);
    }

    /* The healthy client has sent nothing yet: an empty read must be
     * "would block", not a hard error inherited from the bad peers. */
    rc = xtc_tls_read(tls, rbuf, sizeof rbuf, &n);
    munit_assert_int(rc, ==, XTC_E_AGAIN);

    (void)poison_one(ctx);
    munit_assert_int(tls_write_all(tls, sv[0], "hello", CLIENT_MSG_LEN,
                     5000), ==, XTC_OK);
    (void)poison_one(ctx);
    memset(rbuf, 0, sizeof(rbuf));
    munit_assert_int(tls_read_exact(tls, sv[0], rbuf, CLIENT_MSG_LEN, 5000),
                     ==, XTC_OK);
    munit_assert_memory_equal(CLIENT_MSG_LEN, rbuf, "hello");

    (void)xtc_tls_shutdown(tls);
    pthread_join(tid, NULL);
    munit_assert_int(ca.rc, ==, 0);
    xtc_tls_destroy(tls);
    xtc_tls_ctx_destroy(ctx);
    close(sv[0]);
    close(sv[1]);
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_transport_yield_isolation:
 *   The same isolation in TRANSPORT mode when the callbacks YIELD, which
 *   xtc_tls.h invites.  The error queue is per OS thread, and fibers
 *   interleave on one thread, so clearing it when an op begins is not
 *   enough: an op can suspend in the middle.  Two transport sessions on
 *   one loop, interleaved deterministically:
 *     1. victim V (healthy, established) calls xtc_tls_read; its read_cb
 *        yields;
 *     2. attacker A runs its handshake on a garbage record; OpenSSL
 *        queues A's error, then calls A's write_cb to send the alert,
 *        which yields;
 *     3. V resumes, finds no data, and must get XTC_E_AGAIN -- before,
 *        A's queued entry made it SSL_ERROR_SSL -> XTC_E_INTERNAL, which
 *        tore the healthy session down -- then runs a second read, whose
 *        op-start clear must not destroy A's pending error;
 *     4. A resumes and must fail exactly as it does in fd mode.
 * ----------------------------------------------------------------------- */
/* A handshake record carrying an unknown handshake message: a fatal
 * alert that OpenSSL writes AFTER it queues the error. */
static const char yjunk[] = "\x16\x03\x01\x00\x05hello";

struct ysess {
    int        fd;
    int        attacker;
    xtc_tls_t *tls;
    int        rc;
    int        rc2;
};

static int g_yv_read_yield;    /* victim read_cb yields until A is in write */
static int g_ya_write_yield;   /* attacker write_cb yields until V is done */
static int g_yv_in_read;
static int g_ya_in_write;
static int g_yv_done;
static int g_ya_wrote;         /* bytes the stack handed the attacker's write_cb */

static void
yield_until(const int *flag)
{
    int i;
    for (i = 0; i < 1000 && !*flag; i++)
        xtc_yield();
}

static int
yread(void *ud, void *buf, size_t len)
{
    struct ysess *s = ud;
    ssize_t n;

    if (!s->attacker && g_yv_read_yield) {
        g_yv_in_read = 1;
        yield_until(&g_ya_in_write);
    }
    n = read(s->fd, buf, len);
    if (n >= 0)
        return (int)n;
    if (errno == EAGAIN || errno == EWOULDBLOCK)
        return XTC_E_AGAIN;
    return XTC_E_IO;
}

static int
ywrite(void *ud, const void *buf, size_t len)
{
    struct ysess *s = ud;
    ssize_t n;

    if (s->attacker) {
        g_ya_wrote += (int)len;
        if (g_ya_write_yield) {
            g_ya_in_write = 1;
            yield_until(&g_yv_done);
        }
    }
    n = write(s->fd, buf, len);
    if (n > 0)
        return (int)n;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return XTC_E_AGAIN;
    return XTC_E_IO;
}

/* sv[0] carries the session; the garbage is already queued on it. */
static int
yattacker_open(xtc_tls_ctx_t *ctx, struct ysess *a, int sv[2])
{
    xtc_tls_transport_t xt = XTC_TLS_TRANSPORT_INIT;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 ||
        set_nonblock(sv[0]) != 0 ||
        write(sv[1], yjunk, sizeof yjunk - 1) != (ssize_t)(sizeof yjunk - 1))
        return XTC_E_IO;
    (void)shutdown(sv[1], SHUT_WR);
    memset(a, 0, sizeof *a);
    a->fd = sv[0];
    a->attacker = 1;
    xt.read_cb = yread;
    xt.write_cb = ywrite;
    xt.userdata = a;
    return xtc_tls_create_transport(ctx, &xt, &a->tls);
}

/* The garbage is all queued, so the handshake fails without waiting. */
static int
yattacker_run(struct ysess *a)
{
    int i, rc = XTC_E_AGAIN;
    for (i = 0; i < 100 && rc == XTC_E_AGAIN; i++)
        rc = xtc_tls_handshake(a->tls);
    return rc;
}

/* Reference outcome: the same bytes on an fd-mode session, whose BIO is
 * not the caller's and never yields. */
static int
yattacker_fd_ref(xtc_tls_ctx_t *ctx)
{
    xtc_tls_t *t = NULL;
    int sv[2], i, rc;

    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int((int)write(sv[1], yjunk, sizeof yjunk - 1), ==,
                     (int)(sizeof yjunk - 1));
    (void)shutdown(sv[1], SHUT_WR);
    munit_assert_int(xtc_tls_create(ctx, sv[0], &t), ==, XTC_OK);
    rc = XTC_E_AGAIN;
    for (i = 0; i < 100 && rc == XTC_E_AGAIN; i++)
        rc = xtc_tls_handshake(t);
    xtc_tls_destroy(t);
    close(sv[0]);
    close(sv[1]);
    return rc;
}

static void
yvictim_fiber(void *arg)
{
    struct ysess *v = arg;
    char buf[16];
    size_t n;

    g_yv_read_yield = 1;
    v->rc = xtc_tls_read(v->tls, buf, sizeof buf, &n);
    g_yv_read_yield = 0;
    v->rc2 = xtc_tls_read(v->tls, buf, sizeof buf, &n);
    g_yv_done = 1;
}

static void
yattacker_fiber(void *arg)
{
    struct ysess *a = arg;
    yield_until(&g_yv_in_read);   /* V is suspended inside SSL_read */
    a->rc = yattacker_run(a);
}

static MunitResult
test_server_transport_yield_isolation(const MunitParameter params[],
    void *data)
{
    xtc_tls_opts_t  opts;
    xtc_tls_ctx_t  *ctx = NULL;
    xtc_tls_transport_t xt = XTC_TLS_TRANSPORT_INIT;
    xtc_loop_t     *loop = NULL;
    struct client_args ca;
    struct ysess    v, a;
    pthread_t       tid;
    int             sv[2], av[2], rc, rc_ctrl;
    char            rbuf[CLIENT_MSG_LEN + 1];

    (void)params;
    (void)data;

    memset(&opts, 0, sizeof(opts));
    opts.size = sizeof opts;
    opts.cert_file   = TEST_CERT_PATH;
    opts.key_file    = TEST_KEY_PATH;
    opts.min_version = XTC_TLS_VER_12;
    munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx),
                     ==, XTC_OK);

    /* Controls: the fd-mode outcome for the attacker's bytes, and the
     * same in transport mode with callbacks that do not yield.  A
     * transport callback must not change how a failure is classified
     * (dropping the session's own queued error would turn it into a
     * transport error, XTC_E_IO). */
    g_yv_read_yield = g_ya_write_yield = 0;
    g_yv_in_read = g_ya_in_write = g_yv_done = 0;
    rc_ctrl = yattacker_fd_ref(ctx);
    munit_assert_int(rc_ctrl, !=, XTC_OK);
    munit_assert_int(rc_ctrl, !=, XTC_E_AGAIN);
    rc = yattacker_open(ctx, &a, av);
    if (rc == XTC_E_NOSYS) {
        xtc_tls_ctx_destroy(ctx);
        close(av[0]);
        close(av[1]);
        return MUNIT_SKIP;   /* backend has no custom transport */
    }
    munit_assert_int(rc, ==, XTC_OK);
    g_ya_wrote = 0;
    munit_assert_int(yattacker_run(&a), ==, rc_ctrl);
    xtc_tls_destroy(a.tls);
    close(av[0]);
    close(av[1]);
    /*
     * The interleaving below hinges on the attacker SUSPENDING inside
     * its write callback, which needs the backend to write something --
     * the fatal alert for the garbage it was fed.  LibreSSL 4.2 writes
     * nothing at all for this input (measured: 7 bytes out of OpenSSL
     * 3.3's stack through an identical BIO, 0 out of LibreSSL's), so
     * write_cb is never entered and there is no suspension to isolate.
     * Detect that from the control run rather than naming the library:
     * a backend that answers the same way is equally untestable here,
     * and one that starts writing an alert is covered automatically.
     */
    if (g_ya_wrote == 0) {
        xtc_tls_ctx_destroy(ctx);
        return MUNIT_SKIP;
    }

    /* The healthy victim session, established before the loop runs. */
    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int(set_nonblock(sv[1]), ==, 0);
    memset(&v, 0, sizeof v);
    v.fd = sv[0];
    xt.read_cb = yread;
    xt.write_cb = ywrite;
    xt.userdata = &v;
    munit_assert_int(xtc_tls_create_transport(ctx, &xt, &v.tls), ==, XTC_OK);
    memset(&ca, 0, sizeof(ca));
    ca.fd = sv[1];
    ca.rc = 1;
    munit_assert_int(pthread_create(&tid, NULL, client_thread, &ca), ==, 0);
    munit_assert_int(poll_until_done(v.tls, sv[0], xtc_tls_handshake, 5000),
                     ==, XTC_OK);

    munit_assert_int(yattacker_open(ctx, &a, av), ==, XTC_OK);
    g_ya_write_yield = 1;
    munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
    munit_assert_int(xtc_proc_spawn(loop, yvictim_fiber, &v, NULL, NULL),
                     ==, XTC_OK);
    munit_assert_int(xtc_proc_spawn(loop, yattacker_fiber, &a, NULL, NULL),
                     ==, XTC_OK);
    munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
    xtc_loop_destroy(loop);
    g_ya_write_yield = 0;

    /* The interleaving happened: A was suspended in its alert write
     * while V's read resumed. */
    munit_assert_int(g_yv_in_read, ==, 1);
    munit_assert_int(g_ya_in_write, ==, 1);
    munit_assert_int(g_yv_done, ==, 1);
    munit_assert_int(v.rc, ==, XTC_E_AGAIN);
    munit_assert_int(v.rc2, ==, XTC_E_AGAIN);
    munit_assert_int(a.rc, ==, rc_ctrl);
    xtc_tls_destroy(a.tls);
    close(av[0]);
    close(av[1]);

    /* And the victim still works end to end. */
    munit_assert_int(tls_write_all(v.tls, sv[0], "hello", CLIENT_MSG_LEN,
                     5000), ==, XTC_OK);
    memset(rbuf, 0, sizeof(rbuf));
    munit_assert_int(tls_read_exact(v.tls, sv[0], rbuf, CLIENT_MSG_LEN,
                     5000), ==, XTC_OK);
    munit_assert_memory_equal(CLIENT_MSG_LEN, rbuf, "hello");
    (void)xtc_tls_shutdown(v.tls);
    pthread_join(tid, NULL);
    munit_assert_int(ca.rc, ==, 0);
    xtc_tls_destroy(v.tls);
    xtc_tls_ctx_destroy(ctx);
    close(sv[0]);
    close(sv[1]);
    return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * test_server_peer_eof:
 *   How a read reports the peer going away.
 *     clean  -- close_notify then close: XTC_OK with *out_n == 0 (EOF).
 *     abrupt -- close without close_notify (truncation): XTC_E_IO.
 *     reset  -- close with our unread data queued at the peer, which
 *               resets the stream (ECONNRESET): XTC_E_IO.
 *   Before, both failure shapes came back as XTC_E_INTERNAL, which is
 *   reserved for a libxtc invariant violation, so an application could
 *   not tell a peer reset from a library bug.
 * ----------------------------------------------------------------------- */
enum { EOF_CLEAN, EOF_ABRUPT, EOF_RESET };

struct eof_args {
    int fd;
    int ctl;      /* read end: the server's "close now" byte */
    int mode;
    int rc;
};

static void *
eof_client(void *arg)
{
    struct eof_args *a = arg;
    xtc_tls_opts_t o;
    xtc_tls_ctx_t *ctx = NULL;
    xtc_tls_t     *tls = NULL;
    char b;

    a->rc = 1;
    memset(&o, 0, sizeof o);
    o.size = sizeof o;
    o.verify_peer_mode = XTC_TLS_VERIFY_NONE;
    o.min_version = XTC_TLS_VER_12;
    if (xtc_tls_ctx_create(XTC_TLS_CLIENT, &o, &ctx) == XTC_OK &&
        xtc_tls_create(ctx, a->fd, &tls) == XTC_OK &&
        poll_until_done(tls, a->fd, xtc_tls_handshake, 5000) == XTC_OK)
        a->rc = 0;
    if (read(a->ctl, &b, 1) < 0)         /* wait for the server's go */
        b = 0;
    if (a->mode == EOF_CLEAN && tls != NULL)
        (void)poll_until_done(tls, a->fd, xtc_tls_shutdown, 5000);
    (void)close(a->fd);
    if (tls != NULL) xtc_tls_destroy(tls);
    if (ctx != NULL) xtc_tls_ctx_destroy(ctx);
    return NULL;
}

static int
eof_case(int mode, size_t *out_n)
{
    xtc_tls_opts_t o;
    xtc_tls_ctx_t *ctx = NULL;
    xtc_tls_t     *tls = NULL;
    struct eof_args a;
    pthread_t th;
    char buf[64];
    int sv[2], ctl[2], rc;

    memset(&o, 0, sizeof o);
    o.size = sizeof o;
    o.cert_file = TEST_CERT_PATH;
    o.key_file  = TEST_KEY_PATH;
    o.min_version = XTC_TLS_VER_12;
    munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &ctx), ==, XTC_OK);
    munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    munit_assert_int(pipe(ctl), ==, 0);
    munit_assert_int(set_nonblock(sv[0]), ==, 0);
    munit_assert_int(set_nonblock(sv[1]), ==, 0);
    munit_assert_int(xtc_tls_create(ctx, sv[0], &tls), ==, XTC_OK);
    a.fd = sv[1];
    a.ctl = ctl[0];
    a.mode = mode;
    a.rc = 1;
    munit_assert_int(pthread_create(&th, NULL, eof_client, &a), ==, 0);
    munit_assert_int(poll_until_done(tls, sv[0], xtc_tls_handshake, 5000),
                     ==, XTC_OK);
    /* Unread data at the peer turns its close into a reset. */
    if (mode == EOF_RESET)
        munit_assert_int(tls_write_all(tls, sv[0], "hello", 5, 5000),
                         ==, XTC_OK);
    munit_assert_int((int)write(ctl[1], "g", 1), ==, 1);
    (void)pthread_join(th, NULL);
    munit_assert_int(a.rc, ==, 0);
    *out_n = 99;
    for (;;) {
        struct pollfd pfd;
        rc = xtc_tls_read(tls, buf, sizeof buf, out_n);
        if (rc != XTC_E_AGAIN)
            break;
        pfd.fd = sv[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        munit_assert_int(poll(&pfd, 1, 5000), ==, 1);
    }
    xtc_tls_destroy(tls);
    xtc_tls_ctx_destroy(ctx);
    close(sv[0]);
    close(ctl[0]);
    close(ctl[1]);
    return rc;
}

static MunitResult
test_server_peer_eof(const MunitParameter params[], void *data)
{
    size_t n;
    int rc;

    (void)params;
    (void)data;
    rc = eof_case(EOF_CLEAN, &n);
    munit_assert_int(rc, ==, XTC_OK);
    munit_assert_size(n, ==, 0);
    rc = eof_case(EOF_ABRUPT, &n);
    munit_assert_int(rc, ==, XTC_E_IO);
    rc = eof_case(EOF_RESET, &n);
    munit_assert_int(rc, ==, XTC_E_IO);
    return MUNIT_OK;
}

static MunitTest tests[] = {
    { "/error_isolation",      test_server_error_isolation,     suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/peer_eof",             test_server_peer_eof,            suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/transport_yield_isolation", test_server_transport_yield_isolation,
      suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
    { "/ctx_create_destroy",   test_server_ctx_create_destroy,  suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/handshake_deadline",   test_server_handshake_deadline,  suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/handshake_roundtrip",  test_server_handshake_roundtrip, suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/alpn_create",          test_server_alpn,                suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/tls_create_bad_args",  test_server_tls_create_bad_args, suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/bad_cert_path",        test_server_bad_cert_path,       NULL, NULL,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/no_cert",              test_server_no_cert,             suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/pss_channel_binding",  test_server_pss_channel_binding, NULL, NULL,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/extended_opts",        test_server_extended_opts,       suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/peer_cert",            test_server_peer_cert,           suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/sni_select",           test_server_sni_select,          suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/transport_roundtrip",  test_server_transport_roundtrip, suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/verify_modes",         test_server_verify_modes,        suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/first_io_checks_client", test_server_first_io_checks_client,
      suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
#if defined(XTC_TLS_BACKEND_GNUTLS)
    { "/system_policy",        test_server_system_policy,       suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
#endif
    { "/version_floor",        test_server_version_floor,       suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/session_id_scope",     test_server_session_id_scope,    suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/sni_session_scope",    test_server_sni_session_scope,   suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/no_option_ignored",    test_server_no_option_ignored,   suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/encrypted_key_no_prompt", test_server_encrypted_key_no_prompt,
      suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
    { "/sni_version",          test_server_sni_version,         suite_setup, suite_teardown,
      MUNIT_TEST_OPTION_NONE, NULL },
    { "/write_dead_peer_no_sigpipe", test_server_write_dead_peer_no_sigpipe,
      suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
    { NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

static const MunitSuite suite = {
    "/m18/tls_server", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE
};

#else  /* !XTC_TLS_ENABLED -- skip stubs */

/*
 * No TLS backend compiled in.  Each test function returns MUNIT_SKIP
 * so the test binary exits with a clean "all skipped" result.
 */

static MunitResult
skip_test(const MunitParameter params[], void *data)
{
    (void)params;
    (void)data;
    return MUNIT_SKIP;
}

static MunitTest tests[] = {
    { "/tls_server_all", skip_test, NULL, NULL,
      MUNIT_TEST_OPTION_NONE, NULL },
    { NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

static const MunitSuite suite = {
    "/m18/tls_server", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE
};

#endif /* XTC_TLS_ENABLED */

/* =========================================================================
 * main
 * ======================================================================= */

int
main(int argc, char *argv[])
{
#if defined(XTC_TLS_ENABLED)
    __m18_paths_init();   /* defined only with TLS */
#endif
#if defined(XTC_TLS_BACKEND_GNUTLS)
    g_self = argv[0];
    if (argc == 4 && strcmp(argv[1], "--policy-child") == 0)
        return policy_child(argv[2], argv[3]);
#endif
    return munit_suite_main(&suite, NULL, argc, argv);
}
