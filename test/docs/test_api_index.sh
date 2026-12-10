#!/bin/sh
# test/docs/test_api_index.sh -- the function index in docs/API.md is
# current.
#
# scripts/gen_api_index.py generates one row per exported function
# (header, tier, version node, man page, an example that calls it) from
# the headers, dist/libxtc.map, the man pages, and the examples.  This
# gate regenerates the block and fails if the committed one differs, so a
# new function, a moved declaration, or a new example caller lands in the
# index in the same commit.  Fix: python3 scripts/gen_api_index.py.
set -eu
: "${XTC_SRC_DIR:?XTC_SRC_DIR must be set}"
if ! command -v python3 >/dev/null 2>&1; then
	echo "  [api-index] SKIP: python3 not on PATH"
	exit 0
fi
exec python3 "$XTC_SRC_DIR/scripts/gen_api_index.py" --check
