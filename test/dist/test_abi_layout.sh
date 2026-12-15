#!/bin/sh
# test/dist/test_abi_layout.sh -- the struct-layout gate (2.0 ABI).
#
# Every public struct's sizeof, alignment, and every field's offset and
# size, on this target, must equal the committed table test/abi/layout.txt.
# A layout change is a conscious act: rerun with XTC_ABI_LAYOUT_UPDATE=1
# and commit the new table together with the struct change (and, for a
# struct in the stable tier, a KNOWN_ISSUES / release-note entry saying
# why).  Appending a field to a size-first struct is allowed in a minor;
# moving or resizing an existing field never is.
#
# The table is generated, not hand-written: test/abi/struct_fields.awk
# lists each `typedef struct ... } NAME;` in the installed headers and its
# top-level members; a C probe compiled against the headers prints the
# numbers.  The committed table is the Linux x86-64 one (glibc and musl
# agree: the only libc type embedded in a public struct is xtc_lwlock_t's
# pthread_mutex_t/cond_t, 40/48 bytes on both); on any other OS or data
# model the gate reports SKIP -- the numbers legitimately differ there
# (FreeBSD's pthread_mutex_t is a pointer), and the relative-order rules
# still hold by construction.
#
# Env: XTC_SRC_DIR (repo root), XTC_BUILD_DIR (for xtc_config.h), CC.

set -eu
LC_ALL=C; export LC_ALL   # stable sort order on every host
: "${XTC_SRC_DIR:?XTC_SRC_DIR must be set}"
: "${XTC_BUILD_DIR:?XTC_BUILD_DIR must be set}"
CC="${CC:-cc}"
SRC="$XTC_SRC_DIR"
INC="$SRC/src/inc"
TABLE="$SRC/test/abi/layout.txt"

work=$(mktemp -d "${TMPDIR:-/tmp}/abilayout.XXXXXX") || exit 1
trap 'find "$work" -delete 2>/dev/null || true' EXIT INT TERM

# The installed header set, from the Makefile (the single source of truth).
hdrs=$(sed -n '/^LIB_HDRS_PUBLIC/,/xtc_trace\.h$/p' "$SRC/dist/Makefile.in" |
	grep -oE 'xtc[a-z0-9_]*\.h' | sort -u)

{
	echo '#include <stddef.h>'
	echo '#include <stdio.h>'
	for h in $hdrs; do echo "#include \"$h\""; done
	# printf %s, not echo: dash's echo would expand the \n (SC2028)
	printf '%s\n' '#define S(T) printf("%s size=%zu align=%zu\n", #T, sizeof(T), _Alignof(T))'
	printf '%s\n' '#define F(T, f) printf("%s.%s off=%zu size=%zu\n", #T, #f, offsetof(T, f), sizeof(((T *)0)->f))'
	echo 'int main(void) {'
	for h in $hdrs; do
		awk -f "$SRC/test/abi/struct_fields.awk" "$INC/$h"
	done | sort -u | while IFS=: read -r t fields; do
		echo "S($t);"
		for f in $fields; do echo "F($t, $f);"; done
	done
	echo 'return 0; }'
} > "$work/probe.c"

if ! $CC -std=c11 -D_DEFAULT_SOURCE -I"$XTC_BUILD_DIR" -I"$INC" \
	-o "$work/probe" "$work/probe.c" 2> "$work/cc.err"; then
	echo "  [abi-layout] FAIL: the layout probe did not compile:" >&2
	head -20 "$work/cc.err" >&2
	exit 1
fi
"$work/probe" > "$work/layout.txt"
n=$(grep -c ' size=.*align=' "$work/layout.txt" || true)

model=$("$CC" -dM -E -x c /dev/null 2>/dev/null |
	grep -cE '#define (__x86_64__|__linux__) ' || true)
if [ "${XTC_ABI_LAYOUT_UPDATE:-0}" = 1 ]; then
	cp "$work/layout.txt" "$TABLE"
	echo "  [abi-layout] UPDATED: $TABLE ($n structs)"
	exit 0
fi
if [ "$model" -lt 2 ]; then
	echo "  [abi-layout] SKIP: table is for Linux x86-64; this target differs"
	exit 0
fi
if [ ! -f "$TABLE" ]; then
	echo "  [abi-layout] FAIL: $TABLE missing (XTC_ABI_LAYOUT_UPDATE=1 to create)" >&2
	exit 1
fi
if ! diff -u "$TABLE" "$work/layout.txt" > "$work/diff"; then
	echo "  [abi-layout] FAIL: public struct layout differs from test/abi/layout.txt:" >&2
	head -40 "$work/diff" >&2
	echo "  A layout change must be deliberate: rerun with" >&2
	echo "  XTC_ABI_LAYOUT_UPDATE=1, commit the table, and record it." >&2
	exit 1
fi

# The append rule, checked against the last RELEASED layout
# (test/abi/layout-released.txt, the table the newest release tag
# shipped; replace it with the new table when a release is cut).  A field
# a struct gained since then must start at or past that struct's released
# size.  One that starts inside it lies in the released struct's tail
# padding, which a caller built against that release passes UNSET: a
# 2.3 caller of xtc_exec_create sent .size 16 with bytes 12-15 holding
# stack garbage, and a 2.4 qos field there read it (compat-check caught
# it; this check catches the class before a consumer does).
#
# The table belongs to one major: its first line, "# major N", names the
# ABI major of the release it came from.  A major release breaks the ABI
# on purpose (a caller built against N-1 cannot load libxtc.so.N), so the
# rule binds only a tree of the same major; across a major it is skipped
# until the new major's first release replaces the table.
RELEASED="$SRC/test/abi/layout-released.txt"
rmajor=$(sed -n '1s/^# major \([0-9][0-9]*\)$/\1/p' "$RELEASED" 2>/dev/null)
tmajor=$(sed -e 's/^\([0-9]*\).*/\1/' "$SRC/dist/version.in")
if [ -f "$RELEASED" ] && [ -z "$rmajor" ]; then
	echo "  [abi-layout] FAIL: test/abi/layout-released.txt has no" \
	    "'# major N' first line" >&2
	exit 1
fi
if [ -f "$RELEASED" ] && [ "$rmajor" != "$tmajor" ]; then
	echo "  [abi-layout] SKIP: the append rule (layout-released.txt is" \
	    "major $rmajor's, this tree is $tmajor.x: no $tmajor.x release yet)"
elif [ -f "$RELEASED" ]; then
	bad=$(awk '
	    NR == FNR {
		if ($2 ~ /^size=/ && $3 ~ /^align=/) {
			sub(/^size=/, "", $2); rsize[$1] = $2
		} else if ($1 ~ /\./) {
			rfield[$1] = 1
		}
		next
	    }
	    $1 ~ /\./ && $2 ~ /^off=/ {
		split($1, tf, "."); t = tf[1]
		off = $2; sub(/^off=/, "", off)
		if ((t in rsize) && !($1 in rfield) && off + 0 < rsize[t] + 0)
			printf "%s at offset %s, inside the released %s bytes\n",
			    $1, off, rsize[t]
	    }' "$RELEASED" "$TABLE")
	if [ -n "$bad" ]; then
		echo "  [abi-layout] FAIL: a field added since the last release" \
		    "lies inside that release's struct:" >&2
		printf '    %s\n' "$bad" >&2
		echo "  Put it past the released size (a 64-bit type," \
		    "as xtc_fs_stat_t.kind is)." >&2
		exit 1
	fi
fi
echo "  [abi-layout] OK: $n public structs match test/abi/layout.txt"
