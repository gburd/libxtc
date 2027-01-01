/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/m18/test_tls_resume.c
 *	Session resumption across connections (report 29.5).
 *
 *	Through 2.4 every backend turned tickets and the session cache off
 *	with no way to opt in, so a client that did not pool connections
 *	paid a full handshake every time.  opts.session_tickets and
 *	opts.session_cache_size turn it on and the default stays off; what
 *	this file proves is that the opt-in works, the default does NOT
 *	resume, and a SHARED ticket key lets two independent server
 *	contexts resume each other's tickets (the multi-process case the
 *	report asks for).
 *
 *	The cases:
 *	  default_does_not_resume   tickets off: the second connection runs
 *	                            a full handshake (this is the fail-safe
 *	                            half of the opt-in, and it is what 2.4
 *	                            did unconditionally)
 *	  resumes_with_tickets      tickets on: the second connection, given
 *	                            the saved session, reports reused
 *	  shared_key_cross_context  two server contexts with the SAME key:
 *	                            a session from the first resumes on the
 *	                            second
 *	  rotation_keeps_previous   after rotating (new key + outgoing key),
 *	                            a ticket from the outgoing key still
 *	                            resumes; after rotating again without
 *	                            it, that ticket does not
 *	  forged_ticket_refused     a ticket that does not authenticate
 *	                            under the key its name selects runs a
 *	                            full handshake, not a resumption and
 *	                            not an error
 *	  restarted_server          a ticket from a server that has since
 *	                            restarted, with a new key or with
 *	                            tickets off, runs a full handshake
 *	  trust_scope               a session from a server context that
 *	                            checks less, or trusts another CA, does
 *	                            not resume where more is asked; one from
 *	                            a context with the same settings in
 *	                            another process does
 *	  trust_settings            a session resumes at a new context with
 *	                            the same settings, and not at one that
 *	                            differs in any single setting that
 *	                            decides trust
 *	  sni_settings              a session made through an SNI callback
 *	                            resumes only behind a listener like the
 *	                            one it was made behind
 *	  crl_dir_contents          the same for the files in crl_dir
 *	  revoked_client            a session does not carry a client past a
 *	                            CRL that a new context has
 *	  crl_swapped               ... nor past one that replaces another
 *	                            while the context is made
 *	  returning_client          a client with a certificate comes back to
 *	                            a server that checks it
 *	  session_other_peer        a client does not trade its own checks
 *	                            for a session saved under fewer
 *	  ticket_keys_args          the argument contract of
 *	                            xtc_tls_ctx_set_ticket_keys
 *	  damaged_session           a saved session that was cut short or
 *	                            changed is refused before the library
 *	                            sees it
 *	  session_mid_handshake     neither call works during the handshake
 *	  session_api_args          the argument contract of session_get /
 *	                            session_set, and that a knob a backend
 *	                            cannot honour is XTC_E_NOSYS from
 *	                            ctx_create rather than ignored
 *
 *	A backend that cannot do a thing SKIPs the case that needs it
 *	(XTC_E_NOSYS from the call), so this file runs on all five.  The
 *	server half runs in a pthread driving the same xtc_tls API, as the
 *	other m18 tests do, so the file is backend-agnostic.
 *
 *	The reconnect cost with and without resumption is measured by
 *	/handshake_cost, which reports and does not assert: a handshake
 *	time is not a thing to gate on in a unit test.
 */

#include "munit.h"
#include "xtc_int.h"
#include "xtc_atomic.h"
#include "xtc_tls.h"

#if defined(XTC_TLS_ENABLED)

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(XTC_TLS_BACKEND_GNUTLS)
#include <gnutls/gnutls.h>
#if GNUTLS_VERSION_NUMBER < 0x030603
/* It has nothing above TLS 1.2, and a context that asks for that limit
 * cannot make a connection with it: ask for none. */
#undef XTC_TLS_VER_12
#define XTC_TLS_VER_12 0
#endif
#endif

/* Per-process certificate paths, pid-tagged so parallel runs of the
 * several TLS backends do not rewrite each other's (the lesson in
 * test_tls_client.c's header). */
static char CERT_PATH[256];
static char KEY_PATH[256];
/* Two client certificates with one subject and different keys: a server
 * that trusts one does not trust the other, and a GnuTLS client, which
 * sends a certificate only if the server names its issuer, sends it. */
static char CLI_CERT[2][256];
static char CLI_KEY[2][256];

/* A directory for the tests that revoke a certificate. */
static char CRL_DIR[256];

#define NAME_A   "a.example"     /* what CERT_PATH is issued for */
#define NAME_B   "b.example"

#define MSG      "resume"
#define MSG_LEN  6
#define POLL_MS  5000

/*
 * Whether this backend can say "that handshake resumed".  mbedTLS has no
 * such predicate and SChannel exposes none, so there xtc_tls_session_reused
 * is documented as always 0, meaning "cannot tell" -- a case that needs the
 * answer reports instead of asserting.  This is a property of the backend,
 * not of a run, so it is decided here rather than probed.
 */
#if defined(XTC_TLS_BACKEND_MBEDTLS) || defined(XTC_TLS_BACKEND_SCHANNEL)
#define REUSE_REPORTED 0
#else
#define REUSE_REPORTED 1
#endif


/*
 * Two ticket keys, fixed so the shared-key and rotation cases are
 * deterministic.  The 80-byte unit is 16 bytes of key NAME (what a
 * server matches an arriving ticket against, so the two must differ
 * there), then a 32-byte encryption key and a 32-byte MAC key.
 * Test-only material: it is not a secret, and a real server would
 * derive or distribute its keys (xtc_tls(3)).
 */
static unsigned char KEY_A[XTC_TLS_TICKET_KEY_LEN];
static unsigned char KEY_B[XTC_TLS_TICKET_KEY_LEN];

static void
keys_init(void)
{
	size_t i;

	for (i = 0; i < XTC_TLS_TICKET_KEY_LEN; i++) {
		KEY_A[i] = (unsigned char)(0xA0 + i);
		KEY_B[i] = (unsigned char)(0x50 + i);
	}
}

static void
paths_init(void)
{
	const char *td = getenv("TMPDIR");
	long pid = (long)getpid();

	if (td == NULL || td[0] == '\0')
		td = "/tmp";
	(void)snprintf(CERT_PATH, sizeof CERT_PATH,
	    "%s/xtc-resume-%ld-cert.pem", td, pid);
	(void)snprintf(KEY_PATH, sizeof KEY_PATH,
	    "%s/xtc-resume-%ld-key.pem", td, pid);
	(void)snprintf(CLI_CERT[0], sizeof CLI_CERT[0],
	    "%s/xtc-resume-%ld-cli0-cert.pem", td, pid);
	(void)snprintf(CLI_KEY[0], sizeof CLI_KEY[0],
	    "%s/xtc-resume-%ld-cli0-key.pem", td, pid);
	(void)snprintf(CLI_CERT[1], sizeof CLI_CERT[1],
	    "%s/xtc-resume-%ld-cli1-cert.pem", td, pid);
	(void)snprintf(CLI_KEY[1], sizeof CLI_KEY[1],
	    "%s/xtc-resume-%ld-cli1-key.pem", td, pid);
	(void)snprintf(CRL_DIR, sizeof CRL_DIR, "%s/xtc-resume-%ld-crl", td,
	    pid);
}

/* A self-signed certificate for `name', which is also its own CA, with a
 * key that openssl's -newkey calls `newkey'. */
static int
generate_cert_key(const char *cert, const char *key, const char *name,
    const char *newkey)
{
	char cmd[1024], cnf[300];
	FILE *f;
	int rc;

	(void)snprintf(cnf, sizeof cnf, "%s.cnf", cert);
	if ((f = fopen(cnf, "w")) == NULL)
		return -1;
	(void)fprintf(f,
	    "[req]\nprompt = no\ndistinguished_name = dn\n"
	    "x509_extensions = v3\n[dn]\nCN = %s\n"
	    "[v3]\nbasicConstraints = critical,CA:TRUE\n"
	    "subjectKeyIdentifier = hash\nsubjectAltName = DNS:%s\n",
	    name, name);
	(void)fclose(f);
	(void)snprintf(cmd, sizeof cmd,
	    "openssl req -x509 -newkey %s -nodes -days 1 "
	    "-config %s -keyout %s -out %s 2>/dev/null", newkey, cnf, key,
	    cert);
	rc = system(cmd);
	(void)unlink(cnf);
	return rc;
}

static int
generate_cert(const char *cert, const char *key, const char *name)
{
	return generate_cert_key(cert, key, name, "rsa:2048");
}

/* Per-test setup: each case gets its own certificate, so a case that
 * fails cannot leave a stale one behind for the next (the m18 pattern). */
static void *
suite_setup(const MunitParameter p[], void *user)
{
	(void)p; (void)user;
	paths_init();
	keys_init();
	munit_assert_int(generate_cert(CERT_PATH, KEY_PATH, NAME_A), ==, 0);
	return NULL;
}

/* ... and with the client certificates. */
static void *
suite_setup_mtls(const MunitParameter p[], void *user)
{
	(void)suite_setup(p, user);
	munit_assert_int(generate_cert(CLI_CERT[0], CLI_KEY[0], "client"), ==,
	    0);
	munit_assert_int(generate_cert(CLI_CERT[1], CLI_KEY[1], "client"), ==,
	    0);
	return NULL;
}

static xtc_tls_ctx_t *g_tenant;   /* struct srv's tenant, for pick_tenant */

static void
suite_teardown(void *fixture)
{
	(void)fixture;
	xtc_tls_ctx_destroy(g_tenant);
	g_tenant = NULL;
	(void)unlink(CERT_PATH);
	(void)unlink(KEY_PATH);
	(void)unlink(CLI_CERT[0]);
	(void)unlink(CLI_KEY[0]);
	(void)unlink(CLI_CERT[1]);
	(void)unlink(CLI_KEY[1]);
}

/* ---- poll-driven helpers (the shape every m18 test uses) ---- */

static int
set_nonblock(int fd)
{
	int fl = fcntl(fd, F_GETFL, 0);

	return fl == -1 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static int
poll_until_done(xtc_tls_t *tls, int fd, int (*fn)(xtc_tls_t *))
{
	for (;;) {
		struct pollfd pfd;
		int rc = fn(tls);

		if (rc != XTC_E_AGAIN)
			return rc;
		pfd.fd = fd;
		pfd.events = xtc_tls_wants_write(tls) ? POLLOUT : POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, POLL_MS) <= 0)
			return XTC_E_INTERNAL;
	}
}

static int
tls_write_all(xtc_tls_t *tls, int fd, const void *buf, size_t len)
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
			pfd.fd = fd;
			pfd.events = xtc_tls_wants_write(tls) ? POLLOUT
			                                      : POLLIN;
			pfd.revents = 0;
			if (poll(&pfd, 1, POLL_MS) <= 0)
				return XTC_E_INTERNAL;
		} else {
			return rc;
		}
	}
	return XTC_OK;
}

static int
tls_read_exact(xtc_tls_t *tls, int fd, void *buf, size_t len)
{
	size_t total = 0;

	while (total < len) {
		size_t n = 0;
		int rc = xtc_tls_read(tls, (char *)buf + total, len - total,
		    &n);

		if (rc == XTC_OK) {
			if (n == 0)
				return XTC_E_INTERNAL;   /* unexpected EOF */
			total += n;
		} else if (rc == XTC_E_AGAIN) {
			struct pollfd pfd;
			pfd.fd = fd;
			pfd.events = xtc_tls_wants_write(tls) ? POLLOUT
			                                      : POLLIN;
			pfd.revents = 0;
			if (poll(&pfd, 1, POLL_MS) <= 0)
				return XTC_E_INTERNAL;
		} else {
			return rc;
		}
	}
	return XTC_OK;
}

/* ---- the server half, on its own thread ---- */

struct server_args {
	int            fd;      /* non-blocking socketpair fd; caller owns */
	xtc_tls_ctx_t *ctx;     /* the SERVER context to accept with */
	int            rc;      /* 0 = echoed, non-zero = failed */
};

/*
 * Accept, echo one MSG, shut down.  The echo matters for resumption: a
 * TLS 1.3 server sends its ticket AFTER the handshake, so a client that
 * never reads sees no ticket, and the whole point here is that the
 * client ends up with a session to save.
 */
static void *
server_thread(void *arg)
{
	struct server_args *a = arg;
	xtc_tls_t *tls = NULL;
	char buf[MSG_LEN];

	a->rc = 1;
	if (xtc_tls_create(a->ctx, a->fd, &tls) != XTC_OK)
		goto done;
	if (poll_until_done(tls, a->fd, xtc_tls_handshake) != XTC_OK) {
		a->rc = 2;
		goto done;
	}
	if (tls_read_exact(tls, a->fd, buf, MSG_LEN) != XTC_OK)
		goto done;
	if (tls_write_all(tls, a->fd, buf, MSG_LEN) != XTC_OK)
		goto done;
	(void)xtc_tls_shutdown(tls);
	a->rc = 0;
done:
	if (a->rc != 0)
		(void)shutdown(a->fd, SHUT_WR);   /* the client reads EOF */
	if (tls != NULL)
		xtc_tls_destroy(tls);
	return arg;
}

/* ---- one client connection against one server context ---- */

struct conn_result {
	int    rc;              /* XTC_OK when the exchange completed */
	int    reused;          /* xtc_tls_session_reused after the handshake */
	int    saved_rc;        /* xtc_tls_session_get's return */
	size_t saved_len;
};

/*
 * Assert that a connection resumed, on a backend that can tell us.  Where
 * it cannot (REUSE_REPORTED 0) the value carries no information, so
 * asserting on it would fail a backend that is working correctly.
 */
static void
assert_resumed(const struct conn_result *r, const char *what)
{
	if (REUSE_REPORTED)
		munit_assert_int(r->reused, ==, 1);
	else
		munit_logf(MUNIT_LOG_INFO,
		    "%s: this backend does not report session reuse", what);
}

/* The mirror: assert that a connection did NOT resume. */
static void
assert_not_resumed(const struct conn_result *r, const char *what)
{
	if (REUSE_REPORTED)
		munit_assert_int(r->reused, ==, 0);
	else
		munit_logf(MUNIT_LOG_INFO,
		    "%s: this backend does not report session reuse", what);
}

/*
 * Run one connection: server_ctx accepts on one end, client_ctx dials
 * the other.  When `offer` is non-NULL it is handed to
 * xtc_tls_session_set before the handshake, so the handshake tries to
 * resume.  The session the client ends with is written to `save` (of
 * save_cap bytes) when save != NULL.
 */
static void
one_conn(xtc_tls_ctx_t *server_ctx, xtc_tls_ctx_t *client_ctx,
    const void *offer, size_t offer_len, void *save, size_t save_cap,
    struct conn_result *out)
{
	struct server_args sa;
	xtc_tls_t *tls = NULL;
	pthread_t tid;
	char rbuf[MSG_LEN];
	int sv[2];

	memset(out, 0, sizeof *out);
	out->rc = XTC_E_INTERNAL;
	out->saved_rc = XTC_E_NOTFOUND;

	munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
	munit_assert_int(set_nonblock(sv[0]), ==, 0);
	munit_assert_int(set_nonblock(sv[1]), ==, 0);

	munit_assert_int(xtc_tls_create(client_ctx, sv[1], &tls), ==, XTC_OK);
	if (offer != NULL) {
		int rc = xtc_tls_session_set(tls, offer, offer_len);
		if (rc != XTC_OK) {
			/* Report it; the caller decides whether to SKIP. */
			out->rc = rc;
			xtc_tls_destroy(tls);
			(void)close(sv[0]);
			(void)close(sv[1]);
			return;
		}
	}

	memset(&sa, 0, sizeof sa);
	sa.fd = sv[0];
	sa.ctx = server_ctx;
	sa.rc = 1;
	munit_assert_int(pthread_create(&tid, NULL, server_thread, &sa), ==,
	    0);

	if (poll_until_done(tls, sv[1], xtc_tls_handshake) != XTC_OK)
		goto done;
	out->reused = xtc_tls_session_reused(tls);
	if (tls_write_all(tls, sv[1], MSG, MSG_LEN) != XTC_OK)
		goto done;
	if (tls_read_exact(tls, sv[1], rbuf, MSG_LEN) != XTC_OK)
		goto done;
	if (memcmp(rbuf, MSG, MSG_LEN) != 0)
		goto done;
	/*
	 * After the read, so a TLS 1.3 ticket that arrives post-handshake
	 * has been processed (the header says so, and it is the difference
	 * between a saved session and none).
	 */
	if (save != NULL)
		out->saved_rc = xtc_tls_session_get(tls, save, save_cap,
		    &out->saved_len);
	(void)xtc_tls_shutdown(tls);
	out->rc = XTC_OK;
done:
	pthread_join(tid, NULL);
	xtc_tls_destroy(tls);
	(void)close(sv[0]);
	(void)close(sv[1]);
}

/* ---- context builders ---- */

/* A CLIENT context that keeps sessions when `life` is non-zero. */
/* A SERVER context, with tickets on for `life` seconds (0 = off).
 * max caps the version offered (0 = the backend's default). */
static int
server_ctx_max(int64_t life, int64_t cache, int max, xtc_tls_ctx_t **out)
{
	xtc_tls_opts_t o = XTC_TLS_OPTS_INIT;

	o.cert_file = CERT_PATH;
	o.key_file = KEY_PATH;
	o.min_version = XTC_TLS_VER_12;
	o.max_version = max;
	o.session_tickets = life;
	o.session_cache_size = cache;
	return xtc_tls_ctx_create(XTC_TLS_SERVER, &o, out);
}

static int
server_ctx(int64_t life, int64_t cache, xtc_tls_ctx_t **out)
{
	return server_ctx_max(life, cache, 0, out);
}

/* A CLIENT context that keeps sessions when `life` is non-zero. */
static int
client_ctx_max(int64_t life, int max, xtc_tls_ctx_t **out)
{
	xtc_tls_opts_t o = XTC_TLS_OPTS_INIT;

	o.verify_peer_mode = XTC_TLS_VERIFY_NONE;
	o.min_version = XTC_TLS_VER_12;
	o.max_version = max;
	o.session_tickets = life;
	return xtc_tls_ctx_create(XTC_TLS_CLIENT, &o, out);
}

static int
client_ctx(int64_t life, xtc_tls_ctx_t **out)
{
	return client_ctx_max(life, 0, out);
}

/* =========================================================================
 * Tests.
 * ======================================================================= */

/*
 * The default (both knobs 0) must not resume: a second connection that
 * offers the first's session, if it even has one, runs a full
 * handshake.  This is the hardening posture 2.4 had unconditionally, and
 * the opt-in must not weaken it.
 */
static MunitResult
test_default_does_not_resume(const MunitParameter p[], void *d)
{
	xtc_tls_ctx_t *sc = NULL, *cc = NULL;
	struct conn_result r1, r2;
	unsigned char sess[8192];

	(void)p; (void)d;
	munit_assert_int(server_ctx(0, 0, &sc), ==, XTC_OK);
	munit_assert_int(client_ctx(0, &cc), ==, XTC_OK);

	one_conn(sc, cc, NULL, 0, sess, sizeof sess, &r1);
	munit_assert_int(r1.rc, ==, XTC_OK);
	assert_not_resumed(&r1, "default, first connection");

	/* Either there is no session to save (the usual outcome with the
	 * cache off) or there is one and it does not resume.  Both are
	 * "the default does not resume"; assert whichever applies. */
	if (r1.saved_rc == XTC_OK && r1.saved_len > 0) {
		one_conn(sc, cc, sess, r1.saved_len, NULL, 0, &r2);
		if (r2.rc == XTC_OK)
			assert_not_resumed(&r2, "default, reconnect");
	}

	xtc_tls_ctx_destroy(cc);
	xtc_tls_ctx_destroy(sc);
	return MUNIT_OK;
}

/*
 * Tickets on: the second connection, offered the session the first
 * saved, resumes.  The heart of report 29.5.
 *
 * A backend whose TLS 1.3 server issues no NewSessionTicket cannot pass
 * this at 1.3 and is not broken: its 1.2 server resumes fine.  LibreSSL
 * 4.2 is one -- its tls13_server.c does not mention tickets at all, and
 * SSL_CTX_set_num_tickets stores a value its own header calls "Unused,
 * for OpenSSL compatibility" -- and so is BoringSSL, which has no
 * ticket-key callback either.  Measured with a plain-library probe (no
 * libxtc) on the postures this test builds: at TLS 1.3 OpenSSL 3.3.3
 * saves a session carrying a ticket and resumes, while LibreSSL 4.2.1
 * and BoringSSL 0.20261020 save one without a ticket and run a full
 * handshake; capped at TLS 1.2 all three resume.
 *
 * So a failure to resume at 1.3 is re-tried at 1.2 before it is
 * believed.  Resuming there proves libxtc's opt-in works on this
 * backend and leaves only the 1.3 leg unverified, which is the backend's
 * gap, so the case reports SKIP; not resuming at either is a real
 * failure and fails.  The retry is a public-API one (opts.max_version),
 * so this stays backend-neutral rather than naming libraries.
 */
/*
 * One ticket round-trip at a given version cap: connect, save the
 * session, reconnect offering it.  Returns 1 if the reconnect resumed,
 * 0 if it ran a full handshake, and a negative XTC_E_* if the backend
 * cannot do this at all (the caller skips on that).
 */
static int
ticket_round_trip(int max)
{
	xtc_tls_ctx_t *sc = NULL, *cc = NULL;
	struct conn_result r1, r2;
	unsigned char sess[8192];
	int rc, resumed;

	if ((rc = server_ctx_max(3600, 0, max, &sc)) != XTC_OK)
		return rc;           /* XTC_E_NOSYS: no tickets here */
	if ((rc = client_ctx_max(3600, max, &cc)) != XTC_OK) {
		xtc_tls_ctx_destroy(sc);
		return rc;
	}

	one_conn(sc, cc, NULL, 0, sess, sizeof sess, &r1);
	munit_assert_int(r1.rc, ==, XTC_OK);
	assert_not_resumed(&r1, "tickets on, first connection");
	if (r1.saved_rc != XTC_OK) {
		rc = r1.saved_rc;    /* XTC_E_NOSYS: no session_get */
		goto out;
	}
	munit_assert_size(r1.saved_len, >, 0);

	one_conn(sc, cc, sess, r1.saved_len, NULL, 0, &r2);
	if (r2.rc == XTC_E_NOSYS) {
		rc = r2.rc;          /* no session_set */
		goto out;
	}
	munit_assert_int(r2.rc, ==, XTC_OK);
	/* A backend that cannot report reuse says nothing either way, so
	 * treat its silence as success: assert_resumed does the same. */
	resumed = REUSE_REPORTED ? r2.reused : 1;
	rc = resumed;
out:
	xtc_tls_ctx_destroy(cc);
	xtc_tls_ctx_destroy(sc);
	return rc;
}

static MunitResult
test_resumes_with_tickets(const MunitParameter p[], void *d)
{
	int rc;

	(void)p; (void)d;
	rc = ticket_round_trip(0);        /* the backend's own best version */
	if (rc < 0)
		return MUNIT_SKIP;            /* no tickets or no session API */
	if (rc == 1)
		return MUNIT_OK;

	/* It did not resume.  Retry capped at TLS 1.2 before believing it:
	 * resuming there means libxtc's opt-in works and only this
	 * backend's 1.3 ticket issuance is missing. */
	rc = ticket_round_trip(XTC_TLS_VER_12);
	if (rc < 0)
		return MUNIT_SKIP;
	if (rc == 1) {
		munit_logf(MUNIT_LOG_INFO, "%s",
		    "resumed at TLS 1.2 but not at the default version: this "
		    "backend's 1.3 server issues no NewSessionTicket");
		return MUNIT_SKIP;
	}
	munit_error("tickets on: the reconnect resumed at neither the "
	    "default version nor TLS 1.2");
	return MUNIT_FAIL;
}

/*
 * Two SERVER contexts with the SAME ticket key resume each other's
 * tickets: the multi-process case the report asks for (several servers
 * behind one address).  Without a shared key the second context has its
 * own random key and cannot decrypt the first's ticket.
 */
static MunitResult
test_shared_key_cross_context(const MunitParameter p[], void *d)
{
	xtc_tls_ctx_t *s1 = NULL, *s2 = NULL, *cc = NULL;
	struct conn_result r1, r2;
	unsigned char sess[8192];
	int rc;

	(void)p; (void)d;
	if (server_ctx(3600, 0, &s1) != XTC_OK)
		return MUNIT_SKIP;
	rc = xtc_tls_ctx_set_ticket_keys(s1, KEY_A, sizeof KEY_A);
	if (rc == XTC_E_NOSYS) {
		xtc_tls_ctx_destroy(s1);
		return MUNIT_SKIP;   /* no loadable ticket key here */
	}
	munit_assert_int(rc, ==, XTC_OK);
	munit_assert_int(server_ctx(3600, 0, &s2), ==, XTC_OK);
	munit_assert_int(xtc_tls_ctx_set_ticket_keys(s2, KEY_A,
	    sizeof KEY_A), ==, XTC_OK);
	munit_assert_int(client_ctx(3600, &cc), ==, XTC_OK);

	one_conn(s1, cc, NULL, 0, sess, sizeof sess, &r1);
	munit_assert_int(r1.rc, ==, XTC_OK);
	if (r1.saved_rc != XTC_OK || r1.saved_len == 0)
		goto skip;

	/* The SECOND server context, which never saw this client. */
	one_conn(s2, cc, sess, r1.saved_len, NULL, 0, &r2);
	if (r2.rc == XTC_E_NOSYS)
		goto skip;
	munit_assert_int(r2.rc, ==, XTC_OK);
	assert_resumed(&r2, "a second server context with the same key");

	xtc_tls_ctx_destroy(cc);
	xtc_tls_ctx_destroy(s2);
	xtc_tls_ctx_destroy(s1);
	return MUNIT_OK;
skip:
	xtc_tls_ctx_destroy(cc);
	xtc_tls_ctx_destroy(s2);
	xtc_tls_ctx_destroy(s1);
	return MUNIT_SKIP;
}

/*
 * A rotation keeps the OUTGOING key decrypting, so a ticket already in a
 * client's hands still resumes; the rotation after that drops it, and
 * the same ticket then does not.  That pair is what makes a rotation
 * seamless rather than a mass of full handshakes.
 */
static MunitResult
test_rotation_keeps_previous(const MunitParameter p[], void *d)
{
	unsigned char both[2 * XTC_TLS_TICKET_KEY_LEN];
	xtc_tls_ctx_t *sc = NULL, *cc = NULL;
	struct conn_result r1, r2, r3;
	unsigned char sess[8192];
	int rc;

	(void)p; (void)d;
	if (server_ctx(3600, 0, &sc) != XTC_OK)
		return MUNIT_SKIP;
	/* Start on KEY_A. */
	rc = xtc_tls_ctx_set_ticket_keys(sc, KEY_A, sizeof KEY_A);
	if (rc == XTC_E_NOSYS) {
		xtc_tls_ctx_destroy(sc);
		return MUNIT_SKIP;
	}
	munit_assert_int(rc, ==, XTC_OK);
	munit_assert_int(client_ctx(3600, &cc), ==, XTC_OK);

	/* A ticket issued under KEY_A. */
	one_conn(sc, cc, NULL, 0, sess, sizeof sess, &r1);
	munit_assert_int(r1.rc, ==, XTC_OK);
	if (r1.saved_rc != XTC_OK || r1.saved_len == 0)
		goto skip;

	/* Rotate: KEY_B current, KEY_A kept for decrypt. */
	memcpy(both, KEY_B, XTC_TLS_TICKET_KEY_LEN);
	memcpy(both + XTC_TLS_TICKET_KEY_LEN, KEY_A,
	    XTC_TLS_TICKET_KEY_LEN);
	rc = xtc_tls_ctx_set_ticket_keys(sc, both, sizeof both);
	if (rc == XTC_E_NOSYS)
		goto skip;   /* one-key backend: no grace period to test */
	munit_assert_int(rc, ==, XTC_OK);

	/* The KEY_A ticket still resumes. */
	one_conn(sc, cc, sess, r1.saved_len, NULL, 0, &r2);
	if (r2.rc == XTC_E_NOSYS)
		goto skip;
	munit_assert_int(r2.rc, ==, XTC_OK);
	assert_resumed(&r2, "a ticket under the outgoing key");

	/* Rotate again, KEY_A gone: the same ticket no longer resumes. */
	munit_assert_int(xtc_tls_ctx_set_ticket_keys(sc, KEY_B,
	    sizeof KEY_B), ==, XTC_OK);
	one_conn(sc, cc, sess, r1.saved_len, NULL, 0, &r3);
	munit_assert_int(r3.rc, ==, XTC_OK);
	assert_not_resumed(&r3, "a ticket under a dropped key");

	xtc_tls_ctx_destroy(cc);
	xtc_tls_ctx_destroy(sc);
	return MUNIT_OK;
skip:
	xtc_tls_ctx_destroy(cc);
	xtc_tls_ctx_destroy(sc);
	return MUNIT_SKIP;
}

/*
 * One server offered a ticket from another whose key has the SAME name
 * but different bytes at [lo, hi): the second server finds the name,
 * tries the ticket under its own key, and must refuse it.  Returns 1 if
 * the reconnect resumed, 0 if it ran a full handshake, or a negative
 * XTC_E_* when the backend cannot run the case.
 */
static int
forged_round_trip(size_t lo, size_t hi)
{
	unsigned char forged[XTC_TLS_TICKET_KEY_LEN];
	xtc_tls_ctx_t *s1 = NULL, *s2 = NULL, *cc = NULL;
	struct conn_result r1, r2;
	unsigned char sess[8192];
	size_t i;
	int rc;

	memcpy(forged, KEY_A, sizeof forged);
	for (i = lo; i < hi; i++)
		forged[i] ^= 0x5a;
	if ((rc = server_ctx(3600, 0, &s1)) != XTC_OK)
		return rc;
	if ((rc = xtc_tls_ctx_set_ticket_keys(s1, KEY_A, sizeof KEY_A)) !=
	    XTC_OK)
		goto out;
	munit_assert_int(server_ctx(3600, 0, &s2), ==, XTC_OK);
	munit_assert_int(xtc_tls_ctx_set_ticket_keys(s2, forged,
	    sizeof forged), ==, XTC_OK);
	munit_assert_int(client_ctx(3600, &cc), ==, XTC_OK);

	one_conn(s1, cc, NULL, 0, sess, sizeof sess, &r1);
	munit_assert_int(r1.rc, ==, XTC_OK);
	if (r1.saved_rc != XTC_OK || r1.saved_len == 0) {
		rc = XTC_E_NOTFOUND;
		goto out;
	}
	one_conn(s2, cc, sess, r1.saved_len, NULL, 0, &r2);
	if (r2.rc == XTC_E_NOSYS) {
		rc = r2.rc;
		goto out;
	}
	/* Refusing the ticket is a full handshake, never a failed one. */
	munit_assert_int(r2.rc, ==, XTC_OK);
	rc = r2.reused;
out:
	if (cc != NULL)
		xtc_tls_ctx_destroy(cc);
	if (s2 != NULL)
		xtc_tls_ctx_destroy(s2);
	xtc_tls_ctx_destroy(s1);
	return rc;
}

/*
 * A ticket that does not authenticate must not resume.  The server
 * selects the key by the name in the ticket, so a ticket a client
 * altered, or one minted under a key that only shares the name, reaches
 * the backend's integrity check, and that check is what this proves.
 *
 * The serialized session is opaque and its layout differs per backend,
 * so the case forges the KEY instead of editing the ticket's bytes: a
 * second server keeps KEY_A's 16-byte name and changes other bytes of
 * the 80-byte unit.  Two forgeries, because the backends use different
 * parts of the unit (xtc_tls.h):
 *
 *   bytes 40..47  inside the encryption key on OpenSSL (AES key at 16..47)
 *                 and mbedTLS (GCM key at 16..47): the ticket does not
 *                 decrypt, or does not pass GCM's tag;
 *   bytes 64..79  the MAC key alone on OpenSSL (48..79), with the AES key
 *                 unchanged, so the HMAC check is the only thing that
 *                 can refuse it.  mbedTLS's AEAD does not read these
 *                 bytes, so that forgery is not a forgery there and is
 *                 not run.
 *
 * GnuTLS derives the name, cipher key and MAC key it puts in a ticket
 * from the whole 64 bytes it is given (unit bytes 16..79), so either
 * forgery also changes the name it derives: there the ticket is refused
 * at the name lookup, before any integrity check.  The case still proves
 * the property that matters on GnuTLS, that a different key does not
 * resume, but not the MAC check itself.
 *
 * A backend that cannot load a ticket key skips, and one that cannot
 * report reuse (mbedTLS) still has to complete the handshake.
 */
static MunitResult
test_forged_ticket_refused(const MunitParameter p[], void *d)
{
	int rc;

	(void)p; (void)d;
	rc = forged_round_trip(40, 48);
	if (rc < 0)
		return MUNIT_SKIP;   /* no loadable key, or no session saved */
	if (REUSE_REPORTED)
		munit_assert_int(rc, ==, 0);
#if !defined(XTC_TLS_BACKEND_MBEDTLS)
	rc = forged_round_trip(64, 80);
	munit_assert_int(rc, >=, 0);
	if (REUSE_REPORTED)
		munit_assert_int(rc, ==, 0);
#endif
	/* The control: the same key, unforged, does resume, so the refusals
	 * above are the integrity check and not a broken round trip. */
	rc = forged_round_trip(0, 0);
	munit_assert_int(rc, >=, 0);
	if (REUSE_REPORTED)
		munit_assert_int(rc, ==, 1);
	return MUNIT_OK;
}

/*
 * A client keeps its ticket across a server restart.  The new server
 * cannot open it, because its key is new or it issues no tickets at all,
 * and the client must then get a full handshake, never a failed one.
 */
static MunitResult
test_restarted_server(const MunitParameter p[], void *d)
{
	xtc_tls_ctx_t *s1 = NULL, *s2 = NULL, *cc = NULL;
	struct conn_result r1, r2;
	unsigned char sess[8192];
	int i, max;

	(void)p; (void)d;
	for (i = 0; i < 4; i++) {
		max = i & 1 ? XTC_TLS_VER_12 : 0;
		if (server_ctx_max(3600, 0, max, &s1) != XTC_OK)
			return MUNIT_SKIP;
		munit_assert_int(client_ctx_max(3600, max, &cc), ==, XTC_OK);
		one_conn(s1, cc, NULL, 0, sess, sizeof sess, &r1);
		munit_assert_int(r1.rc, ==, XTC_OK);
		xtc_tls_ctx_destroy(s1);

		if (r1.saved_rc == XTC_OK && r1.saved_len > 0) {
			munit_assert_int(server_ctx_max(i & 2 ? 0 : 3600, 0,
			    max, &s2), ==, XTC_OK);
			one_conn(s2, cc, sess, r1.saved_len, NULL, 0, &r2);
			munit_assert_int(r2.rc, ==, XTC_OK);
			assert_not_resumed(&r2, "a restarted server");
			xtc_tls_ctx_destroy(s2);
		}
		xtc_tls_ctx_destroy(cc);
	}
	return MUNIT_OK;
}

/* The argument contract of xtc_tls_ctx_set_ticket_keys. */
static MunitResult
test_ticket_keys_args(const MunitParameter p[], void *d)
{
	unsigned char three[3 * XTC_TLS_TICKET_KEY_LEN];
	xtc_tls_ctx_t *sc = NULL, *cc = NULL;

	(void)p; (void)d;
	memset(three, 0, sizeof three);
	munit_assert_int(xtc_tls_ctx_set_ticket_keys(NULL, KEY_A,
	    sizeof KEY_A), ==, XTC_E_INVAL);
	munit_assert_int(server_ctx(3600, 0, &sc), ==, XTC_OK);
	munit_assert_int(xtc_tls_ctx_set_ticket_keys(sc, NULL,
	    XTC_TLS_TICKET_KEY_LEN), ==, XTC_E_INVAL);
	munit_assert_int(xtc_tls_ctx_set_ticket_keys(sc, KEY_A, 0), ==,
	    XTC_E_INVAL);
	/* Neither one key nor a pair. */
	munit_assert_int(xtc_tls_ctx_set_ticket_keys(sc, KEY_A,
	    XTC_TLS_TICKET_KEY_LEN - 1), ==, XTC_E_INVAL);
	/* More than the current + previous pair. */
	munit_assert_int(xtc_tls_ctx_set_ticket_keys(sc, three, sizeof three),
	    ==, XTC_E_INVAL);
	/* A CLIENT context does not issue tickets. */
	munit_assert_int(client_ctx(3600, &cc), ==, XTC_OK);
	munit_assert_int(xtc_tls_ctx_set_ticket_keys(cc, KEY_A,
	    sizeof KEY_A), ==, XTC_E_INVAL);

	xtc_tls_ctx_destroy(cc);
	xtc_tls_ctx_destroy(sc);
	return MUNIT_OK;
}

/*
 * The session API's argument contract, and the report's rule that a knob
 * a backend cannot honour is XTC_E_NOSYS from ctx_create rather than a
 * silent no-op.
 */
static MunitResult
test_session_api_args(const MunitParameter p[], void *d)
{
	xtc_tls_opts_t o = XTC_TLS_OPTS_INIT;
	xtc_tls_ctx_t *cc = NULL, *sc = NULL;
	unsigned char buf[64];
	size_t n = 1;

	(void)p; (void)d;
	munit_assert_int(xtc_tls_session_reused(NULL), ==, 0);
	munit_assert_int(xtc_tls_session_get(NULL, buf, sizeof buf, &n), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_tls_session_set(NULL, buf, sizeof buf), ==,
	    XTC_E_INVAL);

	/* A negative lifetime is not a lifetime. */
	o.cert_file = CERT_PATH;
	o.key_file = KEY_PATH;
	o.session_tickets = -1;
	munit_assert_int(xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &sc), ==,
	    XTC_E_INVAL);

	/*
	 * A server cache size on a CLIENT is meaningless, and a backend
	 * without a settable cache refuses any non-zero value: either way
	 * the create must NOT return XTC_OK, which is what "never silently
	 * ignored" means.
	 */
	o.session_tickets = 0;
	o.session_cache_size = 32;
	munit_assert_int(xtc_tls_ctx_create(XTC_TLS_CLIENT, &o, &cc), !=,
	    XTC_OK);

	/* On a server it is honoured or refused, never ignored. */
	{
		int rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &sc);
		munit_assert_true(rc == XTC_OK || rc == XTC_E_NOSYS);
		if (rc == XTC_OK)
			xtc_tls_ctx_destroy(sc);
	}
	return MUNIT_OK;
}

/*
 * The reconnect cost with and without resumption, over loopback, at the
 * backend's default version.  Reported, never asserted: a handshake time
 * is not something a unit test should gate on.
 */
static MunitResult
test_handshake_cost(const MunitParameter p[], void *d)
{
	xtc_tls_ctx_t *sc = NULL, *cc = NULL;
	struct conn_result r;
	unsigned char sess[8192];
	int64_t t0, full = 0, resumed = 0;
	size_t slen = 0;
	int i;

	(void)p; (void)d;
	if (server_ctx(3600, 0, &sc) != XTC_OK)
		return MUNIT_SKIP;
	if (client_ctx(3600, &cc) != XTC_OK) {
		xtc_tls_ctx_destroy(sc);
		return MUNIT_SKIP;
	}

	one_conn(sc, cc, NULL, 0, sess, sizeof sess, &r);
	if (r.rc != XTC_OK || r.saved_rc != XTC_OK) {
		xtc_tls_ctx_destroy(cc);
		xtc_tls_ctx_destroy(sc);
		return MUNIT_SKIP;
	}
	slen = r.saved_len;

#define COST_N 20
	t0 = xtc_clock_mono();
	for (i = 0; i < COST_N; i++)
		one_conn(sc, cc, NULL, 0, NULL, 0, &r);
	full = (xtc_clock_mono() - t0) / COST_N;

	t0 = xtc_clock_mono();
	for (i = 0; i < COST_N; i++)
		one_conn(sc, cc, sess, slen, NULL, 0, &r);
	resumed = (xtc_clock_mono() - t0) / COST_N;
#undef COST_N

	munit_logf(MUNIT_LOG_INFO,
	    "handshake: full %lld us, resumed %lld us (reused=%d)",
	    (long long)(full / 1000), (long long)(resumed / 1000), r.reused);

	xtc_tls_ctx_destroy(cc);
	xtc_tls_ctx_destroy(sc);
	return MUNIT_OK;
}

/* ---- what a resumed session may be trusted for ---- */

/* The settings of one server context. */
struct srv {
	const char           *ca;     /* NULL = trusts no client */
	xtc_tls_verify_mode_t vm;
	int                   max;
	int64_t               cache;
	int                   other_process;   /* serve from a forked child */
	xtc_tls_ctx_t        *ctx;    /* serve from this one; NULL = a new one */
	int                   own_cert;   /* present CLI_CERT[0] instead */
	const char           *cipher_list;
	const char           *ciphersuites_13;
	const char           *groups;
	const char           *crl_file;
	const char           *crl_dir;
	const struct srv     *tenant;   /* an SNI callback selects this one */
};

static xtc_tls_ctx_t *
pick_tenant(xtc_tls_t *tls, const char *name, void *ud)
{
	(void)tls; (void)name; (void)ud;
	return g_tenant;
}

static int
srv_ctx(const struct srv *s, xtc_tls_ctx_t **out)
{
	xtc_tls_opts_t o = XTC_TLS_OPTS_INIT;
	int rc;

	o.cert_file = s->own_cert ? CLI_CERT[0] : CERT_PATH;
	o.key_file = s->own_cert ? CLI_KEY[0] : KEY_PATH;
	o.ca_file = s->ca;
	o.cipher_list = s->cipher_list;
	o.ciphersuites_13 = s->ciphersuites_13;
	o.groups = s->groups;
	o.crl_file = s->crl_file;
	o.crl_dir = s->crl_dir;
	o.verify_peer_mode = s->vm;
	o.max_version = s->max;
	o.session_tickets = 3600;
	o.session_cache_size = s->cache;
	if ((rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &o, out)) != XTC_OK)
		return rc;
	/* One key for every context, as for servers behind one address.  A
	 * backend that cannot load one has nothing to share. */
	rc = xtc_tls_ctx_set_ticket_keys(*out, KEY_A, sizeof KEY_A);
	munit_assert_true(rc == XTC_OK || rc == XTC_E_NOSYS);
	if (s->tenant == NULL)
		return XTC_OK;
	/* It lives until the next one is made, or the test ends. */
	xtc_tls_ctx_destroy(g_tenant);
	g_tenant = NULL;
	if ((rc = xtc_tls_ctx_set_sni_cb(*out, pick_tenant, NULL)) == XTC_OK)
		rc = srv_ctx(s->tenant, &g_tenant);
	if (rc != XTC_OK) {
		xtc_tls_ctx_destroy(*out);
		*out = NULL;
	}
	return rc;
}

/* A client context that trusts the server's certificate and presents the
 * client certificate `who' (-1 = none). */
static xtc_tls_ctx_t *
cli_ctx(int who, int max)
{
	xtc_tls_opts_t o = XTC_TLS_OPTS_INIT;
	xtc_tls_ctx_t *c = NULL;

	o.ca_file = CERT_PATH;
	o.max_version = max;
	o.session_tickets = 3600;
	if (who >= 0) {
		o.cert_file = CLI_CERT[who];
		o.key_file = CLI_KEY[who];
	}
	munit_assert_int(xtc_tls_ctx_create(XTC_TLS_CLIENT, &o, &c), ==,
	    XTC_OK);
	return c;
}

/* A saved session. */
struct saved {
	unsigned char buf[8192];
	size_t        len;
};

/*
 * Connect `cc' to a server with the settings `s', expecting the peer to
 * be `host', and echo one message.  Offers `offer' and fills
 * `save', each when not NULL.  Returns XTC_OK if both ends were content;
 * *reused says whether the client resumed.
 */
static int
visit(const struct srv *s, xtc_tls_ctx_t *cc, const char *host,
    const struct saved *offer, struct saved *save, int *reused)
{
	struct server_args sa;
	xtc_tls_ctx_t *sc = NULL;
	xtc_tls_t *tls = NULL;
	pthread_t tid;
	pid_t pid = -1;
	char rbuf[MSG_LEN];
	int sv[2], rc, st = 0;

	munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
	munit_assert_int(set_nonblock(sv[0]), ==, 0);
	munit_assert_int(set_nonblock(sv[1]), ==, 0);
	memset(&sa, 0, sizeof sa);
	sa.fd = sv[0];
	sa.rc = 1;
	if (s->other_process) {
		if ((pid = fork()) == 0) {
			(void)close(sv[1]);
			if (srv_ctx(s, &sa.ctx) == XTC_OK)
				(void)server_thread(&sa);
			_exit(sa.rc);
		}
		munit_assert_int(pid, >, 0);
		(void)close(sv[0]);
	} else {
		if (s->ctx == NULL)
			munit_assert_int(srv_ctx(s, &sc), ==, XTC_OK);
		sa.ctx = s->ctx != NULL ? s->ctx : sc;
		munit_assert_int(pthread_create(&tid, NULL, server_thread,
		    &sa), ==, 0);
	}

	munit_assert_int(xtc_tls_create(cc, sv[1], &tls), ==, XTC_OK);
	/* The session first, the name second: the order must not matter. */
	if (offer != NULL)
		munit_assert_int(xtc_tls_session_set(tls, offer->buf,
		    offer->len), ==, XTC_OK);
	munit_assert_int(xtc_tls_set_hostname(tls, host), ==, XTC_OK);
	*reused = 0;
	if ((rc = poll_until_done(tls, sv[1], xtc_tls_handshake)) == XTC_OK) {
		*reused = xtc_tls_session_reused(tls);
		if ((rc = tls_write_all(tls, sv[1], MSG, MSG_LEN)) == XTC_OK)
			rc = tls_read_exact(tls, sv[1], rbuf, MSG_LEN);
	}
	if (rc == XTC_OK && save != NULL)
		munit_assert_int(xtc_tls_session_get(tls, save->buf,
		    sizeof save->buf, &save->len), ==, XTC_OK);
	if (rc != XTC_OK)
		(void)shutdown(sv[1], SHUT_WR);   /* the server reads EOF */

	if (s->other_process) {
		munit_assert_int(waitpid(pid, &st, 0), ==, pid);
		sa.rc = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
	} else {
		(void)pthread_join(tid, NULL);
		xtc_tls_ctx_destroy(sc);
		(void)close(sv[0]);
	}
	xtc_tls_destroy(tls);
	(void)close(sv[1]);
	return rc == XTC_OK && sa.rc != 0 ? XTC_E_INTERNAL : rc;
}

/*
 * Three servers share a ticket key: one asks for no client certificate,
 * and two require one, from different CAs.  A session from one of them
 * says nothing about what another checks, so it must not stand in for
 * it.
 */
static MunitResult
test_trust_scope(const MunitParameter p[], void *d)
{
	struct srv pub = { NULL, XTC_TLS_VERIFY_NONE, 0, 0, 0, NULL, 0, NULL,
	    NULL, NULL, NULL, NULL, NULL };
	struct srv req[2], ask;
	xtc_tls_ctx_t *none, *cert0, *sc = NULL;
	struct saved ps, rs;
	int i, r, shares;

	(void)p; (void)d;
	for (i = 0; i < 4; i++) {
		pub.max = i & 1 ? XTC_TLS_VER_12 : 0;
		pub.cache = i & 2 ? 100 : 0;
		if (srv_ctx(&pub, &sc) != XTC_OK)
			continue;       /* no settable cache here */
		shares = xtc_tls_ctx_set_ticket_keys(sc, KEY_A,
		    sizeof KEY_A) == XTC_OK;
		xtc_tls_ctx_destroy(sc);
		req[0] = pub;
		req[0].vm = XTC_TLS_VERIFY_REQUIRE;
		req[0].ca = CLI_CERT[0];
		req[1] = req[0];
		req[1].ca = CLI_CERT[1];
		none = cli_ctx(-1, pub.max);
		cert0 = cli_ctx(0, pub.max);

		/* No certificate: in at the public server, and out at the
		 * other with and without the public one's session. */
		munit_assert_int(visit(&pub, none, NAME_A, NULL, &ps, &r), ==,
		    XTC_OK);
		munit_assert_int(visit(&req[0], none, NAME_A, NULL, NULL, &r),
		    !=, XTC_OK);
		munit_assert_int(visit(&req[0], none, NAME_A, &ps, NULL, &r),
		    !=, XTC_OK);

		/* A server that only asks for a certificate lets the client
		 * in without one, and its session says no more than that. */
		ask = req[0];
		ask.vm = XTC_TLS_VERIFY_REQUEST;
		munit_assert_int(visit(&ask, none, NAME_A, NULL, &ps, &r), ==,
		    XTC_OK);
		munit_assert_int(visit(&req[0], none, NAME_A, &ps, NULL, &r),
		    !=, XTC_OK);

		/* A certificate from CA 0: in there, out at CA 1's. */
		munit_assert_int(visit(&req[0], cert0, NAME_A, NULL, &rs, &r),
		    ==, XTC_OK);
		munit_assert_int(visit(&req[1], cert0, NAME_A, NULL, NULL, &r),
		    !=, XTC_OK);
		munit_assert_int(visit(&req[1], cert0, NAME_A, &rs, NULL, &r),
		    !=, XTC_OK);

		/* The right certificate and the public server's session: a
		 * full handshake, not a failed one. */
		munit_assert_int(visit(&pub, cert0, NAME_A, NULL, &ps, &r),
		    ==, XTC_OK);
		munit_assert_int(visit(&req[0], cert0, NAME_A, &ps, NULL, &r),
		    ==, XTC_OK);
		munit_assert_int(r, ==, 0);

		/* Another process with the same settings and key resumes. */
		req[0].other_process = 1;
		munit_assert_int(visit(&req[0], cert0, NAME_A, &rs, NULL, &r),
		    ==, XTC_OK);
		if (REUSE_REPORTED && shares)
			munit_assert_int(r, ==, 1);

		xtc_tls_ctx_destroy(none);
		xtc_tls_ctx_destroy(cert0);
	}
	return MUNIT_OK;
}

/* A client context that checks nothing and keeps sessions. */
static xtc_tls_ctx_t *
lax_ctx(int max)
{
	xtc_tls_ctx_t *c = NULL;

	munit_assert_int(client_ctx_max(3600, max, &c), ==, XTC_OK);
	return c;
}

/* Whether two contexts with the settings `s' can resume each other here,
 * and say so: the backend takes the settings and a ticket key, and reports
 * a resumption. */
static int
can_cross(const struct srv *s)
{
	xtc_tls_ctx_t *sc = NULL;
	int keys;

	if (!REUSE_REPORTED || srv_ctx(s, &sc) != XTC_OK)
		return 0;
	keys = xtc_tls_ctx_set_ticket_keys(sc, KEY_A, sizeof KEY_A);
	xtc_tls_ctx_destroy(sc);
	return keys == XTC_OK;
}

/*
 * Save a session at a server with the settings `a' and offer it to a new
 * one with the settings `b'.  Returns 1 if it resumed, 0 if the client got
 * a full handshake, and a negative XTC_E_* if the backend does not
 * implement the settings.
 */
static int
crosses(const struct srv *a, const struct srv *b)
{
	xtc_tls_ctx_t *cc, *sc = NULL;
	struct saved s;
	int rc, r;

	if ((rc = srv_ctx(b, &sc)) != XTC_OK)
		return rc;
	xtc_tls_ctx_destroy(sc);
	cc = lax_ctx(a->max);
	munit_assert_int(visit(a, cc, NAME_A, NULL, &s, &r), ==, XTC_OK);
	munit_assert_int(visit(b, cc, NAME_A, &s, NULL, &r), ==, XTC_OK);
	xtc_tls_ctx_destroy(cc);
	return r;
}

/*
 * The settings that decide whom a server trusts, one at a time.  The
 * client is one that every one of these servers accepts, so only whether
 * the session resumed tells them apart.
 */
static MunitResult
test_trust_settings(const MunitParameter p[], void *d)
{
	struct srv a = { NULL, XTC_TLS_VERIFY_NONE, 0, 0, 0, NULL, 0, NULL,
	    NULL, NULL, NULL, NULL, NULL };
	struct srv b;
	int i, rc;

	(void)p; (void)d;
	a.ca = CLI_CERT[0];
	for (i = 0; i < 2; i++) {
		a.max = i == 1 ? XTC_TLS_VER_12 : 0;
		if (!can_cross(&a))
			return MUNIT_SKIP;
		munit_assert_int(crosses(&a, &a), ==, 1);   /* the control */

		b = a; b.vm = XTC_TLS_VERIFY_REQUEST;
		munit_assert_int(crosses(&a, &b), ==, 0);
		b = a; b.ca = CLI_CERT[1];
		munit_assert_int(crosses(&a, &b), ==, 0);
		b = a; b.own_cert = 1;
		munit_assert_int(crosses(&a, &b), ==, 0);
		b = a; b.cipher_list = "ALL:@SECLEVEL=0";
		rc = crosses(&a, &b);
		munit_assert_true(rc == 0 || rc == XTC_E_NOSYS);
		b = a; b.ciphersuites_13 =
		    "TLS_AES_256_GCM_SHA384:TLS_AES_128_GCM_SHA256";
		rc = crosses(&a, &b);
		munit_assert_true(rc == 0 || rc == XTC_E_NOSYS);
		b = a; b.groups = "P-256:P-384";
		rc = crosses(&a, &b);
		munit_assert_true(rc == 0 || rc == XTC_E_NOSYS);
	}
	return MUNIT_OK;
}

/* A saved session that was cut short, or had a byte changed, where it was
 * kept.  GnuTLS 3.8.9 crashes on most of them. */
static MunitResult
test_damaged_session(const MunitParameter p[], void *d)
{
	struct srv s = { NULL, XTC_TLS_VERIFY_NONE, 0, 0, 0, NULL, 0, NULL,
	    NULL, NULL, NULL, NULL, NULL };
	xtc_tls_ctx_t *cc;
	xtc_tls_t *tls = NULL;
	struct saved ses;
	size_t i;
	int v, r, sv[2];

	(void)p; (void)d;
	for (v = 0; v < 2; v++) {
		s.max = v ? XTC_TLS_VER_12 : 0;
		cc = lax_ctx(s.max);
		munit_assert_int(visit(&s, cc, NAME_A, NULL, &ses, &r), ==,
		    XTC_OK);
		munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==,
		    0);
		munit_assert_int(xtc_tls_create(cc, sv[1], &tls), ==, XTC_OK);
		for (i = 1; i < ses.len; i++)
			munit_assert_int(xtc_tls_session_set(tls, ses.buf, i),
			    ==, XTC_E_INVAL);
		for (i = 0; i < ses.len; i++) {
			ses.buf[i] ^= 1;
			munit_assert_int(xtc_tls_session_set(tls, ses.buf,
			    ses.len), ==, XTC_E_INVAL);
			ses.buf[i] ^= 1;
		}
		munit_assert_int(xtc_tls_session_set(tls, ses.buf, ses.len),
		    ==, XTC_OK);
		xtc_tls_destroy(tls);
		xtc_tls_ctx_destroy(cc);
		(void)close(sv[0]);
		(void)close(sv[1]);
	}
	return MUNIT_OK;
}

/* During the handshake there is no session to save, because the peer may
 * not have been checked yet, and it is too late to offer one. */
static MunitResult
test_session_mid_handshake(const MunitParameter p[], void *d)
{
	struct srv s = { NULL, XTC_TLS_VERIFY_NONE, 0, 0, 0, NULL, 0, NULL,
	    NULL, NULL, NULL, NULL, NULL };
	struct server_args sa;
	struct pollfd pfd;
	pthread_t tid;
	xtc_tls_ctx_t *cc;
	xtc_tls_t *tls = NULL;
	struct saved ses, got;
	int v, r, rc, steps, sv[2];

	(void)p; (void)d;
	for (v = 0; v < 2; v++) {
		s.max = v ? XTC_TLS_VER_12 : 0;
		cc = lax_ctx(s.max);
		munit_assert_int(visit(&s, cc, NAME_A, NULL, &ses, &r), ==,
		    XTC_OK);
		munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==,
		    0);
		munit_assert_int(set_nonblock(sv[0]), ==, 0);
		munit_assert_int(set_nonblock(sv[1]), ==, 0);
		memset(&sa, 0, sizeof sa);
		sa.fd = sv[0];
		munit_assert_int(srv_ctx(&s, &sa.ctx), ==, XTC_OK);
		munit_assert_int(xtc_tls_create(cc, sv[1], &tls), ==, XTC_OK);
		munit_assert_int(xtc_tls_session_get(tls, got.buf,
		    sizeof got.buf, &got.len), ==, XTC_E_NOTFOUND);
		for (steps = 0; (rc = xtc_tls_handshake(tls)) == XTC_E_AGAIN;
		    steps++) {
			munit_assert_int(xtc_tls_session_get(tls, got.buf,
			    sizeof got.buf, &got.len), ==, XTC_E_NOTFOUND);
			munit_assert_int(xtc_tls_session_set(tls, ses.buf,
			    ses.len), ==, XTC_E_INVAL);
			if (steps == 0)
				munit_assert_int(pthread_create(&tid, NULL,
				    server_thread, &sa), ==, 0);
			pfd.fd = sv[1];
			pfd.events = xtc_tls_wants_write(tls) ? POLLOUT :
			    POLLIN;
			munit_assert_int(poll(&pfd, 1, 5000), ==, 1);
		}
		munit_assert_int(rc, ==, XTC_OK);
		munit_assert_int(steps, >, 0);
		(void)shutdown(sv[1], SHUT_WR);
		(void)pthread_join(tid, NULL);
		xtc_tls_destroy(tls);
		xtc_tls_ctx_destroy(sa.ctx);
		xtc_tls_ctx_destroy(cc);
		(void)close(sv[0]);
		(void)close(sv[1]);
	}
	return MUNIT_OK;
}

/*
 * An SNI callback moves a connection to another context, the tenant, and
 * groups stays with the listener.  At TLS 1.2 a list of groups refuses a
 * certificate on a curve it does not name.  So a session made through a
 * listener says nothing about a server with the tenant's settings, nor
 * about the tenant behind a stricter listener.
 */
static MunitResult
test_sni_settings(const MunitParameter p[], void *d)
{
#define EC_P256 "ec -pkeyopt ec_paramgen_curve:P-256"
#define STRONG  "DEFAULT:@SECLEVEL=3"   /* refuses a 2048-bit RSA key */
	enum second { DIRECT, STRICT, OTHER_CA };
	/* The client saves a session at a tenant behind a listener, and
	 * offers it to the same tenant with no listener (DIRECT) or behind
	 * one that allows P-384 only (STRICT), or to one that trusts another
	 * CA, behind the same listener (OTHER_CA). */
	static const struct {
		const char *newkey;              /* the client's key */
		const char *groups, *ciphers;    /* the listener's */
		const char *tgroups, *tciphers;  /* the tenant's */
		enum second second;
		int         in[2], in2[2];   /* who takes it, at 1.2 and 1.3 */
	} tc[] = {
		{ EC_P256, "P-256:P-384", NULL, "P-384", NULL, DIRECT,
		  { 1, 1 }, { 0, 1 } },
		{ EC_P256, "P-256:P-384", NULL, NULL, NULL, STRICT,
		  { 1, 1 }, { 0, 1 } },
		{ EC_P256, NULL, NULL, NULL, NULL, OTHER_CA,
		  { 1, 1 }, { 0, 0 } },
		/* @SECLEVEL is the tenant's, whatever the listener's is. */
		{ "rsa:2048", NULL, NULL, NULL, STRONG, DIRECT,
		  { 0, 0 }, { 0, 0 } },
		{ "rsa:2048", NULL, STRONG, NULL, NULL, DIRECT,
		  { 1, 1 }, { 1, 1 } },
	};
	const struct srv plain = { NULL, XTC_TLS_VERIFY_NONE, 0, 0, 0, NULL, 0,
	    NULL, NULL, NULL, NULL, NULL, NULL };
	struct srv ten, ten2, one, two;
	xtc_tls_opts_t o;
	xtc_tls_ctx_t *cc;
	struct saved ses;
	size_t i;
	int v, proc, r;

	(void)p; (void)d;
	one = plain;
	one.tenant = &plain;
	if (!can_cross(&one))
		return MUNIT_SKIP;
	/* One that @SECLEVEL=3 lets the server itself present. */
	munit_assert_int(generate_cert_key(CERT_PATH, KEY_PATH, NAME_A,
	    "rsa:3072"), ==, 0);
	for (i = 0; i < sizeof tc / sizeof tc[0]; i++) {
		munit_assert_int(generate_cert_key(CLI_CERT[0], CLI_KEY[0],
		    "client", tc[i].newkey), ==, 0);
		for (v = 0; v < 2; v++) {
			ten = plain;
			ten.ca = CLI_CERT[0];
			ten.vm = XTC_TLS_VERIFY_REQUIRE;
			ten.groups = tc[i].tgroups;
			ten.cipher_list = tc[i].tciphers;
			one = plain;
			one.groups = tc[i].groups;
			one.cipher_list = tc[i].ciphers;
			one.tenant = &ten;
			ten2 = ten;
			two = one;
			two.tenant = &ten2;
			if (tc[i].second == DIRECT)
				two = ten;
			else if (tc[i].second == STRICT)
				two.groups = "P-384";
			else
				ten2.ca = CLI_CERT[1];
			o = (xtc_tls_opts_t)XTC_TLS_OPTS_INIT;
			o.ca_file = CERT_PATH;
			o.cert_file = CLI_CERT[0];
			o.key_file = CLI_KEY[0];
			o.session_tickets = 3600;
			o.max_version = v == 0 ? XTC_TLS_VER_12 : 0;
			cc = NULL;
			munit_assert_int(xtc_tls_ctx_create(XTC_TLS_CLIENT,
			    &o, &cc), ==, XTC_OK);

			munit_assert_int(visit(&one, cc, NAME_A, NULL, &ses,
			    &r) == XTC_OK, ==, tc[i].in[v]);
			munit_assert_int(visit(&two, cc, NAME_A, NULL, NULL,
			    &r) == XTC_OK, ==, tc[i].in2[v]);
			for (proc = 0; proc < 2 && tc[i].in[v]; proc++) {
				/* The control: servers like the first one,
				 * in this process and in another. */
				one.other_process = two.other_process = proc;
				munit_assert_int(visit(&one, cc, NAME_A, &ses,
				    NULL, &r), ==, XTC_OK);
				munit_assert_int(r, ==, 1);
				munit_assert_int(visit(&two, cc, NAME_A, &ses,
				    NULL, &r) == XTC_OK, ==, tc[i].in2[v]);
				munit_assert_int(r, ==, 0);
			}
			xtc_tls_ctx_destroy(cc);
		}
	}
	return MUNIT_OK;
#undef EC_P256
#undef STRONG
}

/* Write a file in CRL_DIR, or with a NULL text remove it. */
static void
crl_dir_file(const char *name, const char *text)
{
	char path[300];
	FILE *f;

	(void)snprintf(path, sizeof path, "%s/%s", CRL_DIR, name);
	if (text == NULL) {
		munit_assert_int(unlink(path), ==, 0);
		return;
	}
	munit_assert_not_null(f = fopen(path, "w"));
	munit_assert_int(fputs(text, f), >=, 0);
	munit_assert_int(fclose(f), ==, 0);
}

/*
 * A CRL directory is what is in it, not where it is.  OpenSSL looks in it
 * only to check a certificate, which these servers do not ask for, so the
 * files can hold anything.
 */
static MunitResult
test_crl_dir_contents(const MunitParameter p[], void *d)
{
	struct srv a = { NULL, XTC_TLS_VERIFY_NONE, 0, 0, 0, NULL, 0, NULL,
	    NULL, NULL, NULL, NULL, NULL };
	xtc_tls_ctx_t *cc, *own = NULL;
	struct saved s;
	int r, can;

	(void)p; (void)d;
	munit_assert_int(mkdir(CRL_DIR, 0700), ==, 0);
	crl_dir_file("b", "one");
	crl_dir_file("a", "two");
	a.crl_dir = CRL_DIR;
	can = can_cross(&a);
	if (can) {
		munit_assert_int(crosses(&a, &a), ==, 1);   /* the control */
		cc = lax_ctx(0);
#define CHANGED(change) do {                                              \
		munit_assert_int(visit(&a, cc, NAME_A, NULL, &s, &r), ==, \
		    XTC_OK);                                              \
		change;                                                   \
		munit_assert_int(visit(&a, cc, NAME_A, &s, NULL, &r), ==, \
		    XTC_OK);                                              \
		munit_assert_int(r, ==, 0);                               \
	} while (0)
		CHANGED(crl_dir_file("a", "TWO"));
		CHANGED(crl_dir_file("c", ""));
		CHANGED((crl_dir_file("c", NULL), crl_dir_file("d", "")));
		CHANGED(crl_dir_file("d", NULL));
#undef CHANGED
		/* A directory that cannot be read says nothing about what two
		 * contexts trust, so neither takes the other's session, and
		 * each still takes its own. */
		a.crl_dir = "/nonexistent/xtc-crl";
		munit_assert_int(crosses(&a, &a), ==, 0);
		munit_assert_int(srv_ctx(&a, &own), ==, XTC_OK);
		a.ctx = own;
		munit_assert_int(visit(&a, cc, NAME_A, NULL, &s, &r), ==,
		    XTC_OK);
		munit_assert_int(visit(&a, cc, NAME_A, &s, NULL, &r), ==,
		    XTC_OK);
		munit_assert_int(r, ==, 1);
		xtc_tls_ctx_destroy(own);
		xtc_tls_ctx_destroy(cc);
	}
	crl_dir_file("a", NULL);
	crl_dir_file("b", NULL);
	munit_assert_int(rmdir(CRL_DIR), ==, 0);
	return can ? MUNIT_OK : MUNIT_SKIP;
}

/* Run a shell command in CRL_DIR. */
static void
in_crl_dir(const char *cmd)
{
	char all[2048];

	(void)snprintf(all, sizeof all, "{ cd %s && %s; } >/dev/null 2>&1",
	    CRL_DIR, cmd);
	munit_assert_int(system(all), ==, 0);
}

/* Files for the tests below: in CRL_DIR a CA, a client certificate from it,
 * and crl.pem, which is also in the hashed directory h. */
static char P_CA[300], P_CERT[300], P_KEY[300], P_CRL[300], P_HDIR[300];

#define GENCRL "openssl ca -config cnf -keyfile ca.key -cert ca.pem "     \
	"-gencrl -out crl.pem && "                                        \
	"cp crl.pem h/$(openssl crl -hash -noout -in crl.pem).r0"
#define REVOKE "openssl ca -config cnf -keyfile ca.key -cert ca.pem "     \
	"-revoke c.pem && " GENCRL

static void
crl_files_make(void)
{
	(void)snprintf(P_CA, sizeof P_CA, "%s/ca.pem", CRL_DIR);
	(void)snprintf(P_CERT, sizeof P_CERT, "%s/c.pem", CRL_DIR);
	(void)snprintf(P_KEY, sizeof P_KEY, "%s/c.key", CRL_DIR);
	(void)snprintf(P_CRL, sizeof P_CRL, "%s/crl.pem", CRL_DIR);
	(void)snprintf(P_HDIR, sizeof P_HDIR, "%s/h", CRL_DIR);
	munit_assert_int(mkdir(CRL_DIR, 0700), ==, 0);
	/* OpenSSL checks no CRL for a self-signed certificate, so this client
	 * has one from a CA. */
	in_crl_dir("mkdir h && cp ../$(basename \"$PWD\" -crl)-cli0-cert.pem "
	    "ca.pem && cp ../$(basename \"$PWD\" -crl)-cli0-key.pem ca.key");
	in_crl_dir("printf '[req]\nprompt=no\ndistinguished_name=d\n[d]\n"
	    "CN=c\n[ca]\ndefault_ca=x\n[x]\ndatabase=db\n"
	    "default_md=sha256\ndefault_crl_days=1\n' > cnf && : > db && "
	    "openssl req -config cnf -newkey rsa:2048 -nodes -keyout c.key "
	    "-out c.csr && openssl x509 -req -in c.csr -CA ca.pem "
	    "-CAkey ca.key -set_serial 7 -days 1 -out c.pem && " GENCRL);
}

static void
crl_files_remove(void)
{
	in_crl_dir("find h -type f -exec rm {} + && rmdir h && rm -f ca.pem "
	    "ca.key cnf db db.old db.attr db.attr.old c.key c.csr c.pem "
	    "crl.pem good.pem revoked.pem next.pem");
	munit_assert_int(rmdir(CRL_DIR), ==, 0);
}

/* A client context with the certificate above, that saves sessions. */
static xtc_tls_ctx_t *
crl_client_ctx(int max)
{
	xtc_tls_opts_t o = XTC_TLS_OPTS_INIT;
	xtc_tls_ctx_t *cc = NULL;

	o.ca_file = CERT_PATH;
	o.cert_file = P_CERT;
	o.key_file = P_KEY;
	o.max_version = max;
	o.session_tickets = 3600;
	munit_assert_int(xtc_tls_ctx_create(XTC_TLS_CLIENT, &o, &cc), ==,
	    XTC_OK);
	return cc;
}

/*
 * A certificate is revoked after its client saved a session.  A server
 * context made afterwards refuses the client, with the session or without
 * it, whether the CRL is a file or in a directory.
 */
static MunitResult
test_revoked_client(const MunitParameter p[], void *d)
{
	struct srv s = { NULL, XTC_TLS_VERIFY_REQUIRE, 0, 0, 0, NULL, 0, NULL,
	    NULL, NULL, NULL, NULL, NULL };
	xtc_tls_ctx_t *cc = NULL;
	struct saved ses;
	int i, r;

	(void)p; (void)d;
	crl_files_make();
	s.ca = P_CA;

	for (i = 0; i < 4; i++) {
		in_crl_dir(": > db && " GENCRL);
		s.max = i & 1 ? XTC_TLS_VER_12 : 0;
		s.crl_file = i & 2 ? NULL : P_CRL;
		s.crl_dir = i & 2 ? P_HDIR : NULL;
		if (srv_ctx(&s, &cc) != XTC_OK)
			break;          /* no CRLs here */
		xtc_tls_ctx_destroy(cc);
		cc = crl_client_ctx(s.max);
		munit_assert_int(visit(&s, cc, NAME_A, NULL, &ses, &r), ==,
		    XTC_OK);
		munit_assert_int(visit(&s, cc, NAME_A, &ses, NULL, &r), ==,
		    XTC_OK);

		in_crl_dir(REVOKE);
		munit_assert_int(visit(&s, cc, NAME_A, NULL, NULL, &r), !=,
		    XTC_OK);
		munit_assert_int(visit(&s, cc, NAME_A, &ses, NULL, &r), !=,
		    XTC_OK);
		xtc_tls_ctx_destroy(cc);
	}
	crl_files_remove();
	return i == 4 ? MUNIT_OK : MUNIT_SKIP;
}

/* Replace crl.pem with the one that revokes the client, and back, until
 * told to stop. */
static void *
swap_crls(void *arg)
{
	int32_t *stop = arg;
	char from[2][300], next[300];
	int i;

	(void)snprintf(from[0], sizeof from[0], "%s/good.pem", CRL_DIR);
	(void)snprintf(from[1], sizeof from[1], "%s/revoked.pem", CRL_DIR);
	(void)snprintf(next, sizeof next, "%s/next.pem", CRL_DIR);
	for (i = 0; !xtc_atomic_load_i32(stop, xtc_mo_acquire); i++)
		if (link(from[i & 1], next) == 0)
			(void)rename(next, P_CRL);
	return NULL;
}

/*
 * crl_file changes all the time while contexts are made, there and back
 * within one create.  A context that refuses the client by its certificate
 * has the CRL that revokes it, and so refuses its session too.
 */
static MunitResult
test_crl_swapped(const MunitParameter p[], void *d)
{
	struct srv s = { NULL, XTC_TLS_VERIFY_REQUIRE, 0, 0, 0, NULL, 0, NULL,
	    NULL, NULL, NULL, NULL, NULL };
	xtc_tls_ctx_t *cc;
	struct saved ses;
	int32_t stop = 0;
	pthread_t tid;
	int i, r, can, refused = 0;

	(void)p; (void)d;
	crl_files_make();
	s.ca = P_CA;
	s.crl_file = P_CRL;
	if ((can = can_cross(&s)) != 0) {
		cc = crl_client_ctx(0);
		munit_assert_int(visit(&s, cc, NAME_A, NULL, &ses, &r), ==,
		    XTC_OK);
		in_crl_dir("cp crl.pem good.pem && " REVOKE
		    " && cp crl.pem revoked.pem");
		munit_assert_int(pthread_create(&tid, NULL, swap_crls, &stop),
		    ==, 0);
		for (i = 0; i < 200; i++) {
			munit_assert_int(srv_ctx(&s, &s.ctx), ==, XTC_OK);
			if (visit(&s, cc, NAME_A, NULL, NULL, &r) != XTC_OK) {
				refused++;
				munit_assert_int(visit(&s, cc, NAME_A, &ses,
				    NULL, &r), !=, XTC_OK);
			}
			xtc_tls_ctx_destroy(s.ctx);
			s.ctx = NULL;
		}
		xtc_atomic_store_i32(&stop, 1, xtc_mo_release);
		(void)pthread_join(tid, NULL);
		xtc_tls_ctx_destroy(cc);
		munit_assert_int(refused, >, 0);
	}
	crl_files_remove();
	return can ? MUNIT_OK : MUNIT_SKIP;
}
#undef GENCRL
#undef REVOKE

/*
 * A client with a certificate comes back to a server that checks it, with
 * the session it saved, and is served.
 */
static MunitResult
test_returning_client(const MunitParameter p[], void *d)
{
	static const xtc_tls_verify_mode_t vm[] = {
		XTC_TLS_VERIFY_REQUIRE, XTC_TLS_VERIFY_REQUEST
	};
	struct conn_result r1, r2;
	xtc_tls_ctx_t *sc = NULL, *cc;
	unsigned char sess[8192];
	struct srv s = { NULL, XTC_TLS_VERIFY_NONE, 0, 0, 0, NULL, 0, NULL,
	    NULL, NULL, NULL, NULL, NULL };
	int i;

	(void)p; (void)d;
	s.ca = CLI_CERT[0];
	for (i = 0; i < 4; i++) {
		s.vm = vm[i & 1];
		s.max = i & 2 ? XTC_TLS_VER_12 : 0;
		munit_assert_int(srv_ctx(&s, &sc), ==, XTC_OK);
		cc = cli_ctx(0, s.max);
		one_conn(sc, cc, NULL, 0, sess, sizeof sess, &r1);
		munit_assert_int(r1.rc, ==, XTC_OK);
		munit_assert_int(r1.saved_rc, ==, XTC_OK);
		one_conn(sc, cc, sess, r1.saved_len, NULL, 0, &r2);
		munit_assert_int(r2.rc, ==, XTC_OK);
		if (s.max == XTC_TLS_VER_12)
			assert_resumed(&r2, "a returning client at 1.2");
		xtc_tls_ctx_destroy(cc);
		xtc_tls_ctx_destroy(sc);
	}
	return MUNIT_OK;
}

/*
 * A resumed handshake shows the client no certificate, so a session is
 * only as good as the checks it was saved under.  One saved from a server
 * that proved to be NAME_A must not let that server pass for NAME_B, and
 * one saved by a context that verifies nothing must not let a server past
 * a context that does.
 */
static MunitResult
test_session_other_peer(const MunitParameter p[], void *d)
{
	struct srv s = { NULL, XTC_TLS_VERIFY_NONE, 0, 0, 0, NULL, 0, NULL,
	    NULL, NULL, NULL, NULL, NULL };
	xtc_tls_opts_t o;
	xtc_tls_ctx_t *cc, *lax = NULL, *strict = NULL;
	struct saved a, l;
	int i, r;

	(void)p; (void)d;
	for (i = 0; i < 2; i++) {
		s.max = i == 1 ? XTC_TLS_VER_12 : 0;
		/* One server throughout, so that the session could resume on
		 * a backend that cannot share a ticket key. */
		s.ctx = NULL;
		munit_assert_int(srv_ctx(&s, &s.ctx), ==, XTC_OK);
		cc = cli_ctx(-1, s.max);
		munit_assert_int(visit(&s, cc, NAME_A, NULL, &a, &r), ==,
		    XTC_OK);
		munit_assert_int(visit(&s, cc, NAME_B, NULL, NULL, &r), !=,
		    XTC_OK);
		munit_assert_int(visit(&s, cc, NAME_B, &a, NULL, &r), !=,
		    XTC_OK);
		/* The control: for the name it was saved for, it is good. */
		munit_assert_int(visit(&s, cc, NAME_A, &a, NULL, &r), ==,
		    XTC_OK);
		if (REUSE_REPORTED && s.max == XTC_TLS_VER_12)
			munit_assert_int(r, ==, 1);
		xtc_tls_ctx_destroy(cc);

		o = (xtc_tls_opts_t)XTC_TLS_OPTS_INIT;
		o.max_version = s.max;
		o.session_tickets = 3600;
		o.verify_peer_mode = XTC_TLS_VERIFY_NONE;
		munit_assert_int(xtc_tls_ctx_create(XTC_TLS_CLIENT, &o, &lax),
		    ==, XTC_OK);
		o.verify_peer_mode = XTC_TLS_VERIFY_REQUIRE;
		o.ca_file = CLI_CERT[0];        /* not the server's issuer */
		munit_assert_int(xtc_tls_ctx_create(XTC_TLS_CLIENT, &o,
		    &strict), ==, XTC_OK);
		munit_assert_int(visit(&s, lax, NAME_A, NULL, &l, &r), ==,
		    XTC_OK);
		munit_assert_int(visit(&s, strict, NAME_A, NULL, NULL, &r),
		    !=, XTC_OK);
		munit_assert_int(visit(&s, strict, NAME_A, &l, NULL, &r), !=,
		    XTC_OK);
		xtc_tls_ctx_destroy(lax);
		xtc_tls_ctx_destroy(strict);
		xtc_tls_ctx_destroy(s.ctx);
	}
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/default_does_not_resume", test_default_does_not_resume,
	  suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/resumes_with_tickets", test_resumes_with_tickets,
	  suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/shared_key_cross_context", test_shared_key_cross_context,
	  suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/rotation_keeps_previous", test_rotation_keeps_previous,
	  suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/forged_ticket_refused", test_forged_ticket_refused,
	  suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/restarted_server", test_restarted_server,
	  suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/trust_scope", test_trust_scope,
	  suite_setup_mtls, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/trust_settings", test_trust_settings,
	  suite_setup_mtls, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/sni_settings", test_sni_settings,
	  suite_setup_mtls, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/crl_dir_contents", test_crl_dir_contents,
	  suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/revoked_client", test_revoked_client,
	  suite_setup_mtls, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/crl_swapped", test_crl_swapped,
	  suite_setup_mtls, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/returning_client", test_returning_client,
	  suite_setup_mtls, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/session_other_peer", test_session_other_peer,
	  suite_setup_mtls, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/ticket_keys_args", test_ticket_keys_args,
	  suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/session_mid_handshake", test_session_mid_handshake,
	  suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/damaged_session", test_damaged_session,
	  suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/session_api_args", test_session_api_args,
	  suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/handshake_cost", test_handshake_cost,
	  suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

static const MunitSuite suite = { "/m18/tls_resume", tests, NULL, 1,
	MUNIT_SUITE_OPTION_NONE };

int
main(int argc, char *argv[])
{
	return munit_suite_main(&suite, NULL, argc, argv);
}

#else  /* !XTC_TLS_ENABLED: --with-tls=none */

/*
 * With no backend every resumption call is XTC_E_NOSYS, which is the
 * whole contract there -- assert it rather than skip, so a build that
 * started answering differently is caught.
 */
static MunitResult
test_nosys(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	munit_assert_int(xtc_tls_ctx_set_ticket_keys(NULL, "x",
	    XTC_TLS_TICKET_KEY_LEN), ==, XTC_E_NOSYS);
	munit_assert_int(xtc_tls_session_reused(NULL), ==, 0);
	munit_assert_int(xtc_tls_session_get(NULL, NULL, 0, NULL), ==,
	    XTC_E_NOSYS);
	munit_assert_int(xtc_tls_session_set(NULL, NULL, 0), ==,
	    XTC_E_NOSYS);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/nosys", test_nosys, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m18/tls_resume", tests, NULL, 1,
	MUNIT_SUITE_OPTION_NONE };

int
main(int argc, char *argv[])
{
	return munit_suite_main(&suite, NULL, argc, argv);
}

#endif /* XTC_TLS_ENABLED */
