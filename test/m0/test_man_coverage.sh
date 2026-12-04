#!/bin/sh
# test/m0/test_man_coverage.sh -- D4
# Every exported function has a man page: its own page, an alias page,
# or an entry in some page's NAME section.
#
# "Exported" is read mechanically, never from a hand-kept list: every
# XTC_API function declared in the installed header set (LIB_HDRS_PUBLIC
# in dist/Makefile.in), which is the set dist/libxtc.map's xtc_* glob
# exports.  It is cross-checked against the names the map lists and,
# when XTC_BUILD_DIR holds a libxtc.a, against the archive's exported
# xtc_* text symbols, so a declaration this scan misses fails the gate
# instead of going unchecked.  The scan once read only PUBLIC: markers,
# and the headers that declare their surface with XTC_API alone
# (xtc_fs.h, xtc_batch.h, xtc_sched.h, half of xtc_proc.h) went
# unchecked: it saw 640 of the 718 exported functions.
#
# "A man page" means what man(1) and man -k find, so a .Fn mention in
# another function's prose does not count.  Pages are per-subsystem
# (named after their first function) with the rest of the subsystem in
# NAME, so the contract is "named by some page", not "has its own .3".
# The map also exports __xtc_recovery_* and __xtc_proc_recovery_slot;
# they are left out on purpose: they exist only for the
# xtc_proc_recovery_arm() macro to expand to and are not documented API.
set -eu
# sort and comm must agree on collation (see test/dist/test_api_reach.sh).
LC_ALL=C
export LC_ALL
: "${XTC_SRC_DIR:?}"

INC="$XTC_SRC_DIR/src/inc"
MANDIR="$XTC_SRC_DIR/man/man3"
MAP="$XTC_SRC_DIR/dist/libxtc.map"

tmp=$(mktemp -d "${TMPDIR:-/tmp}/xtc-d4.XXXXXX")
trap 'rm -f "$tmp"/*; rmdir "$tmp"' EXIT

# The installed public header set, as enumerated by LIB_HDRS_PUBLIC in
# the build.  Fall back to xtc.h + all xtc_*.h if the Makefile is
# absent.  Excludes internal-only headers (xtc_sim.h, xtc_tailcall.h,
# *_ext.h) which are not installed.
hdrs=$(awk '
	/^LIB_HDRS_PUBLIC[ \t]*=/ { grab = 1 }
	grab {
		n = split($0, a, /[ \t]+/);
		for (i = 1; i <= n; i++)
			if (a[i] ~ /\/xtc[_A-Za-z0-9]*\.h$/) {
				sub(/.*\//, "", a[i]);
				print a[i];
			}
		if ($0 !~ /\\[ \t]*$/) grab = 0;
	}
' "$XTC_SRC_DIR/dist/Makefile.in" 2>/dev/null | sort -u)
if [ -z "$hdrs" ]; then
	hdrs="xtc.h $(cd "$INC" && ls xtc_*.h 2>/dev/null)"
fi

# Every XTC_API declaration, joined across lines up to its ';' or '{',
# with comments stripped first (a comment may quote a prototype).  The
# function is the first xtc_ identifier followed by '(': a return type
# never has one, and a function-pointer parameter comes after the name.
xtc_api_decls() {
	awk '
		{ line = $0 }
		inblock {
			if (line ~ /\*\//) { sub(/.*\*\//, "", line); inblock = 0 }
			else next
		}
		{
			sub(/\/\/.*/, "", line)
			while (line ~ /\/\*.*\*\//) sub(/\/\*.*\*\//, "", line)
			if (line ~ /\/\*/) { sub(/\/\*.*/, "", line); inblock = 1 }
		}
		buf == "" && line !~ /^[ \t]*XTC_API[ \t]/ { next }
		{ buf = buf " " line }
		buf ~ /[;{]/ { print buf; buf = "" }
	' "$1"
}
xtc_api_names() {
	awk '{
		if (match($0, /(^|[^A-Za-z0-9_])xtc_[A-Za-z0-9_]+[ \t]*\(/)) {
			s = substr($0, RSTART, RLENGTH)
			sub(/^[^x]*/, "", s)
			sub(/[ \t]*\($/, "", s)
			print s
		}
	}' | sort -u
}
for h in $hdrs; do
	[ -f "$INC/$h" ] || continue
	xtc_api_decls "$INC/$h"
done | xtc_api_names >"$tmp/funcs"
n=$(grep -c . "$tmp/funcs" || true)
if [ "$n" -eq 0 ]; then
	echo "  [D4] FAIL: no XTC_API functions extracted from the headers" >&2
	exit 1
fi

# Cross-check 1: every xtc_ name the version script lists by name (the
# XTC_2.N nodes; XTC_2.0 is a glob) must be a function this scan found.
awk '
	/^XTC_[0-9.]+[ \t]*\{/ { node = 1 }
	node && /global:/ { glob = 1; next }
	node && /local:/ { glob = 0 }
	/^\}/ { node = 0; glob = 0 }
	glob { gsub(/[ \t;]/, ""); if ($0 ~ /^xtc_[A-Za-z0-9_]+$/) print }
' "$MAP" | sort -u >"$tmp/map"
bad=$(comm -23 "$tmp/map" "$tmp/funcs" | tr '\n' ' ')
if [ -n "$bad" ]; then
	echo "  [D4] FAIL: dist/libxtc.map names functions no installed" \
	    "header declares with XTC_API: $bad" >&2
	exit 1
fi

# Cross-check 2: the built archive's exported xtc_* text symbols, when
# there is one (the gate also runs from a bare source tree).  nm -gP is
# the portable form, and Mach-O prefixes '_' (see test_api_reach.sh).  A
# function compiled out of this configuration is only in the headers,
# which is fine; one in the archive that no header declares is not.
lib=${XTC_BUILD_DIR:+$XTC_BUILD_DIR/libxtc.a}
if [ -n "$lib" ] && [ -f "$lib" ] && command -v nm >/dev/null 2>&1; then
	nm -gP "$lib" 2>/dev/null |
	    awk '$2 == "T" { s = $1; sub(/^_/, "", s); if (s ~ /^xtc_/) print s }' |
	    sort -u >"$tmp/nm"
	# 2.1 does not install xtc_sim.h (2.2 does), but the map's xtc_*
	# glob exports its XTC_API test seams.  They are declared, so the
	# archive check knows them, and they are not consumer API, so they
	# need no page here; xtc_sim(3) documents the virtual clock.
	xtc_api_decls "$INC/xtc_sim.h" | xtc_api_names >"$tmp/seams"
	bad=$(comm -23 "$tmp/nm" "$tmp/funcs" | comm -23 - "$tmp/seams" |
	    tr '\n' ' ')
	if [ -n "$bad" ]; then
		echo "  [D4] FAIL: libxtc.a exports functions this scan did not" \
		    "find declared with XTC_API: $bad" >&2
		exit 1
	fi
	arch="checked against libxtc.a"
else
	arch="no libxtc.a to check against"
fi

# The names man(1) finds: each page's own name, and every name in a
# NAME section (mdoc .Nm lines, or a man(7) page's NAME text).
for m in "$MANDIR"/*.3; do
	basename "$m" .3
	awk '
		/^\.S[Hh][ \t]+NAME/ { g = 1; next }
		/^\.S[Hh][ \t]/ { g = 0 }
		g && /^\.Nm[ \t]/ { print $2; next }
		g && !/^\./ { sub(/\\-.*/, ""); gsub(/,/, " "); print }
	' "$m"
done | tr -s ' \t' '\n' | grep -E '^xtc_' | sort -u >"$tmp/named"
if [ ! -s "$tmp/named" ]; then
	echo "  [D4] FAIL: no man3 pages found in $MANDIR" >&2
	exit 1
fi

missing=$(comm -23 "$tmp/funcs" "$tmp/named" | tr '\n' ' ')
if [ -n "$missing" ]; then
	echo "  [D4] FAIL: exported functions no man3 page names (add each" \
	    "to a page's NAME, or give it a page): $missing" >&2
	exit 1
fi
echo "  [D4] OK: $n exported functions ($arch), each named by a man3 page"

# [D4b] Every XTC_E_* code a man page cites must exist in xtc.h.  xtc_cfg.3
# once documented XTC_E_EXIST, which never existed, so a caller switching on
# it could not compile and one reading the page was told the wrong code.
# The word boundaries are POSIX ERE: illumos grep has no \b.
bad=""
for c in $(cat "$MANDIR"/*.3 "$XTC_SRC_DIR"/man/man7/*.7 2>/dev/null |
    grep -ohE 'XTC_E_[A-Z_]+' | sort -u); do
	grep -qE "(^|[^A-Za-z0-9_])$c([^A-Za-z0-9_]|\$)" "$INC/xtc.h" ||
	    bad="$bad $c"
done
if [ -n "$bad" ]; then
	echo "  [D4b] FAIL: man pages cite error codes absent from xtc.h:$bad" >&2
	exit 1
fi
echo "  [D4b] OK: every XTC_E_* cited in the man pages exists in xtc.h"

# [D4c] Each header PUBLIC: marker's return type must match its XTC_API
# prototype.  The markers are the machine-readable API list (and the
# libxtc.map / symbol gates read them); xtc_cfg_session_bind's once said
# `int` for a function returning xtc_cfg_session_t *.
# Written as a function writing to a temp file, NOT inside $( ... ): the
# macOS /bin/sh (bash 3.2) cannot parse a `case ... ;;` nested in a
# command substitution ("syntax error near unexpected token `;;'"), which
# failed the CI macos job.
__d4c_scan() {
	for h in "$INC"/xtc*.h; do
		grep -oE 'PUBLIC:[^;]*[ *]xtc_[A-Za-z0-9_]+ __P' "$h" |
		    sed -E 's/^PUBLIC:[[:space:]]*//; s/ __P$//' |
		while IFS= read -r m; do
			name=$(printf '%s' "$m" | grep -oE 'xtc_[A-Za-z0-9_]+$')
			mret=$(printf '%s' "$m" | sed -E "s/$name\$//; s/[[:space:]]+/ /g; s/ \*/*/g; s/^ //; s/ \$//")
			proto=$(grep -hE "^XTC_API[^;(]*[ *]$name[[:space:]]*\(" "$h" | head -1)
			[ -n "$proto" ] || continue
			pret=$(printf '%s' "$proto" | sed -E "s/^XTC_API[[:space:]]+//; s/[ *]?$name[[:space:]]*\(.*//; s/[[:space:]]+/ /g; s/ \*/*/g; s/ \$//")
			if printf '%s' "$proto" | grep -qE "\*[[:space:]]*$name[[:space:]]*\("; then
				pret="$pret*"
			fi
			pret=$(printf '%s' "$pret" | sed -E 's/\*+/*/g')
			mret=$(printf '%s' "$mret" | sed -E 's/\*+/*/g')
			[ "$mret" = "$pret" ] || echo "$(basename "$h"):$name(marker '$mret' vs prototype '$pret')"
		done
	done
}
d4c_out=$(mktemp "${TMPDIR:-/tmp}/xtc-d4c.XXXXXX")
__d4c_scan > "$d4c_out"
bad=$(cat "$d4c_out")
rm -f "$d4c_out"
if [ -n "$bad" ]; then
	echo "  [D4c] FAIL: PUBLIC: marker return type disagrees with the prototype:" >&2
	echo "$bad" | sed 's/^/        /' >&2
	exit 1
fi
echo "  [D4c] OK: every PUBLIC: marker's return type matches its prototype"

# [D4d] xtc_strerror(3)'s table lists every code of xtc.h's xtc_err enum
# with its value, so appending a code without documenting it fails here.
bad=""
codes=$(sed -n '/^typedef enum xtc_err {/,/} xtc_err_t;/p' "$INC/xtc.h" |
    sed -n 's/^[[:space:]]*\(XTC_[A-Z_]*\)[[:space:]]*=[[:space:]]*\(-*[0-9]*\).*/\1:\2/p')
for cv in $codes; do
	c=${cv%%:*}
	v=$(printf '%s' "${cv#*:}" | sed 's/-/\\\\-/')
	grep -qE "^\.It Dv $c Ta $v Ta " "$MANDIR/xtc_strerror.3" ||
	    bad="$bad $c"
done
if [ -z "$codes" ]; then
	echo "  [D4d] FAIL: no xtc_err enum found in xtc.h" >&2
	exit 1
fi
if [ -n "$bad" ]; then
	echo "  [D4d] FAIL: xtc_strerror.3's code table lacks:$bad" >&2
	exit 1
fi
echo "  [D4d] OK: xtc_strerror.3 lists all $(echo "$codes" | wc -w | tr -d ' ') codes of xtc_err with their values"
