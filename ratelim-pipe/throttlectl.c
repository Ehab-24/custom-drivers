// SPDX-License-Identifier: GPL-2.0
/*
 * throttlectl - configure and inspect /dev/throttled
 *
 *   throttlectl get
 *   throttlectl set [rate=N] [burst=N] [tick=MS] [fill=BYTE]   (root)
 *   throttlectl stats
 *   throttlectl watch [interval_s]
 *   throttlectl reset
 *   throttlectl refill                                        (root)
 *
 * Sizes accept K/M/G suffixes (powers of 1024): rate=10K, burst=64K.
 * rate=0 disables throttling.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "throttled_uapi.h"

#define DEV_PATH "/dev/" THROTTLED_DEVICE_NAME

static int parse_size(const char *s, unsigned long long *out)
{
	char *end;
	unsigned long long v;

	errno = 0;
	v = strtoull(s, &end, 0);
	if (errno || end == s)
		return -1;
	switch (*end) {
	case 'k': case 'K': v <<= 10; end++; break;
	case 'm': case 'M': v <<= 20; end++; break;
	case 'g': case 'G': v <<= 30; end++; break;
	}
	if (*end == 'B' || *end == 'b')
		end++;
	if (*end)
		return -1;
	*out = v;
	return 0;
}

static void print_config(const struct throttled_config *c)
{
	if (c->rate)
		printf("rate    %llu B/s (%.2f KiB/s)\n", (unsigned long long)c->rate,
		       c->rate / 1024.0);
	else
		printf("rate    unlimited\n");
	printf("burst   %llu B\n", (unsigned long long)c->burst);
	printf("tick    %u ms\n", c->tick_ms);
	printf("fill    0x%02x\n", c->fill);
}

static void print_dir(const char *name, const struct throttled_dir_stats *d)
{
	printf("%-5s %14llu %10llu %10llu %8llu %12.3f %10llu\n", name,
	       (unsigned long long)d->bytes, (unsigned long long)d->calls,
	       (unsigned long long)d->throttled, (unsigned long long)d->eagain,
	       d->wait_ns / 1e9, (unsigned long long)d->tokens);
}

static void print_stats(const struct throttled_stats *s)
{
	printf("%-5s %14s %10s %10s %8s %12s %10s\n", "dir", "bytes", "calls",
	       "throttled", "eagain", "blocked_s", "tokens");
	print_dir("read", &s->rd);
	print_dir("write", &s->wr);
	printf("refills %llu\n", (unsigned long long)s->refills);
}

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int do_watch(int fd, double interval)
{
	struct throttled_stats prev, cur;
	double t0, t1;

	if (ioctl(fd, THROTTLED_IOC_GET_STATS, &prev) < 0)
		return -1;
	t0 = now_s();
	printf("%10s %10s %8s %8s %10s %10s\n", "rd KiB/s", "wr KiB/s",
	       "rd tok", "wr tok", "rd thr/s", "wr thr/s");
	for (;;) {
		usleep((useconds_t)(interval * 1e6));
		if (ioctl(fd, THROTTLED_IOC_GET_STATS, &cur) < 0)
			return -1;
		t1 = now_s();
		double dt = t1 - t0;
		printf("%10.2f %10.2f %8llu %8llu %10.1f %10.1f\n",
		       (cur.rd.bytes - prev.rd.bytes) / 1024.0 / dt,
		       (cur.wr.bytes - prev.wr.bytes) / 1024.0 / dt,
		       (unsigned long long)cur.rd.tokens,
		       (unsigned long long)cur.wr.tokens,
		       (cur.rd.throttled - prev.rd.throttled) / dt,
		       (cur.wr.throttled - prev.wr.throttled) / dt);
		fflush(stdout);
		prev = cur;
		t0 = t1;
	}
}

static void usage(void)
{
	fprintf(stderr,
		"usage: throttlectl get\n"
		"       throttlectl set [rate=N] [burst=N] [tick=MS] [fill=BYTE]\n"
		"       throttlectl stats | reset | refill\n"
		"       throttlectl watch [interval_s]\n"
		"sizes accept K/M/G suffixes; rate=0 means unlimited\n");
	exit(2);
}

int main(int argc, char **argv)
{
	const char *cmd;
	int fd;

	if (argc < 2)
		usage();
	cmd = argv[1];

	fd = open(DEV_PATH, O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		perror(DEV_PATH);
		return 1;
	}

	if (!strcmp(cmd, "get")) {
		struct throttled_config c;

		if (ioctl(fd, THROTTLED_IOC_GET_CONFIG, &c) < 0)
			goto fail;
		print_config(&c);
	} else if (!strcmp(cmd, "set")) {
		struct throttled_config c;

		if (argc < 3)
			usage();
		if (ioctl(fd, THROTTLED_IOC_GET_CONFIG, &c) < 0)
			goto fail;
		for (int i = 2; i < argc; i++) {
			char *eq = strchr(argv[i], '=');
			unsigned long long v;

			if (!eq || parse_size(eq + 1, &v) < 0)
				usage();
			*eq = '\0';
			if (!strcmp(argv[i], "rate"))
				c.rate = v;
			else if (!strcmp(argv[i], "burst"))
				c.burst = v;
			else if (!strcmp(argv[i], "tick"))
				c.tick_ms = (unsigned int)v;
			else if (!strcmp(argv[i], "fill"))
				c.fill = (unsigned char)v;
			else
				usage();
		}
		if (ioctl(fd, THROTTLED_IOC_SET_CONFIG, &c) < 0) {
			if (errno == EINVAL)
				fprintf(stderr, "rejected: need tick 1..1000 ms, "
					"rate <= 4G, burst >= rate*tick/1000\n");
			goto fail;
		}
		print_config(&c);
	} else if (!strcmp(cmd, "stats")) {
		struct throttled_stats s;

		if (ioctl(fd, THROTTLED_IOC_GET_STATS, &s) < 0)
			goto fail;
		print_stats(&s);
	} else if (!strcmp(cmd, "watch")) {
		double iv = argc > 2 ? atof(argv[2]) : 1.0;

		if (iv <= 0)
			usage();
		if (do_watch(fd, iv) < 0)
			goto fail;
	} else if (!strcmp(cmd, "reset")) {
		if (ioctl(fd, THROTTLED_IOC_RESET_STATS) < 0)
			goto fail;
	} else if (!strcmp(cmd, "refill")) {
		if (ioctl(fd, THROTTLED_IOC_FILL_BUCKETS) < 0)
			goto fail;
	} else {
		usage();
	}
	close(fd);
	return 0;
fail:
	perror(cmd);
	close(fd);
	return 1;
}
