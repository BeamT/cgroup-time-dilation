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
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/sched.h>
#include <linux/mm.h>
#include <linux/mm_types.h>
#include <linux/cgroup.h>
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
#include <linux/futex.h>
#include <linux/socket.h>
#include <linux/time_namespace.h>
#include <linux/nsproxy.h>
#include <linux/sched/signal.h>
#include <linux/workqueue.h>
#include <vdso/datapage.h>
#include <asm/vdso/clocksource.h>
#include <asm/tsc.h>

#define DILATION_HASH_BITS 8

/* A tagged cgroup's virtual clock is piecewise-linear: it advances at
 * 1/factor of real time from (real_start_ns -> virt_real_start_ns) onward.
 * Keeping the VIRTUAL anchor separately from the REAL one is what makes a
 * re-tag (changing a live cgroup's factor) continuous. With a single anchor,
 * `set` on an already-tagged cgroup would reset both to "now" and the
 * process's clock would JUMP FORWARD by the entire dilation accumulated so
 * far: for a 4x factor 100 real seconds in, a 75-second instantaneous jump on
 * a clock the process has every right to treat as monotonic. */
struct dilation_entry {
	u64 cgroup_id;
	u32 factor_permille;
	/* Real (host) clock readings at the moment this factor took effect. */
	u64 real_start_ns;
	u64 mono_start_ns;
	/* Virtual clock readings at that same moment -- equal to the real
	 * anchors for a cgroup being tagged for the first time, and equal to
	 * the previous entry's dilated value at the changeover for a re-tag. */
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

/* real (undilated) clock reading -> virtual (dilated) clock reading.
 * Anchored on the (real_start, virt_start) pair rather than on real_start
 * alone, so a factor change mid-run continues from wherever the virtual
 * clock had already reached instead of snapping back to real time. */
static u64 dilate_ns(u64 now_ns, u64 real_start_ns, u64 virt_start_ns, u32 factor_permille)
{
	u64 elapsed, elapsed_dilated;

	if (now_ns <= real_start_ns)
		return virt_start_ns;
	elapsed = now_ns - real_start_ns;
	elapsed_dilated = div_u64(elapsed * 1000ULL, factor_permille);
	return virt_start_ns + elapsed_dilated;
}

/* virtual (dilated) duration -> real (undilated) duration: multiply by factor.
 * Used for scaling a requested sleep/wait duration so the real wall-clock
 * block actually takes factor-times longer -- the inverse operation of
 * dilate_ns(), and the piece that makes dilation real rather than cosmetic. */
static u64 undilate_ns(u64 virtual_ns, u32 factor_permille)
{
	return div_u64(virtual_ns * (u64)factor_permille, 1000);
}

/* Absolute virtual deadline -> absolute real deadline, the exact inverse of
 * dilate_ns() above. Used by every hooked wait that carries a TIMER_ABSTIME/
 * FUTEX absolute timeout: those deadlines were computed by the process from
 * a clock read this module already dilated, so undoing the transform needs
 * the same anchor pair, not a bare multiply. */
static u64 undilate_abs_ns(u64 virt_deadline_ns, u64 real_start_ns, u64 virt_start_ns,
			   u32 factor_permille)
{
	if (virt_deadline_ns <= virt_start_ns)
		return real_start_ns;
	return real_start_ns + undilate_ns(virt_deadline_ns - virt_start_ns, factor_permille);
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
		e->real_start_ns = ktime_get_real_ns();
		e->mono_start_ns = ktime_get_ns();

		spin_lock(&dilation_write_lock);
		old = lookup_dilation_locked(cgroup_id_val);
		if (old) {
			/* Re-tag of a live cgroup: continue its virtual clock
			 * from where the previous factor had already taken it,
			 * rather than resetting it to real time. Computed
			 * inside the lock, off the same ktime readings taken
			 * just above, so the changeover is a slope change with
			 * no step in value. */
			e->virt_real_start_ns = dilate_ns(e->real_start_ns, old->real_start_ns,
							  old->virt_real_start_ns,
							  old->factor_permille);
			e->virt_mono_start_ns = dilate_ns(e->mono_start_ns, old->mono_start_ns,
							  old->virt_mono_start_ns,
							  old->factor_permille);
			atomic_set(&e->vdso_rate_execs, atomic_read(&old->vdso_rate_execs));
			atomic_set(&e->vdso_suppressed_execs, atomic_read(&old->vdso_suppressed_execs));
			hash_del_rcu(&old->node);
		} else {
			/* First tag: the virtual clock starts out agreeing with
			 * the real one and diverges from here. */
			e->virt_real_start_ns = e->real_start_ns;
			e->virt_mono_start_ns = e->mono_start_ns;
		}
		hash_add_rcu(dilation_table, &e->node, cgroup_id_val);
		spin_unlock(&dilation_write_lock);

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
		dilated = dilate_ns(now, e->real_start_ns, e->virt_real_start_ns, e->factor_permille);
	} else if (data->which_clock == CLOCK_MONOTONIC) {
		dilated = dilate_ns(now, e->mono_start_ns, e->virt_mono_start_ns, e->factor_permille);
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

		dilated = dilate_ns(now - boot_minus_mono, e->mono_start_ns, e->virt_mono_start_ns,
				    e->factor_permille) + boot_minus_mono;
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
	dilated = dilate_ns(now, e->real_start_ns, e->virt_real_start_ns, e->factor_permille);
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

static struct delayed_work vdso_refresh_work;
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

/* Writes one scaled clocksource base into the namespace page, under the same
 * even/odd sequence protocol the vDSO reader retries on. */
static void write_scaled_clock(struct vdso_clock *ovc, const struct vdso_clock *rvc,
			       u32 factor_permille, u64 cycles)
{
	u32 mult = (u32)div_u64((u64)rvc->mult * 1000ULL, factor_permille);
	u32 seq = ovc->seq;

	if (!mult)
		mult = 1;

	/* Force an ODD sequence for the duration of the write, rather than
	 * assuming the current value is even and incrementing. The kernel
	 * initialises a time-namespace page with seq = 1 (odd) on purpose --
	 * timens pages take the vDSO's slow path, which never consults the
	 * sequence, so the parity invariant every other vdso_clock obeys does
	 * not hold here. Blindly incrementing twice from an odd start leaves it
	 * odd, which inverts the reader's test: vdso_read_begin() spins while
	 * seq is odd, so readers would block permanently and, worse, would
	 * consider the window DURING the write the readable one. */
	if (!(seq & 1))
		seq++;
	ovc->seq = seq;
	smp_wmb();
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
	ovc->seq++;              /* now even: readable */
}

/* Fills `tns`'s private vvar page with a rate-scaled copy of the system clock,
 * anchored so that it reads exactly dilate_ns() at this instant. */
static void refresh_timens_vdso(struct time_namespace *tns, struct dilation_entry *e)
{
	struct vdso_time_data *root, *ours;
	struct vdso_clock *rvc, *ovc;
	u64 cycles, now_mono, now_real, now_boot, now_tai, now_raw;
	u64 virt_mono, virt_real;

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

	/* One counter read, one set of clock reads, used for every base below,
	 * so all of them are anchored to the same instant. */
	cycles = rdtsc_ordered();
	now_mono = ktime_get_ns();
	now_real = ktime_get_real_ns();
	now_boot = ktime_get_boottime_ns();
	now_tai = ktime_get_clocktai_ns();
	now_raw = ktime_get_raw_ns();

	virt_mono = dilate_ns(now_mono, e->mono_start_ns, e->virt_mono_start_ns, e->factor_permille);
	virt_real = dilate_ns(now_real, e->real_start_ns, e->virt_real_start_ns, e->factor_permille);

	ovc = &ours->clock_data[CS_HRES_COARSE];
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

	rvc = &root->clock_data[CS_RAW];
	ovc = &ours->clock_data[CS_RAW];
	if (rvc->clock_mode == VDSO_CLOCKMODE_TSC) {
		write_scaled_clock(ovc, rvc, e->factor_permille, cycles);
		/* CLOCK_MONOTONIC_RAW has no anchor of its own; keeping it a fixed
		 * distance from dilated CLOCK_MONOTONIC keeps it monotonic and
		 * scaled, which is all any caller can rely on. */
		set_hres_base(ovc, CLOCK_MONOTONIC_RAW, virt_mono + (now_raw - now_mono));
		finish_scaled_clock(ovc);
	}

	ours->tz_minuteswest = root->tz_minuteswest;
	ours->tz_dsttime = root->tz_dsttime;
	ours->hrtimer_res = root->hrtimer_res;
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

static struct kretprobe *kretprobes_arr[] = { &clock_gettime_rp, &gettimeofday_rp, &vdso_rp };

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

	real_regs->dx = (unsigned long)(s64)(undilate_ns((u64)timeout_ms * NSEC_PER_MSEC, e->factor_permille) / NSEC_PER_MSEC);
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

	real_regs->r10 = (unsigned long)(s64)(undilate_ns((u64)timeout_ms * NSEC_PER_MSEC, e->factor_permille) / NSEC_PER_MSEC);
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

/* ---- nanosleep: relative struct timespec in user memory, rewritten in place at entry ---- */

static int nanosleep_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct pt_regs *real_regs = (struct pt_regs *)regs->di;
	struct dilation_entry *e;
	void __user *rqtp;
	struct __kernel_timespec ts;
	u64 requested_ns, real_ns;

	e = current_dilation();
	if (!e)
		return 0;

	rqtp = (void __user *)real_regs->di; /* nanosleep(rqtp=di, rmtp=si) */
	if (!rqtp)
		return 0;
	if (copy_from_user(&ts, rqtp, sizeof(ts)))
		return 0;

	requested_ns = (u64)ts.tv_sec * NSEC_PER_SEC + (u64)ts.tv_nsec;
	real_ns = undilate_ns(requested_ns, e->factor_permille);
	ts.tv_sec = real_ns / NSEC_PER_SEC;
	ts.tv_nsec = real_ns % NSEC_PER_SEC;

	if (copy_to_user(rqtp, &ts, sizeof(ts)))
		return 0;
	return 0;
}

static struct kprobe nanosleep_kp = {
	.symbol_name = "__x64_sys_nanosleep",
	.pre_handler = nanosleep_pre,
};

/* ---- clock_nanosleep: glibc's sleep()/usleep() go through this, not plain
 * nanosleep. Handles both relative (flags=0,
 * same scaling as nanosleep) and TIMER_ABSTIME (flags&1, the request is an
 * absolute deadline already expressed in virtual time via our dilated
 * clock_gettime, so it needs the inverse transform, not a plain multiply). */

static int clock_nanosleep_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct pt_regs *real_regs = (struct pt_regs *)regs->di;
	struct dilation_entry *e;
	int clockid, flags;
	void __user *rqtp;
	struct __kernel_timespec ts;
	u64 requested_ns, result_ns;

	e = current_dilation();
	if (!e)
		return 0;

	clockid = (int)real_regs->di;
	flags = (int)real_regs->si;
	rqtp = (void __user *)real_regs->dx;
	if (!rqtp)
		return 0;
	if (clockid != CLOCK_REALTIME && clockid != CLOCK_MONOTONIC)
		return 0;
	if (copy_from_user(&ts, rqtp, sizeof(ts)))
		return 0;

	requested_ns = (u64)ts.tv_sec * NSEC_PER_SEC + (u64)ts.tv_nsec;

	if (flags & TIMER_ABSTIME) {
		/* requested_ns is an absolute virtual-time deadline; convert back
		 * to the real absolute deadline the kernel should actually wait for. */
		if (clockid == CLOCK_REALTIME)
			result_ns = undilate_abs_ns(requested_ns, e->real_start_ns,
						    e->virt_real_start_ns, e->factor_permille);
		else
			result_ns = undilate_abs_ns(requested_ns, e->mono_start_ns,
						    e->virt_mono_start_ns, e->factor_permille);
	} else {
		result_ns = undilate_ns(requested_ns, e->factor_permille);
	}

	ts.tv_sec = result_ns / NSEC_PER_SEC;
	ts.tv_nsec = result_ns % NSEC_PER_SEC;

	if (copy_to_user(rqtp, &ts, sizeof(ts)))
		return 0;
	return 0;
}

static struct kprobe clock_nanosleep_kp = {
	.symbol_name = "__x64_sys_clock_nanosleep",
	.pre_handler = clock_nanosleep_pre,
};

/* ---- futex: the mechanism behind pthread_cond_timedwait(), sem_timedwait()
 * and most language runtimes' timed waits.
 *
 * Only FUTEX_WAIT (relative, always CLOCK_MONOTONIC per futex(2)) and the
 * absolute-timeout family FUTEX_WAIT_BITSET / FUTEX_WAIT_REQUEUE_PI /
 * FUTEX_LOCK_PI2 (CLOCK_MONOTONIC, or CLOCK_REALTIME if FUTEX_CLOCK_REALTIME
 * is set) are handled. Other ops reuse the syscall's 4th argument (r10) as
 * val2, an unrelated value that must never be touched. */

static int futex_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct pt_regs *real_regs = (struct pt_regs *)regs->di;
	struct dilation_entry *e;
	int op, cmd;
	bool clock_realtime;
	void __user *utime;
	struct __kernel_timespec ts;
	u64 requested_ns, result_ns;

	e = current_dilation();
	if (!e)
		return 0;

	op = (int)real_regs->si; /* futex(uaddr=di, op=si, val=dx, utime=r10, uaddr2=r8, val3=r9) */
	cmd = op & FUTEX_CMD_MASK;
	clock_realtime = !!(op & FUTEX_CLOCK_REALTIME);

	if (cmd != FUTEX_WAIT && cmd != FUTEX_WAIT_BITSET &&
	    cmd != FUTEX_WAIT_REQUEUE_PI && cmd != FUTEX_LOCK_PI2)
		return 0;

	utime = (void __user *)real_regs->r10;
	if (!utime)
		return 0;
	if (copy_from_user(&ts, utime, sizeof(ts)))
		return 0;

	requested_ns = (u64)ts.tv_sec * NSEC_PER_SEC + (u64)ts.tv_nsec;

	if (cmd == FUTEX_WAIT) {
		result_ns = undilate_ns(requested_ns, e->factor_permille);
	} else {
		/* Absolute deadline already expressed in virtual time via our
		 * dilated clock_gettime -- same anchor-relative inverse
		 * transform as clock_nanosleep's TIMER_ABSTIME case above. */
		if (clock_realtime)
			result_ns = undilate_abs_ns(requested_ns, e->real_start_ns,
						    e->virt_real_start_ns, e->factor_permille);
		else
			result_ns = undilate_abs_ns(requested_ns, e->mono_start_ns,
						    e->virt_mono_start_ns, e->factor_permille);
	}

	ts.tv_sec = result_ns / NSEC_PER_SEC;
	ts.tv_nsec = result_ns % NSEC_PER_SEC;

	if (copy_to_user(utime, &ts, sizeof(ts)))
		return 0;
	return 0;
}

/* futex2's futex_wait(2), syscall 455. */
static struct kprobe futex_wait_kp = {
	.symbol_name = "__x64_sys_futex_wait",
	.pre_handler = futex_pre,
};

/* Classic futex(2), syscall 202: the one glibc uses. __x64_sys_futex_wait
 * above belongs to the SEPARATE futex2 syscall. Hooking only that one leaves
 * condition-variable waits at real speed while the clock is dilated, and a
 * tick loop built on them then races ahead of its own clock and spins. */
static struct kprobe futex_kp = {
	.symbol_name = "__x64_sys_futex",
	.pre_handler = futex_pre,
};

/* ---- pselect6: the timeout (5th syscall arg, r8) is a relative struct
 * timespec in user memory. glibc's select() is implemented on top of this
 * syscall on x86_64, so this covers both. */

static int pselect6_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct pt_regs *real_regs = (struct pt_regs *)regs->di;
	struct dilation_entry *e;
	void __user *tsp;
	struct __kernel_timespec ts;
	u64 requested_ns, real_ns;

	e = current_dilation();
	if (!e)
		return 0;

	/* pselect6(nfds=di, readfds=si, writefds=dx, exceptfds=r10, timeout=r8, sigmask=r9) */
	tsp = (void __user *)real_regs->r8;
	if (!tsp)
		return 0;
	if (copy_from_user(&ts, tsp, sizeof(ts)))
		return 0;

	requested_ns = (u64)ts.tv_sec * NSEC_PER_SEC + (u64)ts.tv_nsec;
	real_ns = undilate_ns(requested_ns, e->factor_permille);
	ts.tv_sec = real_ns / NSEC_PER_SEC;
	ts.tv_nsec = real_ns % NSEC_PER_SEC;

	if (copy_to_user(tsp, &ts, sizeof(ts)))
		return 0;
	return 0;
}

static struct kprobe pselect6_kp = {
	.symbol_name = "__x64_sys_pselect6",
	.pre_handler = pselect6_pre,
};

/* ---- setsockopt: SO_RCVTIMEO/SO_SNDTIMEO -- a per-socket deadline the
 * kernel enforces internally, in the blocking waits underneath connect(),
 * recv(), send(), ... . Those waits never take the timeout as a syscall
 * argument, so there is no single blocking syscall to hook. Scaling the value
 * at the one point the PROCESS hands it to the kernel has the same effect:
 * every later consumer of sk->sk_rcvtimeo/sk->sk_sndtimeo inherits it.
 *
 * Handles both ABI generations: SO_RCVTIMEO_OLD/SO_SNDTIMEO_OLD (struct
 * __kernel_old_timeval) and SO_RCVTIMEO_NEW/SO_SNDTIMEO_NEW (struct
 * __kernel_sock_timeval). Scoped to level == SOL_SOCKET, because optname's
 * numbering is only unique within a level. */


static int setsockopt_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct pt_regs *real_regs = (struct pt_regs *)regs->di;
	struct dilation_entry *e;
	int level, optname, optlen;
	void __user *optval;

	e = current_dilation();
	if (!e)
		return 0;

	/* setsockopt(fd=di, level=si, optname=dx, optval=r10, optlen=r8) */
	level = (int)real_regs->si;
	if (level != SOL_SOCKET)
		return 0;

	optname = (int)real_regs->dx;
	optval = (void __user *)real_regs->r10;
	optlen = (int)real_regs->r8;
	if (!optval)
		return 0;

	if (optname == SO_RCVTIMEO_OLD || optname == SO_SNDTIMEO_OLD) {
		struct __kernel_old_timeval tv;
		u64 requested_ns, real_ns;

		if (optlen < (int)sizeof(tv))
			return 0;
		if (copy_from_user(&tv, optval, sizeof(tv)))
			return 0;

		requested_ns = (u64)tv.tv_sec * NSEC_PER_SEC + (u64)tv.tv_usec * NSEC_PER_USEC;
		if (requested_ns == 0) /* 0 = block forever: nothing to scale */
			return 0;
		real_ns = undilate_ns(requested_ns, e->factor_permille);
		tv.tv_sec = real_ns / NSEC_PER_SEC;
		tv.tv_usec = (real_ns % NSEC_PER_SEC) / NSEC_PER_USEC;

		if (copy_to_user(optval, &tv, sizeof(tv)))
			return 0;
	} else if (optname == SO_RCVTIMEO_NEW || optname == SO_SNDTIMEO_NEW) {
		struct __kernel_sock_timeval tv;
		u64 requested_ns, real_ns;

		if (optlen < (int)sizeof(tv))
			return 0;
		if (copy_from_user(&tv, optval, sizeof(tv)))
			return 0;

		requested_ns = (u64)tv.tv_sec * NSEC_PER_SEC + (u64)tv.tv_usec * NSEC_PER_USEC;
		if (requested_ns == 0)
			return 0;
		real_ns = undilate_ns(requested_ns, e->factor_permille);
		tv.tv_sec = real_ns / NSEC_PER_SEC;
		tv.tv_usec = (real_ns % NSEC_PER_SEC) / NSEC_PER_USEC;

		if (copy_to_user(optval, &tv, sizeof(tv)))
			return 0;
	}

	return 0;
}

static struct kprobe setsockopt_kp = {
	.symbol_name = "__x64_sys_setsockopt",
	.pre_handler = setsockopt_pre,
};

static struct kprobe *kprobes_arr[] = {
	&poll_kp, &epoll_wait_kp, &epoll_pwait_kp, &nanosleep_kp, &clock_nanosleep_kp,
	&futex_wait_kp, &futex_kp, &pselect6_kp, &setsockopt_kp,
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
	g_vdso_rate_ok = true;
	INIT_DELAYED_WORK(&vdso_refresh_work, vdso_refresh_fn);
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

	if (g_vdso_rate_ok)
		cancel_delayed_work_sync(&vdso_refresh_work);
	remove_proc_entry("time_dilation", NULL);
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
