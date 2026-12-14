#!/bin/sh
# test/dist/test_wait_census.sh -- merge gate for the census of timed
# waits and calling-context refusals (docs/upgrading-3.0.md).
#
# scripts/wait_census.py reads the installed headers and fails when a
# timed call (a timeout_ns or deadline_ns parameter) does not say what it
# returns when the wait runs out; when a call in a dist/libxtc.map node
# from XTC_2.9 on returns XTC_E_AGAIN at its deadline or checks once for
# a negative timeout (new calls return XTC_E_TIMEDOUT and wait, as
# xtc_base.h says); and when the tables in docs/upgrading-3.0.md differ
# from what the headers say.  It self-tests on planted faults first.
# Fix a stale page with: python3 scripts/wait_census.py --write
set -eu
: "${XTC_SRC_DIR:?XTC_SRC_DIR must be set}"
if ! command -v python3 >/dev/null 2>&1; then
	echo "  [wait-census] SKIP: python3 not on PATH"
	exit 0
fi
exec python3 -B "$XTC_SRC_DIR/scripts/wait_census.py" --check
