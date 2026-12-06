// SPDX-License-Identifier: GPL-2.0
/*
 * eventlog.c - ring-buffer event & telemetry logger
 *
 * Exposes /dev/eventlog (misc device). Producers push timestamped events into
 * a fixed-size circular buffer:
 *
 *   - any kernel code, via the exported eventlog_push()/eventlog_printf()
 *   - a built-in kernel hook: module load/unload notifications
 *   - a simulated telemetry producer (timer driven, fake sensor readings)
 *   - user space, by write()ing a line to /dev/eventlog
 *
 * read() consumes events and returns them as formatted text lines:
 *
 *   <seq> <sec>.<usec> cpu<N> <type> <message>\n
 *
 * Sequence numbers are assigned to every pushed event, including ones that
 * are dropped, so gaps in <seq> show exactly where data was lost.
 *
 * ioctl() clears the buffer, reads statistics/drop counts, resets counters,
 * and controls the simulated producer and the full-buffer policy.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/timer.h>
#include <linux/random.h>
#include <linux/timekeeping.h>
#include <linux/log2.h>
#include <linux/capability.h>
#include <linux/version.h>
#include <linux/sched/signal.h>

#include "eventlog.h"

/* ---------------------------------------------------------------- params */

static unsigned int ring_size = 1024;
module_param(ring_size, uint, 0444);
MODULE_PARM_DESC(ring_size, "Number of event slots (rounded up to a power of two, 16..1048576)");

static unsigned int sim_interval_ms;
module_param(sim_interval_ms, uint, 0444);
MODULE_PARM_DESC(sim_interval_ms, "Initial simulated telemetry period in ms (0 = off)");

static unsigned int overwrite;
module_param(overwrite, uint, 0444);
MODULE_PARM_DESC(overwrite, "Initial full-buffer policy: 0 = drop new events, 1 = overwrite oldest");

static bool hook_modules = true;
module_param(hook_modules, bool, 0444);
MODULE_PARM_DESC(hook_modules, "Log module load/unload events (default: on)");

/* ------------------------------------------------------------ ring buffer */

struct ev_record {
	u64 seq;
	u64 ts_ns;		/* CLOCK_MONOTONIC */
	u32 cpu;
	u16 type;
	u16 len;
	char msg[EVENTLOG_MSG_MAX];
};

struct eventlog {
	spinlock_t lock;		/* protects everything below */
	struct ev_record *slots;
	u64 mask;			/* capacity - 1 */
	u64 head;			/* next slot to write (monotonic) */
	u64 tail;			/* next slot to read  (monotonic) */
	u64 produced;			/* also the next sequence number */
	u64 consumed;
	u64 dropped;
	u64 overwritten;
	u64 cleared;
	u32 mode;

	wait_queue_head_t readq;

	/* simulated producer */
	struct mutex sim_lock;		/* serialises start/stop */
	struct timer_list sim_timer;
	unsigned int sim_ms;		/* READ_ONCE from the timer */
	s32 sim_temp_mc;		/* random-walk state, timer-only */
	u32 sim_tick;
};

static struct eventlog evl;

static const char *const type_names[EVENTLOG_T_MAX] = {
	[EVENTLOG_T_INFO]      = "info",
	[EVENTLOG_T_TELEMETRY] = "telemetry",
	[EVENTLOG_T_MODULE]    = "module",
	[EVENTLOG_T_USER]      = "user",
	[EVENTLOG_T_CONTROL]   = "control",
};

static inline u64 ev_capacity(void)
{
	return evl.mask + 1;
}

/*
 * Core producer. Safe from any context (process, softirq, hardirq).
 * Returns 0 if stored, -ENOSPC if dropped because the ring was full.
 */
static int __eventlog_push(u16 type, const char *msg, size_t len)
{
	struct ev_record *rec;
	unsigned long flags;
	u64 ts = ktime_get_ns();
	int ret = 0;

	if (type >= EVENTLOG_T_MAX)
		type = EVENTLOG_T_INFO;
	if (len > EVENTLOG_MSG_MAX - 1)
		len = EVENTLOG_MSG_MAX - 1;

	spin_lock_irqsave(&evl.lock, flags);

	if (evl.head - evl.tail > evl.mask) {		/* full */
		if (evl.mode == EVENTLOG_MODE_OVERWRITE) {
			evl.tail++;
			evl.overwritten++;
		} else {
			evl.produced++;			/* burn the seq: visible gap */
			evl.dropped++;
			ret = -ENOSPC;
			goto out;
		}
	}

	rec = &evl.slots[evl.head & evl.mask];
	rec->seq = evl.produced++;
	rec->ts_ns = ts;
	rec->cpu = raw_smp_processor_id();
	rec->type = type;
	rec->len = len;
	memcpy(rec->msg, msg, len);
	rec->msg[len] = '\0';
	evl.head++;
out:
	spin_unlock_irqrestore(&evl.lock, flags);

	if (!ret)
		wake_up_interruptible(&evl.readq);
	return ret;
}

/**
 * eventlog_push - log a raw message
 * @type: enum eventlog_type
 * @msg:  message bytes (need not be NUL terminated)
 * @len:  length; truncated to EVENTLOG_MSG_MAX - 1
 *
 * Callable from any context. Returns 0 or -ENOSPC if the event was dropped.
 */
int eventlog_push(u16 type, const char *msg, size_t len)
{
	return __eventlog_push(type, msg, len);
}
EXPORT_SYMBOL_GPL(eventlog_push);

/**
 * eventlog_printf - log a formatted message (truncated to fit a slot)
 * @type: enum eventlog_type
 * @fmt:  printf-style format
 *
 * Callable from any context. Returns 0 or -ENOSPC if the event was dropped.
 */
int eventlog_printf(u16 type, const char *fmt, ...)
{
	char buf[EVENTLOG_MSG_MAX];
	va_list args;
	int n;

	va_start(args, fmt);
	n = vscnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);

	return __eventlog_push(type, buf, n);
}
EXPORT_SYMBOL_GPL(eventlog_printf);

/* Pop the oldest event into @out. Returns false if empty. */
static bool eventlog_pop(struct ev_record *out)
{
	unsigned long flags;
	bool got = false;

	spin_lock_irqsave(&evl.lock, flags);
	if (evl.head != evl.tail) {
		*out = evl.slots[evl.tail & evl.mask];
		evl.tail++;
		evl.consumed++;
		got = true;
	}
	spin_unlock_irqrestore(&evl.lock, flags);
	return got;
}

static bool eventlog_empty(void)
{
	unsigned long flags;
	bool empty;

	spin_lock_irqsave(&evl.lock, flags);
	empty = evl.head == evl.tail;
	spin_unlock_irqrestore(&evl.lock, flags);
	return empty;
}

static u64 eventlog_clear(void)
{
	unsigned long flags;
	u64 n;

	spin_lock_irqsave(&evl.lock, flags);
	n = evl.head - evl.tail;
	evl.tail = evl.head;
	evl.cleared += n;
	spin_unlock_irqrestore(&evl.lock, flags);
	return n;
}

static void eventlog_get_stats(struct eventlog_stats *st)
{
	unsigned long flags;

	memset(st, 0, sizeof(*st));
	spin_lock_irqsave(&evl.lock, flags);
	st->capacity    = ev_capacity();
	st->count       = evl.head - evl.tail;
	st->produced    = evl.produced;
	st->consumed    = evl.consumed;
	st->dropped     = evl.dropped;
	st->overwritten = evl.overwritten;
	st->cleared     = evl.cleared;
	st->mode        = evl.mode;
	spin_unlock_irqrestore(&evl.lock, flags);
	st->sim_interval_ms = READ_ONCE(evl.sim_ms);
}

static void eventlog_reset_counters(void)
{
	unsigned long flags;

	spin_lock_irqsave(&evl.lock, flags);
	evl.dropped = 0;
	evl.overwritten = 0;
	evl.cleared = 0;
	spin_unlock_irqrestore(&evl.lock, flags);
}

/* ---------------------------------------------- simulated telemetry source */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 2, 0)
#define ev_timer_delete_sync(t) timer_delete_sync(t)
#else
#define ev_timer_delete_sync(t) del_timer_sync(t)
#endif

static void sim_timer_fn(struct timer_list *t)
{
	unsigned int ms = READ_ONCE(evl.sim_ms);
	u32 r = get_random_u32();

	/* CPU temperature: bounded random walk around 45 C. */
	evl.sim_temp_mc += (s32)(r % 1001) - 500;
	evl.sim_temp_mc = clamp(evl.sim_temp_mc, 30000, 95000);

	switch (evl.sim_tick++ % 3) {
	case 0:
		eventlog_printf(EVENTLOG_T_TELEMETRY,
				"sensor=cpu_temp value=%d unit=mC", evl.sim_temp_mc);
		break;
	case 1:
		eventlog_printf(EVENTLOG_T_TELEMETRY,
				"sensor=fan_rpm value=%u unit=rpm",
				1200 + (r >> 10) % 2400);
		break;
	default:
		eventlog_printf(EVENTLOG_T_TELEMETRY,
				"sensor=rail_12v value=%u unit=mV",
				11800 + (r >> 20) % 400);
		break;
	}

	if (ms)
		mod_timer(&evl.sim_timer, jiffies + msecs_to_jiffies(ms));
}

static void sim_set_interval(unsigned int ms)
{
	mutex_lock(&evl.sim_lock);
	/* Stop first: the callback sees 0 and won't re-arm. */
	WRITE_ONCE(evl.sim_ms, 0);
	ev_timer_delete_sync(&evl.sim_timer);
	if (ms) {
		WRITE_ONCE(evl.sim_ms, ms);
		mod_timer(&evl.sim_timer, jiffies + msecs_to_jiffies(ms));
	}
	mutex_unlock(&evl.sim_lock);
}

/* ------------------------------------------------- kernel hook: modules */

static int module_event_cb(struct notifier_block *nb, unsigned long action,
			   void *data)
{
	struct module *mod = data;
	const char *what;

	switch (action) {
	case MODULE_STATE_COMING:
		what = "loading";
		break;
	case MODULE_STATE_LIVE:
		what = "live";
		break;
	case MODULE_STATE_GOING:
		what = "unloading";
		break;
	default:
		return NOTIFY_DONE;
	}
	eventlog_printf(EVENTLOG_T_MODULE, "module=%s state=%s", mod->name, what);
	return NOTIFY_OK;
}

static struct notifier_block module_nb = {
	.notifier_call = module_event_cb,
};

/* ---------------------------------------------------------- file ops */

#define EV_LINE_MAX (EVENTLOG_MSG_MAX + 64)

/* Per-open state: a formatted line that didn't fit in the user buffer. */
struct ev_reader {
	struct mutex lock;
	size_t off;
	size_t len;
	char line[EV_LINE_MAX];
};

static int ev_open(struct inode *inode, struct file *file)
{
	struct ev_reader *r = kzalloc(sizeof(*r), GFP_KERNEL);

	if (!r)
		return -ENOMEM;
	mutex_init(&r->lock);
	file->private_data = r;
	return stream_open(inode, file);
}

static int ev_release(struct inode *inode, struct file *file)
{
	kfree(file->private_data);
	return 0;
}

static size_t ev_format(const struct ev_record *rec, char *buf, size_t size)
{
	u64 sec = rec->ts_ns;
	u32 nsec = do_div(sec, NSEC_PER_SEC);

	return scnprintf(buf, size, "%llu %llu.%06u cpu%u %s %s\n",
			 rec->seq, sec, nsec / 1000, rec->cpu,
			 type_names[rec->type], rec->msg);
}

/*
 * Consuming read. Returns whole lines when possible; a line that doesn't fit
 * is split across calls (the remainder is held per open file). Blocks until
 * at least one byte is available unless O_NONBLOCK.
 */
static ssize_t ev_read(struct file *file, char __user *ubuf, size_t count,
		       loff_t *ppos)
{
	struct ev_reader *r = file->private_data;
	struct ev_record rec;
	size_t copied = 0;
	ssize_t ret;

	if (!count)
		return 0;

	if (mutex_lock_interruptible(&r->lock))
		return -ERESTARTSYS;

	while (copied < count) {
		size_t n;

		if (r->off == r->len) {
			if (!eventlog_pop(&rec)) {
				if (copied)
					break;
				if (file->f_flags & O_NONBLOCK) {
					ret = -EAGAIN;
					goto out;
				}
				mutex_unlock(&r->lock);
				if (wait_event_interruptible(evl.readq, !eventlog_empty()))
					return -ERESTARTSYS;
				if (mutex_lock_interruptible(&r->lock))
					return -ERESTARTSYS;
				continue;
			}
			r->len = ev_format(&rec, r->line, sizeof(r->line));
			r->off = 0;
		}

		n = min(count - copied, r->len - r->off);
		if (copy_to_user(ubuf + copied, r->line + r->off, n)) {
			ret = copied ? copied : -EFAULT;
			goto out;
		}
		r->off += n;
		copied += n;
	}
	ret = copied;
out:
	mutex_unlock(&r->lock);
	return ret;
}

/* write(): each line becomes one EVENTLOG_T_USER event. */
static ssize_t ev_write(struct file *file, const char __user *ubuf,
			size_t count, loff_t *ppos)
{
	char buf[EVENTLOG_MSG_MAX];
	size_t done = 0;

	while (done < count) {
		size_t chunk = min_t(size_t, count - done, sizeof(buf) - 1);
		char *nl;
		size_t len;

		if (copy_from_user(buf, ubuf + done, chunk))
			return done ? done : -EFAULT;

		nl = memchr(buf, '\n', chunk);
		if (nl) {
			len = nl - buf;
			done += len + 1;
		} else {
			len = chunk;	/* over-long line: split */
			done += chunk;
		}
		if (len)
			__eventlog_push(EVENTLOG_T_USER, buf, len);
	}
	return done;
}

static __poll_t ev_poll(struct file *file, poll_table *wait)
{
	struct ev_reader *r = file->private_data;
	__poll_t mask = EPOLLOUT | EPOLLWRNORM;

	poll_wait(file, &evl.readq, wait);
	if (!eventlog_empty() || READ_ONCE(r->off) != READ_ONCE(r->len))
		mask |= EPOLLIN | EPOLLRDNORM;
	return mask;
}

static long ev_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *argp = (void __user *)arg;
	struct eventlog_stats st;
	u64 n;
	u32 val;

	switch (cmd) {
	case EVENTLOG_IOC_GET_STATS:
		eventlog_get_stats(&st);
		if (copy_to_user(argp, &st, sizeof(st)))
			return -EFAULT;
		return 0;

	case EVENTLOG_IOC_CLEAR:
		if (!(file->f_mode & FMODE_WRITE))
			return -EBADF;
		n = eventlog_clear();
		eventlog_printf(EVENTLOG_T_CONTROL, "buffer cleared discarded=%llu", n);
		return 0;

	case EVENTLOG_IOC_RESET_COUNTERS:
		if (!(file->f_mode & FMODE_WRITE))
			return -EBADF;
		eventlog_reset_counters();
		return 0;

	case EVENTLOG_IOC_SET_SIM:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if (get_user(val, (u32 __user *)argp))
			return -EFAULT;
		sim_set_interval(val);
		eventlog_printf(EVENTLOG_T_CONTROL, "sim_interval_ms=%u", val);
		return 0;

	case EVENTLOG_IOC_SET_MODE:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if (get_user(val, (u32 __user *)argp))
			return -EFAULT;
		if (val != EVENTLOG_MODE_DROP_NEW && val != EVENTLOG_MODE_OVERWRITE)
			return -EINVAL;
		spin_lock_irq(&evl.lock);
		evl.mode = val;
		spin_unlock_irq(&evl.lock);
		eventlog_printf(EVENTLOG_T_CONTROL, "mode=%s",
				val == EVENTLOG_MODE_OVERWRITE ? "overwrite" : "drop_new");
		return 0;
	}
	return -ENOTTY;
}

static const struct file_operations ev_fops = {
	.owner		= THIS_MODULE,
	.open		= ev_open,
	.release	= ev_release,
	.read		= ev_read,
	.write		= ev_write,
	.poll		= ev_poll,
	.unlocked_ioctl	= ev_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
	.llseek		= noop_llseek,
};

static struct miscdevice ev_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= EVENTLOG_DEVICE_NAME,
	.fops	= &ev_fops,
	.mode	= 0666,
};

/* ------------------------------------------------------------ init/exit */

static int __init eventlog_init(void)
{
	unsigned int cap = clamp(ring_size, 16U, 1U << 20);
	int ret;

	cap = roundup_pow_of_two(cap);

	evl.slots = kvcalloc(cap, sizeof(*evl.slots), GFP_KERNEL);
	if (!evl.slots)
		return -ENOMEM;

	spin_lock_init(&evl.lock);
	init_waitqueue_head(&evl.readq);
	mutex_init(&evl.sim_lock);
	timer_setup(&evl.sim_timer, sim_timer_fn, 0);
	evl.mask = cap - 1;
	evl.mode = overwrite ? EVENTLOG_MODE_OVERWRITE : EVENTLOG_MODE_DROP_NEW;
	evl.sim_temp_mc = 45000;

	ret = misc_register(&ev_misc);
	if (ret)
		goto err_free;

	if (hook_modules) {
		ret = register_module_notifier(&module_nb);
		if (ret)
			goto err_misc;
	}

	eventlog_printf(EVENTLOG_T_INFO, "eventlog started capacity=%u mode=%s",
			cap, evl.mode ? "overwrite" : "drop_new");

	if (sim_interval_ms)
		sim_set_interval(sim_interval_ms);

	pr_info("/dev/%s ready: %u slots, %zu bytes\n",
		EVENTLOG_DEVICE_NAME, cap, cap * sizeof(*evl.slots));
	return 0;

err_misc:
	misc_deregister(&ev_misc);
err_free:
	kvfree(evl.slots);
	return ret;
}

static void __exit eventlog_exit(void)
{
	sim_set_interval(0);
	if (hook_modules)
		unregister_module_notifier(&module_nb);
	misc_deregister(&ev_misc);
	kvfree(evl.slots);
	pr_info("unloaded\n");
}

module_init(eventlog_init);
module_exit(eventlog_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Ring-buffer event & telemetry logger (/dev/eventlog)");
MODULE_AUTHOR("eventlog");
