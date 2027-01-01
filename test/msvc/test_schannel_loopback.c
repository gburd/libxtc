/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/msvc/test_schannel_loopback.c
 *	The SChannel backend talking to itself over loopback TCP: a server
 *	context loaded from PEM cert_file and key_file, and clients that
 *	verify it against ca_file, against the system store, and by name.
 *	Each connection's client runs on the main thread and its server on
 *	a second one, and a connection that completes echoes 64 KiB, more
 *	than one TLS record each way.
 *
 *	The certificates are made at run time with CNG (no openssl on a
 *	stock Windows host) and written to %TEMP% as PEM, the form the
 *	other backends read: "a" names a.example and 127.0.0.1, is its own
 *	CA, and is the one the server presents; "b" is another self-signed
 *	CA that did not issue it.  Every key a server context imports is
 *	persisted in the machine key store under an "xtc-tls-" name for
 *	SChannel to use; the test checks that none is left once the
 *	contexts are destroyed.
 *
 *	dist\build_msvc.bat step 4c builds this with tls_schannel.c and
 *	XTC_TLS_BACKEND_SCHANNEL, also in the default build, whose library
 *	has no TLS backend.  Exit 0 pass, 1 fail.
 */

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
#include <ncrypt.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xtc.h"
#include "xtc_tls.h"

#define ECHO_LEN  (64 * 1024)
#define WAIT_MS   10000
#define TIMED_OUT 9999   /* a step that never finished */

static int fail;

#define CHECK(cond, ...) do {                                          \
	if (!(cond)) {                                                 \
		printf("FAIL %s:%d: ", __FILE__, __LINE__);            \
		printf(__VA_ARGS__);                                   \
		printf("\n");                                          \
		fail = 1;                                              \
	}                                                              \
} while (0)

/* -------------------------------------------------------------------------
 * Certificates.
 * ----------------------------------------------------------------------- */

static int
pem_out(FILE *f, const char *label, const BYTE *der, DWORD len)
{
	DWORD n = 0;
	char *b;

	if (!CryptBinaryToStringA(der, len, CRYPT_STRING_BASE64, NULL, &n))
		return -1;
	if ((b = malloc(n)) == NULL)
		return -1;
	if (!CryptBinaryToStringA(der, len, CRYPT_STRING_BASE64, b, &n)) {
		free(b);
		return -1;
	}
	fprintf(f, "-----BEGIN %s-----\n%s-----END %s-----\n", label, b, label);
	free(b);
	return 0;
}

/*
 * A self-signed RSA-2048 CA certificate for `name' (CN and a DNS SAN)
 * and 127.0.0.1 (an IP SAN), valid for a day, written as PEM to
 * cert_path and its unencrypted PKCS#8 key to key_path.  The key is
 * ephemeral: nothing is left in the key store.  Returns 0 on success.
 */
static int
make_cert(const char *name, const char *cert_path, const char *key_path)
{
	NCRYPT_PROV_HANDLE prov = 0;
	NCRYPT_KEY_HANDLE  key = 0;
	DWORD bits = 2048, pol = NCRYPT_ALLOW_EXPORT_FLAG |
	    NCRYPT_ALLOW_PLAINTEXT_EXPORT_FLAG;
	BYTE subj[256], alt[512], bc[32], ip[4] = { 127, 0, 0, 1 }, *der = NULL;
	DWORD subj_len = sizeof subj, alt_len = sizeof alt, bc_len = sizeof bc;
	DWORD der_len = 0;
	char dn[160];
	WCHAR wname[128];
	CERT_NAME_BLOB sb;
	CERT_ALT_NAME_ENTRY ae[2];
	CERT_ALT_NAME_INFO ai;
	CERT_BASIC_CONSTRAINTS2_INFO bci;
	CERT_EXTENSION ext[2];
	CERT_EXTENSIONS exts;
	CRYPT_ALGORITHM_IDENTIFIER sig;
	SYSTEMTIME end;
	FILETIME ft;
	ULARGE_INTEGER u;
	PCCERT_CONTEXT cert = NULL;
	FILE *f;
	int rc = -1;

	if (NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) !=
	    ERROR_SUCCESS ||
	    NCryptCreatePersistedKey(prov, &key, BCRYPT_RSA_ALGORITHM, NULL, 0,
	    0) != ERROR_SUCCESS ||
	    NCryptSetProperty(key, NCRYPT_LENGTH_PROPERTY, (PBYTE)&bits,
	    sizeof bits, 0) != ERROR_SUCCESS ||
	    NCryptSetProperty(key, NCRYPT_EXPORT_POLICY_PROPERTY, (PBYTE)&pol,
	    sizeof pol, 0) != ERROR_SUCCESS ||
	    NCryptFinalizeKey(key, 0) != ERROR_SUCCESS)
		goto out;

	(void)snprintf(dn, sizeof dn, "CN=%s", name);
	if (!CertStrToNameA(X509_ASN_ENCODING, dn, CERT_X500_NAME_STR, NULL,
	    subj, &subj_len, NULL))
		goto out;
	sb.cbData = subj_len;
	sb.pbData = subj;
	(void)MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, 128);
	ae[0].dwAltNameChoice = CERT_ALT_NAME_DNS_NAME;
	ae[0].pwszDNSName = wname;
	ae[1].dwAltNameChoice = CERT_ALT_NAME_IP_ADDRESS;
	ae[1].IPAddress.cbData = sizeof ip;
	ae[1].IPAddress.pbData = ip;
	ai.cAltEntry = 2;
	ai.rgAltEntry = ae;
	bci.fCA = TRUE;
	bci.fPathLenConstraint = FALSE;
	bci.dwPathLenConstraint = 0;
	if (!CryptEncodeObjectEx(X509_ASN_ENCODING, X509_ALTERNATE_NAME, &ai,
	    0, NULL, alt, &alt_len) ||
	    !CryptEncodeObjectEx(X509_ASN_ENCODING, X509_BASIC_CONSTRAINTS2,
	    &bci, 0, NULL, bc, &bc_len))
		goto out;
	ext[0].pszObjId = szOID_SUBJECT_ALT_NAME2;
	ext[0].fCritical = FALSE;
	ext[0].Value.cbData = alt_len;
	ext[0].Value.pbData = alt;
	ext[1].pszObjId = szOID_BASIC_CONSTRAINTS2;
	ext[1].fCritical = TRUE;
	ext[1].Value.cbData = bc_len;
	ext[1].Value.pbData = bc;
	exts.cExtension = 2;
	exts.rgExtension = ext;
	memset(&sig, 0, sizeof sig);
	sig.pszObjId = szOID_RSA_SHA256RSA;
	GetSystemTimeAsFileTime(&ft);
	u.LowPart = ft.dwLowDateTime;
	u.HighPart = ft.dwHighDateTime;
	u.QuadPart += 864000000000ULL;   /* one day, in 100 ns */
	ft.dwLowDateTime = u.LowPart;
	ft.dwHighDateTime = u.HighPart;
	if (!FileTimeToSystemTime(&ft, &end))
		goto out;
	cert = CertCreateSelfSignCertificate((HCRYPTPROV_OR_NCRYPT_KEY_HANDLE)key,
	    &sb, CERT_CREATE_SELFSIGN_NO_KEY_INFO, NULL, &sig, NULL, &end,
	    &exts);
	if (cert == NULL)
		goto out;
	if (NCryptExportKey(key, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, NULL, NULL,
	    0, &der_len, 0) != ERROR_SUCCESS ||
	    (der = malloc(der_len)) == NULL ||
	    NCryptExportKey(key, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, NULL, der,
	    der_len, &der_len, 0) != ERROR_SUCCESS)
		goto out;

	if ((f = fopen(cert_path, "wb")) == NULL)
		goto out;
	rc = pem_out(f, "CERTIFICATE", cert->pbCertEncoded,
	    cert->cbCertEncoded);
	fclose(f);
	if (rc == 0 && (f = fopen(key_path, "wb")) != NULL) {
		rc = pem_out(f, "PRIVATE KEY", der, der_len);
		fclose(f);
	} else {
		rc = -1;
	}
out:
	if (der != NULL) {
		SecureZeroMemory(der, der_len);
		free(der);
	}
	if (cert != NULL)
		CertFreeCertificateContext(cert);
	if (key != 0)
		NCryptFreeObject(key);
	if (prov != 0)
		NCryptFreeObject(prov);
	return rc;
}

/* How many "xtc-tls-" keys the machine key store holds. */
static int
xtc_keys(void)
{
	NCRYPT_PROV_HANDLE prov = 0;
	NCryptKeyName *kn = NULL;
	PVOID st = NULL;
	int n = 0;

	if (NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) !=
	    ERROR_SUCCESS)
		return -1;
	while (NCryptEnumKeys(prov, NULL, &kn, &st, NCRYPT_MACHINE_KEY_FLAG) ==
	    ERROR_SUCCESS) {
		if (wcsncmp(kn->pszName, L"xtc-tls-", 8) == 0)
			n++;
		NCryptFreeBuffer(kn);
	}
	if (st != NULL)
		NCryptFreeBuffer(st);
	NCryptFreeObject(prov);
	return n;
}

/* -------------------------------------------------------------------------
 * Driving a connection.
 * ----------------------------------------------------------------------- */

/* A connected loopback pair, both ends non-blocking. */
static int
loopback_pair(SOCKET *a, SOCKET *b)
{
	struct sockaddr_in sa;
	int alen = sizeof sa;
	u_long nb = 1;
	SOCKET l;

	*a = *b = INVALID_SOCKET;
	if ((l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) == INVALID_SOCKET)
		return -1;
	memset(&sa, 0, sizeof sa);
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(l, (struct sockaddr *)&sa, sizeof sa) != 0 ||
	    getsockname(l, (struct sockaddr *)&sa, &alen) != 0 ||
	    listen(l, 1) != 0 ||
	    (*a = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) == INVALID_SOCKET ||
	    connect(*a, (struct sockaddr *)&sa, sizeof sa) != 0 ||
	    (*b = accept(l, NULL, NULL)) == INVALID_SOCKET) {
		closesocket(l);
		return -1;
	}
	closesocket(l);
	return ioctlsocket(*a, FIONBIO, &nb) == 0 &&
	    ioctlsocket(*b, FIONBIO, &nb) == 0 ? 0 : -1;
}

/* Wait (WAIT_MS at most) for the direction the last call asked for. */
static int
wait_io(xtc_tls_t *t, SOCKET s)
{
	fd_set rs, ws;
	struct timeval tv = { WAIT_MS / 1000, 0 };

	FD_ZERO(&rs);
	FD_ZERO(&ws);
	FD_SET(s, xtc_tls_wants_write(t) ? &ws : &rs);
	return select(0, &rs, &ws, NULL, &tv) > 0 ? 0 : -1;
}

static int
handshake(xtc_tls_t *t, SOCKET s)
{
	int rc;

	while ((rc = xtc_tls_handshake(t)) == XTC_E_AGAIN)
		if (wait_io(t, s) != 0)
			return TIMED_OUT;
	return rc;
}

static int
write_all(xtc_tls_t *t, SOCKET s, const unsigned char *p, size_t len)
{
	size_t off = 0, n;
	int rc;

	while (off < len) {
		rc = xtc_tls_write(t, p + off, len - off, &n);
		if (rc == XTC_OK)
			off += n;
		else if (rc != XTC_E_AGAIN)
			return rc;
		else if (wait_io(t, s) != 0)
			return TIMED_OUT;
	}
	return XTC_OK;
}

static int
read_all(xtc_tls_t *t, SOCKET s, unsigned char *p, size_t len)
{
	size_t off = 0, n;
	int rc;

	while (off < len) {
		/* A record with no data (a TLS 1.3 ticket) reads as 0 bytes;
		 * an EOF would show as an error on the next call. */
		rc = xtc_tls_read(t, p + off, len - off, &n);
		if (rc == XTC_OK)
			off += n;
		else if (rc != XTC_E_AGAIN)
			return rc;
		else if (wait_io(t, s) != 0)
			return TIMED_OUT;
	}
	return XTC_OK;
}

struct server {
	xtc_tls_ctx_t *ctx;
	SOCKET         s;
	int            hs;   /* the server's handshake rc */
	int            rc;   /* 0: echoed ECHO_LEN bytes */
};

static unsigned __stdcall
server_main(void *arg)
{
	struct server *sv = arg;
	xtc_tls_t *t = NULL;
	unsigned char *buf = malloc(ECHO_LEN);

	sv->hs = sv->rc = -1;
	if (buf != NULL && xtc_tls_create(sv->ctx, (int)sv->s, &t) == XTC_OK &&
	    (sv->hs = handshake(t, sv->s)) == XTC_OK &&
	    (sv->rc = read_all(t, sv->s, buf, ECHO_LEN)) == XTC_OK) {
		sv->rc = write_all(t, sv->s, buf, ECHO_LEN);
		(void)xtc_tls_shutdown(t);
	}
	xtc_tls_destroy(t);
	free(buf);
	return 0;
}

/*
 * One connection: a client from `copts' (its name set to `prior' and
 * then `name', NULL = no call) against `sctx'.  Returns the client's
 * handshake rc; on XTC_OK the 64 KiB echo must also complete, or the
 * echo's failing rc is returned.  *srv_hs gets the server's handshake rc.
 */
static int
conn(xtc_tls_ctx_t *sctx, const xtc_tls_opts_t *copts, const char *prior,
    const char *name, int *srv_hs)
{
	static unsigned char out[ECHO_LEN], in[ECHO_LEN];
	xtc_tls_ctx_t *cctx = NULL;
	xtc_tls_t *t = NULL;
	struct server sv;
	SOCKET cs, ss;
	HANDLE th;
	size_t i;
	int rc;

	*srv_hs = -1;
	if ((rc = xtc_tls_ctx_create(XTC_TLS_CLIENT, copts, &cctx)) != XTC_OK)
		return 8000 + rc;
	if (loopback_pair(&cs, &ss) != 0) {
		xtc_tls_ctx_destroy(cctx);
		return 8100;
	}
	if ((rc = xtc_tls_create(cctx, (int)cs, &t)) != XTC_OK ||
	    (prior != NULL && (rc = xtc_tls_set_hostname(t, prior)) != XTC_OK) ||
	    (name != NULL && (rc = xtc_tls_set_hostname(t, name)) != XTC_OK)) {
		rc = 8200 + rc;
		goto done;
	}
	sv.ctx = sctx;
	sv.s = ss;
	th = (HANDLE)_beginthreadex(NULL, 0, server_main, &sv, 0, NULL);
	if (th == 0) {
		rc = 8300;
		goto done;
	}
	rc = handshake(t, cs);
	if (rc == XTC_OK) {
		for (i = 0; i < ECHO_LEN; i++)
			out[i] = (unsigned char)(i * 7 + 1);
		memset(in, 0, sizeof in);
		if ((rc = write_all(t, cs, out, ECHO_LEN)) == XTC_OK &&
		    (rc = read_all(t, cs, in, ECHO_LEN)) == XTC_OK &&
		    memcmp(in, out, ECHO_LEN) != 0)
			rc = 8400;   /* the echo came back different */
		if (rc == XTC_OK)
			(void)xtc_tls_shutdown(t);
	} else {
		/* Unblock a server waiting on a client that gave up. */
		closesocket(cs);
		cs = INVALID_SOCKET;
	}
	(void)WaitForSingleObject(th, 2 * WAIT_MS);
	CloseHandle(th);
	*srv_hs = sv.hs;
	if (rc == XTC_OK && sv.rc != XTC_OK)
		rc = 8500;   /* the server side of the echo failed */
done:
	xtc_tls_destroy(t);
	xtc_tls_ctx_destroy(cctx);
	if (cs != INVALID_SOCKET)
		closesocket(cs);
	closesocket(ss);
	return rc;
}

/* -------------------------------------------------------------------------
 * The cases.
 * ----------------------------------------------------------------------- */

static char a_cert[MAX_PATH], a_key[MAX_PATH], b_cert[MAX_PATH],
    b_key[MAX_PATH], pkcs1_key[MAX_PATH];

static void
client_cases(xtc_tls_ctx_t *sctx)
{
	xtc_tls_opts_t o;
	int rc, hs;

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.verify_peer_mode = XTC_TLS_VERIFY_NONE;
	rc = conn(sctx, &o, NULL, NULL, &hs);
	CHECK(rc == XTC_OK && hs == XTC_OK, "VERIFY_NONE: client %d, server %d",
	    rc, hs);

	/* ca_file names the server's certificate. */
	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.ca_file = a_cert;
	rc = conn(sctx, &o, NULL, NULL, &hs);
	CHECK(rc == XTC_OK, "ca_file, no name (chain only): %d", rc);
	rc = conn(sctx, &o, NULL, "a.example", &hs);
	CHECK(rc == XTC_OK, "ca_file, right name: %d", rc);
	rc = conn(sctx, &o, NULL, "b.example", &hs);
	CHECK(rc == XTC_E_INTERNAL, "ca_file, wrong name: %d (want %d)", rc,
	    XTC_E_INTERNAL);
	rc = conn(sctx, &o, NULL, "127.0.0.1", &hs);
	CHECK(rc == XTC_OK, "ca_file, right address: %d", rc);
	rc = conn(sctx, &o, NULL, "127.0.0.2", &hs);
	CHECK(rc == XTC_E_INTERNAL, "ca_file, wrong address: %d", rc);
	rc = conn(sctx, &o, "b.example", "", &hs);
	CHECK(rc == XTC_OK, "ca_file, wrong name cleared: %d", rc);
	rc = conn(sctx, &o, "b.example", "a.example", &hs);
	CHECK(rc == XTC_OK, "ca_file, wrong name replaced: %d", rc);

	/* Trust that did not issue it, explicit and by default. */
	o.ca_file = b_cert;
	rc = conn(sctx, &o, NULL, "a.example", &hs);
	CHECK(rc == XTC_E_INTERNAL, "wrong ca_file: %d", rc);
	o.ca_file = NULL;
	rc = conn(sctx, &o, NULL, "a.example", &hs);
	CHECK(rc == XTC_E_INTERNAL, "system store, self-signed server: %d", rc);
	o.verify_peer_mode = XTC_TLS_VERIFY_NONE;
	o.ca_file = b_cert;
	rc = conn(sctx, &o, NULL, "b.example", &hs);
	CHECK(rc == XTC_OK, "VERIFY_NONE ignores ca_file and name: %d", rc);

	/* Each protocol version on its own. */
	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.ca_file = a_cert;
	o.max_version = XTC_TLS_VER_12;
	rc = conn(sctx, &o, NULL, "a.example", &hs);
	CHECK(rc == XTC_OK, "TLS 1.2 only: %d", rc);
	/* TLS 1.3 needs SCH_CREDENTIALS, which this backend does not use
	 * yet: a client limited to 1.3 cannot get a credential.  Reported,
	 * not asserted, until it does. */
	o.max_version = 0;
	o.min_version = XTC_TLS_VER_13;
	rc = conn(sctx, &o, NULL, "a.example", &hs);
	printf("  TLS 1.3 only: client %d, server %d\n", rc, hs);
}

static void
ctx_cases(void)
{
	xtc_tls_opts_t o;
	xtc_tls_ctx_t *c = NULL;
	int rc, hs, srv;

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.cert_file = "C:\\nonexistent\\xtc-cert.pem";
	o.key_file = a_key;
	CHECK(xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &c) == XTC_E_INVAL,
	    "missing cert_file not INVAL");
	o.cert_file = a_cert;
	o.key_file = NULL;
	CHECK(xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &c) == XTC_E_INVAL,
	    "cert_file without key_file not INVAL");
	o.key_file = a_cert;   /* a certificate where the key belongs */
	CHECK(xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &c) == XTC_E_INVAL,
	    "a key_file with no key not INVAL");
	o.key_file = pkcs1_key;
	CHECK(xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &c) == XTC_E_NOSYS,
	    "a PKCS#1 key_file not NOSYS");
	o.key_file = a_key;
	o.verify_peer_mode = XTC_TLS_VERIFY_REQUIRE;
	CHECK(xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &c) == XTC_E_NOSYS,
	    "a server verifying clients not NOSYS");
	o.verify_peer_mode = XTC_TLS_VERIFY_DEFAULT;
	/* What SChannel does not implement is refused, not ignored. */
	CHECK(xtc_tls_ctx_create(XTC_TLS_CLIENT, &o, &c) == XTC_E_NOSYS,
	    "a client certificate not NOSYS");
	o.cert_file = NULL;
	o.key_file = NULL;
	o.crl_file = "C:\\nonexistent\\xtc-crl.pem";
	CHECK(xtc_tls_ctx_create(XTC_TLS_CLIENT, &o, &c) == XTC_E_NOSYS,
	    "crl_file not NOSYS");
	o.crl_file = NULL;
	o.alpn_protos = "\x02h2";
	CHECK(xtc_tls_ctx_create(XTC_TLS_CLIENT, &o, &c) == XTC_E_NOSYS,
	    "alpn_protos not NOSYS");
	o.alpn_protos = NULL;
	o.ca_file = "C:\\nonexistent\\xtc-ca.pem";
	CHECK(xtc_tls_ctx_create(XTC_TLS_CLIENT, &o, &c) == XTC_E_INVAL,
	    "missing ca_file not INVAL");
	CHECK(c == NULL, "a failed create left a context");

	/* A key that is not the certificate's. */
	o.ca_file = NULL;
	o.cert_file = a_cert;
	o.key_file = b_key;
	rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &c);
	hs = -1;
	if (rc == XTC_OK) {
		memset(&o, 0, sizeof o);
		o.size = sizeof o;
		o.verify_peer_mode = XTC_TLS_VERIFY_NONE;
		hs = conn(c, &o, NULL, NULL, &srv);
		xtc_tls_ctx_destroy(c);
		c = NULL;
	}
	printf("  mismatched key: ctx_create %d, client handshake %d\n", rc, hs);

	/* No certificate at all: created; its handshakes fail. */
	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &c);
	hs = -1;
	if (rc == XTC_OK) {
		o.verify_peer_mode = XTC_TLS_VERIFY_NONE;
		(void)conn(c, &o, NULL, NULL, &hs);
		xtc_tls_ctx_destroy(c);
	}
	printf("  no certificate: ctx_create %d, server handshake %d\n", rc, hs);
}

static int
write_text(const char *path, const char *text)
{
	FILE *f = fopen(path, "wb");

	if (f == NULL)
		return -1;
	fputs(text, f);
	fclose(f);
	return 0;
}

int
main(void)
{
	xtc_tls_opts_t o;
	xtc_tls_ctx_t *sctx = NULL;
	char tmp[MAX_PATH];
	WSADATA wsa;
	int before, rc;
	unsigned long pid = GetCurrentProcessId();

	(void)WSAStartup(MAKEWORD(2, 2), &wsa);
	if (GetTempPathA(sizeof tmp, tmp) == 0)
		return 1;
	(void)snprintf(a_cert, sizeof a_cert, "%sxtc-sch-%lu-a.pem", tmp, pid);
	(void)snprintf(a_key, sizeof a_key, "%sxtc-sch-%lu-a.key", tmp, pid);
	(void)snprintf(b_cert, sizeof b_cert, "%sxtc-sch-%lu-b.pem", tmp, pid);
	(void)snprintf(b_key, sizeof b_key, "%sxtc-sch-%lu-b.key", tmp, pid);
	(void)snprintf(pkcs1_key, sizeof pkcs1_key, "%sxtc-sch-%lu-p1.key",
	    tmp, pid);
	if (make_cert("a.example", a_cert, a_key) != 0 ||
	    make_cert("b.example", b_cert, b_key) != 0 ||
	    write_text(pkcs1_key, "-----BEGIN RSA PRIVATE KEY-----\nAAAA\n"
	    "-----END RSA PRIVATE KEY-----\n") != 0) {
		printf("FAIL: could not make the test certificates\n");
		return 1;
	}
	before = xtc_keys();

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.cert_file = a_cert;
	o.key_file = a_key;
	rc = xtc_tls_ctx_create(XTC_TLS_SERVER, &o, &sctx);
	CHECK(rc == XTC_OK, "server xtc_tls_ctx_create: %d", rc);
	if (rc == XTC_OK) {
		CHECK(xtc_keys() == before + 1, "the server's key is not in the "
		    "key store (%d, was %d)", xtc_keys(), before);
		client_cases(sctx);
		xtc_tls_ctx_destroy(sctx);
	}
	ctx_cases();
	CHECK(xtc_keys() == before, "keys left in the key store: %d, was %d",
	    xtc_keys(), before);

	(void)DeleteFileA(a_cert);
	(void)DeleteFileA(a_key);
	(void)DeleteFileA(b_cert);
	(void)DeleteFileA(b_key);
	(void)DeleteFileA(pkcs1_key);
	if (fail)
		return 1;
	printf("schannel_loopback OK: PEM server credentials, ca_file, the "
	    "name check, 64 KiB each way\n");
	return 0;
}
