#!/bin/sh
# test/dist/test_context_tags.sh -- merge gate for the calling-context tags.
#
# Every XTC_API declaration in an installed header (LIB_HDRS_PUBLIC in
# dist/Makefile.in) carries one @context tag (ANY, THREAD, LOOP, FIBER,
# PROC or HANDLER) in the comment above it, and every man3 page that
# names a tagged function has a CONTEXT section generated from the tags
# (AGENTS.md "API conventions"; xtc(7) CONVENTIONS).  The work is
# scripts/context_tags.py: --check for the headers, --man-check for the
# pages.  Fix a stale page with: python3 scripts/context_tags.py --man
#
# The gate first runs the checker on a fixture with one planted fault of
# each kind (no tag, an unknown tag, a function named twice, a named line
# for a function the comment does not document), so a checker that
# stopped seeing them fails here.
set -eu
: "${XTC_SRC_DIR:?XTC_SRC_DIR must be set}"
if ! command -v python3 >/dev/null 2>&1; then
	echo "  [context] SKIP: python3 not on PATH"
	exit 0
fi
PY="python3 -B $XTC_SRC_DIR/scripts/context_tags.py"
work=$(mktemp -d "${TMPDIR:-/tmp}/xtcctx.XXXXXX") || exit 1
trap 'find "$work" -delete 2>/dev/null || true' EXIT INT TERM

cat > "$work/good.h" <<'EOF'
/* One tag for the group.
 *
 * @context ANY
 */
XTC_API int xtc_a_create(void **out);
XTC_API void xtc_a_destroy(void *a);

/* A mixed group.
 *
 * @context ANY
 * @context FIBER xtc_a_wait
 */
XTC_API int xtc_a_wait(void *a, long timeout_ns);
XTC_API int xtc_a_count(const void *a);
/* @context PROC */
XTC_DEPRECATED("use xtc_a_wait")
XTC_API int xtc_a_old(void *a);
EOF
if ! $PY --check-file "$work/good.h" 2>"$work/good.err"; then
	echo "  [context] FAIL: the checker refused a correct fixture:" >&2
	cat "$work/good.err" >&2
	exit 1
fi
cat > "$work/bad.h" <<'EOF'
XTC_API int xtc_b_untagged(void);

/* An unknown tag.
 *
 * @context ANYWHERE
 */
XTC_API int xtc_b_unknown(void);

/* Named twice.
 *
 * @context ANY xtc_b_twice
 * @context LOOP xtc_b_twice
 */
XTC_API int xtc_b_twice(void);

/* A name the comment does not document.
 *
 * @context ANY
 * @context FIBER xtc_b_elsewhere
 */
XTC_API int xtc_b_here(void);
EOF
$PY --check-file "$work/bad.h" 2>"$work/bad.err" || :
for want in "xtc_b_untagged: no comment" "unknown tag @context ANYWHERE" \
    "xtc_b_twice named twice" "names xtc_b_elsewhere"; do
	if ! grep -q "$want" "$work/bad.err"; then
		echo "  [context] FAIL: the checker missed a planted fault" \
			"($want); it said:" >&2
		cat "$work/bad.err" >&2
		exit 1
	fi
done

$PY --check
$PY --man-check
echo "  [context] OK: every man page that names a tagged function has a" \
	"current CONTEXT section"
