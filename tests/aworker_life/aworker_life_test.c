/* The life cycle of the A-worker process in the Supervisor (aworker_sup.c), with real processes */
/*
 * SPDX-License-Identifier: AGPL-3.0+
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

/* This program is the Supervisor: it reads a real configuration file and runs the production life cycle, which starts the
 * worker by executing /proc/self/exe -- this program again, with --aworker-fd: a scripted worker with the real IPC link and
 * the real snapshot reader. What it does wrong is said in <dir>/script, read at its start; what it saw it writes to
 * <dir>/seen.
 *
 * Restart delays, windows and timeouts are checked on a fake clock (libosmocore's overrides): timers and the life cycle's
 * CLOCK_MONOTONIC move only when the test moves them, while processes start and exit in real time. So a delay is checked to
 * the millisecond.
 *
 * Link-time seams: waitpid() can pretend that a process cannot be collected, prctl() can be delayed (to lose the race with
 * the Supervisor's death), fork() is counted and can fail, memfd_create() can fail (the snapshot fallback). */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/select.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/timer.h>
#include <osmocom/core/utils.h>
#include <osmocom/sigtran/osmo_ss7.h>
#include <osmocom/sigtran/sccp_sap.h>
#include <osmocom/vty/command.h>
#include <osmocom/vty/logging.h>
#include <osmocom/vty/vty.h>

#include <osmocom/bsc/aworker.h>
#include <osmocom/bsc/aworker_cfg.h>
#include <osmocom/bsc/aworker_ipc.h>
#include <osmocom/bsc/aworker_ipc_link.h>
#include <osmocom/bsc/aworker_log.h>
#include <osmocom/bsc/aworker_snapshot.h>
#include <osmocom/bsc/aworker_sup.h>

static void *ctx;
static unsigned int failures;
static char g_dir[64];

#define CHECK(exp) do { \
		if (!(exp)) { \
			printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #exp); \
			fflush(stdout); \
			failures++; \
		} \
	} while (0)

static const struct log_info test_log_info = { .cat = osmo_bsc_categories, .num_cat = Debug_LastEntry };

/***********************************************************************
 * Link-time seams
 ***********************************************************************/

static pid_t g_stuck_pid;
static unsigned int g_prctl_delay_ms, g_forks;
static bool g_fork_fails, g_memfd_fails;

pid_t __real_waitpid(pid_t pid, int *status, int options);
pid_t __wrap_waitpid(pid_t pid, int *status, int options);
pid_t __wrap_waitpid(pid_t pid, int *status, int options)
{
	if (g_stuck_pid > 0 && pid == g_stuck_pid && (options & WNOHANG))
		return 0;
	return __real_waitpid(pid, status, options);
}

int __real_prctl(int option, unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5);
int __wrap_prctl(int option, unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5);
int __wrap_prctl(int option, unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5)
{
	if (option == PR_SET_PDEATHSIG && g_prctl_delay_ms)
		usleep(g_prctl_delay_ms * 1000);
	return __real_prctl(option, a2, a3, a4, a5);
}

pid_t __real_fork(void);
pid_t __wrap_fork(void);
pid_t __wrap_fork(void)
{
	g_forks++;
	if (g_fork_fails) {
		errno = EAGAIN;
		return -1;
	}
	return __real_fork();
}

int __real_memfd_create(const char *name, unsigned int flags);
int __wrap_memfd_create(const char *name, unsigned int flags);
int __wrap_memfd_create(const char *name, unsigned int flags)
{
	if (g_memfd_fails) {
		errno = ENOSYS;
		return -1;
	}
	return __real_memfd_create(name, flags);
}

/***********************************************************************
 * Helpers
 ***********************************************************************/

static unsigned long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (unsigned long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static const char *in_dir(const char *name)
{
	static char p[4][128];
	static unsigned int n;
	char *s = p[n++ % 4];
	snprintf(s, sizeof(p[0]), "%s/%s", g_dir, name);
	return s;
}

static void put(const char *name, const char *text)
{
	FILE *f = fopen(in_dir("tmp"), "w");
	OSMO_ASSERT(f && fputs(text, f) >= 0 && fclose(f) == 0);
	OSMO_ASSERT(rename(in_dir("tmp"), in_dir(name)) == 0);
}

static const char *get(const char *name)
{
	static char buf[65536];
	FILE *f = fopen(in_dir(name), "r");
	size_t n = 0;

	if (f) {
		n = fread(buf, 1, sizeof(buf) - 1, f);
		fclose(f);
	}
	buf[n] = '\0';
	return buf;
}

/* The open descriptors above 2 of process pid (0: this one) and what they are, but for exec and the control link. */
static unsigned int list_fds(int pid, char *out, size_t len)
{
	char d_path[64], p[64 + NAME_MAX], tgt[200];
	struct dirent *de;
	unsigned int n = 0;
	size_t l = 0;
	DIR *d;

	if (pid)
		snprintf(d_path, sizeof(d_path), "/proc/%d/fd", pid);
	else
		snprintf(d_path, sizeof(d_path), "/proc/self/fd");
	d = opendir(d_path);
	OSMO_ASSERT(d);
	if (len)
		out[0] = '\0';
	while ((de = readdir(d))) {
		int fd = atoi(de->d_name);
		ssize_t tl;
		if (de->d_name[0] == '.' || fd <= 2 || (!pid && fd == dirfd(d)))
			continue;
		snprintf(p, sizeof(p), "%s/%s", d_path, de->d_name);
		tl = readlink(p, tgt, sizeof(tgt) - 1);
		tgt[tl > 0 ? tl : 0] = '\0';
		if (!strncmp(tgt, "socket:", 7))
			strcpy(tgt, "socket");
		n++;
		if (l < len)
			l += snprintf(out + l, len - l, "%s%s", l ? "," : "", tgt);
	}
	closedir(d);
	return n;
}

static bool alive(pid_t pid)
{
	char path[64], buf[256] = "", *p;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
	f = fopen(path, "r");
	if (!f)
		return false;
	p = fgets(buf, sizeof(buf), f);
	fclose(f);
	return p && (p = strrchr(buf, ')')) && p[2] != 'Z';
}

/***********************************************************************
 * The scripted worker
 ***********************************************************************/

static struct {
	struct aworker_ipc_link *link;
	bool ignore_term, stay, no_cs7;
	int cs7, linger_ms;
	struct osmo_timer_list state_timer;
	struct osmo_timer_list exit_timer;
	bool goodbye;
} fw = { .cs7 = 0 };

static void fw_note(const char *what)
{
	FILE *f = fopen(in_dir("end"), "a");
	if (f) {
		fprintf(f, "%s\n", what);
		fclose(f);
	}
}

/* A worker that lost its BSC reports its detach by itself, also to a Supervisor that is about to stop. */
static void fw_state_cb(void *link)
{
	struct msgb *msg;

	OSMO_ASSERT(aworker_ipc_enc_state(ctx, &msg, 1, AWORKER_IPC_ATT_DETACHED, AWORKER_IPC_SC_DATA_EOF, 0) == 0);
	aworker_ipc_link_send(link, msg, NULL);
}

static void fw_ready_cb(struct aworker_ipc_link *link, const struct aworker_ipc_hello *peer)
{
	struct aworker_ipc_cs7_info info = {
		.count = 1,
		.e[0] = { .cs7_id = fw.cs7, .primary_pc = 187, .asp_proto = OSMO_SS7_ASP_PROT_M3UA, .num_as = 1 },
	};
	struct msgb *rec;

	if (fw.no_cs7)
		return;
	OSMO_ASSERT(aworker_ipc_enc_cs7_info(ctx, &rec, &info) == 0);
	aworker_ipc_link_send(link, rec, NULL);
	if (fw.linger_ms) {
		osmo_timer_setup(&fw.state_timer, fw_state_cb, link);
		osmo_timer_schedule(&fw.state_timer, 0, 100 * 1000);
	}
}

static void fw_exit_cb(void *data)
{
	exit(AWORKER_EXIT_OK);
}

static void fw_rx_cb(struct aworker_ipc_link *link, const struct aworker_ipc_msg *m)
{
	if (m->type != AWORKER_IPC_MT_GOODBYE)
		return;
	fw.goodbye = true;
	fw_note("goodbye");
	osmo_timer_schedule(&fw.exit_timer, fw.linger_ms / 1000, (fw.linger_ms % 1000) * 1000);
}

static void fw_closed_cb(struct aworker_ipc_link *link, const struct aworker_ipc_link_close_info *info)
{
	if (fw.goodbye)
		return;
	fw_note("eof");
	if (!fw.stay)
		exit(AWORKER_EXIT_LINK);
}

static const struct aworker_ipc_link_ops fw_ops = {
	.ready_cb = fw_ready_cb, .rx_cb = fw_rx_cb, .closed_cb = fw_closed_cb,
};

static void fw_sigterm(int sig)
{
	fw_note("sigterm");
	if (!fw.ignore_term)
		_exit(128 + sig);
}

static void fw_sigusr1(int sig)
{
	/* broken but alive: the link goes, the process stays */
	fw.stay = true;
	close(3);
}

static int fake_worker(int argc, char **argv)
{
	struct aworker_ipc_link_cfg cfg = {
		.role = AWORKER_IPC_ROLE_WORKER, .ident = "aworker_life_test", .log_cat = DAWORKER,
		.classes = AWORKER_IPC_CLASS_CONTROL, .pid = getpid(),
	};
	char fds[1024], why[256] = "", seen[8192], *text = NULL;
	const char *script;
	int fd = -1, snap = -1, inc = 0, i, l, rc;
	size_t len = 0;

	OSMO_STRLCPY_ARRAY(g_dir, getenv("AWORKER_LIFE_DIR"));
	list_fds(0, fds, sizeof(fds));		/* first of all: what was inherited? */
	for (i = 1; i + 1 < argc; i++) {
		if (!strcmp(argv[i], "--aworker-fd"))
			fd = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "--aworker-snapshot-fd"))
			snap = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "--aworker-incarnation"))
			inc = atoi(argv[i + 1]);
	}
	ctx = talloc_named_const(NULL, 0, "fake_worker");
	osmo_init_logging2(ctx, &test_log_info);
	rc = aworker_snapshot_read(ctx, snap, fd, &text, &len, why, sizeof(why));
	l = snprintf(seen, sizeof(seen), "argv");
	for (i = 1; i < argc; i++)
		l += snprintf(seen + l, sizeof(seen) - l, " %s", argv[i][0] == '-' || atoi(argv[i]) == 5 ? argv[i] : "N");
	snprintf(seen + l, sizeof(seen) - l, "\ninc %d\nfds %s\nsnapshot %s\n%s", inc, fds, rc ? why : "ok", text ? : "");
	put("seen", seen);
	if (rc < 0)
		return AWORKER_EXIT_CONFIG;

	script = get("script");
	fw.ignore_term = strstr(script, "ignore_term");
	fw.no_cs7 = strstr(script, "no_cs7");
	if (strstr(script, "other_cs7"))
		fw.cs7 = 5;
	if (strstr(script, "linger"))
		fw.linger_ms = 400;
	if (strstr(script, "exit_config"))
		return AWORKER_EXIT_CONFIG;

	signal(SIGTERM, fw_sigterm);
	signal(SIGUSR1, fw_sigusr1);
	signal(SIGPIPE, SIG_IGN);
	osmo_timer_setup(&fw.exit_timer, fw_exit_cb, NULL);
	/* on descriptor 3, for fw_sigusr1() */
	if (fd != 3) {
		OSMO_ASSERT(dup2(fd, 3) == 3);
		close(fd);
	}
	if (aworker_ipc_link_alloc(&fw.link, ctx, 3, &cfg, &fw_ops, NULL) < 0)
		return AWORKER_EXIT_LINK;
	while (1)
		osmo_select_main_ctx(0);
}

/***********************************************************************
 * The Supervisor's side
 ***********************************************************************/

static unsigned int n_ready, n_lost, n_health;

static void h_ready(void) { n_ready++; }
static void h_lost(void) { n_lost++; }
static void h_state(const struct aworker_ipc_msg *m) { }
static void h_health(void) { n_health++; }
static const struct aworker_sup_hooks hooks = {
	.worker_ready = h_ready, .worker_lost = h_lost, .rx_state = h_state, .worker_health = h_health,
};

static struct osmo_timer_list g_tick;
static unsigned long g_tick_last, g_tick_gap;

/* Wakes the event loop, and measures the longest time it stood still. */
static void tick_cb(void *data)
{
	unsigned long t = now_ms();
	if (g_tick_last)
		g_tick_gap = OSMO_MAX(g_tick_gap, t - g_tick_last);
	g_tick_last = t;
	osmo_timer_schedule(&g_tick, 0, 10000);
}

#define W (aworker_sup_worker())

#define RUN_UNTIL(cond, ms) do { \
		unsigned long _end = now_ms() + (ms); \
		while (!(cond) && now_ms() < _end) { \
			if (!osmo_select_main_ctx(1)) \
				usleep(1000); \
		} \
		CHECK(cond); \
	} while (0)

static char *cfg_text(unsigned int pc, const char *keys)
{
	return talloc_asprintf(ctx,
		"cs7 instance 0\n point-code 0.23.%u\n asp a 2905 0 m3ua\n  remote-ip 127.0.0.1\n"
		"a-worker\n cs7-instance 0\n supervisor-socket /nonexistent/s.sock\n restart-delay 1\n%s", pc, keys);
}

/* Read a configuration with these 'a-worker' keys and start the worker; script: how it behaves. */
static int start(const char *keys, const char *script)
{
	char *t = cfg_text(3, keys);
	struct aworker_cfg *c = aworker_cfg();
	char *argv[] = { (char *)"aworker_life_test", (char *)"-T", (char *)"-c", (char *)"x", (char *)"--log-level", (char *)"5",
			 NULL };

	/* what an earlier case set */
	talloc_free(c->supervisor_socket);
	*c = (struct aworker_cfg){
		.startup_timeout = AWORKER_STARTUP_TIMEOUT_DEFAULT, .restart_delay = AWORKER_RESTART_DELAY_DEFAULT,
		.restart_delay_max = AWORKER_RESTART_DELAY_MAX_DEFAULT, .stable_time = AWORKER_STABLE_TIME_DEFAULT,
		.max_restarts = AWORKER_MAX_RESTARTS_DEFAULT, .restart_window = AWORKER_RESTART_WINDOW_DEFAULT,
		.echo_interval = 3600, .echo_misses = AWORKER_ECHO_MISSES_DEFAULT,
	};
	put("osmo-bsc.cfg", t);
	talloc_free(t);
	put("script", script);
	unlink(in_dir("seen"));
	unlink(in_dir("end"));
	n_ready = n_lost = n_health = 0;
	OSMO_ASSERT(aworker_cfg_read_supervisor(in_dir("osmo-bsc.cfg")) == 0);
	aworker_sup_set_hooks(&hooks);
	aworker_sup_set_exec("aworker_life_test", ARRAY_SIZE(argv) - 1, argv);
	return aworker_sup_start(ctx);
}

static void stop(void)
{
	pid_t pid = W ? W->pid : 0;

	aworker_sup_stop();
	CHECK(!W);
	CHECK(!pid || kill(pid, 0) < 0);
}

static void start_ready(const char *keys, const char *script)
{
	CHECK(start(keys, script) == 0);
	RUN_UNTIL(W->state == AWORKER_ST_READY, 5000);
}

/***********************************************************************
 * The fake clock
 ***********************************************************************/

static void pump(void)
{
	int i;
	for (i = 0; i < 20; i++) {
		if (!osmo_select_main_ctx(1))
			usleep(500);
	}
}

static void clock_on(void)
{
	osmo_timer_del(&g_tick);
	osmo_gettimeofday_override = true;
	gettimeofday(&osmo_gettimeofday_override_time, NULL);
	osmo_clock_override_enable(CLOCK_MONOTONIC, true);
	clock_gettime(CLOCK_MONOTONIC, osmo_clock_override_gettimespec(CLOCK_MONOTONIC));
}

static void clock_off(void)
{
	osmo_gettimeofday_override = false;
	osmo_clock_override_enable(CLOCK_MONOTONIC, false);
	g_tick_last = 0;
	osmo_timer_schedule(&g_tick, 0, 10000);
}

static void advance_ms(unsigned long ms)
{
	osmo_gettimeofday_override_add(ms / 1000, (ms % 1000) * 1000);
	osmo_clock_override_add(CLOCK_MONOTONIC, ms / 1000, (ms % 1000) * 1000000);
	pump();
}

/* Kill the worker; once it is a zombie the life cycle collects it at once, at the current fake time. */
static void crash(void)
{
	pid_t pid = W->pid;

	CHECK(pid > 0 && kill(pid, SIGKILL) == 0);
	while (alive(pid))
		usleep(1000);
	RUN_UNTIL(W->state == AWORKER_ST_RESTARTING || W->state == AWORKER_ST_FAILED, 5000);
}

/* No start 1 ms before delay_s, exactly one at it. */
static bool starts_after(unsigned int delay_s)
{
	unsigned int forks = g_forks;

	if (W->state != AWORKER_ST_RESTARTING)
		return false;
	advance_ms(delay_s * 1000UL - 1);
	if (g_forks != forks)
		return false;
	advance_ms(1);
	return g_forks == forks + 1;
}

/* A round of the backoff: lost, restarted after delay_s, READY. */
static void round_of(unsigned int delay_s)
{
	crash();
	CHECK(starts_after(delay_s));
	RUN_UNTIL(W->state == AWORKER_ST_READY, 5000);
}

/***********************************************************************
 * The cases
 ***********************************************************************/

static void case_start(void)
{
	unsigned int n = list_fds(0, NULL, 0), i;
	int extra[300];
	pid_t pid;

	printf("L1: starting\n");
	for (i = 0; i < ARRAY_SIZE(extra); i++)
		extra[i] = open("/dev/null", O_RDONLY);	/* not close-on-exec */
	start_ready("", "");
	CHECK(n_ready == 1 && W->starts == 1 && W->cs7.e[0].primary_pc == 187);
	CHECK(strstr(get("seen"), "argv -T --log-level 5 --aworker-fd N --aworker-snapshot-fd N --aworker-incarnation N\n"));
	printf("  the worker saw: %.*s\n", (int)strcspn(get("seen"), "\n"), get("seen"));
	printf("  with 300 more descriptors open here, it held: %.*s\n", (int)strcspn(strstr(get("seen"), "fds "), "\n"),
	       strstr(get("seen"), "fds "));
	CHECK(strstr(get("seen"), "snapshot ok\n"));
	CHECK(strstr(get("seen"), "point-code 0.23.3\n asp a 2905 0 m3ua\n"));
	pid = W->pid;
	stop();
	CHECK(!strcmp(get("end"), "goodbye\n") && !alive(pid));
	printf("  stopped: it got GOODBYE and exited by itself, no signal\n");
	for (i = 0; i < ARRAY_SIZE(extra); i++)
		close(extra[i]);
	/* (one more: the executable, opened for as long as this program runs) */
	CHECK(list_fds(0, NULL, 0) == n + 1);

	g_fork_fails = true;
	CHECK(start("", "") == -EAGAIN && !W);
	g_fork_fails = false;
	CHECK(list_fds(0, NULL, 0) == n + 1);
	printf("  fork() fails: the start fails, nothing is left behind\n");
}

static void case_lost(void)
{
	unsigned long t0;
	pid_t pid;

	printf("L2: a worker that breaks its link but does not end\n");
	g_tick_last = g_tick_gap = 0;
	start_ready("", "ignore_term");
	pid = W->pid;
	kill(pid, SIGUSR1);
	RUN_UNTIL(n_lost == 1, 2000);
	t0 = now_ms();
	CHECK(W->state == AWORKER_ST_TERMINATING && W->pid == pid && alive(pid) && !W->link);
	CHECK(aworker_sup_reset() == -EBUSY);
	g_stuck_pid = pid;
	RUN_UNTIL(W->sigkill_sent, 3000);
	CHECK(now_ms() - t0 >= AWORKER_TERM_GRACE_MS - 50);
	printf("  taken down: SIGTERM, ignored; SIGKILL after the grace period\n");
	RUN_UNTIL(W->reap_stuck, 15000);
	CHECK(W->state == AWORKER_ST_TERMINATING && W->starts == 1);
	printf("  while it cannot be collected, it is reported as stuck and no other is started\n");
	g_stuck_pid = 0;
	RUN_UNTIL(W->state == AWORKER_ST_READY, 5000);
	CHECK(W->starts == 2 && W->pid != pid && !alive(pid) && n_ready == 2 && n_lost == 1);
	printf("  once collected, it is replaced (start 2)\n");
	CHECK(g_tick_gap < 500);
	printf("  the event loop was never blocked\n");

	unlink(in_dir("end"));
	pid = W->pid;
	put("script", "");
	kill(pid, SIGKILL);
	RUN_UNTIL(W->state == AWORKER_ST_READY && W->pid != pid, 5000);
	CHECK(W->starts == 3 && n_lost == 2);
	printf("  a crash: replaced (start 3)\n");
	stop();
}

/* Run fn in a child, and kill that once it reported its worker's pid. \returns the worker's pid. */
static pid_t orphan(void (*fn)(void))
{
	pid_t main_pid, worker = 0;
	int p[2];

	OSMO_ASSERT(pipe(p) == 0);
	fflush(stdout);
	main_pid = __real_fork();
	if (main_pid == 0) {
		fn();
		OSMO_ASSERT(write(p[1], &W->pid, sizeof(pid_t)) == sizeof(pid_t));
		while (1)
			osmo_select_main_ctx(0);
	}
	CHECK(read(p[0], &worker, sizeof(worker)) == sizeof(worker));
	kill(main_pid, SIGKILL);
	__real_waitpid(main_pid, NULL, 0);
	close(p[0]);
	close(p[1]);
	return worker;
}

static void o_ready(void)
{
	start_ready("", "");
}

static void o_race(void)
{
	g_prctl_delay_ms = 500;
	CHECK(start("", "") == 0);
}

static void case_sup_dies(void)
{
	pid_t pid;

	printf("L3: the Supervisor is SIGKILLed\n");
	pid = orphan(o_ready);
	CHECK(pid > 0);
	RUN_UNTIL(!alive(pid), 3000);
	printf("  the worker ends with it\n");
	unlink(in_dir("seen"));
	pid = orphan(o_race);
	RUN_UNTIL(!alive(pid), 3000);
	CHECK(!get("seen")[0]);
	printf("  also when it dies before the child could ask for that: the child ends before exec\n");
}

static void case_stop(void)
{
	unsigned long t0;
	unsigned int forks;

	printf("L4: stopping\n");
	start_ready("", "linger");
	usleep(300 * 1000);		/* its STATE waits unread */
	aworker_sup_set_hooks(NULL);	/* as aworker_session_stop() does */
	t0 = now_ms();
	stop();
	CHECK(!strcmp(get("end"), "goodbye\n") && now_ms() - t0 >= 390 && now_ms() - t0 < AWORKER_TERM_GRACE_MS);
	printf("  a worker that reports a detach just before and takes 400 ms to exit after GOODBYE is waited for, without a signal\n");

	CHECK(start("", "no_cs7 ignore_term") == 0);
	RUN_UNTIL(strstr(get("seen"), "snapshot ok"), 5000);
	pump();
	g_stuck_pid = 0;
	kill(W->pid, SIGSTOP);
	t0 = now_ms();
	stop();
	CHECK(now_ms() - t0 >= 2 * AWORKER_TERM_GRACE_MS - 100 && now_ms() - t0 < 5000);
	printf("  a stopped one is SIGKILLed after its grace periods: the wait is bounded\n");

	start_ready("", "");
	clock_on();
	crash();
	forks = g_forks;
	osmo_gettimeofday_override_add(5, 0);	/* the restart is overdue */
	clock_off();
	stop();
	CHECK(g_forks == forks);
	printf("  a restart that is due is not made any more\n");
	aworker_sup_stop();
	CHECK(aworker_sup_reset() == -ENODEV);
}

static void case_failed(void)
{
	unsigned int forks;

	printf("L5: failures a restart cannot fix\n");
	CHECK(start("", "exit_config") == 0);
	RUN_UNTIL(W->state == AWORKER_ST_FAILED, 5000);
	CHECK(W->fail_reason == AWORKER_FAIL_CONFIG && W->pid == 0);
	printf("  exit status 66: FAILED (%s): %s\n", aworker_fail_reason_name(W->fail_reason), W->fail_detail);
	forks = g_forks;
	clock_on();
	advance_ms(4000 * 1000);
	clock_off();
	CHECK(g_forks == forks && W->state == AWORKER_ST_FAILED);
	put("script", "");
	put("osmo-bsc.cfg", "changed\n");
	CHECK(aworker_sup_reset() == 0);
	RUN_UNTIL(W->state == AWORKER_ST_READY, 5000);
	CHECK(g_forks == forks + 1 && strstr(get("seen"), "point-code 0.23.3\n") && W->fail_reason == AWORKER_FAIL_NONE);
	CHECK(aworker_sup_reset() == -EBUSY);
	printf("  it stays so until reset, which starts it once, from the snapshot (the file was changed meanwhile)\n");
	stop();

	CHECK(start("", "other_cs7") == 0);
	RUN_UNTIL(W->state == AWORKER_ST_FAILED, 5000);
	CHECK(W->fail_reason == AWORKER_FAIL_OWNERSHIP && n_ready == 0);
	printf("  another cs7 instance: FAILED (%s): %s\n", aworker_fail_reason_name(W->fail_reason), W->fail_detail);
	stop();
}

static void case_backoff(void)
{
	printf("L6: restart backoff ('restart-delay 1', 'restart-delay-max 5', 'stable-time 60')\n");
	start_ready(" restart-delay-max 5\n max-restarts 32 window 300\n", "");
	clock_on();
	round_of(1);
	round_of(2);
	round_of(4);
	round_of(5);
	round_of(5);
	printf("  1, 2, 4, 5, 5 s: no start 1 ms before, exactly one at the delay\n");
	advance_ms(59999);
	crash();
	CHECK(W->restart_delay_s == 5 && starts_after(5));
	RUN_UNTIL(W->state == AWORKER_ST_READY, 5000);
	advance_ms(60000);
	round_of(1);
	round_of(2);
	printf("  READY for 59.999 s before the loss: goes on; for 60 s: starts over\n");
	clock_off();
	stop();
}

static void case_limit(void)
{
	unsigned int forks;

	printf("L7: 'max-restarts 3 window 100'\n");
	start_ready(" max-restarts 3 window 100\n", "");
	clock_on();
	round_of(1);
	round_of(2);
	crash();
	CHECK(W->state == AWORKER_ST_FAILED && W->fail_reason == AWORKER_FAIL_RESTART_LIMIT);
	printf("  the loss that would be the third restart: FAILED (%s): %.100s...\n",
	       aworker_fail_reason_name(W->fail_reason), W->fail_detail);
	forks = g_forks;
	advance_ms(1000 * 1000);
	CHECK(g_forks == forks);
	CHECK(aworker_sup_reset() == 0);
	RUN_UNTIL(W->state == AWORKER_ST_READY, 5000);
	round_of(1);
	round_of(2);
	printf("  a reset forgets the restarts and the backoff\n");
	/* the restarts were recorded 0 and 1 s after this reset, i.e. 3 and 2 s ago */
	advance_ms(100 * 1000 - 3000 - 1);
	crash();
	CHECK(W->state == AWORKER_ST_FAILED);
	CHECK(aworker_sup_reset() == 0);
	RUN_UNTIL(W->state == AWORKER_ST_READY, 5000);
	round_of(1);
	round_of(2);
	advance_ms(100 * 1000 - 3000);
	crash();
	CHECK(W->state == AWORKER_ST_RESTARTING);
	printf("  a restart counts for 100 s: after 99.999 s it still does, after 100 s it does not\n");
	clock_off();
	stop();

	start_ready(" max-restarts 1 window 100\n", "");
	crash();
	CHECK(W->state == AWORKER_ST_FAILED);
	printf("  'max-restarts 1': none at all\n");
	stop();
}

static void case_startup_timeout(void)
{
	pid_t pid;

	printf("L8: 'startup-timeout 30'\n");
	CHECK(start(" startup-timeout 30\n", "no_cs7") == 0);
	pid = W->pid;
	clock_on();
	/* its process is up, the handshake done */
	RUN_UNTIL(aworker_ipc_link_get_state(W->link) == AWORKER_IPC_LINK_READY, 5000);
	advance_ms(29999);
	CHECK(W->state == AWORKER_ST_STARTING && W->pid == pid);
	advance_ms(1);
	CHECK(n_lost == 1 && !strcmp(W->lost_reason, "startup timeout"));
	printf("  a worker that never reports its cs7 instance is lost at 30 s, not 1 ms earlier\n");
	put("script", "");
	while (alive(pid))
		usleep(1000);
	while (W->state == AWORKER_ST_TERMINATING)
		advance_ms(50);
	RUN_UNTIL(W->state == AWORKER_ST_RESTARTING, 1000);
	CHECK(starts_after(1));
	RUN_UNTIL(W->state == AWORKER_ST_READY, 5000);
	advance_ms(100 * 1000);
	CHECK(W->state == AWORKER_ST_READY && W->starts == 2);
	printf("  its replacement, READY, is not timed out\n");
	clock_off();
	stop();
}

static void case_echo(void)
{
	unsigned long t0, t;
	pid_t pid;

	printf("L9: worker ECHO ('echo-interval 1', 'echo-misses 3')\n");
	start_ready(" echo-interval 1\n", "");
	RUN_UNTIL(W->echo_ok_at, 3000);
	CHECK(!W->suspect && n_health == 0);
	printf("  a healthy worker answers\n");
	/* This process stands still, the answer waits unread: nobody is blamed. */
	RUN_UNTIL(W->echo_outstanding, 2000);
	usleep(3500 * 1000);
	RUN_UNTIL(!W->echo_outstanding, 100);
	CHECK(!W->suspect && n_health == 0 && W->state == AWORKER_ST_READY);
	printf("  a stall of the Supervisor itself is not counted against it\n");
	g_tick_last = g_tick_gap = 0;

	pid = W->pid;
	kill(pid, SIGSTOP);
	t0 = now_ms();
	RUN_UNTIL(W->suspect, 3000);
	CHECK(now_ms() - t0 >= 900 && W->state == AWORKER_ST_READY && n_health == 1);
	kill(pid, SIGCONT);
	RUN_UNTIL(!W->suspect, 2000);
	CHECK(W->state == AWORKER_ST_READY && W->pid == pid && n_health == 2 && W->echo_misses == 0);
	printf("  stopped: SUSPECT; continued: not any more, the same process\n");

	kill(pid, SIGSTOP);
	t0 = now_ms();
	RUN_UNTIL(n_lost == 1, 6000);
	t = now_ms() - t0;
	CHECK(t >= 2900 && t <= 4600 && !strcmp(W->lost_reason, "liveness") && !W->suspect);
	RUN_UNTIL(W->state == AWORKER_ST_READY, 6000);
	CHECK(W->starts == 2 && !alive(pid));
	CHECK(g_tick_gap < 500);
	printf("  stopped for good: lost (liveness) after 3 to 4 intervals, killed, replaced\n");
	stop();
}

static void case_exe(char **argv)
{
	/* in a copy of this program, see main() */
	pid_t pid;
	int status;

	printf("L10: the executable is replaced while the Supervisor runs\n");
	fflush(stdout);
	pid = __real_fork();
	if (pid == 0) {
		char cmd[PATH_MAX + 100], exe[PATH_MAX];
		ssize_t l = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
		OSMO_ASSERT(l > 0);
		exe[l] = '\0';
		snprintf(cmd, sizeof(cmd), "cp '%s' '%s'", exe, in_dir("copy"));
		OSMO_ASSERT(system(cmd) == 0);
		execl(in_dir("copy"), in_dir("copy"), "--exe-test", (char *)NULL);
		_exit(99);
	}
	CHECK(__real_waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
	printf("  a restarted worker is still the original image\n");
}

static int exe_test(void)
{
	char exe[64], tgt[PATH_MAX];
	ssize_t l;
	pid_t pid;

	start_ready("", "");
	OSMO_ASSERT(unlink(in_dir("copy")) == 0);
	put("copy", "#!/bin/false\n");
	pid = W->pid;
	kill(pid, SIGKILL);
	RUN_UNTIL(W->state == AWORKER_ST_READY && W->pid != pid, 5000);
	snprintf(exe, sizeof(exe), "/proc/%d/exe", (int)W->pid);
	l = readlink(exe, tgt, sizeof(tgt) - 1);
	tgt[l > 0 ? l : 0] = '\0';
	CHECK(strstr(tgt, "/copy (deleted)"));
	stop();
	return failures ? 1 : 0;
}

static void case_snapshot(void)
{
	char path[64];
	int fd;
	pid_t pid;

	printf("L11: the configuration snapshot\n");
	start_ready("", "");
	snprintf(path, sizeof(path), "/proc/self/fd/%d", W->snap->fd);
	fd = open(path, O_RDWR | O_CLOEXEC);
	CHECK(fd < 0 || (pwrite(fd, "X", 1, 0) < 0 && errno == EPERM && ftruncate(fd, 0) < 0 && errno == EPERM));
	if (fd >= 0)
		close(fd);
	lseek(W->snap->fd, 0, SEEK_END);
	unlink(in_dir("osmo-bsc.cfg"));
	pid = W->pid;
	kill(pid, SIGKILL);
	RUN_UNTIL(W->state == AWORKER_ST_READY && W->pid != pid, 5000);
	CHECK(strstr(get("seen"), "snapshot ok\n") && strstr(get("seen"), "cs7 instance 0\n point-code 0.23.3\n"));
	printf("  sealed; a restart reads all of it, though the file is gone\n");
	stop();

	g_memfd_fails = true;
	start_ready("", "");
	g_memfd_fails = false;
	CHECK(W->snap->fallback && strstr(get("seen"), "snapshot ok\n"));
	printf("  no memfd: the unlinked fallback file does\n");
	/* what the same user can still do to that file */
	snprintf(path, sizeof(path), "/proc/self/fd/%d", W->snap->fd);
	CHECK(fchmod(W->snap->fd, 0600) == 0);
	fd = open(path, O_RDWR | O_CLOEXEC);
	CHECK(fd >= 0 && pwrite(fd, "X", 1, 0) == 1);
	close(fd);
	CHECK(fchmod(W->snap->fd, 0400) == 0);
	kill(W->pid, SIGKILL);
	RUN_UNTIL(W->state == AWORKER_ST_FAILED, 5000);
	CHECK(W->fail_reason == AWORKER_FAIL_CONFIG && W->starts == 1);
	printf("  changed: no worker is started from it any more, FAILED (%s)\n", aworker_fail_reason_name(W->fail_reason));
	CHECK(aworker_sup_reset() == 0 && W->state == AWORKER_ST_FAILED);
	stop();
}

int main(int argc, char **argv)
{
	static struct vty_app_info vty_info = { .name = "aworker_life_test", .go_parent_cb = osmo_ss7_vty_go_parent };
	bool exe = argc == 2 && !strcmp(argv[1], "--exe-test");
	char cmd[128];

	if (argc > 2)
		return fake_worker(argc, argv);

	ctx = talloc_named_const(NULL, 0, "aworker_life_test");
	msgb_talloc_ctx_init(ctx, 0);
	osmo_init_logging2(ctx, &test_log_info);
	log_set_print_filename2(osmo_stderr_target, LOG_FILENAME_NONE);
	log_set_use_color(osmo_stderr_target, 0);
	vty_info.tall_ctx = ctx;
	vty_init(&vty_info);
	logging_vty_add_cmds();
	OSMO_ASSERT(osmo_ss7_init() == 0);
	osmo_ss7_vty_init_asp(ctx);
	osmo_sccp_vty_init();
	aworker_vty_init(ctx);
	signal(SIGPIPE, SIG_IGN);
	setvbuf(stdout, NULL, _IOLBF, 0);
	osmo_timer_setup(&g_tick, tick_cb, NULL);
	osmo_timer_schedule(&g_tick, 0, 10000);

	if (exe) {
		OSMO_STRLCPY_ARRAY(g_dir, getenv("AWORKER_LIFE_DIR"));
		return exe_test();
	}
	OSMO_STRLCPY_ARRAY(g_dir, "/tmp/aworker_life.XXXXXX");
	OSMO_ASSERT(mkdtemp(g_dir));
	setenv("AWORKER_LIFE_DIR", g_dir, 1);

	case_start();
	case_lost();
	case_sup_dies();
	case_stop();
	case_failed();
	case_backoff();
	case_limit();
	case_startup_timeout();
	case_echo();
	case_exe(argv);
	case_snapshot();

	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_dir);
	if (system(cmd)) {}
	printf("%s\n", failures ? "FAILED" : "PASSED");
	return failures ? 1 : 0;
}
