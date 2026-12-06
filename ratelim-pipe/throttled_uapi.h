/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * throttled_uapi.h - user/kernel interface for /dev/throttled
 *
 * Shared by the kernel module (throttled.c) and the user tools
 * (throttlectl.c, thrbench.c).
 *
 * /dev/throttled is a rate-limited sink/source:
 *   write()  discards data like /dev/null, but only as fast as the
 *            write token bucket allows.
 *   read()   returns fill bytes (zeros by default) like /dev/zero, but only
 *            as fast as the read token bucket allows.
 *
 * Reads and writes each have their own token bucket; both share one
 * configuration (rate, burst, refill tick).
 */
#ifndef _THROTTLED_UAPI_H
#define _THROTTLED_UAPI_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
#else
#include <stdint.h>
#include <sys/ioctl.h>
#include <linux/types.h>
#endif

#define THROTTLED_DEVICE_NAME	"throttled"

#define THROTTLED_RATE_MAX	(4ULL << 30)	/* 4 GiB/s; 0 = unlimited  */
#define THROTTLED_BURST_MAX	(1ULL << 40)	/* 1 TiB                     */
#define THROTTLED_TICK_MIN_MS	1
#define THROTTLED_TICK_MAX_MS	1000

struct throttled_config {
	__u64 rate;		/* bytes per second per direction, 0 = unlimited  */
	__u64 burst;		/* bucket depth in bytes; must be >= rate*tick    */
	__u32 tick_ms;		/* refill timer period                            */
	__u8  fill;		/* byte value returned by read()                  */
	__u8  pad[3];		/* must be zero                                   */
};

struct throttled_dir_stats {
	__u64 bytes;		/* bytes moved                                    */
	__u64 calls;		/* read()/write() calls that moved >= 1 byte      */
	__u64 throttled;	/* times a caller found the bucket empty          */
	__u64 eagain;		/* O_NONBLOCK calls refused with -EAGAIN          */
	__u64 wait_ns;		/* total time callers spent blocked               */
	__u64 tokens;		/* tokens currently in the bucket                 */
};

struct throttled_stats {
	struct throttled_dir_stats rd;
	struct throttled_dir_stats wr;
	__u64 refills;		/* timer ticks that added tokens                  */
};

#define THROTTLED_IOC_MAGIC	0xE7

/* Read the current configuration. */
#define THROTTLED_IOC_GET_CONFIG  _IOR(THROTTLED_IOC_MAGIC, 1, struct throttled_config)
/* Replace the configuration atomically. Needs CAP_SYS_ADMIN. */
#define THROTTLED_IOC_SET_CONFIG  _IOW(THROTTLED_IOC_MAGIC, 2, struct throttled_config)
/* Snapshot counters and bucket levels. */
#define THROTTLED_IOC_GET_STATS   _IOR(THROTTLED_IOC_MAGIC, 3, struct throttled_stats)
/* Zero the counters (bucket levels are kept). */
#define THROTTLED_IOC_RESET_STATS _IO(THROTTLED_IOC_MAGIC, 4)
/* Refill both buckets to the burst size. Needs CAP_SYS_ADMIN. */
#define THROTTLED_IOC_FILL_BUCKETS _IO(THROTTLED_IOC_MAGIC, 5)

#endif /* _THROTTLED_UAPI_H */
