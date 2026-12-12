#!/usr/bin/env bash
# Loads scx_burst for ~10 s and shows evidence that its callbacks ran.
# Run as root:  sudo ./screenshot_demo.sh
set -u
[ "$(id -u)" = 0 ] || { echo 'run with sudo'; exit 1; }
cd "$(dirname "$0")"
TRACE=/sys/kernel/tracing/trace_pipe
[ -e "$TRACE" ] || TRACE=/sys/kernel/debug/tracing/trace_pipe

echo "== kernel: $(uname -r), CPUs: $(nproc)"
echo "== sched_ext state before: $(cat /sys/kernel/sched_ext/state)"

timeout 12 cat "$TRACE" | grep --line-buffered scx_burst &
TP=$!
sleep 1

./scx_burst &
SCHED=$!
sleep 2
echo "== sched_ext state: $(cat /sys/kernel/sched_ext/state)  ops: $(cat /sys/kernel/sched_ext/root/ops 2>/dev/null)"

./workloads/hog -n 2 -d 4 >/dev/null &
./workloads/interactive -d 4 >/dev/null &
wait $! 2>/dev/null
sleep 4

kill -INT $SCHED
wait $SCHED 2>/dev/null
sleep 1
echo "== sched_ext state after: $(cat /sys/kernel/sched_ext/state)"
wait $TP 2>/dev/null
