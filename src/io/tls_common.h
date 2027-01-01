/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/io/tls_common.h
 *	Shared bits across the TLS backends (tls_openssl.c, tls_mbedtls.c,
 *	tls_gnutls.c, tls_wolfssl.c).  These backends all implement the
 *	same internal xtc_tls seam over different libraries, and several
 *	pieces were byte-identical in every one.
 *
 *	Compile-time only (static inline / macros): the project keeps no
 *	runtime vtable on the TLS read/write hot path, so this header is
 *	included directly by each backend rather than dispatched through
 *	function pointers.
 *
 *	The backend's struct xtc_tls must begin and end with the common
 *	fields this header touches:
 *
 *	    struct xtc_tls {
 *	        xtc_tls_ctx_t *ctx;     // first
 *	        int            fd;      // second
 *	        ... backend handle ...
 *	        int            wants_read;   // these two last
 *	        int            wants_write;
 *	    };
 *
 *	Only wants_read / wants_write are referenced here, by name, so the
 *	middle (the library session handle) stays private to each backend.
 */
#ifndef XTC_TLS_COMMON_H
#define XTC_TLS_COMMON_H

#include "xtc_int.h"
#include "xtc_tls.h"

/*
 * The fd -> session table behind xtc_tls_by_fd (tls_fd.c).  Every
 * backend binds the fd at the end of a successful xtc_tls_create and
 * unbinds it first thing in xtc_tls_destroy; __xtc_tls_fd is the
 * backend's own answer to "which fd", -1 for a custom transport.
 */
int __xtc_tls_fd_bind(int fd, xtc_tls_t *tls);
void __xtc_tls_fd_unbind(int fd, const xtc_tls_t *tls);
int __xtc_tls_fd(const xtc_tls_t *tls);

/*
 * xtc_tls_opts_t.alpn_protos is the ALPN list in wire form: a length
 * byte (1..255), then that many bytes, repeated, ending at the string's
 * NUL.  1 if `wire` is exactly that, 0 otherwise.  Every backend checks
 * this before it decodes or hands the list on: the decoders in the
 * mbedTLS, GnuTLS and wolfSSL backends trusted the length bytes and
 * stepped past the NUL when one overstated what was left (a heap read
 * overrun found by test/fuzz/fuzz_tls.c), and OpenSSL's server side took
 * any bytes at all.  Never reads past the NUL.
 */
static inline int
xtc_tls_alpn_wire_ok(const char *wire)
{
	size_t n = strlen(wire), off = 0;
	while (off < n) {
		size_t l = (unsigned char)wire[off];
		if (l == 0 || l > n - off - 1)
			return 0;
		off += 1 + l;
	}
	return 1;
}

/* Clear the would-block direction on a connection.  Called at the top
 * of every read / write / handshake so a fresh attempt does not report
 * a stale direction; the backend then sets wants_read / wants_write
 * directly when its native op reports it would block.  (The struct
 * xtc_tls in each backend must already be complete when this header is
 * included, since this touches the trailing wants_* fields.)
 *
 * Struct-dependent: a backend that keeps its own struct xtc_tls opaque
 * (tls_none.c, tls_schannel.c -- they define the wants accessors and
 * clear logic themselves) defines XTC_TLS_NO_STRUCT before including
 * this header to skip it and still get the struct-free stub macros. */
#ifndef XTC_TLS_NO_STRUCT
static inline void
xtc_tls_clear_wants(struct xtc_tls *tls)
{
	tls->wants_read = 0;
	tls->wants_write = 0;
}
#endif

/*
 * The wants_read / wants_write accessors are identical in every
 * backend (they just read the trailing flags), so define them once.
 * A backend includes this header after its struct xtc_tls is complete
 * and then writes XTC_TLS_DEFINE_WANTS_ACCESSORS to emit both.
 */
#define XTC_TLS_DEFINE_WANTS_ACCESSORS                                    \
	int                                                              \
	xtc_tls_wants_read(const xtc_tls_t *tls)                         \
	{                                                                \
		return tls != NULL ? tls->wants_read : 0;                \
	}                                                                \
	int                                                              \
	xtc_tls_wants_write(const xtc_tls_t *tls)                        \
	{                                                                \
		return tls != NULL ? tls->wants_write : 0;               \
	}

/*
 * Post-handshake introspection stubs.  A backend that does not (yet)
 * implement the accessors emits them with XTC_TLS_DEFINE_INTROSPECT_STUBS
 * so it still exports the full public surface (the symbol/man gates
 * require every declared xtc_tls_* to be defined by whatever single
 * backend is linked).  The const-char getters return NULL, the int
 * getters return 0 or XTC_E_NOSYS, the buffer getters XTC_E_NOSYS.  This
 * has no struct dependency, so tls_none.c can use it too.
 */
#define XTC_TLS_DEFINE_INTROSPECT_STUBS                                   \
	const char *xtc_tls_get_version(const xtc_tls_t *t)              \
	{ (void)t; return NULL; }                                        \
	const char *xtc_tls_get_cipher(const xtc_tls_t *t)               \
	{ (void)t; return NULL; }                                        \
	int xtc_tls_get_cipher_bits(const xtc_tls_t *t)                  \
	{ (void)t; return 0; }                                           \
	int xtc_tls_get_alpn_selected(const xtc_tls_t *t,                \
	    const unsigned char **o, unsigned int *l)                    \
	{ (void)t; if (o) *o = NULL; if (l) *l = 0; return XTC_E_NOSYS; }\
	int xtc_tls_has_peer_cert(const xtc_tls_t *t)                    \
	{ (void)t; return 0; }                                           \
	int xtc_tls_get_verify_error(const xtc_tls_t *t, long *e,         \
	    char *b, size_t n)                                           \
	{ (void)t; (void)e; (void)b; (void)n; return XTC_E_NOSYS; }      \
	int xtc_tls_get_peer_subject_dn(const xtc_tls_t *t, char *b, size_t n) \
	{ (void)t; (void)b; (void)n; return XTC_E_NOSYS; }               \
	int xtc_tls_get_peer_common_name(const xtc_tls_t *t, char *b, size_t n) \
	{ (void)t; (void)b; (void)n; return XTC_E_NOSYS; }               \
	int xtc_tls_get_peer_issuer_dn(const xtc_tls_t *t, char *b, size_t n) \
	{ (void)t; (void)b; (void)n; return XTC_E_NOSYS; }               \
	int xtc_tls_get_peer_serial(const xtc_tls_t *t, char *b, size_t n) \
	{ (void)t; (void)b; (void)n; return XTC_E_NOSYS; }               \
	int xtc_tls_get_server_cert_hash(const xtc_tls_t *t,             \
	    unsigned char *b, size_t n, size_t *ol)                      \
	{ (void)t; (void)b; (void)n; if (ol) *ol = 0; return XTC_E_NOSYS; }

/*
 * Kernel TLS stubs for a backend without kTLS support (every backend but
 * OpenSSL): enable and sendfile report XTC_E_NOSYS, active reports 0, so
 * a caller falls back to xtc_tls_write.  No struct dependency.
 */
#define XTC_TLS_DEFINE_KTLS_STUBS                                         \
	int xtc_tls_enable_ktls(xtc_tls_t *t)                            \
	{ return t == NULL ? XTC_E_INVAL : XTC_E_NOSYS; }                \
	int xtc_tls_ktls_active(const xtc_tls_t *t)                      \
	{ (void)t; return 0; }                                           \
	int xtc_tls_sendfile(xtc_tls_t *t, int fd, int64_t off,          \
	    size_t len, size_t *o)                                       \
	{ (void)t; (void)fd; (void)off; (void)len;                       \
	  if (o != NULL)                                                 \
	          *o = 0;                                                \
	  return XTC_E_NOSYS; }

/*
 * Session-resumption stubs for a backend that does not implement the
 * 2.5 resumption calls.  The knobs themselves are refused in that
 * backend's xtc_tls_ctx_create (report 29.5's rule: a knob a backend
 * cannot honour is XTC_E_NOSYS from the create, never silently
 * ignored), so these four only have to answer honestly: nothing was
 * resumed, and there is no session to save or offer.  No struct
 * dependency, so tls_none.c and tls_schannel.c can use it too.
 */
#define XTC_TLS_DEFINE_RESUMPTION_STUBS                                   \
	int xtc_tls_ctx_set_ticket_keys(xtc_tls_ctx_t *c,                \
	    const void *k, size_t n)                                     \
	{ (void)c; (void)k; (void)n; return XTC_E_NOSYS; }               \
	int xtc_tls_session_reused(const xtc_tls_t *t)                   \
	{ (void)t; return 0; }                                           \
	int xtc_tls_session_get(const xtc_tls_t *t, void *b, size_t n,   \
	    size_t *ol)                                                  \
	{ (void)t; (void)b; (void)n;                                     \
	  if (ol != NULL)                                                \
	          *ol = 0;                                               \
	  return XTC_E_NOSYS; }                                          \
	int xtc_tls_session_set(xtc_tls_t *t, const void *s, size_t n)   \
	{ (void)t; (void)s; (void)n; return XTC_E_NOSYS; }

/*
 * Read a caller's xtc_tls_opts_t only up to its .size (2.0 sized-struct
 * contract): copy it into the backend's full-size `*full` and repoint
 * `*opts` at the copy, so every later opts->field read is in bounds and a
 * field the caller's header lacks reads as 0 (its default).  NULL stays
 * NULL.  Used at the top of every backend's xtc_tls_ctx_create.
 */
static inline int
__xtc_tls_opts_in(const xtc_tls_opts_t **opts, xtc_tls_opts_t *full)
{
	int rc;

	if (*opts == NULL)
		return XTC_OK;
	if ((rc = __xtc_sized_in(full, NULL, sizeof *full, *opts, 0)) !=
	    XTC_OK)
		return rc;
	*opts = full;
	return XTC_OK;
}

/*
 * The version window opts asks for: min_version 0 is TLS 1.2 and
 * max_version 0 is TLS 1.3.  XTC_E_INVAL for a value xtc_tls.h does not
 * name, or a minimum above the maximum.  For the backends whose library
 * has a lower floor of its own, or would ignore a value it cannot map.
 */
static inline int
xtc_tls_version_window(const xtc_tls_opts_t *opts, int *min, int *max)
{
	*min = opts != NULL && opts->min_version != 0 ? opts->min_version
	                                              : XTC_TLS_VER_12;
	*max = opts != NULL && opts->max_version != 0 ? opts->max_version
	                                              : XTC_TLS_VER_13;
	if ((*min != XTC_TLS_VER_12 && *min != XTC_TLS_VER_13) ||
	    (*max != XTC_TLS_VER_12 && *max != XTC_TLS_VER_13))
		return XTC_E_INVAL;
	return *min <= *max ? XTC_OK : XTC_E_INVAL;
}

/*
 * The 2.5 resumption knobs a backend cannot honour.  Report 29.5's
 * rule: xtc_tls_ctx_create refuses such a knob with XTC_E_NOSYS rather
 * than ignoring it, so a caller that asked for resumption and got
 * XTC_OK really has it.  Zero (the default) is always honoured, since
 * "off" is what every backend does anyway.  `tickets` and `cache` are
 * the two fields; pass 0 for a knob the backend DOES implement.
 */
static inline int
xtc_tls_resumption_nosys(const xtc_tls_opts_t *opts, int tickets, int cache)
{
	if (opts == NULL)
		return XTC_OK;
	if (tickets && opts->session_tickets != 0)
		return XTC_E_NOSYS;
	if (cache && opts->session_cache_size != 0)
		return XTC_E_NOSYS;
	return XTC_OK;
}

#endif /* XTC_TLS_COMMON_H */
