/* A-worker: the configuration of the one worker process that owns the A-interface SIGTRAN stack */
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

/* ONE WORKER
 * ==========
 *
 * With an 'a-worker' section that names a cs7 instance, the SIGTRAN stack of the A interface runs in a process of its own,
 * the A-worker. Three processes read the same osmo-bsc.cfg:
 *
 *  - bsc-aworker, the Supervisor (aworker_sup.h): starts the worker, watches it, replaces it, and introduces a BSC to it
 *    (aworker_session.h);
 *  - the worker (aworker.h), a child of the Supervisor and the same program: owns the cs7 instance with its SCTP
 *    association, M3UA, SCCP, the SCCP connections and their timers;
 *  - osmo-bsc (aworker_client.h): everything above the SCCP user SAP. It starts no worker; it attaches to the running one,
 *    and may be stopped, crash and come back without the worker's association noticing.
 *
 * Without the section osmo-bsc runs the SIGTRAN stack itself, as it does without this feature.
 *
 * No process may parse the whole file: reading an asp, as or listen node creates the transport at once. So the file is read
 * once, split into a model (aworker_cfg_view.h), and each process parses its view of it. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AWORKER_STARTUP_TIMEOUT_DEFAULT		60
#define AWORKER_RESTART_DELAY_DEFAULT		5
#define AWORKER_RESTART_DELAY_MAX_DEFAULT	60
#define AWORKER_STABLE_TIME_DEFAULT		60
#define AWORKER_MAX_RESTARTS_DEFAULT		5
#define AWORKER_MAX_RESTARTS_LIMIT		32	/*!< largest 'max-restarts' */
#define AWORKER_RESTART_WINDOW_DEFAULT		300
#define AWORKER_ECHO_INTERVAL_DEFAULT		2
#define AWORKER_ECHO_MISSES_DEFAULT		3
#define AWORKER_SESSION_ECHO_INTERVAL_DEFAULT	2
#define AWORKER_SESSION_ECHO_MISSES_DEFAULT	3
#define AWORKER_DETACH_RELEASE_TIMEOUT_MAX_MS	600000
/* The release of a connection was measured to be confirmed within the round trip + at most ~10 ms (200 connections); 2 s
 * leaves a wide margin for MSC processing and WAN round trips and stays far below T(rel) (10 s). */
#define AWORKER_DETACH_RELEASE_TIMEOUT_DEFAULT_MS	2000
/* sizeof(((struct sockaddr_un *)0)->sun_path) on Linux: a socket path must be shorter (its NUL included). */
#define AWORKER_SOCKET_PATH_MAX	108

/*! The 'a-worker' section. */
struct aworker_cfg {
	/*! The worker owns this cs7 instance; unset (the default): no A-worker. */
	bool has_cs7_instance;
	uint8_t cs7_instance;
	char *supervisor_socket;	/*!< where the BSC and the operator reach the Supervisor (absolute path) */
	unsigned int startup_timeout;	/*!< seconds each started worker process has to become READY */
	unsigned int restart_delay;	/*!< seconds: restart delay after the first unplanned loss (the backoff base) */
	unsigned int restart_delay_max;	/*!< seconds: the backoff never waits longer (but never less than restart_delay) */
	unsigned int stable_time;	/*!< seconds READY before a loss after which the backoff starts over */
	unsigned int max_restarts;	/*!< the max_restarts-th restart within restart_window makes the worker FAILED */
	unsigned int restart_window;	/*!< seconds */
	unsigned int echo_interval;	/*!< seconds between the Supervisor's ECHOs to the worker */
	unsigned int echo_misses;	/*!< consecutive unanswered ones that lose the worker */
	unsigned int session_echo_interval;	/*!< seconds between ECHOs on the session, in both directions */
	unsigned int session_echo_misses;	/*!< consecutive unanswered ones that are reported as the threshold */
	unsigned int detach_release_timeout_ms;	/*!< how long a detaching worker waits for confirmed releases at most */
};

/*! The configuration of this process, as the VTY parsed it. */
struct aworker_cfg *aworker_cfg(void);
/*! Whether an A-worker is configured. */
bool aworker_enabled(void);

/* osmo-bsc */

/*! Read and check osmo-bsc.cfg before anything of it is parsed: with an A-worker, the rules of aworker_cfg_model_check().
 * \returns 0, or -EINVAL if it must not be parsed (every problem is printed on stderr and logged). */
int aworker_cfg_prescan(const char *config_file);
/*! Parse the file: with an A-worker the BSC's view of it, otherwise vty_read_config_file(). \returns as that one. */
int aworker_cfg_read_bsc(const char *config_file);
/*! After the parse: no cs7 instance of this process may have an Application Server, and a 'supervisor-socket' is set.
 * \returns 0 (also without an A-worker) or -EINVAL (logged). */
int aworker_cfg_check_bsc(void);
/*! Why the running configuration must not be written to a file, or NULL if it may: with an A-worker osmo-bsc holds only its
 * view, and a file written from it would lack the worker's asp / as / listen nodes. */
const char *aworker_cfg_write_refusal(void);
struct vty;
/*! For vty_app_info.config_is_consistent: says why and \returns 0 if aworker_cfg_write_refusal() refuses, 1 otherwise. */
int aworker_vty_config_is_consistent(struct vty *vty);

/* bsc-aworker */

/*! Read the file once, check it, and parse the Supervisor's view of it (log targets and 'a-worker'). \returns 0 or -EINVAL
 * with every problem printed on stderr and logged. */
int aworker_cfg_read_supervisor(const char *config_file);
/*! The worker's view of that file (talloc'ed under ctx), and the file's name for messages. */
char *aworker_cfg_worker_view(void *ctx, size_t *len);
const char *aworker_cfg_file_name(void);

/* Both */

/*! The canonical document (aworker_canon.h) of the configuration this process loaded, NULL if there is none (why says so). */
char *aworker_cfg_canon_document(void *ctx, size_t *len, char *why, size_t why_len);
void aworker_vty_init(void *ctx);
