// SPDX-License-Identifier: GPL-2.0
/*
 * throttled.c - rate-limited byte sink/source (/dev/throttled)
 *
 * A /dev/null + /dev/zero hybrid whose throughput is capped by a token
 * bucket per direction:
 *
 *   write(2)  consumes write tokens and discards the data.
 *   read(2)   consumes read tokens and returns fill bytes (zero by default).
 *
 * A kernel timer (timer_list) refills both buckets every tick_ms with
 * rate * elapsed_time tokens, capped at the burst size. Refill is computed
 * from the real elapsed time (ktime) with the sub-byte remainder carried
 * over, so the long-run rate is exact regardless of jiffy granularity or
 * timer slack. The timer stops itself once both buckets are full and is
 * re-armed by the first caller that takes tokens.
 *
 * Backpressure semantics follow pipes:
 *   - blocking write() sleeps until the whole buffer has been accepted
 *     (returns a short count if a signal arrives after some progress);
 *   - blocking read() sleeps until at least one token is available and
 *     returns min(count, tokens) bytes;
 *   - O_NONBLOCK callers get a short count or -EAGAIN;
 *   - poll() reports EPOLLIN / EPOLLOUT when the bucket holds tokens.
 *
 * rate == 0 means unlimited (behaves exactly like /dev/null / /dev/zero).
 *
 * Control: ioctl() (see throttled_uapi.h) and sysfs attributes under
 * /sys/class/misc/throttled/{rate,burst,tick_ms,fill,stats}.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/poll.h>
#include <linux/wait.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/sched/signal.h>
#include <linux/capability.h>
#include <linux/version.h>

#include "throttled_uapi.h"

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 2, 0)
#define timer_delete_sync(t)	del_timer_sync(t)
#endif
#ifndef from_timer
#define from_timer(var, t, field)	timer_container_of(var, t, field)
#endif

#define THR_RD		0
#define THR_WR		1
#define THR_FILL_CHUNK	256
/*
 * Never credit more than this much elapsed time in one refill. Keeps
 * rate * elapsed below 2^64: 4 GiB/s * 2e9 ns ~= 8.6e18 < 1.8e19.
 */
#define THR_MAX_ELAPSED_NS	(2ULL * NSEC_PER_SEC)

/* ---- module parameters (initial configuration) ---- */

static unsigned long long rate = 10 * 1024;	/* 10 KiB/s */
module_param(rate, ullong, 0444);
MODULE_PARM_DESC(rate, "Initial rate limit in bytes/s per direction (0 = unlimited, default 10240)");

static unsigned long long burst = 4096;
module_param(burst, ullong, 0444);
MODULE_PARM_DESC(burst, "Initial bucket depth in bytes (default 4096)");

static unsigned int tick_ms = 10;
module_param(tick_ms, uint, 0444);
MODULE_PARM_DESC(tick_ms, "Refill timer period in ms, 1..1000 (default 10)");

static unsigned char fill;
module_param(fill, byte, 0444);
MODULE_PARM_DESC(fill, "Byte value returned by read() (default 0)");

/* ---- device state ---- */

struct thr_bucket {
	u64 tokens;
	wait_queue_head_t wq;
	struct throttled_dir_stats st;	/* st.tokens filled on snapshot */
};

struct thr_dev {
	spinlock_t lock;		/* protects everything below except cfg_mutex */
	struct mutex cfg_mutex;		/* serialises config read-modify-write */
	struct throttled_config cfg;
	unsigned long period;		/* timer period in jiffies */
	struct thr_bucket b[2];
	struct timer_list timer;
	bool timer_on;
	bool stopping;
	u64 last_ns;			/* time of last refill */
	u64 frac;			/* carried remainder, in byte*ns (< NSEC_PER_SEC) */
	u64 refills;
};

static struct thr_dev thr;

/* ---- token bucket core (all *_locked helpers need thr.lock) ---- */

static bool thr_buckets_full_locked(struct thr_dev *d)
{
	return d->b[THR_RD].tokens >= d->cfg.burst &&
	       d->b[THR_WR].tokens >= d->cfg.burst;
}

/* Credit tokens for the time elapsed since the last refill. */
static bool thr_refill_locked(struct thr_dev *d)
{
	u64 now = ktime_get_ns();
	u64 elapsed = now - d->last_ns;
	u64 acc, add;
	u32 rem;
	int i;

	d->last_ns = now;
	if (!d->cfg.rate)
		return false;
	if (elapsed > THR_MAX_ELAPSED_NS)
		elapsed = THR_MAX_ELAPSED_NS;

	acc = d->cfg.rate * elapsed + d->frac;
	add = div_u64_rem(acc, NSEC_PER_SEC, &rem);
	d->frac = rem;
	if (!add)
		return false;

	for (i = 0; i < 2; i++)
		d->b[i].tokens = min(d->b[i].tokens + add, d->cfg.burst);
	if (thr_buckets_full_locked(d))
		d->frac = 0;
	d->refills++;
	return true;
}

/* Make sure the refill timer is running if a bucket has room. */
static void thr_kick_locked(struct thr_dev *d)
{
	if (d->timer_on || d->stopping || !d->cfg.rate ||
	    thr_buckets_full_locked(d))
		return;
	/*
	 * The timer only stops when both buckets are full, so no credit was
	 * lost while it was idle: restart the clock from now.
	 */
	d->last_ns = ktime_get_ns();
	d->frac = 0;
	d->timer_on = true;
	mod_timer(&d->timer, jiffies + d->period);
}

static void thr_wake_all(struct thr_dev *d)
{
	wake_up_interruptible_poll(&d->b[THR_RD].wq, EPOLLIN | EPOLLRDNORM);
	wake_up_interruptible_poll(&d->b[THR_WR].wq, EPOLLOUT | EPOLLWRNORM);
}

static void thr_timer_fn(struct timer_list *t)
{
	struct thr_dev *d = from_timer(d, t, timer);
	bool added;

	spin_lock(&d->lock);
	if (d->stopping) {
		d->timer_on = false;
		spin_unlock(&d->lock);
		return;
	}
	added = thr_refill_locked(d);
	if (d->cfg.rate && !thr_buckets_full_locked(d))
		mod_timer(&d->timer, jiffies + d->period);
	else
		d->timer_on = false;
	spin_unlock(&d->lock);

	if (added)
		thr_wake_all(d);
}

static bool thr_ready(struct thr_dev *d, struct thr_bucket *b)
{
	return READ_ONCE(b->tokens) || !READ_ONCE(d->cfg.rate) ||
	       READ_ONCE(d->stopping);
}

/*
 * Take up to @want tokens from bucket @dir, sleeping while it is empty
 * unless @nonblock. Returns the number granted (> 0) or -errno.
 */
static ssize_t thr_take(struct thr_dev *d, int dir, size_t want, bool nonblock)
{
	struct thr_bucket *b = &d->b[dir];
	bool waited = false;
	u64 t0 = 0;
	ssize_t n;

	spin_lock_bh(&d->lock);
	for (;;) {
		if (!d->cfg.rate) {
			n = want;
			break;
		}
		if (b->tokens) {
			n = min_t(u64, want, b->tokens);
			b->tokens -= n;
			thr_kick_locked(d);
			break;
		}
		if (nonblock) {
			b->st.eagain++;
			n = -EAGAIN;
			break;
		}
		if (d->stopping) {
			n = -ENODEV;
			break;
		}
		if (!waited) {
			waited = true;
			b->st.throttled++;
			t0 = ktime_get_ns();
		}
		thr_kick_locked(d);
		spin_unlock_bh(&d->lock);

		if (wait_event_interruptible(b->wq, thr_ready(d, b))) {
			spin_lock_bh(&d->lock);
			n = -ERESTARTSYS;
			break;
		}
		spin_lock_bh(&d->lock);
	}
	if (waited)
		b->st.wait_ns += ktime_get_ns() - t0;
	spin_unlock_bh(&d->lock);
	return n;
}

/* Give back tokens that were taken but not used (e.g. on -EFAULT). */
static void thr_refund(struct thr_dev *d, int dir, size_t n)
{
	struct thr_bucket *b = &d->b[dir];

	if (!n)
		return;
	spin_lock_bh(&d->lock);
	if (d->cfg.rate)
		b->tokens = min_t(u64, b->tokens + n, d->cfg.burst);
	spin_unlock_bh(&d->lock);
	wake_up_interruptible(&b->wq);
}

static void thr_account(struct thr_dev *d, int dir, size_t bytes)
{
	spin_lock_bh(&d->lock);
	d->b[dir].st.bytes += bytes;
	d->b[dir].st.calls++;
	spin_unlock_bh(&d->lock);
}

/* ---- configuration ---- */

static unsigned long thr_period_jiffies(u32 ms)
{
	unsigned long j = msecs_to_jiffies(ms);

	return j ? j : 1;
}

static int thr_validate(const struct throttled_config *c)
{
	u64 per_tick;

	if (c->pad[0] | c->pad[1] | c->pad[2])
		return -EINVAL;
	if (c->tick_ms < THROTTLED_TICK_MIN_MS ||
	    c->tick_ms > THROTTLED_TICK_MAX_MS)
		return -EINVAL;
	if (c->rate > THROTTLED_RATE_MAX || c->burst > THROTTLED_BURST_MAX)
		return -EINVAL;
	if (!c->rate)
		return 0;
	/*
	 * A bucket shallower than one tick's refill would silently cap the
	 * rate at burst/tick. Use the real (jiffy-rounded) period.
	 */
	per_tick = DIV_ROUND_UP_ULL(c->rate *
		jiffies_to_msecs(thr_period_jiffies(c->tick_ms)), MSEC_PER_SEC);
	if (c->burst < max_t(u64, per_tick, 1))
		return -EINVAL;
	return 0;
}

/* Caller holds cfg_mutex and has validated @c. */
static void thr_apply(struct thr_dev *d, const struct throttled_config *c)
{
	int i;

	spin_lock_bh(&d->lock);
	thr_refill_locked(d);		/* settle credit at the old rate */
	d->cfg = *c;
	d->period = thr_period_jiffies(c->tick_ms);
	for (i = 0; i < 2; i++)
		d->b[i].tokens = min(d->b[i].tokens, c->burst);
	d->last_ns = ktime_get_ns();
	d->frac = 0;
	if (d->timer_on)
		mod_timer(&d->timer, jiffies + d->period);
	else
		thr_kick_locked(d);
	spin_unlock_bh(&d->lock);

	thr_wake_all(d);
}

static void thr_get_config(struct thr_dev *d, struct throttled_config *c)
{
	spin_lock_bh(&d->lock);
	*c = d->cfg;
	spin_unlock_bh(&d->lock);
}

static int thr_set_config(struct thr_dev *d, const struct throttled_config *c)
{
	int ret = thr_validate(c);

	if (ret)
		return ret;
	mutex_lock(&d->cfg_mutex);
	thr_apply(d, c);
	mutex_unlock(&d->cfg_mutex);
	return 0;
}

static void thr_get_stats(struct thr_dev *d, struct throttled_stats *s)
{
	spin_lock_bh(&d->lock);
	s->rd = d->b[THR_RD].st;
	s->wr = d->b[THR_WR].st;
	s->rd.tokens = d->b[THR_RD].tokens;
	s->wr.tokens = d->b[THR_WR].tokens;
	s->refills = d->refills;
	spin_unlock_bh(&d->lock);
}

static void thr_reset_stats(struct thr_dev *d)
{
	int i;

	spin_lock_bh(&d->lock);
	for (i = 0; i < 2; i++)
		memset(&d->b[i].st, 0, sizeof(d->b[i].st));
	d->refills = 0;
	spin_unlock_bh(&d->lock);
}

static void thr_fill_buckets(struct thr_dev *d)
{
	int i;

	spin_lock_bh(&d->lock);
	for (i = 0; i < 2; i++)
		d->b[i].tokens = d->cfg.burst;
	d->frac = 0;
	spin_unlock_bh(&d->lock);
	thr_wake_all(d);
}

/* ---- file operations ---- */

static ssize_t thr_write(struct file *file, const char __user *buf,
			 size_t count, loff_t *ppos)
{
	bool nonblock = file->f_flags & O_NONBLOCK;
	size_t done = 0;
	ssize_t n;

	if (!count)
		return 0;

	/* Like /dev/null the payload is never touched; only the rate is. */
	while (done < count) {
		n = thr_take(&thr, THR_WR, count - done, nonblock);
		if (n < 0) {
			if (done)
				break;		/* report partial progress */
			return n;
		}
		done += n;
		if (nonblock)
			break;			/* take what we can, don't loop */
	}
	thr_account(&thr, THR_WR, done);
	return done;
}

/* Copy @n bytes of @val to user space; returns bytes NOT copied. */
static size_t thr_fill_user(char __user *buf, size_t n, u8 val)
{
	char chunk[THR_FILL_CHUNK];
	size_t off = 0;

	if (!val)
		return clear_user(buf, n);

	memset(chunk, val, sizeof(chunk));
	while (off < n) {
		size_t len = min_t(size_t, n - off, sizeof(chunk));
		size_t left = copy_to_user(buf + off, chunk, len);

		off += len - left;
		if (left)
			break;
		if (!(off & (PAGE_SIZE - 1)))
			cond_resched();
	}
	return n - off;
}

static ssize_t thr_read(struct file *file, char __user *buf,
			size_t count, loff_t *ppos)
{
	bool nonblock = file->f_flags & O_NONBLOCK;
	size_t left, copied;
	ssize_t n;

	if (!count)
		return 0;

	n = thr_take(&thr, THR_RD, count, nonblock);
	if (n < 0)
		return n;

	left = thr_fill_user(buf, n, READ_ONCE(thr.cfg.fill));
	copied = n - left;
	thr_refund(&thr, THR_RD, left);
	if (!copied)
		return -EFAULT;
	thr_account(&thr, THR_RD, copied);
	return copied;
}

static __poll_t thr_poll(struct file *file, poll_table *wait)
{
	__poll_t mask = 0;

	poll_wait(file, &thr.b[THR_RD].wq, wait);
	poll_wait(file, &thr.b[THR_WR].wq, wait);

	spin_lock_bh(&thr.lock);
	if (!thr.cfg.rate || thr.b[THR_RD].tokens)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (!thr.cfg.rate || thr.b[THR_WR].tokens)
		mask |= EPOLLOUT | EPOLLWRNORM;
	spin_unlock_bh(&thr.lock);
	return mask;
}

static long thr_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *uarg = (void __user *)arg;
	struct throttled_config cfg;
	struct throttled_stats st;

	switch (cmd) {
	case THROTTLED_IOC_GET_CONFIG:
		thr_get_config(&thr, &cfg);
		return copy_to_user(uarg, &cfg, sizeof(cfg)) ? -EFAULT : 0;

	case THROTTLED_IOC_SET_CONFIG:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if (copy_from_user(&cfg, uarg, sizeof(cfg)))
			return -EFAULT;
		return thr_set_config(&thr, &cfg);

	case THROTTLED_IOC_GET_STATS:
		memset(&st, 0, sizeof(st));
		thr_get_stats(&thr, &st);
		return copy_to_user(uarg, &st, sizeof(st)) ? -EFAULT : 0;

	case THROTTLED_IOC_RESET_STATS:
		thr_reset_stats(&thr);
		return 0;

	case THROTTLED_IOC_FILL_BUCKETS:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		thr_fill_buckets(&thr);
		return 0;
	}
	return -ENOTTY;
}

static const struct file_operations thr_fops = {
	.owner		= THIS_MODULE,
	.read		= thr_read,
	.write		= thr_write,
	.poll		= thr_poll,
	.unlocked_ioctl	= thr_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
	.llseek		= noop_llseek,
};

/* ---- sysfs: /sys/class/misc/throttled/ ---- */

static ssize_t thr_show_u64(char *buf, u64 v)
{
	return sysfs_emit(buf, "%llu\n", v);
}

static ssize_t rate_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return thr_show_u64(buf, READ_ONCE(thr.cfg.rate));
}

static ssize_t burst_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return thr_show_u64(buf, READ_ONCE(thr.cfg.burst));
}

static ssize_t tick_ms_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return thr_show_u64(buf, READ_ONCE(thr.cfg.tick_ms));
}

static ssize_t fill_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return thr_show_u64(buf, READ_ONCE(thr.cfg.fill));
}

enum thr_field { F_RATE, F_BURST, F_TICK, F_FILL };

static ssize_t thr_store_field(enum thr_field f, const char *buf, size_t len)
{
	struct throttled_config c;
	u64 v;
	int ret;

	ret = kstrtou64(buf, 0, &v);
	if (ret)
		return ret;

	mutex_lock(&thr.cfg_mutex);
	thr_get_config(&thr, &c);
	switch (f) {
	case F_RATE:
		c.rate = v;
		break;
	case F_BURST:
		c.burst = v;
		break;
	case F_TICK:
		if (v > U32_MAX)
			ret = -EINVAL;
		c.tick_ms = v;
		break;
	case F_FILL:
		if (v > U8_MAX)
			ret = -EINVAL;
		c.fill = v;
		break;
	}
	if (!ret)
		ret = thr_validate(&c);
	if (!ret)
		thr_apply(&thr, &c);
	mutex_unlock(&thr.cfg_mutex);
	return ret ? ret : len;
}

static ssize_t rate_store(struct device *dev, struct device_attribute *a,
			  const char *buf, size_t len)
{
	return thr_store_field(F_RATE, buf, len);
}

static ssize_t burst_store(struct device *dev, struct device_attribute *a,
			   const char *buf, size_t len)
{
	return thr_store_field(F_BURST, buf, len);
}

static ssize_t tick_ms_store(struct device *dev, struct device_attribute *a,
			     const char *buf, size_t len)
{
	return thr_store_field(F_TICK, buf, len);
}

static ssize_t fill_store(struct device *dev, struct device_attribute *a,
			  const char *buf, size_t len)
{
	return thr_store_field(F_FILL, buf, len);
}

static ssize_t stats_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct throttled_stats s;

	thr_get_stats(&thr, &s);
	return sysfs_emit(buf,
		"dir   bytes calls throttled eagain wait_ns tokens\n"
		"read  %llu %llu %llu %llu %llu %llu\n"
		"write %llu %llu %llu %llu %llu %llu\n"
		"refills %llu\n",
		s.rd.bytes, s.rd.calls, s.rd.throttled, s.rd.eagain,
		s.rd.wait_ns, s.rd.tokens,
		s.wr.bytes, s.wr.calls, s.wr.throttled, s.wr.eagain,
		s.wr.wait_ns, s.wr.tokens,
		s.refills);
}

static DEVICE_ATTR_RW(rate);
static DEVICE_ATTR_RW(burst);
static DEVICE_ATTR_RW(tick_ms);
static DEVICE_ATTR_RW(fill);
static DEVICE_ATTR_RO(stats);

static struct attribute *thr_attrs[] = {
	&dev_attr_rate.attr,
	&dev_attr_burst.attr,
	&dev_attr_tick_ms.attr,
	&dev_attr_fill.attr,
	&dev_attr_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(thr);

static struct miscdevice thr_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= THROTTLED_DEVICE_NAME,
	.fops	= &thr_fops,
	.groups	= thr_groups,
	.mode	= 0666,		/* data path is unprivileged; config needs root */
};

/* ---- module init/exit ---- */

static int __init thr_init(void)
{
	struct throttled_config c = {
		.rate	 = rate,
		.burst	 = burst,
		.tick_ms = tick_ms,
		.fill	 = fill,
	};
	int i, ret;

	ret = thr_validate(&c);
	if (ret) {
		pr_err("invalid parameters: rate=%llu burst=%llu tick_ms=%u (burst must be >= rate*tick)\n",
		       rate, burst, tick_ms);
		return ret;
	}

	spin_lock_init(&thr.lock);
	mutex_init(&thr.cfg_mutex);
	for (i = 0; i < 2; i++) {
		init_waitqueue_head(&thr.b[i].wq);
		thr.b[i].tokens = c.burst;	/* start full */
	}
	timer_setup(&thr.timer, thr_timer_fn, 0);
	thr.cfg = c;
	thr.period = thr_period_jiffies(c.tick_ms);
	thr.last_ns = ktime_get_ns();

	ret = misc_register(&thr_misc);
	if (ret) {
		pr_err("misc_register failed: %d\n", ret);
		return ret;
	}
	pr_info("/dev/%s ready: rate=%llu B/s burst=%llu B tick=%u ms\n",
		THROTTLED_DEVICE_NAME, c.rate, c.burst, c.tick_ms);
	return 0;
}

static void __exit thr_exit(void)
{
	/* No file can be open here (fops.owner pins the module). */
	misc_deregister(&thr_misc);

	spin_lock_bh(&thr.lock);
	thr.stopping = true;
	spin_unlock_bh(&thr.lock);
	timer_delete_sync(&thr.timer);
	pr_info("unloaded\n");
}

module_init(thr_init);
module_exit(thr_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Rate-limited byte sink/source with token-bucket throttling");
MODULE_AUTHOR("ratelim-pipe");
