#!/bin/sh
# test/dist/test_man_links.sh -- after `make install`, `man 3 <name>`
# resolves for every exported function, with no whatis index.
#
# A section 3 page documents a family under one file name (xtc_proc.3
# names xtc_send, xtc_recv, ...).  man(1) finds the other names only
# through a whatis index, which a DESTDIR install or a fresh prefix does
# not have, so `man 3 xtc_proc_spawn` found nothing while
# `man 3 xtc_loop_init`, a deprecated alias with its own .so file, did.
# make install now writes one .so link per name (dist/install_manlinks.sh).
#
# This gate installs the build into a scratch DESTDIR and checks that
# every xtc_* function libxtc.a exports has share/man/man3/<name>.3, that
# each .so link names a page that was installed, and that man(1) (when
# present) and mandoc render a linked name.
set -eu
LC_ALL=C
export LC_ALL
: "${XTC_SRC_DIR:?}"
: "${XTC_BUILD_DIR:?}"

LIB="$XTC_BUILD_DIR/libxtc.a"
if [ ! -f "$LIB" ] || [ ! -f "$XTC_BUILD_DIR/Makefile" ]; then
	echo "  [man-links] SKIP: no built libxtc.a and Makefile in $XTC_BUILD_DIR"
	exit 0
fi
if ! command -v nm >/dev/null 2>&1; then
	echo "  [man-links] SKIP: nm not on PATH"
	exit 0
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/xtc-manlinks.XXXXXX")
trap 'find "$tmp" -delete 2>/dev/null || true' EXIT INT TERM

# The install's own prefix and mandir, staged under DESTDIR.
"${MAKE:-make}" -C "$XTC_BUILD_DIR" install DESTDIR="$tmp/root" \
    >"$tmp/install.log" 2>&1 || {
	echo "  [man-links] FAIL: make install DESTDIR=... failed:" >&2
	tail -20 "$tmp/install.log" >&2
	exit 1
}
man3=$(find "$tmp/root" -type d -path '*/man/man3' | head -n 1)
if [ -z "$man3" ]; then
	echo "  [man-links] FAIL: the install created no man/man3" >&2
	exit 1
fi
mandir=$(dirname "$man3")

# Every exported function (nm -gP, as test_api_reach.sh reads it).
nm -gP "$LIB" 2>/dev/null |
    awk '$2 == "T" { s = $1; sub(/^_/, "", s); if (s ~ /^xtc_/) print s }' |
    sort -u >"$tmp/funcs"
n=$(grep -c . "$tmp/funcs" || true)
if [ "$n" -eq 0 ]; then
	echo "  [man-links] FAIL: no xtc_* functions exported by $LIB" >&2
	exit 1
fi
missing=""
while IFS= read -r f; do
	[ -f "$man3/$f.3" ] || missing="$missing $f"
done <"$tmp/funcs"
if [ -n "$missing" ]; then
	echo "  [man-links] FAIL: exported functions with no installed" \
	    "man3 file or link:$missing" >&2
	exit 1
fi

# Every .so link must point at a page the install put down.
bad=""
nlinks=0
for m in "$man3"/*.3; do
	first=$(head -n 1 "$m")
	case "$first" in
	".so "*)
		nlinks=$((nlinks + 1))
		t=${first#.so }
		[ -f "$mandir/$t" ] || bad="$bad $(basename "$m")->$t"
		;;
	esac
done
if [ -n "$bad" ]; then
	echo "  [man-links] FAIL: .so links to pages not installed:$bad" >&2
	exit 1
fi

# Render a linked name the way a reader would.  mandoc resolves .so
# relative to the manual root; man -M takes the same root.
sample=xtc_proc_spawn
if command -v mandoc >/dev/null 2>&1; then
	(cd "$mandir" && mandoc -T ascii "man3/$sample.3") 2>/dev/null |
	    grep -q 'xtc_proc_spawn' || {
		echo "  [man-links] FAIL: mandoc did not render $sample" >&2
		exit 1
	}
fi
if command -v man >/dev/null 2>&1; then
	if ! MANPAGER=cat MANWIDTH=80 man -M "$mandir" 3 "$sample" 2>/dev/null |
	    grep -q 'xtc_proc_spawn'; then
		echo "  [man-links] FAIL: man -M <prefix> 3 $sample found nothing" >&2
		exit 1
	fi
fi
echo "  [man-links] OK: $n exported functions resolve under man3 ($nlinks .so links)"
