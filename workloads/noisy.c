/*
 * noisy: the "noisy neighbour" that games a burst classifier. Each thread runs
 * for just under the threshold (default 1800 us) and then sleeps very briefly
 * (default 50 us), so every burst looks "short" while the thread actually
 * wants ~97% of a CPU. Reports the CPU share it received.
 *   ./noisy [-n threads] [-r run_us] [-s sleep_us] [-d seconds]
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static long run_us = 1800, sleep_us = 50, dur_s = 30;

static long long now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void *work(void *arg)
{
	long long *ran = arg, start = now_ns();
	while (now_ns() - start < dur_s * 1000000000LL) {
		long long end = now_ns() + run_us * 1000LL;
		while (now_ns() < end)
			;
		usleep(sleep_us);
	}
	/* CPU time this thread actually received (not wall time) */
	struct timespec ts;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	*ran = ts.tv_sec * 1000000000LL + ts.tv_nsec;
	return NULL;
}

int main(int argc, char **argv)
{
	int n = 1, opt;
	while ((opt = getopt(argc, argv, "n:r:s:d:")) != -1) {
		switch (opt) {
		case 'n': n = atoi(optarg); break;
		case 'r': run_us = atol(optarg); break;
		case 's': sleep_us = atol(optarg); break;
		case 'd': dur_s = atol(optarg); break;
		default:
			fprintf(stderr, "usage: %s [-n threads] [-r run_us] [-s sleep_us] [-d sec]\n", argv[0]);
			return 1;
		}
	}
	pthread_t th[n];
	long long ran[n];
	for (int i = 0; i < n; i++)
		pthread_create(&th[i], NULL, work, &ran[i]);
	for (int i = 0; i < n; i++)
		pthread_join(th[i], NULL);
	for (int i = 0; i < n; i++)
		printf("noisy thread %d: cpu_share=%.1f%%\n", i, ran[i] / 1e9 / dur_s * 100);
	return 0;
}
