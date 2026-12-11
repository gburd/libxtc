#!/bin/sh
# test/dist/test_umbrella.sh -- `#include <xtc.h>` alone declares the
# whole stable API.
#
# xtc.h is the header a program includes: xtc_base.h plus every installed
# header in the stable tier (docs/abi-stability.md, "Stability tiers").
# This gate holds it to that, against the headers as a consumer sees them:
# it copies LIB_HDRS_PUBLIC (dist/Makefile.in) and the build's
# xtc_version.h into an include directory of their own, as `make install`
# lays them out, and compiles there, so a header that is not installed,
# or the build's private xtc_config.h, cannot stand in for one that is.
#
#  (a) xtc.h includes every stable installed header and no experimental
#      one, unless XTC_EXPERIMENTAL is defined; then all of them.
#  (b) A translation unit that includes only <xtc.h> takes the address of
#      every function a stable header declares that libxtc.a defines
#      (macros, typedefs and other platforms' functions drop out), and
#      links against libxtc.a and runs.  Compiled as strict ISO C
#      (-std=c11 -pedantic, no feature macro) and as C++17 with g++ and
#      clang++.  A missing declaration is an error in each: C11 has no
#      implicit declarations under -Werror.  dist/build_msvc.bat compiles
#      `#include <xtc.h>` alone with cl, as C11 and as C++17, on a Windows
#      host; test_header_api.sh checks the headers' _WIN32 branches here.
#
# A missing compiler is a SKIP for that leg, said by name.
set -eu
: "${XTC_SRC_DIR:?XTC_SRC_DIR must be set}"
: "${XTC_BUILD_DIR:?XTC_BUILD_DIR must be set}"
INC="$XTC_SRC_DIR/src/inc"
LIB="$XTC_BUILD_DIR/libxtc.a"
CC=${CC:-cc}
LC_ALL=C
export LC_ALL
work=$(mktemp -d "${TMPDIR:-/tmp}/xtcumb.XXXXXX") || exit 1
trap 'find "$work" -delete 2>/dev/null || true' EXIT INT TERM

hdrs=$(awk '
	/^LIB_HDRS_PUBLIC[ \t]*=/ { grab = 1 }
	grab {
		n = split($0, a, /[ \t]+/)
		for (i = 1; i <= n; i++)
			if (a[i] ~ /\/xtc[_A-Za-z0-9]*\.h$/) {
				sub(/.*\//, "", a[i])
				print a[i]
			}
		if ($0 !~ /\\[ \t]*$/) grab = 0
	}
' "$XTC_SRC_DIR/dist/Makefile.in")
if [ -z "$hdrs" ]; then
	echo "  [umbrella] FAIL: no LIB_HDRS_PUBLIC in dist/Makefile.in" >&2
	exit 1
fi
if [ ! -f "$XTC_BUILD_DIR/xtc_version.h" ]; then
	echo "  [umbrella] FAIL: no xtc_version.h in $XTC_BUILD_DIR" >&2
	exit 1
fi

# The installed layout.
mkdir "$work/include"
for h in $hdrs; do
	cp "$INC/$h" "$work/include/$h"
done
cp "$XTC_BUILD_DIR/xtc_version.h" "$work/include/"

# (a) The umbrella's include list against the tier tags.  xtc.h and
# xtc_base.h are the umbrella itself; xtc_export.h, xtc_compiler.h and
# xtc_atomic.h come in through xtc_base.h.
: > "$work/stable"
: > "$work/experimental"
for h in $hdrs; do
	case "$h" in
	xtc.h|xtc_base.h|xtc_export.h|xtc_compiler.h|xtc_atomic.h) continue ;;
	esac
	t=$(sed -n 's/^ \* @stability \([a-z]*\)[[:space:]]*$/\1/p' "$INC/$h" |
	    head -1)
	echo "$h" >> "$work/$t"
done
sort -o "$work/stable" "$work/stable"
sort -o "$work/experimental" "$work/experimental"
# The includes outside any #if, and those under #if defined(XTC_EXPERIMENTAL).
awk -v e="$work/u.exp" -v s="$work/u.stable" '
	/^#if defined\(XTC_EXPERIMENTAL\)$/ { inexp = 1; next }
	/^#endif/ { inexp = 0; next }
	/^#include "xtc[_a-z0-9]*\.h"$/ {
		h = $2; gsub(/"/, "", h)
		if (h != "xtc_base.h") print h > (inexp ? e : s)
	}
' "$INC/xtc.h"
touch "$work/u.exp" "$work/u.stable"
sort -o "$work/u.exp" "$work/u.exp"
sort -o "$work/u.stable" "$work/u.stable"
fail=0
if ! cmp -s "$work/u.stable" "$work/stable"; then
	echo "  [umbrella] FAIL: xtc.h must include every stable installed" \
	    "header (< xtc.h, > the stable tier):" >&2
	diff "$work/u.stable" "$work/stable" | grep '^[<>]' |
	    sed 's/^/        /' >&2
	fail=1
fi
if ! cmp -s "$work/u.exp" "$work/experimental"; then
	echo "  [umbrella] FAIL: xtc.h must include every experimental" \
	    "header under XTC_EXPERIMENTAL, and only those (< xtc.h," \
	    "> the experimental tier):" >&2
	diff "$work/u.exp" "$work/experimental" | grep '^[<>]' |
	    sed 's/^/        /' >&2
	fail=1
fi
[ "$fail" -eq 0 ] || exit 1

# (b) The functions: an xtc_* name followed by "(" in a stable header,
# comments stripped, that libxtc.a defines.
if [ ! -f "$LIB" ] || ! command -v nm >/dev/null 2>&1; then
	echo "  [umbrella] SKIP: no libxtc.a or no nm (the include lists match)"
	exit 0
fi
# Comments are stripped with awk, not GNU sed (macOS's sed has no \+),
# and nm's output is read from its last two fields, which BSD and GNU nm
# both print as "<type> <name>" for a defined symbol.
for h in xtc_base.h $(cat "$work/stable"); do
	awk '{
		line = $0; out = ""
		while (line != "") {
			if (inc) {
				i = index(line, "*/")
				if (i == 0) { line = ""; break }
				line = substr(line, i + 2); inc = 0
			} else {
				i = index(line, "/*")
				if (i == 0) { out = out line; line = ""; break }
				out = out substr(line, 1, i - 1) " "
				line = substr(line, i + 2); inc = 1
			}
		}
		print out
	}' "$INC/$h"
done | grep -oE '(^|[^A-Za-z0-9_])xtc_[A-Za-z0-9_]+[[:space:]]*[(]' |
    sed -E 's/^[^x]*//; s/[[:space:]]*[(]$//' | sort -u > "$work/declared"
nm -g "$LIB" 2>/dev/null |
    awk 'NF >= 2 && $(NF - 1) == "T" { n = $NF; sub(/^_/, "", n); if (n ~ /^xtc_/) print n }' |
    sort -u > "$work/defined"
comm -12 "$work/declared" "$work/defined" > "$work/funcs"
nfuncs=$(wc -l < "$work/funcs" | tr -d ' ')
if [ "$nfuncs" -eq 0 ]; then
	echo "  [umbrella] FAIL: found no stable function to reference" >&2
	exit 1
fi
{
	echo '#include <xtc.h>'
	echo '#include <stdio.h>'
	echo 'typedef void (*xtc_umb_fn)(void);'
	echo 'static const xtc_umb_fn xtc_umb_refs[] = {'
	sed 's/.*/	(xtc_umb_fn)\&&,/' "$work/funcs"
	echo '	0'
	echo '};'
	echo 'int main(void) {'
	echo '	size_t n = 0;'
	echo '	while (xtc_umb_refs[n] != 0) n++;'
	# printf, not echo: dash's echo turns the \n into a newline.
	printf '%s\n' '	printf("%zu %s\n", n, xtc_version_string());'
	echo '	return 0;'
	echo '}'
} > "$work/umb.c"
cp "$work/umb.c" "$work/umb.cc"

# The link line the library was configured with, as test_header_cxx.sh
# reads it.
LIBS="-lpthread -lm"
LDF=""
if [ -f "$XTC_BUILD_DIR/Makefile" ]; then
	LIBS="$(sed -n 's/^LIBS[[:space:]]*=[[:space:]]*//p' \
	    "$XTC_BUILD_DIR/Makefile" | head -1) $LIBS"
	# shellcheck disable=SC2016  # the sed script matches a literal $(NAME)
	LDF=$(sed -n 's/^LDFLAGS[[:space:]]*=[[:space:]]*//p' \
	    "$XTC_BUILD_DIR/Makefile" | head -1 | sed 's/\$([A-Za-z_]*)//g')
fi
INSTR_LDFLAGS=${XTC_INSTR_LDFLAGS:-}

ran=""
skipped=""
leg() {	# name, then the compile command; runs a.out if one is made
	_name=$1
	shift
	if ! "$@" > "$work/out" 2>&1; then
		echo "  [umbrella] FAIL: $_name:" >&2
		sed 's/^/        /' "$work/out" | head -20 >&2
		fail=1
		return
	fi
	if [ -x "$work/a.out" ]; then
		if ! "$work/a.out" > "$work/run.out" 2>&1 ||
		    ! grep -q "^$nfuncs " "$work/run.out"; then
			sed 's/^/        /' "$work/run.out" >&2
			echo "  [umbrella] FAIL: $_name: the program failed" >&2
			fail=1
		fi
		rm -f "$work/a.out"
	fi
	ran="$ran $_name"
}

# shellcheck disable=SC2086  # LIBS, LDF and INSTR_LDFLAGS are word lists
leg "$CC/c11" "$CC" -std=c11 -pedantic -Wall -Wextra -Werror \
    -Wno-deprecated-declarations -I"$work/include" -o "$work/a.out" \
    "$work/umb.c" "$LIB" $INSTR_LDFLAGS $LDF $LIBS
for cxx in g++ clang++; do
	if ! command -v "$cxx" >/dev/null 2>&1; then
		skipped="$skipped $cxx"
		continue
	fi
	# shellcheck disable=SC2086
	leg "$cxx/c++17" "$cxx" -std=c++17 -Wall -Wextra -Werror \
	    -Wno-deprecated-declarations -I"$work/include" -o "$work/a.out" \
	    "$work/umb.cc" "$LIB" $INSTR_LDFLAGS $LDF $LIBS
done

[ "$fail" -eq 0 ] || exit 1
echo "  [umbrella] OK: xtc.h includes the $(wc -l < "$work/stable" |
    tr -d ' ') stable headers (and the experimental ones only under" \
    "XTC_EXPERIMENTAL); <xtc.h> alone declares $nfuncs functions:$ran${skipped:+ (SKIP:$skipped)}"
