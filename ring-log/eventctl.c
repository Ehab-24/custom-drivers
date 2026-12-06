// SPDX-License-Identifier: GPL-2.0
/*
 * eventctl - CLI for /dev/eventlog
 *
 *   eventctl stats                 show buffer state and drop counts
 *   eventctl clear                 discard all buffered events
 *   eventctl reset                 zero dropped/overwritten/cleared counters
 *   eventctl sim <ms>              start simulated telemetry (0 = stop)   [root]
 *   eventctl mode drop|overwrite   set full-buffer policy                 [root]
 *   eventctl push <text...>        inject a user event
 *   eventctl read [-f]             drain events (-f: keep following)
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include "eventlog_uapi.h"

static const char *dev = "/dev/" EVENTLOG_DEVICE_NAME;

static void usage(const char *prog)
{
	fprintf(stderr,
		"usage: %s [-d device] <command>\n"
		"  stats                 show buffer state and drop counts\n"
		"  clear                 discard all buffered events\n"
		"  reset                 zero dropped/overwritten/cleared counters\n"
		"  sim <ms>              simulated telemetry period, 0 = stop (root)\n"
		"  mode drop|overwrite   full-buffer policy (root)\n"
		"  push <text...>        inject a user event\n"
		"  read [-f]             drain events; -f keeps following\n",
		prog);
	exit(2);
}

static int open_dev(int flags)
{
	int fd = open(dev, flags);

	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", dev, strerror(errno));
		exit(1);
	}
	return fd;
}

static void xioctl(int fd, unsigned long req, void *arg, const char *what)
{
	if (ioctl(fd, req, arg) < 0) {
		fprintf(stderr, "%s: %s\n", what, strerror(errno));
		exit(1);
	}
}

static int cmd_stats(void)
{
	struct eventlog_stats st;
	int fd = open_dev(O_RDONLY);

	xioctl(fd, EVENTLOG_IOC_GET_STATS, &st, "GET_STATS");
	printf("capacity     %llu\n", (unsigned long long)st.capacity);
	printf("buffered     %llu (%.1f%%)\n", (unsigned long long)st.count,
	       st.capacity ? 100.0 * st.count / st.capacity : 0.0);
	printf("produced     %llu\n", (unsigned long long)st.produced);
	printf("consumed     %llu\n", (unsigned long long)st.consumed);
	printf("dropped      %llu\n", (unsigned long long)st.dropped);
	printf("overwritten  %llu\n", (unsigned long long)st.overwritten);
	printf("cleared      %llu\n", (unsigned long long)st.cleared);
	printf("mode         %s\n",
	       st.mode == EVENTLOG_MODE_OVERWRITE ? "overwrite" : "drop");
	if (st.sim_interval_ms)
		printf("simulator    every %u ms\n", st.sim_interval_ms);
	else
		printf("simulator    off\n");
	close(fd);
	return 0;
}

static int cmd_simple(unsigned long req, const char *what)
{
	int fd = open_dev(O_WRONLY);

	xioctl(fd, req, NULL, what);
	close(fd);
	return 0;
}

static int cmd_set_u32(unsigned long req, __u32 val, const char *what)
{
	int fd = open_dev(O_RDONLY);

	xioctl(fd, req, &val, what);
	close(fd);
	return 0;
}

static int cmd_push(int argc, char **argv)
{
	char buf[EVENTLOG_MSG_MAX];
	size_t len = 0;
	int fd;

	for (int i = 0; i < argc; i++) {
		int n = snprintf(buf + len, sizeof(buf) - len, "%s%s",
				 i ? " " : "", argv[i]);
		if (n < 0 || (size_t)n >= sizeof(buf) - len) {
			len = sizeof(buf) - 1;
			break;
		}
		len += n;
	}
	fd = open_dev(O_WRONLY);
	if (write(fd, buf, len) < 0) {
		fprintf(stderr, "write: %s\n", strerror(errno));
		return 1;
	}
	close(fd);
	return 0;
}

static int cmd_read(int follow)
{
	char buf[8192];
	int fd = open_dev(O_RDONLY | (follow ? 0 : O_NONBLOCK));

	for (;;) {
		ssize_t n = read(fd, buf, sizeof(buf));

		if (n < 0) {
			if (errno == EAGAIN)
				break;
			if (errno == EINTR)
				continue;
			fprintf(stderr, "read: %s\n", strerror(errno));
			return 1;
		}
		if (n == 0)
			break;
		if (fwrite(buf, 1, n, stdout) != (size_t)n)
			return 1;
		if (follow)
			fflush(stdout);
	}
	close(fd);
	return 0;
}

int main(int argc, char **argv)
{
	const char *prog = argv[0];
	const char *cmd;

	if (argc >= 3 && !strcmp(argv[1], "-d")) {
		dev = argv[2];
		argc -= 2;
		argv += 2;
	}
	if (argc < 2)
		usage(prog);
	cmd = argv[1];

	if (!strcmp(cmd, "stats"))
		return cmd_stats();
	if (!strcmp(cmd, "clear"))
		return cmd_simple(EVENTLOG_IOC_CLEAR, "CLEAR");
	if (!strcmp(cmd, "reset"))
		return cmd_simple(EVENTLOG_IOC_RESET_COUNTERS, "RESET_COUNTERS");
	if (!strcmp(cmd, "sim") && argc == 3) {
		char *end;
		unsigned long ms = strtoul(argv[2], &end, 0);

		if (*end || ms > 0xffffffffUL)
			usage(prog);
		return cmd_set_u32(EVENTLOG_IOC_SET_SIM, (__u32)ms, "SET_SIM");
	}
	if (!strcmp(cmd, "mode") && argc == 3) {
		__u32 m;

		if (!strcmp(argv[2], "drop"))
			m = EVENTLOG_MODE_DROP_NEW;
		else if (!strcmp(argv[2], "overwrite"))
			m = EVENTLOG_MODE_OVERWRITE;
		else
			usage(prog);
		return cmd_set_u32(EVENTLOG_IOC_SET_MODE, m, "SET_MODE");
	}
	if (!strcmp(cmd, "push") && argc >= 3)
		return cmd_push(argc - 2, argv + 2);
	if (!strcmp(cmd, "read"))
		return cmd_read(argc >= 3 && !strcmp(argv[2], "-f"));

	usage(prog);
	return 2;
}
