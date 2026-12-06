/* SPDX-License-Identifier: GPL-2.0 */
/*
 * eventlog.h - in-kernel producer API for /dev/eventlog
 *
 * Other modules can log events by calling these (they are EXPORT_SYMBOL_GPL),
 * e.g.  eventlog_printf(EVENTLOG_T_INFO, "irq=%d spurious", irq);
 * Both are safe from any context, including hard IRQ.
 */
#ifndef _EVENTLOG_H
#define _EVENTLOG_H

#include <linux/types.h>
#include <linux/compiler.h>
#include "eventlog_uapi.h"

int eventlog_push(u16 type, const char *msg, size_t len);
__printf(2, 3) int eventlog_printf(u16 type, const char *fmt, ...);

#endif /* _EVENTLOG_H */
