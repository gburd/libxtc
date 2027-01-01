#!/bin/sh
# test/dist/test_tls_dtor.sh -- a thread-exit destructor must not touch
# its own thread's thread-local storage.
#
# On macOS dyld frees a thread's _Thread_local block in a pthread key
# destructor of its own, which can run before libxtc's, so a destructor
# that reads or writes a thread-local variable is a use-after-free there
# (docs/libc-matrix.md).  glibc, musl, the BSDs and illumos keep the
# block until the destructors finish, so nothing on Linux can show it.
# This gate finds every destructor libxtc registers (the function passed
# to pthread_key_create, __os_tls_create or __os_thread_atexit) and
# fails when its body names an XTC_THREAD_LOCAL (or _Thread_local,
# __thread) variable declared in the same file.  A destructor must take
# what it frees from its own argument.
#
# A line marked XTC_TLS_DTOR_OK is exempt.  The one reason for it is that
# the line is not compiled on macOS.
#
# Exit 0 = clean, 1 = a destructor touches thread-local storage.

set -u
SELF_DIR=$(cd "$(dirname "$0")" && pwd)
ROOT="${XTC_SRC_DIR:-$(cd "$SELF_DIR/../.." && pwd)}"
fail=0
checked=0

for f in $(find "$ROOT/src" \( -name '*.c' -o -name '*.h' \) | \
    grep -v '/inc/compat/'); do
	dtors=$(sed -n \
	    -e 's/.*pthread_key_create([^,]*,[[:space:]]*\([A-Za-z_][A-Za-z0-9_]*\)).*/\1/p' \
	    -e 's/.*__os_tls_create([^,]*,[[:space:]]*\([A-Za-z_][A-Za-z0-9_]*\)).*/\1/p' \
	    -e 's/.*__os_thread_atexit([[:space:]]*\([A-Za-z_][A-Za-z0-9_]*\),.*/\1/p' \
	    "$f" | sort -u)
	[ -n "$dtors" ] || continue
	# The thread-local names this file declares (the identifier before
	# the first '[', '=' or ';' on an XTC_THREAD_LOCAL line).
	tls=$(awk '
	    /^[[:space:]]*(static[[:space:]]+)?(extern[[:space:]]+)?(XTC_THREAD_LOCAL|_Thread_local|__thread)[[:space:]]/ {
		line = $0
		sub(/[[:space:]]*(\[|=|;).*/, "", line)
		n = split(line, w, /[^A-Za-z0-9_]+/)
		while (n > 0 && w[n] == "") n--
		if (n > 0) print w[n]
	    }' "$f" | sort -u)
	if [ -z "$tls" ]; then
		continue
	fi
	for d in $dtors; do
		[ "$d" = NULL ] && continue
		# The body: from the line naming the function at column 0 to
		# the next line that is a lone closing brace.
		body=$(awk -v fn="$d" '
		    $0 ~ "^" fn "\\(" { on = 1; next }
		    on && /^}/ { exit }
		    on { print }' "$f")
		[ -n "$body" ] || continue
		checked=$((checked + 1))
		for v in $tls; do
			if printf '%s\n' "$body" | grep -v 'XTC_TLS_DTOR_OK' |
			    grep -Ev '^[[:space:]]*/?[*]' |
			    grep -qE "(^|[^A-Za-z0-9_])$v([^A-Za-z0-9_]|$)"; then
				echo "  [tls_dtor] FAIL: ${f#"$ROOT"/}: $d names" \
				    "thread-local $v"
				fail=1
			fi
		done
	done
done

if [ "$checked" -eq 0 ]; then
	echo "  [tls_dtor] FAIL: found no thread-exit destructor to check"
	exit 1
fi
if [ "$fail" -ne 0 ]; then
	echo "  [tls_dtor] a destructor must take what it frees from its argument"
	exit 1
fi
echo "  [tls_dtor] OK: $checked thread-exit destructor(s) touch no thread-local"
exit 0
