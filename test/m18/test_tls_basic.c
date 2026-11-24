/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/m18/test_tls_basic.c
 *	Smoke tests for the xtc_tls API surface (TLS-1 task).
 *
 *	These tests exercise the public API symbols -- create/destroy
 *	lifecycle and the NOSYS stub contract -- without requiring an
 *	actual TLS handshake.  When TLS support is not compiled in
 *	(--with-tls=none) every test skips cleanly.
 *
 *	TLS-2 will extend this file with real handshake tests once the
 *	OpenSSL backend is implemented.
 */

#include "munit.h"
#include "xtc_int.h"
#include "xtc_tls.h"

#include <sys/socket.h>
#include <unistd.h>

/* -------------------------------------------------------------------------
 * Helpers.
 * ----------------------------------------------------------------------- */

/*
 * When TLS is not compiled in, every API call returns XTC_E_NOSYS.
 * When it IS compiled in but the TLS-2 implementation is not yet
 * landed, the skeleton also returns XTC_E_NOSYS.  Both outcomes are
 * acceptable for TLS-1.
 */
#define TLS_ACCEPTABLE(rc) \
	((rc) == XTC_OK || (rc) == XTC_E_NOSYS)

/* -------------------------------------------------------------------------
 * Test: ctx create + destroy with NULL cert files (server role).
 *
 * Verifies:
 *   - xtc_tls_ctx_create compiles and links.
 *   - With NULL cert_file / key_file, returns XTC_OK or XTC_E_NOSYS.
 *   - xtc_tls_ctx_destroy handles the result correctly (no crash).
 * ----------------------------------------------------------------------- */
static MunitResult
test_ctx_create_destroy(const MunitParameter params[], void *data)
{
	xtc_tls_opts_t opts;
	xtc_tls_ctx_t *ctx = NULL;
	int rc;

	(void)params;
	(void)data;

	/* Zero out opts so all fields are NULL / 0. */
	__builtin_memset(&opts, 0, sizeof(opts));
	opts.size = sizeof opts;
	opts.verify_peer  = 0;
	opts.min_version  = XTC_TLS_VER_12;
	opts.max_version  = XTC_TLS_VER_13;

	rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx);
	munit_assert_true(TLS_ACCEPTABLE(rc));

	if (rc == XTC_E_NOSYS) {
		/* ctx must remain NULL when NOSYS is returned. */
		munit_assert_ptr_null(ctx);
	} else {
		/* ctx must be non-NULL on success. */
		munit_assert_ptr_not_null(ctx);
	}

	/* destroy must be safe regardless (NULL is a no-op). */
	xtc_tls_ctx_destroy(ctx);
	return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * Test: ctx create with NULL opts (defaults).
 * ----------------------------------------------------------------------- */
static MunitResult
test_ctx_null_opts(const MunitParameter params[], void *data)
{
	xtc_tls_ctx_t *ctx = NULL;
	int rc;

	(void)params;
	(void)data;

	rc = xtc_tls_ctx_create(XTC_TLS_CLIENT, NULL, &ctx);
	/* Since 1.50 NULL opts means a VERIFYING client.  mbedTLS has no
	 * platform trust store, so a verifying client with no ca_file is
	 * refused there with XTC_E_INVAL rather than silently trusting
	 * nothing (xtc_tls.h, ca_file).  Every other backend loads the
	 * platform store and succeeds. */
#if defined(XTC_TLS_BACKEND_MBEDTLS)
	munit_assert_int(rc, ==, XTC_E_INVAL);
	munit_assert_ptr_null(ctx);
#else
	munit_assert_true(TLS_ACCEPTABLE(rc));
#endif
	xtc_tls_ctx_destroy(ctx);
	return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * Test: NULL out-pointer returns XTC_E_INVAL.
 * ----------------------------------------------------------------------- */
static MunitResult
test_ctx_null_out(const MunitParameter params[], void *data)
{
	int rc;

	(void)params;
	(void)data;

	rc = xtc_tls_ctx_create(XTC_TLS_SERVER, NULL, NULL);
	munit_assert_int(rc, ==, XTC_E_INVAL);
	return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * Test: ctx_destroy(NULL) is a no-op (must not crash).
 * ----------------------------------------------------------------------- */
static MunitResult
test_ctx_destroy_null(const MunitParameter params[], void *data)
{
	(void)params;
	(void)data;
	xtc_tls_ctx_destroy(NULL);
	return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * Test: xtc_tls_create on a real socket returns XTC_OK or XTC_E_NOSYS
 *       and xtc_tls_destroy handles the result.
 * ----------------------------------------------------------------------- */
static MunitResult
test_tls_create_destroy(const MunitParameter params[], void *data)
{
	xtc_tls_opts_t opts;
	xtc_tls_ctx_t *ctx = NULL;
	xtc_tls_t     *tls = NULL;
	int ctx_rc, tls_rc;

	(void)params;
	(void)data;

	__builtin_memset(&opts, 0, sizeof(opts));
	opts.size = sizeof opts;
	ctx_rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx);
	munit_assert_true(TLS_ACCEPTABLE(ctx_rc));

	if (ctx_rc == XTC_OK) {
		/* Context was created: test per-connection create.  The fd
		 * must be a REAL socket: fd 3 used to stand in for one, but
		 * whether fd 3 is open depends on how the test was launched,
		 * and wolfSSL_set_fd rejects a closed descriptor (this failed
		 * on wolfSSL since before 1.50 whenever fd 3 was closed). */
		int sv[2];
		munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
		tls_rc = xtc_tls_create(ctx, sv[0], &tls);
#if defined(XTC_TLS_BACKEND_WOLFSSL)
		/* wolfSSL_new refuses a SERVER ctx with no certificate loaded
		 * (the zeroed opts above), so xtc_tls_create reports
		 * XTC_E_NOMEM there -- a known, pre-1.50 wolfSSL behavior, not
		 * a resource failure.  The other backends defer the missing-
		 * cert error to the handshake. */
		munit_assert_true(TLS_ACCEPTABLE(tls_rc) || tls_rc == XTC_E_NOMEM);
#else
		munit_assert_true(TLS_ACCEPTABLE(tls_rc));
#endif
		xtc_tls_destroy(tls);
		xtc_tls_ctx_destroy(ctx);
		(void)close(sv[0]);
		(void)close(sv[1]);
	}
	/* else: ctx is NULL (NOSYS); nothing more to test in TLS-1. */

	return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * Test: xtc_tls_create bad-argument guards.
 * ----------------------------------------------------------------------- */
static MunitResult
test_tls_create_inval(const MunitParameter params[], void *data)
{
	xtc_tls_t *tls = NULL;
	int rc;

	(void)params;
	(void)data;

	/* NULL ctx */
	rc = xtc_tls_create(NULL, 3, &tls);
	munit_assert_int(rc, ==, XTC_E_INVAL);

	/* negative fd */
	rc = xtc_tls_create((xtc_tls_ctx_t *)(uintptr_t)1, -1, &tls);
	munit_assert_int(rc, ==, XTC_E_INVAL);

	/* NULL out */
	rc = xtc_tls_create((xtc_tls_ctx_t *)(uintptr_t)1, 3, NULL);
	munit_assert_int(rc, ==, XTC_E_INVAL);

	return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * Test: xtc_tls_destroy(NULL) is a no-op.
 * ----------------------------------------------------------------------- */
static MunitResult
test_tls_destroy_null(const MunitParameter params[], void *data)
{
	(void)params;
	(void)data;
	xtc_tls_destroy(NULL);
	return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * Test: handshake / read / write / shutdown all return INVAL on NULL.
 * ----------------------------------------------------------------------- */
static MunitResult
test_null_tls_guards(const MunitParameter params[], void *data)
{
	size_t n = 0;
	char   buf[4] = {0};
	int    rc;

	(void)params;
	(void)data;

	rc = xtc_tls_handshake(NULL);
	munit_assert_int(rc, ==, XTC_E_INVAL);

	rc = xtc_tls_read(NULL, buf, sizeof(buf), &n);
	munit_assert_int(rc, ==, XTC_E_INVAL);

	rc = xtc_tls_write(NULL, buf, sizeof(buf), &n);
	munit_assert_int(rc, ==, XTC_E_INVAL);

	rc = xtc_tls_shutdown(NULL);
	munit_assert_int(rc, ==, XTC_E_INVAL);

	/* wants_read / wants_write return 0 on NULL, not INVAL. */
	munit_assert_int(xtc_tls_wants_read(NULL),  ==, 0);
	munit_assert_int(xtc_tls_wants_write(NULL), ==, 0);

	return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * Test: version constants are defined and have expected values.
 * ----------------------------------------------------------------------- */
static MunitResult
test_version_constants(const MunitParameter params[], void *data)
{
	(void)params;
	(void)data;

	munit_assert_int(XTC_TLS_VER_12, ==, 0x0303);
	munit_assert_int(XTC_TLS_VER_13, ==, 0x0304);
	munit_assert_int(XTC_TLS_SERVER,  ==, 0);
	munit_assert_int(XTC_TLS_CLIENT,  ==, 1);
	return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * Test: alpn_protos must be a well-formed wire list ("\x02h2..."), on both
 * roles: a length byte that overstates the bytes left, or a zero length,
 * is XTC_E_INVAL.  The mbedTLS / GnuTLS / wolfSSL decoders used to step
 * past the string's NUL on such a list (a heap read overrun; found by
 * test/fuzz/fuzz_tls.c), and OpenSSL's server role accepted it.  The
 * list is an exact-size heap copy so ASan sees any read past the NUL.
 * ----------------------------------------------------------------------- */
static MunitResult
test_ctx_bad_alpn(const MunitParameter params[], void *data)
{
	static const char *const bad[] = { "\x05h2", "\x02h2\x09http/1.1",
	    "\x02h2\x01", "\xffx" };
	static const char *const good[] = { "\x02h2", "\x02h2\x08http/1.1" };
	xtc_tls_opts_t opts;
	xtc_tls_ctx_t *ctx;
	char *w;
	size_t i, n;
	int role, rc;

	(void)params;
	(void)data;
	for (role = 0; role < 2; role++) {
		for (i = 0; i < sizeof bad / sizeof bad[0] + 2; i++) {
			const char *src = i < 4 ? bad[i] : good[i - 4];
			n = strlen(src);
			w = malloc(n + 1);
			munit_assert_not_null(w);
			memcpy(w, src, n + 1);
			__builtin_memset(&opts, 0, sizeof(opts));
			opts.size = sizeof opts;
			opts.alpn_protos = w;
			opts.verify_peer_mode = XTC_TLS_VERIFY_NONE;
			ctx = NULL;
			rc = xtc_tls_ctx_create(role ? XTC_TLS_CLIENT
			    : XTC_TLS_SERVER, &opts, &ctx);
			free(w);
			if (rc == XTC_E_NOSYS)
				return MUNIT_SKIP;      /* no TLS, or no ALPN */
			if (i < 4) {
				munit_assert_int(rc, ==, XTC_E_INVAL);
				munit_assert_null(ctx);
			} else {
				munit_assert_int(rc, ==, XTC_OK);
				xtc_tls_ctx_destroy(ctx);
			}
		}
	}
	return MUNIT_OK;
}

/*
 * xtc_tls_by_fd and xtc_tls_handshake_deadline (2.4) on every backend,
 * --with-tls=none included: no session is ever found for an fd that has
 * none, and a NULL session is XTC_E_INVAL.
 */
static MunitResult
test_by_fd_deadline_args(const MunitParameter params[], void *data)
{
	(void)params;
	(void)data;
	munit_assert_null(xtc_tls_by_fd(-1));
	munit_assert_null(xtc_tls_by_fd(0));
	munit_assert_null(xtc_tls_by_fd(1 << 20));
	munit_assert_int(xtc_tls_handshake_deadline(NULL, -1), ==, XTC_E_INVAL);
	return MUNIT_OK;
}

/*
 * xtc_tls_by_fd takes no lock: readers on four threads look fds up
 * while a writer binds and unbinds them (through the internal seam
 * xtc_tls_create uses, so every backend runs it), including fds whose
 * chunk the writer allocates meanwhile.  A reader sees NULL or one of
 * the two values the writer stores for that fd, never anything else.
 * Run under TSan it also checks the publication is race-free.
 */
#include <pthread.h>

/* The internal bind seam (src/io/tls_common.h, not installed). */
int __xtc_tls_fd_bind(int fd, xtc_tls_t *tls);
void __xtc_tls_fd_unbind(int fd, const xtc_tls_t *tls);

#define BYFD_FDS 64
#define BYFD_SPAN 8192      /* spans the first two chunks */
static char g_byfd_obj[2][BYFD_FDS];
static int g_byfd_stop, g_byfd_bad;

static int
byfd_fd(int i)
{
	return 3 + (i * (BYFD_SPAN / BYFD_FDS)) % BYFD_SPAN;
}

static void *
byfd_reader(void *arg)
{
	xtc_tls_t *t;
	int i;
	(void)arg;
	while (!xtc_atomic_load_i32(&g_byfd_stop, xtc_mo_acquire))
		for (i = 0; i < BYFD_FDS; i++) {
			t = xtc_tls_by_fd(byfd_fd(i));
			if (t != NULL && t != (xtc_tls_t *)&g_byfd_obj[0][i] &&
			    t != (xtc_tls_t *)&g_byfd_obj[1][i])
				xtc_atomic_fetch_add_i32(&g_byfd_bad, 1,
				    xtc_mo_relaxed);
		}
	return NULL;
}

static MunitResult
test_by_fd_concurrent(const MunitParameter params[], void *data)
{
	pthread_t th[4];
	int i, r, k;
	(void)params;
	(void)data;

	g_byfd_stop = g_byfd_bad = 0;
	for (k = 0; k < 4; k++)
		munit_assert_int(pthread_create(&th[k], NULL, byfd_reader,
		    NULL), ==, 0);
	for (r = 0; r < 2000; r++)
		for (i = 0; i < BYFD_FDS; i++) {
			xtc_tls_t *v = (xtc_tls_t *)&g_byfd_obj[r & 1][i];
			munit_assert_int(__xtc_tls_fd_bind(byfd_fd(i), v), ==,
			    XTC_OK);
			if (r % 3 == 0)
				__xtc_tls_fd_unbind(byfd_fd(i), v);
		}
	xtc_atomic_store_i32(&g_byfd_stop, 1, xtc_mo_release);
	for (k = 0; k < 4; k++)
		(void)pthread_join(th[k], NULL);
	munit_assert_int(g_byfd_bad, ==, 0);
	/* Unbind only clears a slot that still names that session. */
	munit_assert_int(__xtc_tls_fd_bind(byfd_fd(0),
	    (xtc_tls_t *)&g_byfd_obj[0][0]), ==, XTC_OK);
	__xtc_tls_fd_unbind(byfd_fd(0), (xtc_tls_t *)&g_byfd_obj[1][0]);
	munit_assert_ptr_equal(xtc_tls_by_fd(byfd_fd(0)), &g_byfd_obj[0][0]);
	for (i = 0; i < BYFD_FDS; i++) {
		__xtc_tls_fd_unbind(byfd_fd(i), (xtc_tls_t *)&g_byfd_obj[0][i]);
		__xtc_tls_fd_unbind(byfd_fd(i), (xtc_tls_t *)&g_byfd_obj[1][i]);
		munit_assert_null(xtc_tls_by_fd(byfd_fd(i)));
	}
	munit_assert_int(__xtc_tls_fd_bind(1 << 24, NULL), ==, XTC_E_RANGE);
	return MUNIT_OK;
}

/* -------------------------------------------------------------------------
 * Suite.
 * ----------------------------------------------------------------------- */
static MunitTest tests[] = {
	{ "/ctx_create_destroy",   test_ctx_create_destroy, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/ctx_null_opts",        test_ctx_null_opts,      NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/ctx_null_out",         test_ctx_null_out,       NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/ctx_destroy_null",     test_ctx_destroy_null,   NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/tls_create_destroy",   test_tls_create_destroy, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/tls_create_inval",     test_tls_create_inval,   NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/tls_destroy_null",     test_tls_destroy_null,   NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/null_guards",          test_null_tls_guards,    NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/version_constants",    test_version_constants,  NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/ctx_bad_alpn",         test_ctx_bad_alpn,       NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/by_fd_deadline_args",  test_by_fd_deadline_args, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/by_fd_concurrent",     test_by_fd_concurrent,   NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

static const MunitSuite suite = {
	"/m18/tls_basic", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE
};

int
main(int argc, char *argv[])
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
