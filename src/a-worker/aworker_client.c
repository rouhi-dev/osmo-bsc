/* osmo-bsc in supervisor mode: the session client towards the bsc-aworker Supervisor (S2-7; see aworker_client.h) */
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
#include <osmocom/vty/vty.h>

#include <osmocom/bsc/aworker_canon.h>
#include <osmocom/bsc/aworker_client.h>
#include <osmocom/bsc/aworker_ipc.h>
#include <osmocom/bsc/aworker_ipc_link.h>
#include <osmocom/bsc/aworker_log.h>
#include <osmocom/bsc/aworker_pool.h>
#include <osmocom/bsc/aworker_pool_internal.h>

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

static void retry_cb(void *data)
{
	connect_now();
}

/* The session (or the attempt) is over: every worker is unavailable; try again after the backoff. */
static void session_lost(const char *why)
{
	if (g_c.state == C_ACTIVE)
		LOGC(LOGL_ERROR, "session %u lost: %s; every worker is unavailable until the next session\n",
		     g_c.session_id, why);
	osmo_timer_del(&g_c.echo_timer);
	if (g_c.link) {
		aworker_ipc_link_free(g_c.link);
		g_c.link = NULL;
	}
	aworker_pool_client_all_down(why);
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
		/* SUP 9.2: logged only; the data links go to the workers directly and keep working. */
		LOGC(g_c.echo_misses >= aworker_pool_cfg()->session_echo_misses ? LOGL_ERROR : LOGL_NOTICE,
		     "the Supervisor did not answer ECHO %u (%u in a row); the workers' data links are not affected\n",
		     g_c.echo_token, g_c.echo_misses);
	} else if (aworker_ipc_enc_echo(g_c.ctx, &msg, false, ++g_c.echo_token) == 0) {
		/* Only one at a time: queued every interval, they would fill the transmit queue to a stopped Supervisor
		 * and close the link in the end -- and with it lose the workers, whose data links are fine. */
		if (aworker_ipc_link_send(g_c.link, msg, NULL) < 0)
			return;		/* the link closed: session_lost() ran */
		g_c.echo_outstanding = true;
	}
	osmo_timer_schedule(&g_c.echo_timer, aworker_pool_cfg()->session_echo_interval, 0);
}

static void handle_reject(const struct aworker_ipc_msg *m)
{
	char why[AWORKER_IPC_MAX_TEXT + 200];

	snprintf(why, sizeof(why), "the Supervisor refused the session: %s: %.*s",
		 aworker_ipc_reject_reason_name(m->u.session_reject.reason), m->text.len, (const char *)m->text.buf);
	switch (m->u.session_reject.reason) {
	case AWORKER_IPC_REJ_BUSY:
	case AWORKER_IPC_REJ_NO_SESSIONS:
		/* Transient: the last session is still closing, another BSC holds it, or the pool is stopping. */
		if (strncmp(g_c.last_refusal, why, sizeof(g_c.last_refusal) - 1))
			LOGC(LOGL_NOTICE, "%s; trying again\n", why);
		OSMO_STRLCPY_ARRAY(g_c.last_refusal, why);
		session_lost("refused (transient)");
		return;
	default:
		/* version, config-mismatch, bad-document: a global configuration error (D-S3). */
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
		if (m->u.session_accept.num_workers != aworker_pool_num_workers())
			LOGC(LOGL_ERROR, "the Supervisor runs %u worker(s), this configuration %u\n",
			     m->u.session_accept.num_workers, aworker_pool_num_workers());
		LOGC(LOGL_NOTICE, "session %u ACTIVE with the Supervisor (%u worker(s))\n", g_c.session_id,
		     m->u.session_accept.num_workers);
		osmo_timer_schedule(&g_c.echo_timer, aworker_pool_cfg()->session_echo_interval, 0);
		return;
	case AWORKER_IPC_MT_SESSION_REJECT:
		if (g_c.state != C_OPENING)
			break;
		handle_reject(m);
		return;
	case AWORKER_IPC_MT_WORKER_UP:
		if (g_c.state != C_ACTIVE || m->u.worker_up.session_id != g_c.session_id)
			break;
		aworker_pool_client_worker_up(m->u.worker_up.worker_idx, g_c.boot_nonce, m->u.worker_up.incarnation,
					      g_c.session_id, &m->u.worker_up.cs7, aworker_ipc_link_take_fd(link));
		return;
	case AWORKER_IPC_MT_WORKER_DOWN:
		if (g_c.state != C_ACTIVE || m->u.worker_down.session_id != g_c.session_id)
			break;
		snprintf(why, sizeof(why), "WORKER_DOWN (%s, incarnation %u)",
			 m->u.worker_down.reason == AWORKER_IPC_DOWN_LOST ? "lost"
			 : m->u.worker_down.reason == AWORKER_IPC_DOWN_DETACHED ? "detached" : "attach failed",
			 m->u.worker_down.incarnation);
		aworker_pool_client_worker_down(m->u.worker_down.worker_idx, why);
		return;
	case AWORKER_IPC_MT_WORKER_STATE:
		LOGC(LOGL_INFO, "worker %u: %s, incarnation %u, %s, liveness %s (%u ECHO(s) unanswered)\n",
		     m->u.worker_state.worker_idx, aworker_state_name(m->u.worker_state.pool_state),
		     m->u.worker_state.incarnation, aworker_ipc_attach_state_name(m->u.worker_state.attach),
		     aworker_ipc_health_name(m->u.worker_state.health), m->u.worker_state.echo_misses);
		aworker_pool_client_worker_health(m->u.worker_state.worker_idx, m->u.worker_state.incarnation,
						  m->u.worker_state.health == AWORKER_IPC_HEALTH_SUSPECT,
						  m->u.worker_state.echo_misses, (time_t)m->u.worker_state.echo_ok_at);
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
			 : m->u.session_close.reason == AWORKER_IPC_CC_SHUTDOWN ? "pool shutdown" : "closed");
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
	int rc;

	OSMO_ASSERT(!g_c.started);
	if (!aworker_pool_client_mode() || !aworker_pool_cfg()->supervisor_socket)
		return -EINVAL;
	g_c.ctx = talloc_named_const(ctx, 0, "aworker-client");
	g_c.path = talloc_strdup(g_c.ctx, aworker_pool_cfg()->supervisor_socket);
	g_c.doc = aworker_pool_canon_document(g_c.ctx, &g_c.doc_len, why, sizeof(why));
	if (!g_c.doc) {
		LOGC(LOGL_FATAL, "no canonical configuration document: %s\n", why);
		return -EINVAL;
	}
	rc = aworker_pool_start_client(ctx);
	if (rc < 0)
		return rc;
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
			LOGC(LOGL_NOTICE, "session %u closed (SESSION_CLOSE); the workers stay with the Supervisor\n",
			     g_c.session_id);
		}
	}
	g_c.state = C_STOPPED;
	op_stop();
	if (g_c.link) {
		aworker_ipc_link_free(g_c.link);
		g_c.link = NULL;
	}
	/* Client mode: closes only our data links; no GOODBYE, no signal. */
	aworker_pool_stop();
	g_c.started = false;
}

/***********************************************************************
 * 'a-worker-pool reset worker N', forwarded (operator connection)
 ***********************************************************************/

static struct {
	struct aworker_ipc_link *link;
	uint16_t idx;
	bool sent;
} g_op;

static void op_ready_cb(struct aworker_ipc_link *link, const struct aworker_ipc_hello *peer)
{
	struct msgb *msg;

	if (aworker_ipc_enc_op_request(g_c.ctx, &msg, AWORKER_IPC_OP_RESET_WORKER, g_op.idx) == 0
	    && aworker_ipc_link_send(link, msg, NULL) == 0)
		g_op.sent = true;
	else
		aworker_ipc_link_close(link);
}

static void op_rx_cb(struct aworker_ipc_link *link, const struct aworker_ipc_msg *m)
{
	if (m->type == AWORKER_IPC_MT_OP_RESULT)
		LOGC(m->u.op_result.rc ? LOGL_ERROR : LOGL_NOTICE, "reset of worker %u, forwarded to the Supervisor: %s"
		     " (%.*s)\n", g_op.idx, m->u.op_result.rc ? strerror(-m->u.op_result.rc) : "done", m->text.len,
		     (const char *)m->text.buf);
	aworker_ipc_link_free(link);
	g_op.link = NULL;
}

static void op_closed_cb(struct aworker_ipc_link *link, const struct aworker_ipc_link_close_info *info)
{
	LOGC(LOGL_ERROR, "reset of worker %u, forwarded to the Supervisor: no answer (%s)\n", g_op.idx,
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

int aworker_client_forward_reset(unsigned int idx)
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
	g_op.idx = idx;
	g_op.sent = false;
	LOGC(LOGL_NOTICE, "reset of worker %u forwarded to the Supervisor\n", idx);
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
	if (!g_c.started)
		return;
	vty_out(vty, "Supervisor mode: socket %s, session %s", g_c.path, get_value_string(cstate_names, g_c.state));
	if (g_c.state == C_ACTIVE)
		vty_out(vty, " (id %u)", g_c.session_id);
	vty_out(vty, ", sessions so far %u%s", g_c.sessions, VTY_NEWLINE);
	if (g_c.last_refusal[0] && g_c.state != C_ACTIVE)
		vty_out(vty, " last refusal: %s%s", g_c.last_refusal, VTY_NEWLINE);
}
