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
# It fails on any exported function with no use, naming each one, and on
# a malformed or stale allowlist line.  XTC_EXAMPLE_REACH=report prints
# the count and passes instead, for a local run in the middle of a series
# that adds an export before its example (a stale allowlist line still
# fails).  Without the examples submodule it skips.
set -eu
: "${XTC_SRC_DIR:?XTC_SRC_DIR must be set}"
if ! command -v python3 >/dev/null 2>&1; then
	echo "  [example-reach] SKIP: python3 not on PATH"
	exit 0
fi
mode=--check
if [ "${XTC_EXAMPLE_REACH:-check}" = report ]; then
	mode=--report
fi
exec python3 "$XTC_SRC_DIR/scripts/example_reach.py" "$mode"
