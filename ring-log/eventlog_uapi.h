/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * eventlog_uapi.h - user/kernel interface for /dev/eventlog
 *
 * Shared by the kernel module (eventlog.c) and the CLI tool (eventctl.c).
 */
#ifndef _EVENTLOG_UAPI_H
#define _EVENTLOG_UAPI_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
#else
#include <stdint.h>
#include <sys/ioctl.h>
#include <linux/types.h>
#endif

#define EVENTLOG_DEVICE_NAME	"eventlog"
#define EVENTLOG_MSG_MAX	96	/* bytes, including the NUL */

/* Event types (the "type" column in read() output). */
enum eventlog_type {
	EVENTLOG_T_INFO      = 0,	/* generic kernel message      */
	EVENTLOG_T_TELEMETRY = 1,	/* simulated sensor producer   */
	EVENTLOG_T_MODULE    = 2,	/* module load/unload hook     */
	EVENTLOG_T_USER      = 3,	/* injected via write()        */
	EVENTLOG_T_CONTROL   = 4,	/* clear / mode-change markers */
	EVENTLOG_T_MAX,
};

/* Ring behaviour when full. */
enum eventlog_mode {
	EVENTLOG_MODE_DROP_NEW   = 0,	/* reject the incoming event (default) */
	EVENTLOG_MODE_OVERWRITE  = 1,	/* evict the oldest unread event       */
};

struct eventlog_stats {
	__u64 capacity;		/* slots in the ring                         */
	__u64 count;		/* events currently buffered (unread)        */
	__u64 produced;		/* events ever pushed (== next sequence no.) */
	__u64 consumed;		/* events handed to readers                  */
	__u64 dropped;		/* incoming events rejected (DROP_NEW mode)  */
	__u64 overwritten;	/* unread events evicted (OVERWRITE mode)    */
	__u64 cleared;		/* unread events discarded by CLEAR          */
	__u32 mode;		/* enum eventlog_mode                        */
	__u32 sim_interval_ms;	/* simulated producer period, 0 = off        */
};

#define EVENTLOG_IOC_MAGIC	'E'

/* Discard every buffered event. Counters are kept. */
#define EVENTLOG_IOC_CLEAR		_IO(EVENTLOG_IOC_MAGIC, 1)
/* Snapshot buffer state and drop counters. */
#define EVENTLOG_IOC_GET_STATS		_IOR(EVENTLOG_IOC_MAGIC, 2, struct eventlog_stats)
/* Zero dropped/overwritten/cleared counters. */
#define EVENTLOG_IOC_RESET_COUNTERS	_IO(EVENTLOG_IOC_MAGIC, 3)
/* Set simulated producer period in ms (0 stops it). Needs CAP_SYS_ADMIN. */
#define EVENTLOG_IOC_SET_SIM		_IOW(EVENTLOG_IOC_MAGIC, 4, __u32)
/* Set full-buffer policy (enum eventlog_mode). Needs CAP_SYS_ADMIN. */
#define EVENTLOG_IOC_SET_MODE		_IOW(EVENTLOG_IOC_MAGIC, 5, __u32)

#endif /* _EVENTLOG_UAPI_H */
