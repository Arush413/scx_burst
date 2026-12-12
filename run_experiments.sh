#!/usr/bin/env bash
# All experiments for the final report. Run as root:  sudo ./run_experiments.sh
# Takes about 30 minutes. Close Firefox and other apps first (less noise).
#
#   E1 main comparison: one periodic interactive task (10 ms period, 1 ms work)
#      scenario "hogs":  + 2 CPU hogs per vCPU
#      scenario "noisy": + 1 noisy neighbour per vCPU (runs 1.8 ms, sleeps 50 us)
#                        + 1 CPU hog per vCPU
#      schedulers / variants:
#        eevdf      Linux default (no sched_ext scheduler loaded)
#        simple     unmodified scx_simple (kernel example)
#        naive      scx_burst -n  : proposal design (FIFO interactive, no CPU cap)
#        nocap      scx_burst -u 100 : fair interactive queue, no CPU-share cap
#        nohyst     scx_burst -H 1 : no hysteresis (progress-report behaviour)
#        nopreempt  scx_burst -x   : no wakeup preemption
#        burst      scx_burst      : full design
#   E2 EWMA ablation: "phased" task (1 s CPU-bound, 2 s interactive, repeated)
#      + 2 hogs per vCPU, for EWMA shift a = 0..4.
#
# Output: results/main.csv, results/ewma.csv, results/curve-a*-r*.csv, logs.
# Settings: REPS (default 3) and DUR (seconds per run, default 20).
set -u
cd "$(dirname "$0")"
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
[ -x ./scx_burst ] && [ -x ./workloads/phased ] || { echo "run make first"; exit 1; }

REPS=${REPS:-3}
DUR=${DUR:-20}
N=$(nproc)
R=results
mkdir -p $R
echo "kernel=$(uname -r) cpus=$N reps=$REPS dur=${DUR}s date=$(date)" > $R/info.txt
echo "scenario,variant,rep,p50_us,p90_us,p99_us,p999_us,max_us,hog_miter_s,hog_jain,noisy_share_pct,reclass_per_s,kicks_per_s" > $R/main.csv
echo "ewma_shift,rep,first10_us,steady_us,reclass_per_s" > $R/ewma.csv

SCHED=""
start_sched() {   # $1 = variant, $2 = log file
	SCHED=""
	case "$1" in
	eevdf)     ;;
	simple)    ./scx_simple > "$2" 2>&1 & SCHED=$! ;;
	naive)     ./scx_burst -q -n     > "$2" 2>&1 & SCHED=$! ;;
	nocap)     ./scx_burst -q -u 100 > "$2" 2>&1 & SCHED=$! ;;
	nohyst)    ./scx_burst -q -H 1   > "$2" 2>&1 & SCHED=$! ;;
	nopreempt) ./scx_burst -q -x     > "$2" 2>&1 & SCHED=$! ;;
	burst)     ./scx_burst -q        > "$2" 2>&1 & SCHED=$! ;;
	ewma*)     ./scx_burst -q -a "${1#ewma}" > "$2" 2>&1 & SCHED=$! ;;
	esac
	sleep 2
	local want=disabled; [ -n "$SCHED" ] && want=enabled
	local got; got=$(cat /sys/kernel/sched_ext/state)
	if [ "$got" != "$want" ]; then
		echo "!! scheduler '$1' did not start (state=$got). Log:"; cat "$2"; exit 1
	fi
}
stop_sched() {
	if [ -n "$SCHED" ]; then kill -INT "$SCHED"; wait "$SCHED" 2>/dev/null; fi
	sleep 2
}
# reclassifications per second and kicks per second, from the last stats line
sched_rates() {   # $1 = log
	[ -s "$1" ] || { echo ","; return; }
	grep '^disp_inter' "$1" | tail -1 | tr ' ' '\n' | awk -F= -v d="$DUR" '
		$1=="to_inter"||$1=="to_batch"{r+=$2} $1=="kicks"{k=$2}
		END{printf "%.1f,%.1f", r/d, k/d}'
}

total=$(( (2*7 + 5) * REPS )); run=0
for rep in $(seq 1 "$REPS"); do
	for scen in hogs noisy; do
		for v in eevdf simple naive nocap nohyst nopreempt burst; do
			run=$((run+1)); echo "[$run/$total] E1 scenario=$scen variant=$v rep=$rep"
			tag="$scen-$v-r$rep"
			start_sched "$v" "$R/sched-$tag.log"
			BG=""
			if [ "$scen" = hogs ]; then
				./workloads/hog -n $((2*N)) -d "$DUR" > "$R/hog-$tag.txt" & BG="$!"
			else
				./workloads/noisy -n "$N" -d "$DUR" > "$R/noisy-$tag.txt" & BG="$!"
				./workloads/hog -n "$N" -d "$DUR" > "$R/hog-$tag.txt" & BG="$BG $!"
			fi
			sleep 1
			LAT=$(./workloads/interactive -d $((DUR-3)))
			wait $BG
			stop_sched
			L=$(echo "$LAT" | sed -E 's/.*p50=([0-9.]+)us p90=([0-9.]+)us p99=([0-9.]+)us p99.9=([0-9.]+)us max=([0-9.]+)us/\1,\2,\3,\4,\5/')
			HOG=$(awk '/total_Miter/{split($3,a,"=");t=a[2]} /thread/{x=$3;s+=x;q+=x*x;n++} END{printf "%s,%.3f",t,(q>0)?s*s/(n*q):0}' "$R/hog-$tag.txt")
			NS=""
			[ -f "$R/noisy-$tag.txt" ] && NS=$(awk -F= '{gsub("%","",$2);s+=$2;n++} END{printf "%.1f",s/n}' "$R/noisy-$tag.txt")
			echo "$scen,$v,$rep,$L,$HOG,$NS,$(sched_rates "$R/sched-$tag.log")" | tee -a $R/main.csv
		done
	done
	for a in 0 1 2 3 4; do
		run=$((run+1)); echo "[$run/$total] E2 ewma_shift=$a rep=$rep"
		tag="ewma-a$a-r$rep"
		start_sched "ewma$a" "$R/sched-$tag.log"
		./workloads/hog -n $((2*N)) -d "$((DUR+10))" > "$R/hog-$tag.txt" & BG="$!"
		sleep 1
		OUT=$(./workloads/phased -d $((DUR+7)) -o "$R/curve-a$a-r$rep.csv")
		wait $BG
		stop_sched
		E=$(echo "$OUT" | sed -E 's/.*first10_mean_of_medians=([0-9.]+)us last_quarter_mean_of_medians=([0-9.]+)us/\1,\2/')
		echo "$a,$rep,$E,$(sched_rates "$R/sched-$tag.log" | cut -d, -f1)" | tee -a $R/ewma.csv
	done
done

tar czf results.tar.gz $R
echo
echo "Done. Send results.tar.gz (in $(pwd)) to Claude."
