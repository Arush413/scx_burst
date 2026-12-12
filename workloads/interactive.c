/*
 * interactive: periodic "interactive" task that measures wakeup latency.
 * Every PERIOD_US it should wake, spin for WORK_US, and sleep again. We record
 * how late each wakeup was (actual wake time - intended wake time) and print
 * percentiles at the end.
 *
 *   ./interactive [-p period_us] [-w work_us] [-d seconds] [-n nthreads] [-c out.csv]
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static long period_us = 10000, work_us = 1000, dur_s = 30;
static int nthreads = 1;
static const char *csv;

static long long now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void spin_us(long us)
{
	long long end = now_ns() + us * 1000LL;
	while (now_ns() < end)
		;
}

struct res { long long *lat; long n; };

static void *worker(void *arg)
{
	struct res *r = arg;
	long cap = dur_s * 1000000L / period_us + 16;
	struct timespec next;
	long long start = now_ns();

	r->lat = calloc(cap, sizeof(long long));
	r->n = 0;
	clock_gettime(CLOCK_MONOTONIC, &next);
	while (now_ns() - start < dur_s * 1000000000LL && r->n < cap) {
		next.tv_nsec += period_us * 1000;
		while (next.tv_nsec >= 1000000000L) {
			next.tv_nsec -= 1000000000L;
			next.tv_sec++;
		}
		clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
		long long target = next.tv_sec * 1000000000LL + next.tv_nsec;
		r->lat[r->n++] = now_ns() - target;
		spin_us(work_us);
	}
	return NULL;
}

static int cmp(const void *a, const void *b)
{
	long long x = *(const long long *)a, y = *(const long long *)b;
	return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
	int opt;
	while ((opt = getopt(argc, argv, "p:w:d:n:c:")) != -1) {
		switch (opt) {
		case 'p': period_us = atol(optarg); break;
		case 'w': work_us = atol(optarg); break;
		case 'd': dur_s = atol(optarg); break;
		case 'n': nthreads = atoi(optarg); break;
		case 'c': csv = optarg; break;
		default:
			fprintf(stderr, "usage: %s [-p period_us] [-w work_us] [-d sec] [-n threads] [-c out.csv]\n", argv[0]);
			return 1;
		}
	}

	pthread_t th[nthreads];
	struct res r[nthreads];
	for (int i = 0; i < nthreads; i++)
		pthread_create(&th[i], NULL, worker, &r[i]);
	long total = 0;
	for (int i = 0; i < nthreads; i++) {
		pthread_join(th[i], NULL);
		total += r[i].n;
	}

	long long *all = malloc(total * sizeof(long long));
	long k = 0;
	for (int i = 0; i < nthreads; i++) {
		memcpy(all + k, r[i].lat, r[i].n * sizeof(long long));
		k += r[i].n;
	}
	if (csv) {
		FILE *f = fopen(csv, "w");
		if (f) {
			fprintf(f, "latency_us\n");
			for (long i = 0; i < total; i++)
				fprintf(f, "%.1f\n", all[i] / 1000.0);
			fclose(f);
		}
	}
	qsort(all, total, sizeof(long long), cmp);
#define PCT(p) (all[(long)((total - 1) * (p))] / 1000.0)
	printf("wakeups=%ld p50=%.1fus p90=%.1fus p99=%.1fus p99.9=%.1fus max=%.1fus\n",
	       total, PCT(0.50), PCT(0.90), PCT(0.99), PCT(0.999), all[total - 1] / 1000.0);
	return 0;
}
