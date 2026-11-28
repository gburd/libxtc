#!/bin/sh
# test/dist/test_rcu_nocall.sh -- the rcu fork handler makes NO CALL.
#
# Why this is a gate and not a comment: the property is load-bearing and
# it has broken three times during development.  On FreeBSD
# pthread_cond_init allocates with the public, interposable calloc, and
# libthr runs child handlers in registration order, so libxtc's
# load-time handler runs while the prepare handler of an allocator
# registered later still holds that allocator's lock.  A handler that
# called into the allocator would hang every fork child of every program
# linked against libxtc (measured: REREVIEW-lts218 B2).  Each of the
# three breakages was a compiler's choice, not a source change anyone
# would notice in review -- clang -O2 turning a loop of NULL stores into
# `call memset`, clang -O0 emitting six `call memcpy` for struct
# assignments, gcc -O0 emitting calls to two static helpers -- and each
# was caught by a person disassembling by hand.  Nothing would have
# caught the fourth.
#
# So: disassemble __rcu_atfork_child out of the BUILT library and fail on
# any call instruction.  Mnemonic field only, because a naive regex
# matches the `%bl` register operand and local jump targets.
#
# Skips rather than fails when the property does not apply or cannot be
# read: an instrumented build (a sanitizer runtime DOES instrument the
# handler, which is why test_rcu skips the fork cases under TSan), a
# target with no fork and so no handler (Windows), or a toolchain with
# no disassembler.
#
# Env: XTC_BUILD_DIR (the build tree; default .), CC.
set -u
B=${XTC_BUILD_DIR:-.}
CC=${CC:-cc}
A=$B/libxtc.a
SYM=__rcu_atfork_child

if [ ! -f "$A" ]; then
	echo "  [rcu_nocall] SKIP: no $A"
	exit 0
fi
if ! command -v objdump >/dev/null 2>&1; then
	echo "  [rcu_nocall] SKIP: no objdump"
	exit 0
fi

# An instrumented build calls into its runtime from every function.
CF=$(sed -n 's/^CFLAGS[[:space:]]*=[[:space:]]*//p' "$B/Makefile" 2>/dev/null)
case "$CF" in
*-fsanitize=*|*--coverage*|*-fprofile*)
	echo "  [rcu_nocall] SKIP: instrumented build"
	exit 0 ;;
esac

W=$(mktemp -d "${TMPDIR:-/tmp}/xtc_rcu_nocall.XXXXXX") || exit 1
trap 'rm -rf "$W"' EXIT INT TERM

# calls_in OBJ: count call instructions in SYM, by mnemonic.  Prints the
# count, or "nosym" when SYM is not in OBJ.
calls_in() {
	objdump -d --no-show-raw-insn "$1" > "$W/dis" 2>/dev/null || {
		echo nosym; return; }
	awk -v s="<$SYM>:" '
		index($0, s) { f = 1; next }
		f && /^$/ { exit }
		f { print }' "$W/dis" > "$W/fn"
	if [ ! -s "$W/fn" ]; then
		echo nosym; return
	fi
	awk -F'\t' 'NF > 1 { split($2, a, " "); print a[1] }' "$W/fn" > "$W/mn"
	grep -cxE 'call|callq|bl|blr|blx|jal|jalr|bsr|jalrc' "$W/mn" || true
}

# Name what the calls are, for a failure message worth reading.
show_calls() {
	awk -F'\t' 'NF > 1 {
		split($2, a, " ")
		if (a[1] ~ /^(call|callq|bl|blr|blx|jal|jalr|bsr)$/)
			print "            " $2
	}' "$W/fn" | sort | uniq -c | sort -rn | head -20
}

fail=0
checked=0

# 1. The static library, which every static consumer links.
n=$(calls_in "$A")
if [ "$n" = nosym ]; then
	echo "  [rcu_nocall] SKIP: no $SYM in $A (no fork on this target?)"
	exit 0
fi
checked=$((checked + 1))
if [ "$n" != 0 ]; then
	echo "  [rcu_nocall] FAIL: $SYM makes $n call(s) in libxtc.a:" >&2
	show_calls >&2
	fail=1
fi

# 2. The shared library, which is what actually ships and where the
#    linker could in principle have introduced one.
for so in "$B"/libxtc.so.*.*.* "$B"/libxtc.so "$B"/libxtc.dylib; do
	[ -f "$so" ] || continue
	m=$(calls_in "$so")
	[ "$m" = nosym ] && continue
	checked=$((checked + 1))
	if [ "$m" != 0 ]; then
		echo "  [rcu_nocall] FAIL: $SYM makes $m call(s) in $so:" >&2
		show_calls >&2
		fail=1
	fi
	break
done

[ "$fail" = 0 ] || exit 1
echo "  [rcu_nocall] OK: $SYM makes no call ($checked object(s) checked)"
