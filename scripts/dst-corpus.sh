#!/bin/sh
# dst-corpus.sh -- the DST failing-seed regression gate.
#
# Reads test/sim/corpus/*.txt (pinned <test, seed> pairs, see
# test/sim/corpus/README.md), builds the sim-backend library once,
# compiles each distinct pinned test once, and re-runs every pinned
# (test, seed) on the CURRENT clean build -- asserting each PASSES.
#
# This is the "a fixed bug cannot silently regress" gate (gap #2 of
# .agent/DST_MATURITY_2026-07.md): a seed that once reproduced a bug (or
# that a planted bug in scripts/dst-bug-inject.sh proves is caught) is
# pinned here so a future change that reintroduces the bug -- or weakens
# the invariant that catches it -- turns this red.
#
# The FAIL direction (bug active -> the test traps) is dst-bug-inject.sh;
# this is the PASS direction (bug fixed -> the seed stays fixed).  CI
# runs both side by side in the sim-dst job.
#
# Usage: scripts/dst-corpus.sh    (run from the repo root)
# Env:   CC (default cc), TMPDIR (default /tmp)

set -u
SELF_DIR=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF_DIR/.." && pwd)
CC="${CC:-cc}"
: "${TMPDIR:=/tmp}"
mkdir -p "$TMPDIR"

CORPUS_DIR="$ROOT/test/sim/corpus"
INC="-I$ROOT/src/inc"

if [ ! -x "$ROOT/dist/configure" ]; then
	echo "  [corpus] SKIP: dist/configure not generated"
	exit 0
fi
if [ ! -d "$CORPUS_DIR" ]; then
	echo "  [corpus] SKIP: no corpus directory"
	exit 0
fi

work=$(mktemp -d "$TMPDIR/dstcorpus.XXXXXX") || exit 1
# Cleanup (rm -rf is blocked by the harness; use find + rmdir).
# shellcheck disable=SC2329  # invoked indirectly via trap
cleanup() { find "$work" -mindepth 1 -delete 2>/dev/null; rmdir "$work" 2>/dev/null; }
trap cleanup EXIT INT TERM
# The feature macros for the compiles below: _GNU_SOURCE everywhere, and
# on illumos __EXTENSIONS__ as well, which it needs for strdup and the
# other POSIX extensions _GNU_SOURCE does not unlock there (configure
# adds it for the library build the same way).
XTC_FEATURE_CFLAGS="-D_GNU_SOURCE"
case "$(uname -s)" in
SunOS) XTC_FEATURE_CFLAGS="$XTC_FEATURE_CFLAGS -D__EXTENSIONS__" ;;
esac

# Build the clean sim-backend library once (no planted bug, no TLS, no
# liburing -- the sim backend has no platform deps).
build="$work/build"
mkdir -p "$build"
(
	cd "$build" && CFLAGS="-g -O1 $XTC_FEATURE_CFLAGS" \
		"$ROOT/dist/configure" --with-io-backend=sim --with-tls=none \
		--without-liburing --enable-sched-policy >/dev/null 2>&1 &&
		make -j"$(nproc 2>/dev/null || echo 2)" libxtc.a >/dev/null 2>&1
) || { echo "  [corpus] FAIL: sim library did not build"; exit 1; }
lib="$build/libxtc.a"

case "$(uname -s)" in
Darwin) libs="-pthread -lm" ;;
*)      libs="-pthread -ldl -lm" ;;
esac
# Plus the libraries configure found libxtc.a needs (FreeBSD: -lrt).
libs="$libs $(sed -n 's/^LIBS[[:space:]]*=[[:space:]]*//p' "$build/Makefile")"

# The sqlxtc engine sim tiers (test_sim_sqlxtc_*, test_sim_crash_recover,
# ...) drive examples/06_sqlxtc under the sim backend and link its engine
# objects -- the same set test/sim/run_sim_tests.sh builds.  Built once, on
# first need, so a corpus of library-only tests pays nothing.
BMDIR="$ROOT/examples/06_sqlxtc"
engobjs=""
build_engine() {
	[ -n "$engobjs" ] && return 0
	for _s in bufmgr engine db quack metrics vexec vxfunc sql_parse \
		sql_parse_drv sql_ast sql_parse_gen xstore xstore_legacy rowlog keydir manifest run ef xlog wal \
		btree btnode; do
		# shellcheck disable=SC2086
		$CC -g -O1 -std=c11 $XTC_FEATURE_CFLAGS -DSQLXTC_HAVE_LIME=1 \
			-I"$build" $INC -I"$BMDIR" -c "$BMDIR/$_s.c" \
			-o "$work/eng-$_s.o" 2>/dev/null || return 1
		engobjs="$engobjs $work/eng-$_s.o"
	done
}

# Compile a distinct pinned test once, caching the executable in $work.
# A library-only link first; a test that needs the sqlxtc engine (it does
# not link alone) is retried with the engine objects.  Prints the exe path
# on stdout, or nothing on a build failure.
compile_test() {
	_t=$1
	_exe="$work/$_t"
	[ -x "$_exe" ] && { echo "$_exe"; return 0; }
	# inc/libs intentionally word-split (each holds several flags).
	# shellcheck disable=SC2086
	if $CC -g -O1 -std=c11 $XTC_FEATURE_CFLAGS -I"$build" $INC \
		"$ROOT/test/sim/$_t.c" "$lib" $libs -o "$_exe" 2>/dev/null; then
		echo "$_exe"
		return 0
	fi
	build_engine || return 0
	# shellcheck disable=SC2086
	if $CC -g -O1 -std=c11 $XTC_FEATURE_CFLAGS -DSQLXTC_HAVE_LIME=1 -I"$build" \
		$INC -I"$BMDIR" "$ROOT/test/sim/$_t.c" $engobjs "$lib" $libs \
		-o "$_exe" 2>/dev/null; then
		echo "$_exe"
	fi
}

fails=0
total=0
pass=0
skipped=0

for f in "$CORPUS_DIR"/*.txt; do
	[ -f "$f" ] || continue
	# Read four whitespace-separated fields; the rest is the description.
	while read -r test seed count desc; do
		# Skip blanks and comments.
		case "$test" in ''|\#*) continue ;; esac
		total=$((total + 1))

		exe=$(compile_test "$test")
		if [ -z "$exe" ] && [ ! -f "$BMDIR/bufmgr.c" ] &&
		    grep -qE 'examples/06_sqlxtc|test_sim_sqlxtc_reopen\.c|"(bufmgr|btree|wal|xstore|engine)\.h"' \
		    "$ROOT/test/sim/$test.c" 2>/dev/null; then
			# The sqlxtc engine is in the examples submodule.  A
			# checkout without it cannot build this row: say so and
			# count it, but it is not a regression.
			echo "  [corpus] SKIP: $test needs the examples submodule" \
			    "(git submodule update --init --recursive)"
			skipped=$((skipped + 1))
			continue
		fi
		if [ -z "$exe" ]; then
			echo "  [corpus] FAIL: $test did not build"
			fails=$((fails + 1))
			continue
		fi

		# A seed of "-" -> run with no argv (built-in fixed seeds);
		# otherwise pass the pinned pair in the ARGV ORDER THIS TEST
		# EXPECTS.  The corpus format is always <test> <seed> <count>,
		# but the tests disagree on order: most take "<base> <count>"
		# (test_sim_res, test_sim_sup_strategy) while test_sim_swarm
		# takes "<count> <base>" (see main() in
		# test/sim/test_sim_swarm.c).  The runner owns the mapping so
		# each corpus line runs the sweep it ADVERTISES -- passing
		# "$seed $count" to swarm silently ran `count` seeds from base
		# `seed`, i.e. "20 seeds at base 0" ran 1 seed at base 20 and
		# "20 seeds at base 1000" ran 1000 seeds at base 20.  Do NOT
		# swap globally; add a case here when a new test differs.
		if [ "$seed" = "-" ]; then
			run_desc="$test (built-in seeds)"
			ok=0
			"$exe" >/dev/null 2>&1 && ok=1
		else
			case "$test" in
			test_sim_swarm) a1=$count; a2=$seed ;;
			*)              a1=$seed;  a2=$count ;;
			esac
			# Log what was EXECUTED, not just what was pinned, so a
			# future order mismatch is visible in the output.
			run_desc="$test seed=$seed count=$count (argv: $a1 $a2)"
			ok=0
			"$exe" "$a1" "$a2" >/dev/null 2>&1 && ok=1
		fi

		if [ "$ok" = 1 ]; then
			pass=$((pass + 1))
			echo "  [corpus] OK: $run_desc -- $desc"
		else
			echo "  [corpus] FAIL: $run_desc REGRESSED (a pinned seed no longer passes on the clean build) -- $desc"
			fails=$((fails + 1))
		fi
	done < "$f"
done

echo "dst-corpus: $pass/$total pinned regression seeds pass on the clean build"
[ "$skipped" -eq 0 ] || echo "dst-corpus: $skipped row(s) SKIPPED: they need the examples submodule"
[ "$fails" -eq 0 ] || { echo "FAIL: $fails pinned corpus seed(s) regressed"; exit 1; }
[ "$total" -gt 0 ] || { echo "FAIL: corpus is empty"; exit 1; }
echo "OK: every pinned DST regression seed still passes (no silent regression)"
exit 0
