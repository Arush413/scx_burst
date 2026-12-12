/*
 * hog: N CPU-bound threads that spin for D seconds and report how much work
 * they completed (iterations/sec), as a batch-throughput metric.
 *   ./hog [-n threads] [-d seconds]
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static volatile int stop;
static long dur_s = 30;

static void *spin(void *arg)
{
	unsigned long long *cnt = arg, x = 0;
	while (!stop)
		x++;
	*cnt = x;
	return NULL;
}

int main(int argc, char **argv)
{
	int n = 4, opt;
	while ((opt = getopt(argc, argv, "n:d:")) != -1) {
		if (opt == 'n') n = atoi(optarg);
		else if (opt == 'd') dur_s = atol(optarg);
		else { fprintf(stderr, "usage: %s [-n threads] [-d sec]\n", argv[0]); return 1; }
	}
	pthread_t th[n];
	unsigned long long cnt[n], total = 0;
	for (int i = 0; i < n; i++)
		pthread_create(&th[i], NULL, spin, &cnt[i]);
	sleep(dur_s);
	stop = 1;
	for (int i = 0; i < n; i++) {
		pthread_join(th[i], NULL);
		total += cnt[i];
	}
	printf("hog threads=%d total_Miter/s=%.1f\n", n, total / 1e6 / dur_s);
	for (int i = 0; i < n; i++)
		printf("  thread %d: %.1f Miter/s\n", i, cnt[i] / 1e6 / dur_s);
	return 0;
}
