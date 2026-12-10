#!/bin/sh
# dist/install_manlinks.sh -- install one man link per function name.
#
# Usage: install_manlinks.sh MAN3_SRC_DIR MAN3_DEST_DIR
#
# Most section 3 pages document a family: xtc_proc.3 names xtc_proc_spawn,
# xtc_send, xtc_recv and a hundred more in its NAME section.  man(1) finds
# a page by its file name, and through the names in a NAME section only
# when a whatis index has been built (makewhatis, mandb).  So without an
# index `man 3 xtc_proc_spawn` found nothing.  For each xtc_* name in a
# page's NAME section that has no file of its own, this writes
# MAN3_DEST_DIR/<name>.3 holding `.so man3/<page>.3`, the form the
# deprecated-name aliases in man/man3 already use, which mandoc and man-db
# both follow.  The __os_* pages of the internal layer are not installed
# and get no links.
#
# The name extraction is test/m0/test_man_coverage.sh's: mdoc .Nm lines,
# or a man(7) page's NAME text.  Run by `make install` (which passes the
# full destination, DESTDIR included) and by meson's install (which passes
# the man3 directory relative to the prefix; meson's install environment
# names the staged prefix); test/dist/test_man_links.sh checks the result.
set -eu
src=$1
dest=$2
if [ -n "${MESON_INSTALL_PREFIX:-}" ]; then
	case "$dest" in
	/*) dest="${DESTDIR:-}$dest" ;;
	*) dest="$MESON_INSTALL_DESTDIR_PREFIX/$dest" ;;
	esac
fi

for page in "$src"/*.3; do
	base=$(basename "$page" .3)
	case "$base" in __*) continue ;; esac
	# A page that is itself an alias names nothing of its own.
	head -n 1 "$page" | grep -q '^\.so ' && continue
	awk '
		/^\.S[Hh][ \t]+NAME/ { g = 1; next }
		/^\.S[Hh][ \t]/ { g = 0 }
		g && /^\.Nm[ \t]/ { print $2; next }
		g && !/^\./ { sub(/\\-.*/, ""); gsub(/,/, " "); print }
	' "$page" | tr -s ' \t' '\n' | grep -E '^xtc_[A-Za-z0-9_]+$' |
	sort -u | while IFS= read -r name; do
		# A name with a file of its own (its page, or an existing alias)
		# is installed as that file.
		[ -e "$src/$name.3" ] && continue
		printf '.so man3/%s.3\n' "$base" > "$dest/$name.3"
	done
done
