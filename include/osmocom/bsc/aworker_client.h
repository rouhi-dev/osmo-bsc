/* osmo-bsc in supervisor mode: the session client towards the bsc-aworker Supervisor (S2-7) */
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

/* THE SESSION CLIENT (SUP 12, plan S2-7)
 * ======================================
 * With 'mode supervisor' osmo-bsc starts no worker. It runs the pool in client mode (aworker_pool_start_client()) and
 * this client:
 *  - connects to 'supervisor-socket'; while that fails, it tries again with a backoff (AWORKER_CLIENT_RETRY_MIN_MS,
 *    doubling up to AWORKER_CLIENT_RETRY_MAX_MS);
 *  - sends SESSION_OPEN with its canonical document (aworker_canon.h) in a sealed memfd;
 *  - SESSION_REJECT for version, config-mismatch or bad-document is a global configuration error: it is logged with the
 *    Supervisor's detail and osmo-bsc exits 1 (D-S3). busy and no-sessions are transient (the last session is still
 *    closing, or the pool is stopping): the client keeps trying with the backoff (decided 2026-11-22);
 *  - SESSION_ACCEPT: each WORKER_UP gives a worker's data link to the pool, which binds the SCCP users over it as
 *    soon as the worker is READY (aworker_users.c, unchanged); WORKER_DOWN makes that worker's users unavailable;
 *  - answers the Supervisor's session ECHO (the link does), and echoes the Supervisor itself every
 *    session-echo-interval: an unanswered ECHO is only logged (SUP 9.2: the data links go to the workers directly);
 *  - the session's end (EOF -- e.g. the Supervisor died -- , a link error, or SESSION_CLOSE from the Supervisor)
 *    makes every worker unavailable, and the client connects again with the backoff;
 *  - aworker_client_stop(), at a planned stop of osmo-bsc: SESSION_CLOSE, written within a bounded time, then the
 *    links are closed. No GOODBYE, no signal: the workers are the Supervisor's and stay up (DETACHED). */

struct vty;

#define AWORKER_CLIENT_RETRY_MIN_MS	1000
/* A local connect() costs next to nothing, while the A interface is down for as long as this waits on. */
#define AWORKER_CLIENT_RETRY_MAX_MS	5000

/*! Start the pool in client mode and the session client. \returns 0, or -errno (no pool, no canonical document). */
int aworker_client_start(void *ctx);
/*! At a planned stop: SESSION_CLOSE to the Supervisor, then the pool's links are closed (aworker_pool_stop()). */
void aworker_client_stop(void);
/*! 'show a-worker-pool' in supervisor mode: the session as this client sees it. */
void aworker_client_dump_vty(struct vty *vty);
/*! The session's state name (DISCONNECTED, CONNECTING, OPENING, ACTIVE, STOPPED) and id (0: none). */
const char *aworker_client_state(unsigned int *session_id);

/*! 'a-worker-pool reset worker N' in supervisor mode (SUP 5.2): forwarded to the Supervisor as the operator's
 * RESET_WORKER, over a connection of its own; its result is logged. \returns 0 if the request is under way, -EBUSY if
 * one is already, -errno if the Supervisor cannot be reached. */
int aworker_client_forward_reset(unsigned int idx);

/*! Test only: what a configuration reject does instead of exit(1). */
void aworker_client_set_fatal_cb(void (*cb)(const char *why));
