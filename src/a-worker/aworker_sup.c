/* A-worker: the life cycle of the one worker process, in the Supervisor (see aworker_sup.h) */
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

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <osmocom/core/logging.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/select.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/timer.h>
#include <osmocom/core/utils.h>
#include <osmocom/sigtran/osmo_ss7.h>

#include <osmocom/bsc/aworker.h>
#include <osmocom/bsc/aworker_sup.h>

/* aworker_sup_stop() runs after the event loop has ended, so it may wait, but only this long after SIGKILL. */
#define STOP_KILL_WAIT_MS	2000
/* aworker_sup_stop(): how long to keep the event loop going for a queued GOODBYE to be written. */
#define STOP_FLUSH_MS		500
#define STOP_POLL_MS		20

extern char **environ;

static struct aworker *g_worker;
static const struct aworker_sup_hooks *g_hooks;

/* How a worker is started, see aworker_sup_set_exec(). */
static char *g_exec_path;
static char **g_exec_log_argv;		/*!< NULL terminated, talloc'ed under g_exec_path */
static unsigned int g_exec_log_argc;
static int g_exec_fd = -1;		/*!< the running executable; -1: not available, fall back to g_exec_path */

osmo_static_assert(AWORKER_ST_FAILED == AWORKER_IPC_POOL_STATE_MAX, aworker_ipc_state_max);

#define LOGW(w, lvl, fmt, args...) \
	LOGPAW(lvl, "aworker (pid %ld): " fmt, (long)((w)->pid ? : (w)->last_pid), ## args)

static const struct value_string state_names[] = {
	{ AWORKER_ST_STOPPED, "STOPPED" },
	{ AWORKER_ST_STARTING, "STARTING" },
	{ AWORKER_ST_READY, "READY" },
	{ AWORKER_ST_RESTARTING, "RESTARTING" },
	{ AWORKER_ST_TERMINATING, "TERMINATING" },
	{ AWORKER_ST_FAILED, "FAILED" },
	{ 0, NULL }
};

static const struct value_string fail_reason_names[] = {
	{ AWORKER_FAIL_NONE, "none" },
	{ AWORKER_FAIL_CONFIG, "config" },
	{ AWORKER_FAIL_OWNERSHIP, "ownership" },
	{ AWORKER_FAIL_RESTART_LIMIT, "restart-limit" },
	{ 0, NULL }
};

const char *aworker_state_name(enum aworker_state state)
{
	return get_value_string(state_names, state);
}

const char *aworker_fail_reason_name(enum aworker_fail_reason reason)
{
	return get_value_string(fail_reason_names, reason);
}

struct aworker *aworker_sup_worker(void)
{
	return g_worker;
}

void aworker_sup_set_hooks(const struct aworker_sup_hooks *hooks)
{
	g_hooks = hooks;
}

static int worker_spawn(struct aworker *w);
static void worker_lost(struct aworker *w, const char *why);

static unsigned int ms_since(const struct timespec *t)
{
	struct timespec now;
	long long ms;

	osmo_clock_gettime(CLOCK_MONOTONIC, &now);
	ms = (long long)(now.tv_sec - t->tv_sec) * 1000 + (now.tv_nsec - t->tv_nsec) / 1000000;
	return ms < 0 ? 0 : (ms > UINT_MAX ? UINT_MAX : (unsigned int)ms);
}

/***********************************************************************
 * Restart policy
 ***********************************************************************/

/* A failure that restarting cannot fix: keep the worker FAILED until the operator resets it. */
static void worker_fail(struct aworker *w, enum aworker_fail_reason reason, const char *detail)
{
	w->state = AWORKER_ST_FAILED;
	w->fail_reason = reason;
	osmo_strlcpy(w->fail_detail, detail, sizeof(w->fail_detail));
	w->failed_at = time(NULL);
	LOGW(w, LOGL_ERROR, "FAILED (%s): %s. It is not restarted. Fix the cause, then '%s --control %s reset-worker'.\n",
	     aworker_fail_reason_name(reason), w->fail_detail, aworker_program_name, w->cfg.supervisor_socket);
}

/* The delay before the restart after the step-th consecutive unplanned loss (step 0: the first): restart-delay * 2^step, at
 * most restart-delay-max, never less than restart-delay. A restart-delay of 0 stays 0. */
static unsigned int restart_delay_for(const struct aworker_cfg *cfg, unsigned int step)
{
	unsigned int cap = OSMO_MAX(cfg->restart_delay, cfg->restart_delay_max);
	unsigned int d = cfg->restart_delay;

	while (step-- && d && d < cap)
		d *= 2;
	return OSMO_MIN(d, cap);
}

/* Drop the recorded restarts that are restart-window seconds old or older (the oldest are first). */
static void restarts_expire(struct aworker *w)
{
	unsigned int i = 0;

	while (i < w->num_restart_at && ms_since(&w->restart_at[i]) >= (unsigned long long)w->cfg.restart_window * 1000)
		i++;
	memmove(&w->restart_at[0], &w->restart_at[i], (w->num_restart_at - i) * sizeof(w->restart_at[0]));
	w->num_restart_at -= i;
}

static void restart_in(struct aworker *w, unsigned int seconds)
{
	w->state = AWORKER_ST_RESTARTING;
	osmo_timer_schedule(&w->restart_timer, seconds, 0);
}

/* An unplanned loss, decided when the process is collected. */
static void worker_schedule_restart(struct aworker *w)
{
	const struct aworker_cfg *cfg = &w->cfg;

	restarts_expire(w);
	if (w->num_restart_at + 1 >= cfg->max_restarts) {
		char detail[sizeof(w->fail_detail)];

		/* The loss reason last and bounded: the limit is what the operator needs to see. */
		if (w->num_restart_at)
			snprintf(detail, sizeof(detail), "lost again after %u restarts within %u s (the first %u s ago):"
				 " restart %u would reach 'max-restarts %u window %u'; last loss: %.60s", w->num_restart_at,
				 cfg->restart_window, ms_since(&w->restart_at[0]) / 1000, w->num_restart_at + 1,
				 cfg->max_restarts, cfg->restart_window, w->lost_reason);
		else
			snprintf(detail, sizeof(detail), "lost: 'max-restarts %u window %u' allows no automatic restart;"
				 " last loss: %.60s", cfg->max_restarts, cfg->restart_window, w->lost_reason);
		worker_fail(w, AWORKER_FAIL_RESTART_LIMIT, detail);
		return;
	}
	OSMO_ASSERT(w->num_restart_at < ARRAY_SIZE(w->restart_at));
	osmo_clock_gettime(CLOCK_MONOTONIC, &w->restart_at[w->num_restart_at++]);

	if (w->stable_at_loss && w->backoff_step) {
		LOGW(w, LOGL_NOTICE, "it was READY for at least stable-time (%u s) before it was lost: the restart delay"
		     " starts over at restart-delay\n", cfg->stable_time);
		w->backoff_step = 0;
	}
	w->restart_delay_s = restart_delay_for(cfg, w->backoff_step);
	if (w->backoff_step < 32)
		w->backoff_step++;
	LOGW(w, LOGL_ERROR, "worker lost (%s); restarting in %u s (unplanned restart %u in a row)\n", w->lost_reason,
	     w->restart_delay_s, w->backoff_step);
	restart_in(w, w->restart_delay_s);
}

static void restart_timer_cb(void *data)
{
	struct aworker *w = data;
	unsigned int delay;

	LOGPAW(LOGL_NOTICE, "aworker: starting the worker again (start #%u)\n", w->starts + 1);
	if (worker_spawn(w) == 0 || w->state == AWORKER_ST_TERMINATING || w->state == AWORKER_ST_FAILED)
		return;
	/* There was no process (socketpair(), fork()): this is no loss of a running worker, so the backoff does not
	 * advance; at least 1 s, so that it is never a busy loop. */
	delay = OSMO_MAX(w->restart_delay_s, 1);
	LOGPAW(LOGL_ERROR, "aworker: start failed, retrying in %u s\n", delay);
	restart_in(w, delay);
}

/***********************************************************************
 * Taking the process down
 ***********************************************************************/

/* The process is gone and collected: only now may the worker be started again. */
static void worker_collected(struct aworker *w, int status, bool have_status)
{
	enum aworker_fail_reason fail = w->pending_fail;
	char detail[sizeof(w->fail_detail)];

	osmo_timer_del(&w->reap_timer);
	if (have_status && WIFEXITED(status))
		LOGW(w, WEXITSTATUS(status) == AWORKER_EXIT_OK ? LOGL_INFO : LOGL_NOTICE, "exited with status %u\n",
		     WEXITSTATUS(status));
	else if (have_status && WIFSIGNALED(status))
		LOGW(w, LOGL_ERROR, "killed by signal %u\n", WTERMSIG(status));
	w->last_pid = w->pid;
	w->pid = 0;
	w->sigkill_sent = false;
	w->reap_stuck = false;
	w->state = AWORKER_ST_STOPPED;
	w->pending_fail = AWORKER_FAIL_NONE;
	if (w->stopping)
		return;

	osmo_strlcpy(detail, w->fail_detail, sizeof(detail));
	if (have_status && WIFEXITED(status) && WEXITSTATUS(status) == AWORKER_EXIT_CONFIG) {
		fail = AWORKER_FAIL_CONFIG;
		snprintf(detail, sizeof(detail), "exited with status %u: it cannot use its configuration snapshot (its own"
			 " log says why)", AWORKER_EXIT_CONFIG);
	}
	if (fail != AWORKER_FAIL_NONE)
		worker_fail(w, fail, detail);
	else
		worker_schedule_restart(w);
}

/* One non-blocking look at the process. \returns true if it was collected (worker_collected() has run). */
static bool worker_try_collect(struct aworker *w)
{
	int status;
	pid_t rc = waitpid(w->pid, &status, WNOHANG);

	if (rc == w->pid) {
		worker_collected(w, status, true);
		return true;
	}
	if (rc < 0 && errno == ECHILD) {
		/* A child stays waitable until it is reaped, so for our own former child ECHILD means it is dead and
		 * was already reaped (e.g. by the kernel, if SIGCHLD is ignored). Its pid may already belong to another
		 * process: never look at or signal that pid again. */
		LOGW(w, LOGL_NOTICE, "process already reaped elsewhere (exit status unknown)\n");
		worker_collected(w, 0, false);
		return true;
	}
	if (rc < 0 && errno != EINTR)
		LOGW(w, LOGL_ERROR, "waitpid() failed: %s; will try again\n", strerror(errno));
	return false;
}

/* Poll the process, escalate to SIGKILL after the grace period, report it if it cannot be collected. The interval grows
 * from AWORKER_REAP_POLL_MS to AWORKER_REAP_POLL_MAX_MS. */
static void reap_timer_cb(void *data)
{
	struct aworker *w = data;
	unsigned int next;

	if (worker_try_collect(w))
		return;

	if (!w->sigkill_sent) {
		unsigned int elapsed = ms_since(&w->term_since);
		if (elapsed >= AWORKER_TERM_GRACE_MS) {
			LOGW(w, LOGL_ERROR, "did not exit %u ms after SIGTERM, sending SIGKILL\n", elapsed);
			kill(w->pid, SIGKILL);
			w->sigkill_sent = true;
			osmo_clock_gettime(CLOCK_MONOTONIC, &w->kill_since);
			w->reap_poll_ms = AWORKER_REAP_POLL_MS;
		}
	} else if (!w->reap_stuck && ms_since(&w->kill_since) >= AWORKER_REAP_STUCK_MS) {
		/* E.g. in uninterruptible sleep in the kernel. It cannot run any code of ours any more, but it is not
		 * gone either: keep it TERMINATING (so it is never started twice) and keep trying, less often. */
		w->reap_stuck = true;
		LOGW(w, LOGL_FATAL, "still not collected %u ms after SIGKILL (stuck in the kernel?); the worker is not"
		     " restarted until the process is gone\n", ms_since(&w->kill_since));
	}

	next = w->reap_poll_ms;
	if (!w->sigkill_sent) {
		/* Do not overshoot the grace period. */
		unsigned int elapsed = ms_since(&w->term_since);
		unsigned int left = elapsed < AWORKER_TERM_GRACE_MS ? AWORKER_TERM_GRACE_MS - elapsed : 1;
		next = OSMO_MIN(next, left);
	}
	w->reap_poll_ms = OSMO_MIN(w->reap_poll_ms * 2, AWORKER_REAP_POLL_MAX_MS);
	osmo_timer_schedule(&w->reap_timer, next / 1000, (next % 1000) * 1000);
}

/* Collect the process right away if it has already exited, otherwise SIGTERM it and let reap_timer_cb() collect it. */
static void worker_terminate(struct aworker *w)
{
	w->state = AWORKER_ST_TERMINATING;
	w->sigkill_sent = false;
	w->reap_stuck = false;
	if (worker_try_collect(w))
		return;

	kill(w->pid, SIGTERM);
	osmo_clock_gettime(CLOCK_MONOTONIC, &w->term_since);
	w->reap_poll_ms = AWORKER_REAP_POLL_MS;
	LOGW(w, LOGL_INFO, "SIGTERM sent; collecting the process in the background\n");
	osmo_timer_schedule(&w->reap_timer, 0, AWORKER_REAP_POLL_MS * 1000);
}

static void echo_stop(struct aworker *w)
{
	osmo_timer_del(&w->echo_timer);
	w->echo_outstanding = false;
	w->echo_misses = 0;
	w->suspect = false;
}

/* The worker is of no more use: drop its link, tell the session, and take the process down. */
static void worker_lost(struct aworker *w, const char *why)
{
	if (w->state != AWORKER_ST_STARTING && w->state != AWORKER_ST_READY)
		return;		/* being taken down already */

	osmo_timer_del(&w->start_timer);
	echo_stop(w);
	/* Stability ends with the loss, not with the collection of the process. */
	w->stable_at_loss = w->state == AWORKER_ST_READY && w->ready_seen
			    && ms_since(&w->ready_since) >= (unsigned long long)w->cfg.stable_time * 1000;
	aworker_ipc_link_free(w->link);
	w->link = NULL;
	memset(&w->cs7, 0, sizeof(w->cs7));
	osmo_strlcpy(w->lost_reason, why, sizeof(w->lost_reason));
	w->state = AWORKER_ST_TERMINATING;
	if (g_hooks)
		g_hooks->worker_lost();
	worker_terminate(w);
}

/***********************************************************************
 * Worker ECHO: liveness
 ***********************************************************************/

/* A worker that is alive but hung -- stopped, deadlocked, spinning -- exits nothing and closes no socket; the kernel even
 * keeps its SCTP association up. Only a request its event loop must answer finds it. */

static void echo_schedule(struct aworker *w)
{
	osmo_clock_gettime(CLOCK_MONOTONIC, &w->echo_sched);
	osmo_timer_schedule(&w->echo_timer, w->cfg.echo_interval, 0);
}

static void echo_timer_cb(void *data)
{
	struct aworker *w = data;
	const struct aworker_cfg *cfg = &w->cfg;
	unsigned int late = ms_since(&w->echo_sched);
	struct msgb *rec;

	/* A tick more than half an interval late means this process itself did not run (stopped, or its event loop
	 * blocked): the worker's answer may be waiting unread on the link -- libosmocore runs due timers before it
	 * reads descriptors. Such a tick blames nobody; the answer is read right after it. */
	if (late > cfg->echo_interval * 1500) {
		LOGW(w, LOGL_INFO, "ECHO tick %u ms late (this process was not running): not counted\n",
		     late - cfg->echo_interval * 1000);
		echo_schedule(w);
		return;
	}
	if (w->echo_outstanding) {
		w->echo_misses++;
		LOGW(w, LOGL_NOTICE, "ECHO %u unanswered: SUSPECT, %u in a row (lost after %u)\n", w->echo_token,
		     w->echo_misses, cfg->echo_misses);
		if (w->echo_misses >= cfg->echo_misses) {
			LOGW(w, LOGL_ERROR, "the worker is alive but not working: lost (liveness)\n");
			worker_lost(w, "liveness");
			return;
		}
		if (!w->suspect) {
			w->suspect = true;
			if (g_hooks)
				g_hooks->worker_health();
		}
	}
	if (aworker_ipc_enc_echo(w->ctx, &rec, false, w->echo_token + 1) < 0) {
		LOGW(w, LOGL_ERROR, "cannot encode ECHO_REQ\n");
	} else {
		w->echo_token++;
		w->echo_outstanding = true;
		if (aworker_ipc_link_send(w->link, rec, NULL) < 0)
			return;	/* the link closed: the worker is lost */
	}
	echo_schedule(w);
}

/* Only the answer to the outstanding ECHO counts. */
static void echo_rsp(struct aworker *w, uint32_t token)
{
	if (!w->echo_outstanding || token != w->echo_token) {
		LOGW(w, LOGL_INFO, "ECHO_RSP %u ignored (%s)\n", token,
		     w->echo_outstanding ? "not the outstanding ECHO" : "no ECHO outstanding");
		return;
	}
	w->echo_outstanding = false;
	w->echo_misses = 0;
	w->echo_ok_at = time(NULL);
	if (w->suspect) {
		w->suspect = false;
		LOGW(w, LOGL_NOTICE, "ECHO %u answered: no longer SUSPECT\n", token);
		if (g_hooks)
			g_hooks->worker_health();
	}
}

/***********************************************************************
 * The control link
 ***********************************************************************/

static void link_ready_cb(struct aworker_ipc_link *link, const struct aworker_ipc_hello *peer)
{
	struct aworker *w = aworker_ipc_link_get_priv(link);

	LOGW(w, LOGL_INFO, "IPC handshake complete (peer pid %u, ident '%s'); waiting for CS7_INFO\n", peer->pid,
	     peer->ident);
}

static void handle_cs7_info(struct aworker *w, const struct aworker_ipc_cs7_info *info)
{
	const struct aworker_ipc_cs7_entry *e = &info->e[0];

	if (w->state != AWORKER_ST_STARTING) {
		LOGW(w, LOGL_ERROR, "second CS7_INFO on the same link; closing link\n");
		aworker_ipc_link_close(w->link);
		return;
	}
	/* What the parse of its view made must be what the configuration gives it; a restart would do the same again. */
	if (info->count != 1 || e->cs7_id != w->cfg.cs7_instance) {
		snprintf(w->fail_detail, sizeof(w->fail_detail), "it reports %u cs7 instance(s), the first %u; configured is"
			 " 'cs7-instance %u'", info->count, info->count ? e->cs7_id : 0, w->cfg.cs7_instance);
		w->pending_fail = AWORKER_FAIL_OWNERSHIP;
		aworker_ipc_link_close(w->link);
		return;
	}

	osmo_timer_del(&w->start_timer);
	w->cs7 = *info;
	w->state = AWORKER_ST_READY;
	w->ready_seen = true;
	osmo_clock_gettime(CLOCK_MONOTONIC, &w->ready_since);
	w->echo_ok_at = 0;
	echo_schedule(w);
	LOGW(w, LOGL_NOTICE, "READY: owns cs7 instance %u, point-code %u, %s, %u AS(s)\n", e->cs7_id, e->primary_pc,
	     osmo_ss7_asp_protocol_name(e->asp_proto), e->num_as);
	if (g_hooks)
		g_hooks->worker_ready();
}

static void link_rx_cb(struct aworker_ipc_link *link, const struct aworker_ipc_msg *m)
{
	struct aworker *w = aworker_ipc_link_get_priv(link);

	switch (m->type) {
	case AWORKER_IPC_MT_CS7_INFO:
		handle_cs7_info(w, &m->u.cs7_info);
		return;
	case AWORKER_IPC_MT_ECHO_RSP:
		echo_rsp(w, m->u.echo_token);
		return;
	case AWORKER_IPC_MT_GOODBYE:
		LOGW(w, LOGL_NOTICE, "worker says GOODBYE (reason %u)\n", m->u.goodbye_reason);
		aworker_ipc_link_close(link);
		return;
	case AWORKER_IPC_MT_STATE:
		if (g_hooks) {
			g_hooks->rx_state(m);
			return;
		}
		if (w->stopping)
			return;		/* the session is gone already; it still gets to act on GOODBYE */
		/* fall through */
	default:
		LOGW(w, LOGL_ERROR, "unexpected %s from the worker; closing link\n", aworker_ipc_msg_type_name(m->type));
		aworker_ipc_link_close(link);
		return;
	}
}

static void link_closed_cb(struct aworker_ipc_link *link, const struct aworker_ipc_link_close_info *info)
{
	char why[128];

	snprintf(why, sizeof(why), "IPC link closed: %s (%d), last record written %u, last queued %u",
		 aworker_ipc_close_reason_name(info->reason), info->err, info->last_written_seq,
		 info->last_queued_seq);
	worker_lost(aworker_ipc_link_get_priv(link), why);
}

static const struct aworker_ipc_link_ops link_ops = {
	.ready_cb = link_ready_cb,
	.rx_cb = link_rx_cb,
	.closed_cb = link_closed_cb,
};

/***********************************************************************
 * Starting the worker
 ***********************************************************************/

static void start_timer_cb(void *data)
{
	struct aworker *w = data;

	LOGW(w, LOGL_ERROR, "not ready %u s after its start (start #%u); treating the worker as lost\n",
	     w->cfg.startup_timeout, w->starts);
	worker_lost(w, "startup timeout");
}

/* Options of our own command line that a worker should use too (logging only). */
static bool is_log_opt(const char *arg, bool *takes_value)
{
	static const char *const flags[] = { "-s", "--disable-color", "-T", "--timestamp", NULL };
	static const char *const with_value[] = { "-d", "--debug", "-e", "--log-level", NULL };
	unsigned int i;

	*takes_value = false;
	for (i = 0; flags[i]; i++) {
		if (!strcmp(arg, flags[i]))
			return true;
	}
	for (i = 0; with_value[i]; i++) {
		size_t l = strlen(with_value[i]);
		if (!strcmp(arg, with_value[i])) {
			*takes_value = true;
			return true;
		}
		/* --debug=DRLL:DMM form */
		if (with_value[i][1] == '-' && !strncmp(arg, with_value[i], l) && arg[l] == '=')
			return true;
	}
	return false;
}

/* Move a descriptor that landed on 0, 1 or 2 (because this program was started with a standard stream closed) above
 * them, so that it can never be mistaken for, or replaced as, a standard stream. \returns the new fd or -1. */
static int fd_above_stdio(int fd, bool cloexec)
{
	int nfd;

	if (fd < 0 || fd > 2)
		return fd;
	nfd = fcntl(fd, cloexec ? F_DUPFD_CLOEXEC : F_DUPFD, 3);
	close(fd);
	return nfd;
}

void aworker_sup_set_exec(const char *argv0, int argc, char **argv)
{
	char path[PATH_MAX];
	ssize_t len;
	int i;

	talloc_free(g_exec_path);
	g_exec_log_argv = NULL;
	g_exec_log_argc = 0;

	/* /proc/self/exe is immune to a changed working directory and to a bare program name in argv[0]. */
	len = readlink("/proc/self/exe", path, sizeof(path) - 1);
	if (len > 0) {
		path[len] = '\0';
		g_exec_path = talloc_strdup(NULL, path);
	} else {
		g_exec_path = talloc_strdup(NULL, argv0 ? argv0 : aworker_program_name);
	}
	OSMO_ASSERT(g_exec_path);

	/* Hold on to the binary image itself, not to its name: replacing or deleting the file later (a reinstall
	 * while this program runs) must neither break a worker restart nor start a different build next to this one. */
	if (g_exec_fd >= 0)
		close(g_exec_fd);
	g_exec_fd = fd_above_stdio(open("/proc/self/exe", O_RDONLY | O_CLOEXEC), true);
	if (g_exec_fd < 0)
		LOGPAW(LOGL_NOTICE, "cannot open /proc/self/exe (%s): the worker will be started from the path '%s',"
		     " so replacing that file while %s runs would make a restarted worker a different binary\n",
		     strerror(errno), g_exec_path, aworker_program_name);

	g_exec_log_argv = talloc_zero_array(g_exec_path, char *, argc + 1);
	OSMO_ASSERT(g_exec_log_argv);
	for (i = 1; i < argc; i++) {
		bool takes_value;
		if (!is_log_opt(argv[i], &takes_value))
			continue;
		g_exec_log_argv[g_exec_log_argc++] = talloc_strdup(g_exec_log_argv, argv[i]);
		if (takes_value && i + 1 < argc)
			g_exec_log_argv[g_exec_log_argc++] = talloc_strdup(g_exec_log_argv, argv[++i]);
	}
}

/* Descriptor hygiene in the child, between fork() and exec(): close EVERY descriptor except stdio and the ones in
 * keep[] (sorted ascending, all > 2). No fixed limit: close_range() if the kernel has it, otherwise /proc/self/fd
 * is swept until nothing is left to close, and only without /proc the RLIMIT_NOFILE range is closed. */
static bool is_kept(int fd, const int *keep, unsigned int n_keep)
{
	unsigned int i;

	for (i = 0; i < n_keep; i++) {
		if (keep[i] == fd)
			return true;
	}
	return false;
}

/* Linux >= 5.9; the same number on every architecture. Ubuntu 18.04's C library (glibc 2.27) does not name it; on an
 * older kernel the call fails (ENOSYS) and /proc/self/fd is swept instead. */
#ifndef SYS_close_range
#define SYS_close_range 436
#endif

static int sys_close_range(unsigned int first, unsigned int last)
{
	return (int)syscall(SYS_close_range, first, last, 0);
}

static void close_fds_by_rlimit(const int *keep, unsigned int n_keep)
{
	struct rlimit rl;
	unsigned long max = 1024, fd;

	if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY)
		max = OSMO_MAX((unsigned long)rl.rlim_cur, 1024UL);
	else
		max = 1UL << 20;
	for (fd = 3; fd < max; fd++) {
		if (!is_kept((int)fd, keep, n_keep))
			close((int)fd);
	}
}

static void close_fds_by_proc(const int *keep, unsigned int n_keep)
{
	for (;;) {
		int batch[128];
		unsigned int n = 0, i;
		struct dirent *de;
		DIR *d = opendir("/proc/self/fd");

		if (!d) {
			/* Not even /proc: we cannot see which descriptors are open, so close the whole range. Between fork()
			 * and exec(): no formatting, only a fixed text. */
			static const char msg[] = "bsc-aworker: aworker: no close_range() and no /proc/self/fd; closing"
						  " descriptors up to RLIMIT_NOFILE\n";
			if (write(2, msg, sizeof(msg) - 1) < 0) {}
			close_fds_by_rlimit(keep, n_keep);
			return;
		}
		while ((de = readdir(d)) && n < ARRAY_SIZE(batch)) {
			char *end;
			long fd = strtol(de->d_name, &end, 10);
			if (*end || end == de->d_name || fd <= 2 || fd == dirfd(d) || is_kept((int)fd, keep, n_keep))
				continue;
			batch[n++] = (int)fd;
		}
		closedir(d);
		if (!n)
			return;		/* a full pass found nothing more to close */
		for (i = 0; i < n; i++)
			close(batch[i]);
	}
}

static void child_close_fds(const int *keep, unsigned int n_keep)
{
	unsigned int first = 3, i;

	for (i = 0; i <= n_keep; i++) {
		unsigned int last = i < n_keep ? (unsigned int)keep[i] - 1 : ~0U;
		if (first <= last && sys_close_range(first, last) < 0) {
			close_fds_by_proc(keep, n_keep);	/* ENOSYS (old kernel), EPERM (seccomp), ... */
			return;
		}
		if (i < n_keep)
			first = (unsigned int)keep[i] + 1;
	}
}

static void set_cloexec(int fd, bool on)
{
	int flags = fcntl(fd, F_GETFD);

	if (flags >= 0)
		fcntl(fd, F_SETFD, on ? flags | FD_CLOEXEC : flags & ~FD_CLOEXEC);
}

/* A standard stream that is closed gets /dev/null, so that no descriptor of the worker ever lands on its number. */
static void null_std(int std)
{
	int fd = open("/dev/null", O_RDWR);

	if (fd >= 0 && fd != std) {
		dup2(fd, std);
		close(fd);
	}
}

/* Run in the child after fork(); never returns. \param parent pid of the Supervisor, taken before fork().
 *
 * After exec() the worker holds exactly the standard streams, the IPC socket and its snapshot, which it closes once it has
 * read it. Everything else of the Supervisor is closed here (child_close_fds()); g_exec_fd stays close-on-exec. */
static void child_exec_worker(int snap_fd, int fd, pid_t parent, unsigned int incarnation)
{
	char fdstr[16], snapstr[16], incstr[16];
	char **argv;
	unsigned int n = 0, i, j;
	int keep[3], n_keep = 0, std;

	/* Die with the Supervisor, whatever happens to it -- including SIGKILL, which leaves no chance to send GOODBYE. This
	 * survives the exec below. */
	prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0);
	/* ... but only for a parent death AFTER this call. If the Supervisor is already gone, we were re-parented and nobody
	 * would ever tell us: do not become an orphan worker with an SCTP association of its own. */
	if (getppid() != parent)
		_exit(AWORKER_EXIT_LINK);

	/* The IPC socket must not sit on a standard stream's number (the Supervisor was started with that one closed). */
	if (fd <= 2) {
		int old = fd;
		fd = fcntl(old, F_DUPFD, 3);
		if (fd < 0)
			_exit(AWORKER_EXIT_LINK);
		close(old);
	}
	/* The standard streams reach the worker whatever the Supervisor did with them: libosmocore 1.12.1 (the laboratory
	 * baseline) marks every descriptor it registers close-on-exec, and 'log stderr' registers descriptor 2. Without this
	 * a worker would start with no stderr -- its log lost, and its next descriptor (a socket) taking number 2. */
	for (std = 0; std <= 2; std++) {
		if (fcntl(std, F_GETFD) < 0)
			null_std(std);
		else
			set_cloexec(std, false);
	}
	set_cloexec(fd, false);
	set_cloexec(snap_fd, false);

	/* child_close_fds() wants them in ascending order. */
	keep[n_keep++] = fd;
	keep[n_keep++] = snap_fd;
	if (g_exec_fd >= 0)
		keep[n_keep++] = g_exec_fd;
	for (i = 1; i < (unsigned int)n_keep; i++) {
		for (j = i; j > 0 && keep[j - 1] > keep[j]; j--) {
			int t = keep[j];
			keep[j] = keep[j - 1];
			keep[j - 1] = t;
		}
	}
	child_close_fds(keep, n_keep);

	snprintf(fdstr, sizeof(fdstr), "%d", fd);
	snprintf(snapstr, sizeof(snapstr), "%d", snap_fd);
	snprintf(incstr, sizeof(incstr), "%u", incarnation);
	argv = calloc(g_exec_log_argc + 8, sizeof(*argv));
	if (!argv)
		_exit(AWORKER_EXIT_CONFIG);
	argv[n++] = g_exec_path;
	for (i = 0; i < g_exec_log_argc; i++)
		argv[n++] = g_exec_log_argv[i];
	argv[n++] = (char *)"--aworker-fd";
	argv[n++] = fdstr;
	argv[n++] = (char *)"--aworker-snapshot-fd";
	argv[n++] = snapstr;
	argv[n++] = (char *)"--aworker-incarnation";
	argv[n++] = incstr;

	if (g_exec_fd >= 0)
		fexecve(g_exec_fd, argv, environ);
	else
		execv(g_exec_path, argv);
	/* exec only returns on failure, and we have no usable logging left here. */
	fprintf(stderr, "%s: aworker: cannot execute '%s'%s: %s\n", aworker_program_name, g_exec_path,
		g_exec_fd >= 0 ? " (from the descriptor opened at startup)" : "", strerror(errno));
	_exit(AWORKER_EXIT_CONFIG);
}

/* Start a worker process. \returns 0, or a negative errno: then either there is no process (the caller tries again), or the
 * state says what became of it (TERMINATING, FAILED). */
static int worker_spawn(struct aworker *w)
{
	struct aworker_ipc_link_cfg cfg = {
		.role = AWORKER_IPC_ROLE_MAIN,
		.pid = (uint32_t)getpid(),
		.ident = aworker_program_name,
		.log_cat = aworker_log_cat,
		.id = { .boot_nonce = w->boot_nonce, .incarnation = w->starts + 1 },
		.classes = AWORKER_IPC_CLASS_CONTROL,
	};
	pid_t parent = getpid(), pid;
	int sp[2], rc;

	OSMO_ASSERT(g_exec_path);
	/* Never two generations: the previous process must have been collected. */
	OSMO_ASSERT(w->pid == 0 && !w->link);

	/* The snapshot must still be exactly what was made at startup (seals, size, contents; for the fallback's file also
	 * unlinked, mode 0400, ours, read-only). If it is not, no start can fix that. */
	rc = aworker_snapshot_verify(w->snap);
	if (rc < 0) {
		char detail[sizeof(w->fail_detail)];
		snprintf(detail, sizeof(detail), "its configuration snapshot is no longer the one made at startup (%s); not"
			 " starting it from that. Restart %s", strerror(-rc), aworker_program_name);
		worker_fail(w, AWORKER_FAIL_CONFIG, detail);
		return rc;
	}

	w->ready_seen = false;	/* a new process has to earn its stability from READY on */
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sp) < 0) {
		rc = -errno;
		LOGPAW(LOGL_ERROR, "aworker: socketpair() failed: %s\n", strerror(-rc));
		return rc;
	}
	pid = fork();
	if (pid < 0) {
		rc = -errno;
		LOGPAW(LOGL_ERROR, "aworker: fork() failed: %s\n", strerror(-rc));
		close(sp[0]);
		close(sp[1]);
		return rc;
	}
	if (pid == 0) {
		close(sp[0]);
		child_exec_worker(w->snap->fd, sp[1], parent, w->starts + 1);
		/* not reached */
	}

	close(sp[1]);
	w->pid = pid;
	w->starts++;
	w->state = AWORKER_ST_STARTING;
	rc = aworker_ipc_link_alloc(&w->link, w->ctx, sp[0], &cfg, &link_ops, w);
	if (rc < 0) {
		LOGW(w, LOGL_ERROR, "cannot set up the IPC link: %s\n", strerror(-rc));
		close(sp[0]);
		worker_lost(w, "cannot set up the IPC link");
		return rc;
	}
	osmo_timer_schedule(&w->start_timer, w->cfg.startup_timeout, 0);
	LOGW(w, LOGL_NOTICE, "started '%s'%s with its configuration snapshot (%s, %zu octets)\n", g_exec_path,
	     g_exec_fd >= 0 ? " (from the descriptor opened at startup)" : "",
	     w->snap->fallback ? "fallback file" : "sealed memfd", w->snap->len);
	return 0;
}

int aworker_sup_start(void *ctx)
{
	struct aworker *w;
	size_t len;
	char *view;
	int rc;

	OSMO_ASSERT(!g_worker);
	if (!aworker_enabled())
		return -EINVAL;
	w = talloc_zero(ctx, struct aworker);
	if (!w)
		return -ENOMEM;
	w->ctx = w;
	w->cfg = *aworker_cfg();
	/* An own copy: the VTY owns the other one. */
	w->cfg.supervisor_socket = w->cfg.supervisor_socket ? talloc_strdup(w, w->cfg.supervisor_socket) : NULL;
	do {
		if (getrandom(&w->boot_nonce, sizeof(w->boot_nonce), 0) != sizeof(w->boot_nonce))
			w->boot_nonce = ((uint64_t)getpid() << 32) ^ (uint64_t)time(NULL);
	} while (!w->boot_nonce);
	osmo_timer_setup(&w->start_timer, start_timer_cb, w);
	osmo_timer_setup(&w->restart_timer, restart_timer_cb, w);
	osmo_timer_setup(&w->reap_timer, reap_timer_cb, w);
	osmo_timer_setup(&w->echo_timer, echo_timer_cb, w);

	view = aworker_cfg_worker_view(w, &len);
	rc = view ? aworker_snapshot_create(w, 0, view, len, &w->snap) : -EINVAL;
	talloc_free(view);
	if (rc == 0) {
		/* Never on a standard stream's number (this program started with one closed): a worker refuses that. */
		w->snap->fd = fd_above_stdio(w->snap->fd, true);
		if (w->snap->fd < 0)
			rc = -EBADF;
	}
	if (rc < 0) {
		LOGPAW(LOGL_FATAL, "aworker: cannot make its configuration snapshot from '%s': %s\n", aworker_cfg_file_name(),
		       strerror(-rc));
		aworker_snapshot_close(w->snap);
		talloc_free(w);
		return rc;
	}

	g_worker = w;
	rc = worker_spawn(w);
	if (rc < 0) {
		aworker_sup_stop();
		return rc;
	}
	LOGPAW(LOGL_NOTICE, "aworker: startup-timeout %u s, restart-delay %u s (max %u s), stable-time %u s, max-restarts %u"
	       " window %u s, ECHO every %u s (lost after %u unanswered)\n", w->cfg.startup_timeout, w->cfg.restart_delay,
	       OSMO_MAX(w->cfg.restart_delay, w->cfg.restart_delay_max), w->cfg.stable_time, w->cfg.max_restarts,
	       w->cfg.restart_window, w->cfg.echo_interval, w->cfg.echo_misses);
	return 0;
}

int aworker_sup_reset(void)
{
	struct aworker *w = g_worker;

	if (!w)
		return -ENODEV;
	if (w->stopping)
		return -ESHUTDOWN;
	if (w->state != AWORKER_ST_FAILED)
		return -EBUSY;

	LOGW(w, LOGL_NOTICE, "reset by the operator (was FAILED: %s: %s); starting it again, from its configuration snapshot"
	     " made when %s started: a change of '%s' since then takes effect only when %s is restarted\n",
	     aworker_fail_reason_name(w->fail_reason), w->fail_detail, aworker_program_name, aworker_cfg_file_name(),
	     aworker_program_name);
	w->fail_reason = AWORKER_FAIL_NONE;
	w->fail_detail[0] = '\0';
	w->failed_at = 0;
	/* A fresh start: nothing carried over from before the failure. */
	w->backoff_step = 0;
	w->restart_delay_s = w->cfg.restart_delay;
	w->num_restart_at = 0;
	w->state = AWORKER_ST_STOPPED;
	restart_timer_cb(w);
	return 0;
}

/***********************************************************************
 * Stopping
 ***********************************************************************/

/* Collect the process, waiting at most ms. The event loop has ended: sleeping here blocks nothing. \returns true if it is
 * gone. */
static bool stop_wait(struct aworker *w, unsigned int ms)
{
	struct timespec t0;

	osmo_clock_gettime(CLOCK_MONOTONIC, &t0);
	while (w->pid > 0 && !worker_try_collect(w)) {
		if (ms_since(&t0) >= ms)
			return false;
		usleep(STOP_POLL_MS * 1000);
	}
	return true;
}

/* Send GOODBYE and wait until it is written: freeing a link drops whatever it has not written yet. \returns whether the
 * worker got it (and exits by itself). */
static bool stop_goodbye(struct aworker *w)
{
	struct aworker_ipc_link_stats st;
	struct timespec t0;
	struct msgb *rec;
	uint32_t seq;

	if (!w->link || aworker_ipc_link_get_state(w->link) != AWORKER_IPC_LINK_READY
	    || aworker_ipc_enc_goodbye(w->ctx, &rec, AWORKER_IPC_GOODBYE_SHUTDOWN) < 0
	    || aworker_ipc_link_send(w->link, rec, &seq) < 0)
		return false;
	LOGW(w, LOGL_INFO, "GOODBYE queued (seq %u)\n", seq);
	osmo_clock_gettime(CLOCK_MONOTONIC, &t0);
	do {
		if (!osmo_select_main_ctx(1))
			usleep(1000);
		if (!w->link)
			return true;	/* written, and the worker's end is closed already; or it is gone anyway */
		aworker_ipc_link_get_stats(w->link, &st);
	} while (st.last_written_seq < seq && ms_since(&t0) < STOP_FLUSH_MS);
	return st.last_written_seq >= seq;
}

void aworker_sup_stop(void)
{
	struct aworker *w = g_worker;
	bool told;

	if (!w)
		return;
	/* The worker is not started again from here on: neither by the failure policy nor by a timer that fires while the
	 * event loop is polled below. No ECHO either: a worker busy exiting is not lost. */
	w->stopping = true;
	osmo_timer_del(&w->restart_timer);
	osmo_timer_del(&w->start_timer);
	echo_stop(w);

	told = stop_goodbye(w);
	osmo_timer_del(&w->reap_timer);
	aworker_ipc_link_free(w->link);
	w->link = NULL;

	if (w->pid > 0 && !(told && stop_wait(w, AWORKER_TERM_GRACE_MS))) {
		if (!w->sigkill_sent)
			kill(w->pid, SIGTERM);
		if (!stop_wait(w, AWORKER_TERM_GRACE_MS)) {
			LOGW(w, LOGL_ERROR, "did not exit after SIGTERM, sending SIGKILL\n");
			kill(w->pid, SIGKILL);
			if (!stop_wait(w, STOP_KILL_WAIT_MS))
				LOGW(w, LOGL_FATAL, "still not collected %u ms after SIGKILL (stuck in the kernel?); leaving"
				     " it to the kernel\n", STOP_KILL_WAIT_MS);
		}
	}
	g_worker = NULL;
	aworker_snapshot_close(w->snap);
	talloc_free(w);
}
