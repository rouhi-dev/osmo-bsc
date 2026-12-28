/* Tests of the A-worker's worker role: reading the configuration snapshot, reporting the cs7 instance */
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

/* W: the real aworker_run(), in a child process of its own, with this process as its Supervisor on the control link.
 *    What the child does is recorded through test-only wraps (-Wl,--wrap, see Makefile.am): whether the configuration
 *    was parsed at all, whether the snapshot descriptor was already closed then, and what exists afterwards (cs7
 *    instances, transport sockets) -- also when it exits (atexit()). Its transport is TCP to a port of this process
 *    on 127.0.0.1; nothing outside this host is contacted. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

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

#include <osmocom/bsc/aworker.h>
#include <osmocom/bsc/aworker_cfg.h>
#include <osmocom/bsc/aworker_cfg_view.h>
#include <osmocom/bsc/aworker_ipc.h>
#include <osmocom/bsc/aworker_ipc_link.h>
#include <osmocom/bsc/aworker_log.h>
#include <osmocom/bsc/aworker_snapshot.h>
#include <arpa/inet.h>

static void *ctx;
static char g_dir[256];
static unsigned int g_port2;
static unsigned int failures;

#define CHECK(exp) do { \
		if (!(exp)) { \
			printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #exp); \
			failures++; \
		} \
	} while (0)

static const struct log_info test_log_info = {
	.cat = osmo_bsc_categories,
	.num_cat = Debug_LastEntry,
};

static struct vty_app_info vty_info = {
	.name = "aworker_worker_test",
	.go_parent_cb = osmo_ss7_vty_go_parent,
};

static unsigned long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (unsigned long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static unsigned int free_port(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t l = sizeof(a);
	int fd = socket(AF_INET, SOCK_STREAM, 0);

	OSMO_ASSERT(fd >= 0);
	OSMO_ASSERT(bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0);
	OSMO_ASSERT(getsockname(fd, (struct sockaddr *)&a, &l) == 0);
	close(fd);
	return ntohs(a.sin_port);
}

/* Text with every "@Q" replaced by g_port2 (talloc'ed). */
static char *ports(const char *text)
{
	char *out = talloc_strdup(ctx, "");
	const char *s;

	for (s = text; *s; s++) {
		if (s[0] == '@' && s[1] == 'Q') {
			out = talloc_asprintf_append_buffer(out, "%u", g_port2);
			s++;
		} else {
			out = talloc_strndup_append_buffer(out, s, 1);
		}
		OSMO_ASSERT(out);
	}
	return out;
}

/* TCP sockets of this process connected (or connecting) to g_port2: the transport of cs7 instance 1's ASP. With the
 * laboratory's libosmo-sigtran 2.2.1 a BSC (ASP role) cannot configure 'listen' (that came with 2.3.0), so the
 * evidence that a transport exists in exactly this process is its client socket; this test listens on g_port2 so
 * that the socket stays (listen_peer()). The inherited listening socket itself (remote port 0) is not counted. */
static unsigned int count_own_transport_sockets(void)
{
	static const char *const tables[] = { "/proc/self/net/tcp", "/proc/self/net/tcp6" };
	unsigned long inodes[256];
	unsigned int n_inodes = 0, count = 0, t;
	struct dirent *de;
	DIR *d = opendir("/proc/self/fd");

	OSMO_ASSERT(d);
	while ((de = readdir(d)) && n_inodes < ARRAY_SIZE(inodes)) {
		char p[300], target[64];
		ssize_t l;
		snprintf(p, sizeof(p), "/proc/self/fd/%s", de->d_name);
		l = readlink(p, target, sizeof(target) - 1);
		if (l <= 0)
			continue;
		target[l] = '\0';
		if (!strncmp(target, "socket:[", 8))
			inodes[n_inodes++] = strtoul(target + 8, NULL, 10);
	}
	closedir(d);
	for (t = 0; t < ARRAY_SIZE(tables); t++) {
		char line[512];
		FILE *f = fopen(tables[t], "r");
		if (!f)
			continue;
		while (fgets(line, sizeof(line), f)) {
			char rem[64], st[8], *colon;
			unsigned long inode;
			unsigned int i;
			if (sscanf(line, " %*s %*s %63s %7s %*s %*s %*s %*s %*s %lu", rem, st, &inode) != 3
			    || !strcmp(st, "0A") || !(colon = strchr(rem, ':')) || strtoul(colon + 1, NULL, 16) != g_port2)
				continue;
			for (i = 0; i < n_inodes; i++)
				count += inodes[i] == inode;
		}
		fclose(f);
	}
	return count;
}

/* The M3UA peer of cs7 instance 1's ASP: a listening TCP socket on 127.0.0.1:g_port2 for the whole test (never
 * accepted: the kernel completes the connection, which is all the count needs). */
static void listen_peer(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(g_port2),
				 .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;

	OSMO_ASSERT(fd >= 0);
	OSMO_ASSERT(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
	OSMO_ASSERT(bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(fd, 64) == 0);
}

/***********************************************************************
 * The child's side: what it did, recorded through wraps and atexit()
 ***********************************************************************/

static struct {
	int report_fd;		/* pipe to the parent */
	int snap_fd;		/* the snapshot descriptor the child was given */
	bool snap_known;	/* snap_dev / snap_ino: the file it referred to (if it was open) */
	dev_t snap_dev;
	ino_t snap_ino;
	unsigned int parses;
} g_child;

static unsigned int cs7_instances(void)
{
	unsigned int n = 0, i;
	for (i = 0; i < AWORKER_CFG_VIEW_MAX_CS7; i++)
		n += osmo_ss7_instance_find(i) != NULL;
	return n;
}

static void child_report(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void child_report(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0 && write(g_child.report_fd, buf, OSMO_MIN((size_t)n, sizeof(buf) - 1)) < 0) {}
}

/* Whether the snapshot descriptor is still open. By its file, not its number: once it is closed, its number may be
 * reused by any socket the worker opens. */
static const char *snap_state(void)
{
	struct stat st;

	if (fstat(g_child.snap_fd, &st) < 0)
		return "closed";
	return g_child.snap_known && st.st_dev == g_child.snap_dev && st.st_ino == g_child.snap_ino ? "OPEN" : "closed";
}

int __real_vty_read_config_filep(FILE *confp, void *priv);
int __wrap_vty_read_config_filep(FILE *confp, void *priv);
int __wrap_vty_read_config_filep(FILE *confp, void *priv)
{
	int rc;

	g_child.parses++;
	child_report("parse started; snapshot descriptor %s then\n", snap_state());
	rc = __real_vty_read_config_filep(confp, priv);
	child_report("parse result %d; afterwards: cs7 instances %u, instance-1 transport sockets %u\n", rc, cs7_instances(),
		     count_own_transport_sockets());
	return rc;
}

unsigned int __real_aworker_cfg_check_worker_view(const char *text, size_t len, struct aworker_cfg_problem *out,
						  unsigned int max);
unsigned int __wrap_aworker_cfg_check_worker_view(const char *text, size_t len, struct aworker_cfg_problem *out,
						  unsigned int max);
unsigned int __wrap_aworker_cfg_check_worker_view(const char *text, size_t len, struct aworker_cfg_problem *out,
						  unsigned int max)
{
	unsigned int n = __real_aworker_cfg_check_worker_view(text, len, out, max);
	child_report("view check: %u problem(s)\n", n);
	return n;
}

static void child_atexit(void)
{
	child_report("exit: parses %u; snapshot descriptor %s; cs7 instances %u; instance-1 transport sockets %u\n",
		     g_child.parses, snap_state(), cs7_instances(), count_own_transport_sockets());
}

/***********************************************************************
 * The parent's side: the Supervisor on the control link
 ***********************************************************************/

static struct {
	bool cs7_info;
	uint32_t cs7_id[4];
	unsigned int cs7_count;
	bool closed;
} g_main;

static void m_ready_cb(struct aworker_ipc_link *link, const struct aworker_ipc_hello *peer)
{
}

static void m_rx_cb(struct aworker_ipc_link *link, const struct aworker_ipc_msg *m)
{
	unsigned int i;

	if (m->type != AWORKER_IPC_MT_CS7_INFO)
		return;
	g_main.cs7_info = true;
	g_main.cs7_count = m->u.cs7_info.count;
	for (i = 0; i < m->u.cs7_info.count && i < ARRAY_SIZE(g_main.cs7_id); i++)
		g_main.cs7_id[i] = m->u.cs7_info.e[i].cs7_id;
}

static void m_closed_cb(struct aworker_ipc_link *link, const struct aworker_ipc_link_close_info *info)
{
	g_main.closed = true;
}

static const struct aworker_ipc_link_ops m_ops = {
	.ready_cb = m_ready_cb,
	.rx_cb = m_rx_cb,
	.closed_cb = m_closed_cb,
};

struct w_case {
	const char *label;
	const char *text;	/* the snapshot's contents */
	bool unsealed;		/* a memfd without seals instead of a snapshot */
	bool closed_fd;		/* a descriptor that is not open */
	unsigned int incarnation;	/* the worker's (aworker_incarnation) */
	unsigned int sup_incarnation;	/* what the Supervisor's HELLO asserts */
};

/* What the child reported, and how it ended. */
struct w_result {
	char report[4096];
	char log[16384];
	int exit_code;		/* -1: did not exit (killed) */
	bool cs7_info;
	unsigned int cs7_count;
	uint32_t cs7_id;
};

static void slurp_fd(int fd, char *out, size_t len)
{
	ssize_t n, got = 0;

	while (got < (ssize_t)len - 1 && (n = read(fd, out + got, len - 1 - got)) > 0)
		got += n;
	out[got] = '\0';
}

static void run_worker(const struct w_case *c, struct w_result *r)
{
	struct aworker_snapshot *s = NULL;
	struct aworker_ipc_link_cfg cfg = {
		.role = AWORKER_IPC_ROLE_MAIN,
		.ident = "aworker_worker_test",
		.log_cat = DAWORKER,
		.id = { .incarnation = c->sup_incarnation },
		.classes = AWORKER_IPC_CLASS_CONTROL,
	};
	struct aworker_ipc_link *link = NULL;
	char logpath[300];
	int sp[2], rp[2], snap_fd = -1, status, logfd;
	unsigned long end;
	bool goodbye_sent = false;
	pid_t pid;

	memset(r, 0, sizeof(*r));
	memset(&g_main, 0, sizeof(g_main));
	if (c->closed_fd) {
		snap_fd = dup(0);
		close(snap_fd);
	} else if (c->unsealed) {
		snap_fd = memfd_create("unsealed", MFD_CLOEXEC);
		OSMO_ASSERT(snap_fd >= 0 && write(snap_fd, c->text, strlen(c->text)) == (ssize_t)strlen(c->text));
	} else {
		OSMO_ASSERT(aworker_snapshot_create(ctx, 0, c->text, strlen(c->text), &s) == 0);
		snap_fd = s->fd;
	}
	OSMO_ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sp) == 0);
	OSMO_ASSERT(pipe2(rp, O_CLOEXEC) == 0);
	snprintf(logpath, sizeof(logpath), "%s/worker.log", g_dir);
	fflush(stdout);
	fflush(stderr);
	pid = fork();
	OSMO_ASSERT(pid >= 0);
	if (pid == 0) {
		close(sp[0]);
		close(rp[0]);
		/* The worker's log goes to a file the parent reads afterwards. */
		logfd = open(logpath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
		OSMO_ASSERT(logfd >= 0 && dup2(logfd, 2) == 2);
		close(logfd);
		g_child.report_fd = rp[1];
		g_child.snap_fd = snap_fd;
		{
			struct stat st;
			g_child.snap_known = snap_fd >= 0 && fstat(snap_fd, &st) == 0;
			if (g_child.snap_known) {
				g_child.snap_dev = st.st_dev;
				g_child.snap_ino = st.st_ino;
			}
		}
		atexit(child_atexit);
		aworker_incarnation = c->incarnation;
		aworker_run(ctx, sp[1], snap_fd);
	}
	close(sp[1]);
	close(rp[1]);
	OSMO_ASSERT(aworker_ipc_link_alloc(&link, ctx, sp[0], &cfg, &m_ops, NULL) == 0);
	/* Until the worker reported its cs7 instances (then: GOODBYE) or ended; real time, bounded. */
	end = now_ms() + 15000;
	for (;;) {
		pid_t w = waitpid(pid, &status, WNOHANG);
		if (w == pid)
			break;
		if (now_ms() > end) {
			kill(pid, SIGKILL);
			OSMO_ASSERT(waitpid(pid, &status, 0) == pid);
			break;
		}
		if (g_main.cs7_info && !goodbye_sent && !g_main.closed) {
			struct msgb *msg;
			OSMO_ASSERT(aworker_ipc_enc_goodbye(ctx, &msg, AWORKER_IPC_GOODBYE_SHUTDOWN) == 0);
			aworker_ipc_link_send(link, msg, NULL);
			goodbye_sent = true;
		}
		osmo_select_main_ctx(1);
		usleep(1000);
	}
	r->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
	r->cs7_info = g_main.cs7_info;
	r->cs7_count = g_main.cs7_count;
	r->cs7_id = g_main.cs7_id[0];
	slurp_fd(rp[0], r->report, sizeof(r->report));
	close(rp[0]);
	logfd = open(logpath, O_RDONLY | O_CLOEXEC);
	if (logfd >= 0) {
		slurp_fd(logfd, r->log, sizeof(r->log));
		close(logfd);
	}
	aworker_ipc_link_free(link);
	if (c->unsealed)
		close(snap_fd);
	aworker_snapshot_close(s);
}

/* Run case c; print what happened (the child's report lines, the exit code, the Supervisor's view). */
static void w_case(const struct w_case *c, struct w_result *r)
{
	char *line, *save = NULL, rep[sizeof(r->report)];

	run_worker(c, r);
	printf("  %s:\n", c->label);
	osmo_strlcpy(rep, r->report, sizeof(rep));
	for (line = strtok_r(rep, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
		printf("    child: %s\n", line);
	if (r->cs7_info)
		printf("    Supervisor: CS7_INFO with %u cs7 instance(s), the first %u\n", r->cs7_count, r->cs7_id);
	else
		printf("    Supervisor: no CS7_INFO\n");
	printf("    exit code %d\n", r->exit_code);
}

/***********************************************************************
 * W: the real aworker_run() in a child, really parsed
 ***********************************************************************/

static const char *cfg_real =
	"log stderr\n"
	" logging level set-all notice\n"
	"line vty\n"
	" bind 127.0.0.1\n"
	"cs7 instance 0\n"
	" point-code 0.23.3\n"
	"cs7 instance 1\n"
	" point-code 0.23.4\n"
	" asp asp-a1 @Q 0 m3ua tcp\n"
	"  remote-ip 127.0.0.1\n"
	"  local-ip 127.0.0.1\n"
	"  role asp\n"
	"  transport-role client\n"
	"a-worker\n"
	" cs7-instance 1\n";

static char *view(void)
{
	struct aworker_cfg_model *m;
	char *text = ports(cfg_real), *v;

	OSMO_ASSERT(aworker_cfg_model_build_buf(ctx, "real", text, strlen(text), &m) == 0);
	v = aworker_cfg_model_view(ctx, m, AWORKER_CFG_VIEW_WORKER, NULL);
	OSMO_ASSERT(v);
	talloc_free(m);
	talloc_free(text);
	return v;
}

/* One case: expected exit code, whether its view may be parsed, and what its log must say. */
static void expect(struct w_case c, int exit_code, bool parsed, const char *log)
{
	struct w_result r;

	if (!c.incarnation)
		c.incarnation = c.sup_incarnation = 1;
	w_case(&c, &r);
	CHECK(r.exit_code == exit_code);
	CHECK((strstr(r.report, "parse started") != NULL) == parsed);
	CHECK(!strstr(r.report, "OPEN"));
	CHECK(r.cs7_info == (exit_code == AWORKER_EXIT_OK));
	CHECK(!r.cs7_info || (r.cs7_count == 1 && r.cs7_id == 1));
	/* what is refused before the parse has created nothing */
	CHECK(parsed || strstr(r.report, "cs7 instances 0; instance-1 transport sockets 0"));
	if (log && !strstr(r.log, log)) {
		printf("    log WITHOUT '%s':\n%s", log, r.log);
		failures++;
	}
}

static void part_w(void)
{
	char *v = view(), *t, *at;

	printf("W: the worker role, its view really parsed\n");
	expect((struct w_case){ .label = "the worker's view, sealed snapshot", .text = v }, AWORKER_EXIT_OK, true,
	       "aworker inc 1: A-worker starting: pid ");
	expect((struct w_case){ .label = "a memfd without seals", .text = v, .unsealed = true }, AWORKER_EXIT_CONFIG, false,
	       "configuration snapshot refused: ");
	expect((struct w_case){ .label = "a descriptor that is not open", .text = v, .closed_fd = true }, AWORKER_EXIT_CONFIG,
	       false, "configuration snapshot refused: ");
	t = talloc_asprintf(ctx, "%scs7 instance 0\n asp asp-x 2905 0 m3ua\n", v);
	expect((struct w_case){ .label = "another cs7 instance added", .text = t }, AWORKER_EXIT_CONFIG, false,
	       "cs7 instance 0 is not the worker's");
	talloc_free(t);
	t = talloc_asprintf(ctx, "%slog file %s/w.log\n", v, g_dir);
	expect((struct w_case){ .label = "a 'log file' added", .text = t }, AWORKER_EXIT_CONFIG, false, "never writes the BSC's log");
	talloc_free(t);
	t = talloc_asprintf(ctx, "%s exit\n", v);
	expect((struct w_case){ .label = "an 'exit' added", .text = t }, AWORKER_EXIT_CONFIG, false, "'exit' / 'end'");
	talloc_free(t);
	t = talloc_strdup(ctx, v);
	at = strstr(t, "  role asp\n");
	memcpy(at, "  rule", 6);
	expect((struct w_case){ .label = "a command the parser does not know", .text = t }, AWORKER_EXIT_CONFIG, true,
	       "cannot parse the configuration snapshot");
	talloc_free(t);
	t = talloc_strdup(ctx, v);
	at = strstr(t, " m3ua tcp\n");
	memcpy(at, " sua sctp\n", 10);
	expect((struct w_case){ .label = "SUA, which libosmo-sigtran cannot transmit", .text = t }, AWORKER_EXIT_CONFIG, true,
	       "is configured for SUA");
	talloc_free(t);
	expect((struct w_case){ .label = "incarnation 5, the Supervisor expects 5", .text = v, .incarnation = 5,
				.sup_incarnation = 5 }, AWORKER_EXIT_OK, true, "aworker inc 5: ");
	expect((struct w_case){ .label = "incarnation 5, the Supervisor expects 6", .text = v, .incarnation = 5,
				.sup_incarnation = 6 }, AWORKER_EXIT_LINK, true, NULL);
	talloc_free(v);
}

int main(int argc, char **argv)
{
	char cmd[300];

	ctx = talloc_named_const(NULL, 0, "aworker_worker_test");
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

	snprintf(g_dir, sizeof(g_dir), "%s/aworker_worker.XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
	OSMO_ASSERT(mkdtemp(g_dir));
	g_port2 = free_port();
	listen_peer();

	part_w();

	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_dir);
	if (system(cmd)) {}
	printf("%s\n", failures ? "FAILED" : "PASSED");
	return failures ? 1 : 0;
}
