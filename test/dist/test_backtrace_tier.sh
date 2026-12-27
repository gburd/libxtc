#!/bin/sh
# test/dist/test_backtrace_tier.sh -- when configure takes the execinfo
# backtrace tier.
#
# Copyright (c) 2026, The XTC Project
# Use of this source code is governed by the ISC License.
#
# XTC_HAVE_EXECINFO makes src/os/os_backtrace.c call backtrace() and
# backtrace_symbols_fd(), from the crash handler among others.  configure
# may define it only where both link with the libraries it found and
# where backtrace_symbols_fd does not allocate.  It once asked for
# backtrace() alone.  A sanitizer runtime exports that name, so a gcc
# -fsanitize=address build on FreeBSD, whose libc has neither function,
# took the tier and no program could link against its libxtc.a
# (davros report 65).
#
# That build needs FreeBSD and gcc.  This gate reaches the same decision
# on any host by answering configure's checks for it through its cache
# variables, and reads the xtc_config.h each run writes:
#   - backtrace() links, backtrace_symbols_fd() does not: no execinfo;
#   - both link on a FreeBSD host triple: no execinfo (its libexecinfo
#     builds the lines with calloc);
#   - both link on this host: execinfo, unless this host is one of the
#     BSDs configure excludes.
#
# Env (from make check): XTC_SRC_DIR, CC.
set -eu

: "${XTC_SRC_DIR:?}"
CFG="$XTC_SRC_DIR/dist/configure"
if [ ! -x "$CFG" ]; then
	echo "  [backtrace-tier] SKIP: dist/configure not generated"
	exit 0
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/xtc-bttier.XXXXXX") || exit 1
trap 'find "$work" -mindepth 1 -delete 2>/dev/null; rmdir "$work" 2>/dev/null || :' \
    EXIT INT TERM

# tier NAME [configure cache variable]...: configure in $work/NAME with
# those answers; print yes or no for XTC_HAVE_EXECINFO, or "unknown" when
# configure itself did not finish.
tier() {
	d="$work/$1"
	shift
	mkdir "$d"
	if ! (cd "$d" && "$CFG" --with-tls=none ac_cv_header_execinfo_h=yes \
	    "$@" >configure.out 2>&1); then
		echo unknown
	elif grep -q '^#define XTC_HAVE_EXECINFO 1' "$d/xtc_config.h"; then
		echo yes
	else
		echo no
	fi
}

# A configure that cannot finish here (a cross compiler, a sanitizer
# runtime that will not start) is the build's own failure to report, and
# says nothing about the tier: that case is a SKIP, and the others are
# still judged.
bad=0
skipped=0
expect() {
	if [ "$2" = unknown ]; then
		echo "  [backtrace-tier] SKIP: $1: configure did not finish in a scratch directory"
		skipped=1
	elif [ "$2" != "$3" ]; then
		echo "  [backtrace-tier] FAIL: $1: XTC_HAVE_EXECINFO $2, want $3" >&2
		bad=1
	fi
}

expect "backtrace() links and backtrace_symbols_fd() does not" \
    "$(tier one ac_cv_func_backtrace=yes ac_cv_func_backtrace_symbols_fd=no)" no
expect "both link on a FreeBSD host" \
    "$(tier bsd ac_cv_host=x86_64-unknown-freebsd15.0 \
        ac_cv_func_backtrace=yes ac_cv_func_backtrace_symbols_fd=yes)" no
case "$(uname -s)" in
FreeBSD | NetBSD | OpenBSD | DragonFly) want=no ;;
*) want=yes ;;
esac
expect "both link on this host" \
    "$(tier both ac_cv_func_backtrace=yes ac_cv_func_backtrace_symbols_fd=yes)" \
    "$want"

[ "$bad" -eq 0 ] || exit 1
[ "$skipped" -eq 0 ] || exit 0
echo "  [backtrace-tier] OK: execinfo only where both functions link, never on the BSDs"
