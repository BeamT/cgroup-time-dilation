// SPDX-License-Identifier: GPL-2.0-only
/*
 * Per-cgroup time dilation.
 *
 * Processes in a tagged cgroup see their clocks advance `factor` times slower
 * than real time, and their blocking waits last `factor` times longer, so a
 * whole container experiences time passing slower without knowing it. See
 * README.md for the control interface and docs/design.md for how it works.
 */
#include <linux/module.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/hrtimer.h>
#include <linux/kprobes.h>
#include <linux/sched.h>
#include <linux/mm.h>
#include <linux/mm_types.h>
#include <linux/cgroup.h>
#include <linux/compat.h>
#include <linux/hashtable.h>
#include <linux/spinlock.h>
#include <linux/rcupdate.h>
#include <linux/uaccess.h>
#include <linux/time64.h>
#include <linux/time_types.h>
#include <linux/timekeeping.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/math64.h>
#include <linux/overflow.h>
#include <linux/futex.h>
#include <linux/unistd.h>
#include <linux/net.h>
#include <linux/socket.h>
#include <linux/time_namespace.h>
#include <linux/nsproxy.h>
#include <linux/sched/signal.h>
#include <linux/workqueue.h>
#include <net/sock.h>
#include <vdso/datapage.h>
#include <asm/vdso/clocksource.h>
#include <asm/tsc.h>

#define DILATION_HASH_BITS 8

/* How far ahead a factor change is scheduled. Only has to outlast publishing the
 * new entry to every CPU. */
#define SWITCH_DELAY_NS (1 * NSEC_PER_MSEC)

/* A tagged cgroup's virtual clock is piecewise-linear. It passes through the
 * point (real_start_ns, virt_real_start_ns), advancing at 1/factor of real time
 * after it and at 1/prev_factor before it. MONOTONIC has its own such point.
 *
 * Changing the factor of a live cgroup picks a new point on the current line,
 * slightly in the FUTURE (see SWITCH_DELAY_NS). Until that moment the old and
 * the new entry describe the same line, so it does not matter which of them a
 * concurrent reader finds, and the clock bends without ever stepping. */
struct dilation_entry {
	u64 cgroup_id;
	u32 factor_permille;
	u32 prev_factor_permille; /* 1000, real time, for a first tag */
	/* Real (host) clock readings at the moment this factor takes effect. */
	u64 real_start_ns;
	u64 mono_start_ns;
	/* Virtual clock readings at that same moment. */
	u64 virt_real_start_ns;
	u64 virt_mono_start_ns;
	/* How each exec inside this cgroup was handled. The two paths cost
	 * wildly different amounts (see the vDSO section below), so which one a
	 * container got is reported in /proc/time_dilation. */
	atomic_t vdso_rate_execs;      /* got a scaled per-namespace vDSO clock */
	atomic_t vdso_suppressed_execs; /* fell back to trapping every clock read */
	struct hlist_node node;
	struct rcu_head rcu;
};

static DEFINE_HASHTABLE(dilation_table, DILATION_HASH_BITS);
static bool g_vdso_rate_ok;
static struct delayed_work vdso_refresh_work;
static DEFINE_SPINLOCK(dilation_write_lock);

static struct dilation_entry *lookup_dilation_locked(u64 cgroup_id)
{
	struct dilation_entry *e;

	hash_for_each_possible_rcu(dilation_table, e, node, cgroup_id) {
		if (e->cgroup_id == cgroup_id)
			return e;
	}
	return NULL;
}

static struct dilation_entry *current_dilation(void)
{
	struct cgroup *cgrp;
	u64 id;
	struct dilation_entry *e;

	if (!current->mm) /* kernel threads: never dilated */
		return NULL;

	cgrp = task_dfl_cgroup(current);
	if (!cgrp)
		return NULL;
	id = cgroup_id(cgrp);

	rcu_read_lock();
	e = lookup_dilation_locked(id);
	rcu_read_unlock();
	return e;
}

/* For hooks below the syscall layer, which 32-bit system calls reach too. The
 * clock hooks only cover the 64-bit ones, and a process whose waits are
 * dilated while its clock is not is worse off than one left alone. */
static struct dilation_entry *waiting_dilation(void)
{
	return in_ia32_syscall() ? NULL : current_dilation();
}

/* virtual (dilated) duration -> real duration. Scaling a requested wait is what
 * makes dilation real rather than cosmetic: the wall-clock block takes
 * factor-times longer. */
static u64 undilate_ns(u64 virtual_ns, u32 factor_permille)
{
	u64 scaled;

	/* "Sleep forever" is spelled as a huge timeout: keep it huge. */
	if (check_mul_overflow(virtual_ns, (u64)factor_permille, &scaled))
		return KTIME_MAX;
	return div_u64(scaled, 1000);
}

/* real clock reading -> virtual clock reading */
static u64 dilate_ns(struct dilation_entry *e, u64 now_ns, u64 real_start_ns, u64 virt_start_ns)
{
	if (now_ns < real_start_ns)
		return virt_start_ns -
		       div_u64((real_start_ns - now_ns) * 1000ULL, e->prev_factor_permille);
	return virt_start_ns + div_u64((now_ns - real_start_ns) * 1000ULL, e->factor_permille);
}

static u64 dilate_real_ns(struct dilation_entry *e, u64 now_ns)
{
	return dilate_ns(e, now_ns, e->real_start_ns, e->virt_real_start_ns);
}

static u64 dilate_mono_ns(struct dilation_entry *e, u64 now_ns)
{
	return dilate_ns(e, now_ns, e->mono_start_ns, e->virt_mono_start_ns);
}

/* Absolute virtual deadline -> absolute real deadline, the inverse of
 * dilate_ns(). A process computes such a deadline from a clock this module has
 * already dilated, so undoing it needs the same anchors, not a bare multiply. */
static u64 undilate_abs_ns(struct dilation_entry *e, u64 virt_deadline_ns, u64 real_start_ns,
			   u64 virt_start_ns)
{
	u64 before;

	if (virt_deadline_ns < virt_start_ns) {
		before = undilate_ns(virt_start_ns - virt_deadline_ns, e->prev_factor_permille);
		return before < real_start_ns ? real_start_ns - before : 0;
	}
	return min_t(u64, KTIME_MAX, real_start_ns +
		     undilate_ns(virt_deadline_ns - virt_start_ns, e->factor_permille));
}

/* The same for a deadline on any clock a dilated process can read. */
static u64 undilate_deadline(struct dilation_entry *e, clockid_t clk, u64 deadline_ns)
{
	u64 suspended;

	switch (clk) {
	case CLOCK_REALTIME:
		return undilate_abs_ns(e, deadline_ns, e->real_start_ns, e->virt_real_start_ns);
	case CLOCK_MONOTONIC:
		return undilate_abs_ns(e, deadline_ns, e->mono_start_ns, e->virt_mono_start_ns);
	case CLOCK_BOOTTIME:
		suspended = ktime_get_boottime_ns() - ktime_get_ns();
		if (deadline_ns <= suspended)
			return deadline_ns;
		return suspended + undilate_abs_ns(e, deadline_ns - suspended, e->mono_start_ns,
						   e->virt_mono_start_ns);
	default:
		return deadline_ns;
	}
}

/* ---- control plane: /proc/time_dilation ---- */

static int dilation_show(struct seq_file *m, void *v)
{
	struct dilation_entry *e;
	int bkt;

	seq_printf(m, "now_real_ns=%llu now_mono_ns=%llu\n",
		   (unsigned long long)ktime_get_real_ns(), (unsigned long long)ktime_get_ns());
	seq_printf(m, "vdso_rate_dilation=%s\n", g_vdso_rate_ok ? "active" : "unavailable");
	seq_puts(m, "cgroup_id factor_permille real_start_ns mono_start_ns virt_real_start_ns virt_mono_start_ns vdso_rate_execs vdso_suppressed_execs\n");
	rcu_read_lock();
	hash_for_each_rcu(dilation_table, bkt, e, node) {
		seq_printf(m, "%llu %u %llu %llu %llu %llu %d %d\n", e->cgroup_id, e->factor_permille,
			   (unsigned long long)e->real_start_ns, (unsigned long long)e->mono_start_ns,
			   (unsigned long long)e->virt_real_start_ns,
			   (unsigned long long)e->virt_mono_start_ns,
			   atomic_read(&e->vdso_rate_execs),
			   atomic_read(&e->vdso_suppressed_execs));
	}
	rcu_read_unlock();
	return 0;
}

static int dilation_open(struct inode *inode, struct file *file)
{
	return single_open(file, dilation_show, NULL);
}

static void free_entry_rcu(struct rcu_head *rcu)
{
	struct dilation_entry *e = container_of(rcu, struct dilation_entry, rcu);
	kfree(e);
}

static ssize_t dilation_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
	char kbuf[128];
	char cmd[16];
	u64 cgroup_id_val;
	u32 factor;
	struct dilation_entry *e, *old;
	int n;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = 0;

	n = sscanf(kbuf, "%15s %llu %u", cmd, &cgroup_id_val, &factor);
	if (n < 2)
		return -EINVAL;

	if (strcmp(cmd, "set") == 0) {
		if (n != 3 || factor == 0)
			return -EINVAL;

		e = kzalloc(sizeof(*e), GFP_KERNEL);
		if (!e)
			return -ENOMEM;
		e->cgroup_id = cgroup_id_val;
		e->factor_permille = factor;

		spin_lock(&dilation_write_lock);
		e->real_start_ns = ktime_get_real_ns() + SWITCH_DELAY_NS;
		e->mono_start_ns = ktime_get_ns() + SWITCH_DELAY_NS;
		old = lookup_dilation_locked(cgroup_id_val);
		if (old) {
			e->prev_factor_permille = old->factor_permille;
			e->virt_real_start_ns = dilate_real_ns(old, e->real_start_ns);
			e->virt_mono_start_ns = dilate_mono_ns(old, e->mono_start_ns);
			atomic_set(&e->vdso_rate_execs, atomic_read(&old->vdso_rate_execs));
			atomic_set(&e->vdso_suppressed_execs, atomic_read(&old->vdso_suppressed_execs));
			/* One atomic swap. Removing the old entry first would let
			 * a reader find none and see undilated time. */
			hlist_replace_rcu(&old->node, &e->node);
		} else {
			/* First tag: the virtual clock agrees with the real one
			 * and diverges from here. */
			e->prev_factor_permille = 1000;
			e->virt_real_start_ns = e->real_start_ns;
			e->virt_mono_start_ns = e->mono_start_ns;
			hash_add_rcu(dilation_table, &e->node, cgroup_id_val);
		}
		spin_unlock(&dilation_write_lock);

		/* Return once the new factor is in force everywhere, the pages of
		 * running processes included. */
		fsleep(SWITCH_DELAY_NS / NSEC_PER_USEC);
		if (g_vdso_rate_ok) {
			mod_delayed_work(system_wq, &vdso_refresh_work, 0);
			flush_delayed_work(&vdso_refresh_work);
		}

		if (old)
			call_rcu(&old->rcu, free_entry_rcu);

		pr_info("time_dilation: set cgroup_id=%llu factor_permille=%u\n", cgroup_id_val, factor);
	} else if (strcmp(cmd, "clear") == 0) {
		spin_lock(&dilation_write_lock);
		old = lookup_dilation_locked(cgroup_id_val);
		if (old)
			hash_del_rcu(&old->node);
		spin_unlock(&dilation_write_lock);
		if (old) {
			call_rcu(&old->rcu, free_entry_rcu);
			pr_info("time_dilation: cleared cgroup_id=%llu\n", cgroup_id_val);
		}
	} else {
		return -EINVAL;
	}

	return count;
}

static const struct proc_ops dilation_proc_ops = {
	.proc_open = dilation_open,
	.proc_read = seq_read,
	.proc_write = dilation_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

/* ---- clock_gettime (kretprobe: rewrite the timespec the syscall already wrote) ---- */

struct clock_gettime_data {
	void __user *tp;
	int which_clock;
};

static int clock_gettime_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct pt_regs *real_regs = (struct pt_regs *)regs->di;
	struct clock_gettime_data *data = (struct clock_gettime_data *)ri->data;

	data->which_clock = (int)real_regs->di;
	data->tp = (void __user *)real_regs->si;
	return 0;
}

static int clock_gettime_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct clock_gettime_data *data = (struct clock_gettime_data *)ri->data;
	struct dilation_entry *e;
	struct timespec64 ts;
	u64 now, dilated;

	if (data->which_clock != CLOCK_REALTIME && data->which_clock != CLOCK_MONOTONIC
	    && data->which_clock != CLOCK_BOOTTIME)
		return 0;

	e = current_dilation();
	if (!e)
		return 0;

	if (copy_from_user(&ts, data->tp, sizeof(ts)))
		return 0;

	now = timespec64_to_ns(&ts);
	if (data->which_clock == CLOCK_REALTIME) {
		dilated = dilate_real_ns(e, now);
	} else if (data->which_clock == CLOCK_MONOTONIC) {
		dilated = dilate_mono_ns(e, now);
	} else {
		/* CLOCK_BOOTTIME has no anchor pair of its own: it is dilated
		 * CLOCK_MONOTONIC plus the time spent suspended, the same
		 * formula the vDSO page uses. Leaving it out matters in
		 * practice: a broker that measures client silence with
		 * CLOCK_BOOTTIME (mosquitto does) would disconnect dilated
		 * clients after 1.5x their keepalive in REAL seconds. */
		u64 now_mono = ktime_get_ns();
		u64 now_boot = ktime_get_boottime_ns();
		u64 boot_minus_mono = now_boot - now_mono;

		dilated = dilate_mono_ns(e, now - boot_minus_mono) + boot_minus_mono;
	}

	ts = ns_to_timespec64(dilated);
	if (copy_to_user(data->tp, &ts, sizeof(ts)))
		return 0;
	return 0;
}

static struct kretprobe clock_gettime_rp = {
	.handler = clock_gettime_ret,
	.entry_handler = clock_gettime_entry,
	.data_size = sizeof(struct clock_gettime_data),
	.maxactive = 64,
};

/* ---- gettimeofday ---- */

struct gettimeofday_data {
	void __user *tv;
};

static int gettimeofday_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct pt_regs *real_regs = (struct pt_regs *)regs->di;
	struct gettimeofday_data *data = (struct gettimeofday_data *)ri->data;

	data->tv = (void __user *)real_regs->di;
	return 0;
}

static int gettimeofday_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct gettimeofday_data *data = (struct gettimeofday_data *)ri->data;
	struct dilation_entry *e;
	struct __kernel_old_timeval tv;
	u64 now, dilated;
	struct timespec64 ts;

	if (!data->tv)
		return 0;

	e = current_dilation();
	if (!e)
		return 0;

	if (copy_from_user(&tv, data->tv, sizeof(tv)))
		return 0;

	now = (u64)tv.tv_sec * NSEC_PER_SEC + (u64)tv.tv_usec * NSEC_PER_USEC;
	dilated = dilate_real_ns(e, now);
	ts = ns_to_timespec64(dilated);
	tv.tv_sec = ts.tv_sec;
	tv.tv_usec = ts.tv_nsec / NSEC_PER_USEC;

	if (copy_to_user(data->tv, &tv, sizeof(tv)))
		return 0;
	return 0;
}

static struct kretprobe gettimeofday_rp = {
	.handler = gettimeofday_ret,
	.entry_handler = gettimeofday_entry,
	.data_size = sizeof(struct gettimeofday_data),
	.maxactive = 64,
};

/* ---- setsockopt: SO_RCVTIMEO/SO_SNDTIMEO -- a per-socket deadline the
 * kernel enforces internally, in the blocking waits underneath connect(),
 * recv(), send(), ... . Those waits never take the timeout as a syscall
 * argument, so there is no single blocking syscall to hook. Scaling the value
 * the socket has just stored has the same effect: every later wait on the
 * socket uses it.
 *
 * The caller's timeval is never written to. Code commonly passes one timeval
 * for both options, and converting it in place would convert it twice. */

struct setsockopt_data {
	int fd;
	int optname; /* 0: not a timeout, nothing to do on return */
};

static int setsockopt_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct pt_regs *real_regs = (struct pt_regs *)regs->di;
	struct setsockopt_data *data = (struct setsockopt_data *)ri->data;

	/* setsockopt(fd=di, level=si, optname=dx, optval=r10, optlen=r8) */
	data->fd = (int)real_regs->di;
	data->optname = 0;
	/* optname's numbering is only unique within a level. */
	if ((int)real_regs->si != SOL_SOCKET)
		return 0;
	switch ((int)real_regs->dx) {
	case SO_RCVTIMEO_OLD:
	case SO_SNDTIMEO_OLD:
	case SO_RCVTIMEO_NEW:
	case SO_SNDTIMEO_NEW:
		data->optname = (int)real_regs->dx;
	}
	return 0;
}

static int setsockopt_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct setsockopt_data *data = (struct setsockopt_data *)ri->data;
	struct dilation_entry *e;
	struct socket *sock;
	long *timeo, jiffies_real;
	int err;

	if (!data->optname || regs_return_value(regs))
		return 0;
	e = current_dilation();
	if (!e)
		return 0;
	sock = sockfd_lookup(data->fd, &err);
	if (!sock)
		return 0;

	if (data->optname == SO_RCVTIMEO_OLD || data->optname == SO_RCVTIMEO_NEW)
		timeo = &sock->sk->sk_rcvtimeo;
	else
		timeo = &sock->sk->sk_sndtimeo;
	jiffies_real = READ_ONCE(*timeo);
	/* 0 only polls and MAX_SCHEDULE_TIMEOUT never expires. */
	if (jiffies_real > 0 && jiffies_real != MAX_SCHEDULE_TIMEOUT)
		WRITE_ONCE(*timeo, min_t(u64, MAX_SCHEDULE_TIMEOUT,
					 undilate_ns(jiffies_real, e->factor_permille)));
	sockfd_put(sock);
	return 0;
}

static struct kretprobe setsockopt_rp = {
	.kp.symbol_name = "__x64_sys_setsockopt",
	.handler = setsockopt_ret,
	.entry_handler = setsockopt_entry,
	.data_size = sizeof(struct setsockopt_data),
	.maxactive = 64,
};

/* ---- vDSO rate dilation --------------------------------------------------
 *
 * Forcing a tagged process off the vDSO (see vdso_ret_handler() below) makes
 * every clock read a syscall plus a kretprobe round trip. For a process that
 * reads the clock in a tight loop, as an RTOS running on a Linux port does,
 * that is ruinous: one such container, reading the clock about 258,000 times a
 * second, went from 0.001 CPU cores to 1.241 and could no longer keep its own
 * tick schedule.
 *
 * The fix is to dilate time INSIDE the vDSO instead of forcing callers out of
 * it, so a clock read stays a handful of nanoseconds in userspace.
 *
 * How it works. A process in a non-root time namespace gets a private "vvar"
 * page mapped in place of the system-wide one; the kernel normally fills that
 * page with clock_mode = VDSO_CLOCKMODE_TIMENS plus per-clock OFFSETS, which
 * pushes the vDSO onto a slow path that reads host time and adds an offset.
 * Offsets alone cannot express a RATE change -- approximating one by stepping
 * the offset periodically would make the clock non-monotonic between steps, by
 * (1 - 1/factor) of every step interval.
 *
 * Instead this fills that same private page with a COMPLETE, ordinary clock
 * whose `mult` is scaled down by the dilation factor. struct vdso_clock's
 * basetime[] and offset[] are a union, so the page can hold either form. The
 * vDSO's normal fast path then computes
 *
 *     ns = (basetime.nsec + (tsc - cycle_last) * mult) >> shift
 *
 * entirely in userspace, at the scaled rate, with no syscall and no probe.
 * Re-anchoring basetime/cycle_last periodically keeps this exactly consistent
 * with dilate_ns() -- which is what the syscall path and every blocking-wait
 * hook use -- so a process reading the clock through the vDSO and a process
 * reading it through the syscall see the same dilated time.
 *
 * Blast radius is limited to processes in tagged time namespaces: nothing here
 * ever writes the system-wide vdso_k_time_data.
 */

static struct vdso_time_data **g_vdso_k_time_data;

static DEFINE_RAW_SPINLOCK(vdso_page_lock);
/* Re-anchoring cadence. Correctness does not depend on it being short: both
 * the vDSO page and dilate_ns() advance at the same scaled rate between
 * refreshes, so this only has to track the kernel's own NTP adjustments to
 * `mult` and keep the cycle delta well inside max_cycles. */
#define VDSO_REFRESH_MS 100

static void set_hres_base(struct vdso_clock *ovc, int clk, u64 ns)
{
	u32 rem;
	u64 sec = div_u64_rem(ns, NSEC_PER_SEC, &rem);

	ovc->basetime[clk].sec = sec;
	/* For high-resolution clocks the vDSO keeps nsec pre-shifted and does a
	 * single >> shift at the end (see struct vdso_timestamp's comment). */
	ovc->basetime[clk].nsec = (u64)rem << ovc->shift;
}

static void set_coarse_base(struct vdso_clock *ovc, int clk, u64 ns)
{
	u32 rem;
	u64 sec = div_u64_rem(ns, NSEC_PER_SEC, &rem);

	/* Coarse clocks are read straight out of basetime with no cycle maths
	 * and no shift. */
	ovc->basetime[clk].sec = sec;
	ovc->basetime[clk].nsec = rem;
}

/* Opens a page's clock for writing, under the same even/odd sequence protocol
 * the vDSO reader retries on.
 *
 * Force an ODD sequence rather than assuming the current value is even and
 * incrementing. The kernel initialises a time-namespace page with seq = 1 (odd)
 * on purpose: timens pages take the vDSO's slow path, which never consults the
 * sequence, so the parity invariant every other vdso_clock obeys does not hold
 * here. Incrementing twice from an odd start leaves it odd, and readers, which
 * spin while it is odd, would block for good. */
static void begin_scaled_clock(struct vdso_clock *ovc)
{
	WRITE_ONCE(ovc->seq, ovc->seq | 1);
	/* The counter is read after this. A reader that still gets away with the
	 * old values has then read the counter earlier, and so an earlier time. */
	smp_mb();
}

static void write_scaled_clock(struct vdso_clock *ovc, const struct vdso_clock *rvc,
			       u32 factor_permille, u64 cycles)
{
	u32 mult = (u32)div_u64((u64)rvc->mult * 1000ULL, factor_permille);

	if (!mult)
		mult = 1;

	ovc->clock_mode = rvc->clock_mode;
	ovc->mask = rvc->mask;
	ovc->shift = rvc->shift;
	ovc->mult = mult;
	ovc->cycle_last = cycles;
#ifdef CONFIG_GENERIC_VDSO_OVERFLOW_PROTECT
	/* Our mult is strictly smaller than the root's, so the root's own
	 * overflow bound is conservative for us. */
	ovc->max_cycles = rvc->max_cycles;
#endif
}

static void finish_scaled_clock(struct vdso_clock *ovc)
{
	smp_wmb();
	WRITE_ONCE(ovc->seq, ovc->seq + 1); /* now even: readable */
}

/* What a page this module filled earlier reads at `cycles`, computed the way the
 * vDSO does. 0 for a page still in the state the kernel created it in. */
static u64 read_scaled_mono(const struct vdso_clock *vc, u64 cycles)
{
	const struct vdso_timestamp *base = &vc->basetime[CLOCK_MONOTONIC];
	u64 delta = cycles - vc->cycle_last;

	if (vc->clock_mode != VDSO_CLOCKMODE_TSC || cycles < vc->cycle_last ||
	    delta > div_u64(U64_MAX - base->nsec, vc->mult))
		return 0;
	return base->sec * NSEC_PER_SEC + ((base->nsec + delta * vc->mult) >> vc->shift);
}

/* Fills `tns`'s private vvar page with a rate-scaled copy of the system clock,
 * anchored so that it reads exactly dilate_ns() at this instant. */
static void refresh_timens_vdso(struct time_namespace *tns, struct dilation_entry *e)
{
	struct vdso_time_data *root, *ours;
	struct vdso_clock *rvc, *ovc, *raw, *oraw;
	u64 cycles, now_mono, now_real, now_boot, now_tai, now_raw;
	u64 virt_mono, virt_real, page_mono;
	unsigned long flags;

	/* vvar_page is NULL for the root time namespace, so this one test covers
	 * both "no namespace of its own" and "nothing private to write into",
	 * without needing init_time_ns (which is not exported to modules). */
	if (!g_vdso_rate_ok || !tns || !tns->vvar_page)
		return;

	root = *g_vdso_k_time_data;
	if (!root)
		return;

	rvc = &root->clock_data[CS_HRES_COARSE];
	/* Only the TSC fast path is understood here. Anything else (a machine
	 * on HPET/ACPI PM, or a clocksource the vDSO cannot use at all) leaves
	 * g_vdso_rate_ok false and falls back to vDSO suppression. */
	if (rvc->clock_mode != VDSO_CLOCKMODE_TSC)
		return;

	ours = page_address(tns->vvar_page);
	if (!ours)
		return;

	/* Two writers can meet here: the refresh worker and an exec. */
	raw_spin_lock_irqsave(&vdso_page_lock, flags);

	ovc = &ours->clock_data[CS_HRES_COARSE];
	raw = &root->clock_data[CS_RAW];
	oraw = &ours->clock_data[CS_RAW];
	begin_scaled_clock(ovc);
	if (raw->clock_mode == VDSO_CLOCKMODE_TSC)
		begin_scaled_clock(oraw);

	/* One counter read, one set of clock reads, used for every base below,
	 * so all of them are anchored to the same instant. */
	cycles = rdtsc_ordered();
	now_mono = ktime_get_ns();
	now_real = ktime_get_real_ns();
	now_boot = ktime_get_boottime_ns();
	now_tai = ktime_get_clocktai_ns();
	now_raw = ktime_get_raw_ns();

	virt_mono = dilate_mono_ns(e, now_mono);
	virt_real = dilate_real_ns(e, now_real);

	/* The page keeps ticking at its old rate until it is rewritten here, so
	 * after a factor was raised it reads slightly ahead. Carry on from what
	 * it says rather than step a clock back under a running process. */
	page_mono = read_scaled_mono(ovc, cycles);
	if (page_mono > virt_mono) {
		virt_real += page_mono - virt_mono;
		virt_mono = page_mono;
	}

	write_scaled_clock(ovc, rvc, e->factor_permille, cycles);
	set_hres_base(ovc, CLOCK_REALTIME, virt_real);
	set_hres_base(ovc, CLOCK_MONOTONIC, virt_mono);
	/* boottime-minus-monotonic is suspend time and tai-minus-realtime is the
	 * leap-second offset. Neither is elapsed time the process is living
	 * through, so both are carried across unscaled. */
	set_hres_base(ovc, CLOCK_BOOTTIME, virt_mono + (now_boot - now_mono));
	set_hres_base(ovc, CLOCK_TAI, virt_real + (now_tai - now_real));
	set_coarse_base(ovc, CLOCK_REALTIME_COARSE, virt_real);
	set_coarse_base(ovc, CLOCK_MONOTONIC_COARSE, virt_mono);
	finish_scaled_clock(ovc);

	if (raw->clock_mode == VDSO_CLOCKMODE_TSC) {
		write_scaled_clock(oraw, raw, e->factor_permille, cycles);
		/* CLOCK_MONOTONIC_RAW has no anchor of its own; keeping it a fixed
		 * distance from dilated CLOCK_MONOTONIC keeps it monotonic and
		 * scaled, which is all any caller can rely on. */
		set_hres_base(oraw, CLOCK_MONOTONIC_RAW, virt_mono + (now_raw - now_mono));
		finish_scaled_clock(oraw);
	}

	ours->tz_minuteswest = root->tz_minuteswest;
	ours->tz_dsttime = root->tz_dsttime;
	ours->hrtimer_res = root->hrtimer_res;
	raw_spin_unlock_irqrestore(&vdso_page_lock, flags);
}

/* Walks live tasks once per tick and refreshes the namespace page of every
 * tagged cgroup that has one.
 *
 * Deliberately derives the namespace from a task that is alive RIGHT NOW under
 * RCU rather than caching a struct time_namespace pointer at tag time: caching
 * one would require holding a reference, and the reference-drop path
 * (free_time_ns) is not exported to modules, so the cached pointer could
 * outlive the namespace. A process-list walk every VDSO_REFRESH_MS is a few
 * thousand iterations a second and costs nothing measurable next to what it
 * removes. */
static void vdso_refresh_fn(struct work_struct *work)
{
	struct task_struct *p;
	struct dilation_entry *e;
	int bkt;
	bool any;

	rcu_read_lock();
	any = false;
	hash_for_each_rcu(dilation_table, bkt, e, node) {
		any = true;
		break;
	}
	if (any) {
		for_each_process(p) {
			struct nsproxy *ns;
			struct cgroup *cgrp;
			u64 id;

			if (!p->mm)
				continue;
			cgrp = task_dfl_cgroup(p);
			if (!cgrp)
				continue;
			id = cgroup_id(cgrp);
			e = lookup_dilation_locked(id);
			if (!e)
				continue;
			ns = rcu_dereference(p->nsproxy);
			if (!ns || !ns->time_ns || !ns->time_ns->vvar_page)
				continue;
			refresh_timens_vdso(ns->time_ns, e);
		}
	}
	rcu_read_unlock();

	schedule_delayed_work(&vdso_refresh_work, msecs_to_jiffies(VDSO_REFRESH_MS));
}

/* True when this process can get dilated time through its own vDSO, so it does
 * NOT need to be pushed onto the syscall path. */
static bool vdso_rate_dilate_current(struct dilation_entry *e)
{
	struct nsproxy *ns;
	struct time_namespace *tns;

	if (!g_vdso_rate_ok)
		return false;
	rcu_read_lock();
	ns = rcu_dereference(current->nsproxy);
	tns = ns ? ns->time_ns : NULL;
	if (!tns || !tns->vvar_page) {
		rcu_read_unlock();
		return false;
	}
	/* Fill the page before this exec returns to userspace, so the process
	 * never observes a window of undilated time. */
	refresh_timens_vdso(tns, e);
	rcu_read_unlock();
	return true;
}

/* ---- vDSO suppression at exec time ---- */

static int vdso_ret_handler(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct dilation_entry *e;

	if (!current->mm)
		return 0;
	e = current_dilation();
	if (!e)
		return 0;
	/* Preferred path: leave the vDSO mapped and make it TELL dilated time
	 * (see the vDSO rate dilation section above). Clock reads stay in
	 * userspace and cost what they always did. */
	if (vdso_rate_dilate_current(e)) {
		atomic_inc(&e->vdso_rate_execs);
		return 0;
	}
	atomic_inc(&e->vdso_suppressed_execs);
	/* Fallback for a process with no private time namespace, or a host whose
	 * clocksource the vDSO cannot use: force it onto the syscall path so the
	 * clock_gettime/gettimeofday hooks can see it. Correct, but expensive --
	 * see the measurements at the top of this file's vDSO section. */
	current->mm->context.vdso = NULL;
	return 0;
}

static struct kretprobe vdso_rp = {
	.handler = vdso_ret_handler,
	.maxactive = 32,
};

static struct kretprobe *kretprobes_arr[] = { &clock_gettime_rp, &gettimeofday_rp, &vdso_rp, &setsockopt_rp };

/* The poll family counts milliseconds in an int, and a negative one would mean
 * "block forever". */
static int undilate_ms(s64 timeout_ms, u32 factor_permille)
{
	return min_t(u64, INT_MAX, div_u64((u64)timeout_ms * factor_permille, 1000));
}

/* ---- poll: timeout is a plain int (ms) passed by value -- no user memory involved ---- */

static int poll_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct pt_regs *real_regs = (struct pt_regs *)regs->di;
	struct dilation_entry *e;
	s64 timeout_ms;

	e = current_dilation();
	if (!e)
		return 0;

	timeout_ms = (s32)real_regs->dx; /* poll(fds=di, nfds=si, timeout=dx) */
	if (timeout_ms <= 0) /* 0 = return immediately, -1 = block forever: nothing to scale */
		return 0;

	real_regs->dx = undilate_ms(timeout_ms, e->factor_permille);
	return 0;
}

static struct kprobe poll_kp = {
	.symbol_name = "__x64_sys_poll",
	.pre_handler = poll_pre,
};

/* ---- epoll_wait / epoll_pwait: timeout (ms) is the 4th syscall arg, in r10 ---- */

static int epoll_wait_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct pt_regs *real_regs = (struct pt_regs *)regs->di;
	struct dilation_entry *e;
	s64 timeout_ms;

	e = current_dilation();
	if (!e)
		return 0;

	timeout_ms = (s32)real_regs->r10; /* epoll_wait(epfd=di, events=si, maxevents=dx, timeout=r10) */
	if (timeout_ms <= 0)
		return 0;

	real_regs->r10 = undilate_ms(timeout_ms, e->factor_permille);
	return 0;
}

static struct kprobe epoll_wait_kp = {
	.symbol_name = "__x64_sys_epoll_wait",
	.pre_handler = epoll_wait_pre,
};

static struct kprobe epoll_pwait_kp = {
	.symbol_name = "__x64_sys_epoll_pwait",
	.pre_handler = epoll_wait_pre,
};

/* ---- nanosleep and clock_nanosleep: both end up in hrtimer_nanosleep(), with
 * the timeout already copied out of user memory into a register. Hooking there
 * instead of at the syscalls leaves the caller's timespec alone: a loop that
 * reuses one would otherwise have it scaled again on every pass, and a
 * constant one in read-only memory could not be scaled at all. */

static int hrtimer_nanosleep_pre(struct kprobe *p, struct pt_regs *regs)
{
	/* hrtimer_nanosleep(rqtp=di, mode=si, clockid=dx) */
	struct dilation_entry *e = waiting_dilation();
	s64 rqtp = (s64)regs->di;

	if (!e || rqtp <= 0)
		return 0;
	if ((int)regs->si & HRTIMER_MODE_REL)
		regs->di = undilate_ns(rqtp, e->factor_permille);
	else
		regs->di = undilate_deadline(e, (clockid_t)regs->dx, rqtp);
	return 0;
}

static struct kprobe hrtimer_nanosleep_kp = {
	.symbol_name = "hrtimer_nanosleep",
	.pre_handler = hrtimer_nanosleep_pre,
};

/* ---- futex: the mechanism behind pthread_cond_timedwait(), sem_timedwait()
 * and most language runtimes' timed waits.
 *
 * Every timed futex operation, from both the classic futex(2) that glibc uses
 * and the newer futex2 calls, arms its timer through futex_setup_timer(). By
 * then the timeout is an absolute deadline in the kernel's own memory, so it
 * can be converted without writing to the caller's timespec. That matters here
 * more than anywhere else: waiting again on the same deadline after a wakeup
 * is how condition variables are meant to be used, and a deadline that was
 * converted in place would be converted again on every pass. */

static int futex_setup_timer_pre(struct kprobe *p, struct pt_regs *regs)
{
	/* futex_setup_timer(ktime_t *time=di, ...); NULL means wait forever */
	struct dilation_entry *e = waiting_dilation();
	ktime_t *time = (ktime_t *)regs->di;
	const struct pt_regs *sys = task_pt_regs(current);
	clockid_t clk;
	u64 now;
	int cmd;

	if (!e || !time)
		return 0;

	switch (sys->orig_ax) {
	case __NR_futex: /* (uaddr=di, op=si, val=dx, timeout=r10, ...) */
		cmd = (int)sys->si & FUTEX_CMD_MASK;
		if (cmd == FUTEX_WAIT) {
			/* The one relative timeout. The kernel has already added
			 * it to the current time, so only the rest is scaled. */
			now = ktime_get_ns();
			if (*time > now)
				*time = min_t(u64, KTIME_MAX, now +
					      undilate_ns(*time - now, e->factor_permille));
			return 0;
		}
		clk = cmd == FUTEX_LOCK_PI || ((int)sys->si & FUTEX_CLOCK_REALTIME) ?
			      CLOCK_REALTIME : CLOCK_MONOTONIC;
		break;
	case __NR_futex_waitv: /* (waiters=di, nr=si, flags=dx, timeout=r10, clockid=r8) */
		clk = (clockid_t)sys->r8;
		break;
	case __NR_futex_wait: /* (uaddr=di, val=si, mask=dx, flags=r10, timeout=r8, clockid=r9) */
		clk = (clockid_t)sys->r9;
		break;
	default:
		/* restart_syscall(2): this deadline was converted before the
		 * wait was interrupted. */
		return 0;
	}
	*time = undilate_deadline(e, clk, *time);
	return 0;
}

static struct kprobe futex_setup_timer_kp = {
	.symbol_name = "futex_setup_timer",
	.pre_handler = futex_setup_timer_pre,
};

/* ---- pselect6 and ppoll: a relative struct timespec in user memory. glibc's
 * select() is implemented on top of pselect6 on x86_64, so this covers it too.
 *
 * Unlike the waits above, these are converted in the caller's memory. That is
 * safe here because the kernel itself overwrites this timespec with the time
 * remaining, so callers (glibc included) already pass a copy. */

static void undilate_user_timespec(void __user *tsp)
{
	struct dilation_entry *e = current_dilation();
	struct __kernel_timespec ts;
	u64 real_ns;

	if (!e || !tsp || copy_from_user(&ts, tsp, sizeof(ts)))
		return;
	if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= NSEC_PER_SEC)
		return; /* the kernel rejects it */

	real_ns = undilate_ns(timespec64_to_ns(&(struct timespec64){ ts.tv_sec, ts.tv_nsec }),
			      e->factor_permille);
	ts.tv_sec = real_ns / NSEC_PER_SEC;
	ts.tv_nsec = real_ns % NSEC_PER_SEC;
	if (copy_to_user(tsp, &ts, sizeof(ts)))
		return;
}

static int pselect6_pre(struct kprobe *p, struct pt_regs *regs)
{
	/* pselect6(nfds=di, readfds=si, writefds=dx, exceptfds=r10, timeout=r8, sigmask=r9) */
	undilate_user_timespec((void __user *)((struct pt_regs *)regs->di)->r8);
	return 0;
}

static struct kprobe pselect6_kp = {
	.symbol_name = "__x64_sys_pselect6",
	.pre_handler = pselect6_pre,
};

static int ppoll_pre(struct kprobe *p, struct pt_regs *regs)
{
	/* ppoll(ufds=di, nfds=si, timeout=dx, sigmask=r10, sigsetsize=r8) */
	undilate_user_timespec((void __user *)((struct pt_regs *)regs->di)->dx);
	return 0;
}

static struct kprobe ppoll_kp = {
	.symbol_name = "__x64_sys_ppoll",
	.pre_handler = ppoll_pre,
};

static struct kprobe *kprobes_arr[] = {
	&poll_kp, &epoll_wait_kp, &epoll_pwait_kp, &hrtimer_nanosleep_kp,
	&futex_setup_timer_kp, &pselect6_kp, &ppoll_kp,
};

/* ---- module init/exit ---- */

/* kallsyms_lookup_name() stopped being exported in 5.7; a kprobe on it yields
 * its address, which is the standard way for an out-of-tree module to reach
 * unexported symbols. Used for exactly one symbol: the system-wide
 * vdso_k_time_data pointer, which is only ever READ here (the scaled clock is
 * written into per-namespace pages, never into the shared one). */
static unsigned long (*g_kallsyms_lookup_name)(const char *name);

static int resolve_kallsyms(void)
{
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };
	int ret = register_kprobe(&kp);

	if (ret < 0)
		return ret;
	g_kallsyms_lookup_name = (void *)kp.addr;
	unregister_kprobe(&kp);
	return 0;
}

static void init_vdso_rate_dilation(void)
{
	struct vdso_time_data *root;

	if (resolve_kallsyms() < 0 || !g_kallsyms_lookup_name) {
		pr_warn("time_dilation: kallsyms unavailable -- falling back to vDSO suppression\n");
		return;
	}
	g_vdso_k_time_data = (struct vdso_time_data **)g_kallsyms_lookup_name("vdso_k_time_data");
	if (!g_vdso_k_time_data || !*g_vdso_k_time_data) {
		pr_warn("time_dilation: vdso_k_time_data not found -- falling back to vDSO suppression\n");
		return;
	}
	root = *g_vdso_k_time_data;
	if (root->clock_data[CS_HRES_COARSE].clock_mode != VDSO_CLOCKMODE_TSC) {
		pr_warn("time_dilation: vDSO clocksource is not TSC (mode=%d) -- falling back to vDSO suppression\n",
			root->clock_data[CS_HRES_COARSE].clock_mode);
		return;
	}
	INIT_DELAYED_WORK(&vdso_refresh_work, vdso_refresh_fn);
	g_vdso_rate_ok = true;
	schedule_delayed_work(&vdso_refresh_work, msecs_to_jiffies(VDSO_REFRESH_MS));
	pr_info("time_dilation: vDSO rate dilation active (per-time-namespace scaled clock)\n");
}

static int __init time_dilation_init(void)
{
	int ret;

	clock_gettime_rp.kp.symbol_name = "__x64_sys_clock_gettime";
	gettimeofday_rp.kp.symbol_name = "__x64_sys_gettimeofday";
	vdso_rp.kp.symbol_name = "arch_setup_additional_pages";

	ret = register_kretprobes(kretprobes_arr, ARRAY_SIZE(kretprobes_arr));
	if (ret < 0) {
		pr_err("time_dilation: register_kretprobes failed: %d\n", ret);
		return ret;
	}

	ret = register_kprobes(kprobes_arr, ARRAY_SIZE(kprobes_arr));
	if (ret < 0) {
		pr_err("time_dilation: register_kprobes failed: %d\n", ret);
		unregister_kretprobes(kretprobes_arr, ARRAY_SIZE(kretprobes_arr));
		return ret;
	}

	if (!proc_create("time_dilation", 0600, NULL, &dilation_proc_ops)) {
		unregister_kprobes(kprobes_arr, ARRAY_SIZE(kprobes_arr));
		unregister_kretprobes(kretprobes_arr, ARRAY_SIZE(kretprobes_arr));
		pr_err("time_dilation: proc_create failed\n");
		return -ENOMEM;
	}

	init_vdso_rate_dilation();

	pr_info("time_dilation: loaded (clock_gettime/gettimeofday/vdso + poll/epoll_wait/nanosleep/clock_nanosleep/futex/pselect6/setsockopt)\n");
	return 0;
}

static void __exit time_dilation_exit(void)
{
	struct dilation_entry *e;
	struct hlist_node *tmp;
	int bkt;

	remove_proc_entry("time_dilation", NULL); /* no more writers */
	if (g_vdso_rate_ok)
		cancel_delayed_work_sync(&vdso_refresh_work);
	unregister_kprobes(kprobes_arr, ARRAY_SIZE(kprobes_arr));
	unregister_kretprobes(kretprobes_arr, ARRAY_SIZE(kretprobes_arr));

	spin_lock(&dilation_write_lock);
	hash_for_each_safe(dilation_table, bkt, tmp, e, node) {
		hash_del_rcu(&e->node);
		call_rcu(&e->rcu, free_entry_rcu);
	}
	spin_unlock(&dilation_write_lock);

	rcu_barrier();
	pr_info("time_dilation: unloaded\n");
}

module_init(time_dilation_init);
module_exit(time_dilation_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Per-cgroup time dilation: clock reads + vdso suppression + blocking-wait scaling (poll/epoll_wait/nanosleep/clock_nanosleep/futex/pselect6/setsockopt)");
