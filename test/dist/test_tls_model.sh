#!/bin/sh
# test/dist/test_tls_model.sh -- how the shared library reaches its
# thread-local variables, by configuration.
#
# By default a libxtc.so must open with dlopen() in a program that was not
# linked with it: a language binding, a plugin.  One object compiled with
# the initial-exec model is enough to break that, since the whole
# thread-local block must then fit in what the C library keeps spare
# (glibc refuses the library, musl always does).
#
# With --enable-initial-exec the point is the opposite one: no access may
# call a function (__tls_get_addr, or a TLS descriptor's, as AArch64 has by
# default), and a program linked with the library must run.
#
# The library checked is a scratch one linked from every member of
# libxtc.a, the same objects the shared-library rule links, so that a
# static-only build is checked too.
#
# Env: XTC_BUILD_DIR (the build tree; default .), XTC_SRC_DIR, CC,
#      XTC_INSTR_LDFLAGS.
set -u
B=${XTC_BUILD_DIR:-.}
CC=${CC:-cc}
SELF_DIR=$(cd "$(dirname "$0")" && pwd)
ROOT=${XTC_SRC_DIR:-$(cd "$SELF_DIR/../.." && pwd)}
A=$B/libxtc.a
skip() { echo "  [tls_model] SKIP: $*"; exit 0; }
[ -f "$A" ] || skip "no $A"
[ "$(uname -s)" = Linux ] || skip "not Linux"
command -v readelf >/dev/null 2>&1 || skip "no readelf"
[ -z "${XTC_INSTR_LDFLAGS:-}" ] || skip "an instrumented build"
LIBS=$(sed -n 's/^LIBS[[:space:]]*=[[:space:]]*//p' "$B/Makefile")
LDF=$(sed -n 's/^LDFLAGS[[:space:]]*=[[:space:]]*//p' "$B/Makefile")
IE=$(sed -n 's/^XTC_TLS_MODEL_CFLAGS[[:space:]]*=[[:space:]]*//p' "$B/Makefile")
W=$(mktemp -d "${TMPDIR:-/tmp}/tls_model.XXXXXX") || exit 1
trap 'rm -f "$W/libxtc.so" "$W/link.log" "$W/use.c" "$W/use"; rmdir "$W"' EXIT
trap 'exit 1' INT TERM
fail() { echo "  [tls_model] FAIL: $*"; exit 1; }

# shellcheck disable=SC2086  # flag lists
$CC -shared -fPIC -Wl,-soname,libxtc.so \
    -Wl,--version-script="$ROOT/dist/libxtc.map" -o "$W/libxtc.so" \
    -Wl,--whole-archive "$A" -Wl,--no-whole-archive $LDF $LIBS \
    >"$W/link.log" 2>&1 || { cat "$W/link.log"; fail "the scratch library"; }

cat >"$W/use.c" <<'SRC'
#include <stdio.h>
#ifdef USE_DLOPEN
#include <dlfcn.h>
#else
#include "xtc.h"
#endif
static int ran;
static void body(void *arg) { (void)arg; ran++; }
int
main(int argc, char **argv)
{
	void *loop = NULL;
#ifdef USE_DLOPEN
	void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	int (*create)(void **), (*run)(void *);
	int (*spawn)(void *, void (*)(void *), void *, void *, void *);
	if (h == NULL) {
		printf("%s\n", dlerror());
		return 1;
	}
	*(void **)&create = dlsym(h, "xtc_loop_create");
	*(void **)&spawn = dlsym(h, "xtc_proc_spawn");
	*(void **)&run = dlsym(h, "xtc_loop_run");
	if (create(&loop) != 0 || spawn(loop, body, NULL, NULL, NULL) != 0 ||
	    run(loop) != 0)
		return 2;
#else
	(void)argv;
	if (xtc_loop_create((xtc_loop_t **)&loop) != XTC_OK ||
	    xtc_proc_spawn(loop, body, NULL, NULL, NULL) != XTC_OK ||
	    xtc_loop_run(loop) != XTC_OK)
		return 2;
#endif
	(void)argc;
	return ran == 1 ? 0 : 3;
}
SRC

if [ -z "$IE" ]; then
	if readelf -dW "$W/libxtc.so" | grep -q STATIC_TLS; then
		fail "a default build is marked STATIC_TLS: dlopen() may refuse it"
	fi
	$CC -DUSE_DLOPEN -o "$W/use" "$W/use.c" -ldl ||
	    fail "the dlopen program does not build"
	out=$("$W/use" "$W/libxtc.so" 2>&1) ||
	    fail "dlopen of a default build: $out"
	echo "  [tls_model] OK: a default build opens with dlopen() and runs"
	exit 0
fi

if readelf -sW "$W/libxtc.so" | grep -q ' __tls_get_addr'; then
	fail "--enable-initial-exec, but an object calls __tls_get_addr"
fi
if readelf -rW "$W/libxtc.so" | grep -q TLSDESC; then
	fail "--enable-initial-exec, but an object uses a TLS descriptor"
fi
# shellcheck disable=SC2086
$CC -o "$W/use" "$W/use.c" -I"$B" -I"$ROOT/src/inc" "$W/libxtc.so" \
    -Wl,-rpath,"$W" $LDF $LIBS || fail "the linked program does not build"
"$W/use" || fail "a program linked with an initial-exec build"
echo "  [tls_model] OK: initial-exec: no TLS call, and a linked program runs"
