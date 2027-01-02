#!/bin/sh
# test/dist/test_send_admission.sh -- merge/release gate for library sends.
#
# Enforces AGENTS.md API discipline rule 5, "Library messages" (the rule
# itself is in src/inc/proc_int.h, above __xtc_send_control).  A message
# the library sends has one of two admissions: USER (refused at the
# receiver's mailbox_cap) or CONTROL (never refused for a full mailbox,
# bounded by protocol instead).  The choice must be visible at every call
# site, so for every .c file under src/:
#
#  USER:    a call of xtc_send, xtc_send_owned, xtc_send_owned_dtor,
#           xtc_send_wait, __xtc_send_user, __xtc_send_wait_kind,
#           __xtc_send_owned_fd or __xtc_send_kind_dtor carries an
#           XTC_USER_SEND_OK marker that says why a refusal is
#           acceptable.
#  CONTROL: a call of __xtc_send_control carries an XTC_CONTROL_BOUND
#           comment that states the protocol's bound, and its result is
#           used or discarded with (void), never dropped by a bare call.
#
# A marker counts when it is on the call's line or anywhere in the same
# statement above it: the lines since the previous statement ended (a
# line ending in ';', '{' or '}', or a preprocessor line).  So the
# comment directly above a statement covers the call in it.  A function
# definition (the name at column 0, as BSD KNF writes it) is not a call.
#
# The script first checks itself against a fixture with one planted
# violation of each kind, so a gate that stopped seeing them fails.
#
# Exit 0 = clean, 1 = a violation.

set -u
SELF_DIR=$(cd "$(dirname "$0")" && pwd)
ROOT="${XTC_SRC_DIR:-$(cd "$SELF_DIR/../.." && pwd)}"

# Print "file:line: reason" for each violation in the files named.
scan() {
	awk '
	BEGIN {
		user = "(xtc_send|xtc_send_owned|xtc_send_owned_dtor|" \
		    "xtc_send_wait|__xtc_send_user|__xtc_send_owned_fd|" \
		    "__xtc_send_kind_dtor|__xtc_send_wait_kind)"
		ucall = "(^|[^_A-Za-z0-9])" user "[ \t]*\\("
		udef = "^" user "[ \t]*\\("
		ccall = "(^|[^_A-Za-z0-9])__xtc_send_control[ \t]*\\("
	}
	FNR == 1 { inblk = 0; region = "" }
	{
		# Strip comments (block and line) so a name in a comment is
		# never taken for a call; the markers are read from the raw
		# lines kept in region.
		line = $0; s = ""; i = 1; n = length(line)
		while (i <= n) {
			c2 = substr(line, i, 2)
			if (inblk) {
				if (c2 == "*/") { inblk = 0; i += 2 } else i++
			} else if (c2 == "/*") { inblk = 1; i += 2 }
			else if (c2 == "//") break
			else { s = s substr(line, i, 1); i++ }
		}
		region = region "\n" $0
		if (s ~ ucall && s !~ udef && region !~ /XTC_USER_SEND_OK/)
			print FILENAME ":" FNR ": a USER send with no " \
			    "XTC_USER_SEND_OK marker"
		if (s ~ ccall && s !~ /^__xtc_send_control/) {
			if (region !~ /XTC_CONTROL_BOUND/)
				print FILENAME ":" FNR ": a CONTROL send " \
				    "with no XTC_CONTROL_BOUND comment"
			if (s ~ /^[ \t]*__xtc_send_control[ \t]*\(/)
				print FILENAME ":" FNR ": a CONTROL send " \
				    "whose result is dropped without (void)"
		}
		t = s
		sub(/[ \t]+$/, "", t)
		if (t ~ /[;{}]$/ || t ~ /^[ \t]*#/)
			region = ""
	}' "$@"
}

# ---- the gate's own check: every planted violation is reported ------------
work=$(mktemp -d "${TMPDIR:-/tmp}/sendadm.XXXXXX") || exit 1
trap 'rm -f "$work"/*.c; rmdir "$work"' EXIT
cat > "$work/fixture.c" <<'EOF'
int
xtc_send(xtc_pid_t to, const void *data, size_t size)
{
	int rc;

	/* XTC_USER_SEND_OK: marked, so not reported. */
	rc = xtc_send(to, data, size);
	rc = xtc_send_owned(to, buf, size);
	if (rc == XTC_OK)
		rc = __xtc_send_user(owner, to, data, size, NULL, 0);
	/* XTC_CONTROL_BOUND: one per call, and voided. */
	(void)__xtc_send_control(NULL, to, data, size, NULL, 0);
	/* XTC_CONTROL_BOUND: one per call, but the result is dropped. */
	__xtc_send_control(NULL, to, data, size, NULL, 0);
	rc = __xtc_send_control(NULL, to, data, size, NULL, 0);
	return rc;
}
EOF
got=$(scan "$work/fixture.c" | sed 's/^[^:]*://')
want='8: a USER send with no XTC_USER_SEND_OK marker
10: a USER send with no XTC_USER_SEND_OK marker
14: a CONTROL send whose result is dropped without (void)
15: a CONTROL send with no XTC_CONTROL_BOUND comment'
if [ "$got" != "$want" ]; then
	echo "  [send-admission] FAIL: the gate misreads its own fixture"
	echo "  expected:"
	printf '%s\n' "$want" | sed 's/^/        /'
	echo "  got:"
	printf '%s\n' "$got" | sed 's/^/        /'
	exit 1
fi

# ---- the library -----------------------------------------------------------
files=$(find "$ROOT/src" -name '*.c' | sort)
# shellcheck disable=SC2086
bad=$(scan $files)
if [ -n "$bad" ]; then
	echo "  [send-admission] FAIL: a library send does not state its" \
	    "admission (AGENTS.md rule 5, src/inc/proc_int.h):"
	printf '%s\n' "$bad" | sed "s#^$ROOT/##; s/^/        /"
	exit 1
fi
n=$(printf '%s\n' $files | wc -l | tr -d ' ')
echo "  [send-admission] OK: every library send in $n files states its" \
    "admission"
exit 0
