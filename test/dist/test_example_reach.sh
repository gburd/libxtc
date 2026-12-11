#!/bin/sh
# test/dist/test_example_reach.sh -- every exported function has a use
# case in an example.
#
# scripts/example_reach.py takes the export list from the headers and
# counts a function as covered when a non-test program under examples/ or
# a running doc snippet uses it (the allowlist, test/dist/
# example_reach_allow.txt, adds an example's own DST program for xtc_sim_*
# and xtc_inject_*, and the replacement's use for a deprecated name).
#
# Until every header group has its examples the gate is informational: it
# prints how many functions have no use yet and passes.  Set
# XTC_EXAMPLE_REACH=check to fail on any gap (the lead flips the default
# when the examples land).  A malformed or stale allowlist line fails in
# either mode.  Without the examples submodule it skips.
set -eu
: "${XTC_SRC_DIR:?XTC_SRC_DIR must be set}"
if ! command -v python3 >/dev/null 2>&1; then
	echo "  [example-reach] SKIP: python3 not on PATH"
	exit 0
fi
mode=--report
if [ "${XTC_EXAMPLE_REACH:-report}" = check ]; then
	mode=--check
fi
exec python3 "$XTC_SRC_DIR/scripts/example_reach.py" "$mode"
