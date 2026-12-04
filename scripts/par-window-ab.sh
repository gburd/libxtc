#!/bin/sh
# scripts/par-window-ab.sh -- the A/B that decides xtc_par's contended
# window, and the one to re-run after any change to par_spin,
# par_preempted, par_renew or par_budget.
#
# The window is a POLICY, and a policy is decided by a distribution, not
# by a median: an earlier version of it shipped on medians that hid a
# tail where one stray gap on an idle host cost a run 16%.  So this
# script runs its arms in an ABBA block design (forward, then reversed,
# in every block) and prints each arm's distribution next to the runs
# whose own trigger fired, and the runs below the OFF arm's band.
#
#   OFF    the window off                  (CONTENDED_NS=-1, the control)
#   DFLT   the library's default           (CONTENDED_NS=0)
#   W<ns>  a lease of <ns>                 (CONTENDED_NS=<ns>)
#   HAIR   the single-gap trigger, default (planted bug 217, built from
#          the same source, so the comparison is the policy alone)
#   OLD    another library's default build at CONTENDED_NS=OLD_NS, e.g.
#          2.6's pool-wide 1 s window (OLD_DIR=a 2.6 build, OLD_NS=1e9)
#
# Four workloads, because a window has to be judged on all of them at
# once (the rule the 2.7 default cleared: ON only if, at n >= 50 per arm,
# no condition puts the ON arm's runs below the OFF band beyond chance,
# and the shared-core gain at 100 and 200 us is kept):
#
#   idle    ./stray WORKERS 2000 1100: one 2 ms burst per 1.1 s on one
#           pool CPU.  Every gap it causes is isolated.
#   busy    ./stray busy 40 10 10: forty unpinned threads, each burning
#           and sleeping about 10 ms at a time -- the shape of a shared
#           build host, which is what armed the 2.6 window on a pool that
#           did not share its cores.  The OFF arm must show armings here
#           (`fired` on OFF counts runs that armed), or the load is not
#           yet that condition on this host: raise BUSY_THREADS.
#   burst   ./stray WORKERS BURST_US PERIOD_MS COUNT SPACE_MS: bursts
#           made to ARM the trigger without sharing the core (a pair
#           5-50 ms apart, one burst over 5 ms, a train), so `fired`
#           there is a false opening and its cost is the cost of one.
#   hog     a busy loop on one pool CPU: a genuinely shared core, where
#           the window is supposed to win.
#
# Usage:
#   par-window-ab.sh BUILD_DIR HAIR_DIR OUTDIR MODE BLOCKS \
#       WORK_US DISPATCHES [ARM...]
#
# MODE       idle | busy | burst | hog
# BUILD_DIR  a normal build (make bench_par_contended stray)
# HAIR_DIR   a build of the same tree with -DXTC_DST_INJECT_BUG=217
#            (bench_par_contended there is the HAIR arm), or "-" to skip
# ARM        DFLT or a lease in ns (W<ns>); none: DFLT.  OFF always runs.
#
# Environment: SPIN_NS (300000), WORKERS (8), BURST_US (2000),
# PERIOD_MS (1100), COUNT (1), SPACE_MS (0), BUSY_THREADS (40),
# BUSY_ON_MS (10), BUSY_OFF_MS (10), OLD_DIR and OLD_NS (no OLD arm).
#
# Example, the 2.7 tables (n=50 per arm):
#   ./configure && make bench_par_contended stray
#   sh scripts/par-window-ab.sh . - /scratch/pw idle  25 20  14000
#   sh scripts/par-window-ab.sh . - /scratch/pw busy  25 20  14000
#   COUNT=5 SPACE_MS=10 \
#   sh scripts/par-window-ab.sh . - /scratch/pw burst 25 20  14000
#   sh scripts/par-window-ab.sh . - /scratch/pw hog   25 100 7500
set -u

B=${1:?BUILD_DIR}
H=${2:?HAIR_DIR or -}
OUT=${3:?OUTDIR}
MODE=${4:?idle|busy|burst|hog}
BLOCKS=${5:?BLOCKS}
W=${6:?WORK_US}
N=${7:?DISPATCHES}
shift 7
ARMS="$*"
[ -n "$ARMS" ] || ARMS=DFLT

: "${SPIN_NS:=300000}"
: "${WORKERS:=8}"
: "${BURST_US:=2000}"
: "${PERIOD_MS:=1100}"
: "${COUNT:=1}"
: "${SPACE_MS:=0}"
: "${BUSY_THREADS:=40}"
: "${BUSY_ON_MS:=10}"
: "${BUSY_OFF_MS:=10}"
: "${OLD_DIR:=}"
: "${OLD_NS:=1000000000}"

TIP="$B/bench_par_contended"
HAIR="$H/bench_par_contended"
OLD="$OLD_DIR/bench_par_contended"
STRAY="$B/stray"

[ -x "$TIP" ] || { echo "no $TIP (make bench_par_contended)" >&2; exit 2; }
case "$MODE" in
idle | busy | burst)
	[ -x "$STRAY" ] || { echo "no $STRAY (make stray)" >&2; exit 2; } ;;
hog) ;;
*) echo "mode is idle, busy, burst or hog" >&2; exit 2 ;;
esac
if [ "$H" = - ]; then HAIR=""; elif [ ! -x "$HAIR" ]; then
	echo "no $HAIR (build with -DXTC_DST_INJECT_BUG=217, or pass -)" >&2
	exit 2
fi
if [ -n "$OLD_DIR" ] && [ ! -x "$OLD" ]; then
	echo "no $OLD (OLD_DIR must hold a bench_par_contended)" >&2
	exit 2
fi
[ -n "$OLD_DIR" ] || OLD=""
mkdir -p "$OUT" || exit 2
if [ "$MODE" = hog ]; then HOGV=1; else HOGV=0; fi

# One run: the arm's disp/s, and its own preempts and windows, which are
# the in-arm control (an OFF run that armed must lose nothing).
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

# The arms of one block, in order (the block runs them, then reversed).
arms() {
	echo "OFF $TIP -1"
	[ -n "$HAIR" ] && echo "HAIR $HAIR 0"
	[ -n "$OLD" ] && echo "OLD $OLD $OLD_NS"
	for a in $ARMS; do
		if [ "$a" = DFLT ]; then echo "DFLT $TIP 0"
		else echo "W$a $TIP $a"; fi
	done
}

f="$OUT/$MODE$W.log"
: > "$f"
echo "# mode=$MODE work_us=$W dispatches=$N spin_ns=$SPIN_NS" \
    "workers=$WORKERS arms=$ARMS old=${OLD_DIR:-none}:$OLD_NS" \
    "burst_us=$BURST_US period_ms=$PERIOD_MS count=$COUNT" \
    "space_ms=$SPACE_MS busy=$BUSY_THREADS:$BUSY_ON_MS:$BUSY_OFF_MS" >> "$f"

b=1
while [ "$b" -le "$BLOCKS" ]; do
	# One interferer per block, killed at the block's end, so a failure
	# cannot leave it burning a core after the script returns.
	sp=""
	case "$MODE" in
	idle)
		"$STRAY" "$WORKERS" 2000 1100 >/dev/null 2>&1 &
		sp=$! ;;
	burst)
		"$STRAY" "$WORKERS" "$BURST_US" "$PERIOD_MS" "$COUNT" \
		    "$SPACE_MS" >/dev/null 2>&1 &
		sp=$! ;;
	busy)
		"$STRAY" busy "$BUSY_THREADS" "$BUSY_ON_MS" "$BUSY_OFF_MS" \
		    >/dev/null 2>&1 &
		sp=$! ;;
	esac
	[ -n "$sp" ] && sleep 1
	# Forward then reverse, so no arm keeps a position: an earlier
	# fixed-order run of this A/B inverted its own result from
	# within-session drift alone.
	for pass in fwd rev; do
		if [ "$pass" = fwd ]; then list=$(arms)
		else list=$(arms | sed '1!G;h;$!d'); fi
		echo "$list" | while read -r name bin ns; do
			echo "$name $(one "$bin" "$ns")" >> "$f"
		done
	done
	if [ -n "$sp" ]; then
		kill -9 "$sp" 2>/dev/null
		wait "$sp" 2>/dev/null
	fi
	b=$((b + 1))
done

# Per arm: the distribution, how many runs armed or opened (`fired`:
# windows > 0), and how many runs fell below the OFF arm's minimum.  A
# median alone cannot decide this; `fired`, `min` and `below` are the
# columns that caught the tail.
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
		printf "%-12s %4s %9s %9s %7s %9s %9s  %7s %9s %9s %7s\n",
		    "arm", "n", "mean", "median", "vs OFF", "min", "max",
		    "fired", "firedmean", "firedmin", "below"
		for (i = 1; i <= k; i++) {
			a = ord[i]
			cnt = n[a]
			for (x = 1; x <= cnt; x++) t[x] = val[a, x]
			for (x = 2; x <= cnt; x++) {
				y = t[x]; z = x - 1
				while (z > 0 && t[z] > y) { t[z+1] = t[z]; z-- }
				t[z+1] = y
			}
			med[a] = (cnt % 2) ? t[(cnt+1)/2] : (t[cnt/2] + t[cnt/2+1]) / 2
		}
		for (i = 1; i <= k; i++) {
			a = ord[i]
			cnt = n[a]
			bl = 0
			for (x = 1; x <= cnt; x++)
				if (val[a, x] < lo["OFF"]) bl++
			fm = fired[a] ? sprintf("%9.1f", fs[a] / fired[a]) : "        -"
			fl = fired[a] ? sprintf("%9.1f", flo[a]) : "        -"
			printf "%-12s %4d %9.1f %9.1f %+6.1f%% %9.1f %9.1f  %3d/%-3d %s %s %3d/%-3d\n",
			    a, cnt, s[a] / cnt, med[a],
			    (med[a] / med["OFF"] - 1) * 100, lo[a], hi[a],
			    fired[a] + 0, cnt, fm, fl, bl, cnt
		}
	}' "$f"
echo "raw: $f"
