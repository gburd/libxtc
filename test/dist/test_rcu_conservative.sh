#!/bin/sh
# test/dist/test_rcu_conservative.sh -- the rcu fork path that every
# target WITHOUT a verified thread-pointer key ships as its only path.
#
# 32-bit x86, arm32, POWER, s390x and riscv32 all take it, and nothing
# else in make check does: every host the project gates on has a key, so
# the #else arm, __rcu_owners_off and the conservative-path warning were
# only ever exercised by a reviewer who thought to build them.
# XTC_RCU_NO_TP_KEY forces the path (rcu.c's first key arm), and
# test_rcu's /fork_no_key case asserts what xtc_rcu(3) promises there:
# the child keeps no read sides, a grace period in it completes at once,
# the parent is unaffected, and the child reports it exactly once.
#
# Deliberately LEAN, like test_sched_policy_build.sh: one library build
# and one test binary, not a second make check.  The forced build is not
# otherwise shipped, so nothing else here needs to run against it.
set -eu
root="${XTC_SRC_DIR:-$(cd "$(dirname "$0")/../.." && pwd)}"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT HUP INT TERM
jobs=$(nproc 2>/dev/null || echo 2)

case "$(uname -s)" in
MINGW*|MSYS*|CYGWIN*)
	echo '[rcu-conservative] SKIP: no fork on Windows'; exit 0 ;;
esac

(cd "$work"
 "$root/dist/configure" --with-tls=none --without-liburing \
     CPPFLAGS=-DXTC_RCU_NO_TP_KEY >configure.log 2>&1
 "${MAKE:-make}" -j"$jobs" test_rcu >build.log 2>&1)

# The build must actually have no key, or the case below SKIPs and this
# gate passes vacuously -- which is the failure mode it exists to close.
cat > "$work/haskey.c" <<'SRC'
#include <stdio.h>
extern void *__xtc_rcu_tp_key(void);
int main(void) { return __xtc_rcu_tp_key() != NULL; }
SRC
libs=$(sed -n 's/^LIBS[[:space:]]*=[[:space:]]*//p' "$work/Makefile")
# shellcheck disable=SC2086  # libs holds several flags
"${CC:-cc}" -I"$work" -I"$root/src/inc" "$work/haskey.c" "$work/libxtc.a" \
    -lpthread -lm $libs -o "$work/haskey"
if "$work/haskey"; then
	:
else
	echo 'FAIL: XTC_RCU_NO_TP_KEY did not disable the key'; exit 1
fi

out=$("$work/test_rcu" /m13/rcu/fork_no_key 2>&1) || {
	printf '%s\n' "$out"; echo 'FAIL: /fork_no_key'; exit 1; }
printf '%s\n' "$out" | grep -q 'fork_no_key.*\[ OK' || {
	printf '%s\n' "$out"
	echo 'FAIL: /fork_no_key did not run (skipped?)'; exit 1; }

# And every other fork case must still behave as the conservative path's
# design says: it keeps nothing, so the cases that require a kept read
# side fail BY DESIGN there and are not run.  The ones that do not are.
for t in /m13/rcu/fork_other_reader /m13/rcu/fork_inherited_callback \
    /m13/rcu/fork_parked_writer /m13/rcu/fork_cold_warning; do
	"$work/test_rcu" "$t" >"$work/t.log" 2>&1 || {
		cat "$work/t.log"; echo "FAIL: $t"; exit 1; }
done
echo '[rcu-conservative] OK'
