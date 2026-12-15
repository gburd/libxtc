#!/bin/sh
# test/dist/test_deprecated.sh -- XTC_DEPRECATED (src/inc/xtc_export.h)
# compiles, warns on use with the given message, and is silenced by
# XTC_NO_DEPRECATION_WARNINGS.  A C++ build checks the [[deprecated]] form
# when a C++ compiler is present.
set -eu
: "${XTC_SRC_DIR:?XTC_SRC_DIR must be set}"
CC="${CC:-cc}"
SRC="$XTC_SRC_DIR"
t="$SRC/test/abi/test_deprecated.c"
work=$(mktemp -d "${TMPDIR:-/tmp}/xtcdep.XXXXXX") || exit 1
trap 'find "$work" -delete 2>/dev/null || true' EXIT INT TERM

$CC -std=c11 -I"$SRC/src/inc" -o "$work/t" "$t" 2> "$work/warn"
"$work/t" >/dev/null
if ! grep -q 'deprecated' "$work/warn" || \
   ! grep -q 'use xtc_abi_new_api' "$work/warn"; then
	echo "  [deprecated] FAIL: a use of an XTC_DEPRECATED function did not" \
		"warn with its message:" >&2
	cat "$work/warn" >&2
	exit 1
fi
$CC -std=c11 -DXTC_NO_DEPRECATION_WARNINGS -I"$SRC/src/inc" \
	-o "$work/t2" "$t" 2> "$work/warn2"
if grep -q 'deprecated' "$work/warn2"; then
	echo "  [deprecated] FAIL: XTC_NO_DEPRECATION_WARNINGS did not silence it" >&2
	exit 1
fi
cxx=""
for c in c++ g++ clang++; do
	if command -v "$c" >/dev/null 2>&1; then cxx=$c; break; fi
done
if [ -n "$cxx" ]; then
	$cxx -std=c++17 -x c++ -I"$SRC/src/inc" -o "$work/t3" "$t" 2> "$work/warn3"
	"$work/t3" >/dev/null
	grep -q 'deprecated' "$work/warn3" || {
		echo "  [deprecated] FAIL: C++ [[deprecated]] form did not warn" >&2
		exit 1
	}
fi

echo "  [deprecated] OK: XTC_DEPRECATED warns with its message (C${cxx:+, C++}), and is silenceable"

# 3.0 removed every name in the docs/deprecations.md table.  The 2.x
# user's tool is scripts/migrate-3.0.sed, which rewrites the names that
# kept their arguments and result, and migrate-3.0.txt, which lists the
# rest.  Both are generated from the table and must be current.  Run over
# a fixture that uses every old name, the sed script must leave exactly
# the names the text file says to move by hand, and every name it writes
# must be declared in an installed header.  No installed header may still
# declare an old name, except a "changed" row: a name 3.0 keeps with a new
# signature, which migrate-3.0.txt lists as a hand move.
if command -v python3 >/dev/null 2>&1; then
	if [ -z "${XTC_MIGRATE_SKIP_STALE:-}" ] &&
	    ! python3 -B "$SRC/scripts/gen_migrate.py" --check >&2; then
		echo "  [deprecated] FAIL: scripts/migrate-3.0.{sed,txt} are stale" >&2
		exit 1
	fi
	python3 -B - "$SRC" "$work" <<'EOF_PY' || exit 1
import glob, os, re, subprocess, sys
src, work = sys.argv[1], sys.argv[2]
sys.path.insert(0, os.path.join(src, "scripts"))
import gen_migrate  # noqa: E402
rows = list(gen_migrate.rows())
fix = os.path.join(work, "fixture.c")
with open(fix, "w") as f:
    for old, _, _, _ in rows:
        f.write("x(%s(a),%s);\n" % (old, old))
out = subprocess.run(["sed", "-E", "-f",
                      os.path.join(src, "scripts", "migrate-3.0.sed"), fix],
                     check=True, capture_output=True, text=True).stdout
left = set(re.findall(r"[A-Za-z0-9_]+", out)) & {r[0] for r in rows}
hand = set()
for line in open(os.path.join(src, "scripts", "migrate-3.0.txt")):
    m = re.match(r"([A-Za-z0-9_]+) -> ", line)
    if m:
        hand.add(m.group(1))
bad = sorted(left ^ hand)
if bad:
    sys.exit("  [deprecated] FAIL: the names migrate-3.0.sed leaves and the"
             " ones migrate-3.0.txt moves by hand differ: " + " ".join(bad))
text = ""
for h in sorted(glob.glob(os.path.join(src, "src", "inc", "xtc*.h"))):
    t = open(h, encoding="ascii").read()
    t = re.sub(r"/\*.*?\*/|//[^\n]*", " ", t, flags=re.S)
    # A header's file name (xtc_async.h) is not a declaration.
    text += re.sub(r"[A-Za-z0-9_]+\.h\b", " ", t)
words = set(re.findall(r"[A-Za-z0-9_]+", text))
still = sorted(r[0] for r in rows if r[0] in words and r[2] != "changed")
gone = sorted({r[1] for r in rows} - words)
if still:
    sys.exit("  [deprecated] FAIL: removed names still in an installed"
             " header: " + " ".join(still))
if gone:
    sys.exit("  [deprecated] FAIL: migrate-3.0 rewrites to names no"
             " installed header declares: " + " ".join(gone))
print("  [deprecated] OK: %d table names; migrate-3.0.sed rewrites the"
      " plain renames, migrate-3.0.txt lists the %d to move by hand"
      % (len(rows), len(hand)))
EOF_PY
fi
