/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * src/inc/xtc_tls.h
 *	Transport Layer Security (TLS) API for xtc.
 *
 *	Provides TLS 1.2/1.3 over xtc_io sockets with the same async,
 *	single-threaded event-loop discipline as the rest of xtc.  The
 *	implementation is backend-pluggable at configure time via
 *	--with-tls=openssl|none|auto; the public API is identical
 *	regardless of the backend selected.
 *
 *	Two opaque types:
 *	  xtc_tls_ctx_t  -- per-process context: loaded cert + key + CA bundle.
 *	  xtc_tls_t      -- per-connection state machine.
 *
 *	Usage pattern:
 *
 *	  // 1.  Create a shared context (once per server/client role):
 *	  xtc_tls_opts_t opts = { .size = sizeof(xtc_tls_opts_t),
 *	                           .cert_file = "srv.crt", .key_file = "srv.key",
 *	                           .min_version = XTC_TLS_VER_12 };
 *	  xtc_tls_ctx_t *ctx;
 *	  xtc_tls_ctx_create(XTC_TLS_SERVER, &opts, &ctx);
 *
 *	  // 2.  Wrap an accepted fd:
 *	  xtc_tls_t *tls;
 *	  xtc_tls_create(ctx, fd, &tls);
 *
 *	  // 3.  Drive the non-blocking handshake inside the event loop:
 *	  for (;;) {
 *	      int rc = xtc_tls_handshake(tls);
 *	      if (rc == XTC_OK) break;
 *	      if (rc != XTC_E_AGAIN) { break; }  // hard error: tear down
 *	      uint32_t want = xtc_tls_wants_read(tls)
 *	          ? XTC_IO_READABLE : XTC_IO_WRITABLE;
 *	      xtc_io_mod_fd(io, fd, want, tls);
 *	      // yield, await event ...
 *	  }
 *
 *	  // 4.  Encrypted I/O:
 *	  size_t n;
 *	  xtc_tls_read(tls, buf, sizeof(buf), &n);
 *	  xtc_tls_write(tls, "hello", 5, &n);
 *
 *	  // 5.  Graceful shutdown + cleanup:
 *	  xtc_tls_shutdown(tls);
 *	  xtc_tls_destroy(tls);
 *	  xtc_tls_ctx_destroy(ctx);
 *
 *	When TLS support is not compiled in (--with-tls=none), every
 *	function returns XTC_E_NOSYS; callers may test for that at
 *	runtime to skip TLS-dependent code paths.
 */

#ifndef XTC_TLS_H
#define XTC_TLS_H

#include "xtc_export.h"

#include <stddef.h>
#include <stdint.h>
#include "xtc_base.h"

/*
 * XTC_TLS_ENABLED is defined (to 1) whenever a real TLS backend is
 * compiled in -- any one of OpenSSL/LibreSSL, mbedTLS, GnuTLS, wolfSSL,
 * or SChannel.  It is NOT defined for --with-tls=none (the NOSYS
 * stubs).  Callers and tests use it to gate code that needs a working
 * handshake without caring which backend provides it.  The selecting
 * XTC_TLS_BACKEND_* macro comes from xtc_version.h (installed) or the
 * build's xtc_config.h, through xtc_base.h.
 */
#if defined(XTC_TLS_BACKEND_OPENSSL)  || \
    defined(XTC_TLS_BACKEND_MBEDTLS)  || \
    defined(XTC_TLS_BACKEND_GNUTLS)   || \
    defined(XTC_TLS_BACKEND_WOLFSSL)  || \
    defined(XTC_TLS_BACKEND_SCHANNEL)
#define XTC_TLS_ENABLED 1
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Opaque types.
 * ----------------------------------------------------------------------- */

/*
 * xtc_tls_ctx_t -- per-process (or per-vhost) TLS context.
 *
 *   Holds the loaded certificate, private key, and CA bundle.  A
 *   single context may be shared by many concurrent connections of
 *   the same role; it is internally reference-safe via immutable
 *   configuration after creation.
 */
typedef struct xtc_tls_ctx  xtc_tls_ctx_t;

/*
 * xtc_tls_t -- per-connection TLS state machine.
 *
 *   Wraps an existing file descriptor.  The fd remains owned by the
 *   caller; xtc_tls_destroy does not close it.
 */
typedef struct xtc_tls      xtc_tls_t;

/* -------------------------------------------------------------------------
 * Role.
 * ----------------------------------------------------------------------- */

typedef enum xtc_tls_role {
	XTC_TLS_SERVER = 0,   /* accept connections, present certificate */
	XTC_TLS_CLIENT = 1    /* initiate connections, verify server (default) */
} xtc_tls_role_t;

/* -------------------------------------------------------------------------
 * TLS version constants.
 * ----------------------------------------------------------------------- */

#define XTC_TLS_VER_12  0x0303   /* TLS 1.2 (RFC 5246) */
#define XTC_TLS_VER_13  0x0304   /* TLS 1.3 (RFC 8446) */

/* -------------------------------------------------------------------------
 * Peer-verification mode (tri-state).
 *
 * The legacy opts.verify_peer int is a two-state on/off.  A TLS server
 * often needs the third, middle behavior: REQUEST a client certificate
 * but still complete the handshake if the client presents none (PG's
 * default -- certificate auth is then optional, decided per-hba-line
 * after the handshake).  opts.verify_peer_mode expresses all three.
 * See the compatibility note on opts.verify_peer below.
 *
 * Resolution, identical on every backend (OpenSSL, GnuTLS, wolfSSL,
 * mbedTLS, and since 1.51 SChannel): verify_peer_mode wins when not
 * DEFAULT; else a non-zero legacy verify_peer means REQUIRE; else the ROLE
 * default -- CLIENT: REQUIRE, SERVER: NONE.  (SChannel in 1.50 read only
 * verify_peer, so a zeroed SChannel CLIENT verified nothing.)
 *
 * BEHAVIOR CHANGE: Since 1.50 a CLIENT verifies the server by default;
 * set verify_peer_mode = XTC_TLS_VERIFY_NONE to opt out.  Before 1.50 a
 * zeroed opts (or NULL opts) resolved to NONE for a CLIENT too, so it
 * accepted ANY server certificate; and the GnuTLS, wolfSSL and mbedTLS
 * backends ignored verify_peer_mode and read only verify_peer.
 *
 * On a CLIENT, REQUEST behaves as REQUIRE (a server always presents a
 * certificate).  On a SERVER: NONE does not ask for a client
 * certificate; REQUEST asks, completes the handshake when the client
 * sends none, and fails it when the client sends one that does not
 * verify against ca_file; REQUIRE also fails a client that sends none.
 * ----------------------------------------------------------------------- */

typedef enum xtc_tls_verify_mode {
	XTC_TLS_VERIFY_DEFAULT = 0,  /* legacy verify_peer, else role default */
	XTC_TLS_VERIFY_NONE,         /* do not request a peer certificate */
	XTC_TLS_VERIFY_REQUEST,      /* request; accept a handshake with none */
	XTC_TLS_VERIFY_REQUIRE       /* require a valid peer certificate */
} xtc_tls_verify_mode_t;

/* -------------------------------------------------------------------------
 * Passphrase callback for an encrypted private key.
 *
 * Mirrors OpenSSL's pem_password_cb: write up to size bytes of the
 * passphrase into buf and return the number written, or <= 0 to fail
 * (which fails key load).  userdata is opts.passphrase_userdata.  When
 * no callback is set and the key is encrypted, key load fails rather
 * than prompting interactively -- a server must never block on a tty.
 * ----------------------------------------------------------------------- */

typedef int (*xtc_tls_passphrase_fn)(char *buf, int size, void *userdata);

/* -------------------------------------------------------------------------
 * Options.
 * ----------------------------------------------------------------------- */

/*
 * xtc_tls_opts_t -- creation-time parameters for xtc_tls_ctx_create.
 *
 * All string pointers are borrowed for the duration of the
 * xtc_tls_ctx_create call only; the implementation copies any data
 * it needs before returning.
 *
 * Not every backend implements every option.  crl_file and crl_dir are
 * implemented on the OpenSSL backend only, and are XTC_E_NOSYS from
 * xtc_tls_ctx_create on the others.  The resumption options say below
 * where they are refused.  Any other option is ignored where it is not
 * implemented: cipher_list, ciphersuites_13, groups, and passphrase_cb on
 * every backend but OpenSSL (BoringSSL also ignores ciphersuites_13 and
 * groups), prefer_server_ciphers on GnuTLS, SChannel, and mbedTLS at TLS
 * 1.3, and alpn_protos and a CLIENT's cert_file on SChannel.
 *
 * Fields:
 *   cert_file    Path to the PEM certificate file.  Required for
 *                SERVER role; ignored (may be NULL) for CLIENT role
 *                unless mutual TLS is needed.
 *
 *   key_file     Path to the PEM private-key file matching cert_file.
 *                Required when cert_file is set.
 *
 *   ca_file      Path to a PEM CA bundle used for peer verification.
 *                If NULL, a verifying CLIENT uses the platform's
 *                default trust store: OpenSSL's default verify paths,
 *                GnuTLS's system trust, wolfSSL's system CA certs
 *                (when wolfSSL was built with WOLFSSL_SYS_CA_CERTS;
 *                otherwise there are no anchors and every handshake
 *                fails).  mbedTLS has no platform store: there a
 *                verifying CLIENT with ca_file NULL is refused by
 *                xtc_tls_ctx_create with XTC_E_INVAL.  A SERVER never
 *                trusts the platform store for client certificates;
 *                set ca_file to verify clients.
 *
 *   verify_peer  Legacy boolean.  Non-zero = REQUIRE (for SERVER role
 *                that enables mutual TLS: the client must present a
 *                cert).  0 = the role default (see
 *                xtc_tls_verify_mode_t): since 1.50 that is REQUIRE for
 *                a CLIENT, NONE for a SERVER.  Set
 *                verify_peer_mode = XTC_TLS_VERIFY_NONE to turn a
 *                client's verification off.
 *
 *   alpn_protos  ALPN protocol list in wire encoding:
 *                "\x02h2\x08http/1.1".  NULL disables ALPN
 *                negotiation.
 *
 *   min_version  Minimum TLS version to accept.  Use XTC_TLS_VER_12
 *                or XTC_TLS_VER_13.  0 means TLS 1.2; on OpenSSL it
 *                means the library's own default, which a system's
 *                openssl.cnf can set, and @SECLEVEL=0 in cipher_list
 *                lowers to TLS 1.0.  A GnuTLS older than 3.6.3 accepts
 *                TLS 1.0 and 1.1 whatever this is.
 *
 *   max_version  Maximum TLS version to offer.  0 means the newest the
 *                backend has (TLS 1.3; 1.2 on SChannel).  A value that
 *                is not one of the two, in either field, is
 *                XTC_E_INVAL, and so is a minimum above the maximum;
 *                OpenSSL also takes the older versions it knows.
 *
 * Additions (all optional; a zeroed addition behaves as before 1.24 --
 * except that since 1.50 a zeroed CLIENT opts verifies the server):
 *
 *   verify_peer_mode  Tri-state peer verification (see
 *                xtc_tls_verify_mode_t).  When XTC_TLS_VERIFY_DEFAULT
 *                (0), the legacy verify_peer int is used, then the
 *                role default.  Any other value takes precedence over
 *                verify_peer.
 *
 *   cipher_list       TLS 1.2 cipher list (OpenSSL SSL_CTX_set_cipher_list
 *                syntax).  NULL = backend default.
 *   ciphersuites_13   TLS 1.3 ciphersuites.  NULL = backend default.
 *   groups            Key-exchange groups / curves, e.g.
 *                "X25519:prime256v1".  NULL = backend default.
 *
 *   crl_file          PEM CRL file for revocation checking.  NULL = none.
 *   crl_dir           Hashed CRL directory.  NULL = none.  When either
 *                crl_file or crl_dir is set, full-chain CRL checking is
 *                enabled.  A resumed handshake checks no CRL: a session
 *                made before its certificate was revoked resumes until
 *                it expires, or until the context is replaced by one
 *                made after the revocation was in place.
 *
 *   prefer_server_ciphers  Non-zero: honor the server's cipher order
 *                over the client's (SSL_OP_CIPHER_SERVER_PREFERENCE).
 *
 *   passphrase_cb / passphrase_userdata  Supply the passphrase for an
 *                encrypted key_file without an interactive prompt.
 *
 *   session_tickets   Ticket lifetime in SECONDS; 0 (the default) keeps
 *                resumption off.  Non-zero makes a SERVER context issue
 *                session tickets, so a client that saved a session can
 *                resume it on a later connection and skip the full
 *                handshake, and makes a CLIENT context keep the sessions
 *                a server sends (see xtc_tls_session_get).  A ticket
 *                older than this is refused and the client falls back to
 *                a full handshake, so it bounds how long a stolen ticket
 *                is worth anything.  But on wolfSSL, and on mbedTLS at
 *                TLS 1.3, a resumed connection gets a ticket with a new
 *                lifetime, so a client that keeps coming back is never
 *                checked again.  SECURITY: read the "Session
 *                resumption" notes in xtc_tls(3) before turning this on.
 *
 *   session_cache_size  Entries in a SERVER's session-ID cache; 0 (the
 *                default) keeps it off.  This is the OTHER resumption
 *                mechanism, the one that keeps the session state on the
 *                server instead of handing it to the client in a
 *                ticket; it is per process, so it resumes only on the
 *                same process (see xtc_tls_ctx_set_ticket_keys for the
 *                shared-key alternative).  TLS 1.3 uses tickets, so this
 *                matters mainly for a TLS 1.2 peer.  A backend with no
 *                settable cache size refuses a non-zero value with
 *                XTC_E_NOSYS rather than ignoring it.
 *
 * Server hardening applied by default (no knob; a DB-server-safe posture
 * the request asked to be a documented default rather than a field):
 * TLS renegotiation is disabled, TLS compression is disabled, and the
 * moving-write-buffer mode required for correct non-blocking sends is
 * enabled.  Session tickets and the session cache are off unless
 * session_tickets / session_cache_size turn them on (they had no knob
 * through 2.4).
 */
typedef struct xtc_tls_opts {
	size_t                  size;      /* sizeof(xtc_tls_opts_t): XTC_TLS_OPTS_INIT */
	const char             *cert_file;
	const char             *key_file;
	const char             *ca_file;
	const char             *alpn_protos;
	int                     verify_peer; /* legacy on/off; see verify_peer_mode */
	xtc_tls_verify_mode_t   verify_peer_mode;
	int                     min_version;
	int                     max_version;
	const char             *cipher_list;
	const char             *ciphersuites_13;
	const char             *groups;
	const char             *crl_file;
	const char             *crl_dir;
	int                     prefer_server_ciphers;
	xtc_tls_passphrase_fn passphrase_cb;
	void                   *passphrase_userdata;
	/* Appended in 2.5.  64-bit so neither lands in tail padding. */
	int64_t                 session_tickets;     /* ticket lifetime in s; 0 = off */
	int64_t                 session_cache_size;  /* server cache entries; 0 = off */
} xtc_tls_opts_t;

/* All defaults (role-default verification, library-default ciphers). */
#define XTC_TLS_OPTS_INIT { .size = sizeof(xtc_tls_opts_t) }

/* -------------------------------------------------------------------------
 * Context lifecycle.
 * ----------------------------------------------------------------------- */

/*
 * PUBLIC: int  xtc_tls_ctx_create __P((xtc_tls_role_t,
 * PUBLIC:                              const xtc_tls_opts_t *,
 * PUBLIC:                              xtc_tls_ctx_t **));
 * PUBLIC: void xtc_tls_ctx_destroy __P((xtc_tls_ctx_t *));
 */

/*
 * xtc_tls_ctx_create --
 *	Allocate and initialise a TLS context.
 *
 *	role    SERVER or CLIENT.
 *	opts    Options struct.  May be NULL (all defaults; a CLIENT then
 *	        verifies the server against the platform trust store).
 *	out     On XTC_OK, *out points to the new context.
 *
 *	Returns:
 *	  XTC_OK        on success
 *	  XTC_E_INVAL   if out is NULL or opts contains contradictory settings,
 *	                or (mbedTLS only: no platform trust store) a
 *	                verifying CLIENT has no ca_file
 *	  XTC_E_NOMEM   on allocation failure
 *	  XTC_E_NOSYS   if TLS support was not compiled in, or opts sets
 *	                crl_file or crl_dir on a backend without them
 *
 * @context ANY
 */
XTC_API int  xtc_tls_ctx_create(xtc_tls_role_t role,
                                const xtc_tls_opts_t *opts,
                                xtc_tls_ctx_t **out);

/*
 * xtc_tls_ctx_destroy --
 *	Release all resources held by a TLS context.
 *	Must not be called while any xtc_tls_t created from it is live:
 *	live connections hold a raw pointer to the ctx (dereferenced e.g.
 *	by xtc_tls_get_server_cert_hash and xtc_tls_set_hostname), so
 *	destroying it underneath them is a use-after-free.  The ctx is NOT
 *	refcounted.  On config reload, build the NEW ctx and point new
 *	connections at it, but do NOT destroy the OLD ctx until all
 *	connections created from it have been xtc_tls_destroy()'d --
 *	retire it (e.g. to a list freed later) rather than freeing it in
 *	place.  ctx may be NULL (no-op).
 *
 * @context ANY
 */
XTC_API void xtc_tls_ctx_destroy(xtc_tls_ctx_t *ctx);

/* -------------------------------------------------------------------------
 * Session resumption (2.5; opt-in, see opts.session_tickets).
 *
 * A full TLS handshake costs a round trip and an asymmetric operation on
 * both ends.  Resumption lets a client that has connected before skip
 * most of that: the server either hands the client an encrypted TICKET
 * holding the session state, or keeps the state in its own cache under a
 * session ID.  Through 2.4 libxtc turned both off on every backend with
 * no way to opt in, so a client that did not pool its connections paid a
 * full handshake every time (davros, report 29.5: its ROADMAP kept this
 * open on libxtc).  The default is still off; opts.session_tickets and
 * opts.session_cache_size turn them on.
 *
 * SECURITY.  A ticket key encrypts session state that the client holds
 * and replays, so it is as sensitive as the private key for the sessions
 * it covers: whoever learns a ticket key can decrypt the resumption
 * secrets of every session ticketed under it, including sessions already
 * recorded off the wire.  That is the forward-secrecy caveat of tickets,
 * and it is why the key must be secret, must be rotated, and why the
 * default is off.  opts.session_tickets bounds a ticket's useful life;
 * rotating the key bounds the key's.
 *
 * PUBLIC: int  xtc_tls_ctx_set_ticket_keys __P((xtc_tls_ctx_t *, const void *, size_t));
 * PUBLIC: int  xtc_tls_session_reused __P((const xtc_tls_t *));
 * PUBLIC: int  xtc_tls_session_get __P((const xtc_tls_t *, void *, size_t, size_t *));
 * PUBLIC: int  xtc_tls_session_set __P((xtc_tls_t *, const void *, size_t));
 * ----------------------------------------------------------------------- */

/*
 * One ticket key, as xtc_tls_ctx_set_ticket_keys takes them: 16 bytes of
 * key NAME (what a server matches an arriving ticket against), then a
 * 32-byte encryption key and a 32-byte MAC key.  This is the layout
 * OpenSSL's SSL_CTX_set_tlsext_ticket_keys uses, and it is the unit on
 * every backend that implements the call; a backend whose own ticket
 * format needs less of it says which part it uses (xtc_tls(3)).
 */
#define XTC_TLS_TICKET_KEY_LEN  80

/*
 * Load the ticket keys a SERVER context encrypts and decrypts tickets
 * with, replacing whatever it had.  `keys` is one or two
 * XTC_TLS_TICKET_KEY_LEN-byte keys and `len` their total size (80 or
 * 160).  keys[0] is the CURRENT key: new tickets are encrypted with it.
 * keys[1], when present, is accepted for DECRYPT only.
 *
 * That pair is what makes a rotation seamless.  Call this again with the
 * new key first and the outgoing key second: a ticket already in a
 * client's hands still decrypts under the old key, while everything
 * issued from now on uses the new one.  The call after that drops the
 * outgoing key, at which point its tickets stop resuming and those
 * clients fall back to a full handshake.  Rotate at least as often as
 * opts.session_tickets, so a ticket's lifetime and its key's roughly
 * agree; a longer rotation period is a longer window for a leaked key.
 * NB: the two-key form is implemented on the OpenSSL backend only; the
 * others take one key (see "Backend support" in xtc_tls(3)) and return
 * XTC_E_NOSYS for a pair, because a rotation there does invalidate the
 * outgoing key's tickets and pretending otherwise would be worse than
 * saying so.
 *
 * It is also how SEVERAL SERVER PROCESSES behind one address resume each
 * other's tickets: give every process the same keys.  Without that each
 * process has its own randomly generated key (whatever the backend
 * chose) and a client that lands on a different process cannot resume.
 * The processes must also have the same verify mode, cert_file, ca_file,
 * CRL settings, cipher_list, ciphersuites_13, and groups: a session is
 * resumed only by a context that would have made the same checks, and any
 * other runs a full handshake.  What counts is what the files, and the
 * files in crl_dir, held when the context was made, not their paths.
 * The keys are secret key material: derive or distribute them the way
 * you would a private key, and never log them.  NB: bytes 0..15, the
 * key NAME, are the exception -- a server puts them in the clear in
 * every ticket it issues, so they are public the moment the context
 * serves one connection, and a key name alone discloses nothing.  Bytes
 * 16..79 (the encryption and MAC keys) are the secret, and must come
 * from a CSPRNG and never be reused across unrelated keys.
 *
 * Callable at any time, including while connections are live: a
 * handshake in flight uses whichever keys the context holds when it
 * reaches the ticket.  Returns XTC_OK; XTC_E_INVAL (ctx or keys NULL, a
 * CLIENT context, a len that is not 80 or 160, or tickets not enabled on
 * this context); XTC_E_NOSYS on a backend that cannot load an explicit
 * ticket key, or for the two-key form on a backend with one key slot,
 * or with no TLS compiled in.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_ctx_set_ticket_keys(xtc_tls_ctx_t *ctx,
                                         const void *keys, size_t len);

/*
 * Non-zero if THIS connection's handshake resumed an earlier session
 * rather than running a full one, 0 if it did not (or tls is NULL, the
 * handshake has not completed, or the backend cannot report it).
 * Meaningful after xtc_tls_handshake returns XTC_OK.  This is how a
 * caller tells resumption is actually working instead of assuming it.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_session_reused(const xtc_tls_t *tls);

/*
 * Copy this CLIENT connection's session into buf as opaque bytes, for
 * xtc_tls_session_set on a later connection to the same server.  On
 * XTC_OK *out_len is the byte count written.  Call it after the
 * handshake; with TLS 1.3 the server may send its ticket slightly after
 * the handshake completes, so a session fetched immediately can be
 * smaller or absent, and fetching it after the first read is more
 * reliable.
 *
 * The bytes are the backend's own serialization: treat them as opaque,
 * do not parse them, and do not carry them between backends or hosts of
 * different endianness.  They contain the session's resumption secret,
 * so a caller that persists them must protect them as it would a
 * credential, and should honour opts.session_tickets as their expiry.
 *
 * XTC_E_NOTFOUND when there is no session to save (no completed
 * handshake, a server connection, or resumption off); XTC_E_RANGE when
 * buf is too small (*out_len then holds the size needed); XTC_E_INVAL
 * on a NULL argument; XTC_E_NOSYS on a backend without this call.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_session_get(const xtc_tls_t *tls, void *buf,
                                 size_t buflen, size_t *out_len);

/*
 * Offer a session saved by xtc_tls_session_get on this CLIENT connection,
 * so its handshake tries to resume.  Call it after xtc_tls_create and
 * before xtc_tls_handshake.  Whether the server accepts is its decision:
 * check xtc_tls_session_reused afterwards, and expect a full handshake
 * when the ticket has expired, its key is gone, or the server does not
 * resume.
 *
 * A resumed handshake shows no certificate, so nothing in it checks the
 * server again.  The session is therefore offered only if it was saved
 * under the checks this connection would make: the same
 * xtc_tls_set_hostname name, given before or after this call, and a
 * context with the same verify mode, ca_file, CRL settings, cert_file,
 * cipher_list, ciphersuites_13, and groups.  Otherwise the call is still
 * XTC_OK and the handshake is a full one.  The platform trust store,
 * used when ca_file is NULL, and the TLS library's own configuration
 * file are not compared.
 *
 * XTC_E_INVAL (NULL / empty, a SERVER connection, the handshake already
 * started, or bytes that are not as this backend's xtc_tls_session_get
 * wrote them: cut short, damaged, or saved by 2.9.1 or earlier);
 * XTC_E_NOSYS on a backend without this call.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_session_set(xtc_tls_t *tls, const void *session,
                                 size_t len);

/* -------------------------------------------------------------------------
 * Per-connection lifecycle.
 * ----------------------------------------------------------------------- */

/*
 * PUBLIC: int  xtc_tls_create  __P((xtc_tls_ctx_t *, int, xtc_tls_t **));
 * PUBLIC: void xtc_tls_destroy __P((xtc_tls_t *));
 */

/*
 * xtc_tls_create --
 *	Wrap an existing file descriptor in a TLS state machine.
 *
 *	ctx     The context created by xtc_tls_ctx_create.
 *	fd      A non-blocking socket fd.  Ownership remains with the caller;
 *	        xtc_tls_destroy does not close fd.
 *	out     On XTC_OK, *out points to the new xtc_tls_t.
 *
 *	After this call the handshake has not yet run; call
 *	xtc_tls_handshake to drive it.  A SERVER context with no
 *	certificate still gets its connection here, and the handshake is
 *	what fails (XTC_E_INTERNAL), on every backend.
 *
 *	Returns:
 *	  XTC_OK        on success
 *	  XTC_E_INVAL   if ctx or out is NULL, or fd < 0
 *	  XTC_E_NOMEM   on allocation failure
 *	  XTC_E_NOSYS   if TLS support was not compiled in
 *	  XTC_E_RANGE   if fd >= 16777216 (the bound of xtc_tls_by_fd's
 *	                table; 2.4)
 *
 * @context ANY
 */
XTC_API int  xtc_tls_create(xtc_tls_ctx_t *ctx, int fd, xtc_tls_t **out);

/* -------------------------------------------------------------------------
 * SNI / ClientHello context-selection callback (multi-tenant servers).
 *
 * A server that presents different certificates for different requested
 * host names (SNI) registers a selection callback on the SERVER context.
 * During the handshake, after the ClientHello is parsed but before the
 * certificate is chosen, the callback fires with the requested
 * server_name (the SNI host, or NULL if the client sent none) and may
 * return a DIFFERENT, pre-created xtc_tls_ctx_t for the rest of THIS
 * handshake -- OpenSSL's SSL_CTX_set_client_hello_cb + SSL_set_SSL_CTX
 * shape.  What follows from the returned context: its certificate and
 * key, CA and verify mode, CRLs, cipher_list and ciphersuites_13, ALPN
 * list, and its min_version and max_version where they are stricter than
 * the listener's.  What stays the listener's: groups, the session cache,
 * and the lifetime of a ticket.  To resume with tickets, set
 * session_tickets on both, and call xtc_tls_ctx_set_ticket_keys on both
 * if you call it at all: the returned context's keys are then used.  A
 * session made through a swap resumes only behind a listener and a
 * context with the same settings as those two.
 *
 * Contract:
 *   - Return a pointer to one of your pre-created SERVER xtc_tls_ctx_t to
 *     swap it in for this connection, or
 *   - Return NULL (or the same ctx) to keep the current context.
 *   - The returned context MUST outlive the connection and MUST have
 *     been created with role XTC_TLS_SERVER; returning a CLIENT context
 *     or a destroyed one is undefined.
 *   - server_name points at backend-owned memory valid only for the
 *     duration of the callback; copy it if you need it later.
 *   - The callback runs on the carrier driving the handshake (the same
 *     thread as xtc_tls_handshake); it must not block.
 *
 * userdata is passed through unchanged.  Registering on a CLIENT context
 * or on a backend that cannot swap the context mid-handshake returns
 * XTC_E_NOSYS.
 * ----------------------------------------------------------------------- */

typedef xtc_tls_ctx_t *(*xtc_tls_sni_fn)(xtc_tls_t *tls,
                                           const char *server_name,
                                           void *userdata);

/*
 * PUBLIC: int  xtc_tls_ctx_set_sni_cb __P((xtc_tls_ctx_t *,
 * PUBLIC:                              xtc_tls_sni_fn, void *));
 *
 * @context ANY
 */
XTC_API int  xtc_tls_ctx_set_sni_cb(xtc_tls_ctx_t *ctx,
                                    xtc_tls_sni_fn cb, void *userdata);

/* -------------------------------------------------------------------------
 * Custom transport (caller owns recv/send instead of an fd).
 *
 * xtc_tls_create binds an fd and does its own recv/send.  A consumer that
 * must control the underlying transport -- to feed bytes it already read
 * off the socket before deciding to negotiate TLS (pushback), to weave
 * the read/write into its own interrupt / cancellation / fiber-yield
 * discipline, or to handle a platform signal window -- supplies a
 * transport instead, the same way OpenSSL's BIO lets an application own
 * the wire.  Only the TLS state machine lives in xtc_tls; every byte to
 * or from the network flows through the caller's callbacks.
 *
 * Callback contract (BIO-like):
 *   read_cb:  read up to len bytes into buf.  Return >0 = bytes read;
 *             0 = clean EOF (peer closed); XTC_E_AGAIN = would block
 *             (arm a readable watch and retry the TLS op); any other
 *             negative xtc error = hard failure.
 *   write_cb: write up to len bytes from buf.  Return >0 = bytes
 *             written; XTC_E_AGAIN = would block (arm a writable watch);
 *             other negative = hard failure.  A short write is fine.
 *   userdata: the transport's userdata, passed to both callbacks.
 *
 * A callback may yield the fiber (xtc_proc_wait_fd, xtc_proc_sleep, a
 * channel receive) while other connections run on the same thread.  The
 * backend keeps each connection's TLS error state separate across that
 * suspension (OpenSSL's error queue is per thread; it is saved before
 * the callback and restored after it), so neither connection's failure
 * is reported on the other.  A callback must not itself call xtc_tls_*
 * on the connection it serves.
 *
 * The caller retains ownership of whatever the transport wraps;
 * xtc_tls_destroy does not touch it.  There is no fd, so
 * xtc_tls_wants_read/_write still report the direction the stall is in,
 * but the caller drives its own transport readiness.
 * ----------------------------------------------------------------------- */

typedef struct xtc_tls_transport {
	size_t size;  /* sizeof(xtc_tls_transport_t): XTC_TLS_TRANSPORT_INIT */
	int  (*read_cb)(void *userdata, void *buf, size_t len);
	int  (*write_cb)(void *userdata, const void *buf, size_t len);
	void  *userdata;
} xtc_tls_transport_t;

#define XTC_TLS_TRANSPORT_INIT { .size = sizeof(xtc_tls_transport_t) }

/*
 * PUBLIC: int  xtc_tls_create_transport __P((xtc_tls_ctx_t *,
 * PUBLIC:                              const xtc_tls_transport_t *,
 * PUBLIC:                              xtc_tls_t **));
 *
 * @context ANY
 */
XTC_API int  xtc_tls_create_transport(xtc_tls_ctx_t *ctx,
                                      const xtc_tls_transport_t *transport,
                                      xtc_tls_t **out);

/* -------------------------------------------------------------------------
 * Client-side SNI / hostname (the other half of SNI).
 *
 * A CLIENT connection calls this before the handshake to send the
 * requested host in the ClientHello's SNI extension (so a multi-tenant
 * server's selection callback can pick the right certificate) and to
 * enable RFC 6125 hostname verification against the server certificate
 * (subjectAltName DNS entries, falling back to the CN where the backend
 * does): a certificate that chains to a trusted CA but names a
 * DIFFERENT host fails the handshake.  The name is only enforced when
 * the context verifies peers.  name is copied; NULL or "" clears it
 * (chain-only verification).  Must be called before the handshake
 * starts; later, with a name or NULL, it is XTC_E_INVAL.
 * Ignored (harmless) on a SERVER connection.  Implemented on the
 * OpenSSL, GnuTLS, wolfSSL and mbedTLS backends (before 1.50 only
 * OpenSSL checked the name; the others returned XTC_E_NOSYS) and since
 * 2.7 on SChannel; XTC_E_NOSYS with --with-tls=none.
 * ----------------------------------------------------------------------- */

/*
 * PUBLIC: int  xtc_tls_set_hostname __P((xtc_tls_t *, const char *));
 *
 * @context ANY
 */
XTC_API int  xtc_tls_set_hostname(xtc_tls_t *tls, const char *name);

/* -------------------------------------------------------------------------
 * Kernel TLS (zero-copy TLS): let the kernel do the record crypto.
 *
 * By default every TLS byte is encrypted / decrypted in user space and
 * copied between the application buffer, the TLS library's record
 * buffer and the socket.  With kernel TLS (Linux tls.ko, FreeBSD KTLS)
 * the library hands the session keys to the socket after the handshake,
 * xtc_tls_write / xtc_tls_read then pass plaintext straight to and from
 * the kernel, and xtc_tls_sendfile sends a file region encrypted without
 * it ever entering user space.
 *
 * xtc_tls_enable_ktls opts ONE fd-mode connection in.  Call it after
 * xtc_tls_create and before the first xtc_tls_handshake.  It returns
 * XTC_OK when the request is armed -- whether the kernel actually takes
 * over is decided at the end of the handshake (kernel support, module
 * loaded, negotiated cipher: AES-GCM / ChaCha20-Poly1305 on Linux) and
 * reported by xtc_tls_ktls_active; a connection the kernel declines
 * stays an ordinary, fully working user-space TLS connection.
 * XTC_E_NOSYS: this backend or library build has no kTLS (only the
 * OpenSSL backend implements it), or the connection uses a custom
 * transport; XTC_E_INVAL: tls is NULL or the handshake has started.
 * The connection keeps the no-SIGPIPE guarantee of fd mode (SO_NOSIGPIPE
 * where the OS has it, else SIGPIPE is held off for the duration of each
 * TLS call on the calling thread), provided the socket is closed with
 * xtc_net_close: on Linux, close(2) of a kTLS socket whose peer has gone
 * can raise SIGPIPE while the kernel flushes a queued record, and
 * xtc_net_close holds it off; a raw close(2) does not.  A write the
 * kernel accepted but could not deliver because the peer has gone is
 * reported as XTC_E_IO (the kernel itself returns the byte count).
 *
 * xtc_tls_ktls_active returns XTC_TLS_KTLS_TX and/or XTC_TLS_KTLS_RX for
 * the directions the kernel handles (0 = none, or tls NULL).  Meaningful
 * after the handshake.
 *
 * xtc_tls_sendfile sends up to len bytes of file fd starting at off over
 * the connection, encrypted by the kernel, the file pages never copied
 * to user space.  Returns XTC_OK with *out_n = bytes sent (may be < len,
 * like xtc_tls_write), XTC_E_INVAL for a NULL tls or out_n or a negative
 * fd or off, XTC_E_AGAIN (wants_write set) when the socket is
 * full, XTC_E_NOSYS when kernel TX is not active (fall back to reading
 * the file and xtc_tls_write), XTC_E_IO / XTC_E_INTERNAL like
 * xtc_tls_write.  The socket is non-blocking in fd mode, so a large len
 * returns short; loop on it.  Both calls validate their arguments BEFORE
 * the feature gate, so a build or backend without kernel TLS answers a
 * bad argument with XTC_E_INVAL rather than XTC_E_NOSYS.
 *
 * PUBLIC: int  xtc_tls_enable_ktls __P((xtc_tls_t *));
 * PUBLIC: int  xtc_tls_ktls_active __P((const xtc_tls_t *));
 * PUBLIC: int  xtc_tls_sendfile __P((xtc_tls_t *, int, int64_t, size_t, size_t *));
 * ----------------------------------------------------------------------- */
#define XTC_TLS_KTLS_TX  1
#define XTC_TLS_KTLS_RX  2

/* @context ANY */
XTC_API int  xtc_tls_enable_ktls(xtc_tls_t *tls);
/* @context ANY */
XTC_API int  xtc_tls_ktls_active(const xtc_tls_t *tls);
/* @context ANY */
XTC_API int  xtc_tls_sendfile(xtc_tls_t *tls, int fd, int64_t off,
                              size_t len, size_t *out_n);

/*
 * xtc_tls_destroy --
 *	Release per-connection TLS state.  Does not close the underlying fd,
 *	does not send close_notify -- call xtc_tls_shutdown first if a clean
 *	shutdown is needed.
 *	tls may be NULL (no-op).
 *
 * @context ANY
 */
XTC_API void xtc_tls_destroy(xtc_tls_t *tls);

/* -------------------------------------------------------------------------
 * Handshake.
 * ----------------------------------------------------------------------- */

/*
 * PUBLIC: int  xtc_tls_handshake  __P((xtc_tls_t *));
 * PUBLIC: int  xtc_tls_wants_read __P((const xtc_tls_t *));
 * PUBLIC: int  xtc_tls_wants_write __P((const xtc_tls_t *));
 */

/*
 * xtc_tls_handshake --
 *	Drive the TLS handshake state machine one step.
 *
 *	Returns:
 *	  XTC_OK        handshake complete; the connection is ready for I/O
 *	  XTC_E_AGAIN   the fd is not yet ready; poll on
 *	                  xtc_tls_wants_read  ? XTC_IO_READABLE
 *	                                      : XTC_IO_WRITABLE
 *	                and call again when the event fires
 *	  XTC_E_INVAL   tls is NULL
 *	  XTC_E_NOSYS   TLS not compiled in
 *	  XTC_E_IO      the peer or transport failed (EOF without close_notify,
 *	                reset, send/recv error); tear the connection down
 *	  (other)       backend-specific hard error; connection must be torn down
 *
 *	Complete the handshake before the first xtc_tls_read or
 *	xtc_tls_write.  On an unfinished one GnuTLS and SChannel fail those
 *	calls; the other backends run the handshake from them, with the
 *	same checks and the same errors as here.
 *
 *	For a fiber that wants the whole handshake under a deadline, see
 *	xtc_tls_handshake_deadline below.
 *
 *	Errors are per connection.  Each backend clears its per-thread error
 *	state before every handshake / read / write / shutdown call and after
 *	a failure, so one bad peer cannot fail a later call on another
 *	connection that shares the thread.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_handshake(xtc_tls_t *tls);

/*
 * PUBLIC: int  xtc_tls_handshake_deadline __P((xtc_tls_t *, int64_t));
 *
 * xtc_tls_handshake_deadline -- (2.4)
 *	Drive the whole handshake, waiting on the fd in the direction the
 *	backend asks for, until it completes or the absolute deadline
 *	deadline_ns (an xtc_clock_mono time; negative: none) passes.  On a
 *	fiber, a proc or a coroutine, the fiber parks (mail-blind: queued
 *	messages stay queued); off a fiber the thread blocks in poll(2)
 *	(POSIX; XTC_E_NOSYS on Windows).  Through 2.7 a coroutine blocked
 *	its loop thread in poll(2).
 *
 *	Returns XTC_OK, XTC_E_AGAIN when the deadline passed first (tear
 *	the connection down), XTC_E_NOSYS for a custom-transport session
 *	(no fd to wait on) or with no TLS compiled in, or the handshake's
 *	own error, as xtc_tls_handshake.
 *
 * @context FIBER
 */
XTC_API int  xtc_tls_handshake_deadline(xtc_tls_t *tls, int64_t deadline_ns);

/*
 * PUBLIC: xtc_tls_t *xtc_tls_by_fd __P((int));
 *
 * xtc_tls_by_fd -- (2.4)
 *	The session xtc_tls_create made for fd, or NULL when there is none
 *	(never created, destroyed, a custom transport, or no TLS compiled
 *	in).  For code that holds a connection's fd and needs its session,
 *	so a server does not keep its own fd -> session table.  Safe from
 *	any thread; the session's lifetime stays the caller's: a lookup
 *	racing the xtc_tls_destroy of the same session can return a
 *	pointer that is freed a moment later, so destroy only what no other
 *	writer can still reach (close the fd last, as before).
 *
 * @context ANY
 */
XTC_API xtc_tls_t *xtc_tls_by_fd(int fd);

/* -------------------------------------------------------------------------
 * Encrypted I/O.
 * ----------------------------------------------------------------------- */

/*
 * PUBLIC: int  xtc_tls_read  __P((xtc_tls_t *, void *, size_t, size_t *));
 * PUBLIC: int  xtc_tls_write __P((xtc_tls_t *, const void *, size_t, size_t *));
 */

/*
 * xtc_tls_read --
 *	Read up to buflen decrypted bytes into buf.
 *
 *	On XTC_OK, *out_n holds the number of bytes read (may be < buflen);
 *	*out_n == 0 is a clean EOF (the peer sent close_notify).
 *	On XTC_E_AGAIN the fd was not readable; *out_n is 0.
 *	On XTC_E_IO the peer closed without close_notify (truncation), reset
 *	the connection, or the transport failed.
 *	On XTC_E_INVAL tls, buf, or out_n is NULL.
 *	On XTC_E_NOSYS TLS was not compiled in.
 *	Any other negative code is a hard TLS error; tear the connection down.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_read(xtc_tls_t *tls, void *buf, size_t buflen, size_t *out_n);

/*
 * xtc_tls_write --
 *	Encrypt and write up to buflen bytes from buf.
 *
 *	On XTC_OK, *out_n holds the number of bytes consumed (may be < buflen).
 *	On XTC_E_AGAIN the fd was not writable; *out_n is 0.
 *	On XTC_E_IO the peer or transport failed (reset, closed, send error).
 *	On XTC_E_INVAL tls, buf, or out_n is NULL.
 *	On XTC_E_NOSYS TLS was not compiled in.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_write(xtc_tls_t *tls, const void *buf, size_t buflen,
                           size_t *out_n);

/* -------------------------------------------------------------------------
 * Readiness queries.
 * ----------------------------------------------------------------------- */

/*
 * xtc_tls_wants_read --
 *	Return non-zero if the most recent TLS operation stalled waiting
 *	for the underlying fd to become readable.  The caller should arm
 *	a POLLIN/XTC_IO_READABLE watch and retry.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_wants_read(const xtc_tls_t *tls);

/*
 * xtc_tls_wants_write --
 *	Return non-zero if the most recent TLS operation stalled waiting
 *	for the underlying fd to become writable.  The caller should arm
 *	a POLLOUT/XTC_IO_WRITABLE watch and retry.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_wants_write(const xtc_tls_t *tls);

/* -------------------------------------------------------------------------
 * Graceful shutdown.
 * ----------------------------------------------------------------------- */

/*
 * PUBLIC: int  xtc_tls_shutdown __P((xtc_tls_t *));
 */

/*
 * xtc_tls_shutdown --
 *	Initiate or continue a TLS close_notify shutdown.
 *
 *	Returns:
 *	  XTC_OK        shutdown complete; the underlying fd may be closed
 *	  XTC_E_AGAIN   not yet done; poll for readiness as with the handshake
 *	                and call again
 *	  XTC_E_INVAL   tls is NULL
 *	  XTC_E_NOSYS   TLS not compiled in
 *
 * @context ANY
 */
XTC_API int  xtc_tls_shutdown(xtc_tls_t *tls);

/* -------------------------------------------------------------------------
 * Post-handshake introspection.
 *
 * Valid only after xtc_tls_handshake has returned XTC_OK.  These back a
 * consumer's connection logging / statistics, certificate-based auth,
 * and SCRAM channel binding.  On an unconnected handle, a backend that
 * does not implement the accessor, or --with-tls=none, the const char *
 * getters return NULL, the int getters return 0 or XTC_E_NOSYS, and the
 * buffer-filling getters return XTC_E_NOSYS.
 * ----------------------------------------------------------------------- */

/*
 * PUBLIC: const char *xtc_tls_get_version __P((const xtc_tls_t *));
 * PUBLIC: const char *xtc_tls_get_cipher __P((const xtc_tls_t *));
 * PUBLIC: int  xtc_tls_get_cipher_bits __P((const xtc_tls_t *));
 * PUBLIC: int  xtc_tls_get_alpn_selected __P((const xtc_tls_t *,
 * PUBLIC:                              const unsigned char **, unsigned int *));
 * PUBLIC: int  xtc_tls_has_peer_cert __P((const xtc_tls_t *));
 * PUBLIC: int  xtc_tls_get_verify_error __P((const xtc_tls_t *, long *,
 * PUBLIC:                              char *, size_t));
 * PUBLIC: int  xtc_tls_get_peer_subject_dn __P((const xtc_tls_t *, char *, size_t));
 * PUBLIC: int  xtc_tls_get_peer_common_name __P((const xtc_tls_t *, char *, size_t));
 * PUBLIC: int  xtc_tls_get_peer_issuer_dn __P((const xtc_tls_t *, char *, size_t));
 * PUBLIC: int  xtc_tls_get_peer_serial __P((const xtc_tls_t *, char *, size_t));
 * PUBLIC: int  xtc_tls_get_server_cert_hash __P((const xtc_tls_t *,
 * PUBLIC:                              unsigned char *, size_t, size_t *));
 */

/* Negotiated protocol version string, e.g. "TLSv1.3".  NULL if none.
 *
 * @context ANY
 */
XTC_API const char *xtc_tls_get_version(const xtc_tls_t *tls);

/* Negotiated cipher suite name.  NULL if none.
 *
 * @context ANY
 */
XTC_API const char *xtc_tls_get_cipher(const xtc_tls_t *tls);

/* Symmetric key strength in bits of the negotiated cipher, or 0.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_get_cipher_bits(const xtc_tls_t *tls);

/*
 * ALPN protocol actually selected.  On XTC_OK *out points to the
 * selected protocol bytes (owned by the connection, valid until
 * destroy) and *len is its length.  XTC_E_NOTFOUND if none was
 * negotiated; XTC_E_INVAL on a NULL argument; XTC_E_NOSYS if
 * unsupported.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_get_alpn_selected(const xtc_tls_t *tls,
                const unsigned char **out, unsigned int *len);

/* Non-zero if the peer presented a certificate that passed verification.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_has_peer_cert(const xtc_tls_t *tls);

/*
 * Detail of the most recent peer-certificate verification result, for
 * diagnostics/log parity (e.g. PostgreSQL's verify_cb errdetail).  On
 * XTC_OK, *x509_err receives the backend verify-result code
 * (OpenSSL X509_V_*; X509_V_OK == 0 means verification succeeded) and,
 * if buf != NULL and len > 0, a human-readable reason string
 * (OpenSSL X509_verify_cert_error_string()) is written NUL-terminated
 * into buf (truncated to fit).  x509_err may be NULL if only the text
 * is wanted.  XTC_E_INVAL on a NULL tls; XTC_E_NOSYS if the backend
 * cannot report a verify result.  Note the code is per-connection and
 * only meaningful after the handshake.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_get_verify_error(const xtc_tls_t *tls, long *x509_err,
                char *buf, size_t len);

/*
 * Peer certificate subject / issuer distinguished name in RFC 2253
 * form (e.g. "CN=x,O=y"), and the subject commonName, written
 * NUL-terminated into buf.  (Note the RFC 2253 comma form; this is not
 * the legacy OpenSSL slash form "/CN=x/O=y" -- a consumer that needs
 * the slash form must reformat.)  A DN containing an embedded NUL is
 * rejected with XTC_E_INVAL (guards the CVE-2009-4034 truncation
 * class).  XTC_E_NOTFOUND if there is no peer certificate; XTC_E_RANGE
 * if buf is too small; XTC_E_NOSYS if unsupported.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_get_peer_subject_dn(const xtc_tls_t *tls, char *buf, size_t len);
XTC_API int  xtc_tls_get_peer_common_name(const xtc_tls_t *tls, char *buf, size_t len);
XTC_API int  xtc_tls_get_peer_issuer_dn(const xtc_tls_t *tls, char *buf, size_t len);

/* Peer certificate serial number as a decimal string.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_get_peer_serial(const xtc_tls_t *tls, char *buf, size_t len);

/*
 * Server-certificate hash for RFC 5929 tls-server-end-point channel
 * binding (the input SCRAM-SHA-256-PLUS needs).  Writes the hash into
 * buf; *out_len receives its length.  The digest follows RFC 5929: a
 * certificate signed with MD5 or SHA-1 is hashed with SHA-256,
 * otherwise the hash matching the certificate's signature algorithm is
 * used.  XTC_E_RANGE if buf is too small (SHA-512 needs 64 bytes),
 * XTC_E_NOTFOUND if there is no certificate, XTC_E_NOSYS if
 * unsupported.
 *
 * @context ANY
 */
XTC_API int  xtc_tls_get_server_cert_hash(const xtc_tls_t *tls,
                unsigned char *buf, size_t buflen, size_t *out_len);

/*
 * Deprecated names (docs/deprecations.md): removed in 3.0.
 */
XTC_DEPRECATED("use xtc_tls_passphrase_fn")
typedef xtc_tls_passphrase_fn xtc_tls_passphrase_cb_t;
XTC_DEPRECATED("use xtc_tls_sni_fn") typedef xtc_tls_sni_fn xtc_tls_sni_cb_t;

#ifdef __cplusplus
}
#endif

#endif /* XTC_TLS_H */
