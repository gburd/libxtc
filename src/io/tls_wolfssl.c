/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * src/io/tls_wolfssl.c
 *	wolfSSL TLS backend for xtc_tls.
 *
 *	Compiled into libxtc.a only when configure sets
 *	XTC_TLS_BACKEND_WOLFSSL=1 (--with-tls=wolfssl).  Implements the
 *	same internal seam as tls_openssl.c using wolfSSL's native API
 *	(the wolfSSL_* family, not the OpenSSL-compat shim): context
 *	create/free, non-blocking handshake (client and server), read,
 *	write, shutdown, and error mapping into XTC_E_*.
 *
 *	Non-blocking discipline:
 *
 *	  The caller's fd is non-blocking.  wolfSSL_set_fd binds it and
 *	  wolfSSL_set_using_nonblock tells wolfSSL not to expect a
 *	  blocking socket.  wolfSSL_negotiate / wolfSSL_read /
 *	  wolfSSL_write then return < 0 with wolfSSL_get_error reporting
 *	  WOLFSSL_ERROR_WANT_READ / WANT_WRITE when the fd stalls; we
 *	  surface XTC_E_AGAIN with wants_read / wants_write set, exactly
 *	  like the OpenSSL backend.  The caller re-drives after polling.
 *
 *	Internal struct layout (private to this file):
 *
 *	  struct xtc_tls_ctx {
 *	      xtc_tls_role_t   role;
 *	      WOLFSSL_CTX     *ctx;
 *	      char            *alpn;     // comma-joined names, or NULL
 *	  };
 *
 *	  struct xtc_tls {
 *	      xtc_tls_ctx_t  *ctx;
 *	      int             fd;
 *	      WOLFSSL        *ssl;
 *	      int             wants_read;
 *	      int             wants_write;
 *	  };
 *
 *	ALPN: xtc_tls_opts.alpn_protos is the OpenSSL wire form
 *	("\x02h2\x08http/1.1").  wolfSSL_UseALPN instead takes a
 *	comma-separated list of names ("h2,http/1.1"), set per-session.
 *	ctx_create decodes the wire form into that comma form once.
 *
 *	s_async note: wolfSSL_Init (called once via pthread_once) is
 *	XTC_BLOCKING_OK -- a one-shot startup initialiser amortised after
 *	the first context creation.  All per-connection paths are
 *	non-blocking and never block the loop.
 */

#include "xtc_int.h"
#include "xtc_tls.h"

#if defined(XTC_TLS_BACKEND_WOLFSSL)

#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>   /* MSG_NOSIGNAL / SO_NOSIGPIPE */

#include <wolfssl/options.h>
#include <wolfssl/ssl.h>
#include <wolfssl/error-ssl.h>   /* SOCKET_ERROR_E, SOCKET_PEER_CLOSED_E */

#define XTC_TLS_SESS_TAG "xtw1"   /* marks this backend's saved sessions */
#include "tls_common.h"

/* -------------------------------------------------------------------------
 * Internal struct definitions.
 * ----------------------------------------------------------------------- */

struct xtc_tls_ctx {
	xtc_tls_role_t   role;
	WOLFSSL_CTX     *ctx;
	char            *alpn;   /* comma-joined protocol names; NULL if unset */
	int              ticket_life;  /* session_tickets, seconds; 0 = off (2.5) */
	int              has_cert;     /* cert_file AND key_file loaded */
	unsigned char    trust[XTC_TLS_ID_LEN];   /* see tls_common.h */
};


struct xtc_tls {
	xtc_tls_ctx_t  *ctx;
	int             fd;
	WOLFSSL        *ssl;
	char           *hostname;   /* expected peer name; NULL = none */
	struct xtc_tls_offer offer; /* a CLIENT's saved session */
	int             wants_read;
	int             wants_write;
};

/* -------------------------------------------------------------------------
 * One-time library initialisation.
 * ----------------------------------------------------------------------- */

static pthread_once_t s_init_once = PTHREAD_ONCE_INIT;

static void
wolfssl_global_init(void)  /* XTC_BLOCKING_OK: one-shot startup initialiser */
{
	(void)wolfSSL_Init();
}

/* -------------------------------------------------------------------------
 * Error-queue hygiene.  wolfSSL_get_error reads the per-session error, so
 * a stale entry cannot misclassify another connection the way OpenSSL's
 * shared queue did; but the OpenSSL-compat build also pushes every failure
 * onto a per-thread queue that the application's own ERR_get_error would
 * then see.  Clear it before each operation and after a failure so one
 * connection's error never reaches another caller on the thread.
 * ----------------------------------------------------------------------- */

static void
tls_err_clear(void)
{
#if defined(OPENSSL_EXTRA) || defined(DEBUG_WOLFSSL_VERBOSE)
	wolfSSL_ERR_clear_error();
#endif
}

/* -------------------------------------------------------------------------
 * Map a wolfSSL get_error result into XTC_E_AGAIN (with direction set),
 * XTC_E_IO (peer or transport failure), or a hard error.
 * ----------------------------------------------------------------------- */

static int
map_want(struct xtc_tls *t, int err)
{
	tls_err_clear();
	switch (err) {
	case WOLFSSL_ERROR_WANT_READ:
		t->wants_read = 1;
		return XTC_E_AGAIN;
	case WOLFSSL_ERROR_WANT_WRITE:
		t->wants_write = 1;
		return XTC_E_AGAIN;
	case WOLFSSL_ERROR_ZERO_RETURN:   /* close_notify where data was due */
	case WOLFSSL_ERROR_SYSCALL:
	case SOCKET_ERROR_E:
	case SOCKET_PEER_CLOSED_E:
		return XTC_E_IO;          /* peer or transport went away */
	default:
		return XTC_E_INTERNAL;
	}
}

/* -------------------------------------------------------------------------
 * ALPN wire form -> comma-joined name string.  Returns XTC_OK and sets
 * *out (malloc'd, free with __os_free) or NULL when there is nothing to
 * set.
 * ----------------------------------------------------------------------- */

#ifdef HAVE_ALPN
static int
alpn_to_csv(const char *wire, char **out)
{
	const unsigned char *p     = (const unsigned char *)wire;
	size_t               off   = 0;
	size_t               total = 0;
	size_t               count = 0;
	char                *buf;
	size_t               pos = 0;
	int                  rc;

	*out = NULL;

	if (!xtc_tls_alpn_wire_ok(wire))
		return XTC_E_INVAL;
	while (wire[off] != '\0') {
		size_t l = (unsigned char)wire[off];
		if (l == 0)
			return XTC_E_INVAL;
		total += l;
		count++;
		off += 1 + l;
	}
	if (count == 0)
		return XTC_OK;

	/* names + (count-1) commas + NUL */
	if (total > SIZE_MAX - count)        /* overflow guard */
		return XTC_E_INVAL;
	if ((rc = __os_malloc(total + count, (void **)&buf)) != XTC_OK)
		return rc;

	off = 0;
	while (wire[off] != '\0') {
		size_t l = (unsigned char)p[off];
		if (pos != 0)
			buf[pos++] = ',';
		memcpy(buf + pos, p + off + 1, l);
		pos += l;
		off += 1 + l;
	}
	buf[pos] = '\0';
	*out = buf;
	return XTC_OK;
}
#endif /* HAVE_ALPN */

/*
 * Resolve the effective peer-verification mode.  verify_peer_mode wins
 * when set; otherwise the legacy verify_peer int (non-zero = REQUIRE);
 * otherwise the ROLE default: a CLIENT verifies the server (REQUIRE), a
 * SERVER does not ask for a client certificate (NONE).  Before 1.50 a
 * zeroed opts meant NONE for a client, and this backend ignored
 * verify_peer_mode entirely (PLAN 19.27.8).  Keep in sync with the
 * other tls_<backend>.c copies.
 */
static xtc_tls_verify_mode_t
resolve_verify(xtc_tls_role_t role, const xtc_tls_opts_t *opts)
{
	if (opts != NULL && opts->verify_peer_mode != XTC_TLS_VERIFY_DEFAULT)
		return opts->verify_peer_mode;
	if (opts != NULL && opts->verify_peer)
		return XTC_TLS_VERIFY_REQUIRE;
	return (role == XTC_TLS_CLIENT) ? XTC_TLS_VERIFY_REQUIRE
	                                : XTC_TLS_VERIFY_NONE;
}

/* -------------------------------------------------------------------------
 * Session resumption (2.5, report 29.5).
 *
 * wolfSSL's ticket support is a build option (HAVE_SESSION_TICKET).
 * With it, a server issues tickets under wolfSSL's own default
 * encryption callback and wolfSSL_CTX_set_TicketHint carries the
 * lifetime; a client asks per session with wolfSSL_UseSessionTicket.
 * The server's session cache has no settable entry count in the public
 * API, so xtc_tls_ctx_create refuses opts.session_cache_size.
 * ----------------------------------------------------------------------- */
static int
wolf_apply_resumption(struct xtc_tls_ctx *c, const xtc_tls_opts_t *opts)
{
	/*
	 * wolfSSL keeps ONE session cache for the whole process and resumes
	 * from it without being asked, so a TLS 1.2 session ID a client got
	 * from one server context resumed on any other, a context that
	 * requires a client certificate included.  A server therefore never
	 * uses it, tickets on or off: a ticket is sealed under its own
	 * context's key and needs no cache.
	 */
	if (c->role == XTC_TLS_SERVER || opts == NULL ||
	    opts->session_tickets == 0)
		(void)wolfSSL_CTX_set_session_cache_mode(c->ctx,
		    WOLFSSL_SESS_CACHE_OFF);
	if (opts == NULL || opts->session_tickets == 0) {
		/* The default: no resumption, so no tickets either. */
#if defined(HAVE_SESSION_TICKET)
		if (c->role == XTC_TLS_SERVER) {
			(void)wolfSSL_CTX_NoTicketTLSv12(c->ctx);
#if defined(WOLFSSL_TLS13)
			(void)wolfSSL_CTX_no_ticket_TLSv13(c->ctx);
#endif
		}
#endif
		return XTC_OK;
	}
	if (opts->session_tickets < 0 || opts->session_tickets > 0x7FFFFFFFLL)
		return XTC_E_INVAL;
#if !defined(HAVE_SESSION_TICKET)
	return XTC_E_NOSYS;   /* this wolfSSL build has no ticket support */
#else
	c->ticket_life = (int)opts->session_tickets;
	if (c->role == XTC_TLS_SERVER &&
	    wolfSSL_CTX_set_TicketHint(c->ctx, c->ticket_life) !=
	    WOLFSSL_SUCCESS)
		return XTC_E_INTERNAL;
	return XTC_OK;
#endif
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_ctx_create __P((xtc_tls_role_t,
 * PUBLIC:                              const xtc_tls_opts_t *,
 * PUBLIC:                              xtc_tls_ctx_t **));
 * PUBLIC: void xtc_tls_ctx_destroy __P((xtc_tls_ctx_t *));
 * ----------------------------------------------------------------------- */

int
xtc_tls_ctx_create(xtc_tls_role_t role,
                   const xtc_tls_opts_t *opts,
                   xtc_tls_ctx_t **out)
{
	xtc_tls_opts_t        opts_full;
	struct xtc_tls_ctx    *c;
	WOLFSSL_METHOD        *method;
	xtc_tls_verify_mode_t  vm;
	int                    rc, vmin, vmax;

	if (out == NULL)
		return XTC_E_INVAL;
	*out = NULL;
	if ((rc = __xtc_tls_opts_in(&opts, &opts_full)) != XTC_OK ||
	    (rc = xtc_tls_opts_nosys(opts, XTC_TLS_NO_CIPHER_LIST |
	    XTC_TLS_NO_CIPHERSUITES | XTC_TLS_NO_GROUPS | XTC_TLS_NO_CRL |
	    XTC_TLS_NO_PASSPHRASE | XTC_TLS_NO_SESSION_CACHE)) != XTC_OK ||
	    (rc = xtc_tls_version_window(opts, &vmin, &vmax)) != XTC_OK)
		return rc;

	pthread_once(&s_init_once, wolfssl_global_init); /* XTC_BLOCKING_OK */

	if ((rc = __os_calloc(1, sizeof(*c), (void **)&c)) != XTC_OK)
		return rc;

	c->role = role;
	vm = resolve_verify(role, opts);
	xtc_tls_trust_id(c->trust, vm, opts);

	/* wolfSSL has no call outside its OpenSSL-compat layer that lowers
	 * the maximum, so a maximum of TLS 1.2 picks the 1.2-only method.
	 * The v23 method negotiates up to 1.3, and down to 1.1 in a build
	 * with old TLS, which is what the minimum set below is for. */
	if (vmax == XTC_TLS_VER_12)
		method = (role == XTC_TLS_SERVER)
		    ? wolfTLSv1_2_server_method()
		    : wolfTLSv1_2_client_method();
	else
		method = (role == XTC_TLS_SERVER)
		    ? wolfSSLv23_server_method()
		    : wolfSSLv23_client_method();
	if (method == NULL) {
		__os_free(c);
		return XTC_E_INTERNAL;
	}

	c->ctx = wolfSSL_CTX_new(method);
	if (c->ctx == NULL) {
		__os_free(c);
		return XTC_E_NOMEM;
	}
	if (wolfSSL_CTX_SetMinVersion(c->ctx, vmin == XTC_TLS_VER_13
	    ? WOLFSSL_TLSV1_3 : WOLFSSL_TLSV1_2) != WOLFSSL_SUCCESS) {
		rc = XTC_E_INVAL;
		goto fail;
	}

	if (opts == NULL)
		goto done;

	/* ---- Certificate chain ---- */
	if (opts->cert_file != NULL) {
		if (wolfSSL_CTX_use_certificate_chain_file(c->ctx,
		        opts->cert_file) != WOLFSSL_SUCCESS) {
			rc = XTC_E_INVAL;
			goto fail;
		}
	}

	/* ---- Private key ---- */
	if (opts->key_file != NULL) {
		if (wolfSSL_CTX_use_PrivateKey_file(c->ctx, opts->key_file,
		        WOLFSSL_FILETYPE_PEM) != WOLFSSL_SUCCESS) {
			rc = XTC_E_INVAL;
			goto fail;
		}
	}
	c->has_cert = opts->cert_file != NULL && opts->key_file != NULL;

	/* ---- CA bundle ---- */
	if (opts->ca_file != NULL) {
		if (wolfSSL_CTX_load_verify_locations(c->ctx, opts->ca_file,
		        NULL) != WOLFSSL_SUCCESS) {
			rc = XTC_E_INVAL;
			goto fail;
		}
	}

	/* ---- ALPN (decoded to comma form; applied per-session) ---- */
	if (opts->alpn_protos != NULL && opts->alpn_protos[0] != '\0') {
#ifdef HAVE_ALPN
		if ((rc = alpn_to_csv(opts->alpn_protos, &c->alpn)) != XTC_OK)
			goto fail;
#else
		/* wolfSSL built without --enable-alpn: refuse rather than
		 * silently not negotiating the requested protocol. */
		rc = XTC_E_NOSYS;
		goto fail;
#endif
	}

done:
	/*
	 * Peer verification (see resolve_verify; applied here so a NULL
	 * opts gets the role default too).  CLIENT: VERIFY_PEER verifies
	 * the server against ca_file or, when none was given, the platform
	 * trust store.  SERVER: VERIFY_PEER requests a client certificate
	 * (and rejects an invalid one); REQUIRE adds FAIL_IF_NO_PEER_CERT,
	 * REQUEST accepts a client that sends none -- the OpenSSL meaning.
	 */
	if (vm == XTC_TLS_VERIFY_NONE) {
		wolfSSL_CTX_set_verify(c->ctx, WOLFSSL_VERIFY_NONE, NULL);
	} else {
		int mode = WOLFSSL_VERIFY_PEER;
		if (role == XTC_TLS_SERVER && vm == XTC_TLS_VERIFY_REQUIRE)
			mode |= WOLFSSL_VERIFY_FAIL_IF_NO_PEER_CERT;
		wolfSSL_CTX_set_verify(c->ctx, mode, NULL);
		/*
		 * No anchors => every handshake fails closed.  A wolfSSL
		 * built without WOLFSSL_SYS_CA_CERTS (--enable-sys-ca-certs,
		 * the default since 5.5) cannot read the platform store:
		 * there a verifying client must set ca_file.
		 */
#ifdef WOLFSSL_SYS_CA_CERTS
		if (role == XTC_TLS_CLIENT &&
		    (opts == NULL || opts->ca_file == NULL))
			(void)wolfSSL_CTX_load_system_CA_certs(c->ctx);
#endif
	}

	/* Session resumption (2.5, report 29.5).  Off unless asked; after
	 * `done:` so a NULL opts lands here too. */
	xtc_tls_trust_settle(c->trust, vm, opts);
	if ((rc = wolf_apply_resumption(c, opts)) != XTC_OK)
		goto fail;

	*out = c;
	return XTC_OK;

fail:
	if (c->alpn != NULL)
		__os_free(c->alpn);
	wolfSSL_CTX_free(c->ctx);
	__os_free(c);
	return rc;
}

void
xtc_tls_ctx_destroy(xtc_tls_ctx_t *ctx)
{
	if (ctx == NULL)
		return;
	if (ctx->alpn != NULL)
		__os_free(ctx->alpn);
	if (ctx->ctx != NULL)
		wolfSSL_CTX_free(ctx->ctx);
	__os_free(ctx);
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_create  __P((xtc_tls_ctx_t *, int, xtc_tls_t **));
 * PUBLIC: void xtc_tls_destroy __P((xtc_tls_t *));
 * ----------------------------------------------------------------------- */

int
xtc_tls_create(xtc_tls_ctx_t *ctx, int fd, xtc_tls_t **out)
{
	struct xtc_tls *t;
	int             rc;

	if (ctx == NULL || fd < 0 || out == NULL)
		return XTC_E_INVAL;
	*out = NULL;

	if ((rc = __os_calloc(1, sizeof(*t), (void **)&t)) != XTC_OK)
		return rc;

	t->ctx         = ctx;
	t->fd          = fd;
	xtc_tls_clear_wants(t);

	/*
	 * A server context with no certificate and key cannot complete a
	 * handshake on any backend, and the others say so AT the handshake
	 * (XTC_E_INTERNAL).  wolfSSL_new refuses to build such a server
	 * session at all ("Server missing certificate") unless the library
	 * has PSK on (Debian's does, through --enable-distro), so this call
	 * failed with XTC_E_NOMEM on most builds.  So such a connection
	 * gets no wolfSSL session, and its handshake, read, write and
	 * shutdown return XTC_E_INTERNAL, whatever the build.
	 */
	if (ctx->role == XTC_TLS_SERVER && !ctx->has_cert) {
		t->ssl = NULL;
		goto bind;
	}

	t->ssl = wolfSSL_new(ctx->ctx);
	if (t->ssl == NULL) {
		__os_free(t);
		return XTC_E_NOMEM;
	}

	if (wolfSSL_set_fd(t->ssl, fd) != WOLFSSL_SUCCESS) {
		wolfSSL_free(t->ssl);
		__os_free(t);
		return XTC_E_INTERNAL;
	}

	/* The fd is non-blocking; tell wolfSSL so it returns WANT_* rather
	 * than spinning. */
	wolfSSL_set_using_nonblock(t->ssl, 1);
	/* wolfSSL's socket I/O sends with these flags: MSG_NOSIGNAL makes a
	 * write to a peer that has gone an error instead of a SIGPIPE that
	 * kills the host process (reproduced: exit 141 without it). */
#if defined(MSG_NOSIGNAL)
	wolfSSL_SetIOWriteFlags(t->ssl, MSG_NOSIGNAL);
#elif defined(SO_NOSIGPIPE)
	{
		int one = 1;
		(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	}
#endif

	/* ALPN: comma-form list, fail handshake on mismatch (matches the
	 * strictness of the OpenSSL server-select callback). */
#ifdef HAVE_ALPN
	if (ctx->alpn != NULL) {
		if (wolfSSL_UseALPN(t->ssl, ctx->alpn,
		        (unsigned int)strlen(ctx->alpn),
		        WOLFSSL_ALPN_CONTINUE_ON_MISMATCH) != WOLFSSL_SUCCESS) {
			wolfSSL_free(t->ssl);
			__os_free(t);
			return XTC_E_INTERNAL;
		}
	}
#endif

	if (ctx->role == XTC_TLS_SERVER)
		wolfSSL_set_accept_state(t->ssl);
	else
		wolfSSL_set_connect_state(t->ssl);

#if defined(HAVE_SESSION_TICKET)
	/* Session resumption (2.5): wolfSSL asks for tickets per session on
	 * the client side (the server's ticket issuing is on the ctx). */
	if (ctx->ticket_life > 0 && ctx->role == XTC_TLS_CLIENT &&
	    wolfSSL_UseSessionTicket(t->ssl) != WOLFSSL_SUCCESS) {
		wolfSSL_free(t->ssl);
		__os_free(t);
		return XTC_E_INTERNAL;
	}
#endif

bind:
	if ((rc = __xtc_tls_fd_bind(fd, t)) != XTC_OK) {
		xtc_tls_destroy(t);
		return rc;
	}
	*out = t;
	return XTC_OK;
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_ctx_set_ticket_keys __P((xtc_tls_ctx_t *, const void *, size_t));
 * PUBLIC: int  xtc_tls_session_reused __P((const xtc_tls_t *));
 * PUBLIC: int  xtc_tls_session_get __P((const xtc_tls_t *, void *, size_t, size_t *));
 * PUBLIC: int  xtc_tls_session_set __P((xtc_tls_t *, const void *, size_t));
 * ----------------------------------------------------------------------- */

int
xtc_tls_ctx_set_ticket_keys(xtc_tls_ctx_t *ctx, const void *keys, size_t len)
{
	if (ctx == NULL || keys == NULL || len == 0 ||
	    len % XTC_TLS_TICKET_KEY_LEN != 0 ||
	    len > 2 * XTC_TLS_TICKET_KEY_LEN)
		return XTC_E_INVAL;
	if (ctx->role != XTC_TLS_SERVER)
		return XTC_E_INVAL;
	/*
	 * wolfSSL's shared-key hook is wolfSSL_CTX_set_TicketEncCb, a
	 * CALLBACK the embedder implements: it hands the callback a key name
	 * and expects it to encrypt or decrypt the ticket itself, so the key
	 * material, the AEAD and the key-name matching are all the
	 * embedder's.  Loading keys into wolfSSL's own default callback is
	 * not something the public API offers.  Implementing the AEAD inside
	 * libxtc to fake this call would mean libxtc choosing the ticket
	 * cipher for one backend only, with a format no other backend
	 * reads; that is a worse answer than saying the call is not
	 * available here.
	 */
	return XTC_E_NOSYS;
}

int
xtc_tls_session_reused(const xtc_tls_t *tls)
{
	if (tls == NULL || tls->ssl == NULL)
		return 0;
	return wolfSSL_session_reused(tls->ssl) ? 1 : 0;
}

int
xtc_tls_session_get(const xtc_tls_t *tls, void *buf, size_t buflen,
    size_t *out_len)
{
	WOLFSSL_SESSION *sess;
	unsigned char *p;
	int n;

	if (tls == NULL || buf == NULL || out_len == NULL)
		return XTC_E_INVAL;
	*out_len = 0;
	if (tls->ssl == NULL || tls->ctx == NULL)
		return XTC_E_INVAL;
	/* The tag below says what was checked, so nothing before it was. */
	if (tls->ctx->role != XTC_TLS_CLIENT ||
	    !wolfSSL_is_init_finished(tls->ssl))
		return XTC_E_NOTFOUND;
	if ((sess = wolfSSL_get1_session(tls->ssl)) == NULL)
		return XTC_E_NOTFOUND;
	n = wolfSSL_i2d_SSL_SESSION(sess, NULL);
	if (n <= 0) {
		wolfSSL_SESSION_free(sess);
		return XTC_E_NOTFOUND;
	}
	*out_len = XTC_TLS_SESS_TAG_LEN + (size_t)n;
	if (*out_len > buflen) {
		wolfSSL_SESSION_free(sess);
		return XTC_E_RANGE;
	}
	p = (unsigned char *)buf + XTC_TLS_SESS_TAG_LEN;
	n = wolfSSL_i2d_SSL_SESSION(sess, &p);
	wolfSSL_SESSION_free(sess);
	if (n <= 0) {
		*out_len = 0;
		return XTC_E_NOTFOUND;
	}
	*out_len = XTC_TLS_SESS_TAG_LEN + (size_t)n;
	xtc_tls_offer_tag(&tls->offer, tls->ctx->trust, buf, *out_len);
	return XTC_OK;
}

int
xtc_tls_session_set(xtc_tls_t *tls, const void *session, size_t len)
{
	if (tls == NULL || session == NULL || len == 0 || len > INT_MAX)
		return XTC_E_INVAL;
	if (tls->ssl == NULL || tls->ctx == NULL ||
	    tls->ctx->role != XTC_TLS_CLIENT)
		return XTC_E_INVAL;
	return xtc_tls_offer_set(&tls->offer, session, len);
}

/* Start the handshake with the saved session, if this connection may use
 * it (see struct xtc_tls_offer). */
static void
offer_session(struct xtc_tls *tls)
{
	const unsigned char *p;
	WOLFSSL_SESSION *sess;
	size_t len = 0;

	p = xtc_tls_offer_take(&tls->offer, tls->ctx->trust, &len);
	if (p != NULL && (sess = wolfSSL_d2i_SSL_SESSION(NULL, &p,
	    (long)len)) != NULL) {
#if defined(OPENSSL_ALL) || defined(WOLFSSL_NGINX) || defined(WOLFSSL_HAPROXY)
		/*
		 * Offer the ticket with an empty session ID (RFC 5077, 3.4).
		 * With one in the hello, wolfSSL's TLS 1.2 client takes the
		 * server to have resumed whenever the session holds a ticket,
		 * and fails the handshake when the server could not open it
		 * and ran a full one.
		 */
		(void)wolfSSL_SESSION_set1_id(sess, (const unsigned char *)"",
		    0);
#endif
		(void)wolfSSL_set_session(tls->ssl, sess);
		wolfSSL_SESSION_free(sess);
	}
	xtc_tls_offer_drop(&tls->offer);
}

/* SNI context-selection callback + custom transport + client SNI host:
 * not supported on this backend (see the OpenSSL backend for the full
 * implementation).  Uniform API -> XTC_E_NOSYS, matching the accessor
 * stubs. */
int
xtc_tls_ctx_set_sni_cb(xtc_tls_ctx_t *ctx, xtc_tls_sni_fn cb, void *userdata)
{
	(void)ctx; (void)cb; (void)userdata;
	return XTC_E_NOSYS;
}

int
xtc_tls_create_transport(xtc_tls_ctx_t *ctx,
                         const xtc_tls_transport_t *transport,
                         xtc_tls_t **out)
{
	(void)ctx; (void)transport;
	if (out != NULL)
		*out = NULL;
	return XTC_E_NOSYS;
}

/*
 * Client SNI + RFC 6125 name check.  The name is recorded here and
 * applied when the handshake starts (begin_handshake), so a later
 * call can still replace or clear it: wolfSSL_UseSNI sends it in the
 * ClientHello and wolfSSL_check_domain_name makes the chain verify
 * match it against the certificate's SAN / CN.  Like OpenSSL, the name
 * is only enforced when the context verifies peers.
 */
int
xtc_tls_set_hostname(xtc_tls_t *tls, const char *name)
{
	char   *copy = NULL;
	size_t  len;
	int     rc;

	if (tls == NULL)
		return XTC_E_INVAL;
	if (tls->ctx->role != XTC_TLS_CLIENT)
		return XTC_OK;   /* no-op on the server side */
	if (tls->ssl == NULL)
		return XTC_E_INVAL;
	if (tls->offer.started)
		return XTC_E_INVAL;   /* must precede xtc_tls_handshake */
	len = (name != NULL) ? strlen(name) : 0;
	if (len > 0xffff)
		return XTC_E_INVAL;   /* SNI length is a u16 */
	if (len != 0) {
		if (len > SIZE_MAX - 1)          /* len + 1 below must not wrap */
			return XTC_E_INVAL;
		if ((rc = __os_malloc(len + 1, (void **)&copy)) != XTC_OK)
			return rc;
		memcpy(copy, name, len + 1);
	}
	if (tls->hostname != NULL)
		__os_free(tls->hostname);
	tls->hostname = copy;
	xtc_tls_offer_name(&tls->offer, copy);
	return XTC_OK;
}

static int
apply_hostname(struct xtc_tls *t)
{
	size_t len;

	if (t->hostname == NULL)
		return XTC_OK;
	len = strlen(t->hostname);
#ifdef HAVE_SNI
	if (wolfSSL_UseSNI(t->ssl, WOLFSSL_SNI_HOST_NAME, t->hostname,
	        (unsigned short)len) != WOLFSSL_SUCCESS)
		return XTC_E_INTERNAL;
#endif
	if (wolfSSL_check_domain_name(t->ssl, t->hostname) != WOLFSSL_SUCCESS)
		return XTC_E_NOMEM;
	return XTC_OK;
}

/*
 * What must happen before the first wolfSSL call that can start the
 * handshake, which is a read or a write as well as xtc_tls_handshake.
 * After a failure the next call tries again, so the name is never left
 * out.
 */
static int
begin_handshake(struct xtc_tls *tls)
{
	int rc;

	if (tls->offer.started)
		return XTC_OK;
	if ((rc = apply_hostname(tls)) != XTC_OK)
		return rc;
	offer_session(tls);
	return XTC_OK;
}

/* PUBLIC: int __xtc_tls_fd __P((const xtc_tls_t *)); */
/* The connection's fd, -1 for a custom transport (tls_fd.c). */
int
__xtc_tls_fd(const xtc_tls_t *tls)
{
	return tls == NULL ? -1 : tls->fd;
}

void
xtc_tls_destroy(xtc_tls_t *tls)
{
	if (tls == NULL)
		return;
	__xtc_tls_fd_unbind(tls->fd, tls);
	if (tls->hostname != NULL)
		__os_free(tls->hostname);
	if (tls->ssl != NULL)
		wolfSSL_free(tls->ssl);
	xtc_tls_offer_drop(&tls->offer);
	__os_free(tls);
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_handshake __P((xtc_tls_t *));
 * ----------------------------------------------------------------------- */

int
xtc_tls_handshake(xtc_tls_t *tls)
{
	int rc, err;

	if (tls == NULL)
		return XTC_E_INVAL;

	xtc_tls_clear_wants(tls);
	if (tls->ssl == NULL)
		return XTC_E_INTERNAL;   /* a server with no certificate */

	if ((rc = begin_handshake(tls)) != XTC_OK)
		return rc;
	tls_err_clear();
	rc = wolfSSL_negotiate(tls->ssl);
	if (rc == WOLFSSL_SUCCESS)
		return XTC_OK;

	err = wolfSSL_get_error(tls->ssl, rc);
	return map_want(tls, err);
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_read  __P((xtc_tls_t *, void *, size_t, size_t *));
 * PUBLIC: int  xtc_tls_write __P((xtc_tls_t *, const void *, size_t, size_t *));
 * ----------------------------------------------------------------------- */

int
xtc_tls_read(xtc_tls_t *tls, void *buf, size_t buflen, size_t *out_n)
{
	int rc, err;

	if (tls == NULL || buf == NULL || out_n == NULL)
		return XTC_E_INVAL;

	*out_n           = 0;
	xtc_tls_clear_wants(tls);
	if (tls->ssl == NULL)
		return XTC_E_INTERNAL;

	if ((rc = begin_handshake(tls)) != XTC_OK)
		return rc;
	tls_err_clear();
	rc = wolfSSL_read(tls->ssl, buf, (int)buflen);
	if (rc > 0) {
		*out_n = (size_t)rc;
		return XTC_OK;
	}
	err = wolfSSL_get_error(tls->ssl, rc);
	if (rc == 0 && err == WOLFSSL_ERROR_ZERO_RETURN) {
		/* Clean peer close_notify: treat as EOF.  A 0 return for any
		 * other reason is the transport closing without close_notify
		 * (truncation), which map_want reports as XTC_E_IO. */
		tls_err_clear();
		return XTC_OK;
	}
	return map_want(tls, err);
}

int
xtc_tls_write(xtc_tls_t *tls, const void *buf, size_t buflen, size_t *out_n)
{
	int rc, err;

	if (tls == NULL || buf == NULL || out_n == NULL)
		return XTC_E_INVAL;

	*out_n           = 0;
	xtc_tls_clear_wants(tls);
	if (tls->ssl == NULL)
		return XTC_E_INTERNAL;

	if ((rc = begin_handshake(tls)) != XTC_OK)
		return rc;
	tls_err_clear();
	rc = wolfSSL_write(tls->ssl, buf, (int)buflen);
	if (rc > 0) {
		*out_n = (size_t)rc;
		return XTC_OK;
	}

	err = wolfSSL_get_error(tls->ssl, rc);
	return map_want(tls, err);
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_wants_read  __P((const xtc_tls_t *));
 * PUBLIC: int  xtc_tls_wants_write __P((const xtc_tls_t *));
 * ----------------------------------------------------------------------- */

XTC_TLS_DEFINE_WANTS_ACCESSORS

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_shutdown __P((xtc_tls_t *));
 *
 * wolfSSL_shutdown returns WOLFSSL_SUCCESS on a completed bidirectional
 * close, WOLFSSL_SHUTDOWN_NOT_DONE when only our close_notify has been
 * sent (the caller may close the fd now), or < 0 for WANT_* / errors.
 * ----------------------------------------------------------------------- */

int
xtc_tls_shutdown(xtc_tls_t *tls)
{
	int rc, err;

	if (tls == NULL)
		return XTC_E_INVAL;

	xtc_tls_clear_wants(tls);
	if (tls->ssl == NULL)
		return XTC_E_INTERNAL;

	tls_err_clear();
	rc = wolfSSL_shutdown(tls->ssl);
	if (rc == WOLFSSL_SUCCESS || rc == WOLFSSL_SHUTDOWN_NOT_DONE)
		return XTC_OK;

	err = wolfSSL_get_error(tls->ssl, rc);
	return map_want(tls, err);
}

XTC_TLS_DEFINE_INTROSPECT_STUBS   /* introspection not yet ported to wolfSSL */
XTC_TLS_DEFINE_KTLS_STUBS         /* kernel TLS: OpenSSL backend only */

#endif /* XTC_TLS_BACKEND_WOLFSSL */
