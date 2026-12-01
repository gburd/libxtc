#!/bin/sh
# test/m0/test_man_lint.sh -- D5
# Lint every man page with mandoc.  Skipped if mandoc is missing.
set -eu
: "${XTC_SRC_DIR:?}"
if ! command -v mandoc >/dev/null 2>&1; then
	echo "  [D5] SKIP: mandoc not installed"
	exit 0
fi

bad=0
# From man/, so the ".so man3/<page>.3" alias of a deprecated name
# resolves the way man(1) resolves it.
cd "$XTC_SRC_DIR/man"
for m in man3/*.3 man7/*.7; do
	[ -f "$m" ] || continue
	# Check only for ERROR-level lint issues; WARNINGs vary across
	# mandoc versions (FreeBSD's mandoc is stricter than Linux's)
	# and don't represent real defects -- "unusual Xr order" and
	# "new sentence, new line" are stylistic preferences.
	if ! out=$(mandoc -T lint -W error "$m" 2>&1); then
		echo "  [D5] FAIL: $m" >&2
		echo "$out" >&2
		bad=$((bad+1))
	elif printf '%s' "$out" | grep -q ': ERROR:'; then
		echo "  [D5] FAIL: $m: $out" >&2
		bad=$((bad+1))
	fi
done
[ "$bad" -eq 0 ] || exit 1
echo "  [D5] OK: every man page passes mandoc lint"

# [D5b] Every .Xr to a libxtc page must resolve.  mandoc's lint does not
# check that a cross-reference target exists, so xtc_fs.3 shipped an
# .Xr xtc_aligned_alloc 3 for which there was no page and no .so alias:
# `man xtc_aligned_alloc` simply failed.  A target resolves when it has
# its own page, an alias file, or an .Nm entry in some page -- the
# project documents most functions as .Nm aliases inside a subsystem
# page, which is what man -k finds.  Only xtc_* targets are checked: a
# reference to malloc(3) or tmpfs(5) is the host's to provide.
nms=$(grep -h '^\.Nm' man3/*.3 2>/dev/null)
bad=""
for t in $(cat man3/*.3 man7/*.7 2>/dev/null |
    sed -n 's/^\.Xr  *\(xtc_[A-Za-z0-9_]*\)  *[0-9].*/\1/p' | sort -u); do
	[ -f "man3/$t.3" ] && continue
	printf '%s\n' "$nms" | grep -qE "^\.Nm[ 	]+$t( |,|\$)" ||
	    bad="$bad $t"
done
if [ -n "$bad" ]; then
	echo "  [D5b] FAIL: .Xr targets with no page, alias or .Nm entry:$bad" >&2
	exit 1
fi
echo "  [D5b] OK: every xtc_* .Xr target resolves to a page or an .Nm entry"
