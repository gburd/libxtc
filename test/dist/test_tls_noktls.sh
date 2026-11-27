#!/bin/sh
# test/dist/test_tls_noktls.sh -- the OpenSSL backend's kTLS contract on
# an OpenSSL that has no kTLS.
#
# Copyright (c) 2026, The XTC Project
# Use of this source code is governed by the ISC License.
#
# xtc_tls.h promises XTC_E_INVAL for a NULL tls on xtc_tls_enable_ktls and
# xtc_tls_sendfile whether or not the build has kernel TLS.  Linux and
# FreeBSD OpenSSL have kTLS, so a build there takes the XTC_OSSL_KTLS arm
# and never exercises the other one; macOS (Homebrew OpenSSL, no kTLS) was
# the first host to reach it, and it answered XTC_E_NOSYS.
#
# This gate builds the no-kTLS arm on any host: recompile src/io/tls_openssl.c
# with -DOPENSSL_NO_KTLS (which turns XTC_OSSL_KTLS off, exactly as a
# Homebrew OpenSSL does), link test/m18/test_tls_ktls.c against that object
# AHEAD of libxtc.a so its definitions win, and run it.  The suite's /api
# case is the assertion; the other three SKIP without kTLS, as they do on
# macOS.
#
# Env (from make check): XTC_SRC_DIR, XTC_BUILD_DIR, CC, XTC_SNIPPET_CFLAGS/
# LDFLAGS.  A build whose TLS backend is not OpenSSL is a SKIP.
set -eu

: "${XTC_SRC_DIR:?}"
: "${XTC_BUILD_DIR:?}"
CC=${CC:-cc}
B="$XTC_BUILD_DIR"

if [ ! -f "$B/Makefile" ] || [ ! -f "$B/libxtc.a" ]; then
	echo "  [tls-noktls] SKIP: no configured build at $B"
	exit 0
fi
if ! grep -q '^#define XTC_TLS_BACKEND_OPENSSL 1' "$B/xtc_config.h" 2>/dev/null; then
	echo "  [tls-noktls] SKIP: the TLS backend is not OpenSSL"
	exit 0
fi

# The build's own flags.  LDFLAGS carries the -L of a TLS library outside
# the default linker path (Homebrew's keg-only openssl@3), without which
# -lssl in LIBS does not resolve; CFLAGS carries that library's -I (as
# XTC_TLS_CFLAGS) and CPPFLAGS whatever the configure environment added.
LIBS=$(sed -n 's/^LIBS[[:space:]]*=[[:space:]]*//p' "$B/Makefile" | head -1)
LDF=$(sed -n 's/^LDFLAGS[[:space:]]*=[[:space:]]*//p' "$B/Makefile" | head -1)
CF=$(sed -n 's/^CFLAGS[[:space:]]*=[[:space:]]*//p' "$B/Makefile" | head -1)
CPPF=$(sed -n 's/^CPPFLAGS[[:space:]]*=[[:space:]]*//p' "$B/Makefile" | head -1)
# Those two expand make variables, which make would resolve and this shell
# cannot: drop every $(NAME) and name the include dirs below instead.
# shellcheck disable=SC2016  # the sed script matches a literal $(NAME)
CF=$(printf '%s %s' "$CF" "$CPPF" | sed 's/\$([A-Za-z_]*)//g')

work=$(mktemp -d "${TMPDIR:-/tmp}/xtc-noktls.XXXXXX") || exit 1
trap 'find "$work" -mindepth 1 -delete 2>/dev/null; rmdir "$work" 2>/dev/null || :' \
    EXIT INT TERM

# shellcheck disable=SC2086  # every flag variable is a word list
if ! $CC -std=c11 -D_DEFAULT_SOURCE ${XTC_SNIPPET_CFLAGS:-} $CF \
    -DOPENSSL_NO_KTLS -I"$B" -I"$XTC_SRC_DIR/src/inc" -I"$XTC_SRC_DIR/src/io" \
    -c -o "$work/tls_noktls.o" "$XTC_SRC_DIR/src/io/tls_openssl.c" \
    > "$work/cc.log" 2>&1; then
	echo "  [tls-noktls] FAIL: tls_openssl.c does not compile without kTLS" >&2
	sed 's/^/        /' "$work/cc.log" | head -20 >&2
	exit 1
fi

# shellcheck disable=SC2086  # every flag variable is a word list
if ! $CC -std=c11 -D_DEFAULT_SOURCE ${XTC_SNIPPET_CFLAGS:-} $CF -I"$B" \
    -I"$XTC_SRC_DIR/src/inc" -I"$XTC_SRC_DIR/test/m18" \
    -o "$work/test_tls_ktls" "$XTC_SRC_DIR/test/m18/test_tls_ktls.c" \
    "$XTC_SRC_DIR/test/m18/munit.c" "$work/tls_noktls.o" "$B/libxtc.a" \
    ${XTC_SNIPPET_LDFLAGS:-} $LDF $LIBS > "$work/ld.log" 2>&1; then
	echo "  [tls-noktls] FAIL: the no-kTLS test program does not link" >&2
	sed 's/^/        /' "$work/ld.log" | head -20 >&2
	exit 1
fi

if ! "$work/test_tls_ktls" > "$work/run.log" 2>&1; then
	echo "  [tls-noktls] FAIL: test_tls_ktls fails against an OpenSSL" \
	    "without kTLS" >&2
	sed 's/^/        /' "$work/run.log" | head -20 >&2
	exit 1
fi
echo "  [tls-noktls] OK: the kTLS contract holds on an OpenSSL without kTLS"
