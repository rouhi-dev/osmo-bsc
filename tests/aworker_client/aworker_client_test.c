/* osmo-bsc's session client (S2-7 stage 2) against the real bsc-aworker Supervisor and its real workers */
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

/* C: the client of libaworker (aworker_client.c), with the pool in client mode, as osmo-bsc runs it in supervisor
 * mode -- each in a process of its own (this program re-executed with --client), reading its configuration with
 * osmo-bsc's reader (aworker_pool_read_config()), with user hooks of its own that report every worker that becomes
 * READY or is lost and bind an SCCP user (SSN 254) over its data link. This process starts the real bsc-aworker
 * (argv[1]) and its workers, controls them, and checks what each client reports (its stdout) and what the Supervisor
 * says (STATUS through the operator channel). The workers' asps point at a free local port nobody listens on. */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/select.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/utils.h>
#include <osmocom/sigtran/osmo_ss7.h>
#include <osmocom/sigtran/sccp_sap.h>
#include <osmocom/vty/command.h>
#include <osmocom/vty/logging.h>
#include <osmocom/vty/vty.h>

#include <osmocom/bsc/aworker_client.h>
#include <osmocom/bsc/aworker_ipc.h>
#include <osmocom/bsc/aworker_ipc_link.h>
#include <osmocom/bsc/aworker_log.h>
#include <osmocom/bsc/aworker_pool.h>
#include <osmocom/bsc/aworker_pool_internal.h>
#include "../aworker_test_fds.h"

static void *ctx;
static unsigned int failures;
static const char *g_bin;
static char g_self[512];
static char g_dir[256];
static char g_sock[400];

#define CHECK(exp) do { \
		if (!(exp)) { \
			printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #exp); \
			fflush(stdout); \
			failures++; \
		} \
	} while (0)

static const struct log_info test_log_info = {
	.cat = osmo_bsc_categories,
	.num_cat = Debug_LastEntry,
};

static struct vty_app_info vty_info = {
	.name = "aworker_client_test",
	.go_parent_cb = osmo_ss7_vty_go_parent,
};

static unsigned int ms_since(const struct timespec *t0)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (t.tv_sec - t0->tv_sec) * 1000 + (t.tv_nsec - t0->tv_nsec) / 1000000;
}

#define WAIT_FOR(cond, ms) do { \
		struct timespec _t0; \
		clock_gettime(CLOCK_MONOTONIC, &_t0); \
		while (!(cond) && ms_since(&_t0) < (ms)) { \
			osmo_select_main(1); \
			usleep(1000); \
		} \
	} while (0)

static void pump_ms(unsigned int ms)
{
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	while (ms_since(&t0) < ms) {
		osmo_select_main(1);
		usleep(1000);
	}
}

static unsigned int free_port(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t l = sizeof(a);
	int fd = socket(AF_INET, SOCK_STREAM, 0);

	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) || getsockname(fd, (struct sockaddr *)&a, &l))
		abort();
	close(fd);
	return ntohs(a.sin_port);
}

static char *slurp(const char *path)
{
	static char buf[1 << 18];
	int fd = open(path, O_RDONLY);
	ssize_t n;

	buf[0] = '\0';
	if (fd < 0)
		return buf;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	buf[n > 0 ? n : 0] = '\0';
	return buf;
}

/* The configuration both read: an inline pool of two workers, 'mode supervisor'. extra: more pool lines. */
static void write_cfg(const char *path, unsigned int port, const char *extra)
{
	FILE *f = fopen(path, "w");

	OSMO_ASSERT(f);
	fprintf(f,
		"log stderr\n"
		" logging filter all 1\n"
		" logging color 0\n"
		" logging print category 1\n"
		" logging print file 0\n"
		" logging level set-all notice\n"
		" logging level aworker info\n"
		"cs7 instance 0\n"
		" point-code 0.23.3\n"
		" asp asp-w0 %u 0 m3ua tcp\n"
		"  remote-ip 127.0.0.1\n"
		"  local-ip 127.0.0.1\n"
		"  role asp\n"
		"  transport-role client\n"
		"cs7 instance 1\n"
		" point-code 0.23.4\n"
		" asp asp-w1 %u 0 m3ua tcp\n"
		"  remote-ip 127.0.0.1\n"
		"  local-ip 127.0.0.1\n"
		"  role asp\n"
		"  transport-role client\n"
		"a-worker-pool\n"
		" mode supervisor\n"
		" workers 2\n"
		" worker 0 cs7-instance 0\n"
		" worker 1 cs7-instance 1\n"
		" restart-delay 1\n"
		" supervisor-socket %s\n"
		" session-echo-interval 1\n"
		" detach-release-timeout-ms 0\n"
		"%s", port, port, g_sock, extra ? extra : "");
	OSMO_ASSERT(fclose(f) == 0);
}

/***********************************************************************
 * The client process (--client CFG SECONDS)
 ***********************************************************************/

static unsigned int g_ready_seen[2], g_lost_seen[2];

/* Report each worker that became READY (once per incarnation) and bind an SCCP user over its data link. */
static void h_worker_ready(struct aworker_pool *pool)
{
	unsigned int i;

	for (i = 0; i < pool->num && i < 2; i++) {
		struct aworker *w = pool->worker[i];
		struct msgb *msg;
		if (w->state != AWORKER_ST_READY || g_ready_seen[i] == w->starts)
			continue;
		g_ready_seen[i] = w->starts;
		printf("ready %u inc %u cs7 %u\n", i, w->starts, w->cs7.e[0].cs7_id);
		if (aworker_ipc_enc_user_bind(ctx, &msg, 100 + i, w->cs7.e[0].cs7_id, 254, "msc") == 0)
			aworker_ipc_link_send(w->link, msg, NULL);
	}
	fflush(stdout);
}

static void h_worker_lost(struct aworker *w)
{
	if (w->idx < 2) {
		g_lost_seen[w->idx]++;
		g_ready_seen[w->idx] = 0;
	}
	printf("lost %u\n", w->idx);
	fflush(stdout);
}

static void h_rx(struct aworker *w, const struct aworker_ipc_msg *m)
{
	if (m->type == AWORKER_IPC_MT_USER_BIND_RESULT)
		printf("bound %u result %u\n", w->idx, m->u.bind_result);
	fflush(stdout);
}

static void h_none(struct aworker_pool *pool)
{
}

static void h_dump(struct vty *vty, struct aworker_pool *pool)
{
}

static const struct aworker_pool_user_hooks hooks = {
	.worker_ready = h_worker_ready,
	.worker_lost = h_worker_lost,
	.rx = h_rx,
	.startup_report = h_none,
	.pool_stopped = h_none,
	.dump = h_dump,
};

static bool g_stop;

static void client_sig(int sig)
{
	g_stop = true;
}

/* Run the client for 'seconds' (or until SIGTERM), then stop it as osmo-bsc does at a planned stop. */
static int client_main(const char *cfg, unsigned int seconds)
{
	struct timespec t0;

	osmo_init_logging2(ctx, &test_log_info);
	log_set_print_filename2(osmo_stderr_target, LOG_FILENAME_NONE);
	log_set_use_color(osmo_stderr_target, 0);
	vty_info.tall_ctx = ctx;
	vty_init(&vty_info);
	logging_vty_add_cmds();
	OSMO_ASSERT(osmo_ss7_init() == 0);
	osmo_ss7_vty_init_asp(ctx);
	osmo_sccp_vty_init();
	aworker_pool_vty_init(ctx);
	osmo_init_ignore_signals();
	signal(SIGTERM, client_sig);

	/* As osmo-bsc reads it, then the rules of supervisor mode. */
	if (aworker_pool_prescan_config(cfg) < 0 || aworker_pool_read_config(cfg) < 0 || aworker_pool_client_check() < 0)
		return 3;
	aworker_pool_set_user_hooks(&hooks);
	if (aworker_client_start(ctx) < 0)
		return 4;
	printf("started\n");
	fflush(stdout);
	if (getenv("AWORKER_CLIENT_FORK")) {
		/* As osmo-bsc -D: the process that goes on is not the one that started the client. */
		pid_t pid = fork();
		int status;
		OSMO_ASSERT(pid >= 0);
		if (pid) {
			waitpid(pid, &status, 0);
			_exit(WIFEXITED(status) ? WEXITSTATUS(status) : 97);
		}
		prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
		printf("daemon pid %ld\n", (long)getpid());
		fflush(stdout);
	}
	clock_gettime(CLOCK_MONOTONIC, &t0);
	while (!g_stop && ms_since(&t0) < seconds * 1000)
		osmo_select_main(0);
	aworker_client_stop();
	printf("stopped\n");
	fflush(stdout);
	return 0;
}

/***********************************************************************
 * This process: the Supervisor and the clients
 ***********************************************************************/

struct proc {
	pid_t pid;
	char out[400];	/* stdout */
	char log[400];	/* stderr */
};

static void proc_start(struct proc *p, const char *tag, const char *const argv[])
{
	int fd;

	snprintf(p->out, sizeof(p->out), "%s/%s.out", g_dir, tag);
	snprintf(p->log, sizeof(p->log), "%s/%s.log", g_dir, tag);
	p->pid = fork();
	OSMO_ASSERT(p->pid >= 0);
	if (p->pid == 0) {
		prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
		fd = open(p->out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		dup2(fd, 1);
		fd = open(p->log, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		dup2(fd, 2);
		test_close_fds_from(3);
		execv(argv[0], (char **)argv);
		_exit(98);
	}
}

static int proc_wait(struct proc *p, unsigned int ms)
{
	int status = 0;
	pid_t r = 0;

	WAIT_FOR((r = waitpid(p->pid, &status, WNOHANG)) == p->pid, ms);
	if (r != p->pid) {
		kill(p->pid, SIGKILL);
		waitpid(p->pid, &status, 0);
		p->pid = 0;
		return -1;
	}
	p->pid = 0;
	return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static void sup_start(struct proc *p, const char *tag, const char *cfg)
{
	const char *argv[] = { g_bin, "-c", cfg, NULL };
	proc_start(p, tag, argv);
}

static void client_start(struct proc *p, const char *tag, const char *cfg, unsigned int seconds)
{
	char s[16];
	const char *argv[] = { g_self, "--client", cfg, s, NULL };
	snprintf(s, sizeof(s), "%u", seconds);
	proc_start(p, tag, argv);
}

static bool out_has(const struct proc *p, const char *text)
{
	return strstr(slurp(p->out), text) != NULL;
}

static unsigned int count_in(const char *path, const char *text)
{
	const char *b = slurp(path), *q;
	unsigned int n = 0;
	for (q = b; (q = strstr(q, text)); q++)
		n++;
	return n;
}

/* STATUS from the Supervisor (bsc-aworker --control). */
static const char *status(void)
{
	static char out[4096];
	char path[512];
	struct proc p;
	const char *argv[] = { g_bin, "--control", g_sock, "status", NULL };

	proc_start(&p, "status", argv);
	proc_wait(&p, 10000);
	snprintf(path, sizeof(path), "%s", p.out);
	snprintf(out, sizeof(out), "%s", slurp(path));
	return out;
}

static bool status_has(const char *text)
{
	return strstr(status(), text) != NULL;
}

static bool wait_status(const char *text, unsigned int ms)
{
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	while (ms_since(&t0) < ms) {
		if (status_has(text))
			return true;
		usleep(100000);
	}
	return false;
}

static bool wait_out(const struct proc *p, const char *text, unsigned int ms)
{
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	while (ms_since(&t0) < ms) {
		if (out_has(p, text))
			return true;
		usleep(50000);
	}
	return false;
}

/* The pid of worker idx, from STATUS. */
static long worker_pid(unsigned int idx)
{
	char key[32];
	const char *s = status(), *p;
	long pid = 0;

	snprintf(key, sizeof(key), "worker %u: ", idx);
	p = strstr(s, key);
	if (p && (p = strstr(p, ", pid ")))
		pid = atol(p + 6);
	return pid;
}

static void test_c(const char *cfg, unsigned int port)
{
	struct proc sup, c1, c2;
	char bad[400];
	long w0, w1, w0b, w1b;
	int rc;

	printf("C1: attach, bind over the data links, planned stop (SESSION_CLOSE, no GOODBYE)\n");
	sup_start(&sup, "sup1", cfg);
	CHECK(wait_status("worker 1: READY", 15000));
	w0 = worker_pid(0);
	w1 = worker_pid(1);
	client_start(&c1, "c1", cfg, 60);
	CHECK(wait_out(&c1, "bound 0 result 0", 10000) && wait_out(&c1, "bound 1 result 0", 10000));
	printf("  both workers READY over WORKER_UP (incarnation 1), an SCCP user bound in each: %s\n",
	       out_has(&c1, "ready 0 inc 1 cs7 0") && out_has(&c1, "ready 1 inc 1 cs7 1") ? "yes" : "NO");
	CHECK(out_has(&c1, "ready 0 inc 1 cs7 0") && out_has(&c1, "ready 1 inc 1 cs7 1"));
	CHECK(status_has("worker 0: READY") && strstr(status(), "attached session 1"));
	kill(c1.pid, SIGTERM);
	rc = proc_wait(&c1, 10000);
	CHECK(rc == 0 && out_has(&c1, "stopped"));
	CHECK(wait_status("session: CLOSED", 5000));
	CHECK(strstr(slurp(sup.log), "session 1: CLOSING (the BSC closed it)") != NULL);
	CHECK(worker_pid(0) == w0 && worker_pid(1) == w1);
	CHECK(strstr(slurp(sup.log), "GOODBYE") == NULL);
	printf("  stopped: the Supervisor saw SESSION_CLOSE; same worker processes, no GOODBYE: %s\n",
	       worker_pid(0) == w0 && worker_pid(1) == w1 ? "yes" : "NO");

	printf("C2: a second client while the first holds the session: busy, it keeps trying, and is admitted later\n");
	client_start(&c1, "c2a", cfg, 60);
	CHECK(wait_out(&c1, "bound 1 result 0", 10000));
	client_start(&c2, "c2b", cfg, 60);
	pump_ms(2500);
	printf("  second client: %s, still running: %s\n",
	       strstr(slurp(c2.log), "refused the session: busy") ? "refused (busy)" : "NOT refused",
	       kill(c2.pid, 0) == 0 ? "yes" : "NO");
	CHECK(strstr(slurp(c2.log), "refused the session: busy") && kill(c2.pid, 0) == 0 && !out_has(&c2, "ready"));
	kill(c1.pid, SIGTERM);
	CHECK(proc_wait(&c1, 10000) == 0);
	CHECK(wait_out(&c2, "bound 1 result 0", 15000));
	printf("  the first stops: the second is admitted: %s\n", out_has(&c2, "bound 1 result 0") ? "yes" : "NO");

	printf("C3: a worker is killed: only its users become unavailable, the replacement is attached\n");
	w1 = worker_pid(1);
	kill(w1, SIGKILL);
	CHECK(wait_out(&c2, "ready 1 inc 2", 15000));
	printf("  client: worker 1 lost and ready again with incarnation 2: %s; worker 0 lost: %s\n",
	       out_has(&c2, "lost 1") && out_has(&c2, "ready 1 inc 2") ? "yes" : "NO", out_has(&c2, "lost 0") ? "YES" : "no");
	CHECK(out_has(&c2, "lost 1") && !out_has(&c2, "lost 0"));
	{
		/* the replacement's user is bound again, over its new data link */
		struct timespec t0;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		while (count_in(c2.out, "bound 1 result 0") < 2 && ms_since(&t0) < 10000)
			usleep(50000);
		CHECK(count_in(c2.out, "bound 1 result 0") == 2 && count_in(c2.out, "bound 0 result 0") == 1);
	}

	printf("C4: the client is SIGKILLed: the workers stay (same processes), and a new client attaches to them\n");
	w0 = worker_pid(0);
	w1 = worker_pid(1);
	kill(c2.pid, SIGKILL);
	proc_wait(&c2, 5000);
	CHECK(wait_status("session: CLOSED", 5000));
	client_start(&c1, "c4", cfg, 60);
	CHECK(wait_out(&c1, "bound 0 result 0", 10000) && wait_out(&c1, "bound 1 result 0", 10000));
	w0b = worker_pid(0);
	w1b = worker_pid(1);
	printf("  same worker processes after the kill and the reattach: %s; the same incarnations (1, 2): %s\n",
	       w0 == w0b && w1 == w1b ? "yes" : "NO",
	       out_has(&c1, "ready 0 inc 1") && out_has(&c1, "ready 1 inc 2") ? "yes" : "NO");
	CHECK(w0 == w0b && w1 == w1b && out_has(&c1, "ready 0 inc 1") && out_has(&c1, "ready 1 inc 2"));

	printf("C5: the Supervisor is killed: every worker unavailable; a new Supervisor: the client attaches again\n");
	kill(sup.pid, SIGKILL);
	proc_wait(&sup, 5000);
	CHECK(wait_out(&c1, "lost 0", 5000) && wait_out(&c1, "lost 1", 5000));
	pump_ms(500);
	sup_start(&sup, "sup2", cfg);
	{
		/* the new pool starts with incarnation 1 again: wait for its binds (the second ones in this output) */
		struct timespec t0;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		while (count_in(c1.out, "bound 1 result 0") < 2 && ms_since(&t0) < 40000)
			usleep(100000);
	}
	printf("  reattached to the new Supervisor: %s\n", count_in(c1.out, "bound 1 result 0") >= 2 ? "yes" : "NO");
	CHECK(count_in(c1.out, "bound 0 result 0") >= 2 && count_in(c1.out, "bound 1 result 0") >= 2);

	printf("C6: pool shutdown by the operator: the client is told, loses the workers and keeps trying\n");
	{
		struct proc op;
		const char *argv[] = { g_bin, "--control", g_sock, "pool-shutdown", NULL };
		proc_start(&op, "op", argv);
		CHECK(proc_wait(&op, 10000) == 0);
	}
	CHECK(proc_wait(&sup, 15000) == 0);
	pump_ms(500);
	printf("  client: %s; still running: %s\n",
	       strstr(slurp(c1.log), "SESSION_CLOSE from the Supervisor (pool shutdown)") ? "SESSION_CLOSE (pool shutdown)"
	       : "NOT told", kill(c1.pid, 0) == 0 ? "yes" : "NO");
	CHECK(strstr(slurp(c1.log), "SESSION_CLOSE from the Supervisor (pool shutdown)") && kill(c1.pid, 0) == 0);
	kill(c1.pid, SIGTERM);
	CHECK(proc_wait(&c1, 10000) == 0);

	printf("C7: no Supervisor yet: the client keeps trying with the backoff and attaches once it is there\n");
	client_start(&c1, "c7", cfg, 60);
	pump_ms(2500);
	CHECK(!out_has(&c1, "ready") && kill(c1.pid, 0) == 0);
	sup_start(&sup, "sup3", cfg);
	CHECK(wait_out(&c1, "bound 1 result 0", 40000));
	printf("  attached after the Supervisor came: %s\n", out_has(&c1, "bound 1 result 0") ? "yes" : "NO");
	kill(c1.pid, SIGTERM);
	CHECK(proc_wait(&c1, 10000) == 0);

	printf("C9: the client goes on in a forked process (osmo-bsc -D): that one is the session's BSC\n");
	setenv("AWORKER_CLIENT_FORK", "1", 1);
	client_start(&c1, "c9", cfg, 60);
	unsetenv("AWORKER_CLIENT_FORK");
	CHECK(wait_out(&c1, "bound 1 result 0", 10000));
	{
		const char *d = strstr(slurp(c1.out), "daemon pid ");
		long dpid = d ? atol(d + 11) : 0;
		char want[64];

		snprintf(want, sizeof(want), "BSC pid %ld uid", dpid);
		printf("  the Supervisor names the forked process: %s, fencing %s\n", dpid && status_has(want) ? "yes" : "NO",
		       status_has("fencing available") ? "available" : "UNAVAILABLE");
		CHECK(dpid && status_has(want) && status_has("fencing available"));
		if (dpid)
			kill(dpid, SIGTERM);
	}
	CHECK(proc_wait(&c1, 10000) == 0);
	CHECK(wait_status("session: CLOSED", 5000));

	printf("C8: another configuration (restart-delay 2): refused config-mismatch, the client exits 1\n");
	snprintf(bad, sizeof(bad), "%s/bad.cfg", g_dir);
	write_cfg(bad, port, " restart-delay 2\n");
	client_start(&c1, "c8", bad, 30);
	rc = proc_wait(&c1, 15000);
	printf("  exit %d; %s\n", rc, strstr(slurp(c1.log), "refused the session: config-mismatch: line 8, part P")
	       ? "the reason names the differing line" : "NO reason");
	CHECK(rc == 1 && strstr(slurp(c1.log), "refused the session: config-mismatch: line 8, part P"));
	CHECK(status_has("session: CLOSED") || status_has("session: NONE"));

	kill(sup.pid, SIGTERM);
	CHECK(proc_wait(&sup, 15000) == 0);
}

/* A Supervisor that is stopped, its backlog full: connect() must not block the client. */
static void test_backlog(unsigned int port)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	char cfg[400], sock[400];
	struct proc c;
	int lfd, fd[8], rc;
	unsigned int i, n = 0;

	printf("C10: the socket's backlog is full: the client's event loop goes on\n");
	snprintf(sock, sizeof(sock), "%s", g_sock);
	snprintf(g_sock, sizeof(g_sock), "%s/full.sock", g_dir);
	snprintf(cfg, sizeof(cfg), "%s/full.cfg", g_dir);
	write_cfg(cfg, port, NULL);
	OSMO_STRLCPY_ARRAY(a.sun_path, g_sock);
	lfd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
	OSMO_ASSERT(lfd >= 0 && bind(lfd, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(lfd, 0) == 0);
	for (i = 0; i < ARRAY_SIZE(fd); i++) {
		fd[n] = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0);
		rc = connect(fd[n++], (struct sockaddr *)&a, sizeof(a));
		if (rc < 0)
			break;
	}
	OSMO_ASSERT(rc < 0 && errno == EAGAIN);
	client_start(&c, "c10", cfg, 60);
	CHECK(wait_out(&c, "started", 5000));
	pump_ms(500);
	kill(c.pid, SIGTERM);
	rc = proc_wait(&c, 5000);
	printf("  a planned stop is handled: %s\n", rc == 0 ? "yes" : "NO (blocked)");
	CHECK(rc == 0);
	while (n)
		close(fd[--n]);
	close(lfd);
	snprintf(g_sock, sizeof(g_sock), "%s", sock);
}

int main(int argc, char **argv)
{
	char cfg[400], cmd[600];
	unsigned int port;
	ssize_t n;

	ctx = talloc_named_const(NULL, 0, "aworker_client_test");
	msgb_talloc_ctx_init(ctx, 0);
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc == 4 && !strcmp(argv[1], "--client"))
		return client_main(argv[2], atoi(argv[3]));
	if (argc < 2) {
		fprintf(stderr, "usage: %s PATH-TO-bsc-aworker\n", argv[0]);
		return 2;
	}
	g_bin = argv[1];
	n = readlink("/proc/self/exe", g_self, sizeof(g_self) - 1);
	OSMO_ASSERT(n > 0);
	g_self[n] = '\0';
	signal(SIGPIPE, SIG_IGN);
	osmo_init_logging2(ctx, &test_log_info);
	log_set_log_level(osmo_stderr_target, LOGL_FATAL);

	snprintf(g_dir, sizeof(g_dir), "%s/aworker_client.XXXXXX",
		 getenv("TMPDIR") && strlen(getenv("TMPDIR")) <= 50 ? getenv("TMPDIR") : "/tmp");
	OSMO_ASSERT(mkdtemp(g_dir));
	snprintf(g_sock, sizeof(g_sock), "%s/s.sock", g_dir);
	snprintf(cfg, sizeof(cfg), "%s/osmo-bsc.cfg", g_dir);
	port = free_port();
	write_cfg(cfg, port, NULL);

	test_c(cfg, port);
	test_backlog(port);

	if (!failures) {
		snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_dir);
		if (system(cmd)) {}
	} else {
		printf("logs kept in %s\n", g_dir);
	}
	printf("%s\n", failures ? "FAILED" : "PASSED");
	return failures ? 1 : 0;
}
