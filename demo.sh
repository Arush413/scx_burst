#!/usr/bin/env bash
# Video demo for scx_burst. Run from the scx_burst folder:  sudo ./demo.sh
# It pauses before each step (press Enter), so you can talk at your own pace.
#   Step 1  Linux default scheduler (EEVDF): interactive task next to 8 CPU hogs
#   Step 2  load scx_burst, same workload, watch it classify tasks live
#   Step 3  noisy neighbours that try to game the classifier
#   Step 4  unload scx_burst, kernel falls back to the default scheduler
set -u
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
cd "$(dirname "$0")"
TRACE=/sys/kernel/tracing/trace_pipe
[ -e "$TRACE" ] || TRACE=/sys/kernel/debug/tracing/trace_pipe
N=$(nproc)
B=$(tput bold 2>/dev/null); G=$(tput setaf 2 2>/dev/null); C=$(tput setaf 6 2>/dev/null); R=$(tput sgr0 2>/dev/null)

hdr()   { echo; echo "${B}${C}== $* ==${R}"; }
pause() { echo; read -rp "${B}[press Enter: $*]${R}"; }
state() {
	local ops; ops=$(cat /sys/kernel/sched_ext/root/ops 2>/dev/null)
	[ "$(cat /sys/kernel/sched_ext/state)" = enabled ] || ops=""
	echo "sched_ext state: ${B}$(cat /sys/kernel/sched_ext/state)${R}   scheduler: ${B}${ops:-Linux default (EEVDF)}${R}"
}
# run the interactive task for 8 s next to a background workload (a shell command); print its latency
measure() {
	bash -c "$1" > /tmp/demo_bg.txt &
	local bg=$!
	sleep 1
	local out
	out=$(./workloads/interactive -d 8)
	wait $bg
	echo "$out" | awk '
	function t(x) { sub("us", "", x); x += 0; return x >= 1000 ? sprintf("%.1f ms", x / 1000) : sprintf("%.0f us", x) }
	{
		for (i = 1; i <= NF; i++) { split($i, kv, "="); v[kv[1]] = (kv[1] == "wakeups") ? kv[2] : t(kv[2]) }
		printf "interactive task, %s wakeups:  typical delay (p50) = %s   worst 1%% (p99) = \033[1m%s\033[0m\n",
		       v["wakeups"], v["p50"], v["p99"] }'
}

clear
hdr "scx_burst demo   kernel $(uname -r), $N vCPUs"
state
echo "Workload: one interactive task (wakes every 10 ms, works 1 ms)"
echo "          + $((2*N)) CPU hogs (never sleep)"

pause "step 1: Linux default scheduler"
hdr "Step 1: Linux default scheduler (EEVDF)"
state
echo "running the workload for 8 s..."
measure "./workloads/hog -n $((2*N)) -d 10"

pause "step 2: load scx_burst"
hdr "Step 2: load scx_burst"
echo "live messages from the scheduler's callbacks (bpf_printk):"
setsid bash -c "cat '$TRACE' | grep --line-buffered -E 'scx_burst: (init|pid=[0-9]+ comm=(hog|noisy|interactive))' | sed -u -E 's/.*scx_burst: /   /'" &
TP=$!
sleep 1
./scx_burst > /tmp/demo_sched.log 2>&1 &
SCHED=$!
sleep 2
state
echo "running the same workload for 8 s..."
measure "./workloads/hog -n $((2*N)) -d 10"
echo "scheduler counters: $(tail -1 /tmp/demo_sched.log | tr ' ' '\n' | grep -E 'disp_inter|disp_batch|kicks' | tr '\n' ' ')"

pause "step 3: noisy neighbours"
hdr "Step 3: noisy neighbours that try to game the classifier"
echo "$N noisy threads: run 1.8 ms (just under the 2 ms limit), sleep 0.05 ms, repeat"
echo "+ $N CPU hogs + the interactive task, for 8 s..."
measure "./workloads/noisy -n $N -d 10 & ./workloads/hog -n $N -d 10; wait"
echo "CPU share each noisy thread got: ${B}$(grep noisy /tmp/demo_bg.txt | awk -F= '{printf "%s ", $2}')${R}"
echo "fair share = 50% ($((2*N)) CPU-hungry threads on $N CPUs); without the CPU-share cap they took ~92%"
echo "scheduler counters: $(tail -1 /tmp/demo_sched.log | tr ' ' '\n' | grep -E 'util_demote|kicks' | tr '\n' ' ')"
kill -- -"$TP" 2>/dev/null; wait $TP 2>/dev/null

pause "step 4: unload scx_burst"
hdr "Step 4: unload scx_burst"
kill -INT $SCHED; wait $SCHED 2>/dev/null
sleep 1
state
echo "${G}done${R}"
