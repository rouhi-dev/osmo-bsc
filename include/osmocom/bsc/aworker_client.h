/* osmo-bsc's session client towards the bsc-aworker Supervisor */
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

/* THE SESSION CLIENT
 * ==================
 * With an 'a-worker' configured osmo-bsc runs no SIGTRAN stack and starts no process. This client:
 *  - connects to 'supervisor-socket'; while that fails, it tries again with a backoff (AWORKER_CLIENT_RETRY_MIN_MS,
 *    doubling up to AWORKER_CLIENT_RETRY_MAX_MS);
 *  - sends SESSION_OPEN with its canonical document (aworker_canon.h) in a sealed memfd;
 *  - SESSION_REJECT for version, config-mismatch or bad-document is a configuration error: it is logged with the
 *    Supervisor's detail and osmo-bsc exits 1. busy and no-sessions are transient (the last session is still closing, or
 *    the Supervisor is stopping): the client keeps trying;
 *  - SESSION_ACCEPT, then WORKER_UP: gives the worker's data link, over which the SCCP users are bound (aworker_users.c);
 *    WORKER_DOWN, or the data link's end: the worker is unavailable until the next WORKER_UP;
 *  - answers the Supervisor's session ECHO (the link does), and echoes the Supervisor itself every
 *    session-echo-interval: an unanswered ECHO is only logged, as the data link goes to the worker directly;
 *  - the session's end (EOF -- e.g. the Supervisor died -- , a link error, or SESSION_CLOSE from the Supervisor)
 *    makes the worker unavailable, and the client connects again with the backoff;
 *  - aworker_client_stop(), at a planned stop of osmo-bsc: SESSION_CLOSE, written within a bounded time, then the
 *    links are closed. No GOODBYE, no signal: the worker is the Supervisor's and stays up (DETACHED). */

#include <stdbool.h>
#include <stdint.h>

#include <osmocom/bsc/aworker_ipc.h>

struct aworker_ipc_link;
struct vty;

#define AWORKER_CLIENT_RETRY_MIN_MS	1000
/* A local connect() costs next to nothing, while the A interface is down for as long as this waits on. */
#define AWORKER_CLIENT_RETRY_MAX_MS	5000

/*! What the client tells the SCCP user side (aworker_users.c), which sets it. */
struct aworker_client_hooks {
	/*! The worker can be used over aworker_client_link(). */
	void (*worker_ready)(void);
	/*! It cannot any more; called once per worker_ready. */
	void (*worker_lost)(void);
	/*! USER_BIND_RESULT, SCU_UP or TX_FAILED received from it. */
	void (*rx)(const struct aworker_ipc_msg *m);
	/*! End of 'show a-worker'. */
	void (*dump)(struct vty *vty);
};
void aworker_client_set_hooks(const struct aworker_client_hooks *hooks);

/*! The data link to the attached worker, NULL while there is none. */
struct aworker_ipc_link *aworker_client_link(void);
/*! What the attached worker reported about cs7 instance \a cs7_id. \returns false if it is not attached or not its owner. */
bool aworker_client_cs7_info(uint32_t cs7_id, struct aworker_ipc_cs7_entry *out);

/*! Start the session client. \returns 0, or -errno (no A-worker configured, no canonical document). */
int aworker_client_start(void *ctx);
/*! At a planned stop: SESSION_CLOSE to the Supervisor, then the links are closed. */
void aworker_client_stop(void);
/*! 'show a-worker': the session and the worker as this client sees them. */
void aworker_client_dump_vty(struct vty *vty);
/*! The session's state name (DISCONNECTED, CONNECTING, OPENING, ACTIVE, STOPPED) and id (0: none). */
const char *aworker_client_state(unsigned int *session_id);

/*! 'a-worker reset': forwarded to the Supervisor as the operator's RESET_WORKER, over a connection of its own; its result is
 * logged. \returns 0 if the request is under way, -EBUSY if one is already, -errno if the Supervisor cannot be reached. */
int aworker_client_forward_reset(void);

/*! Test only: what a configuration reject does instead of exit(1). */
void aworker_client_set_fatal_cb(void (*cb)(const char *why));
