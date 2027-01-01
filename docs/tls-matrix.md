---
title: TLS backend matrix
parent: Reference
nav_order: 11
lede: >-
  Which TLS backends build and pass the suite, on which platforms.
permalink: /reference/tls-matrix/
---
xtc's TLS layer (`xtc_tls`) is one internal seam fronted by several
configure-time-selected backends.  The OpenSSL-API backend
(`src/io/tls_openssl.c`) compiles unchanged against any
OpenSSL-compatible library -- OpenSSL, LibreSSL, and BoringSSL -- and
the other libraries have their own backend source.  This document
records the tested combinations.

## Backends and their source

| --with-tls | source file | flavor notes |
|------------|-------------|--------------|
| openssl    | tls_openssl.c | default |
| libressl   | tls_openssl.c | OpenSSL-API alias; documents what you built against |
| boringssl  | tls_openssl.c | OpenSSL-API; tls_openssl.c gates the API gap (no SSL_read_ex/SSL_write_ex) on OPENSSL_IS_BORINGSSL |
| mbedtls    | tls_mbedtls.c | native mbedTLS API |
| gnutls     | tls_gnutls.c  | native GnuTLS API |
| wolfssl    | tls_wolfssl.c | native wolfSSL API |
| schannel   | tls_schannel.c | Windows SSPI; its own loopback driver in the MSVC gate, not the m18 suites |
| none       | tls_none.c    | XTC_E_NOSYS stubs |

## OpenSSL-API source compatibility

`src/io/tls_openssl.c` uses only the public OpenSSL 1.1+ API:

* `TLS_method` / `TLS_client_method` / `TLS_server_method`
* `SSL_CTX_new` / `SSL_CTX_set_min_proto_version` /
  `SSL_CTX_set_max_proto_version`
* `SSL_CTX_use_certificate_chain_file` /
  `SSL_CTX_use_PrivateKey_file` / `SSL_CTX_check_private_key`
* `SSL_CTX_load_verify_locations` / `SSL_CTX_set_verify`
* `SSL_CTX_set_alpn_protos` / `SSL_CTX_set_alpn_select_cb`
* `SSL_new` / `SSL_set_fd` / `SSL_do_handshake` /
  `SSL_read` / `SSL_write` / `SSL_shutdown` / `SSL_free`
* `SSL_get_error` / `ERR_get_error` / `ERR_error_string`

These are stable across OpenSSL 1.1.1+, 3.x, and LibreSSL 3.x+ with no
version-specific `#ifdef`s.  BoringSSL is the one exception: it omits
the OpenSSL 1.1.1 `SSL_read_ex` / `SSL_write_ex` byte-count forms, so
tls_openssl.c wraps the classic `SSL_read` / `SSL_write` behind the
same 1-on-success/size_t-out contract, gated on the
`OPENSSL_IS_BORINGSSL` macro BoringSSL defines.

## Tested matrix

Each backend builds the library and runs the m18 TLS suite
(`test_tls_basic`, `test_tls_client`, `test_tls_server`,
`test_tls_resume`; `test_tls_ktls` where the backend has kernel TLS).
All certs are generated at runtime with an explicit `-config`, so the
suite is backend-agnostic.  The counts are of cases that passed, and a
SKIP is named rather than counted as a pass.

| Backend             | Build | basic (12) | client (7) | server (24) | resume (19) | Notes |
|---------------------|:-----:|:----------:|:----------:|:-----------:|:-----------:|-------|
| OpenSSL 3.5.10      |  OK   |   12/12    |    7/7     |    24/24    |    19/19    | default; the reference backend |
| LibreSSL 4.2.1      |  OK   |   12/12    | 6/6 +1 skip | 19/19 +5 skip | 11/11 +8 skip | OpenSSL-API; see the skip list below |
| BoringSSL 698c3e8   |  OK   |   12/12    |    7/7     | 20/20 +4 skip | 11/11 +8 skip | OpenSSL-API; SSL_read_ex shim; no ticket-key callback |
| mbedTLS 3.6.2       |  OK   |   12/12    | 6/6 +1 skip | 18/18 +6 skip | 13/13 +6 skip | native backend; client needs mbedtls_ssl_set_hostname(NULL) |
| GnuTLS 3.8.9        |  OK   |   12/12    | 5/5 +2 skip | 18/18 +7 skip | 14/14 +5 skip | native backend; its server suite has a 25th case, `system_policy` |
| wolfSSL 5.7.2       |  OK   |   12/12    | 6/6 +1 skip | 18/18 +6 skip | 11/11 +8 skip | native backend; its session cache is ON by default and libxtc keeps every server out of it |
| SChannel (Windows)  |  OK   | -- | -- | -- | -- | own loopback driver; the m18 suites do not run (below) |

All rows but SChannel's were run on 2027-01-01, on Debian 13.

### What LibreSSL and BoringSSL skip, and why

Each of these is a behaviour the library in question does not implement.
Every reason below was measured with a plain-library probe (no libxtc)
rather than inferred, and each case detects the condition rather than
naming the library, so a backend that gains the behaviour is covered
without an edit here.

| Case | LibreSSL | BoringSSL | Measured reason |
|---|:---:|:---:|---|
| `tls_resume/resumes_with_tickets` | skip | skip | Neither TLS 1.3 server issues a NewSessionTicket.  LibreSSL's `ssl/tls13_server.c` does not mention tickets at all, and its `SSL_CTX_set_num_tickets` writes a field its own `ssl_local.h` annotates "Unused, for OpenSSL compatibility".  Through an identical client/server pair: at TLS 1.3, OpenSSL 3.3.3 saves a ticketed session and resumes, while these two save an unticketed one and run a full handshake; capped at TLS 1.2, all three resume.  The case retries at 1.2 and skips only when that succeeds, so 1.2 resumption stays verified and a failure at both versions still fails |
| `tls_resume/shared_key_cross_context` | skip | skip | `xtc_tls_ctx_set_ticket_keys` answers `XTC_E_NOSYS`: neither has `SSL_CTX_set_tlsext_ticket_key_evp_cb` (BoringSSL has no such callback; LibreSSL has no provider API to key one with) |
| `tls_resume/rotation_keeps_previous` | skip | skip | The same `XTC_E_NOSYS`: a current-plus-previous key pair needs that callback |
| `tls_server/transport_yield_isolation` | skip | runs | LibreSSL writes no fatal alert for the rejected handshake this case feeds it.  Through an identical custom BIO, OpenSSL 3.3's stack hands the write callback 7 bytes and LibreSSL's hands it 0, so the attacker never enters its write callback and there is no suspension to isolate |
| `tls_server/pss_channel_binding` | skip | skip | `X509_get_signature_info` is absent, so a PSS certificate's real digest cannot be resolved; tls_openssl.c documents the fallback |
| `tls_resume/forged_ticket_refused` | skip | skip | The same `XTC_E_NOSYS` |
| `tls_resume/trust_settings`, `sni_settings`, `crl_dir_contents`, `crl_swapped` | skip | skip | The same: they compare contexts that share a ticket key |
| `tls_client/null_opts_moved_write` | skip | runs | NULL opts verify against the platform trust store, and LibreSSL does not let `SSL_CERT_FILE` name another one for the test |
| `tls_server/sni_select`, `sni_version`, `sni_session_scope` | skip | skip | `xtc_tls_ctx_set_sni_cb` answers `XTC_E_NOSYS`: neither has `SSL_CTX_set_client_hello_cb` / `SSL_client_hello_get0_ext` |

### LibreSSL did not build at all from 1.30 through 2.4

`--with-tls=libressl` failed to COMPILE for four releases, so the
"re-verified against LibreSSL 4.2.1" row this page carried from
2026-07 through 2.4 was false: nothing could have been built there, let
alone run.  Two independent causes, both found by building it rather
than reading it, both fixed in 2.5.0 (see KNOWN_ISSUES):

* `src/os/os_crypto.c` selected the OpenSSL-3 `EVP_KDF` provider API for
  HKDF under a "not BoringSSL" guard.  LibreSSL ships `<kdf.h>` without
  `EVP_KDF` in it, and no `<core_names.h>` at all.  From 1.30.
* `src/io/tls_openssl.c` compiled the ClientHello SNI selector under the
  same "not BoringSSL" guard, and LibreSSL has none of
  `SSL_CTX_set_client_hello_cb`, `SSL_client_hello_get0_ext` or
  `SSL_CLIENT_HELLO_SUCCESS`.  From 1.34.0.  The 2.5 ticket-key work
  added a third instance of the same mistake, which is what prompted
  the audit that found the other two.

Building it also exposed a run-time defect: `xtc_tls_set_hostname`
returned `XTC_E_NOMEM` for every name on LibreSSL, so a client got no
peer-name check.  `X509_VERIFY_PARAM_set1_ip(vp, NULL, 0)` returns 0
there where OpenSSL returns 1, and it sets the parameters' `poisoned`
flag, which fails every later `X509_verify_cert` with
`X509_V_ERR_INVALID_CALL`.  Also fixed in 2.5.0.

### SChannel

The MSVC gate (`dist/build_msvc.bat`) builds `tls_schannel.c` into two
drivers.  `test/msvc/test_schannel_sni.c` checks that
`xtc_tls_set_hostname` puts the name in the ClientHello.
`test/msvc/test_schannel_loopback.c` runs a server from PEM
`cert_file` and `key_file` against clients in the same process:
trusted through `ca_file`, with no name, the right name, and the right
address; refused with the wrong name or address, the wrong `ca_file`,
and the system store; and 64 KiB echoed each way.  The library has no
TLS backend, so the m18 suites do not run on Windows.  For 2.7 the
client was also run by hand on Windows Server 2025 against public HTTPS
servers: the right name connects, a wrong name is refused, no name
checks the chain only, and expired, wrong-host, self-signed and
untrusted-root certificates are refused (KNOWN_ISSUES, "a verifying
SChannel client failed every handshake").

Not run or not implemented on SChannel: TLS 1.3 (the backend's legacy
credential negotiates 1.2 only), a server that checks client
certificates (refused with `XTC_E_NOSYS`), encrypted or non-PKCS#8 keys,
ALPN, the SNI callback, custom transports, kTLS, the introspection
calls, and resumption control.

All listed backends except SChannel are runtime-verified on Linux/Nix.
Dedicated CI jobs (`tls-backends`) re-build and re-run the suite on
every push: the GitHub mirror covers openssl, gnutls, wolfssl,
mbedtls (built 3.x from source -- apt ships an incompatible 2.x),
boringssl (built from source -- no distro packages it), and, from
2.5.0, libressl (built from source: no runner image packages it, and
that CI gap is precisely why the build break above survived four
releases).  The Codeberg / Forgejo side covers openssl, gnutls, and
wolfssl from apt.

## Reproducing

OpenSSL (default):

    cd build_unix
    nix-shell -p openssl pkg-config liburing --command \
        '../dist/configure --with-tls=auto && make -j4 test_tls_basic test_tls_client test_tls_server'
    ./test_tls_basic
    ./test_tls_client
    ./test_tls_server

LibreSSL (drop-in replacement, same source).  nixpkgs keeps LibreSSL's
headers in a separate -dev output, and configure's pkg-config fallback
finds them, so pointing PKG_CONFIG_PATH at it is enough:

    mkdir -p /scratch/libxtc/lr && cd /scratch/libxtc/lr
    LRD=$(nix-build --no-out-link '<nixpkgs>' -A libressl.dev)
    PKG_CONFIG_PATH=$LRD/lib/pkgconfig \
        .../dist/configure --with-tls=libressl --without-liburing
    make -j8 test_tls test_tls_basic test_tls_client test_tls_server \
             test_tls_resume test_tls_ktls
    ./test_tls           # 3/3
    ./test_tls_basic     # 12/12
    ./test_tls_client    # 6/6 + 1 skip
    ./test_tls_server    # 19/19 + 5 skip
    ./test_tls_resume    # 11/11 + 8 skip
    ./test_tls_ktls      # 1/1 + 3 skip

NB: a nixpkgs LibreSSL and the liburing configure picks up can be built
against different glibc versions in the store, and the test binary then
refuses to start with a `GLIBC_ABI_DT_X86_64_PLT' not found` message
from the dynamic loader.  That is a store mismatch, not a libxtc or
LibreSSL fault: either configure `--without-liburing` as above, or run
the binary under the newer glibc's loader
(`$GLIBC/lib/ld-linux-x86-64.so.2 --library-path $GLIBC/lib:$LRLIB ./test_x`).

BoringSSL (OpenSSL-API; ships static libssl.a/libcrypto.a and is part
C++, so name the lib dir and add -lstdc++):

    mkdir -p /tmp/xtc_boringssl_build && cd /tmp/xtc_boringssl_build
    nix-shell -p boringssl pkg-config liburing --command '
        DEV=$(echo /nix/store/*boringssl*-dev); LIB=$(dirname $(echo /nix/store/*boringssl*/lib/libssl.a));
        CPPFLAGS="-I$DEV/include" LDFLAGS="-L$LIB" LIBS="-lstdc++" \
          /home/gburd/ws/xtc/dist/configure --with-tls=boringssl && \
        make -j4 test_tls_server test_tls_client'
    ./test_tls_server   # 20/20 + 4 skip
    ./test_tls_client   # 7/7

## Cert generation

Tests that need a self-signed cert call `generate_cert()` in
`test/m18/test_tls_{client,server}.c`.  This shell-out to the
system `openssl req -x509 ...` was previously fragile because
LibreSSL on Nix and stripped distros ship `openssl` without a
default `openssl.cnf`.  The current implementation writes a minimal
inline config to `<cert_path>.cnf` and passes `-config` explicitly,
so cert generation works regardless of distribution.
