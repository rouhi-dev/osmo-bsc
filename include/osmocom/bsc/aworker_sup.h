/* A-worker: the life cycle of the one worker process, in the Supervisor (bsc-aworker) */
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
#pragma once

/* THE LIFE CYCLE
 * ==============
 *
 * STOPPED -> STARTING -> READY; from either, lost -> TERMINATING -> (process collected) -> RESTARTING -> STARTING, or FAILED.
 *
 * The worker is a child of the Supervisor: a fork() and fexecve() of the Supervisor's own binary image, with nothing inherited
 * but the standard streams, one AF_UNIX SOCK_SEQPACKET socket (the control link) and its configuration snapshot. It is READY
 * once it has reported its cs7 instance (CS7_INFO). It is lost when its control link closes, when it is not READY within
 * 'startup-timeout', or when it leaves 'echo-misses' ECHOs in a row unanswered (SUSPECT from the first).
 *
 * A lost worker is always taken down and collected (SIGTERM, SIGKILL after a grace period, waitpid() from a timer; the event
 * loop never blocks) before it is started again: two generations would open the same SCTP association twice.
 *
 * Restarts back off: 'restart-delay' after the first unplanned loss, twice as long after each further one, at most
 * 'restart-delay-max'; a worker that was READY for 'stable-time' starts over. The N-th restart within S seconds ('max-restarts
 * N window S') is not made: the worker is FAILED (restart-limit) until the operator resets it. So it is, at once, when it
 * cannot use its configuration (exit status AWORKER_EXIT_CONFIG) or reports another cs7 instance than configured.
 *
 * If the Supervisor dies, the worker dies with it (PR_SET_PDEATHSIG, and the control link's EOF). */

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include <osmocom/core/logging.h>
#include <osmocom/core/timer.h>

#include <osmocom/bsc/aworker_cfg.h>
#include <osmocom/bsc/aworker_ipc.h>
#include <osmocom/bsc/aworker_ipc_link.h>
#include <osmocom/bsc/aworker_log.h>
#include <osmocom/bsc/aworker_snapshot.h>

#define AWORKER_TERM_GRACE_MS		1000	/*!< SIGTERM -> SIGKILL */
#define AWORKER_REAP_POLL_MS		50	/*!< first waitpid(WNOHANG) poll interval; doubles up to the max */
#define AWORKER_REAP_POLL_MAX_MS	1000
#define AWORKER_REAP_STUCK_MS		10000	/*!< after SIGKILL: report the process as stuck (e.g. in D state) */

/*! The numbers are part of the IPC (WORKER_STATE). */
enum aworker_state {
	AWORKER_ST_STOPPED,	/*!< not running */
	AWORKER_ST_STARTING,	/*!< process started, IPC handshake and/or CS7_INFO still pending */
	AWORKER_ST_READY,	/*!< handshake done and cs7 instance reported */
	AWORKER_ST_RESTARTING,	/*!< waiting for its restart delay */
	AWORKER_ST_TERMINATING,	/*!< lost: signalled, not collected yet */
	AWORKER_ST_FAILED,	/*!< not restarted until the operator resets it, see enum aworker_fail_reason */
};
const char *aworker_state_name(enum aworker_state state);

enum aworker_fail_reason {
	AWORKER_FAIL_NONE = 0,
	AWORKER_FAIL_CONFIG,		/*!< it cannot use its configuration */
	AWORKER_FAIL_OWNERSHIP,		/*!< it reported another cs7 instance than the configured one */
	AWORKER_FAIL_RESTART_LIMIT,	/*!< lost again although 'max-restarts' was reached */
};
const char *aworker_fail_reason_name(enum aworker_fail_reason reason);

struct aworker {
	void *ctx;
	struct aworker_cfg cfg;			/*!< copy taken at the start */
	uint64_t boot_nonce;			/*!< random, never 0: this Supervisor's identity in every HELLO */
	struct aworker_snapshot *snap;		/*!< the worker's view of the configuration; every start gets this one */
	bool stopping;

	enum aworker_state state;
	pid_t pid;
	struct aworker_ipc_link *link;		/*!< the control link */
	unsigned int starts;			/*!< number of starts: the incarnation of the current process */
	struct osmo_timer_list start_timer;	/*!< startup-timeout; pending only while STARTING */
	struct aworker_ipc_cs7_info cs7;	/*!< as reported in CS7_INFO; count 0 unless READY */

	/* Restart backoff and limit. All times are CLOCK_MONOTONIC. */
	struct osmo_timer_list restart_timer;
	unsigned int backoff_step;		/*!< consecutive unplanned restarts since last stable or reset */
	unsigned int restart_delay_s;		/*!< delay of the restart scheduled last */
	bool ready_seen;			/*!< the current process reached READY ... */
	struct timespec ready_since;		/*!< ... at this time */
	bool stable_at_loss;			/*!< it was READY for at least stable-time when it was lost */
	struct timespec restart_at[AWORKER_MAX_RESTARTS_LIMIT];	/*!< recorded unplanned restarts, oldest first */
	unsigned int num_restart_at;

	/* Taking the process down (TERMINATING) */
	struct osmo_timer_list reap_timer;
	struct timespec term_since;		/*!< when SIGTERM was sent */
	struct timespec kill_since;		/*!< when SIGKILL was sent */
	unsigned int reap_poll_ms;		/*!< next poll interval */
	bool sigkill_sent;
	bool reap_stuck;			/*!< not collected AWORKER_REAP_STUCK_MS after SIGKILL */
	pid_t last_pid;				/*!< the process that was lost, for the log after it is collected */
	char lost_reason[160];

	/* FAILED. A cause found while the process still runs waits in pending_fail until it is collected. */
	enum aworker_fail_reason pending_fail;
	enum aworker_fail_reason fail_reason;
	char fail_detail[200];
	time_t failed_at;

	/* Liveness: worker ECHO. The timer runs only while READY. */
	struct osmo_timer_list echo_timer;
	uint32_t echo_token;			/*!< token of the last ECHO_REQ sent */
	bool echo_outstanding;
	unsigned int echo_misses;		/*!< consecutive unanswered ECHOs */
	bool suspect;				/*!< READY, the last ECHO unanswered */
	time_t echo_ok_at;			/*!< wall clock of the last answer; 0: none from this process yet */
	struct timespec echo_sched;		/*!< when echo_timer was last scheduled */
};

/*! What the life cycle tells the session side (aworker_session.c), which sets it. */
struct aworker_sup_hooks {
	void (*worker_ready)(void);
	/*! Before its process is collected; ->starts is still its incarnation. */
	void (*worker_lost)(void);
	/*! STATE received from the worker. */
	void (*rx_state)(const struct aworker_ipc_msg *m);
	/*! The worker became SUSPECT, or answered again. */
	void (*worker_health)(void);
};
void aworker_sup_set_hooks(const struct aworker_sup_hooks *hooks);

/*! Record how to start a worker: this program (opened once, now, so that every worker is the same binary image whatever
 * happens to the file later) and the logging options of its command line, which the worker gets too. */
void aworker_sup_set_exec(const char *argv0, int argc, char **argv);
/*! Make the snapshot and start the worker, from the configuration read by aworker_cfg_read_supervisor(). \returns 0, or a
 * negative errno (logged) with nothing left running. */
int aworker_sup_start(void *ctx);
/*! GOODBYE to the worker; it exits by itself. Signalled if it does not, and collected; every wait is bounded. For the exit of
 * the program, after its event loop. Idempotent. */
void aworker_sup_stop(void);
/*! The worker, NULL if aworker_sup_start() has not run (or aworker_sup_stop() has). */
struct aworker *aworker_sup_worker(void);
/*! Leave FAILED and start the worker again. \returns 0; -EBUSY if it is not FAILED; -ENODEV without a worker; -ESHUTDOWN
 * while stopping. */
int aworker_sup_reset(void);
