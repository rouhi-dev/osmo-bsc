/* osmo-bsc's session client towards the bsc-aworker Supervisor (see aworker_client.h) */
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

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <linux/memfd.h>

#include <osmocom/core/logging.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/select.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/timer.h>
#include <osmocom/core/utils.h>
#include <osmocom/sigtran/osmo_ss7.h>
#include <osmocom/vty/vty.h>

#include <osmocom/bsc/aworker_canon.h>
#include <osmocom/bsc/aworker_cfg.h>
#include <osmocom/bsc/aworker_client.h>
#include <osmocom/bsc/aworker_ipc.h>
#include <osmocom/bsc/aworker_ipc_link.h>
#include <osmocom/bsc/aworker_log.h>
#include <osmocom/bsc/aworker_sup.h>

#ifndef F_ADD_SEALS
#define F_ADD_SEALS	1033
#define F_SEAL_SEAL	0x0001
#define F_SEAL_SHRINK	0x0002
#define F_SEAL_GROW	0x0004
#define F_SEAL_WRITE	0x0008
#endif

#define FLUSH_MS	500

enum cstate {
	C_DISCONNECTED,		/* waiting for the next attempt */
	C_CONNECTING,		/* connected, HELLO exchange */
	C_OPENING,		/* SESSION_OPEN sent */
	C_ACTIVE,		/* SESSION_ACCEPT received */
	C_STOPPED,
};

static const struct value_string cstate_names[] = {
	{ C_DISCONNECTED, "DISCONNECTED" },
	{ C_CONNECTING, "CONNECTING" },
	{ C_OPENING, "OPENING" },
	{ C_ACTIVE, "ACTIVE" },
	{ C_STOPPED, "STOPPED" },
	{ 0, NULL }
};

static struct {
	void *ctx;
	bool started;
	enum cstate state;
	char *path;
	char *doc;
	size_t doc_len;
	struct aworker_ipc_link *link;
	struct osmo_timer_list retry_timer;
	unsigned int retry_ms;
	unsigned int attempts;		/* consecutive failed attempts (for the log) */
	struct osmo_timer_list echo_timer;
	uint32_t echo_token;
	bool echo_outstanding;
	unsigned int echo_misses;
	uint32_t session_id;
	uint64_t boot_nonce;
	unsigned int sessions;		/* sessions accepted so far */
	char last_refusal[160];
	void (*fatal_cb)(const char *why);
	const struct aworker_client_hooks *hooks;

	/* The worker, as this session knows it */
	struct aworker_ipc_link *data;	/* its data link, from WORKER_UP on */
	bool ready;			/* the data link's handshake is done and its cs7 instance is ours */
	uint32_t incarnation;
	struct aworker_ipc_cs7_info cs7;
	bool suspect;			/* as the Supervisor reported it last (WORKER_STATE) */
	unsigned int worker_echo_misses;
	time_t worker_echo_ok_at;
} g_c;

#define LOGC(lvl, fmt, args...) LOGPAW(lvl, "session client: " fmt, ## args)

static void connect_now(void);
static void op_stop(void);

void aworker_client_set_fatal_cb(void (*cb)(const char *why))
{
	g_c.fatal_cb = cb;
}

static void fatal(const char *why)
{
	LOGC(LOGL_FATAL, "%s. exiting.\n", why);
	if (g_c.fatal_cb) {
		g_c.fatal_cb(why);
		return;
	}
	fprintf(stderr, "%s: %s. exiting.\n", aworker_program_name, why);
	exit(1);
}

/***********************************************************************
 * The worker: its data link
 ***********************************************************************/

void aworker_client_set_hooks(const struct aworker_client_hooks *hooks)
{
	g_c.hooks = hooks;
}

struct aworker_ipc_link *aworker_client_link(void)
{
	return g_c.ready ? g_c.data : NULL;
}

bool aworker_client_cs7_info(uint32_t cs7_id, struct aworker_ipc_cs7_entry *out)
{
	if (!g_c.ready || g_c.cs7.e[0].cs7_id != cs7_id)
		return false;
	*out = g_c.cs7.e[0];
	return true;
}

/* The worker is not reachable any more. Every SCCP connection is torn down and the RESET FSMs start over: no SCCP operation
 * is ever replayed, whatever was in flight is treated as lost. */
static void worker_down(const char *why)
{
	bool was_ready = g_c.ready;

	if (!g_c.data)
		return;
	LOGC(LOGL_NOTICE, "the worker (incarnation %u) is not reachable any more: %s\n", g_c.incarnation, why);
	aworker_ipc_link_free(g_c.data);
	g_c.data = NULL;
	g_c.ready = false;
	if (was_ready && g_c.hooks)
		g_c.hooks->worker_lost();
}

static void d_ready_cb(struct aworker_ipc_link *link, const struct aworker_ipc_hello *peer)
{
	const struct aworker_ipc_cs7_entry *e = &g_c.cs7.e[0];

	/* The canonical documents agreed, so this cannot differ; if it does, nothing would ever be routed right. */
	if (g_c.cs7.count != 1 || e->cs7_id != aworker_cfg()->cs7_instance) {
		LOGC(LOGL_ERROR, "the worker owns %u cs7 instance(s), the first %u, not 'cs7-instance %u'; not using it\n",
		     g_c.cs7.count, e->cs7_id, aworker_cfg()->cs7_instance);
		aworker_ipc_link_close(link);
		return;
	}
	g_c.ready = true;
	LOGC(LOGL_NOTICE, "attached to the worker (incarnation %u): owns cs7 instance %u, point-code %u, %s, %u AS(s)\n",
	     g_c.incarnation, e->cs7_id, e->primary_pc, osmo_ss7_asp_protocol_name(e->asp_proto), e->num_as);
	if (g_c.hooks)
		g_c.hooks->worker_ready();
}

static void d_rx_cb(struct aworker_ipc_link *link, const struct aworker_ipc_msg *m)
{
	/* The link's class set admits USER_BIND_RESULT, SCU_UP and TX_FAILED only. */
	if (g_c.hooks)
		g_c.hooks->rx(m);
}

static void d_closed_cb(struct aworker_ipc_link *link, const struct aworker_ipc_link_close_info *info)
{
	char why[96];

	snprintf(why, sizeof(why), "data link closed: %s (%d)",
		 info->reason == AWORKER_IPC_CLOSE_PEER_EOF ? "EOF" : aworker_ipc_close_reason_name(info->reason), info->err);
	worker_down(why);
}

static const struct aworker_ipc_link_ops d_ops = {
	.ready_cb = d_ready_cb,
	.rx_cb = d_rx_cb,
	.closed_cb = d_closed_cb,
};

/* WORKER_UP: the worker is reachable over fd (taken in every case). It is used once the link's handshake completed, which
 * only this worker's end of this very session can do. */
static void worker_up(const struct aworker_ipc_msg *m, int fd)
{
	struct aworker_ipc_link_cfg cfg = {
		.role = AWORKER_IPC_ROLE_MAIN,
		.pid = (uint32_t)getpid(),
		.ident = aworker_program_name,
		.log_cat = aworker_log_cat,
		.classes = AWORKER_IPC_CLASS_DATA,
		.id = {
			.boot_nonce = g_c.boot_nonce,
			.incarnation = m->u.worker_up.incarnation,
			.session_id = g_c.session_id,
		},
	};
	int rc;

	if (m->u.worker_up.worker_idx != 0) {
		LOGC(LOGL_ERROR, "WORKER_UP for worker %u; there is only worker 0\n", m->u.worker_up.worker_idx);
		close(fd);
		return;
	}
	worker_down("replaced by a new WORKER_UP");
	rc = aworker_ipc_link_alloc(&g_c.data, g_c.ctx, fd, &cfg, &d_ops, NULL);
	if (rc < 0) {
		LOGC(LOGL_ERROR, "cannot set up the worker's data link: %s\n", strerror(-rc));
		close(fd);
		g_c.data = NULL;
		return;
	}
	g_c.incarnation = m->u.worker_up.incarnation;
	g_c.cs7 = m->u.worker_up.cs7;
	g_c.suspect = false;
	g_c.worker_echo_misses = 0;
	g_c.worker_echo_ok_at = 0;
	LOGC(LOGL_INFO, "WORKER_UP: incarnation %u, session %u; waiting for the data link\n", g_c.incarnation,
	     g_c.session_id);
}

/***********************************************************************
 * The session
 ***********************************************************************/

static void retry_cb(void *data)
{
	connect_now();
}

/* The session (or the attempt) is over: the worker is unavailable; try again after the backoff. */
static void session_lost(const char *why)
{
	if (g_c.state == C_ACTIVE)
		LOGC(LOGL_ERROR, "session %u lost: %s; the worker is unavailable until the next session\n",
		     g_c.session_id, why);
	osmo_timer_del(&g_c.echo_timer);
	if (g_c.link) {
		aworker_ipc_link_free(g_c.link);
		g_c.link = NULL;
	}
	worker_down(why);
	g_c.session_id = 0;
	if (g_c.state == C_STOPPED)
		return;
	g_c.state = C_DISCONNECTED;
	osmo_timer_schedule(&g_c.retry_timer, g_c.retry_ms / 1000, (g_c.retry_ms % 1000) * 1000);
	LOGC(LOGL_INFO, "next attempt in %u ms\n", g_c.retry_ms);
	g_c.retry_ms = OSMO_MIN(g_c.retry_ms * 2, AWORKER_CLIENT_RETRY_MAX_MS);
}

/* The canonical document in a sealed memfd (a fresh one per SESSION_OPEN: the link closes it once sent). */
static int doc_memfd(void)
{
	int fd = syscall(SYS_memfd_create, "aworker-canonical-config", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	size_t off = 0;

	if (fd < 0)
		return -errno;
	while (off < g_c.doc_len) {
		ssize_t w = write(fd, g_c.doc + off, g_c.doc_len - off);
		if (w <= 0) {
			close(fd);
			return -EIO;
		}
		off += w;
	}
	if (fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE) < 0) {
		int rc = -errno;
		close(fd);
		return rc;
	}
	return fd;
}

static void c_ready_cb(struct aworker_ipc_link *link, const struct aworker_ipc_hello *peer)
{
	struct msgb *msg;
	int fd, rc;

	fd = doc_memfd();
	if (fd < 0) {
		LOGC(LOGL_ERROR, "cannot make the document's memfd: %s\n", strerror(-fd));
		session_lost("no document");
		return;
	}
	rc = aworker_ipc_enc_session_open(g_c.ctx, &msg, AWORKER_IPC_SESSION_VERSION, g_c.doc_len);
	if (rc < 0) {
		close(fd);
		session_lost("cannot encode SESSION_OPEN");
		return;
	}
	rc = aworker_ipc_link_send_fd(link, msg, fd, NULL);
	if (rc < 0) {
		session_lost("cannot send SESSION_OPEN");
		return;
	}
	g_c.state = C_OPENING;
	LOGC(LOGL_INFO, "connected to the Supervisor (pid %u); SESSION_OPEN sent\n", peer->pid);
}

static void echo_timer_cb(void *data)
{
	struct msgb *msg;

	if (g_c.state != C_ACTIVE || !g_c.link)
		return;
	if (g_c.echo_outstanding) {
		g_c.echo_misses++;
		/* Logged only: the data link goes to the worker directly and keeps working. */
		LOGC(g_c.echo_misses >= aworker_cfg()->session_echo_misses ? LOGL_ERROR : LOGL_NOTICE,
		     "the Supervisor did not answer ECHO %u (%u in a row); the worker's data link is not affected\n",
		     g_c.echo_token, g_c.echo_misses);
	} else if (aworker_ipc_enc_echo(g_c.ctx, &msg, false, ++g_c.echo_token) == 0) {
		/* Only one at a time: queued every interval, they would fill the transmit queue to a stopped Supervisor
		 * and close the link in the end -- and with it lose the worker, whose data link is fine. */
		if (aworker_ipc_link_send(g_c.link, msg, NULL) < 0)
			return;		/* the link closed: session_lost() ran */
		g_c.echo_outstanding = true;
	}
	osmo_timer_schedule(&g_c.echo_timer, aworker_cfg()->session_echo_interval, 0);
}

static void handle_reject(const struct aworker_ipc_msg *m)
{
	char why[AWORKER_IPC_MAX_TEXT + 200];

	snprintf(why, sizeof(why), "the Supervisor refused the session: %s: %.*s",
		 aworker_ipc_reject_reason_name(m->u.session_reject.reason), m->text.len, (const char *)m->text.buf);
	switch (m->u.session_reject.reason) {
	case AWORKER_IPC_REJ_BUSY:
	case AWORKER_IPC_REJ_NO_SESSIONS:
		/* Transient: the last session is still closing, another BSC holds it, or the Supervisor is stopping. */
		if (strncmp(g_c.last_refusal, why, sizeof(g_c.last_refusal) - 1))
			LOGC(LOGL_NOTICE, "%s; trying again\n", why);
		OSMO_STRLCPY_ARRAY(g_c.last_refusal, why);
		session_lost("refused (transient)");
		return;
	default:
		/* version, config-mismatch, bad-document: a configuration error. */
		fatal(why);
		return;
	}
}

static void c_rx_cb(struct aworker_ipc_link *link, const struct aworker_ipc_msg *m)
{
	char why[96];

	switch (m->type) {
	case AWORKER_IPC_MT_SESSION_ACCEPT:
		if (g_c.state != C_OPENING)
			break;
		g_c.state = C_ACTIVE;
		g_c.session_id = m->u.session_accept.session_id;
		g_c.boot_nonce = m->u.session_accept.boot_nonce;
		g_c.sessions++;
		g_c.retry_ms = AWORKER_CLIENT_RETRY_MIN_MS;
		g_c.attempts = 0;
		g_c.last_refusal[0] = '\0';
		g_c.echo_outstanding = false;
		g_c.echo_misses = 0;
		LOGC(LOGL_NOTICE, "session %u ACTIVE with the Supervisor\n", g_c.session_id);
		osmo_timer_schedule(&g_c.echo_timer, aworker_cfg()->session_echo_interval, 0);
		return;
	case AWORKER_IPC_MT_SESSION_REJECT:
		if (g_c.state != C_OPENING)
			break;
		handle_reject(m);
		return;
	case AWORKER_IPC_MT_WORKER_UP:
		if (g_c.state != C_ACTIVE || m->u.worker_up.session_id != g_c.session_id)
			break;
		worker_up(m, aworker_ipc_link_take_fd(link));
		return;
	case AWORKER_IPC_MT_WORKER_DOWN:
		if (g_c.state != C_ACTIVE || m->u.worker_down.session_id != g_c.session_id)
			break;
		snprintf(why, sizeof(why), "WORKER_DOWN (%s, incarnation %u)",
			 m->u.worker_down.reason == AWORKER_IPC_DOWN_LOST ? "lost"
			 : m->u.worker_down.reason == AWORKER_IPC_DOWN_DETACHED ? "detached" : "attach failed",
			 m->u.worker_down.incarnation);
		worker_down(why);
		return;
	case AWORKER_IPC_MT_WORKER_STATE:
		LOGC(m->u.worker_state.health == AWORKER_IPC_HEALTH_SUSPECT ? LOGL_NOTICE : LOGL_INFO, "the worker: %s,"
		     " incarnation %u, %s, liveness %s (%u ECHO(s) unanswered)\n",
		     aworker_state_name(m->u.worker_state.pool_state), m->u.worker_state.incarnation,
		     aworker_ipc_attach_state_name(m->u.worker_state.attach),
		     aworker_ipc_health_name(m->u.worker_state.health), m->u.worker_state.echo_misses);
		if (m->u.worker_state.incarnation != g_c.incarnation)
			return;
		g_c.suspect = m->u.worker_state.health == AWORKER_IPC_HEALTH_SUSPECT;
		g_c.worker_echo_misses = m->u.worker_state.echo_misses;
		g_c.worker_echo_ok_at = (time_t)m->u.worker_state.echo_ok_at;
		return;
	case AWORKER_IPC_MT_ECHO_RSP:
		if (m->u.echo_token == g_c.echo_token && g_c.echo_outstanding) {
			if (g_c.echo_misses)
				LOGC(LOGL_NOTICE, "the Supervisor answers ECHO again\n");
			g_c.echo_outstanding = false;
			g_c.echo_misses = 0;
		}
		return;
	case AWORKER_IPC_MT_SESSION_CLOSE:
		snprintf(why, sizeof(why), "SESSION_CLOSE from the Supervisor (%s)",
			 m->u.session_close.reason == AWORKER_IPC_CC_FENCED ? "fenced"
			 : m->u.session_close.reason == AWORKER_IPC_CC_SHUTDOWN ? "shutdown" : "closed");
		session_lost(why);
		return;
	default:
		break;
	}
	LOGC(LOGL_ERROR, "unexpected %s in state %s; closing the session\n", aworker_ipc_msg_type_name(m->type),
	     get_value_string(cstate_names, g_c.state));
	session_lost("protocol violation");
}

static void c_closed_cb(struct aworker_ipc_link *link, const struct aworker_ipc_link_close_info *info)
{
	char why[96];

	snprintf(why, sizeof(why), "connection to the Supervisor: %s",
		 info->reason == AWORKER_IPC_CLOSE_PEER_EOF ? "EOF" : aworker_ipc_close_reason_name(info->reason));
	session_lost(why);
}

static const struct aworker_ipc_link_ops c_ops = {
	.ready_cb = c_ready_cb,
	.rx_cb = c_rx_cb,
	.closed_cb = c_closed_cb,
};

/* A connection to the Supervisor's socket. Never blocks: with the backlog of a stopped Supervisor full, a blocking
 * connect() would stop osmo-bsc's event loop until that one runs again; so it is -EAGAIN. \returns the socket or -errno. */
static int sup_connect(void)
{
	struct sockaddr_un sun = { .sun_family = AF_UNIX };
	int fd, rc;

	OSMO_STRLCPY_ARRAY(sun.sun_path, g_c.path);
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -errno;
	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
		rc = -errno;
		close(fd);
		return rc;
	}
	return fd;
}

static void connect_now(void)
{
	struct aworker_ipc_link_cfg cfg = {
		.role = AWORKER_IPC_ROLE_CLIENT,
		.worker_idx = 0,
		.pid = (uint32_t)getpid(),
		.ident = aworker_program_name,
		.log_cat = aworker_log_cat,
		.classes = AWORKER_IPC_CLASS_SESSION,
		.fd_passing = true,		/* WORKER_UP brings a descriptor */
	};
	int fd, rc;

	if (g_c.state == C_STOPPED)
		return;
	fd = sup_connect();
	if (fd < 0) {
		/* Logged when it starts failing and then every 10th time, not every attempt. */
		if (g_c.attempts++ % 10 == 0)
			LOGC(LOGL_NOTICE, "cannot connect to the Supervisor at %s: %s; trying again\n", g_c.path,
			     strerror(-fd));
		session_lost("no connection");
		return;
	}
	rc = aworker_ipc_link_alloc(&g_c.link, g_c.ctx, fd, &cfg, &c_ops, NULL);
	if (rc < 0) {
		close(fd);
		g_c.link = NULL;
		session_lost("cannot set up the link");
		return;
	}
	g_c.state = C_CONNECTING;
}

int aworker_client_start(void *ctx)
{
	char why[256];

	OSMO_ASSERT(!g_c.started);
	if (!aworker_enabled() || !aworker_cfg()->supervisor_socket)
		return -EINVAL;
	g_c.ctx = talloc_named_const(ctx, 0, "aworker-client");
	g_c.path = talloc_strdup(g_c.ctx, aworker_cfg()->supervisor_socket);
	g_c.doc = aworker_cfg_canon_document(g_c.ctx, &g_c.doc_len, why, sizeof(why));
	if (!g_c.doc) {
		LOGC(LOGL_FATAL, "no canonical configuration document: %s\n", why);
		return -EINVAL;
	}
	osmo_timer_setup(&g_c.retry_timer, retry_cb, NULL);
	osmo_timer_setup(&g_c.echo_timer, echo_timer_cb, NULL);
	g_c.retry_ms = AWORKER_CLIENT_RETRY_MIN_MS;
	g_c.state = C_DISCONNECTED;
	g_c.started = true;
	LOGC(LOGL_NOTICE, "attaching to the Supervisor at %s\n", g_c.path);
	/* From the event loop, not from here: osmo-bsc daemonizes (-D) in between, and the Supervisor takes the process
	 * that connects (SO_PEERCRED) for the BSC. That must be the one that stays, or fencing would aim at a pid that
	 * is gone, or by then another process'. */
	osmo_timer_schedule(&g_c.retry_timer, 0, 0);
	return 0;
}

void aworker_client_stop(void)
{
	struct timespec t0, t;

	if (!g_c.started)
		return;
	osmo_timer_del(&g_c.retry_timer);
	osmo_timer_del(&g_c.echo_timer);
	if (g_c.link && g_c.state == C_ACTIVE) {
		struct msgb *msg;
		if (aworker_ipc_enc_session_close(g_c.ctx, &msg, AWORKER_IPC_CC_NORMAL) == 0
		    && aworker_ipc_link_send(g_c.link, msg, NULL) == 0) {
			/* written within a bounded time: the event loop has ended */
			struct aworker_ipc_link_stats st;
			osmo_clock_gettime(CLOCK_MONOTONIC, &t0);
			do {
				osmo_select_main(1);
				aworker_ipc_link_get_stats(g_c.link, &st);
				osmo_clock_gettime(CLOCK_MONOTONIC, &t);
			} while (g_c.link && st.state != AWORKER_IPC_LINK_CLOSED && st.last_written_seq != st.last_queued_seq
				 && (t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 < FLUSH_MS);
			LOGC(LOGL_NOTICE, "session %u closed (SESSION_CLOSE); the worker stays with the Supervisor\n",
			     g_c.session_id);
		}
	}
	g_c.state = C_STOPPED;
	op_stop();
	if (g_c.link) {
		aworker_ipc_link_free(g_c.link);
		g_c.link = NULL;
	}
	/* Only our data link ends: no GOODBYE, no signal, the worker is not ours. Nobody is told: osmo-bsc is exiting. */
	g_c.ready = false;
	aworker_ipc_link_free(g_c.data);
	g_c.data = NULL;
	g_c.started = false;
}

/***********************************************************************
 * 'a-worker reset', forwarded (operator connection)
 ***********************************************************************/

static struct {
	struct aworker_ipc_link *link;
} g_op;

static void op_ready_cb(struct aworker_ipc_link *link, const struct aworker_ipc_hello *peer)
{
	struct msgb *msg;

	if (aworker_ipc_enc_op_request(g_c.ctx, &msg, AWORKER_IPC_OP_RESET_WORKER, 0) < 0
	    || aworker_ipc_link_send(link, msg, NULL) < 0)
		aworker_ipc_link_close(link);
}

static void op_rx_cb(struct aworker_ipc_link *link, const struct aworker_ipc_msg *m)
{
	if (m->type == AWORKER_IPC_MT_OP_RESULT)
		LOGC(m->u.op_result.rc ? LOGL_ERROR : LOGL_NOTICE, "reset of the worker, forwarded to the Supervisor:"
		     " %s (%.*s)\n", m->u.op_result.rc ? strerror(-m->u.op_result.rc) : "done", m->text.len,
		     (const char *)m->text.buf);
	aworker_ipc_link_free(link);
	g_op.link = NULL;
}

static void op_closed_cb(struct aworker_ipc_link *link, const struct aworker_ipc_link_close_info *info)
{
	LOGC(LOGL_ERROR, "reset of the worker, forwarded to the Supervisor: no answer (%s)\n",
	     aworker_ipc_close_reason_name(info->reason));
	aworker_ipc_link_free(link);
	g_op.link = NULL;
}

static const struct aworker_ipc_link_ops op_ops = {
	.ready_cb = op_ready_cb,
	.rx_cb = op_rx_cb,
	.closed_cb = op_closed_cb,
};

static void op_stop(void)
{
	if (g_op.link) {
		aworker_ipc_link_free(g_op.link);
		g_op.link = NULL;
	}
}

int aworker_client_forward_reset(void)
{
	struct aworker_ipc_link_cfg cfg = {
		.role = AWORKER_IPC_ROLE_CLIENT,
		.pid = (uint32_t)getpid(),
		.ident = aworker_program_name,
		.log_cat = aworker_log_cat,
		.classes = AWORKER_IPC_CLASS_SESSION,
	};
	int fd, rc;

	if (!g_c.started || g_c.state == C_STOPPED)
		return -ENODEV;
	if (g_op.link)
		return -EBUSY;
	fd = sup_connect();
	if (fd < 0)
		return fd;
	rc = aworker_ipc_link_alloc(&g_op.link, g_c.ctx, fd, &cfg, &op_ops, NULL);
	if (rc < 0) {
		close(fd);
		g_op.link = NULL;
		return rc;
	}
	LOGC(LOGL_NOTICE, "reset of the worker forwarded to the Supervisor\n");
	return 0;
}

const char *aworker_client_state(unsigned int *session_id)
{
	if (session_id)
		*session_id = g_c.session_id;
	return get_value_string(cstate_names, g_c.started ? g_c.state : C_STOPPED);
}

void aworker_client_dump_vty(struct vty *vty)
{
	const struct aworker_ipc_cs7_entry *e = &g_c.cs7.e[0];
	struct aworker_ipc_link_stats st;

	if (!aworker_enabled()) {
		vty_out(vty, "A-worker: none configured (the SIGTRAN stack runs in the osmo-bsc process)%s", VTY_NEWLINE);
		return;
	}
	if (!g_c.started) {
		vty_out(vty, "A-worker: configured for cs7 instance %u, not started%s", aworker_cfg()->cs7_instance,
			VTY_NEWLINE);
		return;
	}
	vty_out(vty, "Supervisor: socket %s, session %s", g_c.path, get_value_string(cstate_names, g_c.state));
	if (g_c.state == C_ACTIVE)
		vty_out(vty, " (id %u)", g_c.session_id);
	vty_out(vty, ", sessions so far %u%s", g_c.sessions, VTY_NEWLINE);
	if (g_c.last_refusal[0] && g_c.state != C_ACTIVE)
		vty_out(vty, " last refusal: %s%s", g_c.last_refusal, VTY_NEWLINE);

	if (!g_c.data) {
		vty_out(vty, "A-worker: not attached%s", VTY_NEWLINE);
	} else {
		char last[64] = "none reported";

		if (g_c.worker_echo_ok_at) {
			struct tm tm;
			strftime(last, sizeof(last), "%Y-%m-%d %H:%M:%S", localtime_r(&g_c.worker_echo_ok_at, &tm));
		}
		vty_out(vty, "A-worker: %s, incarnation %u%s", g_c.ready ? "attached" : "attaching", g_c.incarnation,
			VTY_NEWLINE);
		vty_out(vty, " cs7 instance %u: point-code %u, %s, %u AS(s)%s", e->cs7_id, e->primary_pc,
			osmo_ss7_asp_protocol_name(e->asp_proto), e->num_as, VTY_NEWLINE);
		vty_out(vty, " liveness (as the Supervisor reported it): %s, %u ECHO(s) unanswered, last ECHO answer %s%s",
			g_c.suspect ? "SUSPECT" : "ok", g_c.worker_echo_misses, last, VTY_NEWLINE);
		aworker_ipc_link_get_stats(g_c.data, &st);
		vty_out(vty, " data link: rx %u records, tx %u queued / %u written%s", st.rx_records, st.tx_queued,
			st.tx_written, VTY_NEWLINE);
	}
	if (g_c.hooks)
		g_c.hooks->dump(vty);
}
