#!/bin/sh
# test/dist/test_workflow_pins.sh
#
#	The GitHub workflows run other people's code.  Each outside action
#	must name a commit, since its tag can be moved, and only the job that
#	publishes may hold a token that writes.

set -eu
: "${XTC_SRC_DIR:?}"

D="$XTC_SRC_DIR/.github/workflows"
if [ ! -d "$D" ]; then
	echo "  [workflow-pins] SKIP: no .github/workflows in this tree"
	exit 0
fi

bad=0
for f in "$D"/*.yml "$D"/*.yaml; do
	[ -f "$f" ] || continue
	n=$(basename "$f")
	if grep -nE '^[^#]*uses["'\'']? *:' "$f" | grep -vE 'uses: +\./' |
	    grep -vE '@[0-9a-f]{40} +# v[0-9]'; then
		echo "  [workflow-pins] FAIL: $n: an action above has no" \
		    "commit (want: owner/name@<40 hex> # vX.Y.Z)"
		bad=1
	fi
	# A job is a key at two spaces under jobs:.  "-" is the whole file.
	# The word write counts on any line that is not a comment, whatever
	# YAML form it is in, so a step cannot use the word alone either; the
	# permission printed is the line's first word.
	got=$(awk '
	    /^[a-z]/ { job = "-"; top = ($1 == "permissions:") }
	    /^jobs:/ { jobs = 1 }
	    jobs && /^  [A-Za-z0-9_-]+:/ { job = $1; sub(/:.*/, "", job) }
	    top && /^  contents: read$/ { read = 1 }
	    !/^ *#/ && /(^|[^A-Za-z_])write([^A-Za-z_]|$)/ { print job ":" $1 }
	    END { if (!read) print "-:no-default" }' "$f" | tr '\n' ' ')
	case "$n" in
	release.yml) want="publish:contents: " ;;
	pages.yml) want="deploy:pages: deploy:id-token: " ;;
	*) want="" ;;
	esac
	if [ "$got" != "$want" ]; then
		echo "  [workflow-pins] FAIL: $n: write permissions" \
		    "(job:permission) are \"$got\", want \"$want\";" \
		    "the file's own default is contents: read"
		bad=1
	fi
done
[ "$bad" -eq 0 ] || exit 1
echo "  [workflow-pins] OK: every action names a commit; only publish and deploy may write"
