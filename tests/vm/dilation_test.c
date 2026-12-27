// SPDX-License-Identifier: GPL-2.0-only
/*
 * End-to-end test for the time_dilation kernel module.
 *
 * Every case runs in a child process inside its own cgroup, tagged with a
 * dilation factor before the child execs. The child waits (or spins) and
 * reports how much time passed on its own clock. The parent is never tagged,
 * so its clock measures how much real time that took. A correctly dilated
 * case takes `factor` times longer in real time than the child believes.
 *
 * Every waiting case waits several times and reuses the same timeout variable
 * each time, the way ordinary code does, so a hook that leaves its converted
 * value behind in the caller's memory shows up as a wait that keeps growing.
 *
 * Needs root, cgroup v2 mounted at /sys/fs/cgroup and the module loaded.
 * tests/vm/run.sh boots a throwaway VM that provides all three.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef CLONE_NEWTIME
#define CLONE_NEWTIME 0x00000080
#endif

#define CGROUP_ROOT "/sys/fs/cgroup"
#define WAIT_MS 100
#define REPEATS 4

static const char *self_path;

static double now_s(clockid_t clk)
{
	struct timespec ts;

	clock_gettime(clk, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static struct timespec ms_to_ts(long ms)
{
	return (struct timespec){ .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
}

static struct timespec deadline_in(clockid_t clk, long ms)
{
	struct timespec ts;

	clock_gettime(clk, &ts);
	ts.tv_nsec += ms * 1000000L;
	ts.tv_sec += ts.tv_nsec / 1000000000L;
	ts.tv_nsec %= 1000000000L;
	return ts;
}

/* ---- the waits under test: each blocks for WAIT_MS, REPEATS times ---- */

static uint32_t futex_word;

static void w_nanosleep(void)
{
	struct timespec ts = ms_to_ts(WAIT_MS);

	for (int i = 0; i < REPEATS; i++)
		syscall(SYS_nanosleep, &ts, NULL);
}

static void w_nanosleep_rodata(void)
{
	static const struct timespec ts = { 0, WAIT_MS * 1000000L };

	for (int i = 0; i < REPEATS; i++)
		syscall(SYS_nanosleep, &ts, NULL);
}

static void w_usleep(void)
{
	for (int i = 0; i < REPEATS; i++)
		usleep(WAIT_MS * 1000);
}

static void w_clock_nanosleep_rel(void)
{
	struct timespec ts = ms_to_ts(WAIT_MS);

	for (int i = 0; i < REPEATS; i++)
		clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
}

static void abs_sleep(clockid_t clk)
{
	for (int i = 0; i < REPEATS; i++) {
		struct timespec ts = deadline_in(clk, WAIT_MS);

		clock_nanosleep(clk, TIMER_ABSTIME, &ts, NULL);
		/* Already in the past, so this must return at once. */
		clock_nanosleep(clk, TIMER_ABSTIME, &ts, NULL);
	}
}

static void w_clock_nanosleep_abs_mono(void) { abs_sleep(CLOCK_MONOTONIC); }
static void w_clock_nanosleep_abs_real(void) { abs_sleep(CLOCK_REALTIME); }

static void w_futex_rel(void)
{
	struct timespec ts = ms_to_ts(WAIT_MS);

	for (int i = 0; i < REPEATS; i++)
		syscall(SYS_futex, &futex_word, FUTEX_WAIT_PRIVATE, 0, &ts, NULL, 0);
}

static void futex_abs(clockid_t clk, int flag)
{
	for (int i = 0; i < REPEATS; i++) {
		struct timespec ts = deadline_in(clk, WAIT_MS);

		for (int j = 0; j < 2; j++) /* second time: already expired */
			syscall(SYS_futex, &futex_word, FUTEX_WAIT_BITSET_PRIVATE | flag, 0, &ts,
				NULL, FUTEX_BITSET_MATCH_ANY);
	}
}

static void w_futex_abs_mono(void) { futex_abs(CLOCK_MONOTONIC, 0); }
static void w_futex_abs_real(void) { futex_abs(CLOCK_REALTIME, FUTEX_CLOCK_REALTIME); }

/* The loop every condition-variable user writes: keep waiting on the same
 * deadline until it passes. */
static void w_cond_timedwait(void)
{
	pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t c = PTHREAD_COND_INITIALIZER;

	pthread_mutex_lock(&m);
	for (int i = 0; i < REPEATS; i++) {
		struct timespec ts = deadline_in(CLOCK_REALTIME, WAIT_MS);

		while (pthread_cond_timedwait(&c, &m, &ts) != ETIMEDOUT)
			;
		pthread_cond_timedwait(&c, &m, &ts);
	}
	pthread_mutex_unlock(&m);
}

static void w_sem_timedwait(void)
{
	sem_t s;

	sem_init(&s, 0, 0);
	for (int i = 0; i < REPEATS; i++) {
		struct timespec ts = deadline_in(CLOCK_REALTIME, WAIT_MS);

		sem_timedwait(&s, &ts);
		sem_timedwait(&s, &ts);
	}
}

static void w_poll(void)
{
	for (int i = 0; i < REPEATS; i++)
		poll(NULL, 0, WAIT_MS);
}

static void w_ppoll(void)
{
	struct timespec ts = ms_to_ts(WAIT_MS);

	for (int i = 0; i < REPEATS; i++)
		ppoll(NULL, 0, &ts, NULL);
}

static void w_epoll_wait(void)
{
	struct epoll_event ev;
	int fd = epoll_create1(0);

	for (int i = 0; i < REPEATS; i++)
		syscall(SYS_epoll_wait, fd, &ev, 1, WAIT_MS);
}

static void w_epoll_pwait(void)
{
	struct epoll_event ev;
	int fd = epoll_create1(0);

	for (int i = 0; i < REPEATS; i++)
		epoll_pwait(fd, &ev, 1, WAIT_MS, NULL);
}

static void w_epoll_pwait2(void)
{
	struct timespec ts = ms_to_ts(WAIT_MS);
	struct epoll_event ev;
	int fd = epoll_create1(0);

	for (int i = 0; i < REPEATS; i++)
		epoll_pwait2(fd, &ev, 1, &ts, NULL);
}

static void w_select(void)
{
	for (int i = 0; i < REPEATS; i++) {
		struct timeval tv = { 0, WAIT_MS * 1000 };

		select(0, NULL, NULL, NULL, &tv);
	}
}

static void w_pselect(void)
{
	struct timespec ts = ms_to_ts(WAIT_MS);

	for (int i = 0; i < REPEATS; i++)
		pselect(0, NULL, NULL, NULL, &ts, NULL);
}

/* One timeval handed to both SO_RCVTIMEO and SO_SNDTIMEO, on every socket. */
static void w_so_rcvtimeo(void)
{
	struct timeval tv = { 0, WAIT_MS * 1000 };
	char b;

	for (int i = 0; i < REPEATS; i++) {
		int sv[2];

		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv))
			_exit(3);
		setsockopt(sv[0], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
		setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		if (recv(sv[0], &b, 1, 0) != -1 || errno != EAGAIN)
			_exit(4);
		close(sv[0]);
		close(sv[1]);
	}
}

/* Sleeping "forever" must not overflow into a short sleep. */
static void w_forever(void)
{
	struct timespec ts = { LONG_MAX, 999999999 };

	syscall(SYS_nanosleep, &ts, NULL);
}

static void w_poll_max(void)
{
	poll(NULL, 0, INT_MAX);
}

struct wait_case {
	const char *name;
	void (*fn)(void);
	int forever;  /* passes if still blocked when the others are done */
	int unhooked; /* documented as not dilated: reported, never a failure */
};

static const struct wait_case wait_cases[] = {
	{ "nanosleep", w_nanosleep, 0, 0 },
	{ "nanosleep, const timeout", w_nanosleep_rodata, 0, 0 },
	{ "usleep", w_usleep, 0, 0 },
	{ "clock_nanosleep relative", w_clock_nanosleep_rel, 0, 0 },
	{ "clock_nanosleep abs MONOTONIC", w_clock_nanosleep_abs_mono, 0, 0 },
	{ "clock_nanosleep abs REALTIME", w_clock_nanosleep_abs_real, 0, 0 },
	{ "futex WAIT", w_futex_rel, 0, 0 },
	{ "futex WAIT_BITSET MONOTONIC", w_futex_abs_mono, 0, 0 },
	{ "futex WAIT_BITSET REALTIME", w_futex_abs_real, 0, 0 },
	{ "pthread_cond_timedwait", w_cond_timedwait, 0, 0 },
	{ "sem_timedwait", w_sem_timedwait, 0, 0 },
	{ "poll", w_poll, 0, 0 },
	{ "ppoll", w_ppoll, 0, 0 },
	{ "epoll_wait", w_epoll_wait, 0, 0 },
	{ "epoll_pwait", w_epoll_pwait, 0, 0 },
	{ "select", w_select, 0, 0 },
	{ "pselect", w_pselect, 0, 0 },
	{ "SO_RCVTIMEO", w_so_rcvtimeo, 0, 0 },
	{ "nanosleep forever", w_forever, .forever = 1 },
	{ "poll INT_MAX", w_poll_max, .forever = 1 },
	{ "epoll_pwait2", w_epoll_pwait2, .unhooked = 1 },
};
#define N_WAITS (sizeof(wait_cases) / sizeof(wait_cases[0]))

/* ---- child side ---- */

static int child_wait(int idx)
{
	double m0 = now_s(CLOCK_MONOTONIC), r0 = now_s(CLOCK_REALTIME);

	wait_cases[idx].fn();
	printf("%.6f %.6f 0 0\n", now_s(CLOCK_MONOTONIC) - m0, now_s(CLOCK_REALTIME) - r0);
	return 0;
}

/* Reads the clock flat out for `virt_s` of its own time and reports the
 * largest backward step it ever saw. */
static int child_spin(double virt_s)
{
	double m0 = now_s(CLOCK_MONOTONIC), r0 = now_s(CLOCK_REALTIME);
	double b0 = now_s(CLOCK_BOOTTIME), prev = m0, now, back = 0;
	long n = 0;

	do {
		now = now_s(CLOCK_MONOTONIC);
		if (prev - now > back)
			back = prev - now;
		prev = now;
		n++;
	} while (now - m0 < virt_s);
	(void)b0;
	printf("%.6f %.6f %ld %.9f %.6f\n", now - m0, now_s(CLOCK_REALTIME) - r0, n, back,
	       now_s(CLOCK_BOOTTIME) - b0);
	return 0;
}

/* ---- parent side ---- */

struct job {
	char cg[128];
	uint64_t cgid;
	pid_t pid;
	int out, go;
	double t0, real_s, virt_mono, virt_real, back, virt_boot;
	long reads;
	int done, reported;
};

static void write_file(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY);

	if (fd < 0 || write(fd, text, strlen(text)) < 0) {
		fprintf(stderr, "write %s: %s\n", path, strerror(errno));
		exit(2);
	}
	close(fd);
}

static void tag(uint64_t cgid, unsigned int permille)
{
	char cmd[96];

	snprintf(cmd, sizeof(cmd), "set %llu %u\n", (unsigned long long)cgid, permille);
	write_file("/proc/time_dilation", cmd);
}

static void start(struct job *j, const char *name, unsigned int permille, int timens,
		  const char *mode, const char *arg)
{
	int out[2], go[2];
	struct stat st;
	char path[160], pid[32];

	memset(j, 0, sizeof(*j));
	snprintf(j->cg, sizeof(j->cg), CGROUP_ROOT "/td_%s", name);
	mkdir(j->cg, 0755);
	if (stat(j->cg, &st)) {
		perror(j->cg);
		exit(2);
	}
	j->cgid = st.st_ino;
	if (pipe(out) || pipe(go))
		exit(2);

	j->pid = fork();
	if (j->pid == 0) {
		char c;

		dup2(out[1], 1);
		close(out[0]);
		close(go[1]);
		if (read(go[0], &c, 1) != 1)
			_exit(2);
		if (timens && unshare(CLONE_NEWTIME)) {
			perror("unshare time");
			_exit(2);
		}
		execl(self_path, self_path, mode, arg, NULL);
		_exit(2);
	}
	close(out[1]);
	close(go[0]);
	j->out = out[0];
	j->go = go[1];

	snprintf(path, sizeof(path), "%s/cgroup.procs", j->cg);
	snprintf(pid, sizeof(pid), "%d", j->pid);
	write_file(path, pid);
	if (permille)
		tag(j->cgid, permille);
	j->t0 = now_s(CLOCK_MONOTONIC);
	if (write(j->go, "x", 1) != 1)
		exit(2);
}

static void finish(struct job *j)
{
	char buf[256] = "", cmd[64];
	ssize_t n;

	if (!j->done) {
		kill(j->pid, SIGKILL);
		waitpid(j->pid, NULL, 0);
	}
	n = read(j->out, buf, sizeof(buf) - 1);
	if (n > 0)
		j->reported = sscanf(buf, "%lf %lf %ld %lf %lf", &j->virt_mono, &j->virt_real,
				     &j->reads, &j->back, &j->virt_boot) >= 4;
	close(j->out);
	close(j->go);
	snprintf(cmd, sizeof(cmd), "clear %llu\n", (unsigned long long)j->cgid);
	write_file("/proc/time_dilation", cmd);
	for (int i = 0; i < 50 && rmdir(j->cg); i++)
		usleep(10000);
}

static void reap(struct job *jobs, int n, double timeout_s)
{
	double end = now_s(CLOCK_MONOTONIC) + timeout_s;
	int left = n;

	while (left && now_s(CLOCK_MONOTONIC) < end) {
		left = 0;
		for (int i = 0; i < n; i++) {
			if (jobs[i].done)
				continue;
			if (waitpid(jobs[i].pid, NULL, WNOHANG) == jobs[i].pid) {
				jobs[i].real_s = now_s(CLOCK_MONOTONIC) - jobs[i].t0;
				jobs[i].done = 1;
			} else {
				left++;
			}
		}
		usleep(2000);
	}
}

static int failures;

static void verdict(int ok, const char *name, const char *detail)
{
	printf("%-4s %-34s %s\n", ok ? "ok" : "FAIL", name, detail);
	if (!ok)
		failures++;
}

static int near(double got, double want, double tol)
{
	return got > want - tol && got < want + tol;
}

static void run_waits(double factor, int timens)
{
	struct job jobs[N_WAITS];
	double virt = REPEATS * WAIT_MS / 1000.0, real = virt * factor;
	char name[32], idx[16], detail[160];

	printf("\n# waits, factor %.1f, %s: %d x %d ms should take %.1fs real\n", factor,
	       timens ? "own time namespace (scaled vDSO)" : "no time namespace (suppressed vDSO)",
	       REPEATS, WAIT_MS, real);
	for (size_t i = 0; i < N_WAITS; i++) {
		snprintf(name, sizeof(name), "w%zu", i);
		snprintf(idx, sizeof(idx), "%zu", i);
		start(&jobs[i], name, factor * 1000, timens, "--wait", idx);
	}
	reap(jobs, N_WAITS, real * 2.5 + 1);
	for (size_t i = 0; i < N_WAITS; i++) {
		const struct wait_case *c = &wait_cases[i];
		struct job *j = &jobs[i];
		int ran_out = !j->done;

		finish(j);
		if (c->forever) {
			snprintf(detail, sizeof(detail), ran_out ? "still blocked, as it should be" :
				 "returned after %.3fs real", j->real_s);
			verdict(ran_out, c->name, detail);
			continue;
		}
		if (ran_out || !j->reported) {
			verdict(0, c->name, ran_out ? "never finished" : "child failed");
			continue;
		}
		snprintf(detail, sizeof(detail), "real %.3fs, own MONOTONIC %.3fs, own REALTIME %.3fs%s",
			 j->real_s, j->virt_mono, j->virt_real,
			 c->unhooked ? "  (documented as not dilated)" : "");
		if (c->unhooked) {
			printf("--   %-34s %s\n", c->name, detail);
			continue;
		}
		/* Process start-up and scheduling only ever add time. */
		verdict(near(j->real_s, real + 0.15, 0.35) && near(j->virt_mono, virt + 0.05, 0.08) &&
				near(j->virt_real, virt + 0.05, 0.08),
			c->name, detail);
	}
}

static void run_spin(double factor, int timens, double virt_s)
{
	struct job j;
	char arg[16], name[64], detail[200];
	double want = 1 / factor;

	snprintf(arg, sizeof(arg), "%.3f", virt_s);
	start(&j, "spin", factor * 1000, timens, "--spin", arg);
	reap(&j, 1, virt_s * factor * 2 + 5);
	finish(&j);
	snprintf(name, sizeof(name), "clock at factor %.1f, %s", factor, timens ? "vDSO" : "syscall");
	if (!j.done || !j.reported) {
		verdict(0, name, "never finished");
		return;
	}
	snprintf(detail, sizeof(detail),
		 "rate %.4f (want %.4f), REALTIME %.4f, BOOTTIME %.4f, %.2fM reads/s, back %.0fns",
		 j.virt_mono / j.real_s, want, j.virt_real / j.real_s, j.virt_boot / j.real_s,
		 j.reads / j.real_s / 1e6, j.back * 1e9);
	verdict(near(j.virt_mono / j.real_s, want, want * 0.08) &&
			near(j.virt_real / j.real_s, want, want * 0.08) &&
			near(j.virt_boot / j.real_s, want, want * 0.08) && j.back == 0,
		name, detail);
}

/* Changing the factor of a live cgroup must bend its clock, never step it. Done
 * many times over, because a step only shows when a read lands on the change. */
static void run_retag(int timens)
{
	struct job j;
	char detail[160];
	unsigned int factor = 2, last_factor = 2;
	double t, prev, want = 0;
	int changes = 0;

	start(&j, "retag", factor * 1000, timens, "--spin", "0.5");
	prev = j.t0;
	while (waitpid(j.pid, NULL, WNOHANG) != j.pid && changes < 500) {
		usleep(20000);
		factor = 2 + (factor * 5 + 1) % 7;
		tag(j.cgid, factor * 1000);
		t = now_s(CLOCK_MONOTONIC);
		want += (t - prev) / last_factor;
		last_factor = factor;
		prev = t;
		changes++;
	}
	j.done = 1;
	finish(&j);
	snprintf(detail, sizeof(detail), "%d changes, own clock %.3fs, want %.3fs, back %.0fns",
		 changes, j.virt_mono, want, j.back * 1e9);
	verdict(j.reported && near(j.virt_mono, want, 0.04) && j.back == 0,
		timens ? "factor changes while running, vDSO" : "factor changes while running, syscall",
		detail);
}

/* The module must leave everything outside tagged cgroups alone. */
static void run_untagged(void)
{
	struct job j;
	char detail[128];

	start(&j, "untagged", 0, 1, "--spin", "0.5");
	reap(&j, 1, 5);
	finish(&j);
	snprintf(detail, sizeof(detail), "rate %.4f (want 1)", j.virt_mono / j.real_s);
	verdict(j.done && j.reported && near(j.virt_mono / j.real_s, 1, 0.08), "untagged process",
		detail);
}

int main(int argc, char **argv)
{
	double factor = 4;

	self_path = argv[0];
	if (argc == 3 && !strcmp(argv[1], "--wait"))
		return child_wait(atoi(argv[2]));
	if (argc == 3 && !strcmp(argv[1], "--spin"))
		return child_spin(atof(argv[2]));

	setvbuf(stdout, NULL, _IOLBF, 0);
	run_untagged();
	for (int timens = 1; timens >= 0; timens--) {
		run_spin(4, timens, 1.0);
		run_spin(32, timens, 0.2);
		run_retag(timens);
	}
	for (int timens = 1; timens >= 0; timens--)
		run_waits(factor, timens);
	printf("\n%s (%d failed)\n", failures ? "FAILED" : "PASSED", failures);
	return failures != 0;
}
