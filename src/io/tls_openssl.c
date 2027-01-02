/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * src/io/tls_openssl.c
 *	OpenSSL TLS backend for xtc_tls.
 *
 *	This file is always compiled into libxtc.a.  When configure
 *	sets XTC_TLS_BACKEND_OPENSSL=1 the full implementation is
 *	compiled.  When TLS is disabled (--with-tls=none) the #else
 *	branch provides minimal NOSYS stubs so the public symbols remain
 *	present and test_tls_basic links unconditionally.
 *
 *	Internal struct layout (private to this file, OpenSSL branch only):
 *
 *	  struct xtc_tls_ctx {
 *	      xtc_tls_role_t   role;
 *	      SSL_CTX         *ssl_ctx;
 *	      unsigned char   *alpn_protos;     // wire-form copy; NULL if unset
 *	      unsigned int     alpn_protos_len; // byte count
 *	  };
 *
 *	  struct xtc_tls {
 *	      xtc_tls_ctx_t  *ctx;
 *	      int             fd;
 *	      SSL            *ssl;
 *	      int             wants_read;
 *	      int             wants_write;
 *	  };
 *
 *	s_async note: the pthread_once call in xtc_tls_ctx_create is
 *	annotated XTC_BLOCKING_OK because OPENSSL_init_ssl is a one-shot
 *	startup initialiser that is amortised to zero cost after the first
 *	call.  All per-connection paths (handshake, read, write, shutdown)
 *	use non-blocking OpenSSL calls and must never block the event loop.
 */

#include "xtc_int.h"
#include "xtc_tls.h"
#include "preempt_int.h"   /* __xtc_unsafe_*: kTLS SIGPIPE bracket */

#if defined(XTC_TLS_BACKEND_OPENSSL)

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <limits.h>
#include <sys/types.h>
#include <sys/socket.h>   /* send/recv MSG_NOSIGNAL in the fd BIO */
#include <netinet/in.h>   /* struct in_addr, in6_addr: FreeBSD needs it */
#include <arpa/inet.h>    /* inet_pton: is a peer name an address literal */
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/tls1.h>
#include <openssl/rand.h>     /* ticket IVs (session resumption, 2.5) */
/*
 * The ticket-key callback uses SSL_CTX_set_tlsext_ticket_key_evp_cb and
 * does the ticket crypto through the OpenSSL 3 provider API: an
 * EVP_MAC_CTX parameterised with OSSL_MAC_PARAM_* from <core_names.h>
 * and <params.h>.  Neither header, nor the EVP_MAC_CTX_set_params they
 * feed, exists outside OpenSSL 3 proper: LibreSSL ships neither (it
 * defines LIBRESSL_VERSION_NUMBER and not OPENSSL_IS_BORINGSSL, so a
 * "not BoringSSL" guard let it through and stopped the compile at the
 * first include), and BoringSSL has no evp_cb at all.  Gate the whole
 * two-key path on the API being present; a backend without it takes the
 * XTC_E_NOSYS xtc_tls_ctx_set_ticket_keys returns for BoringSSL.
 */
#if OPENSSL_VERSION_NUMBER >= 0x30000000L && \
    !defined(LIBRESSL_VERSION_NUMBER) && !defined(OPENSSL_IS_BORINGSSL)
#define XTC_TLS_HAVE_TICKET_KEY_EVP_CB 1
#include <openssl/core_names.h>  /* OSSL_MAC_PARAM_* for the ticket MAC */
#include <openssl/params.h>
#endif

/* Kernel TLS: OpenSSL built with it (Linux, FreeBSD).  Everything kTLS
 * -- including the SIGPIPE bracket, which needs sigtimedwait (absent on
 * macOS, whose OpenSSL has no kTLS) -- compiles only under this. */
#if defined(SSL_OP_ENABLE_KTLS) && !defined(OPENSSL_NO_KTLS) && \
    !defined(_WIN32)
#define XTC_OSSL_KTLS 1
#include <signal.h>       /* kTLS mode: SIGPIPE bracket */
#include <time.h>
#include <unistd.h>       /* kTLS mode: write(2) of plaintext */
#else
#define XTC_OSSL_KTLS 0
#endif

/* -------------------------------------------------------------------------
 * Portable read/write shim.
 *
 * OpenSSL 1.1.1+ and recent LibreSSL provide SSL_read_ex / SSL_write_ex,
 * which report the byte count through a size_t out-parameter and return
 * 1 on success.  BoringSSL (OPENSSL_IS_BORINGSSL) omits the _ex forms,
 * so there we wrap the classic SSL_read / SSL_write (int-returning,
 * positive == bytes transferred) behind the same 1-on-success, size_t
 * out-parameter contract.  Callers below are flavor-agnostic.
 * ----------------------------------------------------------------------- */
#if defined(OPENSSL_IS_BORINGSSL)
static int
xtc_ssl_read_ex(SSL *ssl, void *buf, size_t len, size_t *readbytes)
{
	int n;
	if (len > INT_MAX)
		len = INT_MAX;
	n = SSL_read(ssl, buf, (int)len);
	if (n > 0) { *readbytes = (size_t)n; return 1; }
	return n;   /* <= 0: caller resolves via SSL_get_error */
}
static int
xtc_ssl_write_ex(SSL *ssl, const void *buf, size_t len, size_t *written)
{
	int n;
	if (len > INT_MAX)
		len = INT_MAX;
	n = SSL_write(ssl, buf, (int)len);
	if (n > 0) { *written = (size_t)n; return 1; }
	return n;
}
#else
#define xtc_ssl_read_ex  SSL_read_ex
#define xtc_ssl_write_ex SSL_write_ex
#endif

#define XTC_TLS_SESS_TAG "xto1"   /* marks this backend's saved sessions */
#include "tls_common.h"

/* -------------------------------------------------------------------------
 * Internal struct definitions.
 * ----------------------------------------------------------------------- */

struct xtc_tls_ctx {
	xtc_tls_role_t   role;
	SSL_CTX         *ssl_ctx;
	unsigned char   *alpn_protos;      /* wire-form copy; NULL if unset */
	unsigned int     alpn_protos_len;  /* byte count of alpn_protos */
	xtc_tls_passphrase_fn passphrase_cb;   /* NULL if unset */
	void            *passphrase_userdata;
	xtc_tls_sni_fn sni_cb;           /* NULL if unset (SERVER only) */
	void            *sni_userdata;
	/*
	 * Session resumption (2.5).  tickets_on records that the caller
	 * opted in, so xtc_tls_ctx_set_ticket_keys can refuse a key on a
	 * context that does not issue tickets.  The keys and their count are
	 * what ticket_key_cb encrypts and decrypts with: slot 0 is current,
	 * slot 1 (when n_keys is 2) is accepted for decrypt only.  ticket_lock
	 * guards both, because a rotation may land while a handshake on
	 * another thread is inside the callback.
	 */
	int              tickets_on;
	unsigned char    ticket_keys[2][XTC_TLS_TICKET_KEY_LEN];
	int              n_keys;
	pthread_mutex_t  ticket_lock;
	unsigned char    trust[XTC_TLS_ID_LEN];   /* see tls_common.h */
};

struct xtc_tls {
	xtc_tls_ctx_t   *ctx;
	int              fd;
	SSL             *ssl;
	int              wants_read;
	int              wants_write;
	/* Custom transport (xtc_tls_create_transport); zeroed for fd mode. */
	xtc_tls_transport_t transport;
	int              have_transport;   /* 1 = transport, 0 = fd */
	int              host_set;         /* xtc_tls_set_hostname armed a name */
	int              host_is_ip;       /* ... and it went to the IP list */
	int              ktls;             /* xtc_tls_enable_ktls: socket BIO */
	int              ktls_sigpipe;     /* ktls on a socket without
	                                    * SO_NOSIGPIPE: bracket the calls */
	struct ktls_sig *sig;              /* the bracket of the OpenSSL call
	                                    * in progress, or NULL */
	int              ssl_wpend;        /* an SSL_write wants a retry */
	struct xtc_tls_offer offer;        /* a CLIENT's saved session */
};

void __xtc_net_ktls_seen(void);   /* io_net.c: arm xtc_net_close's kTLS bracket */
static void ktls_sig_enter(xtc_tls_t *, struct ktls_sig *);
static int  ktls_sig_leave(struct ktls_sig *);

/* -------------------------------------------------------------------------
 * One-time library initialisation.
 *
 * OpenSSL 1.1.0+ performs auto-init via constructors, but we call
 * OPENSSL_init_ssl explicitly once so that error strings are loaded
 * before any connection attempt is made.
 * ----------------------------------------------------------------------- */

static pthread_once_t s_init_once = PTHREAD_ONCE_INIT;

static void
openssl_global_init(void)  /* XTC_BLOCKING_OK: one-shot startup initialiser */
{
	(void)OPENSSL_init_ssl(
	    OPENSSL_INIT_LOAD_SSL_STRINGS | OPENSSL_INIT_LOAD_CRYPTO_STRINGS,
	    NULL);
}

/* -------------------------------------------------------------------------
 * ALPN server-side select callback.
 *
 * Registered via SSL_CTX_set_alpn_select_cb when alpn_protos is set.
 * Picks the first protocol in the *server's* ordered list that the
 * client also advertises (server preference).
 * ----------------------------------------------------------------------- */

static int
alpn_select_cb(SSL *ssl,
               const unsigned char **out, unsigned char *outlen,
               const unsigned char *in,  unsigned int   inlen,
               void *arg)
{
	struct xtc_tls_ctx *c = (struct xtc_tls_ctx *)arg;
	(void)ssl;

	if (SSL_select_next_proto((unsigned char **)out, outlen,
	                          c->alpn_protos, c->alpn_protos_len,
	                          in, inlen) == OPENSSL_NPN_NEGOTIATED)
		return SSL_TLSEXT_ERR_OK;

	return SSL_TLSEXT_ERR_NOACK;
}

/* -------------------------------------------------------------------------
 * Passphrase callback shim.
 *
 * OpenSSL's pem_password_cb hands us (buf, size, rwflag, userdata); we
 * route to the caller's xtc_tls_passphrase_fn.  userdata is the ctx,
 * from which we read the caller's cb + userdata (set via
 * SSL_CTX_set_default_passwd_cb_userdata).  With no caller cb we return
 * 0 (empty passphrase) rather than prompting -- a server must not block
 * on a tty.
 * ----------------------------------------------------------------------- */

static int
passphrase_shim(char *buf, int size, int rwflag, void *userdata)
{
	struct xtc_tls_ctx *c = (struct xtc_tls_ctx *)userdata;
	(void)rwflag;
	if (c == NULL || c->passphrase_cb == NULL)
		return 0;
	return c->passphrase_cb(buf, size, c->passphrase_userdata);
}

/* -------------------------------------------------------------------------
 * ClientHello callback shim (SNI context selection).
 *
 * Registered via SSL_CTX_set_client_hello_cb on a SERVER context that
 * has an xtc_tls_sni_cb.  Parses the requested server_name out of the
 * ClientHello's SNI extension, calls the caller's selector, and if it
 * returns a different SERVER xtc_tls_ctx_t, swaps it in for the rest of
 * the handshake with SSL_set_SSL_CTX (which re-selects cert/key/CA/
 * verify from the new context).  Returns SSL_CLIENT_HELLO_SUCCESS to
 * let the handshake proceed.
 *
 * The xtc_tls_t is recovered from SSL app-data (set in the create
 * paths) so the caller's selector receives it.
 * ----------------------------------------------------------------------- */

/* App-data index for the owning xtc_tls_t on each SSL. */
static int s_ssl_appdata_idx = -1;

#if defined(XTC_TLS_HAVE_TICKET_KEY_EVP_CB)
/*
 * App-data index for the owning xtc_tls_ctx on each SSL_CTX, which the
 * ticket-key callback reads.  SSL_CTX_set_app_data is ex_data index
 * ZERO -- the slot an embedder is most likely to claim for itself, and
 * a collision either way leaves one side dereferencing the other's
 * pointer, which a null check cannot catch -- so ask for a private
 * index instead, as the SSL-side pointer above already does.  The SSL
 * and SSL_CTX ex_data namespaces are separate, hence a second index.
 */
static int s_ctx_appdata_idx = -1;
static pthread_once_t s_ctx_appdata_once = PTHREAD_ONCE_INIT;

static void
ctx_appdata_idx_init(void)
{
	s_ctx_appdata_idx = SSL_CTX_get_ex_new_index(0, NULL, NULL, NULL, NULL);
}
#endif

/*
 * The ClientHello context-selection callback uses SSL_CTX_set_client_
 * hello_cb + SSL_client_hello_get0_ext, an OpenSSL 1.1.1+ API that
 * neither BoringSSL nor LibreSSL provides (BoringSSL spells this
 * SSL_CTX_set_select_certificate_cb over a different early-callback
 * struct; LibreSSL 4.2 has no equivalent at all).  Compile the SNI
 * selector only where the API exists; elsewhere
 * xtc_tls_ctx_set_sni_cb returns XTC_E_NOSYS, matching the other
 * backends.
 *
 * NB: LibreSSL was omitted from this guard when the selector landed in
 * 1.34.0 (a25af46f), which left --with-tls=libressl unbuildable from
 * that release through 2.4 -- no CI job builds LibreSSL, so nothing
 * caught it.
 */
#if !defined(OPENSSL_IS_BORINGSSL) && !defined(LIBRESSL_VERSION_NUMBER)
#define XTC_TLS_HAVE_CLIENT_HELLO_CB 1

static pthread_once_t s_appdata_once = PTHREAD_ONCE_INIT;

static void
appdata_idx_init(void)
{
	s_ssl_appdata_idx = SSL_get_ex_new_index(0, NULL, NULL, NULL, NULL);
}

/*
 * Extract the SNI host name from the ClientHello into a NUL-terminated
 * caller buffer.  Returns 1 if a name was found (and copied), 0 if the
 * client sent no SNI, <0 on a malformed extension.  Follows the
 * server_name extension wire format (RFC 6066): a 2-byte server-name-
 * list length, then entries of {1-byte type, 2-byte length, name};
 * type 0 == host_name.
 */
static int
clienthello_sni(SSL *ssl, char *out, size_t outsz)
{
	const unsigned char *ext;
	size_t               extlen;
	size_t               name_len, off;

	if (out == NULL || outsz == 0)
		return -1;
	out[0] = '\0';

	if (SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_server_name,
	                              &ext, &extlen) != 1)
		return 0;   /* no SNI extension */
	if (extlen < 5)
		return -1;

	if (ext[2] != TLSEXT_NAMETYPE_host_name)
		return 0;   /* not a host_name entry */
	name_len = ((size_t)ext[3] << 8) | ext[4];
	if (name_len == 0 || 5 + name_len > extlen)
		return -1;
	if (name_len >= outsz)
		name_len = outsz - 1;   /* truncate defensively */
	for (off = 0; off < name_len; off++)
		out[off] = (char)ext[5 + off];
	out[name_len] = '\0';
	return 1;
}

/*
 * Narrow ssl's version range to what ctx also allows; SSL_set_SSL_CTX
 * leaves it at the listener's.  Never widen it: a listener that takes
 * only TLS 1.3 stays that way when the chosen context sets no minimum.
 * (0, no limit, is below every version.)  Returns 0 on failure.
 */
static int
narrow_versions(SSL *ssl, SSL_CTX *ctx)
{
	long lo = SSL_CTX_get_min_proto_version(ctx);
	long hi = SSL_CTX_get_max_proto_version(ctx);
	long cur = SSL_get_max_proto_version(ssl);

	if (lo > SSL_get_min_proto_version(ssl) &&
	    SSL_set_min_proto_version(ssl, lo) != 1)
		return 0;
	if (hi != 0 && (cur == 0 || hi < cur) &&
	    SSL_set_max_proto_version(ssl, hi) != 1)
		return 0;
	return 1;
}

static int
client_hello_cb(SSL *ssl, int *al, void *arg)
{
	struct xtc_tls_ctx *c = (struct xtc_tls_ctx *)arg;
	struct xtc_tls     *t;
	xtc_tls_ctx_t      *chosen;
	struct ktls_sig    *sig;
	char                name[256];
	int                 have_name;

	if (c == NULL || c->sni_cb == NULL)
		return SSL_CLIENT_HELLO_SUCCESS;

	t = (s_ssl_appdata_idx >= 0)
	    ? (struct xtc_tls *)SSL_get_ex_data(ssl, s_ssl_appdata_idx)
	    : NULL;

	have_name = clienthello_sni(ssl, name, sizeof(name));
	if (have_name < 0)
		return SSL_CLIENT_HELLO_SUCCESS;  /* malformed; let stack handle */

	/* The application's code runs outside the kTLS bracket: inside it a
	 * fault is not contained, and the client chose the name this reads.
	 * What the leave says is dropped, as xtc_tls_handshake drops it. */
	sig = t != NULL ? t->sig : NULL;
	if (sig != NULL)
		(void)ktls_sig_leave(sig);
	chosen = c->sni_cb(t, have_name > 0 ? name : NULL, c->sni_userdata);
	if (sig != NULL)
		ktls_sig_enter(t, sig);
	if (chosen != NULL && chosen != c && chosen->ssl_ctx != NULL) {
		/* Swap the context for the rest of this handshake.  This
		 * re-derives cert/key/chain from the new SSL_CTX; verify
		 * mode does NOT follow SSL_set_SSL_CTX in all OpenSSL
		 * versions, so re-apply it explicitly from the new ctx. */
		int vmode = SSL_CTX_get_verify_mode(chosen->ssl_ctx);
		unsigned char id[XTC_TLS_ID_LEN];

		if (SSL_set_SSL_CTX(ssl, chosen->ssl_ctx) == NULL)
			return SSL_CLIENT_HELLO_SUCCESS;  /* keep current */
		SSL_set_options(ssl, SSL_CTX_get_options(chosen->ssl_ctx));
		SSL_set_verify(ssl, vmode, NULL);
		/* The peer is checked under the settings of both contexts,
		 * since groups stays with the one the connection was made
		 * from.  So a session made here resumes only through two
		 * contexts like these, and not at either one alone. */
		memcpy(id, chosen->trust, sizeof id);
		xtc_tls_id_mix(id, (t != NULL ? t->ctx : c)->trust,
		    XTC_TLS_ID_LEN);
		if (SSL_set_session_id_context(ssl, id, sizeof id) != 1 ||
		    !narrow_versions(ssl, chosen->ssl_ctx)) {
			*al = SSL_AD_INTERNAL_ERROR;
			return SSL_CLIENT_HELLO_ERROR;
		}
	}
	return SSL_CLIENT_HELLO_SUCCESS;
}
#endif /* XTC_TLS_HAVE_CLIENT_HELLO_CB */

/* -------------------------------------------------------------------------
 * Custom transport BIO (xtc_tls_create_transport).
 *
 * A minimal source/sink BIO that routes OpenSSL's wire reads/writes to
 * the caller's read_cb/write_cb.  We set the retry flag on XTC_E_AGAIN
 * so SSL_get_error reports WANT_READ / WANT_WRITE and the caller drives
 * its own readiness, exactly as with an fd BIO.
 *
 * The callbacks may yield the fiber (xtc_tls.h invites it), and other
 * fibers on this thread then run OpenSSL against the same per-thread
 * error queue.  So each callback is bracketed: before it, this
 * connection's pending entries are moved off the queue onto the fiber's
 * stack (OpenSSL pushes a handshake error BEFORE it writes the alert
 * that reports it, so they can be ours and must survive); after it,
 * whatever other fibers left is dropped and ours are put back.  Without
 * this, a peer's failed handshake suspended in its alert write made a
 * healthy session's WANT_READ read as SSL_ERROR_SSL.  Only the codes
 * are kept: SSL_get_error and tls_fail read nothing else, and every op
 * clears the queue when it ends.
 * ----------------------------------------------------------------------- */

#define TLS_ERR_STASH 16   /* >= the queue depth on every OpenSSL flavor */

struct tls_err_stash {
	unsigned long e[TLS_ERR_STASH];   /* oldest first */
	int           n;
};

static void
tls_err_save(struct tls_err_stash *s)
{
	unsigned long e;

	s->n = 0;
	while (s->n < TLS_ERR_STASH && (e = ERR_get_error()) != 0)
		s->e[s->n++] = e;
}

static void
tls_err_restore(const struct tls_err_stash *s)
{
	int i;

	ERR_clear_error();
	for (i = 0; i < s->n; i++) {
#if OPENSSL_VERSION_NUMBER >= 0x30000000L && \
    !defined(LIBRESSL_VERSION_NUMBER) && !defined(OPENSSL_IS_BORINGSSL)
		ERR_raise(ERR_GET_LIB(s->e[i]), ERR_GET_REASON(s->e[i]));
#else
		ERR_put_error(ERR_GET_LIB(s->e[i]), 0, ERR_GET_REASON(s->e[i]),
		    __FILE__, __LINE__);
#endif
	}
}

static int
transport_bio_read(BIO *b, char *buf, int len)
{
	struct xtc_tls *t = (struct xtc_tls *)BIO_get_data(b);
	struct tls_err_stash es;
	int             rc;

	BIO_clear_retry_flags(b);
	if (t == NULL || !t->have_transport || t->transport.read_cb == NULL)
		return -1;
	if (len <= 0)
		return 0;
	tls_err_save(&es);
	rc = t->transport.read_cb(t->transport.userdata, buf, (size_t)len);
	tls_err_restore(&es);
	if (rc > 0)
		return rc;
	if (rc == 0)
		return 0;   /* EOF */
	if (rc == XTC_E_AGAIN) {
		BIO_set_retry_read(b);
		return -1;
	}
	return -1;  /* hard error */
}

static int
transport_bio_write(BIO *b, const char *buf, int len)
{
	struct xtc_tls *t = (struct xtc_tls *)BIO_get_data(b);
	struct tls_err_stash es;
	int             rc;

	BIO_clear_retry_flags(b);
	if (t == NULL || !t->have_transport || t->transport.write_cb == NULL)
		return -1;
	if (len <= 0)
		return 0;
	tls_err_save(&es);
	rc = t->transport.write_cb(t->transport.userdata, buf, (size_t)len);
	tls_err_restore(&es);
	if (rc > 0)
		return rc;
	if (rc == XTC_E_AGAIN) {
		BIO_set_retry_write(b);
		return -1;
	}
	return -1;  /* hard error */
}

static long
transport_bio_ctrl(BIO *b, int cmd, long num, void *ptr)
{
	(void)b; (void)num; (void)ptr;
	switch (cmd) {
	case BIO_CTRL_FLUSH:      /* SSL_write flush -- nothing buffered here */
	case BIO_CTRL_PUSH:
	case BIO_CTRL_POP:
		return 1;
	default:
		return 0;
	}
}

static int transport_bio_create(BIO *b) { BIO_set_init(b, 1); return 1; }
static int transport_bio_destroy(BIO *b) { (void)b; return 1; }

/*
 * The custom BIO_METHOD, built once.  BIO_get_new_index gives a unique
 * type id so we never collide with OpenSSL's built-in BIO types.
 */
static BIO_METHOD    *s_transport_method;
static pthread_once_t s_transport_method_once = PTHREAD_ONCE_INIT;

/*
 * fd mode: a socket BIO whose write is send(MSG_NOSIGNAL).
 *
 * OpenSSL's stock socket BIO (SSL_set_fd) writes with write(2), so a
 * write to a peer that has gone raised SIGPIPE and KILLED THE HOST
 * PROCESS unless the embedder happened to ignore SIGPIPE -- reproduced:
 * exit status 141 from xtc_tls_write after the client closed.  A
 * library must not require process-wide signal setup to be safe, so fd
 * mode now uses this BIO: reads delegate to recv, writes to send with
 * MSG_NOSIGNAL (EPIPE comes back as an ordinary error).  Where
 * MSG_NOSIGNAL does not exist (macOS), SO_NOSIGPIPE is set on the fd in
 * xtc_tls_create instead.  BIO data is the fd, stored as intptr_t.
 */
#if !defined(MSG_NOSIGNAL)
#define MSG_NOSIGNAL 0
#endif
static int
fd_bio_write(BIO *b, const char *buf, int len)
{
	int fd = (int)(intptr_t)BIO_get_data(b);
	ssize_t n;

	BIO_clear_retry_flags(b);
	if (len <= 0)
		return 0;
	do {
		n = send(fd, buf, (size_t)len, MSG_NOSIGNAL);
	} while (n < 0 && errno == EINTR);
	if (n >= 0)
		return (int)n;
	if (errno == EAGAIN || errno == EWOULDBLOCK)
		BIO_set_retry_write(b);
	return -1;
}

static int
fd_bio_read(BIO *b, char *buf, int len)
{
	int fd = (int)(intptr_t)BIO_get_data(b);
	ssize_t n;

	BIO_clear_retry_flags(b);
	if (len <= 0)
		return 0;
	do {
		n = recv(fd, buf, (size_t)len, 0);
	} while (n < 0 && errno == EINTR);
	if (n >= 0)
		return (int)n;
	if (errno == EAGAIN || errno == EWOULDBLOCK)
		BIO_set_retry_read(b);
	return -1;
}

static long
fd_bio_ctrl(BIO *b, int cmd, long num, void *ptr)
{
	(void)b; (void)num; (void)ptr;
	switch (cmd) {
	case BIO_CTRL_FLUSH:
		return 1;
	default:
		return 0;
	}
}

static BIO_METHOD    *s_fd_method;
static pthread_once_t s_fd_method_once = PTHREAD_ONCE_INIT;

static void
fd_method_init(void)
{
	int type = BIO_get_new_index() | BIO_TYPE_SOURCE_SINK |
	    BIO_TYPE_DESCRIPTOR;
	s_fd_method = BIO_meth_new(type, "xtc_tls_fd");
	if (s_fd_method == NULL)
		return;
	BIO_meth_set_read(s_fd_method, fd_bio_read);
	BIO_meth_set_write(s_fd_method, fd_bio_write);
	BIO_meth_set_ctrl(s_fd_method, fd_bio_ctrl);
	BIO_meth_set_create(s_fd_method, transport_bio_create);
	BIO_meth_set_destroy(s_fd_method, transport_bio_destroy);
}

static void
transport_method_init(void)
{
	int type = BIO_get_new_index() | BIO_TYPE_SOURCE_SINK;
	s_transport_method = BIO_meth_new(type, "xtc_tls_transport");
	if (s_transport_method == NULL)
		return;
	BIO_meth_set_read(s_transport_method, transport_bio_read);
	BIO_meth_set_write(s_transport_method, transport_bio_write);
	BIO_meth_set_ctrl(s_transport_method, transport_bio_ctrl);
	BIO_meth_set_create(s_transport_method, transport_bio_create);
	BIO_meth_set_destroy(s_transport_method, transport_bio_destroy);
}

/* -------------------------------------------------------------------------
 * Version mapping.
 *
 * XTC_TLS_VER_12 == 0x0303 == TLS1_2_VERSION,
 * XTC_TLS_VER_13 == 0x0304 == TLS1_3_VERSION.
 * The constants happen to be identical; the switch makes intent clear.
 * ----------------------------------------------------------------------- */

static int
xtc_ver_to_openssl(int v)
{
	switch (v) {
	case XTC_TLS_VER_12:  return TLS1_2_VERSION;
	case XTC_TLS_VER_13:  return TLS1_3_VERSION;
	default:              return v;   /* pass through unknown versions */
	}
}

/*
 * Resolve the effective peer-verification mode.  verify_peer_mode wins
 * when set; otherwise the legacy verify_peer int (non-zero = REQUIRE);
 * otherwise the ROLE default: a CLIENT verifies the server (REQUIRE), a
 * SERVER does not ask for a client certificate (NONE).  Before 1.50 a
 * zeroed opts meant NONE for a client too -- insecure by default (PLAN
 * 19.27.8).  Keep in sync with the other tls_<backend>.c copies.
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
 * The ticket-key callback (report 29.5's "current key plus the previous
 * one for decrypt only").
 *
 * OpenSSL's simple key loader, SSL_CTX_set_tlsext_ticket_keys, holds
 * exactly ONE key (measured against OpenSSL 3.5: it takes 80 bytes and
 * rejects 160), so a rotation through it invalidates every ticket
 * already in a client's hands.  The only way to accept a SECOND key for
 * decryption is this callback, where the application does the ticket
 * crypto itself and therefore decides which key an arriving ticket's
 * name selects.  So libxtc does what OpenSSL's own default does:
 * AES-256-CBC for confidentiality and HMAC-SHA-256 for integrity, keyed
 * from the 80-byte unit as 16 bytes of key name, a 32-byte AES key and a
 * 32-byte MAC key.
 *
 * The callback's contract (SSL_CTX_set_tlsext_ticket_key_evp_cb):
 *   enc = 1  issuing: fill key_name and iv, init both contexts for
 *            encryption, return 1 (or <= 0 to issue no ticket).
 *   enc = 0  an arriving ticket: key_name holds the name it was issued
 *            under.  Return 1 to decrypt it, 2 to decrypt it AND ask
 *            OpenSSL to issue a fresh ticket (what a rotation wants: the
 *            client's next ticket is under the current key), 0 for "I do
 *            not know this key" (a full handshake), < 0 for an error.
 * ----------------------------------------------------------------------- */
#if defined(XTC_TLS_HAVE_TICKET_KEY_EVP_CB)

#define TK_NAME_LEN  16
#define TK_AES_OFF   16
#define TK_AES_LEN   32
#define TK_MAC_OFF   48
#define TK_MAC_LEN   32

/* Point both contexts at one key.  1 on success. */
static int
ticket_key_use(const unsigned char *k, unsigned char *iv,
    EVP_CIPHER_CTX *cctx, EVP_MAC_CTX *mctx, int enc)
{
	OSSL_PARAM params[3];
	int n = 0;

	params[n++] = OSSL_PARAM_construct_octet_string(OSSL_MAC_PARAM_KEY,
	    (void *)(uintptr_t)(k + TK_MAC_OFF), TK_MAC_LEN);
	params[n++] = OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST,
	    "SHA256", 0);
	params[n] = OSSL_PARAM_construct_end();
	if (EVP_MAC_CTX_set_params(mctx, params) <= 0)
		return -1;
	if (EVP_CipherInit_ex(cctx, EVP_aes_256_cbc(), NULL, k + TK_AES_OFF,
	    iv, enc) <= 0)
		return -1;
	return 1;
}

static int
ticket_key_cb(SSL *ssl, unsigned char key_name[16], unsigned char *iv,
    EVP_CIPHER_CTX *cctx, EVP_MAC_CTX *mctx, int enc)
{
	struct xtc_tls_ctx *c;
	unsigned char keys[2][XTC_TLS_TICKET_KEY_LEN];
	int n, i, rc, ivlen;

	if (s_ctx_appdata_idx < 0)
		return -1;
	if ((c = (struct xtc_tls_ctx *)SSL_CTX_get_ex_data(
	    SSL_get_SSL_CTX(ssl), s_ctx_appdata_idx)) == NULL)
		return -1;
	/* Copy the keys out under the lock, so a rotation never races a
	 * cipher init that is still reading them. */
	(void)__xtc_mtx_lock(&c->ticket_lock);
	n = c->n_keys;
	memcpy(keys, c->ticket_keys, sizeof keys);
	(void)__xtc_mtx_unlock(&c->ticket_lock);
	if (n <= 0)
		return enc ? 0 : 0;   /* no key: issue none, resume none */

	if (enc) {
		/* Always the CURRENT key.  AES-256-CBC's IV is 16 bytes and
		 * OpenSSL's buffer is EVP_MAX_IV_LENGTH, so the write fits --
		 * but say so in the code: EVP_CIPHER_get_iv_length returns a
		 * negative on a provider that cannot resolve the cipher, and
		 * RAND_bytes takes the length as an int. */
		ivlen = EVP_CIPHER_get_iv_length(EVP_aes_256_cbc());
		if (ivlen <= 0 || ivlen > EVP_MAX_IV_LENGTH)
			return -1;
		if (RAND_bytes(iv, ivlen) <= 0)
			return -1;
		memcpy(key_name, keys[0], TK_NAME_LEN);
		return ticket_key_use(keys[0], iv, cctx, mctx, 1);
	}
	/* Decrypting: whichever loaded key this ticket names.  key_name is
	 * the client's bytes, so compare in constant time, as OpenSSL's own
	 * default callback does: the name is public (the server puts it in
	 * every ticket it issues) but it is the first 16 bytes of an 80-byte
	 * unit xtc_tls.h documents as one secret blob, and a consumer may
	 * well draw all 80 from one CSPRNG. */
	for (i = 0; i < n; i++) {
		if (CRYPTO_memcmp(key_name, keys[i], TK_NAME_LEN) != 0)
			continue;
		if ((rc = ticket_key_use(keys[i], iv, cctx, mctx, 0)) != 1)
			return rc;
		/* A ticket under the PREVIOUS key still resumes, and 2 asks
		 * OpenSSL to hand this client a fresh ticket under the
		 * current key, so the next reconnect no longer depends on the
		 * outgoing one.  That is what makes a rotation converge. */
		return i == 0 ? 1 : 2;
	}
	return 0;   /* an unknown key: a full handshake, not an error */
}
#endif /* XTC_TLS_HAVE_TICKET_KEY_EVP_CB */

/* -------------------------------------------------------------------------
 * Session resumption (report 29.5).  Off unless the caller opts in.
 *
 * TLS 1.2 and TLS 1.3 resume differently and OpenSSL spells the knobs
 * accordingly.  A SERVER has two independent mechanisms: tickets (the
 * state travels with the client, encrypted under the server's ticket
 * key) and the session-ID cache (the state stays in this process).
 * opts.session_tickets drives the first and opts.session_cache_size the
 * second, so a caller can have either or both.  Under TLS 1.3 only
 * tickets exist, which is why the cache matters mainly for a 1.2 peer.
 *
 * A CLIENT needs SSL_SESS_CACHE_CLIENT so OpenSSL keeps the session a
 * server hands it; without it SSL_get1_session has nothing to give
 * xtc_tls_session_get.  A client has no ticket key and no server cache,
 * so session_cache_size is meaningless there and session_tickets alone
 * turns the client side on.
 * ----------------------------------------------------------------------- */
static int
openssl_apply_resumption(struct xtc_tls_ctx *c, const xtc_tls_opts_t *opts)
{
	int64_t life = (opts != NULL) ? opts->session_tickets : 0;
	int64_t cache = (opts != NULL) ? opts->session_cache_size : 0;
	long mode = SSL_SESS_CACHE_OFF;

	if (life < 0 || cache < 0)
		return XTC_E_INVAL;
	if (cache > 0 && c->role != XTC_TLS_SERVER)
		return XTC_E_INVAL;   /* a client has no server-side cache */

	/*
	 * The session id context goes into every session, a ticket's too,
	 * and OpenSSL resumes one only where it is the same.  The trust id
	 * keeps out a session from a context that checks less or trusts
	 * another CA.  Such a session does arrive: shared ticket keys carry
	 * it, and so does an SNI swap, which keeps the listener's cache and
	 * the ticket key OpenSSL made for the listener.  With no id
	 * at all, a server that checks client certificates would fail the
	 * handshake of every client that offers a session.
	 */
	if (c->role == XTC_TLS_SERVER &&
	    SSL_CTX_set_session_id_context(c->ssl_ctx, c->trust,
	    sizeof c->trust) != 1)
		return XTC_E_INTERNAL;

	if (life == 0 && cache == 0) {
		/* The 2.4 posture, still the default. */
		SSL_CTX_set_session_cache_mode(c->ssl_ctx, SSL_SESS_CACHE_OFF);
#ifdef SSL_OP_NO_TICKET
		SSL_CTX_set_options(c->ssl_ctx, SSL_OP_NO_TICKET);
#endif
		return XTC_OK;
	}

	if (c->role == XTC_TLS_CLIENT) {
		/* Keep what the server sends, so session_get has something.
		 * SSL_SESS_CACHE_NO_INTERNAL_STORE leaves the sessions to the
		 * caller (xtc_tls_session_get / _set) rather than growing an
		 * internal client cache nobody reaps. */
		SSL_CTX_set_session_cache_mode(c->ssl_ctx,
		    SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
		SSL_CTX_set_timeout(c->ssl_ctx, (long)life);
		return XTC_OK;
	}

	if (life > 0) {
#ifdef SSL_OP_NO_TICKET
		SSL_CTX_clear_options(c->ssl_ctx, SSL_OP_NO_TICKET);
#endif
		/* The session timeout IS the ticket lifetime hint OpenSSL
		 * puts in a 1.3 ticket and the age it refuses a 1.2 one at. */
		SSL_CTX_set_timeout(c->ssl_ctx, (long)life);
#if defined(TLS1_3_VERSION) && !defined(OPENSSL_IS_BORINGSSL)
		/* TLS 1.3 issues 2 tickets by default, which doubles the
		 * post-handshake write for no gain to a client that saves one
		 * session.  One is enough; a caller that wants OpenSSL's
		 * default back has no knob, and has not asked for one. */
		(void)SSL_CTX_set_num_tickets(c->ssl_ctx, 1);
#endif
		c->tickets_on = 1;
	} else {
#ifdef SSL_OP_NO_TICKET
		SSL_CTX_set_options(c->ssl_ctx, SSL_OP_NO_TICKET);
#endif
	}

	if (cache > 0) {
		mode = SSL_SESS_CACHE_SERVER;
		SSL_CTX_sess_set_cache_size(c->ssl_ctx, (long)cache);
		if (life == 0)
			SSL_CTX_set_timeout(c->ssl_ctx, 300);  /* OpenSSL's own */
	} else {
		/* Tickets only: no server cache to keep.  OpenSSL still needs
		 * the ticket path enabled, which SSL_SESS_CACHE_OFF does not
		 * disable (that is SSL_OP_NO_TICKET, cleared above). */
		mode = SSL_SESS_CACHE_OFF;
	}
	SSL_CTX_set_session_cache_mode(c->ssl_ctx, mode);
	return XTC_OK;
}

/*
 * Load crl_file into the store, as X509_STORE_load_locations would, and mix
 * what was loaded into `id'.  Returns 0 if the file holds no CRL or
 * certificate.  The file is read once, so a CRL that is replaced while the
 * context is made cannot differ from the one the id stands for.
 */
static int
load_crl_file(X509_STORE *store, const char *path,
    unsigned char id[XTC_TLS_ID_LEN])
{
	unsigned char md[EVP_MAX_MD_SIZE];
	unsigned int len;
	STACK_OF(X509_INFO) *all = NULL;
	X509_INFO *xi;
	BIO *in;
	int i, n = 0, ok = 1;

	/* With no callback the last argument is the passphrase: no prompt. */
	if ((in = BIO_new_file(path, "r")) != NULL)
		all = PEM_X509_INFO_read_bio(in, NULL, NULL, (void *)"");
	for (i = 0; ok && i < (int)sk_X509_INFO_num(all); i++) {
		xi = sk_X509_INFO_value(all, i);
		if (xi->crl != NULL) {
			ok = X509_STORE_add_crl(store, xi->crl) == 1 &&
			    X509_CRL_digest(xi->crl, EVP_sha256(), md, &len) == 1;
			if (ok)
				xtc_tls_id_mix(id, md, len);
			n++;
		}
		if (ok && xi->x509 != NULL) {
			ok = X509_STORE_add_cert(store, xi->x509) == 1 &&
			    X509_digest(xi->x509, EVP_sha256(), md, &len) == 1;
			if (ok)
				xtc_tls_id_mix(id, md, len);
			n++;
		}
	}
	sk_X509_INFO_pop_free(all, X509_INFO_free);
	BIO_free(in);
	return ok && n > 0;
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
	const SSL_METHOD      *method;
	xtc_tls_verify_mode_t  vm;
	unsigned char          crls[XTC_TLS_ID_LEN] = { 0 };
	int                    rc;

	if (out == NULL)
		return XTC_E_INVAL;
	*out = NULL;
	if ((rc = __xtc_tls_opts_in(&opts, &opts_full)) != XTC_OK)
		return rc;

	/*
	 * One-time library init.  pthread_once is XTC_BLOCKING_OK: it
	 * is amortised after the first ctx_create call.
	 */
	pthread_once(&s_init_once, openssl_global_init); /* XTC_BLOCKING_OK */

	if ((rc = __os_calloc(1, sizeof(*c), (void **)&c)) != XTC_OK)
		return rc;

	c->role            = role;
	c->ssl_ctx         = NULL;
	c->alpn_protos     = NULL;
	c->alpn_protos_len = 0;
	(void)pthread_mutex_init(&c->ticket_lock, NULL);

	vm = resolve_verify(role, opts);
	xtc_tls_trust_id(c->trust, vm, opts);

	method = (role == XTC_TLS_SERVER)
	    ? TLS_server_method()
	    : TLS_client_method();

	c->ssl_ctx = SSL_CTX_new(method);
	if (c->ssl_ctx == NULL) {
		(void)pthread_mutex_destroy(&c->ticket_lock);
		__os_free(c);
		return XTC_E_NOMEM;
	}
	/* The ticket-key callback reaches the libxtc ctx through a private
	 * ex_data index; nothing else on the SSL_CTX needs one. */
#if defined(XTC_TLS_HAVE_TICKET_KEY_EVP_CB)
	pthread_once(&s_ctx_appdata_once, ctx_appdata_idx_init); /* XTC_BLOCKING_OK */
	if (s_ctx_appdata_idx >= 0)
		(void)SSL_CTX_set_ex_data(c->ssl_ctx, s_ctx_appdata_idx, c);
#endif

	/*
	 * ---- Server-safe hardening (applied unconditionally, so also with
	 * NULL opts; documented defaults, not knobs) ----
	 *   - No TLS compression (CRIME).
	 *   - No renegotiation (a DB server never needs it; disabling it
	 *     removes a DoS / attack surface).  SSL_OP_NO_RENEGOTIATION
	 *     exists on OpenSSL 1.1.0h+; guard it so older headers build.
	 *   - Moving-write-buffer mode: required for correct non-blocking
	 *     SSL_write, where a retry may present the buffer at a new
	 *     address.
	 *   - Session tickets and the session cache are off unless the
	 *     caller opts in (opts.session_tickets / .session_cache_size,
	 *     applied after the `done:` label so a NULL opts gets this
	 *     posture too): a server that does not resume keeps no such
	 *     state.
	 */
	SSL_CTX_set_options(c->ssl_ctx, SSL_OP_NO_COMPRESSION);
#ifdef SSL_OP_NO_RENEGOTIATION
	SSL_CTX_set_options(c->ssl_ctx, SSL_OP_NO_RENEGOTIATION);
#endif
	SSL_CTX_set_mode(c->ssl_ctx, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

	if (opts == NULL)
		goto done;

	/* ---- Passphrase callback for an encrypted key (must be set before
	 * the key load below).  Set even when the caller has none: without
	 * one OpenSSL prompts on the terminal and waits. ---- */
	c->passphrase_cb       = opts->passphrase_cb;
	c->passphrase_userdata = opts->passphrase_userdata;
	SSL_CTX_set_default_passwd_cb(c->ssl_ctx, passphrase_shim);
	SSL_CTX_set_default_passwd_cb_userdata(c->ssl_ctx, c);

	/* ---- Certificate (PEM chain file) ---- */
	if (opts->cert_file != NULL) {
		if (SSL_CTX_use_certificate_chain_file(c->ssl_ctx,
		                                       opts->cert_file) != 1) {
			xtc_tls_ctx_destroy(c);
			return XTC_E_INVAL;
		}
	}

	/* ---- Private key ---- */
	if (opts->key_file != NULL) {
		if (SSL_CTX_use_PrivateKey_file(c->ssl_ctx,
		                                opts->key_file,
		                                SSL_FILETYPE_PEM) != 1) {
			xtc_tls_ctx_destroy(c);
			return XTC_E_INVAL;
		}
		if (SSL_CTX_check_private_key(c->ssl_ctx) != 1) {
			xtc_tls_ctx_destroy(c);
			return XTC_E_INVAL;
		}
	}

	/* ---- Minimum TLS version ---- */
	/* A window with nothing in it, or a maximum no library has, which
	 * LibreSSL would take. */
	if (opts->max_version > XTC_TLS_VER_13 || (opts->max_version != 0 &&
	    opts->min_version > opts->max_version)) {
		xtc_tls_ctx_destroy(c);
		return XTC_E_INVAL;
	}
	if (opts->min_version != 0) {
		int v = xtc_ver_to_openssl(opts->min_version);
		if (SSL_CTX_set_min_proto_version(c->ssl_ctx, v) <= 0) {
			xtc_tls_ctx_destroy(c);
			return XTC_E_INVAL;
		}
	}

	/* ---- Maximum TLS version ---- */
	if (opts->max_version != 0) {
		int v = xtc_ver_to_openssl(opts->max_version);
		if (SSL_CTX_set_max_proto_version(c->ssl_ctx, v) <= 0) {
			xtc_tls_ctx_destroy(c);
			return XTC_E_INVAL;
		}
	}

	/* ---- CA bundle + peer verification ---- */
	if (opts->ca_file != NULL) {
		if (SSL_CTX_load_verify_locations(c->ssl_ctx,
		                                  opts->ca_file,
		                                  NULL) != 1) {
			xtc_tls_ctx_destroy(c);
			return XTC_E_INVAL;
		}
		/*
		 * A server that verifies clients sends the trusted-CA names
		 * in its CertificateRequest so the client can pick a matching
		 * cert (derived from ca_file automatically -- no separate
		 * opts field needed).
		 */
		if (role == XTC_TLS_SERVER) {
			STACK_OF(X509_NAME) *cal =
			    SSL_load_client_CA_file(opts->ca_file);
			if (cal != NULL)
				SSL_CTX_set_client_CA_list(c->ssl_ctx, cal);
		}
	}

	/* ---- Cipher / group selection ---- */
	if (opts->cipher_list != NULL &&
	    SSL_CTX_set_cipher_list(c->ssl_ctx, opts->cipher_list) != 1)
		goto cfg_fail;
	/*
	 * BoringSSL manages TLS 1.3 ciphersuites internally and omits
	 * SSL_CTX_set_ciphersuites; SSL_CTX_set1_groups_list is likewise an
	 * OpenSSL-family API BoringSSL spells differently.  Guard both so
	 * the OpenSSL backend still links against BoringSSL (a caller
	 * targeting BoringSSL just cannot set these two, which is fine --
	 * BoringSSL's defaults are already modern).
	 */
#if !defined(OPENSSL_IS_BORINGSSL)
#ifdef TLS1_3_VERSION
	if (opts->ciphersuites_13 != NULL &&
	    SSL_CTX_set_ciphersuites(c->ssl_ctx, opts->ciphersuites_13) != 1)
		goto cfg_fail;
#endif
	if (opts->groups != NULL &&
	    SSL_CTX_set1_groups_list(c->ssl_ctx, opts->groups) != 1)
		goto cfg_fail;
#else
	(void)0;   /* ciphersuites_13 / groups not settable on BoringSSL */
#endif

	/* ---- CRL-based revocation checking ---- */
	if (opts->crl_file != NULL || opts->crl_dir != NULL) {
		X509_STORE *store = SSL_CTX_get_cert_store(c->ssl_ctx);
		if (store == NULL || (opts->crl_file != NULL &&
		    !load_crl_file(store, opts->crl_file, crls)))
			goto cfg_fail;
		if (opts->crl_dir != NULL &&
		    X509_STORE_load_locations(store, NULL, opts->crl_dir) != 1)
			goto cfg_fail;
		X509_STORE_set_flags(store,
		    X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL);
	}

	/* ---- Server cipher preference ---- */
	if (opts->prefer_server_ciphers)
		SSL_CTX_set_options(c->ssl_ctx,
		    SSL_OP_CIPHER_SERVER_PREFERENCE);

	/* ---- ALPN protocol list ---- */
	if (opts->alpn_protos != NULL && opts->alpn_protos[0] != '\0') {
		size_t        len  = strlen(opts->alpn_protos);
		unsigned char *copy;

		if (!xtc_tls_alpn_wire_ok(opts->alpn_protos)) {
			xtc_tls_ctx_destroy(c);
			return XTC_E_INVAL;
		}

		if ((rc = __os_malloc(len, (void **)&copy)) != XTC_OK) {
			xtc_tls_ctx_destroy(c);
			return rc;
		}
		memcpy(copy, opts->alpn_protos, len);
		c->alpn_protos     = copy;
		c->alpn_protos_len = (unsigned int)len;

		if (role == XTC_TLS_SERVER) {
			/* Server: pick protocol from client's advertised list. */
			SSL_CTX_set_alpn_select_cb(c->ssl_ctx, alpn_select_cb, c);
		} else {
			/*
			 * Client: offer the wire-form list to the server.
			 * SSL_CTX_set_alpn_protos returns 0 on success
			 * (atypical OpenSSL convention).
			 */
			if (SSL_CTX_set_alpn_protos(c->ssl_ctx, copy,
			                            (unsigned int)len) != 0) {
				xtc_tls_ctx_destroy(c);
				return XTC_E_INVAL;
			}
		}
	}

done:
	/*
	 * Session resumption (report 29.5).  Off unless the caller asked:
	 * the hardening default stays, and a NULL opts lands here too, which
	 * is why this is after `done:` rather than in the block above.
	 */
	xtc_tls_trust_settle(c->trust, vm, opts);
	xtc_tls_id_mix(c->trust, crls, sizeof crls);
	if ((rc = openssl_apply_resumption(c, opts)) != XTC_OK) {
		xtc_tls_ctx_destroy(c);
		return rc;
	}

	/*
	 * Peer verification (see resolve_verify; applied here so a NULL
	 * opts gets the role default too).  CLIENT: SSL_VERIFY_PEER makes
	 * the client verify the server certificate, against ca_file or, when
	 * none was given, the default system trust store.  SERVER:
	 * SSL_VERIFY_PEER requests a client cert; REQUIRE adds
	 * FAIL_IF_NO_PEER_CERT so a client that presents none is rejected.
	 * REQUEST omits it, so the handshake completes without a client cert
	 * (certificate auth then optional, decided later).  A server never
	 * trusts the system store for client certificates.
	 */
	if (vm != XTC_TLS_VERIFY_NONE) {
		int mode = SSL_VERIFY_PEER;
		if (role == XTC_TLS_SERVER && vm == XTC_TLS_VERIFY_REQUIRE)
			mode |= SSL_VERIFY_FAIL_IF_NO_PEER_CERT;
		SSL_CTX_set_verify(c->ssl_ctx, mode, NULL);
		/* No anchors loaded => every handshake fails closed. */
		if (role == XTC_TLS_CLIENT &&
		    (opts == NULL || opts->ca_file == NULL))
			(void)SSL_CTX_set_default_verify_paths(c->ssl_ctx);
	}

	/*
	 * SERVER contexts get the ClientHello callback registered so a
	 * later xtc_tls_ctx_set_sni_cb takes effect; the shim no-ops
	 * while sni_cb is NULL, so this is free until SNI is used.
	 */
	if (role == XTC_TLS_SERVER) {
#if defined(XTC_TLS_HAVE_CLIENT_HELLO_CB)
		pthread_once(&s_appdata_once, appdata_idx_init); /* XTC_BLOCKING_OK */
		SSL_CTX_set_client_hello_cb(c->ssl_ctx, client_hello_cb, c);
#endif
	}

	*out = c;
	return XTC_OK;

cfg_fail:
	xtc_tls_ctx_destroy(c);
	return XTC_E_INVAL;
}

void
xtc_tls_ctx_destroy(xtc_tls_ctx_t *ctx)
{
	if (ctx == NULL)
		return;
	if (ctx->alpn_protos != NULL)
		__os_free(ctx->alpn_protos);
	if (ctx->ssl_ctx != NULL)
		SSL_CTX_free(ctx->ssl_ctx);
	/* The keys are secret material: do not leave them in a freed
	 * allocation for the next owner of the page to read. */
	OPENSSL_cleanse(ctx->ticket_keys, sizeof ctx->ticket_keys);
	(void)pthread_mutex_destroy(&ctx->ticket_lock);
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

	t->ssl = SSL_new(ctx->ssl_ctx);
	if (t->ssl == NULL) {
		__os_free(t);
		return XTC_E_NOMEM;
	}

	/* Not SSL_set_fd: its socket BIO write()s, which raises SIGPIPE on
	 * a dead peer.  See fd_bio_write. */
	{
		BIO *bio;
		(void)pthread_once(&s_fd_method_once, fd_method_init);
		if (s_fd_method == NULL || (bio = BIO_new(s_fd_method)) == NULL) {
			SSL_free(t->ssl);
			__os_free(t);
			return XTC_E_NOMEM;
		}
		BIO_set_data(bio, (void *)(intptr_t)fd);
		BIO_set_init(bio, 1);
		SSL_set_bio(t->ssl, bio, bio);   /* SSL owns it */
	}
#if !defined(MSG_NOSIGNAL) || MSG_NOSIGNAL == 0
#if defined(SO_NOSIGPIPE)
	{
		int one = 1;
		(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	}
#endif
#endif

	if (s_ssl_appdata_idx >= 0)
		(void)SSL_set_ex_data(t->ssl, s_ssl_appdata_idx, t);

	/*
	 * Prime the handshake direction.  SSL_do_handshake consults the
	 * state set here to know whether to act as client or server.
	 */
	if (ctx->role == XTC_TLS_SERVER)
		SSL_set_accept_state(t->ssl);
	else
		SSL_set_connect_state(t->ssl);

	if ((rc = __xtc_tls_fd_bind(fd, t)) != XTC_OK) {
		xtc_tls_destroy(t);
		return rc;
	}
	*out = t;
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
	if (tls->ssl != NULL)
		SSL_free(tls->ssl);
	xtc_tls_offer_drop(&tls->offer);
	__os_free(tls);
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_ctx_set_sni_cb __P((xtc_tls_ctx_t *,
 * PUBLIC:                              xtc_tls_sni_fn, void *));
 * ----------------------------------------------------------------------- */

int
xtc_tls_ctx_set_sni_cb(xtc_tls_ctx_t *ctx, xtc_tls_sni_fn cb, void *userdata)
{
	if (ctx == NULL)
		return XTC_E_INVAL;
	if (ctx->role != XTC_TLS_SERVER)
		return XTC_E_NOSYS;   /* SNI selection is a server-side concept */
#if !defined(XTC_TLS_HAVE_CLIENT_HELLO_CB)
	(void)cb; (void)userdata;
	return XTC_E_NOSYS;   /* backend lacks the ClientHello callback */
#else
	ctx->sni_cb       = cb;
	ctx->sni_userdata = userdata;
	return XTC_OK;
#endif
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
	int n;

	if (ctx == NULL || keys == NULL)
		return XTC_E_INVAL;
	if (len != XTC_TLS_TICKET_KEY_LEN &&
	    len != 2 * XTC_TLS_TICKET_KEY_LEN)
		return XTC_E_INVAL;
	if (ctx->role != XTC_TLS_SERVER)
		return XTC_E_INVAL;   /* only a server encrypts tickets */
	if (!ctx->tickets_on)
		return XTC_E_INVAL;   /* opts.session_tickets was 0 */
#if !defined(XTC_TLS_HAVE_TICKET_KEY_EVP_CB)
	/* No SSL_CTX_set_tlsext_ticket_key_evp_cb (BoringSSL has no such
	 * callback; LibreSSL has no provider API to key it with), so the
	 * current+previous pair cannot be implemented here. */
	(void)n;
	return XTC_E_NOSYS;
#else
	n = (int)(len / XTC_TLS_TICKET_KEY_LEN);
	/*
	 * Install the callback once, then publish the keys.  The callback
	 * reads them under ticket_lock, so a rotation while a handshake is
	 * inside it is safe, and a handshake that reaches the ticket after
	 * this returns uses the new current key.
	 */
	if (SSL_CTX_set_tlsext_ticket_key_evp_cb(ctx->ssl_ctx,
	    ticket_key_cb) != 1)
		return XTC_E_INTERNAL;
	(void)__xtc_mtx_lock(&ctx->ticket_lock);
	memcpy(ctx->ticket_keys, keys, len);
	if (n == 1)
		memset(ctx->ticket_keys[1], 0, XTC_TLS_TICKET_KEY_LEN);
	ctx->n_keys = n;
	(void)__xtc_mtx_unlock(&ctx->ticket_lock);
	return XTC_OK;
#endif
}

int
xtc_tls_session_reused(const xtc_tls_t *tls)
{
	if (tls == NULL || tls->ssl == NULL)
		return 0;
	return SSL_session_reused(tls->ssl) ? 1 : 0;
}

int
xtc_tls_session_get(const xtc_tls_t *tls, void *buf, size_t buflen,
    size_t *out_len)
{
	SSL_SESSION *sess;
	unsigned char *p;
	int n;

	if (tls == NULL || buf == NULL || out_len == NULL)
		return XTC_E_INVAL;
	*out_len = 0;
	if (tls->ssl == NULL || tls->ctx == NULL)
		return XTC_E_INVAL;
	if (tls->ctx->role != XTC_TLS_CLIENT)
		return XTC_E_NOTFOUND;   /* a server's sessions are its own */
	/* The tag below says what was checked, so nothing before it was. */
	if (!SSL_is_init_finished(tls->ssl))
		return XTC_E_NOTFOUND;
	/* A reference, so it survives the SSL being reused or freed between
	 * here and the i2d below. */
	if ((sess = SSL_get1_session(tls->ssl)) == NULL)
		return XTC_E_NOTFOUND;
	n = i2d_SSL_SESSION(sess, NULL);
	if (n <= 0) {
		SSL_SESSION_free(sess);
		return XTC_E_NOTFOUND;
	}
	*out_len = XTC_TLS_SESS_TAG_LEN + (size_t)n;
	if (*out_len > buflen) {
		SSL_SESSION_free(sess);
		return XTC_E_RANGE;     /* *out_len tells the caller the size */
	}
	p = (unsigned char *)buf + XTC_TLS_SESS_TAG_LEN;
	/* i2d advances p, which is why it gets a local copy of the pointer. */
	n = i2d_SSL_SESSION(sess, &p);
	SSL_SESSION_free(sess);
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
	if (tls->ssl == NULL || tls->ctx == NULL)
		return XTC_E_INVAL;
	if (tls->ctx->role != XTC_TLS_CLIENT)
		return XTC_E_INVAL;   /* only a client offers a session */
	return xtc_tls_offer_set(&tls->offer, session, len);
}

/* Start the handshake with the saved session, if this connection may use
 * it (see struct xtc_tls_offer). */
static void
offer_session(struct xtc_tls *tls)
{
	const unsigned char *p;
	SSL_SESSION *sess;
	size_t len = 0;

	p = xtc_tls_offer_take(&tls->offer, tls->ctx->trust, &len);
	if (p != NULL && (sess = d2i_SSL_SESSION(NULL, &p, (long)len)) != NULL) {
		(void)SSL_set_session(tls->ssl, sess);
		/* SSL_set_session took its own reference. */
		SSL_SESSION_free(sess);
	}
	xtc_tls_offer_drop(&tls->offer);
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_create_transport __P((xtc_tls_ctx_t *,
 * PUBLIC:                              const xtc_tls_transport_t *,
 * PUBLIC:                              xtc_tls_t **));
 * ----------------------------------------------------------------------- */

int
xtc_tls_create_transport(xtc_tls_ctx_t *ctx,
                         const xtc_tls_transport_t *transport,
                         xtc_tls_t **out)
{
	struct xtc_tls *t;
	BIO            *bio;
	int             rc;
	xtc_tls_transport_t tp;

	if (ctx == NULL || transport == NULL || out == NULL ||
	    __xtc_sized_in(&tp, NULL, sizeof tp, transport, 0) != XTC_OK)
		return XTC_E_INVAL;
	transport = &tp;
	if (transport->read_cb == NULL || transport->write_cb == NULL)
		return XTC_E_INVAL;
	*out = NULL;

	pthread_once(&s_transport_method_once, transport_method_init); /* XTC_BLOCKING_OK */
	if (s_transport_method == NULL)
		return XTC_E_NOMEM;

	if ((rc = __os_calloc(1, sizeof(*t), (void **)&t)) != XTC_OK)
		return rc;

	t->ctx            = ctx;
	t->fd             = -1;
	t->transport      = *transport;
	t->have_transport = 1;
	xtc_tls_clear_wants(t);

	t->ssl = SSL_new(ctx->ssl_ctx);
	if (t->ssl == NULL) {
		__os_free(t);
		return XTC_E_NOMEM;
	}

	bio = BIO_new(s_transport_method);
	if (bio == NULL) {
		SSL_free(t->ssl);
		__os_free(t);
		return XTC_E_NOMEM;
	}
	BIO_set_data(bio, t);
	BIO_set_init(bio, 1);
	/* SSL takes ownership of the BIO for both read and write. */
	SSL_set_bio(t->ssl, bio, bio);

	if (s_ssl_appdata_idx >= 0)
		(void)SSL_set_ex_data(t->ssl, s_ssl_appdata_idx, t);

	if (ctx->role == XTC_TLS_SERVER)
		SSL_set_accept_state(t->ssl);
	else
		SSL_set_connect_state(t->ssl);

	*out = t;
	return XTC_OK;
}

/*
 * Set (or with NULL, clear) the expected peer name: a DNS name or an IP
 * address literal, as SSL_set1_host took.  OpenSSL 4.0 deprecated
 * SSL_set1_host for SSL_set1_dnsname / SSL_set1_ipaddr, one list each;
 * each set1 clears its own list, so clearing or setting one kind clears
 * the other.  An IP literal goes to the address list, anything else to
 * the DNS list.
 */
/*
 * Which spelling of "check the peer's name" this backend has.
 *
 * OpenSSL 4.0 split the one list into SSL_set1_dnsname and
 * SSL_set1_ipaddr, each clearing only its own, so a caller can set
 * either without disturbing the other.  Before that -- and in LibreSSL,
 * which has neither -- SSL_set1_host writes ONE of two lists depending
 * on whether the name parses as an address literal, and leaves the
 * other standing, so a stale entry keeps being demanded alongside the
 * new one.  XTC_TLS_PEERNAME_ONE_LIST marks that shape, where
 * tls_set1_peername has to clear the lists itself and therefore has to
 * remember which it last wrote.  BoringSSL is excluded because it
 * supports no clear at all (see xtc_tls_set_hostname).
 */
#if !(OPENSSL_VERSION_NUMBER >= 0x40000000L && \
    !defined(LIBRESSL_VERSION_NUMBER) && !defined(OPENSSL_IS_BORINGSSL)) && \
    !defined(OPENSSL_IS_BORINGSSL)
#define XTC_TLS_PEERNAME_ONE_LIST 1
#endif

/*
 * Is name an address literal, the thing SSL_set1_host routes to the IP
 * list rather than the DNS names?  inet_pton is the same test LibreSSL's
 * own SSL_set1_host makes.
 */
#if defined(XTC_TLS_PEERNAME_ONE_LIST)
static int
tls_name_is_ip(const char *name)
{
	struct in6_addr a6;
	struct in_addr a4;

	if (name == NULL || name[0] == '\0')
		return 0;
	return inet_pton(AF_INET, name, &a4) == 1 ||
	    inet_pton(AF_INET6, name, &a6) == 1;
}
#endif

static int
tls_set1_peername(SSL *ssl, const char *name, int *ip_armed)
{
#if !defined(XTC_TLS_PEERNAME_ONE_LIST)
	(void)ip_armed;   /* no single-list IP leak to track here */
#endif
#if OPENSSL_VERSION_NUMBER >= 0x40000000L && \
    !defined(LIBRESSL_VERSION_NUMBER) && !defined(OPENSSL_IS_BORINGSSL)
	/* SSL_set1_ipaddr fails (0) on anything not an address literal, so
	 * it doubles as the parser. */
	if (name != NULL && SSL_set1_ipaddr(ssl, name) == 1)
		return SSL_set1_dnsname(ssl, NULL);
	if (SSL_set1_ipaddr(ssl, NULL) != 1)
		return 0;
	return SSL_set1_dnsname(ssl, name);
#else
#if defined(XTC_TLS_PEERNAME_ONE_LIST)
	/* Before 4.0 (and in LibreSSL) SSL_set1_host sets ONE list -- an
	 * address literal the IP, anything else the names -- and leaves the
	 * other, so a name set after an address (or the reverse, or a clear
	 * after an address) still had to match the old one too: the right
	 * address after a wrong name failed the handshake.  Clear both.
	 *
	 * NB: clear the IP list only when one is armed.  LibreSSL's
	 * X509_VERIFY_PARAM_set1_ip rejects a NULL address outright (its
	 * x509_param_set1_internal returns 0 for a NULL src, and it also
	 * demands iplen 4 or 16) AND sets param->poisoned, which makes
	 * X509_verify_cert fail every later call with X509_V_ERR_INVALID_CALL.
	 * So the unconditional clear turned xtc_tls_set_hostname into
	 * XTC_E_NOMEM on LibreSSL and poisoned the connection's parameters on
	 * the way out.  OpenSSL returns 1 for the same call, so asking
	 * get0_peername-style whether anything is armed is not an option; the
	 * tracking flag is.  Skipping a clear that has nothing to clear is
	 * equivalent on every backend, which is why the guard is not
	 * LibreSSL-specific. */
	X509_VERIFY_PARAM *vp = SSL_get0_param(ssl);
	if (X509_VERIFY_PARAM_set1_host(vp, NULL, 0) != 1)
		return 0;
	if (*ip_armed && X509_VERIFY_PARAM_set1_ip(vp, NULL, 0) != 1)
		return 0;
	*ip_armed = 0;
	if (name == NULL)
		return 1;
#endif
	if (SSL_set1_host(ssl, name) != 1)
		return 0;
#if defined(XTC_TLS_PEERNAME_ONE_LIST)
	/* SSL_set1_host routed an address literal to the IP list, which the
	 * next call has to clear. */
	*ip_armed = tls_name_is_ip(name);
#endif
	return 1;
#endif
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_set_hostname __P((xtc_tls_t *, const char *));
 * ----------------------------------------------------------------------- */

int
xtc_tls_set_hostname(xtc_tls_t *tls, const char *name)
{
	if (tls == NULL || tls->ssl == NULL)
		return XTC_E_INVAL;
	if (tls->ctx != NULL && tls->ctx->role != XTC_TLS_CLIENT)
		return XTC_OK;   /* no-op on the server side */
	if (tls->offer.started)
		return XTC_E_INVAL;   /* must precede xtc_tls_handshake */
	if (name == NULL || name[0] == '\0') {
		(void)SSL_set_tlsext_host_name(tls->ssl, NULL);
		/* Clear the name check (tls_set1_peername with NULL).
		 * BoringSSL does strlen(NULL) in SSL_set1_host and CRASHES,
		 * rejects an empty name, and has no call that removes a host
		 * once set (SSL_set1_param merges and keeps it) -- found by the
		 * CI boringssl job (/m18/tls_client/hostname_check, SIGSEGV in
		 * SSL_set1_host -> strlen).  So on BoringSSL a clear is a no-op
		 * when no name was ever set, and XTC_E_NOSYS when one was:
		 * reporting "cannot clear" is honest; pretending to clear and
		 * still checking the old name is not.  Use a fresh connection
		 * instead. */
#if defined(OPENSSL_IS_BORINGSSL)
		if (tls->host_set)
			return XTC_E_NOSYS;
#else
		(void)tls_set1_peername(tls->ssl, NULL, &tls->host_is_ip);
		tls->host_set = 0;
#endif
		xtc_tls_offer_name(&tls->offer, NULL);
		return XTC_OK;
	}
	/* Send SNI in the ClientHello ... */
	if (SSL_set_tlsext_host_name(tls->ssl, name) != 1)
		return XTC_E_INTERNAL;
	/* ... and verify the server cert matches this host (RFC 6125).
	 * Enforced by the chain verify, so it only bites when the context
	 * verifies peers (SSL_VERIFY_PEER).  A failure here (OOM) must not
	 * be swallowed: it would silently drop the name check. */
	if (tls_set1_peername(tls->ssl, name, &tls->host_is_ip) != 1)
		return XTC_E_NOMEM;
	tls->host_set = 1;
	xtc_tls_offer_name(&tls->offer, name);
	return XTC_OK;
}

/* -------------------------------------------------------------------------
 * Error-queue discipline and failure mapping.
 *
 * OpenSSL keeps ONE error queue per thread, and SSL_get_error() reports
 * SSL_ERROR_SSL whenever that queue is non-empty -- whichever connection
 * put the entry there.  A loop thread serves many connections, so an
 * entry left by one peer's failed handshake turned the next WANT_READ on
 * a healthy connection into a hard error (measured: one non-TLS client
 * dropped 100 of 100 idle sessions on its loop).  Every SSL_* I/O call
 * below therefore starts from an empty queue (tls_op_begin), and a
 * failure drains it after classifying (tls_fail), so nothing leaks to
 * the next caller on this thread -- ours or the application's.
 *
 * Classification: a peer that vanished (EOF without close_notify, which
 * OpenSSL 3 reports as SSL_R_UNEXPECTED_EOF_WHILE_READING and 1.1.1 as
 * SSL_ERROR_SYSCALL), a reset, or any other transport failure is
 * XTC_E_IO.  A close_notify where data was required (handshake, write)
 * is XTC_E_IO too.  Everything else -- a protocol or verification
 * failure -- stays the backend's hard error.
 * ----------------------------------------------------------------------- */

static void
tls_op_begin(xtc_tls_t *tls)
{
	if (!tls->offer.started)
		offer_session(tls);
	ERR_clear_error();
	xtc_tls_clear_wants(tls);
}

/* -------------------------------------------------------------------------
 * kTLS mode (xtc_tls_enable_ktls).
 *
 * OpenSSL installs kernel TLS only on its own socket BIO, which writes
 * with send(fd, buf, n, 0): no MSG_NOSIGNAL, so a write to a dead peer
 * would raise SIGPIPE -- the reason fd mode has its own BIO.  Where the
 * socket can opt out (SO_NOSIGPIPE: the BSDs, macOS) enable sets it; on
 * Linux every OpenSSL call that can write is bracketed: SIGPIPE blocked
 * on this thread for the call, and a SIGPIPE the call raised consumed
 * before the mask is restored and reported as XTC_E_IO (see
 * ktls_sig_leave).  The bracket holds off preemption: the mask is this OS
 * thread's, so the fiber must not move or switch inside it.  The SNI
 * callback runs outside it (client_hello_cb).  close(2)
 * of the socket can raise SIGPIPE too (the kernel flushes queued
 * records): xtc_net_close brackets that (io_net.c).
 * ----------------------------------------------------------------------- */
struct ktls_sig {
	xtc_tls_t *tls;
	int      armed;
	int      pre;            /* a SIGPIPE was already pending: not ours */
#if XTC_OSSL_KTLS
	sigset_t old;
#endif
};

#if XTC_OSSL_KTLS
static int
sigpipe_pending(void)
{
	sigset_t pend;
	return sigpending(&pend) == 0 && sigismember(&pend, SIGPIPE) == 1;
}
#endif

static void
ktls_sig_enter(xtc_tls_t *t, struct ktls_sig *k)
{
	k->tls = t;
	t->sig = k;
	k->armed = 0;
	k->pre = 0;
#if XTC_OSSL_KTLS
	if (t->ktls_sigpipe) {
		sigset_t pipe;
		__xtc_unsafe_enter();
		(void)sigemptyset(&pipe);
		(void)sigaddset(&pipe, SIGPIPE);
		(void)pthread_sigmask(SIG_BLOCK, &pipe, &k->old);
		/* Only a thread that already blocked it can have one queued. */
		k->pre = sigismember(&k->old, SIGPIPE) == 1 &&
		    sigpipe_pending();
		k->armed = 1;
	}
#endif
}

/*
 * Returns 1 when the call raised SIGPIPE: the peer is gone and the
 * bytes did not leave, whatever OpenSSL reported.  Checked after every
 * call, success included: the kernel TLS send path accepts plaintext
 * into an open record and returns the count even when pushing it to the
 * dead socket fails with EPIPE (the SIGPIPE is the only trace), so
 * write / sendfile / shutdown turn it into XTC_E_IO.  The handshake and
 * read keep OpenSSL's verdict (it ignores an EPIPE on the TLS 1.3
 * session-ticket write; a read may have returned data).  A SIGPIPE that
 * was already pending before the call is left alone (not ours).
 */
static int
ktls_sig_leave(struct ktls_sig *k)
{
#if XTC_OSSL_KTLS
	sigset_t pipe;
	struct timespec zero = { 0, 0 };
	int saved, hit = 0;
#endif

	k->tls->sig = NULL;
#if XTC_OSSL_KTLS
	if (!k->armed)
		return 0;
	saved = errno;
	if (!k->pre && sigpipe_pending()) {
		(void)sigemptyset(&pipe);
		(void)sigaddset(&pipe, SIGPIPE);
		hit = sigtimedwait(&pipe, NULL, &zero) == SIGPIPE;
	}
	errno = saved;
	(void)pthread_sigmask(SIG_SETMASK, &k->old, NULL);
	__xtc_unsafe_leave();
	return hit;
#else
	return 0;
#endif
}

/* A kTLS call raised SIGPIPE (ktls_sig_leave): a transport failure. */
static int
tls_peer_gone(void)
{
	ERR_clear_error();
	return XTC_E_IO;
}

static int
tls_fail(xtc_tls_t *tls, int err)
{
	unsigned long e = ERR_peek_last_error();
	int rc;

	switch (err) {
	case SSL_ERROR_WANT_READ:
		tls->wants_read = 1;
		return XTC_E_AGAIN;
	case SSL_ERROR_WANT_WRITE:
		tls->wants_write = 1;
		return XTC_E_AGAIN;
	case SSL_ERROR_SYSCALL:
		/* OpenSSL 3.x reports some PROTOCOL failures as SYSCALL with
		 * an SSL-library reason on the queue -- e.g. the client that
		 * rejects the server's certificate (134 =
		 * SSL_R_CERTIFICATE_VERIFY_FAILED) on OpenSSL 3.3.  That is not
		 * a transport failure; classify it by the queued reason.  An
		 * empty queue (or a non-SSL reason) is the real EOF/reset case. */
		rc = (e != 0 && ERR_GET_LIB(e) == ERR_LIB_SSL) ? XTC_E_INTERNAL
		    : XTC_E_IO;
#if defined(SSL_R_UNEXPECTED_EOF_WHILE_READING)
		if (ERR_GET_LIB(e) == ERR_LIB_SSL &&
		    ERR_GET_REASON(e) == SSL_R_UNEXPECTED_EOF_WHILE_READING)
			rc = XTC_E_IO;
#endif
		break;
	case SSL_ERROR_ZERO_RETURN:
		rc = XTC_E_IO;
		break;
	default:
		rc = XTC_E_INTERNAL;
#if defined(SSL_R_UNEXPECTED_EOF_WHILE_READING)
		if (ERR_GET_LIB(e) == ERR_LIB_SSL &&
		    ERR_GET_REASON(e) == SSL_R_UNEXPECTED_EOF_WHILE_READING)
			rc = XTC_E_IO;
#endif
		break;
	}
	(void)e;   /* unused when the OpenSSL lacks the EOF reason */
	ERR_clear_error();
	return rc;
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_handshake __P((xtc_tls_t *));
 *
 * Drive one step of the TLS handshake.  Returns XTC_OK when complete.
 * Returns XTC_E_AGAIN with wants_read or wants_write set when more I/O
 * is needed.  Returns XTC_E_IO if the peer or transport failed, and
 * XTC_E_INTERNAL on any other hard (protocol / verification) error.
 * ----------------------------------------------------------------------- */

int
xtc_tls_handshake(xtc_tls_t *tls)
{
	struct ktls_sig ks;
	int rc, err;

	if (tls == NULL)
		return XTC_E_INVAL;

	tls_op_begin(tls);

	ktls_sig_enter(tls, &ks);
	rc = SSL_do_handshake(tls->ssl);
	(void)ktls_sig_leave(&ks);   /* OpenSSL's verdict stands (tickets) */
	if (rc == 1)
		return XTC_OK;   /* handshake complete */

	err = SSL_get_error(tls->ssl, rc);
	return tls_fail(tls, err);
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_read  __P((xtc_tls_t *, void *, size_t, size_t *));
 * PUBLIC: int  xtc_tls_write __P((xtc_tls_t *, const void *, size_t, size_t *));
 * ----------------------------------------------------------------------- */

int
xtc_tls_read(xtc_tls_t *tls, void *buf, size_t buflen, size_t *out_n)
{
	struct ktls_sig ks;
	size_t nread;
	int    rc, err;

	if (tls == NULL || buf == NULL || out_n == NULL)
		return XTC_E_INVAL;

	*out_n           = 0;
	tls_op_begin(tls);

	ktls_sig_enter(tls, &ks);           /* a read may write an alert */
	rc = xtc_ssl_read_ex(tls->ssl, buf, buflen, &nread);
	(void)ktls_sig_leave(&ks);   /* keep data a read returned */
	if (rc == 1) {
		*out_n = nread;
		return XTC_OK;
	}

	err = SSL_get_error(tls->ssl, rc);
	if (err == SSL_ERROR_ZERO_RETURN) {
		/* Clean TLS close_notify received: treat as EOF. */
		ERR_clear_error();
		return XTC_OK;
	}
	return tls_fail(tls, err);
}

/*
 * kTLS TX: write the plaintext to the socket ourselves; the kernel cuts
 * it into records.  OpenSSL's kTLS record layer issues one write(2) per
 * 16 KiB record, and that framing, not the kernel's AES-GCM, was why a
 * kTLS xtc_tls_write ran at 0.71x of user-space TLS (measured, 32-vCPU
 * x86-64 host, bench_tls_sendfile, 256 KiB writes: 1329 MiB/s through
 * SSL_write vs 1945 MiB/s for one write of the same plaintext to the
 * kTLS socket; 1383 MiB/s when that write too was cut at 16 KiB).
 * Only when OpenSSL has nothing of its own to send first: the handshake
 * is done, no close_notify went out, no KeyUpdate is pending, and no
 * SSL_write is waiting to be retried.  The write is OpenSSL's socket
 * BIO's (write(2), inside the same SIGPIPE bracket), so a dead peer is
 * reported exactly as on the SSL_write path.
 */
static int
ktls_direct_ok(xtc_tls_t *tls)
{
#if XTC_OSSL_KTLS
	return tls->ktls && !tls->ssl_wpend &&
	    SSL_is_init_finished(tls->ssl) &&
	    (SSL_get_shutdown(tls->ssl) & SSL_SENT_SHUTDOWN) == 0 &&
	    SSL_get_key_update_type(tls->ssl) == SSL_KEY_UPDATE_NONE &&
	    BIO_get_ktls_send(SSL_get_wbio(tls->ssl));
#else
	(void)tls;
	return 0;
#endif
}

static int
ktls_direct_write(xtc_tls_t *tls, const void *buf, size_t buflen,
    size_t *out_n)
{
#if XTC_OSSL_KTLS
	struct ktls_sig ks;
	ssize_t n;
	int e;

	if (buflen > (size_t)INT_MAX)
		buflen = (size_t)INT_MAX;        /* a short count */
	ktls_sig_enter(tls, &ks);
	do {
		n = write(tls->fd, buf, buflen);
	} while (n < 0 && errno == EINTR);
	e = errno;
	if (ktls_sig_leave(&ks))
		return tls_peer_gone();
	if (n >= 0) {
		*out_n = (size_t)n;
		return XTC_OK;
	}
	if (e == EAGAIN || e == EWOULDBLOCK) {
		tls->wants_write = 1;
		return XTC_E_AGAIN;
	}
	return XTC_E_IO;
#else
	(void)tls; (void)buf; (void)buflen; (void)out_n;
	return XTC_E_NOSYS;              /* ktls_direct_ok is 0 here */
#endif
}

int
xtc_tls_write(xtc_tls_t *tls, const void *buf, size_t buflen, size_t *out_n)
{
	struct ktls_sig ks;
	size_t nwritten;
	int    rc, err;

	if (tls == NULL || buf == NULL || out_n == NULL)
		return XTC_E_INVAL;

	*out_n           = 0;
	tls_op_begin(tls);
	if (buflen > 0 && ktls_direct_ok(tls))
		return ktls_direct_write(tls, buf, buflen, out_n);

	ktls_sig_enter(tls, &ks);
	rc = xtc_ssl_write_ex(tls->ssl, buf, buflen, &nwritten);
	if (ktls_sig_leave(&ks))
		return tls_peer_gone();
	if (rc == 1) {
		tls->ssl_wpend = 0;
		*out_n = nwritten;
		return XTC_OK;
	}

	err = SSL_get_error(tls->ssl, rc);
	rc = tls_fail(tls, err);
	tls->ssl_wpend = rc == XTC_E_AGAIN;
	return rc;
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_wants_read  __P((const xtc_tls_t *));
 * PUBLIC: int  xtc_tls_wants_write __P((const xtc_tls_t *));
 * ----------------------------------------------------------------------- */

XTC_TLS_DEFINE_WANTS_ACCESSORS

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_shutdown __P((xtc_tls_t *));
 *
 * Initiate or continue the bidirectional TLS close_notify shutdown.
 *
 *   rc == 1  bidirectional shutdown complete -> XTC_OK
 *   rc == 0  our close_notify sent, peer's not yet received -> XTC_OK
 *            (caller may call again to receive peer close_notify, but
 *             the fd can also be closed now without protocol error)
 *   rc < 0   WANT_READ / WANT_WRITE -> XTC_E_AGAIN
 *            transport failure      -> XTC_E_IO
 *            anything else          -> XTC_E_INTERNAL
 * ----------------------------------------------------------------------- */

int
xtc_tls_shutdown(xtc_tls_t *tls)
{
	struct ktls_sig ks;
	int rc, err;

	if (tls == NULL)
		return XTC_E_INVAL;

	tls_op_begin(tls);

	ktls_sig_enter(tls, &ks);
	rc = SSL_shutdown(tls->ssl);
	if (ktls_sig_leave(&ks))
		return tls_peer_gone();
	if (rc >= 0)
		return XTC_OK;   /* rc==1: bidirectional; rc==0: half-done */

	err = SSL_get_error(tls->ssl, rc);
	return tls_fail(tls, err);
}

/* -------------------------------------------------------------------------
 * Kernel TLS.
 *
 * PUBLIC: int  xtc_tls_enable_ktls __P((xtc_tls_t *));
 * PUBLIC: int  xtc_tls_ktls_active __P((const xtc_tls_t *));
 * PUBLIC: int  xtc_tls_sendfile __P((xtc_tls_t *, int, int64_t, size_t, size_t *));
 * ----------------------------------------------------------------------- */

/*
 * The argument checks sit OUTSIDE the XTC_OSSL_KTLS gate on purpose: an
 * OpenSSL without kTLS (macOS Homebrew, a --no-ktls build) must still
 * answer a bad argument with XTC_E_INVAL, which is what xtc_tls.h
 * promises and what XTC_TLS_DEFINE_KTLS_STUBS gives on every other
 * backend.  Validation first, feature second.
 */
int
xtc_tls_enable_ktls(xtc_tls_t *tls)
{
#if XTC_OSSL_KTLS
	BIO *bio;
#if defined(SO_NOSIGPIPE)
	int one = 1;
#endif
#endif

	if (tls == NULL)
		return XTC_E_INVAL;
#if XTC_OSSL_KTLS
	if (tls->have_transport)
		return XTC_E_NOSYS;              /* no socket to hand the kernel */
	if (tls->ktls)
		return XTC_OK;
	if (!SSL_in_before(tls->ssl))
		return XTC_E_INVAL;              /* only before the handshake */
	if ((bio = BIO_new_socket(tls->fd, BIO_NOCLOSE)) == NULL)
		return XTC_E_NOMEM;
	SSL_set_bio(tls->ssl, bio, bio);     /* frees the fd-mode BIO */
	(void)SSL_set_options(tls->ssl, SSL_OP_ENABLE_KTLS);
	tls->ktls = 1;
	__xtc_net_ktls_seen();               /* xtc_net_close: see io_net.c */
#if defined(SO_NOSIGPIPE)
	tls->ktls_sigpipe = setsockopt(tls->fd, SOL_SOCKET, SO_NOSIGPIPE,
	    &one, sizeof one) != 0;
#else
	tls->ktls_sigpipe = 1;
#endif
	return XTC_OK;
#else
	return XTC_E_NOSYS;                  /* this OpenSSL has no kTLS */
#endif
}

int
xtc_tls_ktls_active(const xtc_tls_t *tls)
{
	int r = 0;
	if (tls == NULL || !tls->ktls)
		return 0;
#if XTC_OSSL_KTLS   /* tls->ktls is never set otherwise (BoringSSL, ...) */
	if (BIO_get_ktls_send(SSL_get_wbio(tls->ssl)))
		r |= XTC_TLS_KTLS_TX;
	if (BIO_get_ktls_recv(SSL_get_rbio(tls->ssl)))
		r |= XTC_TLS_KTLS_RX;
#endif
	return r;
}

int
xtc_tls_sendfile(xtc_tls_t *tls, int fd, int64_t off, size_t len,
    size_t *out_n)
{
#if XTC_OSSL_KTLS
	struct ktls_sig ks;
	ossl_ssize_t n;
	int err;
#endif

	if (tls == NULL || fd < 0 || off < 0 || out_n == NULL)
		return XTC_E_INVAL;
	*out_n = 0;
#if XTC_OSSL_KTLS
	if ((xtc_tls_ktls_active(tls) & XTC_TLS_KTLS_TX) == 0)
		return XTC_E_NOSYS;              /* no kernel TX: read + write */
	if (len == 0)
		return XTC_OK;
	if (len > (size_t)INT_MAX)
		len = (size_t)INT_MAX;           /* a short count, like write */
	tls_op_begin(tls);
	ktls_sig_enter(tls, &ks);
	n = SSL_sendfile(tls->ssl, fd, (off_t)off, len, 0);
	if (ktls_sig_leave(&ks))
		return tls_peer_gone();
	if (n >= 0) {
		*out_n = (size_t)n;
		return XTC_OK;
	}
	err = SSL_get_error(tls->ssl, (int)n);
	if (err == SSL_ERROR_SYSCALL && BIO_should_retry(SSL_get_wbio(tls->ssl)))
		err = SSL_ERROR_WANT_WRITE;      /* EAGAIN from sendfile */
	return tls_fail(tls, err);
#else
	(void)len;
	return XTC_E_NOSYS;
#endif
}

/* -------------------------------------------------------------------------
 * Post-handshake introspection.
 *
 * PUBLIC: const char *xtc_tls_get_version __P((const xtc_tls_t *));
 * PUBLIC: const char *xtc_tls_get_cipher __P((const xtc_tls_t *));
 * PUBLIC: int  xtc_tls_get_cipher_bits __P((const xtc_tls_t *));
 * PUBLIC: int  xtc_tls_get_alpn_selected __P((const xtc_tls_t *,
 * PUBLIC:                              const unsigned char **, unsigned int *));
 * PUBLIC: int  xtc_tls_has_peer_cert __P((const xtc_tls_t *));
 * PUBLIC: int  xtc_tls_get_peer_subject_dn __P((const xtc_tls_t *, char *, size_t));
 * PUBLIC: int  xtc_tls_get_peer_common_name __P((const xtc_tls_t *, char *, size_t));
 * PUBLIC: int  xtc_tls_get_peer_issuer_dn __P((const xtc_tls_t *, char *, size_t));
 * PUBLIC: int  xtc_tls_get_peer_serial __P((const xtc_tls_t *, char *, size_t));
 * PUBLIC: int  xtc_tls_get_server_cert_hash __P((const xtc_tls_t *,
 * PUBLIC:                              unsigned char *, size_t, size_t *));
 * ----------------------------------------------------------------------- */

const char *
xtc_tls_get_version(const xtc_tls_t *tls)
{
	return (tls != NULL && tls->ssl != NULL)
	    ? SSL_get_version(tls->ssl) : NULL;
}

const char *
xtc_tls_get_cipher(const xtc_tls_t *tls)
{
	const SSL_CIPHER *ci;
	if (tls == NULL || tls->ssl == NULL)
		return NULL;
	ci = SSL_get_current_cipher(tls->ssl);
	return ci != NULL ? SSL_CIPHER_get_name(ci) : NULL;
}

int
xtc_tls_get_cipher_bits(const xtc_tls_t *tls)
{
	const SSL_CIPHER *ci;
	int bits = 0;
	if (tls == NULL || tls->ssl == NULL)
		return 0;
	ci = SSL_get_current_cipher(tls->ssl);
	if (ci != NULL)
		(void)SSL_CIPHER_get_bits(ci, &bits);
	return bits;
}

int
xtc_tls_get_alpn_selected(const xtc_tls_t *tls,
    const unsigned char **out, unsigned int *len)
{
	if (tls == NULL || tls->ssl == NULL || out == NULL || len == NULL)
		return XTC_E_INVAL;
	*out = NULL;
	*len = 0;
	SSL_get0_alpn_selected(tls->ssl, out, len);
	return (*out != NULL && *len > 0) ? XTC_OK : XTC_E_NOTFOUND;
}

int
xtc_tls_has_peer_cert(const xtc_tls_t *tls)
{
	X509 *cert;
	if (tls == NULL || tls->ssl == NULL)
		return 0;
	if (SSL_get_verify_result(tls->ssl) != X509_V_OK)
		return 0;
	cert = SSL_get_peer_certificate(tls->ssl);
	if (cert == NULL)
		return 0;
	X509_free(cert);
	return 1;
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_get_verify_error __P((const xtc_tls_t *, long *,
 * PUBLIC:                              char *, size_t));
 * ----------------------------------------------------------------------- */
int
xtc_tls_get_verify_error(const xtc_tls_t *tls, long *x509_err,
    char *buf, size_t len)
{
	long rc;
	const char *s;

	if (tls == NULL || tls->ssl == NULL)
		return XTC_E_INVAL;
	rc = SSL_get_verify_result(tls->ssl);   /* X509_V_OK (0) == success */
	if (x509_err != NULL)
		*x509_err = rc;
	if (buf != NULL && len > 0) {
		s = X509_verify_cert_error_string(rc);
		if (s == NULL)
			s = "unknown verification error";
		(void)snprintf(buf, len, "%s", s);
	}
	return XTC_OK;
}

/*
 * Render an X509_NAME into buf as an RFC 2253 string, rejecting an
 * embedded NUL (the CVE-2009-4034 truncation class).  Returns XTC_OK,
 * XTC_E_RANGE (buf too small), XTC_E_INVAL (embedded NUL / bad args),
 * or XTC_E_INTERNAL.
 */
static int
name_to_rfc2253(const X509_NAME *nm, char *buf, size_t len)
{
	BIO *bio;
	long n;
	char *data = NULL;
	int rc = XTC_OK;

	if (nm == NULL || buf == NULL || len == 0)
		return XTC_E_INVAL;
	bio = BIO_new(BIO_s_mem());
	if (bio == NULL)
		return XTC_E_NOMEM;
	/* OpenSSL 1.1 / LibreSSL take a non-const name here; it is not
	 * written (3.0+ declare it const). */
	if (X509_NAME_print_ex(bio, (X509_NAME *)(uintptr_t)nm, 0,
	    XN_FLAG_RFC2253) < 0) {
		BIO_free(bio);
		return XTC_E_INTERNAL;
	}
	n = BIO_get_mem_data(bio, &data);
	if (n < 0 || data == NULL) {
		BIO_free(bio);
		return XTC_E_INTERNAL;
	}
	if (memchr(data, '\0', (size_t)n) != NULL)   /* embedded NUL */
		rc = XTC_E_INVAL;
	else if ((size_t)n + 1 > len)
		rc = XTC_E_RANGE;
	else {
		memcpy(buf, data, (size_t)n);
		buf[n] = '\0';
	}
	BIO_free(bio);
	return rc;
}

static int
peer_name_dn(const xtc_tls_t *tls, int issuer, char *buf, size_t len)
{
	X509 *cert;
	const X509_NAME *nm;   /* const since OpenSSL 4.0 */
	int rc;
	if (tls == NULL || tls->ssl == NULL || buf == NULL || len == 0)
		return XTC_E_INVAL;
	cert = SSL_get_peer_certificate(tls->ssl);
	if (cert == NULL)
		return XTC_E_NOTFOUND;
	nm = issuer ? X509_get_issuer_name(cert)
	            : X509_get_subject_name(cert);
	rc = name_to_rfc2253(nm, buf, len);
	X509_free(cert);
	return rc;
}

int
xtc_tls_get_peer_subject_dn(const xtc_tls_t *tls, char *buf, size_t len)
{
	return peer_name_dn(tls, 0, buf, len);
}

int
xtc_tls_get_peer_issuer_dn(const xtc_tls_t *tls, char *buf, size_t len)
{
	return peer_name_dn(tls, 1, buf, len);
}

int
xtc_tls_get_peer_common_name(const xtc_tls_t *tls, char *buf, size_t len)
{
	X509 *cert;
	const X509_NAME *nm;          /* the three are const since 4.0 */
	int idx, dlen, rc = XTC_OK;
	const X509_NAME_ENTRY *e;
	const ASN1_STRING *as;
	unsigned char *utf8 = NULL;

	if (tls == NULL || tls->ssl == NULL || buf == NULL || len == 0)
		return XTC_E_INVAL;
	cert = SSL_get_peer_certificate(tls->ssl);
	if (cert == NULL)
		return XTC_E_NOTFOUND;
	nm = X509_get_subject_name(cert);
	idx = X509_NAME_get_index_by_NID(nm, NID_commonName, -1);
	if (idx < 0) { X509_free(cert); return XTC_E_NOTFOUND; }
	e = X509_NAME_get_entry(nm, idx);
	as = X509_NAME_ENTRY_get_data(e);
	if (as == NULL) { X509_free(cert); return XTC_E_NOTFOUND; }
	dlen = ASN1_STRING_to_UTF8(&utf8, as);
	if (dlen < 0 || utf8 == NULL) { X509_free(cert); return XTC_E_INTERNAL; }
	if (memchr(utf8, '\0', (size_t)dlen) != NULL)   /* embedded NUL */
		rc = XTC_E_INVAL;
	else if ((size_t)dlen + 1 > len)
		rc = XTC_E_RANGE;
	else {
		memcpy(buf, utf8, (size_t)dlen);
		buf[dlen] = '\0';
	}
	OPENSSL_free(utf8);
	X509_free(cert);
	return rc;
}

int
xtc_tls_get_peer_serial(const xtc_tls_t *tls, char *buf, size_t len)
{
	X509 *cert;
	ASN1_INTEGER *ai;
	BIGNUM *bn;
	char *dec;
	int rc = XTC_OK;

	if (tls == NULL || tls->ssl == NULL || buf == NULL || len == 0)
		return XTC_E_INVAL;
	cert = SSL_get_peer_certificate(tls->ssl);
	if (cert == NULL)
		return XTC_E_NOTFOUND;
	ai = X509_get_serialNumber(cert);
	bn = (ai != NULL) ? ASN1_INTEGER_to_BN(ai, NULL) : NULL;
	if (bn == NULL) { X509_free(cert); return XTC_E_INTERNAL; }
	dec = BN_bn2dec(bn);
	if (dec == NULL) { BN_free(bn); X509_free(cert); return XTC_E_INTERNAL; }
	if (strlen(dec) + 1 > len)
		rc = XTC_E_RANGE;
	else
		memcpy(buf, dec, strlen(dec) + 1);
	OPENSSL_free(dec);
	BN_free(bn);
	X509_free(cert);
	return rc;
}

int
xtc_tls_get_server_cert_hash(const xtc_tls_t *tls,
    unsigned char *buf, size_t buflen, size_t *out_len)
{
	X509 *cert;
	const EVP_MD *md;
	int sig_nid = 0, md_nid = 0;
	unsigned int dlen = 0;

	if (tls == NULL || tls->ssl == NULL || buf == NULL || out_len == NULL)
		return XTC_E_INVAL;
	/*
	 * The LOCAL certificate: tls-server-end-point binds to the cert
	 * the server presented, which on the server side is our own cert
	 * and on the client side is the peer's.
	 */
	if (tls->ctx != NULL && tls->ctx->role == XTC_TLS_SERVER) {
		cert = SSL_get_certificate(tls->ssl);
		if (cert != NULL)
			X509_up_ref(cert);
	} else {
		cert = SSL_get_peer_certificate(tls->ssl);
	}
	if (cert == NULL)
		return XTC_E_NOTFOUND;

	/*
	 * RFC 5929 tls-server-end-point: hash with the certificate's
	 * signature-algorithm digest, EXCEPT MD5 or SHA-1 are upgraded to
	 * SHA-256.  Fall back to SHA-256 if the signature digest is unknown.
	 *
	 * Prefer X509_get_signature_info() (OpenSSL 1.1.1+): it resolves the
	 * TRUE digest even for RSASSA-PSS, whose digest lives in the
	 * algorithm PARAMETERS -- not the signature OID -- so the portable
	 * OBJ_find_sigid_algs(X509_get_signature_nid(...)) path returns
	 * NID_undef for PSS and would wrongly fall back to SHA-256, breaking
	 * SCRAM-SHA-256-PLUS channel binding against a stock OpenSSL peer
	 * for a PSS cert whose real digest is not SHA-256.  This matches
	 * PostgreSQL's be_tls_get_certificate_hash().  On BoringSSL /
	 * LibreSSL / OpenSSL < 1.1.1 (no X509_get_signature_info) derive the
	 * digest NID from the signature-algorithm NID via OBJ_find_sigid_algs
	 * (correct for the common RSA/ECDSA-with-SHA-x certs; PSS on those
	 * backends still falls back to SHA-256, as before).
	 */
#if !defined(OPENSSL_IS_BORINGSSL) && !defined(LIBRESSL_VERSION_NUMBER) && \
    OPENSSL_VERSION_NUMBER >= 0x10101000L
	{
		int sig_md_nid = NID_undef;
		/* returns the message-digest NID (resolving PSS parameters);
		 * NID_undef for signatures that carry no fixed digest. */
		if (X509_get_signature_info(cert, &sig_md_nid, NULL, NULL, NULL)
		    == 1)
			md_nid = sig_md_nid;
		else
			md_nid = NID_undef;
	}
#else
	{
		int sig_alg_nid = X509_get_signature_nid(cert);
		if (sig_alg_nid == NID_undef ||
		    OBJ_find_sigid_algs(sig_alg_nid, &md_nid, NULL) != 1)
			md_nid = NID_undef;
	}
#endif
	sig_nid = md_nid;
	if (sig_nid == NID_undef || sig_nid == NID_md5 || sig_nid == NID_sha1)
		md = EVP_sha256();
	else
		md = EVP_get_digestbynid(sig_nid);
	if (md == NULL)
		md = EVP_sha256();

	if (buflen < (size_t)EVP_MD_size(md)) {
		X509_free(cert);
		return XTC_E_RANGE;
	}
	if (X509_digest(cert, md, buf, &dlen) != 1) {
		X509_free(cert);
		return XTC_E_INTERNAL;
	}
	*out_len = dlen;
	X509_free(cert);
	return XTC_OK;
}

#endif /* XTC_TLS_BACKEND_OPENSSL */
