/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Userspace loader for scx_burst. Based on tools/sched_ext/scx_simple.c.
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <signal.h>
#include <libgen.h>
#include <bpf/bpf.h>
#include <scx/common.h>
#include "scx_burst.bpf.skel.h"

const char help_fmt[] =
"scx_burst: burst-aware sched_ext scheduler (interactive vs batch).\n"
"\n"
"Usage: %s [options]\n"
"\n"
"  -t US     burst threshold T in microseconds        (default 2000)\n"
"  -H N      hysteresis: demote only at N*T, promote below T (default 2, 1 = off)\n"
"  -u PCT    CPU-share cap for interactive, percent   (default 25)\n"
"  -a N      EWMA shift: new-sample weight = 1/2^N     (default 2, 0 = last burst only)\n"
"  -i US     interactive slice in microseconds         (default 3000)\n"
"  -b US     batch slice in microseconds               (default 20000)\n"
"  -w MS     batch starvation bound W in milliseconds  (default 100)\n"
"  -k N      force a batch dispatch after N interactive ones (default 8)\n"
"  -x        disable wakeup preemption\n"
"  -n        naive mode: FIFO interactive queue, no CPU-share check\n"
"  -q        quiet: no per-task class-change prints (use for experiments)\n"
"  -d        debug: also print every enqueue to trace_pipe (very noisy)\n"
"  -v        print libbpf debug messages\n"
"  -h        show this help\n";

static bool verbose;
static volatile int exit_req;

static int libbpf_print_fn(enum libbpf_print_level level, const char *format,
			   va_list args)
{
	if (level == LIBBPF_DEBUG && !verbose)
		return 0;
	return vfprintf(stderr, format, args);
}

static void sigint_handler(int sig)
{
	exit_req = 1;
}

#define NR_STATS 7

static void read_stats(struct scx_burst *skel, __u64 *stats)
{
	int nr_cpus = libbpf_num_possible_cpus();
	__u64 cnts[nr_cpus];
	__u32 idx;

	memset(stats, 0, sizeof(stats[0]) * NR_STATS);
	for (idx = 0; idx < NR_STATS; idx++) {
		int cpu;

		if (bpf_map_lookup_elem(bpf_map__fd(skel->maps.stats), &idx,
					cnts) < 0)
			continue;
		for (cpu = 0; cpu < nr_cpus; cpu++)
			stats[idx] += cnts[cpu];
	}
}

int main(int argc, char **argv)
{
	struct scx_burst *skel;
	struct bpf_link *link;
	__u32 opt;
	__u64 ecode;

	libbpf_set_print(libbpf_print_fn);
	signal(SIGINT, sigint_handler);
	signal(SIGTERM, sigint_handler);
restart:
	skel = SCX_OPS_OPEN(burst_ops, scx_burst);

	optind = 1;
	while ((opt = getopt(argc, argv, "t:H:u:a:i:b:w:k:xnqdvh")) != -1) {
		switch (opt) {
		case 't':
			skel->rodata->burst_thresh_ns = strtoull(optarg, NULL, 0) * 1000;
			break;
		case 'H':
			skel->rodata->hyst_mult = strtoul(optarg, NULL, 0);
			break;
		case 'u':
			skel->rodata->util_thresh = strtoul(optarg, NULL, 0) * 1024 / 100;
			break;
		case 'a':
			skel->rodata->ewma_shift = strtoul(optarg, NULL, 0);
			break;
		case 'i':
			skel->rodata->inter_slice_ns = strtoull(optarg, NULL, 0) * 1000;
			break;
		case 'b':
			skel->rodata->batch_slice_ns = strtoull(optarg, NULL, 0) * 1000;
			break;
		case 'w':
			skel->rodata->starve_ns = strtoull(optarg, NULL, 0) * 1000000;
			break;
		case 'k':
			skel->rodata->max_consec = strtoul(optarg, NULL, 0);
			break;
		case 'x':
			skel->rodata->preempt = false;
			break;
		case 'n':
			skel->rodata->naive_mode = true;
			break;
		case 'q':
			skel->rodata->quiet = true;
			break;
		case 'd':
			skel->rodata->debug = true;
			break;
		case 'v':
			verbose = true;
			break;
		default:
			fprintf(stderr, help_fmt, basename(argv[0]));
			return opt != 'h';
		}
	}

	if (skel->rodata->hyst_mult < 1 || skel->rodata->hyst_mult > 16) {
		fprintf(stderr, "-H must be 1..16\n");
		return 1;
	}
	if (skel->rodata->ewma_shift > 8) {
		fprintf(stderr, "EWMA shift must be 0..8\n");
		return 1;
	}

	SCX_OPS_LOAD(skel, burst_ops, scx_burst, uei);
	link = SCX_OPS_ATTACH(skel, burst_ops, scx_burst);

	printf("scx_burst loaded: T=%lluus H=%u U=%u%% ewma_shift=%u slices=%llu/%lluus W=%llums K=%u%s%s\n",
	       (unsigned long long)skel->rodata->burst_thresh_ns / 1000,
	       skel->rodata->hyst_mult, skel->rodata->util_thresh * 100 / 1024, skel->rodata->ewma_shift,
	       (unsigned long long)skel->rodata->inter_slice_ns / 1000,
	       (unsigned long long)skel->rodata->batch_slice_ns / 1000,
	       (unsigned long long)skel->rodata->starve_ns / 1000000,
	       skel->rodata->max_consec,
	       skel->rodata->naive_mode ? " [naive]" : "",
	       skel->rodata->preempt ? "" : " [no-preempt]");

	while (!exit_req && !UEI_EXITED(skel, uei)) {
		__u64 s[NR_STATS];

		read_stats(skel, s);
		printf("disp_inter=%llu disp_batch=%llu forced_batch=%llu "
		       "to_inter=%llu to_batch=%llu util_demote=%llu kicks=%llu\n",
		       s[0], s[1], s[2], s[3], s[4], s[5], s[6]);
		fflush(stdout);
		sleep(1);
	}

	bpf_link__destroy(link);
	ecode = UEI_REPORT(skel, uei);
	scx_burst__destroy(skel);

	if (UEI_ECODE_RESTART(ecode))
		goto restart;
	return 0;
}
