#!/bin/sh
# scripts/par-window-ab.sh -- the A/B that decides xtc_par's contended
# window, and the one to re-run after any change to par_spin,
# par_preempted or par_budget.
#
# The window is a POLICY, and a policy is decided by a distribution, not
# by a median: an earlier version of it shipped on medians that hid a
# tail where one stray gap on an idle host cost a run 16%.  So this
# script runs three arms of the SAME source in an ABBA block design and
# prints each arm's distribution next to the runs whose own trigger
# fired.
#
#   OFF    no window                       (CONTENDED_NS=0, the control)
#   W<ns>  the shipped trigger at <ns>     (CONTENDED_NS=<ns>)
#   HAIR   the single-gap trigger at 1 s   (planted bug 217, built from
#          the same source, so the comparison is the policy alone)
#
# Two workloads, because a window has to be judged on both at once:
#
#   hog     a busy loop on one pool CPU: a genuinely shared core, where
#           the window is supposed to win.
#   stray   ./stray, which burns a fixed burst on one pool CPU once per
#           period, with the period longer than any window under test.
#           Every gap it causes is therefore ISOLATED -- the input the
#           trigger must NOT react to.  The stray RATE has to be an
#           input and not a property of the night: one review session
#           saw 16 stray gaps in 100 runs and another 4 in 400, and a
#           policy that is only safe on a quiet night is not safe.
#
# The decision rule the window shipped under: default ON only if a shape
# removes the injected-stray tail (the runs that opened a window land
# inside the OFF arm's band, by distribution) AND keeps the shared gain
# at 100 and 200 us.  As of 2.6 no shape does both, so the window is off
# by default; docs/KNOWN_ISSUES.md has the table.
#
# Usage:
#   par-window-ab.sh BUILD_DIR HAIR_DIR OUTDIR hog|stray BLOCKS \
#       WORK_US DISPATCHES WIN_NS...
#
# BUILD_DIR  a normal build (bench_par_contended, stray)
# HAIR_DIR   a build of the same tree with -DXTC_DST_INJECT_BUG=217
#            (bench_par_contended there is the HAIR arm), or "-" to
#            skip that arm
#
# Example, the 2.6 table:
#   ./configure && make bench_par_contended stray
#   mkdir hair && (cd hair && CFLAGS='-O2 -g -DXTC_DST_INJECT_BUG=217' \
#       ../dist/configure && make bench_par_contended)
#   sh scripts/par-window-ab.sh . hair /tmp/pw stray 25 20 14000 \
#       1000000000 100000000 20000000
#   sh scripts/par-window-ab.sh . hair /tmp/pw hog   12 100 7500 \
#       1000000000 100000000 20000000
set -u

B=${1:?BUILD_DIR}
H=${2:?HAIR_DIR or -}
OUT=${3:?OUTDIR}
MODE=${4:?hog|stray}
BLOCKS=${5:?BLOCKS}
W=${6:?WORK_US}
N=${7:?DISPATCHES}
shift 7
WINS="$*"

: "${SPIN_NS:=300000}"
: "${BURST_US:=2000}"
: "${PERIOD_MS:=1100}"
: "${WORKERS:=8}"

TIP="$B/bench_par_contended"
HAIR="$H/bench_par_contended"
STRAY="$B/stray"

[ -x "$TIP" ] || { echo "no $TIP (make bench_par_contended)" >&2; exit 2; }
[ "$MODE" = hog ] || [ -x "$STRAY" ] ||
    { echo "no $STRAY (make stray)" >&2; exit 2; }
[ "$MODE" = hog ] || [ "$MODE" = stray ] ||
    { echo "mode is hog or stray" >&2; exit 2; }
if [ "$H" = - ]; then HAIR=""; elif [ ! -x "$HAIR" ]; then
	echo "no $HAIR (build with -DXTC_DST_INJECT_BUG=217, or pass -)" >&2
	exit 2
fi
mkdir -p "$OUT" || exit 2
if [ "$MODE" = hog ]; then HOGV=1; else HOGV=0; fi

# One run: the arm's disp/s, and its own preempts and windows, which are
# the in-arm control (an OFF run that saw the same trigger must lose
# nothing).
one() { # $1 binary  $2 contended_ns
	HOG=$HOGV SPIN_NS=$SPIN_NS CONTENDED_NS=$2 \
	    timeout 300 "$1" "$WORKERS" "$W" "$N" 2>/dev/null | awk '
		{ for (i = 1; i <= NF; i++) {
			if ($i ~ /^disp_per_s=/) { sub(/.*=/, "", $i); r = $i }
			if ($i ~ /^preempts=/)   { sub(/.*=/, "", $i); p = $i }
			if ($i ~ /^windows=/)    { sub(/.*=/, "", $i); w = $i }
		} }
		END { printf "%s %s %s\n", r, p, w }'
}

f="$OUT/$MODE$W.log"
: > "$f"
echo "# mode=$MODE work_us=$W dispatches=$N spin_ns=$SPIN_NS" \
    "workers=$WORKERS wins=$WINS burst_us=$BURST_US period_ms=$PERIOD_MS" \
    >> "$f"

b=1
while [ "$b" -le "$BLOCKS" ]; do
	# One interferer per block, killed at the block's end, so a failure
	# cannot leave it burning a core after the script returns.
	sp=""
	if [ "$MODE" = stray ]; then
		"$STRAY" "$WORKERS" "$BURST_US" "$PERIOD_MS" >/dev/null 2>&1 &
		sp=$!
		sleep 1
	fi
	# Forward then reverse, so no arm keeps a position: an earlier
	# fixed-order run of this A/B inverted its own result from
	# within-session drift alone.
	echo "OFF   $(one "$TIP" 0)" >> "$f"
	[ -n "$HAIR" ] && echo "HAIR  $(one "$HAIR" 1000000000)" >> "$f"
	for wn in $WINS; do
		echo "W$wn $(one "$TIP" "$wn")" >> "$f"
	done
	for wn in $(echo "$WINS" | tr ' ' '\n' | sed '1!G;h;$!d' | tr '\n' ' ')
	do
		echo "W$wn $(one "$TIP" "$wn")" >> "$f"
	done
	[ -n "$HAIR" ] && echo "HAIR  $(one "$HAIR" 1000000000)" >> "$f"
	echo "OFF   $(one "$TIP" 0)" >> "$f"
	if [ -n "$sp" ]; then
		kill -9 "$sp" 2>/dev/null
		wait "$sp" 2>/dev/null
	fi
	b=$((b + 1))
done

# Per arm: the distribution, and how many runs opened a window at all.
# A median alone cannot decide this; `fired` and `min` are the columns
# that caught the tail.
awk '
	/^#/ { next }
	NF == 4 {
		a = $1; v = $2 + 0; w = $4 + 0
		if (!(a in n)) { ord[++k] = a; lo[a] = v; hi[a] = v }
		n[a]++; s[a] += v
		if (v < lo[a]) lo[a] = v
		if (v > hi[a]) hi[a] = v
		if (w > 0) { fired[a]++; fs[a] += v
			if (!(a in flo) || v < flo[a]) flo[a] = v }
		val[a, n[a]] = v
	}
	END {
		printf "%-14s %4s %9s %9s %9s %9s  %7s %9s %9s\n", "arm", "n",
		    "mean", "median", "min", "max", "fired", "firedmean",
		    "firedmin"
		for (i = 1; i <= k; i++) {
			a = ord[i]
			cnt = n[a]
			for (x = 1; x <= cnt; x++) t[x] = val[a, x]
			for (x = 2; x <= cnt; x++) {
				y = t[x]; z = x - 1
				while (z > 0 && t[z] > y) { t[z+1] = t[z]; z-- }
				t[z+1] = y
			}
			med = (cnt % 2) ? t[(cnt+1)/2] : (t[cnt/2] + t[cnt/2+1]) / 2
			fm = fired[a] ? sprintf("%9.1f", fs[a] / fired[a]) : "        -"
			fl = fired[a] ? sprintf("%9.1f", flo[a]) : "        -"
			printf "%-14s %4d %9.1f %9.1f %9.1f %9.1f  %3d/%-3d %s %s\n",
			    a, cnt, s[a] / cnt, med, lo[a], hi[a],
			    fired[a] + 0, cnt, fm, fl
		}
	}' "$f"
echo "raw: $f"
