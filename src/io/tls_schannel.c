/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * src/io/tls_schannel.c
 *	SChannel (Windows SSPI) TLS backend for xtc_tls.
 *
 *	Compiled into libxtc.a only when configure sets
 *	XTC_TLS_BACKEND_SCHANNEL=1 (--with-tls=schannel), which is only
 *	permitted on a Windows host.  Implements the same internal seam as
 *	tls_openssl.c via the Win32 Security Support Provider Interface
 *	(SSPI / Secur32): credential acquisition, a non-blocking handshake
 *	state machine (client and server), record-layer encrypt/decrypt
 *	for read/write, and graceful shutdown, with error mapping into
 *	XTC_E_*.
 *
 *	NOTE: This file builds on Windows (MSVC or mingw with
 *	-lsecur32 -lcrypt32).  The client handshake and its certificate
 *	check have been run by hand against public servers on Windows
 *	Server 2025; no CI job runs this backend, and the server side has
 *	not run.  See docs/tls-matrix.md for the verification status.
 *
 *	Non-blocking discipline:
 *
 *	  SChannel is a buffer transform, not a socket layer: it consumes
 *	  and produces opaque token / record buffers and the application
 *	  owns the wire I/O.  We do the wire I/O against the caller's
 *	  non-blocking fd with recv/send (Winsock).  When recv would block
 *	  (WSAEWOULDBLOCK) we set wants_read and return XTC_E_AGAIN; when a
 *	  token still needs flushing to the peer and send would block we
 *	  set wants_write.  This reproduces the OpenSSL backend's
 *	  WANT_READ / WANT_WRITE contract: the caller polls on the
 *	  indicated direction and re-drives the same call.
 *
 *	Internal struct layout (private to this file):
 *
 *	  struct xtc_tls_ctx {
 *	      xtc_tls_role_t  role;
 *	      CredHandle      cred;
 *	      int             verify_peer;
 *	  };
 *
 *	  struct xtc_tls {
 *	      xtc_tls_ctx_t  *ctx;
 *	      SOCKET          fd;
 *	      CtxtHandle      sctx;
 *	      int             have_sctx;
 *	      int             established;
 *	      SecPkgContext_StreamSizes sizes;
 *	      unsigned char  *enc;       // accumulated inbound ciphertext
 *	      size_t          enc_len, enc_cap;
 *	      unsigned char  *dec;       // leftover decrypted plaintext
 *	      size_t          dec_off, dec_len;
 *	      int             wants_read, wants_write;
 *	  };
 */

#include "xtc_int.h"
#include "xtc_tls.h"
#define XTC_TLS_NO_STRUCT   /* opaque struct here; skip the struct-dependent inline */
#include "tls_common.h"

#if defined(XTC_TLS_BACKEND_SCHANNEL)

#ifndef SECURITY_WIN32
#define SECURITY_WIN32
#endif

#include <winsock2.h>
#include <windows.h>
#include <sspi.h>
#include <schannel.h>
#include <security.h>
#include <wincrypt.h>

#include <string.h>

#define XTC_SCH_IO_BUFSZ  (16 * 1024 + 512)   /* one TLS record + headroom */

/* The SSL chain policy's "do not check the name" flag lives in
 * wininet.h and winhttp.h, which this file has no other use for. */
#ifndef SECURITY_FLAG_IGNORE_CERT_CN_INVALID
#define SECURITY_FLAG_IGNORE_CERT_CN_INVALID 0x00001000
#endif

/* -------------------------------------------------------------------------
 * Internal struct definitions.
 * ----------------------------------------------------------------------- */

struct xtc_tls_ctx {
	xtc_tls_role_t  role;
	CredHandle      cred;
	int             verify_peer;
};

struct xtc_tls {
	xtc_tls_ctx_t            *ctx;
	SOCKET                    fd;
	CtxtHandle                sctx;
	int                       have_sctx;
	int                       established;
	SecPkgContext_StreamSizes sizes;

	unsigned char            *enc;       /* inbound ciphertext buffer */
	size_t                    enc_len;
	size_t                    enc_cap;

	unsigned char            *dec;       /* decrypted plaintext spill */
	size_t                    dec_off;
	size_t                    dec_len;
	size_t                    dec_cap;

	int                       wants_read;
	int                       wants_write;

	char                     *host;      /* xtc_tls_set_hostname; NULL = none */
	int                       refused;   /* the server's certificate failed */
};

/* -------------------------------------------------------------------------
 * Non-blocking wire helpers against the caller's Winsock fd.
 *   recv_some: append available ciphertext to t->enc; XTC_E_AGAIN when
 *              the socket would block (sets wants_read).
 *   send_all:  flush len bytes; XTC_E_AGAIN when blocked (wants_write).
 * ----------------------------------------------------------------------- */

static int
ensure_enc_cap(struct xtc_tls *t, size_t need)
{
	if (t->enc_cap >= need)
		return XTC_OK;
	{
		unsigned char *p;
		size_t         cap = t->enc_cap ? t->enc_cap : XTC_SCH_IO_BUFSZ;
		int            rc;
		while (cap < need)
			cap *= 2;
		if ((rc = __os_realloc(t->enc, cap, (void **)&p)) != XTC_OK)
			return rc;
		t->enc     = p;
		t->enc_cap = cap;
	}
	return XTC_OK;
}

static int
recv_some(struct xtc_tls *t)
{
	int rc;
	int n;

	if ((rc = ensure_enc_cap(t, t->enc_len + XTC_SCH_IO_BUFSZ)) != XTC_OK)
		return rc;

	n = recv(t->fd, (char *)t->enc + t->enc_len,
	         (int)(t->enc_cap - t->enc_len), 0);
	if (n > 0) {
		t->enc_len += (size_t)n;
		return XTC_OK;
	}
	/* EOF here is always a truncation: a clean close arrives as a
	 * close_notify record (SEC_I_CONTEXT_EXPIRED), never as a bare FIN.
	 * Both it and a recv failure (reset) are peer/transport errors. */
	if (n == 0)
		return XTC_E_IO;
	if (WSAGetLastError() == WSAEWOULDBLOCK) {
		t->wants_read = 1;
		return XTC_E_AGAIN;
	}
	return XTC_E_IO;
}

static int
send_all(struct xtc_tls *t, const unsigned char *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		int n = send(t->fd, (const char *)buf + off,
		             (int)(len - off), 0);
		if (n > 0) {
			off += (size_t)n;
			continue;
		}
		if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
			t->wants_write = 1;
			return XTC_E_AGAIN;
		}
		return XTC_E_IO;   /* peer reset / transport failure */
	}
	return XTC_OK;
}

/* Drop `consumed` bytes from the front of the inbound ciphertext. */
static void
enc_consume(struct xtc_tls *t, size_t consumed)
{
	if (consumed >= t->enc_len) {
		t->enc_len = 0;
		return;
	}
	memmove(t->enc, t->enc + consumed, t->enc_len - consumed);
	t->enc_len -= consumed;
}

/* -------------------------------------------------------------------------
 * Version mapping to the SChannel grbitEnabledProtocols mask.
 * ----------------------------------------------------------------------- */

static DWORD
proto_mask(xtc_tls_role_t role, int min_v, int max_v)
{
	DWORD m = 0;
	int   want12 = 1, want13 = 1;

	if (min_v == XTC_TLS_VER_13)
		want12 = 0;
	if (max_v == XTC_TLS_VER_12)
		want13 = 0;

	if (role == XTC_TLS_SERVER) {
		if (want12) m |= SP_PROT_TLS1_2_SERVER;
#ifdef SP_PROT_TLS1_3_SERVER
		if (want13) m |= SP_PROT_TLS1_3_SERVER;
#endif
	} else {
		if (want12) m |= SP_PROT_TLS1_2_CLIENT;
#ifdef SP_PROT_TLS1_3_CLIENT
		if (want13) m |= SP_PROT_TLS1_3_CLIENT;
#endif
	}
	return m;
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_ctx_create __P((xtc_tls_role_t,
 * PUBLIC:                              const xtc_tls_opts_t *,
 * PUBLIC:                              xtc_tls_ctx_t **));
 * PUBLIC: void xtc_tls_ctx_destroy __P((xtc_tls_ctx_t *));
 * ----------------------------------------------------------------------- */

/* Effective peer-verification mode; keep in sync with tls_openssl.c. */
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

int
xtc_tls_ctx_create(xtc_tls_role_t role,
                   const xtc_tls_opts_t *opts,
                   xtc_tls_ctx_t **out)
{
	xtc_tls_opts_t        opts_full;
	struct xtc_tls_ctx *c;
	SCHANNEL_CRED       sc;
	TimeStamp           ts;
	SECURITY_STATUS     ss;
	unsigned long       direction;
	int                 rc;

	if (out == NULL)
		return XTC_E_INVAL;
	*out = NULL;
	if ((rc = __xtc_tls_opts_in(&opts, &opts_full)) != XTC_OK)
		return rc;

	if ((rc = __os_calloc(1, sizeof(*c), (void **)&c)) != XTC_OK)
		return rc;

	c->role        = role;
	/* Session resumption (2.5): SChannel runs its own session cache and
	 * offers neither a cache-size knob nor a loadable ticket key, so
	 * either knob is XTC_E_NOSYS here rather than silently ignored
	 * (report 29.5's rule). */
	if ((rc = xtc_tls_resumption_nosys(opts, 1, 1)) != XTC_OK) {
		__os_free(c);
		return rc;
	}
	/* The same resolution as every other backend (see resolve_verify):
	 * verify_peer_mode wins, then legacy verify_peer, then the ROLE
	 * default -- a CLIENT verifies.  Before 1.51 SChannel read only the
	 * legacy int, so a zeroed opts on Windows still verified nothing
	 * after 1.50 made the other backends secure by default. */
	c->verify_peer = resolve_verify(role, opts) != XTC_TLS_VERIFY_NONE;

	memset(&sc, 0, sizeof(sc));
	sc.dwVersion = SCHANNEL_CRED_VERSION;
	sc.grbitEnabledProtocols = proto_mask(role,
	    opts ? opts->min_version : 0,
	    opts ? opts->max_version : 0);

	/*
	 * Certificate selection (server) and CA-store handling are
	 * normally configured by enumerating the Windows certificate
	 * store; the file-based cert_file/key_file/ca_file inputs would
	 * be imported via CertCreateCertificateContext on a real run.
	 *
	 * A verifying client does not let SChannel validate the server:
	 * it checks the chain itself once the handshake completes
	 * (verify_server_chain).  SChannel's own validation
	 * (SCH_CRED_AUTO_CRED_VALIDATION) cannot check the chain alone:
	 * with no target name it fails every handshake with
	 * SEC_E_WRONG_PRINCIPAL, so it cannot give the chain-only check a
	 * client with no xtc_tls_set_hostname name asks for.
	 */
	if (!c->verify_peer)
		sc.dwFlags |= SCH_CRED_MANUAL_CRED_VALIDATION |
		              SCH_CRED_NO_DEFAULT_CREDS;
	else if (role == XTC_TLS_CLIENT)
		sc.dwFlags |= SCH_CRED_MANUAL_CRED_VALIDATION;
	else
		sc.dwFlags |= SCH_CRED_AUTO_CRED_VALIDATION;

	direction = (role == XTC_TLS_SERVER)
	    ? SECPKG_CRED_INBOUND
	    : SECPKG_CRED_OUTBOUND;

	ss = AcquireCredentialsHandleA(NULL, (LPSTR)UNISP_NAME_A, direction,
	                               NULL, &sc, NULL, NULL, &c->cred, &ts);
	if (ss != SEC_E_OK) {
		__os_free(c);
		return XTC_E_INTERNAL;
	}

	*out = c;
	return XTC_OK;
}

void
xtc_tls_ctx_destroy(xtc_tls_ctx_t *ctx)
{
	if (ctx == NULL)
		return;
	FreeCredentialsHandle(&ctx->cred);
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

	t->ctx = ctx;
	t->fd  = (SOCKET)fd;

	if ((rc = __xtc_tls_fd_bind(fd, t)) != XTC_OK) {
		xtc_tls_destroy(t);
		return rc;
	}
	*out = t;
	return XTC_OK;
}

/* SNI context-selection callback + custom transport: not supported on
 * this backend (see the OpenSSL backend for the full implementation).
 * Uniform API -> XTC_E_NOSYS, matching the accessor stubs. */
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
 * Client SNI and the RFC 6125 name check.  The name is kept here and
 * handed to every InitializeSecurityContext call of the handshake as
 * its pszTargetName, which SChannel sends in the ClientHello's
 * server_name extension; with no name it sends none.  The name check
 * itself is verify_server_chain's, after the handshake: the certificate
 * must name this host, or with no name only the chain is checked.  Like
 * the other backends the name is enforced only when the context
 * verifies peers, and it must be set before the handshake starts:
 * SChannel reads it on the first call.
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
	if (tls->have_sctx)
		return XTC_E_INVAL;   /* must precede xtc_tls_handshake */
	len = name != NULL ? strlen(name) : 0;
	if (len != 0) {
		if ((rc = __os_malloc(len + 1, (void **)&copy)) != XTC_OK)
			return rc;
		memcpy(copy, name, len + 1);
	}
	if (tls->host != NULL)
		__os_free(tls->host);
	tls->host = copy;
	return XTC_OK;
}

/* PUBLIC: int __xtc_tls_fd __P((const xtc_tls_t *)); */
/* The connection's fd, -1 for a custom transport (tls_fd.c). */
int
__xtc_tls_fd(const xtc_tls_t *tls)
{
	return tls == NULL ? -1 : (int)tls->fd;
}

void
xtc_tls_destroy(xtc_tls_t *tls)
{
	if (tls == NULL)
		return;
	__xtc_tls_fd_unbind((int)tls->fd, tls);
	if (tls->have_sctx)
		DeleteSecurityContext(&tls->sctx);
	if (tls->enc != NULL)
		__os_free(tls->enc);
	if (tls->dec != NULL)
		__os_free(tls->dec);
	if (tls->host != NULL)
		__os_free(tls->host);
	__os_free(tls);
}

/*
 * The host name as the UTF-16 string the chain policy takes.  *out is
 * NULL when no name is set.
 */
static int
host_wide(const char *host, WCHAR **out)
{
	WCHAR *w;
	int    n, rc;

	*out = NULL;
	if (host == NULL)
		return XTC_OK;
	n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, host, -1,
	    NULL, 0);
	if (n <= 0)
		return XTC_E_INVAL;
	if ((rc = __os_malloc((size_t)n * sizeof(WCHAR), (void **)&w)) !=
	    XTC_OK)
		return rc;
	if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, host, -1, w,
	    n) != n) {
		__os_free(w);
		return XTC_E_INVAL;
	}
	*out = w;
	return XTC_OK;
}

/*
 * A verifying client's check of the server's certificate, run once
 * SChannel has completed the handshake (the credential asks for manual
 * validation, so SChannel checked nothing).  The chain is built from the
 * certificate and the intermediates the server sent (the certificate's
 * own store), against the default trust store, for server
 * authentication, and the SSL policy then requires a trusted root, every
 * certificate in date, and the server-auth usage; and, when
 * xtc_tls_set_hostname gave a name, that the certificate names it.  With
 * no name the policy is told to skip the name, which is the chain-only
 * check the other backends make.  Revocation is not checked, as on the
 * other backends without crl_file.
 *
 * Note that the chain engine may fetch a missing intermediate or a root
 * the store has not cached yet over the network, synchronously, as
 * SChannel's own validation would have.
 *
 * Returns XTC_OK when the certificate passes.  Any other code refuses
 * it, and the handshake then fails with XTC_E_INTERNAL, the code every
 * backend gives a failed verification.
 */
static int
verify_server_chain(struct xtc_tls *t)
{
	PCCERT_CONTEXT                   cert = NULL;
	PCCERT_CHAIN_CONTEXT             chain = NULL;
	CERT_CHAIN_PARA                  cp;
	CERT_CHAIN_POLICY_PARA           pp;
	CERT_CHAIN_POLICY_STATUS         ps;
	SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl;
	LPSTR                            usage = szOID_PKIX_KP_SERVER_AUTH;
	WCHAR                           *wname = NULL;
	int                              rc;

	if (QueryContextAttributes(&t->sctx, SECPKG_ATTR_REMOTE_CERT_CONTEXT,
	    (void *)&cert) != SEC_E_OK || cert == NULL)
		return XTC_E_INTERNAL;   /* no certificate: refuse */
	if ((rc = host_wide(t->host, &wname)) != XTC_OK)
		goto done;

	memset(&cp, 0, sizeof(cp));
	cp.cbSize = sizeof(cp);
	cp.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
	cp.RequestedUsage.Usage.cUsageIdentifier = 1;
	cp.RequestedUsage.Usage.rgpszUsageIdentifier = &usage;
	rc = XTC_E_INTERNAL;
	if (!CertGetCertificateChain(NULL, cert, NULL, cert->hCertStore, &cp,
	    0, NULL, &chain))
		goto done;

	memset(&ssl, 0, sizeof(ssl));
	ssl.cbStruct = sizeof(ssl);
	ssl.dwAuthType = AUTHTYPE_SERVER;
	ssl.fdwChecks = wname != NULL ? 0 : SECURITY_FLAG_IGNORE_CERT_CN_INVALID;
	ssl.pwszServerName = wname;
	memset(&pp, 0, sizeof(pp));
	pp.cbSize = sizeof(pp);
	pp.pvExtraPolicyPara = &ssl;
	memset(&ps, 0, sizeof(ps));
	ps.cbSize = sizeof(ps);
	if (CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain,
	    &pp, &ps) && ps.dwError == 0)
		rc = XTC_OK;
done:
	if (chain != NULL)
		CertFreeCertificateChain(chain);
	if (wname != NULL)
		__os_free(wname);
	CertFreeCertificateContext(cert);
	return rc;
}

/* -------------------------------------------------------------------------
 * Handshake state machine.
 *
 * Client: InitializeSecurityContext loop.
 * Server: AcceptSecurityContext loop.
 * Both consume inbound ciphertext (t->enc) and emit a token we must
 * flush.  SEC_I_CONTINUE_NEEDED => keep going; SEC_E_INCOMPLETE_MESSAGE
 * => read more; SEC_E_OK => handshake complete.
 * ----------------------------------------------------------------------- */

int
xtc_tls_handshake(xtc_tls_t *tls)
{
	SecBuffer        in_bufs[2], out_bufs[1];
	SecBufferDesc    in_desc, out_desc;
	SECURITY_STATUS  ss;
	unsigned long    req, attr = 0;
	TimeStamp        ts;
	int              rc;
	int              first;

	if (tls == NULL)
		return XTC_E_INVAL;

	tls->wants_read  = 0;
	tls->wants_write = 0;

	if (tls->established)
		return XTC_OK;
	if (tls->refused)
		return XTC_E_INTERNAL;

	req = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT |
	      ISC_REQ_CONFIDENTIALITY | ISC_REQ_ALLOCATE_MEMORY |
	      ISC_REQ_STREAM;
	if (tls->ctx->role == XTC_TLS_CLIENT || !tls->ctx->verify_peer)
		req |= ISC_REQ_MANUAL_CRED_VALIDATION;

	first = !tls->have_sctx;

	for (;;) {
		/* For all but the very first client token we need inbound
		 * data from the peer. */
		if (!first && tls->enc_len == 0) {
			if ((rc = recv_some(tls)) != XTC_OK)
				return rc;
		}

		in_bufs[0].BufferType = SECBUFFER_TOKEN;
		in_bufs[0].pvBuffer   = tls->enc;
		in_bufs[0].cbBuffer   = (unsigned long)tls->enc_len;
		in_bufs[1].BufferType = SECBUFFER_EMPTY;
		in_bufs[1].pvBuffer   = NULL;
		in_bufs[1].cbBuffer   = 0;
		in_desc.ulVersion = SECBUFFER_VERSION;
		in_desc.cBuffers  = 2;
		in_desc.pBuffers  = in_bufs;

		out_bufs[0].BufferType = SECBUFFER_TOKEN;
		out_bufs[0].pvBuffer   = NULL;
		out_bufs[0].cbBuffer   = 0;
		out_desc.ulVersion = SECBUFFER_VERSION;
		out_desc.cBuffers  = 1;
		out_desc.pBuffers  = out_bufs;

		if (tls->ctx->role == XTC_TLS_SERVER) {
			ss = AcceptSecurityContext(&tls->ctx->cred,
			    tls->have_sctx ? &tls->sctx : NULL,
			    (first ? NULL : &in_desc),
			    req, SECURITY_NATIVE_DREP, &tls->sctx,
			    &out_desc, &attr, &ts);
		} else {
			ss = InitializeSecurityContextA(&tls->ctx->cred,
			    tls->have_sctx ? &tls->sctx : NULL,
			    tls->host, req, 0, SECURITY_NATIVE_DREP,
			    (first ? NULL : &in_desc), 0, &tls->sctx,
			    &out_desc, &attr, &ts);
		}
		tls->have_sctx = 1;
		first = 0;

		/* Flush any token the provider produced. */
		if (out_bufs[0].cbBuffer != 0 && out_bufs[0].pvBuffer != NULL) {
			rc = send_all(tls, out_bufs[0].pvBuffer,
			              out_bufs[0].cbBuffer);
			FreeContextBuffer(out_bufs[0].pvBuffer);
			if (rc != XTC_OK)
				return rc;
		}

		/* The provider may have left trailing bytes unprocessed. */
		if (in_bufs[1].BufferType == SECBUFFER_EXTRA) {
			enc_consume(tls,
			    tls->enc_len - in_bufs[1].cbBuffer);
		} else if (ss != SEC_E_INCOMPLETE_MESSAGE) {
			tls->enc_len = 0;
		}

		switch (ss) {
		case SEC_E_OK:
			if (tls->ctx->role == XTC_TLS_CLIENT &&
			    tls->ctx->verify_peer &&
			    verify_server_chain(tls) != XTC_OK) {
				tls->refused = 1;
				return XTC_E_INTERNAL;
			}
			if (QueryContextAttributes(&tls->sctx,
			    SECPKG_ATTR_STREAM_SIZES, &tls->sizes) != SEC_E_OK)
				return XTC_E_INTERNAL;
			tls->established = 1;
			return XTC_OK;
		case SEC_I_CONTINUE_NEEDED:
			continue;            /* another round trip */
		case SEC_E_INCOMPLETE_MESSAGE:
			if ((rc = recv_some(tls)) != XTC_OK)
				return rc;
			continue;
		default:
			return XTC_E_INTERNAL;
		}
	}
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_read  __P((xtc_tls_t *, void *, size_t, size_t *));
 * ----------------------------------------------------------------------- */

int
xtc_tls_read(xtc_tls_t *tls, void *buf, size_t buflen, size_t *out_n)
{
	SecBuffer        bufs[4];
	SecBufferDesc    desc;
	SECURITY_STATUS  ss;
	int              rc;
	size_t           i;

	if (tls == NULL || buf == NULL || out_n == NULL)
		return XTC_E_INVAL;

	*out_n           = 0;
	tls->wants_read  = 0;
	tls->wants_write = 0;
	/* No data moves before the handshake completes, nor after a
	 * refused certificate, whose SChannel context is complete. */
	if (!tls->established)
		return XTC_E_INTERNAL;

	/* Serve any leftover plaintext from a prior DecryptMessage first. */
	if (tls->dec_len > tls->dec_off) {
		size_t avail = tls->dec_len - tls->dec_off;
		size_t n     = avail < buflen ? avail : buflen;
		memcpy(buf, tls->dec + tls->dec_off, n);
		tls->dec_off += n;
		*out_n = n;
		return XTC_OK;
	}

	for (;;) {
		if (tls->enc_len == 0) {
			if ((rc = recv_some(tls)) != XTC_OK)
				return rc;
		}

		bufs[0].BufferType = SECBUFFER_DATA;
		bufs[0].pvBuffer   = tls->enc;
		bufs[0].cbBuffer   = (unsigned long)tls->enc_len;
		for (i = 1; i < 4; i++) {
			bufs[i].BufferType = SECBUFFER_EMPTY;
			bufs[i].pvBuffer   = NULL;
			bufs[i].cbBuffer   = 0;
		}
		desc.ulVersion = SECBUFFER_VERSION;
		desc.cBuffers  = 4;
		desc.pBuffers  = bufs;

		ss = DecryptMessage(&tls->sctx, &desc, 0, NULL);
		if (ss == SEC_E_INCOMPLETE_MESSAGE) {
			if ((rc = recv_some(tls)) != XTC_OK)
				return rc;
			continue;
		}
		if (ss == SEC_I_CONTEXT_EXPIRED) {
			/* Peer sent close_notify: clean EOF. */
			tls->enc_len = 0;
			*out_n = 0;
			return XTC_OK;
		}
		if (ss != SEC_E_OK && ss != SEC_I_RENEGOTIATE)
			return XTC_E_INTERNAL;

		/* Locate the decrypted DATA buffer and any EXTRA tail. */
		{
			SecBuffer *data = NULL, *extra = NULL;
			size_t     consumed = tls->enc_len;
			for (i = 1; i < 4; i++) {
				if (bufs[i].BufferType == SECBUFFER_DATA &&
				    data == NULL)
					data = &bufs[i];
				else if (bufs[i].BufferType == SECBUFFER_EXTRA)
					extra = &bufs[i];
			}
			if (extra != NULL)
				consumed = tls->enc_len - extra->cbBuffer;

			if (data != NULL && data->cbBuffer > 0) {
				size_t avail = data->cbBuffer;
				size_t n     = avail < buflen ? avail : buflen;
				memcpy(buf, data->pvBuffer, n);
				*out_n = n;

				/* Stash the remainder for the next read. */
				if (avail > n) {
					size_t rem = avail - n;
					if (rem > tls->dec_cap) {
						unsigned char *p;
						if (__os_realloc(tls->dec, rem,
						    (void **)&p) != XTC_OK)
							return XTC_E_NOMEM;
						tls->dec     = p;
						tls->dec_cap = rem;
					}
					memcpy(tls->dec,
					    (unsigned char *)data->pvBuffer + n,
					    rem);
					tls->dec_off = 0;
					tls->dec_len = rem;
				}
			}
			enc_consume(tls, consumed);
			return XTC_OK;
		}
	}
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_write __P((xtc_tls_t *, const void *, size_t, size_t *));
 * ----------------------------------------------------------------------- */

int
xtc_tls_write(xtc_tls_t *tls, const void *buf, size_t buflen, size_t *out_n)
{
	SecBuffer        bufs[4];
	SecBufferDesc    desc;
	SECURITY_STATUS  ss;
	unsigned char   *rec;
	unsigned long    plain;
	int              rc;

	if (tls == NULL || buf == NULL || out_n == NULL)
		return XTC_E_INVAL;

	*out_n           = 0;
	tls->wants_read  = 0;
	tls->wants_write = 0;
	if (!tls->established)
		return XTC_E_INTERNAL;   /* as in xtc_tls_read */

	/* Cap one EncryptMessage to the negotiated maximum record body. */
	plain = (unsigned long)buflen;
	if (plain > tls->sizes.cbMaximumMessage)
		plain = tls->sizes.cbMaximumMessage;

	{
		size_t total = tls->sizes.cbHeader + plain +
		               tls->sizes.cbTrailer;
		if ((rc = __os_malloc(total, (void **)&rec)) != XTC_OK)
			return rc;
	}

	memcpy(rec + tls->sizes.cbHeader, buf, plain);

	bufs[0].BufferType = SECBUFFER_STREAM_HEADER;
	bufs[0].pvBuffer   = rec;
	bufs[0].cbBuffer   = tls->sizes.cbHeader;
	bufs[1].BufferType = SECBUFFER_DATA;
	bufs[1].pvBuffer   = rec + tls->sizes.cbHeader;
	bufs[1].cbBuffer   = plain;
	bufs[2].BufferType = SECBUFFER_STREAM_TRAILER;
	bufs[2].pvBuffer   = rec + tls->sizes.cbHeader + plain;
	bufs[2].cbBuffer   = tls->sizes.cbTrailer;
	bufs[3].BufferType = SECBUFFER_EMPTY;
	bufs[3].pvBuffer   = NULL;
	bufs[3].cbBuffer   = 0;
	desc.ulVersion = SECBUFFER_VERSION;
	desc.cBuffers  = 4;
	desc.pBuffers  = bufs;

	ss = EncryptMessage(&tls->sctx, 0, &desc, 0);
	if (ss != SEC_E_OK) {
		__os_free(rec);
		return XTC_E_INTERNAL;
	}

	rc = send_all(tls, rec,
	    bufs[0].cbBuffer + bufs[1].cbBuffer + bufs[2].cbBuffer);
	__os_free(rec);
	if (rc != XTC_OK)
		return rc;

	*out_n = plain;
	return XTC_OK;
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_wants_read  __P((const xtc_tls_t *));
 * PUBLIC: int  xtc_tls_wants_write __P((const xtc_tls_t *));
 * ----------------------------------------------------------------------- */

int
xtc_tls_wants_read(const xtc_tls_t *tls)
{
	if (tls == NULL)
		return 0;
	return tls->wants_read;
}

int
xtc_tls_wants_write(const xtc_tls_t *tls)
{
	if (tls == NULL)
		return 0;
	return tls->wants_write;
}

/* -------------------------------------------------------------------------
 * PUBLIC: int  xtc_tls_shutdown __P((xtc_tls_t *));
 *
 * Signals SCHANNEL_SHUTDOWN to the provider, then runs one
 * InitializeSecurityContext / AcceptSecurityContext pass to produce the
 * close_notify token and flushes it.
 * ----------------------------------------------------------------------- */

int
xtc_tls_shutdown(xtc_tls_t *tls)
{
	SecBuffer        buf;
	SecBufferDesc    desc;
	SECURITY_STATUS  ss;
	DWORD            shut = SCHANNEL_SHUTDOWN;
	SecBuffer        out_bufs[1];
	SecBufferDesc    out_desc;
	unsigned long    req, attr = 0;
	TimeStamp        ts;
	int              rc;

	if (tls == NULL)
		return XTC_E_INVAL;

	tls->wants_read  = 0;
	tls->wants_write = 0;

	if (!tls->have_sctx)
		return XTC_OK;

	buf.BufferType = SECBUFFER_TOKEN;
	buf.pvBuffer   = &shut;
	buf.cbBuffer   = sizeof(shut);
	desc.ulVersion = SECBUFFER_VERSION;
	desc.cBuffers  = 1;
	desc.pBuffers  = &buf;

	if (ApplyControlToken(&tls->sctx, &desc) != SEC_E_OK)
		return XTC_E_INTERNAL;

	req = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT |
	      ISC_REQ_CONFIDENTIALITY | ISC_REQ_ALLOCATE_MEMORY |
	      ISC_REQ_STREAM;

	out_bufs[0].BufferType = SECBUFFER_TOKEN;
	out_bufs[0].pvBuffer   = NULL;
	out_bufs[0].cbBuffer   = 0;
	out_desc.ulVersion = SECBUFFER_VERSION;
	out_desc.cBuffers  = 1;
	out_desc.pBuffers  = out_bufs;

	if (tls->ctx->role == XTC_TLS_SERVER)
		ss = AcceptSecurityContext(&tls->ctx->cred, &tls->sctx, NULL,
		    req, SECURITY_NATIVE_DREP, &tls->sctx, &out_desc, &attr,
		    &ts);
	else
		ss = InitializeSecurityContextA(&tls->ctx->cred, &tls->sctx,
		    tls->host, req, 0, SECURITY_NATIVE_DREP, NULL, 0,
		    &tls->sctx, &out_desc, &attr, &ts);

	if (ss != SEC_E_OK && ss != SEC_I_CONTINUE_NEEDED &&
	    ss != SEC_I_CONTEXT_EXPIRED) {
		if (out_bufs[0].pvBuffer != NULL)
			FreeContextBuffer(out_bufs[0].pvBuffer);
		return XTC_E_INTERNAL;
	}

	rc = XTC_OK;
	if (out_bufs[0].cbBuffer != 0 && out_bufs[0].pvBuffer != NULL) {
		rc = send_all(tls, out_bufs[0].pvBuffer, out_bufs[0].cbBuffer);
		FreeContextBuffer(out_bufs[0].pvBuffer);
	}
	return rc;
}

XTC_TLS_DEFINE_INTROSPECT_STUBS   /* introspection not yet ported to SChannel */
XTC_TLS_DEFINE_KTLS_STUBS         /* kernel TLS: OpenSSL backend only */
/*
 * Session resumption (2.5, report 29.5).  SChannel resumes on its own:
 * it keeps a per-process (and, for the machine store, per-logon)
 * session cache and reconnects through it without the application
 * asking, so a client that connects twice to the same server may well
 * get a resumed handshake here without any of these calls.  What it
 * does NOT offer is control: no settable cache size, no ticket key to
 * load or rotate, and no way to hand one process's session to another.
 * The knobs are therefore refused in xtc_tls_ctx_create (below) rather
 * than pretended, and xtc_tls_session_reused reports 0 because
 * SChannel exposes no predicate for it: a 0 here means "cannot tell",
 * not "did not resume".  See "Backend support" in xtc_tls(3).
 */
XTC_TLS_DEFINE_RESUMPTION_STUBS

#endif /* XTC_TLS_BACKEND_SCHANNEL */
