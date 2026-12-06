// SPDX-License-Identifier: GPL-2.0
/*
 * thrbench - push or pull chunks through /dev/throttled and show
 *            the throughput and the backpressure the token bucket applies.
 *
 *   thrbench [-r|-w] [-b chunk] [-t seconds] [-i interval] [-n] [-q]
 *
 *   -w          write (default)       -r   read
 *   -b SIZE     bytes per syscall (default 1K; K/M suffixes)
 *   -t SEC      run time (default 5)
 *   -i SEC      report interval (default 1)
 *   -n          O_NONBLOCK + poll(): counts EAGAIN instead of sleeping
 *   -q          only print the summary line
 *
 * Each interval prints throughput, syscalls, short transfers and the
 * average/max time a single call spent in the kernel; when the bucket is
 * empty that time is the backpressure.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "throttled_uapi.h"

#define DEV_PATH "/dev/" THROTTLED_DEVICE_NAME

struct window {
	unsigned long long bytes, calls, shorts, eagain, polls;
	double call_s, call_max;
};

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static size_t parse_size(const char *s)
{
	char *end;
	unsigned long long v = strtoull(s, &end, 0);

	if (*end == 'k' || *end == 'K')
		v <<= 10;
	else if (*end == 'm' || *end == 'M')
		v <<= 20;
	return v;
}

static void report(const char *tag, const struct window *w, double dt)
{
	printf("%-6s %9.2f KiB/s %8llu calls %7llu short %7llu eagain "
	       "%9.3f ms avg %9.3f ms max\n", tag,
	       w->bytes / 1024.0 / dt, w->calls, w->shorts, w->eagain,
	       w->calls ? w->call_s / w->calls * 1e3 : 0.0, w->call_max * 1e3);
	fflush(stdout);
}

static void usage(void)
{
	fprintf(stderr, "usage: thrbench [-r|-w] [-b chunk] [-t sec] [-i sec] [-n] [-q]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	int writing = 1, nonblock = 0, quiet = 0, opt, fd;
	size_t chunk = 1024;
	double runtime = 5, interval = 1;
	struct window win = {0}, tot = {0};
	char *buf;

	while ((opt = getopt(argc, argv, "rwb:t:i:nqh")) != -1) {
		switch (opt) {
		case 'r': writing = 0; break;
		case 'w': writing = 1; break;
		case 'b': chunk = parse_size(optarg); break;
		case 't': runtime = atof(optarg); break;
		case 'i': interval = atof(optarg); break;
		case 'n': nonblock = 1; break;
		case 'q': quiet = 1; break;
		default: usage();
		}
	}
	if (!chunk || runtime <= 0 || interval <= 0)
		usage();

	buf = malloc(chunk);
	if (!buf)
		return 1;
	memset(buf, 0xA5, chunk);

	fd = open(DEV_PATH, (writing ? O_WRONLY : O_RDONLY) |
		  (nonblock ? O_NONBLOCK : 0));
	if (fd < 0) {
		perror(DEV_PATH);
		return 1;
	}

	printf("%s %s, chunk %zu B, %.1f s%s\n", writing ? "writing to" : "reading from",
	       DEV_PATH, chunk, runtime, nonblock ? ", O_NONBLOCK+poll" : "");

	double start = now_s(), last = start, end = start + runtime;
	unsigned char bad = 0;

	while (now_s() < end) {
		if (nonblock) {
			struct pollfd p = { .fd = fd,
					    .events = writing ? POLLOUT : POLLIN };
			int ms = (int)((end - now_s()) * 1e3);

			win.polls++;
			if (poll(&p, 1, ms > 0 ? ms : 0) < 0) {
				perror("poll");
				break;
			}
		}

		double t0 = now_s();
		ssize_t n = writing ? write(fd, buf, chunk) : read(fd, buf, chunk);
		double t1 = now_s(), d = t1 - t0;

		if (n < 0) {
			if (errno == EAGAIN) {
				win.eagain++;
			} else if (errno != EINTR) {
				perror(writing ? "write" : "read");
				break;
			}
		} else {
			if (!writing)
				for (ssize_t i = 0; i < n; i++)
					bad |= buf[i] ^ buf[0];
			win.bytes += n;
			win.calls++;
			if ((size_t)n < chunk)
				win.shorts++;
			win.call_s += d;
			if (d > win.call_max)
				win.call_max = d;
		}

		if (t1 - last >= interval) {
			if (!quiet)
				report("  ", &win, t1 - last);
			tot.bytes += win.bytes;
			tot.calls += win.calls;
			tot.shorts += win.shorts;
			tot.eagain += win.eagain;
			tot.call_s += win.call_s;
			if (win.call_max > tot.call_max)
				tot.call_max = win.call_max;
			memset(&win, 0, sizeof(win));
			last = t1;
		}
	}
	double stop = now_s();

	tot.bytes += win.bytes;
	tot.calls += win.calls;
	tot.shorts += win.shorts;
	tot.eagain += win.eagain;
	tot.call_s += win.call_s;
	if (win.call_max > tot.call_max)
		tot.call_max = win.call_max;

	report("TOTAL", &tot, stop - start);
	printf("moved %llu bytes in %.3f s\n", tot.bytes, stop - start);
	if (!writing && bad)
		printf("WARNING: read data was not a uniform fill pattern\n");
	close(fd);
	free(buf);
	return 0;
}
