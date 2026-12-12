/* SPDX-License-Identifier: GPL-2.0 */
/*
 * scx_burst: a burst-aware sched_ext scheduler (CSE 506 course project).
 *
 * Derived from the kernel's tools/sched_ext/scx_simple.bpf.c (weighted vtime
 * scheduler with one shared queue). Changes:
 *
 *   1. Burst tracking. Every task keeps an EWMA of its "run burst": CPU time
 *      used from wakeup until it next sleeps. Weight of a new sample is
 *      1 / 2^ewma_shift (ewma_shift = 0 means "use the last burst only").
 *
 *   2. Long-window CPU share (anti-gaming). Every task also keeps a decayed
 *      estimate of the fraction of one CPU it used over ~100 ms windows.
 *      A task that runs 1.9 ms and sleeps 0.1 ms has short bursts but ~95%
 *      CPU share, so it is not treated as interactive.
 *
 *   3. Two classes, two queues. A task is INTERACTIVE if
 *          max(avg_burst, current_burst) < burst_thresh  AND  util < util_thresh
 *      and BATCH otherwise. Each class has its own DSQ, ordered by weighted
 *      vtime (fair *within* the class, which fixes the "FIFO gives zero
 *      fairness among interactive tasks" problem). Interactive tasks get a
 *      short slice, batch tasks a long one.
 *
 *   4. Dispatch prefers the interactive queue, but forces a batch dispatch
 *      after K consecutive interactive dispatches on a CPU, or if no batch
 *      task has been dispatched for starve_ns (bounded starvation).
 *
 *   5. Hysteresis (added after the progress report, to stop "class
 *      flapping"). A task is promoted to INTERACTIVE only when its bursts are
 *      below T, but demoted only when they reach hyst_mult * T. Without this
 *      (hyst_mult = 1), a task with ~2-4 ms bursts was demoted every time it
 *      used its 3 ms interactive slice and promoted again after its next
 *      short sleep, many times per second.
 *
 *   6. Wakeup preemption. When an INTERACTIVE task wakes up and no CPU is
 *      idle, kick a CPU that is running a BATCH task so the interactive task
 *      does not wait for a whole 20 ms batch slice. Disable with -x.
 *
 *   naive_mode reproduces the design from the proposal (FIFO interactive
 *   queue, no utilization check) so the noisy-neighbour failure can be shown.
 */
#include <scx/common.bpf.h>

char _license[] SEC("license") = "GPL";

/* ---- tunables, set from userspace before load (see scx_burst.c) ---- */
const volatile u64  burst_thresh_ns = 2000000;	/* T:   2 ms              */
const volatile u32  util_thresh     = 256;	/* U:   25% of a CPU (/1024) */
const volatile u32  ewma_shift      = 2;	/* new sample weight 1/4  */
const volatile u64  inter_slice_ns  = 3000000;	/* 3 ms                   */
const volatile u64  batch_slice_ns  = 20000000;	/* 20 ms                  */
const volatile u64  starve_ns       = 100000000;	/* W: 100 ms              */
const volatile u32  max_consec      = 8;	/* K                      */
const volatile u64  util_window_ns  = 100000000;	/* 100 ms                 */
const volatile bool naive_mode      = false;
const volatile u32  hyst_mult       = 2;	/* demote at hyst_mult*T  */
const volatile bool debug           = false;	/* extra per-event prints */
const volatile bool quiet           = false;	/* no class-change prints */
const volatile bool preempt         = true;	/* wakeup preemption      */

UEI_DEFINE(uei);

#define INTER_DSQ	1
#define BATCH_DSQ	2

enum { CLS_INTER = 0, CLS_BATCH = 1, NR_CLS = 2 };

/* per-class virtual clocks (racy max-updates, same as scx_simple) */
static u64 vtime_now[NR_CLS];
/* branch instead of indexing with a variable: keeps the BPF verifier happy */
static u64 *cls_vtime(u32 cls)
{
	return cls == CLS_INTER ? &vtime_now[CLS_INTER] : &vtime_now[CLS_BATCH];
}

/* last time any CPU dispatched a batch task (racy, approximate is fine) */
static u64 last_batch_dispatch;

struct task_ctx {
	u64 run_start;		/* when the task last started running   */
	u64 cur_burst;		/* CPU time in the current wake episode  */
	u64 avg_burst;		/* EWMA of completed bursts             */
	u64 win_start;		/* start of current utilisation window   */
	u64 win_run;		/* CPU time used in the current window   */
	u32 util;		/* decayed CPU share, 1024 = one CPU     */
	u32 cls;		/* current class                         */
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct task_ctx);
} task_ctx_stor SEC(".maps");

/* per-CPU count of interactive dispatches since the last batch dispatch */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(u32));
	__uint(value_size, sizeof(u32));
	__uint(max_entries, 1);
} consec SEC(".maps");

/* statistics read by userspace once per second */
enum {
	STAT_DISP_INTER,	/* tasks dispatched from the interactive DSQ */
	STAT_DISP_BATCH,	/* tasks dispatched from the batch DSQ       */
	STAT_FORCED_BATCH,	/* batch dispatches forced by K / W          */
	STAT_TO_INTER,		/* reclassifications batch -> interactive    */
	STAT_TO_BATCH,		/* reclassifications interactive -> batch    */
	STAT_UTIL_DEMOTE,	/* short-burst tasks kept batch by util cap  */
	STAT_KICKS,		/* batch CPUs preempted for an interactive task */
	BURST_NR_STATS,
};

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(u32));
	__uint(value_size, sizeof(u64));
	__uint(max_entries, BURST_NR_STATS);
} stats SEC(".maps");

static void stat_inc(u32 idx)
{
	u64 *cnt_p = bpf_map_lookup_elem(&stats, &idx);
	if (cnt_p)
		(*cnt_p)++;
}

static struct task_ctx *lookup_ctx(struct task_struct *p)
{
	return bpf_task_storage_get(&task_ctx_stor, p, 0, 0);
}

static u64 cls_slice(u32 cls)
{
	return cls == CLS_INTER ? inter_slice_ns : batch_slice_ns;
}

/*
 * Decide the class from the current statistics; log changes.
 *
 * Hysteresis: the burst limit depends on the task's current class.
 *   - BATCH task is promoted only if avg and current burst are below T.
 *   - INTERACTIVE task is demoted only once avg or current burst reaches
 *     hyst_mult * T (with hyst_mult = 1 this is the old max(avg, cur) < T rule).
 * The current burst is checked as well as the average so that a task that
 * turns CPU-bound is demoted while it is still running, without waiting for
 * the EWMA (which is only updated when the task sleeps).
 */
static u32 classify(struct task_struct *p, struct task_ctx *tctx)
{
	u64 limit = tctx->cls == CLS_INTER ? burst_thresh_ns * hyst_mult
					   : burst_thresh_ns;
	bool short_burst = tctx->avg_burst < limit && tctx->cur_burst < limit;
	bool low_util = naive_mode || tctx->util < util_thresh;
	u32 cls = (short_burst && low_util) ? CLS_INTER : CLS_BATCH;

	if (cls != tctx->cls) {
		if (cls == CLS_INTER) {
			stat_inc(STAT_TO_INTER);
		} else {
			stat_inc(STAT_TO_BATCH);
			if (short_burst)
				stat_inc(STAT_UTIL_DEMOTE);
		}
		if (!quiet)
			bpf_printk("scx_burst: pid=%d comm=%s -> %s avg=%lluus cur=%lluus util=%u/1024",
				   p->pid, p->comm,
				   cls == CLS_INTER ? "INTERACTIVE" : "BATCH",
				   tctx->avg_burst / 1000, tctx->cur_burst / 1000,
				   tctx->util);
		/*
		 * Each class has its own virtual clock, so restart the task's
		 * vtime at the new class's clock.
		 */
		p->scx.dsq_vtime = *cls_vtime(cls);
		tctx->cls = cls;
	}
	return cls;
}

/* what class of task each CPU is running (racy, used only as a hint) */
#define MAX_CPUS	512
enum { CPU_OTHER = 0, CPU_INTER = 1, CPU_BATCH = 2 };

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, MAX_CPUS);
	__type(key, u32);
	__type(value, u32);
} cpu_cls SEC(".maps");

static void set_cpu_cls(s32 cpu, u32 val)
{
	u32 key = cpu;
	u32 *c = bpf_map_lookup_elem(&cpu_cls, &key);

	if (c)
		*c = val;
}

static bool cpu_runs_batch(s32 cpu, struct task_struct *p)
{
	u32 key = cpu;
	u32 *c = bpf_map_lookup_elem(&cpu_cls, &key);

	return c && *c == CPU_BATCH && bpf_cpumask_test_cpu(cpu, p->cpus_ptr);
}

/*
 * An interactive task woke up and no CPU was idle: preempt a CPU that is
 * running batch work (its own previous CPU if possible, for cache warmth).
 * The kicked CPU calls dispatch(), which takes the interactive queue first.
 */
static void kick_batch_cpu(struct task_struct *p)
{
	s32 prev = scx_bpf_task_cpu(p);
	u32 i, nr = scx_bpf_nr_cpu_ids();

	if (cpu_runs_batch(prev, p)) {
		scx_bpf_kick_cpu(prev, SCX_KICK_PREEMPT);
		stat_inc(STAT_KICKS);
		return;
	}
	bpf_for(i, 0, nr) {
		if (i >= MAX_CPUS)
			break;
		if (cpu_runs_batch(i, p)) {
			scx_bpf_kick_cpu(i, SCX_KICK_PREEMPT);
			stat_inc(STAT_KICKS);
			return;
		}
	}
}

s32 BPF_STRUCT_OPS(burst_select_cpu, struct task_struct *p, s32 prev_cpu,
		   u64 wake_flags)
{
	struct task_ctx *tctx;
	bool is_idle = false;
	s32 cpu;

	cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);
	if (is_idle) {
		/* an idle CPU was found: run there directly */
		tctx = lookup_ctx(p);
		u32 cls = tctx ? classify(p, tctx) : CLS_BATCH;
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, cls_slice(cls), 0);
	}
	return cpu;
}

void BPF_STRUCT_OPS(burst_enqueue, struct task_struct *p, u64 enq_flags)
{
	struct task_ctx *tctx = lookup_ctx(p);
	u32 cls = tctx ? classify(p, tctx) : CLS_BATCH;
	u64 slice = cls_slice(cls);
	u64 vtime = p->scx.dsq_vtime;
	u64 *cvt = cls_vtime(cls);

	if (debug)
		bpf_printk("scx_burst: enqueue pid=%d comm=%s cls=%u",
			   p->pid, p->comm, cls);

	if (cls == CLS_INTER && naive_mode) {
		/* proposal's original design: plain FIFO for interactive */
		scx_bpf_dsq_insert(p, INTER_DSQ, slice, enq_flags);
		if (preempt && (enq_flags & SCX_ENQ_WAKEUP))
			kick_batch_cpu(p);
		return;
	}

	/* limit the credit a sleeping task can bank to one slice */
	if (time_before(vtime, *cvt - slice))
		vtime = *cvt - slice;

	scx_bpf_dsq_insert_vtime(p, cls == CLS_INTER ? INTER_DSQ : BATCH_DSQ,
				 slice, vtime, enq_flags);

	if (cls == CLS_INTER && preempt && (enq_flags & SCX_ENQ_WAKEUP))
		kick_batch_cpu(p);
}

static bool dispatch_batch(u64 now, bool forced)
{
	if (!scx_bpf_dsq_move_to_local(BATCH_DSQ))
		return false;
	last_batch_dispatch = now;
	stat_inc(STAT_DISP_BATCH);
	if (forced)
		stat_inc(STAT_FORCED_BATCH);
	return true;
}

void BPF_STRUCT_OPS(burst_dispatch, s32 cpu, struct task_struct *prev)
{
	u32 zero = 0, *nr_consec;
	u64 now = scx_bpf_now();

	nr_consec = bpf_map_lookup_elem(&consec, &zero);
	if (!nr_consec)
		return;

	/* anti-starvation: give batch work a turn after K or W */
	if (scx_bpf_dsq_nr_queued(BATCH_DSQ) > 0 &&
	    (*nr_consec >= max_consec ||
	     now - last_batch_dispatch > starve_ns)) {
		if (dispatch_batch(now, true)) {
			*nr_consec = 0;
			return;
		}
	}

	if (scx_bpf_dsq_move_to_local(INTER_DSQ)) {
		(*nr_consec)++;
		stat_inc(STAT_DISP_INTER);
		return;
	}

	if (dispatch_batch(now, false))
		*nr_consec = 0;
}

void BPF_STRUCT_OPS(burst_running, struct task_struct *p)
{
	struct task_ctx *tctx = lookup_ctx(p);
	u64 *cvt;

	if (!tctx)
		return;
	tctx->run_start = scx_bpf_now();
	set_cpu_cls(scx_bpf_task_cpu(p),
		    tctx->cls == CLS_INTER ? CPU_INTER : CPU_BATCH);

	/* per-class virtual clock moves forward as tasks start running */
	cvt = cls_vtime(tctx->cls);
	if (time_before(*cvt, p->scx.dsq_vtime))
		*cvt = p->scx.dsq_vtime;
}

void BPF_STRUCT_OPS(burst_stopping, struct task_struct *p, bool runnable)
{
	struct task_ctx *tctx = lookup_ctx(p);
	u64 now = scx_bpf_now(), ran, elapsed;

	set_cpu_cls(scx_bpf_task_cpu(p), CPU_OTHER);
	if (!tctx || !tctx->run_start)
		return;

	ran = now - tctx->run_start;
	tctx->cur_burst += ran;
	tctx->win_run += ran;

	/* charge weighted vtime by the CPU time actually used */
	p->scx.dsq_vtime += ran * 100 / p->scx.weight;

	/* task is going to sleep: the burst is complete, fold it in */
	if (!runnable) {
		if (ewma_shift == 0)
			tctx->avg_burst = tctx->cur_burst;
		else
			tctx->avg_burst = tctx->avg_burst -
					  (tctx->avg_burst >> ewma_shift) +
					  (tctx->cur_burst >> ewma_shift);
		tctx->cur_burst = 0;
	}

	/* close the utilisation window if it is long enough */
	elapsed = now - tctx->win_start;
	if (elapsed >= util_window_ns) {
		u64 share = tctx->win_run * 1024 / elapsed;

		if (share > 1024)
			share = 1024;
		tctx->util = (tctx->util + (u32)share) / 2;
		tctx->win_start = now;
		tctx->win_run = 0;
	}
}

s32 BPF_STRUCT_OPS(burst_init_task, struct task_struct *p,
		   struct scx_init_task_args *args)
{
	struct task_ctx *tctx;

	tctx = bpf_task_storage_get(&task_ctx_stor, p, 0,
				    BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (!tctx)
		return -ENOMEM;
	/* new tasks start as interactive with no history */
	tctx->cls = CLS_INTER;
	tctx->win_start = scx_bpf_now();
	return 0;
}

void BPF_STRUCT_OPS(burst_enable, struct task_struct *p)
{
	struct task_ctx *tctx = lookup_ctx(p);

	p->scx.dsq_vtime = *cls_vtime(tctx ? tctx->cls : CLS_BATCH);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(burst_init)
{
	s32 ret;

	bpf_printk("scx_burst: init called, T=%lluus H=%u U=%u/1024 ewma_shift=%u naive=%d preempt=%d",
		   burst_thresh_ns / 1000, hyst_mult, util_thresh, ewma_shift,
		   naive_mode, preempt);

	ret = scx_bpf_create_dsq(INTER_DSQ, -1);
	if (ret)
		return ret;
	return scx_bpf_create_dsq(BATCH_DSQ, -1);
}

void BPF_STRUCT_OPS(burst_exit, struct scx_exit_info *ei)
{
	bpf_printk("scx_burst: exit");
	UEI_RECORD(uei, ei);
}

SCX_OPS_DEFINE(burst_ops,
	       .select_cpu		= (void *)burst_select_cpu,
	       .enqueue			= (void *)burst_enqueue,
	       .dispatch		= (void *)burst_dispatch,
	       .running			= (void *)burst_running,
	       .stopping		= (void *)burst_stopping,
	       .init_task		= (void *)burst_init_task,
	       .enable			= (void *)burst_enable,
	       .init			= (void *)burst_init,
	       .exit			= (void *)burst_exit,
	       .name			= "burst");
