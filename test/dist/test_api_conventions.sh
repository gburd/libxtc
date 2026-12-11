#!/bin/sh
# test/dist/test_api_conventions.sh -- merge gate for the mechanical API
# conventions (AGENTS.md "API conventions", the rules marked [GATE]).
#
# scripts/api_conventions.py checks that every function in a
# dist/libxtc.map node from XTC_2.8 on has an @context tag, takes no
# inline function-pointer parameter and names every parameter; that every
# function-pointer typedef in an installed header ends in _fn; and that
# every xtc_*_opts_t is size-first with an XTC_*_OPTS_INIT (the structs
# that predate the rule are listed in the script).  It self-tests on
# planted faults first.  The @context tags of all names, old and new,
# are test_context_tags.sh's.
set -eu
: "${XTC_SRC_DIR:?XTC_SRC_DIR must be set}"
if ! command -v python3 >/dev/null 2>&1; then
	echo "  [conventions] SKIP: python3 not on PATH"
	exit 0
fi
exec python3 -B "$XTC_SRC_DIR/scripts/api_conventions.py"
