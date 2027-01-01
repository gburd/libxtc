/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * src/io/tls_mbedtls.c
 *	mbedTLS TLS backend for xtc_tls.
 *
 *	Compiled into libxtc.a only when configure sets
 *	XTC_TLS_BACKEND_MBEDTLS=1 (--with-tls=mbedtls).  Implements the
 *	same internal seam as tls_openssl.c: context create/free,
 *	non-blocking handshake (client and server), read, write,
 *	shutdown, and error mapping into XTC_E_*.
 *
 *	Non-blocking discipline:
 *
 *	  mbedTLS performs all transport via the BIO callbacks installed
 *	  with mbedtls_ssl_set_bio.  We install bio_send / bio_recv that
 *	  wrap a non-blocking read(2)/write(2) on the caller's fd and
 *	  translate EAGAIN/EWOULDBLOCK into MBEDTLS_ERR_SSL_WANT_WRITE /
 *	  MBEDTLS_ERR_SSL_WANT_READ.  mbedtls_ssl_handshake / read / write
 *	  then return those WANT codes, which we surface as XTC_E_AGAIN
 *	  with wants_read / wants_write set, exactly like the OpenSSL
 *	  backend's SSL_ERROR_WANT_READ / WANT_WRITE handling.  The caller
 *	  re-drives the operation after polling on the indicated direction.
 *
 *	Internal struct layout (private to this file):
 *
 *	  struct xtc_tls_ctx {
 *	      xtc_tls_role_t            role;
 *	      mbedtls_ssl_config        conf;
 *	      mbedtls_x509_crt          cert;       // own cert chain
 *	      mbedtls_pk_context        pkey;       // own private key
 *	      mbedtls_x509_crt          ca;         // CA bundle for verify
 *	      mbedtls_ctr_drbg_context  drbg;
 *	      mbedtls_entropy_context   entropy;
 *	      int                       have_cert;  // own_cert installed
 *	      int                       have_ca;    // ca_chain installed
 *	      char                    **alpn;       // NULL-terminated, or NULL
 *	      xtc_tls_verify_mode_t     verify;     // resolved; never DEFAULT
 *	  };
 *
 *	  struct xtc_tls {
 *	      xtc_tls_ctx_t       *ctx;
 *	      int                  fd;
 *	      mbedtls_ssl_context  ssl;
 *	      int                  wants_read;
 *	      int                  wants_write;
 *	  };
 *
 *	ALPN: xtc_tls_opts.alpn_protos is the OpenSSL wire form
 *	("\x02h2\x08http/1.1").  mbedTLS instead wants a NULL-terminated
 *	array of NUL-terminated C strings.  ctx_create decodes the wire
 *	form into that array once; the array is freed in ctx_destroy.
 *
 *	s_async note: ctr_drbg seeding in ctx_create draws from the
 *	entropy source once per context.  It is annotated XTC_BLOCKING_OK
 *	because it runs only at context-setup time, never on a
 *	per-connection hot path.  All per-connection paths (handshake,
 *	read, write, shutdown) use non-blocking transport callbacks and
 *	never block the event loop.
 */

#include "xtc_int.h"
#include "xtc_tls.h"

#if defined(XTC_TLS_BACKEND_MBEDTLS)

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>   /* send MSG_NOSIGNAL / SO_NOSIGPIPE */

#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/pk.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#if defined(MBEDTLS_SSL_TICKET_C)
#include <mbedtls/ssl_ticket.h>   /* session resumption (2.5) */
#endif

#define XTC_TLS_SESS_TAG "xtm1"   /* marks this backend's saved sessions */
#include "tls_common.h"

/* -------------------------------------------------------------------------
 * Internal struct definitions.
 * ----------------------------------------------------------------------- */

struct xtc_tls_ctx {
	xtc_tls_role_t            role;
	mbedtls_ssl_config        conf;
	mbedtls_x509_crt          cert;
	mbedtls_pk_context        pkey;
	mbedtls_x509_crt          ca;
	mbedtls_ctr_drbg_context  drbg;
	mbedtls_entropy_context   entropy;
	int                       have_cert;
	int                       have_ca;
	char                    **alpn;
	xtc_tls_verify_mode_t     verify;   /* resolved; never DEFAULT */
	unsigned char             trust[XTC_TLS_ID_LEN]; /* see tls_common.h */
#if defined(MBEDTLS_SSL_TICKET_C)
	/* Session resumption (2.5).  The ticket context holds the key the
	 * server encrypts tickets with; mbedtls_ssl_conf_session_tickets_cb
	 * points the config at it, so it must live as long as the ctx. */
	mbedtls_ssl_ticket_context ticket;
	int                       have_ticket;   /* ticket ctx set up */
	uint32_t                  ticket_life;   /* seconds, for a rotation */
#endif
};


struct xtc_tls {
	xtc_tls_ctx_t       *ctx;
	int                  fd;
	mbedtls_ssl_context  ssl;
	struct xtc_tls_offer offer;   /* a CLIENT's saved session */
	int                  wants_read;
	int                  wants_write;
};

/* -------------------------------------------------------------------------
 * Transport BIO callbacks.
 *
 * mbedTLS calls these for all wire I/O.  We implement them against the
 * caller's non-blocking fd.  On EAGAIN/EWOULDBLOCK we return the
 * matching WANT code so mbedtls_ssl_* propagate it back to us.
 * ----------------------------------------------------------------------- */

static int
bio_send(void *p, const unsigned char *buf, size_t len)
{
	struct xtc_tls *t = (struct xtc_tls *)p;
	ssize_t         n;

	/* send(MSG_NOSIGNAL), not write(2): a write to a peer that has gone
	 * must be an error, not a SIGPIPE that kills the host process
	 * (reproduced: exit 141 with write).  SO_NOSIGPIPE covers macOS,
	 * set in xtc_tls_create. */
#if defined(MSG_NOSIGNAL)
	n = send(t->fd, buf, len, MSG_NOSIGNAL);
#else
	n = send(t->fd, buf, len, 0);
#endif
	if (n >= 0)
		return (int)n;
	if (errno == EAGAIN || errno == EWOULDBLOCK)
		return MBEDTLS_ERR_SSL_WANT_WRITE;
	if (errno == EINTR)
		return MBEDTLS_ERR_SSL_WANT_WRITE;
	return MBEDTLS_ERR_NET_SEND_FAILED;
}

static int
bio_recv(void *p, unsigned char *buf, size_t len)
{
	struct xtc_tls *t = (struct xtc_tls *)p;
	ssize_t         n;

	n = read(t->fd, buf, len);
	if (n > 0)
		return (int)n;
	if (n == 0)
		return 0;   /* EOF: mbedTLS treats 0 from recv as conn close */
	if (errno == EAGAIN || errno == EWOULDBLOCK)
		return MBEDTLS_ERR_SSL_WANT_READ;
	if (errno == EINTR)
		return MBEDTLS_ERR_SSL_WANT_READ;
	return MBEDTLS_ERR_NET_RECV_FAILED;
}

/* -------------------------------------------------------------------------
 * Map a non-WANT mbedTLS return into XTC_E_AGAIN (with direction set) or
 * a hard error.  Returns XTC_OK only if rc indicates no error condition;
 * callers handle rc >= 0 themselves before calling this.
 * ----------------------------------------------------------------------- */

static int
map_want(struct xtc_tls *t, int rc)
{
	switch (rc) {
	case MBEDTLS_ERR_SSL_WANT_READ:
		t->wants_read = 1;
		return XTC_E_AGAIN;
	case MBEDTLS_ERR_SSL_WANT_WRITE:
		t->wants_write = 1;
		return XTC_E_AGAIN;
	case MBEDTLS_ERR_SSL_CONN_EOF:
	case MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY:   /* where data was due */
	case MBEDTLS_ERR_NET_RECV_FAILED:
	case MBEDTLS_ERR_NET_SEND_FAILED:
	case MBEDTLS_ERR_NET_CONN_RESET:
		return XTC_E_IO;          /* peer or transport went away */
	default:
		return XTC_E_INTERNAL;
	}
}

/* -------------------------------------------------------------------------
 * ALPN wire-form -> NULL-terminated C-string array.
 *
 * Input is the OpenSSL wire encoding: a sequence of (len byte, len
 * bytes of protocol name).  We allocate an array of (count + 1)
 * char* and a NUL-terminated copy of each name.  Returns XTC_OK and
 * sets *out (which must be freed with alpn_free), or an error.
 * ----------------------------------------------------------------------- */

static int
alpn_decode(const char *wire, char ***out)
{
	const unsigned char *p   = (const unsigned char *)wire;
	size_t               off = 0;
	size_t               count = 0;
	char               **arr;
	int                  rc;
	size_t               i;

	*out = NULL;
	if (!xtc_tls_alpn_wire_ok(wire))
		return XTC_E_INVAL;

	/* First pass: count protocols. */
	while (wire[off] != '\0') {
		size_t l = (unsigned char)wire[off];
		if (l == 0)
			return XTC_E_INVAL;
		off += 1 + l;
		count++;
	}
	if (count == 0)
		return XTC_OK;   /* nothing to do */

	if ((rc = __os_calloc(count + 1, sizeof(char *),
	                      (void **)&arr)) != XTC_OK)
		return rc;

	off = 0;
	for (i = 0; i < count; i++) {
		size_t l = (unsigned char)p[off];
		char  *name;
		/* l is a single byte, so l + 1 cannot overflow SIZE_MAX. */
		if ((rc = __os_malloc(l + 1, (void **)&name)) != XTC_OK) {
			size_t j;
			for (j = 0; j < i; j++)
				__os_free(arr[j]);
			__os_free(arr);
			return rc;
		}
		memcpy(name, p + off + 1, l);
		name[l] = '\0';
		arr[i] = name;
		off += 1 + l;
	}
	arr[count] = NULL;
	*out = arr;
	return XTC_OK;
}

static void
alpn_free(char **arr)
{
	size_t i;
	if (arr == NULL)
		return;
	for (i = 0; arr[i] != NULL; i++)
		__os_free(arr[i]);
	__os_free(arr);
}

/* -------------------------------------------------------------------------
 * Version mapping.  XTC_TLS_VER_12 / _13 share the wire values mbedTLS
 * uses (0x0303 / 0x0304); the switch makes intent explicit and rejects
 * unknown versions.
 * ----------------------------------------------------------------------- */

static int
xtc_ver_to_mbedtls(int v, mbedtls_ssl_protocol_version *out)
{
	switch (v) {
	case XTC_TLS_VER_12:
		*out = MBEDTLS_SSL_VERSION_TLS1_2;
		return XTC_OK;
	case XTC_TLS_VER_13:
		*out = MBEDTLS_SSL_VERSION_TLS1_3;
		return XTC_OK;
	default:
		return XTC_E_INVAL;
	}
}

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
 * mbedTLS has tickets through mbedtls_ssl_ticket, a context that owns
 * the key and the write/parse callbacks the config points at.  Its
 * server session CACHE (mbedtls_ssl_cache) is a separate module with an
 * entry limit, but mbedTLS in a libxtc build is the one backend with no
 * platform trust store and the smallest footprint, and wiring a second
 * optional module for the TLS 1.2 half of resumption is more surface
 * than the ask needs: xtc_tls_ctx_create refuses opts.session_cache_size.
 * ----------------------------------------------------------------------- */
static int
mbed_apply_resumption(struct xtc_tls_ctx *c, const xtc_tls_opts_t *opts)
{
	int64_t life;

	if (opts == NULL || opts->session_tickets == 0)
		return XTC_OK;                 /* the default: off */
	life = opts->session_tickets;
	if (life < 0 || life > 0xFFFFFFFFLL)
		return XTC_E_INVAL;
#if !defined(MBEDTLS_SSL_TICKET_C)
	return XTC_E_NOSYS;   /* this mbedTLS build has no ticket module */
#else
	if (c->role == XTC_TLS_CLIENT) {
		/* A client only has to ask for tickets and keep what comes;
		 * the session itself travels through xtc_tls_session_get. */
		mbedtls_ssl_conf_session_tickets(&c->conf,
		    MBEDTLS_SSL_SESSION_TICKETS_ENABLED);
		return XTC_OK;
	}
	mbedtls_ssl_ticket_init(&c->ticket);
	/* AES-256-GCM: the strongest AEAD mbedtls_ssl_ticket_setup suggests,
	 * and at least as strong as any ciphersuite the handshake can pick,
	 * which is the requirement on a ticket key. */
	if (mbedtls_ssl_ticket_setup(&c->ticket, mbedtls_ctr_drbg_random,
	    &c->drbg, MBEDTLS_CIPHER_AES_256_GCM, (uint32_t)life) != 0) {
		mbedtls_ssl_ticket_free(&c->ticket);
		return XTC_E_INTERNAL;
	}
	c->have_ticket = 1;
	c->ticket_life = (uint32_t)life;
	mbedtls_ssl_conf_session_tickets_cb(&c->conf, mbedtls_ssl_ticket_write,
	    mbedtls_ssl_ticket_parse, &c->ticket);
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
	struct xtc_tls_ctx *c;
	int                 rc;
	int                 endpoint, vmin, vmax;

	if (out == NULL)
		return XTC_E_INVAL;
	*out = NULL;
	/* mbedTLS always uses the server's cipher order at TLS 1.2, and the
	 * client's at 1.3. */
	if ((rc = __xtc_tls_opts_in(&opts, &opts_full)) != XTC_OK ||
	    (rc = xtc_tls_version_window(opts, &vmin, &vmax)) != XTC_OK ||
	    (rc = xtc_tls_opts_nosys(opts, XTC_TLS_NO_CIPHER_LIST |
	    XTC_TLS_NO_CIPHERSUITES | XTC_TLS_NO_GROUPS | XTC_TLS_NO_CRL |
	    (vmax == XTC_TLS_VER_12 ? 0 : XTC_TLS_NO_SERVER_ORDER) |
	    XTC_TLS_NO_PASSPHRASE | XTC_TLS_NO_SESSION_CACHE)) != XTC_OK)
		return rc;

	if ((rc = __os_calloc(1, sizeof(*c), (void **)&c)) != XTC_OK)
		return rc;

	c->role   = role;
	c->verify = resolve_verify(role, opts);
	xtc_tls_trust_id(c->trust, c->verify, opts);
	mbedtls_ssl_config_init(&c->conf);
	mbedtls_x509_crt_init(&c->cert);
	mbedtls_pk_init(&c->pkey);
	mbedtls_x509_crt_init(&c->ca);
	mbedtls_ctr_drbg_init(&c->drbg);
	mbedtls_entropy_init(&c->entropy);

	/*
	 * Seed the deterministic RBG from the entropy source.  This is
	 * the one setup-time operation that may touch the OS RNG; it is
	 * XTC_BLOCKING_OK because it happens only at context creation.
	 */
	rc = mbedtls_ctr_drbg_seed(&c->drbg, mbedtls_entropy_func, /* XTC_BLOCKING_OK */
	                           &c->entropy,
	                           (const unsigned char *)"xtc_tls", 7);
	if (rc != 0) {
		rc = XTC_E_INTERNAL;
		goto fail;
	}

	endpoint = (role == XTC_TLS_SERVER)
	    ? MBEDTLS_SSL_IS_SERVER
	    : MBEDTLS_SSL_IS_CLIENT;

	if (mbedtls_ssl_config_defaults(&c->conf, endpoint,
	                                MBEDTLS_SSL_TRANSPORT_STREAM,
	                                MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
		rc = XTC_E_INTERNAL;
		goto fail;
	}

	mbedtls_ssl_conf_rng(&c->conf, mbedtls_ctr_drbg_random, &c->drbg);

	/*
	 * mbedTLS has no platform trust store, so a verifying CLIENT must
	 * name its anchors in ca_file.  Without one it could only verify
	 * against nothing -- refuse at creation rather than fail every
	 * handshake (or, as before 1.50, silently verify nothing).
	 */
	if (role == XTC_TLS_CLIENT && c->verify != XTC_TLS_VERIFY_NONE &&
	    (opts == NULL || opts->ca_file == NULL)) {
		rc = XTC_E_INVAL;
		goto fail;
	}

	if (opts == NULL) {
		/* Only a SERVER reaches here (resolved NONE). */
		mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_NONE);
		goto done;
	}

	/* ---- Certificate chain ---- */
	if (opts->cert_file != NULL) {
		if (mbedtls_x509_crt_parse_file(&c->cert,
		                                opts->cert_file) != 0) {
			rc = XTC_E_INVAL;
			goto fail;
		}
		c->have_cert = 1;
	}

	/* ---- Private key ---- */
	if (opts->key_file != NULL) {
		if (mbedtls_pk_parse_keyfile(&c->pkey, opts->key_file, NULL,
		                             mbedtls_ctr_drbg_random,
		                             &c->drbg) != 0) {
			rc = XTC_E_INVAL;
			goto fail;
		}
		if (mbedtls_ssl_conf_own_cert(&c->conf, &c->cert,
		                              &c->pkey) != 0) {
			rc = XTC_E_INVAL;
			goto fail;
		}
	}

	/* ---- Minimum / maximum TLS version ---- */
	if (opts->min_version != 0) {
		mbedtls_ssl_protocol_version v;
		if (xtc_ver_to_mbedtls(opts->min_version, &v) != XTC_OK) {
			rc = XTC_E_INVAL;
			goto fail;
		}
		mbedtls_ssl_conf_min_tls_version(&c->conf, v);
	}
	if (opts->max_version != 0) {
		mbedtls_ssl_protocol_version v;
		if (xtc_ver_to_mbedtls(opts->max_version, &v) != XTC_OK) {
			rc = XTC_E_INVAL;
			goto fail;
		}
		mbedtls_ssl_conf_max_tls_version(&c->conf, v);
	}

	/* ---- CA bundle + peer verification ---- */
	if (opts->ca_file != NULL) {
		if (mbedtls_x509_crt_parse_file(&c->ca,
		                                opts->ca_file) != 0) {
			rc = XTC_E_INVAL;
			goto fail;
		}
		mbedtls_ssl_conf_ca_chain(&c->conf, &c->ca, NULL);
		c->have_ca = 1;
	}

	/*
	 * Peer verification (see resolve_verify).  A CLIENT treats REQUEST
	 * as REQUIRE (the server always presents a certificate).  A SERVER
	 * in REQUEST mode uses VERIFY_OPTIONAL, which requests the client
	 * certificate but completes the handshake whatever the verify
	 * result; xtc_tls_handshake then rejects a certificate that was
	 * PRESENTED but did not verify, so REQUEST means what it means on
	 * OpenSSL: ask, accept none, reject an invalid one.
	 */
	mbedtls_ssl_conf_authmode(&c->conf,
	    c->verify == XTC_TLS_VERIFY_NONE ? MBEDTLS_SSL_VERIFY_NONE :
	    (role == XTC_TLS_SERVER && c->verify == XTC_TLS_VERIFY_REQUEST)
	        ? MBEDTLS_SSL_VERIFY_OPTIONAL : MBEDTLS_SSL_VERIFY_REQUIRED);

	/* ---- ALPN protocol list ---- */
	if (opts->alpn_protos != NULL && opts->alpn_protos[0] != '\0') {
		if ((rc = alpn_decode(opts->alpn_protos, &c->alpn)) != XTC_OK)
			goto fail;
		if (c->alpn != NULL &&
		    mbedtls_ssl_conf_alpn_protocols(&c->conf,
		        (const char **)c->alpn) != 0) {
			rc = XTC_E_INVAL;
			goto fail;
		}
	}

done:
	/* Session resumption (2.5, report 29.5).  Off unless asked; after
	 * `done:` so a NULL opts lands here too. */
	xtc_tls_trust_settle(c->trust, c->verify, opts);
	if ((rc = mbed_apply_resumption(c, opts)) != XTC_OK)
		goto fail;
	*out = c;
	return XTC_OK;

fail:
#if defined(MBEDTLS_SSL_TICKET_C)
	if (c->have_ticket)
		mbedtls_ssl_ticket_free(&c->ticket);
#endif
	mbedtls_entropy_free(&c->entropy);
	mbedtls_ctr_drbg_free(&c->drbg);
	mbedtls_x509_crt_free(&c->ca);
	mbedtls_pk_free(&c->pkey);
	mbedtls_x509_crt_free(&c->cert);
	mbedtls_ssl_config_free(&c->conf);
	alpn_free(c->alpn);
	__os_free(c);
	return rc;
}

void
xtc_tls_ctx_destroy(xtc_tls_ctx_t *ctx)
{
	if (ctx == NULL)
		return;
	alpn_free(ctx->alpn);
#if defined(MBEDTLS_SSL_TICKET_C)
	if (ctx->have_ticket)
		mbedtls_ssl_ticket_free(&ctx->ticket);
#endif
	mbedtls_entropy_free(&ctx->entropy);
	mbedtls_ctr_drbg_free(&ctx->drbg);
	mbedtls_x509_crt_free(&ctx->ca);
	mbedtls_pk_free(&ctx->pkey);
	mbedtls_x509_crt_free(&ctx->cert);
	mbedtls_ssl_config_free(&ctx->conf);
	__os_free(ctx);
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
#if !defined(MBEDTLS_SSL_TICKET_C)
	return XTC_E_NOSYS;
#else
	if (!ctx->have_ticket)
		return XTC_E_INVAL;   /* opts.session_tickets was 0 */
	/*
	 * mbedtls_ssl_ticket_rotate takes ONE key (a name and the key
	 * bytes), with no previous-key slot: it keeps the key it is
	 * replacing internally for the remainder of its lifetime, which is
	 * mbedTLS's own grace period rather than one the caller names.  So
	 * only the single-key form is honoured; the two-key form would
	 * promise a caller-controlled previous key this backend cannot give.
	 */
	if (len != XTC_TLS_TICKET_KEY_LEN)
		return XTC_E_NOSYS;
	{
		unsigned char seal[XTC_TLS_SEAL_LEN];
		int bad;
		/*
		 * mbedTLS's key NAME is its own size, and
		 * mbedtls_ssl_ticket_rotate's documented contract is that
		 * nlength must MATCH sizeof(ctx->name) --
		 * MBEDTLS_SSL_TICKET_KEY_NAME_BYTES, which is 4 on mbedTLS
		 * 3.6, not this API's 16.  Passing 16 made the rotation fail,
		 * so two contexts given one shared key did not resume each
		 * other (caught in testing).  Take the first
		 * MBEDTLS_SSL_TICKET_KEY_NAME_BYTES of the unit's 16-byte
		 * name.
		 *
		 * The 32-byte AES-256-GCM key comes from the whole unit and
		 * the context's trust id.  mbedTLS resumes a TLS 1.2 ticket
		 * without checking for a client certificate again, so a
		 * ticket from a context that checks less must not open here.
		 * Two processes with the same unit and the same settings
		 * derive the same key, which is what the shared-key case
		 * needs.
		 */
		xtc_tls_seal_key(ctx->trust, keys, seal);
		bad = mbedtls_ssl_ticket_rotate(&ctx->ticket, keys,
		    MBEDTLS_SSL_TICKET_KEY_NAME_BYTES, seal, 32,
		    ctx->ticket_life) != 0;
		xtc_tls_wipe(seal, sizeof seal);
		if (bad)
			return XTC_E_INTERNAL;
	}
	return XTC_OK;
#endif
}

int
xtc_tls_session_reused(const xtc_tls_t *tls)
{
	if (tls == NULL)
		return 0;
	/*
	 * mbedTLS exposes no "was this resumed" predicate.  The honest
	 * answer is "cannot tell", and 0 is what the header documents for a
	 * backend that cannot report it; the alternative, guessing from the
	 * handshake's shape, would be worse than saying nothing.
	 */
	return 0;
}

int
xtc_tls_session_get(const xtc_tls_t *tls, void *buf, size_t buflen,
    size_t *out_len)
{
	mbedtls_ssl_session sess;
	size_t need = 0;
	int rc;

	if (tls == NULL || buf == NULL || out_len == NULL)
		return XTC_E_INVAL;
	*out_len = 0;
	if (tls->ctx == NULL)
		return XTC_E_INVAL;
	if (tls->ctx->role != XTC_TLS_CLIENT)
		return XTC_E_NOTFOUND;
	mbedtls_ssl_session_init(&sess);
	if (mbedtls_ssl_get_session(&tls->ssl, &sess) != 0) {
		mbedtls_ssl_session_free(&sess);
		return XTC_E_NOTFOUND;
	}
	/* A NULL buffer asks for the size; mbedTLS reports it through
	 * BUFFER_TOO_SMALL with *need set. */
	if (buflen < XTC_TLS_SESS_TAG_LEN)
		rc = mbedtls_ssl_session_save(&sess, NULL, 0, &need);
	else
		rc = mbedtls_ssl_session_save(&sess,
		    (unsigned char *)buf + XTC_TLS_SESS_TAG_LEN,
		    buflen - XTC_TLS_SESS_TAG_LEN, &need);
	*out_len = XTC_TLS_SESS_TAG_LEN + need;
	mbedtls_ssl_session_free(&sess);
	if (rc == MBEDTLS_ERR_SSL_BUFFER_TOO_SMALL)
		return XTC_E_RANGE;
	if (rc != 0) {
		*out_len = 0;
		return XTC_E_NOTFOUND;
	}
	xtc_tls_offer_tag(&tls->offer, tls->ctx->trust, buf, *out_len);
	return XTC_OK;
}

int
xtc_tls_session_set(xtc_tls_t *tls, const void *session, size_t len)
{
	if (tls == NULL || session == NULL || len == 0)
		return XTC_E_INVAL;
	if (tls->ctx == NULL || tls->ctx->role != XTC_TLS_CLIENT)
		return XTC_E_INVAL;
	return xtc_tls_offer_set(&tls->offer, session, len);
}

/* Start the handshake with the saved session, if this connection may use
 * it (see struct xtc_tls_offer). */
static void
offer_session(struct xtc_tls *tls)
{
	mbedtls_ssl_session sess;
	const unsigned char *p;
	size_t len = 0;

	p = xtc_tls_offer_take(&tls->offer, tls->ctx->trust, &len);
	if (p != NULL) {
		/* mbedtls_ssl_set_session copies what it needs, so the local
		 * session is ours to free either way. */
		mbedtls_ssl_session_init(&sess);
		if (mbedtls_ssl_session_load(&sess, p, len) == 0)
			(void)mbedtls_ssl_set_session(&tls->ssl, &sess);
		mbedtls_ssl_session_free(&sess);
	}
	xtc_tls_offer_drop(&tls->offer);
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
	mbedtls_ssl_init(&t->ssl);

	if (mbedtls_ssl_setup(&t->ssl, &ctx->conf) != 0) {
		mbedtls_ssl_free(&t->ssl);
		__os_free(t);
		return XTC_E_INTERNAL;
	}

	/* Transport BIO: non-blocking send/recv against t->fd. */
	mbedtls_ssl_set_bio(&t->ssl, t, bio_send, bio_recv, NULL);
#if !defined(MSG_NOSIGNAL) && defined(SO_NOSIGPIPE)
	{
		int one = 1;   /* macOS: no MSG_NOSIGNAL; see bio_send */
		(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	}
#endif

	/*
	 * Verify the certificate chain but not the peer name until the
	 * caller names the peer with xtc_tls_set_hostname.  mbedTLS
	 * matches the server certificate's CN/SAN against the hostname set
	 * here; NULL disables that name check while leaving chain
	 * verification (VERIFY_REQUIRED) in force, matching the OpenSSL
	 * backend.  Must be called (even with NULL) on a client, or the
	 * handshake fails the verify step.
	 */
	if (ctx->role == XTC_TLS_CLIENT)
		(void)mbedtls_ssl_set_hostname(&t->ssl, NULL);

	if ((rc = __xtc_tls_fd_bind(fd, t)) != XTC_OK) {
		xtc_tls_destroy(t);
		return rc;
	}
	*out = t;
	return XTC_OK;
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
 * Client SNI + RFC 6125 name check.  mbedtls_ssl_set_hostname does
 * both: it sends the name as SNI and makes the chain verify match it
 * against the server certificate's SAN / CN.  NULL (the default set in
 * xtc_tls_create) means "chain only, no name check".  Like OpenSSL, the
 * name is only enforced when the context verifies peers.
 */
int
xtc_tls_set_hostname(xtc_tls_t *tls, const char *name)
{
	int rc;

	if (tls == NULL)
		return XTC_E_INVAL;
	if (tls->ctx->role != XTC_TLS_CLIENT)
		return XTC_OK;   /* no-op on the server side */
	if (tls->offer.started)
		return XTC_E_INVAL;   /* must precede xtc_tls_handshake */
	if (name != NULL && name[0] == '\0')
		name = NULL;
	rc = mbedtls_ssl_set_hostname(&tls->ssl, name);
	if (rc == 0) {
		xtc_tls_offer_name(&tls->offer, name);
		return XTC_OK;
	}
	return (rc == MBEDTLS_ERR_SSL_ALLOC_FAILED) ? XTC_E_NOMEM
	                                            : XTC_E_INVAL;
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
	mbedtls_ssl_free(&tls->ssl);
	xtc_tls_offer_drop(&tls->offer);
	__os_free(tls);
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_handshake __P((xtc_tls_t *));
 * ----------------------------------------------------------------------- */

int
xtc_tls_handshake(xtc_tls_t *tls)
{
	int rc;

	if (tls == NULL)
		return XTC_E_INVAL;

	xtc_tls_clear_wants(tls);

	if (!tls->offer.started)
		offer_session(tls);
	rc = mbedtls_ssl_handshake(&tls->ssl);
	if (rc == 0) {
		/* REQUEST server (VERIFY_OPTIONAL): no certificate is fine,
		 * a presented-but-invalid one is not. */
		if (tls->ctx->role == XTC_TLS_SERVER &&
		    tls->ctx->verify == XTC_TLS_VERIFY_REQUEST) {
			uint32_t vr = mbedtls_ssl_get_verify_result(&tls->ssl);
			if (vr != 0 && (vr & MBEDTLS_X509_BADCERT_MISSING) == 0)
				return XTC_E_INTERNAL;
		}
		return XTC_OK;
	}

	return map_want(tls, rc);
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_read  __P((xtc_tls_t *, void *, size_t, size_t *));
 * PUBLIC: int  xtc_tls_write __P((xtc_tls_t *, const void *, size_t, size_t *));
 * ----------------------------------------------------------------------- */

int
xtc_tls_read(xtc_tls_t *tls, void *buf, size_t buflen, size_t *out_n)
{
	int rc;

	if (tls == NULL || buf == NULL || out_n == NULL)
		return XTC_E_INVAL;

	*out_n           = 0;
	/* mbedtls_ssl_read would run an unfinished handshake itself, without
	 * the check of a client's certificate that follows one.  A finished
	 * one costs this call nothing but that check. */
	if ((rc = xtc_tls_handshake(tls)) != XTC_OK)
		return rc;
	rc = mbedtls_ssl_read(&tls->ssl, (unsigned char *)buf, buflen);
	if (rc == 0 && buflen > 0)
		return XTC_E_IO;   /* transport EOF without close_notify */
	if (rc >= 0) {
		*out_n = (size_t)rc;
		return XTC_OK;
	}
	if (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
		/* Clean peer close: treat as EOF (0 bytes). */
		*out_n = 0;
		return XTC_OK;
	}
	return map_want(tls, rc);
}

int
xtc_tls_write(xtc_tls_t *tls, const void *buf, size_t buflen, size_t *out_n)
{
	int rc;

	if (tls == NULL || buf == NULL || out_n == NULL)
		return XTC_E_INVAL;

	*out_n           = 0;
	if ((rc = xtc_tls_handshake(tls)) != XTC_OK)   /* as in xtc_tls_read */
		return rc;
	rc = mbedtls_ssl_write(&tls->ssl, (const unsigned char *)buf, buflen);
	if (rc >= 0) {
		*out_n = (size_t)rc;
		return XTC_OK;
	}
	return map_want(tls, rc);
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_wants_read  __P((const xtc_tls_t *));
 * PUBLIC: int  xtc_tls_wants_write __P((const xtc_tls_t *));
 * ----------------------------------------------------------------------- */

XTC_TLS_DEFINE_WANTS_ACCESSORS

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_shutdown __P((xtc_tls_t *));
 *
 * mbedtls_ssl_close_notify sends the close_notify alert.  It returns 0
 * on success, or a WANT code if the alert could not be flushed yet.
 * ----------------------------------------------------------------------- */

int
xtc_tls_shutdown(xtc_tls_t *tls)
{
	int rc;

	if (tls == NULL)
		return XTC_E_INVAL;

	xtc_tls_clear_wants(tls);

	rc = mbedtls_ssl_close_notify(&tls->ssl);
	if (rc == 0)
		return XTC_OK;

	return map_want(tls, rc);
}

XTC_TLS_DEFINE_INTROSPECT_STUBS   /* introspection not yet ported to mbedTLS */
XTC_TLS_DEFINE_KTLS_STUBS         /* kernel TLS: OpenSSL backend only */

#endif /* XTC_TLS_BACKEND_MBEDTLS */
