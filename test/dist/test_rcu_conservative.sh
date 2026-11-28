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

# The case names below are checked against this, so a rename fails the
# gate rather than passing it silently.
"$work/test_rcu" --list >"$work/list" 2>&1 || {
	cat "$work/list"; echo 'FAIL: test_rcu --list'; exit 1; }

# And every other fork case must still behave as the conservative path's
# design says.  That path keeps NOTHING, so the cases asserting a kept
# read side fail there BY DESIGN and are not in this list; what is left
# is the cases whose assertions hold either way.  Keep the criterion with
# the list: a new /fork_* case belongs in one or the other, and this is
# the only way to tell which.
#
# Not run, and why.  These assert the child KEPT something, which the
# conservative path does not do: /fork_parked_fiber,
# /fork_kept_loop_fini, /fork_unlock_after_refresh, /fork_after_gen_bump,
# /fork_from_fiber, /fork_child_thread_first, /fork_freed_task,
# /fork_during_churn, /fork_many_syncers, /fork_retiring,
# /fork_thread_pointer_reuse.  These need the owner table a no-key build
# does not have, and skip themselves here: /fork_key_collision,
# /fork_key_moved, and /fork_cold_warning -- which is about telling the
# conservative path's two fork-time REASONS apart, and on this build
# every fork takes it, so the distinction it asserts does not exist.
# /fork_no_key, checked above, is the case written FOR this build.
for t in \
    /m13/rcu/fork_other_reader \
    /m13/rcu/fork_inherited_callback \
    /m13/rcu/fork_parked_writer; do
	# munit exits 0 for a name it does not know ("No tests run"), so the
	# exit status alone would let a renamed or removed case pass this
	# loop having run NOTHING -- the vacuous pass the /fork_no_key check
	# above exists to close, one loop away.  So require the case to be
	# in --list, and then require its OK line.  Note that the OK-line
	# half is what caught /fork_cold_warning, which had been in this
	# list while SKIPPING on every run.
	grep -qx "$t" "$work/list" || {
		echo "FAIL: $t is not a test_rcu case (renamed or removed?)"
		echo 'the cases it does have:'; sed 's/^/    /' "$work/list"
		exit 1; }
	"$work/test_rcu" "$t" >"$work/t.log" 2>&1 || {
		cat "$work/t.log"; echo "FAIL: $t"; exit 1; }
	grep -q "$(basename "$t").*\[ OK" "$work/t.log" || {
		cat "$work/t.log"
		echo "FAIL: $t did not run (skipped?)"; exit 1; }
done
echo '[rcu-conservative] OK'
