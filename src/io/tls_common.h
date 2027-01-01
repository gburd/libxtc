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
 *	A backend that resumes sessions also holds a struct xtc_tls_offer,
 *	defined here, so it includes this header before its structs.
 */
#ifndef XTC_TLS_COMMON_H
#define XTC_TLS_COMMON_H

#include "xtc_int.h"
#include "xtc_tls.h"
#ifndef XTC_TLS_NO_STRUCT
#include "fs_int.h"      /* __xtc_fs_ns: a directory's names, sorted */
#include "os_crypto.h"   /* __os_crypto_blake3, in every build */
#include "os_sharp.h"    /* __os_rand_u64 */
#include "os_time.h"     /* __os_clock_mono */
#include "xtc_fs.h"
#include <unistd.h>      /* getpid */
#endif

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
 * directly when its native op reports it would block.  A macro, because
 * the backend's struct xtc_tls holds a struct xtc_tls_offer from this
 * header and so is not complete yet.
 *
 * A file that does not use these fields (tls_none.c, tls_schannel.c,
 * tls_fd.c) defines XTC_TLS_NO_STRUCT before including this header, to
 * skip this and the resumption helpers below. */
#ifndef XTC_TLS_NO_STRUCT
#define xtc_tls_clear_wants(tls)                                          \
	((void)((tls)->wants_read = 0, (tls)->wants_write = 0))
#endif

/* -------------------------------------------------------------------------
 * What a resumed session may be trusted for.
 *
 * A resumed handshake carries no certificate, so nothing in it checks the
 * peer again: the check that counts is the one the session was made
 * under.  Each context therefore has a trust id, a hash of what decides
 * whom it trusts and who it is, and a session is resumed only where the
 * id is the same: a server context seals the id into its sessions or its
 * ticket keys, and a client connection compares it before it offers a
 * saved session.  The cipher and group lists are in it because they
 * decide which certificates are strong enough: @SECLEVEL in OpenSSL's
 * cipher_list does, and at TLS 1.2 so does a list of groups without a
 * certificate's curve.  The id comes from the files' contents, so
 * processes with the same settings have the same one.  The platform's
 * trust store and the library's own configuration file are not in it.
 * ----------------------------------------------------------------------- */
#ifndef XTC_TLS_NO_STRUCT

#define XTC_TLS_ID_LEN XTC_CRYPTO_BLAKE3_LEN

/* id = H(id, H(data)). */
static inline void
xtc_tls_id_mix(unsigned char id[XTC_TLS_ID_LEN], const void *data, size_t len)
{
	unsigned char b[2 * XTC_TLS_ID_LEN];

	memcpy(b, id, XTC_TLS_ID_LEN);
	(void)__os_crypto_blake3(data, len, b + XTC_TLS_ID_LEN);
	(void)__os_crypto_blake3(b, sizeof b, id);
}

/*
 * Mix in the contents of a file.  Returns 0 if they cannot be had: the
 * read failed, or the path is not a regular file.  A pipe is not opened
 * at all, because its bytes are there once, for the TLS library.
 */
static inline int
xtc_tls_id_mix_file(unsigned char id[XTC_TLS_ID_LEN], const char *path)
{
	xtc_fs_stat_t st = XTC_FS_STAT_INIT;
	unsigned char buf[1024];
	int64_t off = 0;
	size_t got;
	int fd, rc;

	if (xtc_fs_stat(path, &st) != XTC_OK ||
	    st.kind != XTC_FS_KIND_REGULAR ||
	    xtc_fs_open(path, XTC_FS_READ, &fd) != XTC_OK)
		return 0;
	/* The last piece is always a short one, which marks the end. */
	do {
		rc = xtc_fs_pread(fd, buf, sizeof buf, off, &got);
		xtc_tls_id_mix(id, buf, got);
		off += (int64_t)got;
	} while (rc == XTC_OK && got == sizeof buf);
	(void)xtc_fs_close(fd);
	return rc == XTC_OK;
}

/*
 * Mix in the names and contents of a directory's files, in name order.
 * Returns 0 if the directory, or anything in it, cannot be read as a
 * file.  Every name counts, because OpenSSL takes CA certificates from a
 * CRL directory as well as CRLs.
 */
static inline int
xtc_tls_id_mix_dir(unsigned char id[XTC_TLS_ID_LEN], const char *dir)
{
	struct __xtc_fs_ns ns;
	const char *name;
	char *path;
	size_t dlen = strlen(dir), nlen;
	int i, n, ok;

	memset(&ns, 0, sizeof ns);
	ns.op = __XTC_FS_NS_DIRREAD;
	ns.path = dir;
	if ((n = __xtc_fs_ns_exec(&ns)) < 0)
		return 0;
	ok = 1;
	for (i = 0, name = ns.names; ok && i < n; i++, name += nlen + 1) {
		nlen = strlen(name);
		xtc_tls_id_mix(id, name, nlen);
		if (nlen > SIZE_MAX - 2 - dlen ||
		    __os_malloc(dlen + nlen + 2, (void **)&path) != XTC_OK) {
			ok = 0;
			break;
		}
		memcpy(path, dir, dlen);
		path[dlen] = '/';
		memcpy(path + dlen + 1, name, nlen + 1);
		ok = xtc_tls_id_mix_file(id, path);
		__os_free(path);
	}
	if (ns.names != NULL)
		__os_free(ns.names);
	return ok;
}

/*
 * Compute the trust id of a context with these options.  Call it before
 * the TLS library reads the files, and xtc_tls_trust_settle after.  All
 * zeros if the contents of a file or of crl_dir cannot be had.
 * crl_file is not in it: the one backend that reads CRLs adds those that it
 * loaded.
 */
static inline void
xtc_tls_trust_id(unsigned char id[XTC_TLS_ID_LEN], xtc_tls_verify_mode_t vm,
    const xtc_tls_opts_t *opts)
{
	const char *f[2] = { NULL, NULL };         /* files: their contents */
	const char *s[3] = { NULL, NULL, NULL };   /* lists: their text */
	const char *dir = NULL;
	unsigned char h[7];
	int i;

	if (opts != NULL) {
		f[0] = opts->cert_file;
		f[1] = opts->ca_file;
		s[0] = opts->cipher_list;
		s[1] = opts->ciphersuites_13;
		s[2] = opts->groups;
		dir = opts->crl_dir;
	}
	h[0] = (unsigned char)vm;
	for (i = 0; i < 2; i++)
		h[1 + i] = f[i] != NULL;
	for (i = 0; i < 3; i++)
		h[3 + i] = s[i] != NULL;
	h[6] = dir != NULL;
	memset(id, 0, XTC_TLS_ID_LEN);
	xtc_tls_id_mix(id, h, sizeof h);
	for (i = 0; i < 3; i++)
		if (s[i] != NULL)
			xtc_tls_id_mix(id, s[i], strlen(s[i]));
	for (i = 0; i < 2; i++)
		if (f[i] != NULL && !xtc_tls_id_mix_file(id, f[i]))
			goto unknown;
	if (dir != NULL && !xtc_tls_id_mix_dir(id, dir))
		goto unknown;
	return;
unknown:
	memset(id, 0, XTC_TLS_ID_LEN);
}

/*
 * Make id final, now that the library has read the files.  If they could
 * not be hashed, or changed while the library read them, the id might not
 * describe what was loaded, so the context gets one of its own: it still
 * resumes its own sessions, and no other context's.  crl_dir is read
 * again at each verification, so the id says what was in it when the
 * context was made.
 */
static inline void
xtc_tls_trust_settle(unsigned char id[XTC_TLS_ID_LEN],
    xtc_tls_verify_mode_t vm, const xtc_tls_opts_t *opts)
{
	static const unsigned char none[XTC_TLS_ID_LEN];
	unsigned char now[XTC_TLS_ID_LEN];
	uint64_t own[3];
	int64_t ns = 0;

	xtc_tls_trust_id(now, vm, opts);
	if (memcmp(now, id, sizeof now) == 0 &&
	    memcmp(now, none, sizeof now) != 0)
		return;
	/* The pid and the clock, because a forked child draws the same
	 * random numbers as its siblings. */
	(void)__os_clock_mono(&ns);
	own[0] = __os_rand_u64();
	own[1] = (uint64_t)ns;
	own[2] = (uint64_t)getpid();
	xtc_tls_id_mix(id, own, sizeof own);
}

/* Overwrite secret bytes, in a way the compiler may not drop. */
static inline void
xtc_tls_wipe(void *p, size_t len)
{
	volatile unsigned char *b = p;

	while (len-- > 0)
		*b++ = 0;
}

/*
 * The key a backend with no session id context seals its tickets with,
 * from one caller's key unit (xtc_tls_ctx_set_ticket_keys): contexts that
 * share the unit share the key only if they share the trust id too.
 */
#define XTC_TLS_SEAL_LEN (2 * XTC_TLS_ID_LEN)

static inline void
xtc_tls_seal_key(const unsigned char id[XTC_TLS_ID_LEN], const void *unit,
    unsigned char out[XTC_TLS_SEAL_LEN])
{
	unsigned char b[XTC_TLS_ID_LEN + XTC_TLS_TICKET_KEY_LEN + 1];

	memcpy(b, id, XTC_TLS_ID_LEN);
	memcpy(b + XTC_TLS_ID_LEN, unit, XTC_TLS_TICKET_KEY_LEN);
	b[sizeof b - 1] = 0;
	(void)__os_crypto_blake3(b, sizeof b, out);
	b[sizeof b - 1] = 1;
	(void)__os_crypto_blake3(b, sizeof b, out + XTC_TLS_ID_LEN);
	xtc_tls_wipe(b, sizeof b);
}

/*
 * A client connection's half of resumption.  xtc_tls_session_get puts a
 * tag in front of the backend's bytes: four characters that name the
 * backend (XTC_TLS_SESS_TAG, which each one defines), a hash of all that
 * follows it, and a hash of the context's trust id and the name the
 * connection checked.
 *
 * xtc_tls_session_set keeps the bytes if the first hash is right, because
 * a library may crash on a session that was cut short or damaged where it
 * was stored (GnuTLS 3.8.9 does).  They are offered when the handshake
 * starts, if the second is the one this connection would write.  Not
 * before, because xtc_tls_set_hostname may come after.
 */
#define XTC_TLS_SESS_TAG_LEN (4 + 2 * XTC_TLS_ID_LEN)

struct xtc_tls_offer {
	unsigned char  name[XTC_TLS_ID_LEN];   /* hash of the peer's name */
	unsigned char *sess;                   /* tagged bytes, or NULL */
	size_t         len;
	int            started;                /* the handshake has begun */
};

/* Record the name xtc_tls_set_hostname was given (NULL = none), which it
 * takes only before the handshake. */
static inline void
xtc_tls_offer_name(struct xtc_tls_offer *o, const char *name)
{
	memset(o->name, 0, sizeof o->name);
	if (name != NULL && name[0] != '\0')
		xtc_tls_id_mix(o->name, name, strlen(name));
}

static inline void
xtc_tls_offer_drop(struct xtc_tls_offer *o)
{
	if (o->sess == NULL)
		return;
	xtc_tls_wipe(o->sess, o->len);
	__os_free(o->sess);
	o->sess = NULL;
}

/* xtc_tls_session_set, once the connection is known to be a client's. */
static inline int
xtc_tls_offer_set(struct xtc_tls_offer *o, const void *session, size_t len)
{
	const unsigned char *p = session;
	unsigned char sum[XTC_TLS_ID_LEN], *copy;
	int rc;

	if (o->started || len <= XTC_TLS_SESS_TAG_LEN ||
	    memcmp(p, XTC_TLS_SESS_TAG, 4) != 0)
		return XTC_E_INVAL;
	(void)__os_crypto_blake3(p + 4 + sizeof sum, len - 4 - sizeof sum, sum);
	if (memcmp(p + 4, sum, sizeof sum) != 0)
		return XTC_E_INVAL;
	if ((rc = __os_malloc(len, (void **)&copy)) != XTC_OK)
		return rc;
	memcpy(copy, session, len);
	xtc_tls_offer_drop(o);
	o->sess = copy;
	o->len = len;
	return XTC_OK;
}

/* What this connection checks its peer against: the tag's second hash. */
static inline void
xtc_tls_offer_id(const struct xtc_tls_offer *o,
    const unsigned char trust[XTC_TLS_ID_LEN],
    unsigned char id[XTC_TLS_ID_LEN])
{
	memcpy(id, trust, XTC_TLS_ID_LEN);
	xtc_tls_id_mix(id, o->name, sizeof o->name);
}

/* Put the tag on a session of len bytes, tag included, whose own bytes
 * the backend has already written after it. */
static inline void
xtc_tls_offer_tag(const struct xtc_tls_offer *o,
    const unsigned char trust[XTC_TLS_ID_LEN], void *session, size_t len)
{
	unsigned char *p = session, *id = p + 4 + XTC_TLS_ID_LEN;

	memcpy(p, XTC_TLS_SESS_TAG, 4);
	xtc_tls_offer_id(o, trust, id);
	(void)__os_crypto_blake3(id, len - 4 - XTC_TLS_ID_LEN, p + 4);
}

/*
 * The backend bytes to offer, or NULL for a full handshake.  Called once,
 * before the first operation that can start the handshake (a read or a
 * write can); xtc_tls_offer_drop follows.
 */
static inline const unsigned char *
xtc_tls_offer_take(struct xtc_tls_offer *o,
    const unsigned char trust[XTC_TLS_ID_LEN], size_t *len)
{
	unsigned char id[XTC_TLS_ID_LEN];

	o->started = 1;
	if (o->sess == NULL)
		return NULL;
	xtc_tls_offer_id(o, trust, id);
	if (memcmp(id, o->sess + 4 + XTC_TLS_ID_LEN, sizeof id) != 0)
		return NULL;
	*len = o->len - XTC_TLS_SESS_TAG_LEN;
	return o->sess + XTC_TLS_SESS_TAG_LEN;
}
#endif /* !XTC_TLS_NO_STRUCT */

/*
 * The wants_read / wants_write accessors are identical in every
 * backend (they just read the trailing flags), so define them once.
 * A backend writes XTC_TLS_DEFINE_WANTS_ACCESSORS once its struct
 * xtc_tls is complete, to emit both.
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
 * backend's xtc_tls_ctx_create (xtc_tls_opts_nosys), so these four only
 * have to answer honestly: nothing was resumed, and there is no session
 * to save or offer.  No struct dependency, so tls_none.c and
 * tls_schannel.c can use it too.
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
 * The options a backend does not implement.  Each xtc_tls_ctx_create
 * names its own, and one that the caller set is XTC_E_NOSYS: an option is
 * honoured or refused, never ignored.  A new option gets a bit here and
 * in every backend that does not read it.
 */
#define XTC_TLS_NO_CIPHER_LIST    0x001u
#define XTC_TLS_NO_CIPHERSUITES   0x002u
#define XTC_TLS_NO_GROUPS         0x004u
#define XTC_TLS_NO_CRL            0x008u   /* crl_file and crl_dir */
#define XTC_TLS_NO_SERVER_ORDER   0x010u   /* prefer_server_ciphers */
#define XTC_TLS_NO_PASSPHRASE     0x020u
#define XTC_TLS_NO_ALPN           0x040u
#define XTC_TLS_NO_TICKETS        0x080u
#define XTC_TLS_NO_SESSION_CACHE  0x100u

static inline int
xtc_tls_opts_nosys(const xtc_tls_opts_t *o, unsigned int no)
{
	unsigned int set = 0;

	if (o == NULL)
		return XTC_OK;
	if (o->cipher_list != NULL)
		set |= XTC_TLS_NO_CIPHER_LIST;
	if (o->ciphersuites_13 != NULL)
		set |= XTC_TLS_NO_CIPHERSUITES;
	if (o->groups != NULL)
		set |= XTC_TLS_NO_GROUPS;
	if (o->crl_file != NULL || o->crl_dir != NULL)
		set |= XTC_TLS_NO_CRL;
	if (o->prefer_server_ciphers)
		set |= XTC_TLS_NO_SERVER_ORDER;
	if (o->passphrase_cb != NULL)
		set |= XTC_TLS_NO_PASSPHRASE;
	if (o->alpn_protos != NULL && o->alpn_protos[0] != '\0')
		set |= XTC_TLS_NO_ALPN;
	if (o->session_tickets != 0)
		set |= XTC_TLS_NO_TICKETS;
	if (o->session_cache_size != 0)
		set |= XTC_TLS_NO_SESSION_CACHE;
	return (set & no) != 0 ? XTC_E_NOSYS : XTC_OK;
}

#endif /* XTC_TLS_COMMON_H */
