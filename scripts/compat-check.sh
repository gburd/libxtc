#!/bin/sh
# Copyright (c) 2026, The XTC Project -- All rights reserved.
# Use of this source code is governed by the ISC License.
#
# scripts/compat-check.sh [BASE_TAG] -- the N-1 consumer compat gate.
#
# A consumer compiled against the PREVIOUS release's installed headers
# must run correctly against THIS tree's library.  The consumer is
# test/abi/test_abi_sized.c TAKEN FROM BASE_TAG (the struct prefixes it
# simulates are the ones that release shipped), built against BASE_TAG's
# installed headers, and linked against HEAD's library:
#
#   1. build + install BASE_TAG (headers only are used) into a prefix;
#   2. build HEAD's libxtc.a (and libxtc.so with --enable-shared);
#   3. compile BASE_TAG's consumer with -I<BASE prefix>/include and link
#      it to HEAD's library; run it.  Static first, then the same object
#      against HEAD's libxtc.so (the dynamic-link swap a packager does).
#
# BASE_TAG defaults to the previous release of THIS tree's release line
# (docs/abi-stability.md, "Long-term support and release lines"), and
# always of this tree's ABI major (a CalVer tag counts at the major its
# dist/version.in had), in this order:
#   1. a development release tree (dist/release.in names a CalVer
#      release) takes the newest CalVer tag in its history other than its
#      own, or (on 2.x) v2.2.0, the last SemVer release cut from main
#      before 2.9.0;
#   2. otherwise the newest SemVer tag vMAJOR.MINOR.N older than the ABI
#      level with the SAME minor (2.1.5 for 2.1.6).  A different minor is
#      another line: a newer one (2.2.0 seen from lts/2.1) may use API
#      this tree lacks, and an older one is not the N-1 of this line;
#   3. otherwise the newest CalVer tag in its history: main between
#      development releases, or a new LTS line's first release.  An LTS
#      branch never has one, since development releases come from main;
#   4. otherwise the newest vMAJOR.* tag older than the ABI level.
# Until a release of this major exists there is nothing to be compatible
# WITH: a major is the ABI break (1.x -> 2.0: structs gained a size
# field, the symbols a version node; 2.x -> 3.0: the deprecated names
# go), so the job SKIPS (exit 0, says why).
#
# Before 3.0.0, the first LTS release of the 3 line, a development release
# may change a signature or a layout in place (docs/abi-stability.md,
# "Breaks between development releases before 3.0.0"), and the base's
# consumer then fails where it tests the old form.  For such a base,
# test/abi/compat-breaks/BASE_TAG.sed (taken from THIS tree) cuts exactly
# those checks from the consumer before it is built, and the script prints
# the break each "# break:" line of it names.  An exception applies only
# while its tag is the base: once a later release is the base, the file
# is not read, and it should be deleted.
#
# Exit 0 pass or skip, 1 the consumer failed against HEAD, 2 setup error.
# env: CC (default cc), JOBS, COMPAT_OUT (work dir, default a temp dir),
#      COMPAT_FORCE=1 runs even against a 1.x base (expected to FAIL; for
#      showing the gate bites).
set -eu

# shellcheck disable=SC1007
src=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$src"
CC=${CC:-cc}
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
head_ver=$(sh dist/release_name.sh dist)
head_abi=$(tr -d '[:space:]' < dist/version.in)

head_major=${head_abi%%.*}

# newest_semver_below VERSION [MINOR]: the newest tag vMAJOR.MINOR.PATCH
# of this tree's MAJOR older than VERSION, restricted to minor MINOR when
# given.  Another major is not a base: a major release breaks the ABI on
# purpose.
newest_semver_below() {
	git tag -l "v$head_major.*" --sort=-v:refname 2>/dev/null |
	    awk -v h="$1" -v m="${2:-}" -F'[v.]' '
		BEGIN { split(h, hv, "."); hk = hv[1] * 1000000 + hv[2] * 1000 + hv[3] }
		/^v[0-9]+\.[0-9]+\.[0-9]+$/ {
			if (m != "" && $3 != m) next
			if ($2 * 1000000 + $3 * 1000 + $4 < hk) { print; exit }
		}' || true
}

# calver_major TAG: the ABI major the CalVer release TAG was built at.
calver_major() {
	git show "$1:dist/version.in" 2>/dev/null | cut -d. -f1
}

# newest_calver_merged [EXCEPT]: the newest CalVer tag reachable from
# HEAD, other than EXCEPT, built at this tree's ABI major.
newest_calver_merged() {
	git tag --merged HEAD -l 'v20[0-9][0-9].*' --sort=-v:refname 2>/dev/null |
	    grep -E '^v20[0-9]{2}\.[0-9]{2}\.[0-9]{2}(\.[0-9]+)?$' |
	    grep -vxF "${1:-}" | while read -r t; do
		if [ "$(calver_major "$t")" = "$head_major" ]; then
			echo "$t"
			break
		fi
	    done || true
}

base=${1:-}
if [ -z "$base" ] && [ "$head_ver" != "$head_abi" ]; then
	base=$(newest_calver_merged "v$head_ver")
	if [ -z "$base" ] && [ "$head_major" = 2 ] &&
	    git rev-parse --verify -q "v2.2.0^{commit}" >/dev/null; then
		base=v2.2.0
	fi
fi
if [ -z "$base" ]; then
	base=$(newest_semver_below "$head_abi" "$(echo "$head_abi" | cut -d. -f2)")
fi
if [ -z "$base" ]; then
	base=$(newest_calver_merged)
fi
if [ -z "$base" ]; then
	base=$(newest_semver_below "$head_abi")
fi
if [ -z "$base" ]; then
	echo "compat-check: SKIP: no $head_major.x release yet (HEAD is $head_ver)."
	echo "  The N-1 gate compares against the previous release of the SAME"
	echo "  major; a major release is the ABI break and is not expected to"
	echo "  pass against the one before.  It runs once the first"
	echo "  $head_major.x release is tagged."
	exit 0
fi
if ! git rev-parse --verify -q "$base^{commit}" >/dev/null; then
	echo "compat-check: no such ref $base (fetch tags: git fetch --tags)" >&2
	exit 2
fi
case "$base" in
v20[0-9][0-9].*) base_major=$(calver_major "$base") ;;
v*) base_major=$(echo "$base" | sed 's/^v\([0-9]*\).*/\1/') ;;
*) base_major= ;;
esac
if [ "$base_major" != "$head_major" ] && [ "${COMPAT_FORCE:-0}" != 1 ]; then
	echo "compat-check: SKIP: $base is not a $head_major.x release; a consumer of"
	echo "  another major is not expected to run (COMPAT_FORCE=1 to run it anyway)."
	exit 0
fi
consumer=test/abi/test_abi_sized.c
if ! git cat-file -e "$base:$consumer" 2>/dev/null; then
	echo "compat-check: $base has no $consumer; nothing to check" >&2
	exit 2
fi

out=${COMPAT_OUT:-$(mktemp -d "${TMPDIR:-/tmp}/xtc-compat.XXXXXX")}
mkdir -p "$out/base-src" "$out/base-build" "$out/base-prefix" "$out/head-build"
echo "compat-check: $base consumer + headers vs HEAD ($head_ver) library, in $out"

git archive "$base" | tar x -C "$out/base-src"
( cd "$out/base-src/dist" && { [ -x configure ] || autoreconf -i >/dev/null 2>&1; } )
( cd "$out/base-build" &&
    CC="$CC" "$out/base-src/dist/configure" --prefix="$out/base-prefix" \
        --with-tls=auto > configure.log 2>&1 &&
    "${MAKE:-make}" -j"$JOBS" > make.log 2>&1 && "${MAKE:-make}" install > install.log 2>&1 ) || {
	echo "compat-check: building/installing $base failed; see $out/base-build" >&2
	exit 2
}
( cd "$out/head-build" &&
    CC="$CC" "$src/dist/configure" --enable-shared --with-tls=auto \
        > configure.log 2>&1 && "${MAKE:-make}" -j"$JOBS" > make.log 2>&1 ) || {
	echo "compat-check: building HEAD failed; see $out/head-build" >&2
	exit 2
}
libs=$(sed -n 's/^LIBS[[:space:]]*=//p' "$out/head-build/Makefile")
git show "$base:$consumer" > "$out/consumer.c"

# Cut the base's documented breaks, if any (see the header).  A file that
# names no break or cuts nothing is stale, and it is refused rather than
# reported as a cut.
breaks="$src/test/abi/compat-breaks/$base.sed"
if [ -f "$breaks" ]; then
	nbreaks=$(grep -c '^# break: ' "$breaks" || true)
	sed -f "$breaks" "$out/consumer.c" > "$out/consumer-cut.c"
	if [ "$nbreaks" -eq 0 ] || cmp -s "$out/consumer.c" "$out/consumer-cut.c"; then
		echo "compat-check: $breaks names no break or cuts nothing from" \
		    "$base's consumer" >&2
		exit 2
	fi
	mv "$out/consumer-cut.c" "$out/consumer.c"
	echo "compat-check: $base: $nbreaks documented break(s) cut from the consumer:" \
	    "$(sed -n 's/^# break: //p' "$breaks" | paste -s -d ';' - | sed 's/;/; /g')"
fi

# The consumer's NEWER-struct cases play a caller whose struct is larger
# than the library's: `bigsz = sizeof(T) + slack`, with an unknown tail
# from sizeof(T) on.  Compiled against BASE_TAG's headers, sizeof(T) is
# the base size, so once HEAD's T has grown by more than the slack the
# struct is no longer newer than the library under test and its "tail"
# holds fields HEAD knows and fills (2.2's xtc_proc_info_t is 208 bytes;
# 2.1's consumer asks for 96 + 32).  Size those cases from the larger of
# the base and HEAD sizes, so each still tests a struct newer than the
# library it runs against.  The older-struct cases are left as they are.
newer=$(sed -n 's/.*bigsz = sizeof(\(xtc_[a-z0-9_]*_t\)) + [0-9][0-9]*;.*/\1/p' \
    "$out/consumer.c" | sort -u)
if [ -n "$newer" ]; then
	{
		grep '^#include' "$out/consumer.c"
		echo 'int main(void) {'
		for t in $newer; do
			printf 'printf("%s %%zu\\n", sizeof(%s));\n' "$t" "$t"
		done
		echo 'return 0; }'
	} > "$out/head-sizes.c"
	$CC -std=c11 -D_GNU_SOURCE -I"$src/src/inc" -I"$out/head-build" \
	    -o "$out/head-sizes" "$out/head-sizes.c" || {
		echo "compat-check: cannot measure HEAD's struct sizes ($out/head-sizes.c)" >&2
		exit 2
	}
	"$out/head-sizes" > "$out/head-sizes.txt"
	: > "$out/newer.sed"
	while read -r t sz; do
		echo "s/bigsz = sizeof($t) +/bigsz = XTC_COMPAT_NEWER($t, $sz) +/" >> "$out/newer.sed"
		echo "s/i = sizeof($t); i < bigsz/i = XTC_COMPAT_NEWER($t, $sz); i < bigsz/" >> "$out/newer.sed"
		echo "compat-check: the newer-struct case for $t is sized from HEAD's $sz bytes when larger"
	done < "$out/head-sizes.txt"
	{
		echo '#define XTC_COMPAT_NEWER(T, h) (sizeof(T) > (size_t)(h) ? sizeof(T) : (size_t)(h))'
		sed -f "$out/newer.sed" "$out/consumer.c"
	} > "$out/consumer-newer.c"
	mv "$out/consumer-newer.c" "$out/consumer.c"
fi
# shellcheck disable=SC2086  # $libs is a word list
$CC -std=c11 -D_GNU_SOURCE -g -I"$out/base-prefix/include" \
    -c -o "$out/consumer.o" "$out/consumer.c" &&
    $CC -o "$out/consumer-static" "$out/consumer.o" \
        "$out/head-build/libxtc.a" -pthread -lm $libs || {
	echo "compat-check: FAIL: $base's consumer does not link against HEAD's libxtc.a" >&2
	exit 1
}
rc=0
"$out/consumer-static" > "$out/static.log" 2>&1 || rc=$?
tail -3 "$out/static.log"
if [ "$rc" -ne 0 ]; then
	echo "compat-check: FAIL: $base consumer against HEAD libxtc.a exited $rc (log $out/static.log)"
	exit 1
fi
if ls "$out"/head-build/libxtc.so.* >/dev/null 2>&1; then
	# shellcheck disable=SC2086
	$CC -o "$out/consumer-shared" "$out/consumer.o" -L"$out/head-build" \
	    -lxtc -pthread -lm $libs &&
	    LD_LIBRARY_PATH="$out/head-build" "$out/consumer-shared" \
	        > "$out/shared.log" 2>&1 || {
		tail -3 "$out/shared.log"
		echo "compat-check: FAIL: $base consumer against HEAD libxtc.so (log $out/shared.log)"
		exit 1
	}
	tail -1 "$out/shared.log"
fi
echo "compat-check: OK: $base consumer runs against HEAD's library"
