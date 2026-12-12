# scx_burst: burst-aware sched_ext scheduler

Built from the kernel's `scx_simple` example (`tools/sched_ext/`), with these changes:

- **Run-burst tracking:** each task keeps an EWMA of its run bursts (CPU time from wakeup until it sleeps again).
- **Long-window CPU share:** each task also tracks its share of a CPU over ~100 ms windows. This is the anti-gaming check.
- **Hysteresis:** promote below T, demote only at 2T, so tasks near T don't flip class every slice.
- **Wakeup preemption:** a waking interactive task preempts a CPU running batch work.
- **Two queues, both fair:**
  - Interactive tasks (short bursts *and* low CPU share) go in a vtime-ordered queue with a short slice.
  - Everything else goes in a vtime-ordered batch queue with a long slice.
- **Starvation bound for batch tasks:** after K interactive dispatches on a CPU, or W ms without one, a batch task is dispatched.
- **`-n` (naive) mode** reproduces the original proposal: a FIFO interactive queue and no CPU-share check. It's there so you can show the noisy-neighbour failure.

## Files

| File | What it is |
|---|---|
| `scx_burst.bpf.c` | the scheduler (BPF, runs in the kernel) |
| `scx_burst.c` | userspace loader: options, prints stats every second |
| `scx_simple.bpf.c`, `scx_simple.c` | unmodified baseline from the kernel tree |
| `include/` | sched_ext headers from Linux v6.17 `tools/sched_ext/include` |
| `workloads/interactive.c` | periodic task, measures wakeup latency (p50/p99/max) |
| `workloads/hog.c` | CPU-bound threads, reports throughput per thread |
| `workloads/noisy.c` | noisy neighbour: runs 1.8 ms, sleeps 50 µs (games the classifier) |
| `screenshot_demo.sh` | loads scx_burst and shows its trace output: **use for the screenshot** |
| `workloads/phased.c` | alternates 1 s CPU-bound / 2 s interactive phases (EWMA ablation) |
| `run_experiments.sh` | all final-report experiments, ~30 min: `sudo ./run_experiments.sh` |

## 1. VM setup (once)

Your VM needs a kernel **6.12 or newer with sched_ext**. Check it with:

```
uname -r
cat /sys/kernel/sched_ext/state      # must print "disabled" (i.e. the file exists)
```

If the file does not exist, use a newer distro, for example Ubuntu 25.04/25.10 or Fedora 42+. Give the VM 4 CPUs.

Install the build tools.

**Ubuntu:**
```
sudo apt update
sudo apt install -y build-essential clang llvm libbpf-dev libelf-dev zlib1g-dev \
                    linux-tools-common linux-tools-$(uname -r)
```

**Fedora:**
```
sudo dnf install -y gcc make clang llvm libbpf-devel elfutils-libelf-devel zlib-devel bpftool
```

## 2. Build

```
cd scx_burst
make
```

This generates `vmlinux.h` from your running kernel, builds `scx_burst`, `scx_simple` and the workloads.

## 3. Screenshot for the progress report

```
sudo ./screenshot_demo.sh
```

Take a screenshot of the terminal. It shows:
- `sched_ext state: enabled  ops: burst`
- `scx_burst: init called ...` (from the `init` callback)
- lines like `scx_burst: pid=1234 comm=hog -> BATCH avg_burst=...` (from `classify`, called by the `enqueue`/`select_cpu` callbacks)

The manual way, with two terminals:

```
# terminal 1
sudo cat /sys/kernel/tracing/trace_pipe | grep scx_burst
# terminal 2
sudo ./scx_burst
```

Stop the scheduler with Ctrl-C. The kernel falls back to EEVDF automatically.

## 4. Experiments (~30 minutes)

```
sudo ./run_experiments.sh          # REPS=3 DUR=20 by default
```

Results go to `results/` (`main.csv`, `ewma.csv`, per-run logs) and `results.tar.gz`.

## Options

```
sudo ./scx_burst [-t T_us] [-H mult] [-u cpu_pct] [-a ewma_shift] [-i slice_us] [-b slice_us] [-w W_ms] [-k K] [-x] [-n] [-q] [-d]
```

- `-a` sets the EWMA weight of a new sample to 1/2^a. Use `-a 0` for "last burst only" in the EWMA ablation.
- `-u 100` disables the CPU-share check.
- `-H 1` turns off hysteresis (demote at T instead of 2T).
- `-x` turns off wakeup preemption.
- `-n` switches to naive mode.
- `-q` stops the per-task class-change prints (used in experiments).
- `-d` prints every enqueue (very noisy; for debugging only).

## Troubleshooting

- **`sched_ext_ops.dump() missing, kernel too old?`** Your kernel has no sched_ext. See step 1.
- **`bpftool: command not found`** On Ubuntu, install `linux-tools-$(uname -r)`. You can also pass the path: `make BPFTOOL=/path/to/bpftool`.
- **Build error saying the skeleton has no member `struct_ops`.** Your bpftool is too old (needs 7.4+, which ships with kernels 6.10+). Use the distro's `linux-tools` for your current kernel.
- **The scheduler exits with a verifier or runtime error.** Run `sudo ./scx_burst -v` and look at the last lines. The kernel also logs the reason in `sudo dmesg | tail`.

## Results from the final report

`results/` holds the raw data from `sudo ./run_experiments.sh` on the setup in the report
(Ubuntu 26.04 ARM64 VM in VirtualBox on an Apple M2, 4 vCPUs, kernel 7.0.0-43): `main.csv`
(latency/throughput per scheduler and scenario), `ewma.csv` and `curve-a*-r*.csv` (EWMA ablation).

Note: the `hog_jain` column in `main.csv` was computed with a parsing bug that counted the summary
line as an extra thread with zero work. The correct value is `hog_jain * (n+1)/n` (n = 8 hogs in
the `hogs` scenario, 4 in `noisy`), which is about 1.0 for every run.

## Demo script

`sudo ./demo.sh` runs a short live demo: Linux default vs scx_burst on the same workload, then noisy neighbours.

## Sources

`scx_burst.bpf.c` and `scx_burst.c` are derived from `scx_simple` in the Linux kernel
(`tools/sched_ext`, GPL-2.0); `scx_simple*` and `include/` are copied unmodified from Linux v6.17.
