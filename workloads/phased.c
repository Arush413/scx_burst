/*
 * phased: a task whose behaviour changes, for the EWMA ablation.
 * It repeats:  CPU phase   (spin for -c ms without sleeping)
 *              interactive phase (-i ms: wake every 10 ms, run 0.5 ms)
 * After each CPU phase the scheduler sees one huge burst; how many short
 * bursts it takes before the task is treated as interactive again depends on
 * the EWMA weight. We record the wakeup latency of the k-th wakeup of every
 * interactive phase and write the median over phases for each k.
 *
 *   ./phased [-c cpu_ms] [-i inter_ms] [-d seconds] [-o curve.csv]
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define PERIOD_US 10000
#define WORK_US   500
#define MAXK      1000
#define MAXPH     200

static long long now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void spin_ns(long long ns)
{
	long long end = now_ns() + ns;
	while (now_ns() < end)
		;
}

static int cmpd(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return (x > y) - (x < y);
}

static double lat[MAXPH][MAXK];

int main(int argc, char **argv)
{
	long cpu_ms = 1000, inter_ms = 2000, dur_s = 20;
	const char *out = NULL;
	int opt;

	while ((opt = getopt(argc, argv, "c:i:d:o:")) != -1) {
		switch (opt) {
		case 'c': cpu_ms = atol(optarg); break;
		case 'i': inter_ms = atol(optarg); break;
		case 'd': dur_s = atol(optarg); break;
		case 'o': out = optarg; break;
		default:
			fprintf(stderr, "usage: %s [-c cpu_ms] [-i inter_ms] [-d sec] [-o curve.csv]\n", argv[0]);
			return 1;
		}
	}
	int nk = inter_ms * 1000 / PERIOD_US;
	if (nk > MAXK)
		nk = MAXK;

	long long start = now_ns();
	int nph = 0;
	while (nph < MAXPH && now_ns() - start + (cpu_ms + inter_ms) * 1000000LL
				  <= dur_s * 1000000000LL) {
		spin_ns(cpu_ms * 1000000LL);			/* CPU phase */
		struct timespec next;
		clock_gettime(CLOCK_MONOTONIC, &next);
		for (int k = 0; k < nk; k++) {			/* interactive phase */
			next.tv_nsec += PERIOD_US * 1000;
			while (next.tv_nsec >= 1000000000L) {
				next.tv_nsec -= 1000000000L;
				next.tv_sec++;
			}
			clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
			long long target = next.tv_sec * 1000000000LL + next.tv_nsec;
			lat[nph][k] = (now_ns() - target) / 1000.0;
			spin_ns(WORK_US * 1000LL);
		}
		nph++;
	}
	if (nph == 0) {
		fprintf(stderr, "duration too short\n");
		return 1;
	}

	FILE *f = out ? fopen(out, "w") : NULL;
	if (f)
		fprintf(f, "k,median_latency_us\n");
	double col[MAXPH], early = 0, steady = 0;
	int ne = 0, ns = 0;
	for (int k = 0; k < nk; k++) {
		for (int p = 0; p < nph; p++)
			col[p] = lat[p][k];
		qsort(col, nph, sizeof(double), cmpd);
		double med = col[nph / 2];
		if (f)
			fprintf(f, "%d,%.1f\n", k, med);
		if (k < 10) { early += med; ne++; }
		if (k >= nk * 3 / 4) { steady += med; ns++; }
	}
	if (f)
		fclose(f);
	printf("phases=%d first10_mean_of_medians=%.1fus last_quarter_mean_of_medians=%.1fus\n",
	       nph, early / ne, steady / ns);
	return 0;
}
