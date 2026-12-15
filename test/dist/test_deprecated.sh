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
# A row whose old name is its new name keeps the name and changes a type
# or a code ("[same name]" in migrate-3.0.txt): it is still declared,
# the sed script leaves it, and it is no hand move.
same = {r[0] for r in gen_migrate.rows() if r[0] == r[1]}
rows = [r for r in gen_migrate.rows() if r[0] != r[1]]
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
missing = sorted(same - words)
if missing:
    sys.exit("  [deprecated] FAIL: [same name] rows no installed header"
             " declares: " + " ".join(missing))
print("  [deprecated] OK: %d table names; migrate-3.0.sed rewrites the"
      " plain renames, migrate-3.0.txt lists the %d to move by hand and"
      " the %d that keep their name" % (len(rows), len(hand), len(same)))
EOF_PY

	# The "Renamed in 3.0" table has no bridge to call, so a fixture of
	# 2.x code stands in: it uses every renamed name, and its lines
	# marked "keep:" use names the sed script must leave alone (a
	# longer name that contains an old one, a same-prefix constant of
	# another header).  After the sed script, no old name of that table
	# is left, every new one is there, and the keep lines are unchanged.
	fix="$SRC/test/dist/migrate-3.0-fixture.txt"
	sed -E -f "$SRC/scripts/migrate-3.0.sed" "$fix" > "$work/fix.out"
	# shellcheck disable=SC2016  # the backquotes are literal
	sed -n '/<!-- renames3:begin -->/,/<!-- renames3:end -->/s/^| `\([A-Za-z0-9_]*\)\(()\)\{0,1\}` | `\([A-Za-z0-9_]*\)\(()\)\{0,1\}` |.*/\1 \3/p' \
	    "$SRC/docs/deprecations.md" > "$work/r3"
	bad3=""
	n3=0
	while read -r o n; do
		[ "$o" = "$n" ] && continue
		n3=$((n3 + 1))
		grep -qw "$o" "$fix" || bad3="$bad3 $o(not-in-fixture)"
		grep -qw "$o" "$work/fix.out" && bad3="$bad3 $o(left)"
		grep -qw "$n" "$work/fix.out" || bad3="$bad3 $n(missing)"
	done < "$work/r3"
	grep 'keep:' "$fix" > "$work/keep.in" || :
	grep 'keep:' "$work/fix.out" > "$work/keep.out" || :
	cmp -s "$work/keep.in" "$work/keep.out" || bad3="$bad3 (a-keep-line-changed)"
	if [ -n "$bad3" ]; then
		echo "  [deprecated] FAIL: migrate-3.0.sed on the 3.0 renames" \
			"fixture:$bad3" >&2
		exit 1
	fi
	echo "  [deprecated] OK: migrate-3.0.sed moves the fixture's uses of" \
		"the $n3 names renamed in 3.0"
fi
