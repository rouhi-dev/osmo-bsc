/* A-worker: the worker process that owns the A-interface SIGTRAN stack (cs7 / SCTP / M3UA / SCCP) */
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

/* Exit codes of the worker process, as the Supervisor sees them. */
#define AWORKER_EXIT_OK			0
#define AWORKER_EXIT_CONFIG		66	/*!< unusable configuration snapshot; a restart cannot help */
#define AWORKER_EXIT_LINK		67	/*!< the control link went down */

/*! Run the A-worker in this process and never return.
 *
 * The worker is a child of the Supervisor (aworker_sup.h), which passes it two descriptors:
 *
 * snapshot_fd: its view of osmo-bsc.cfg (aworker_snapshot.h). It is read completely and closed, checked
 * (aworker_cfg_check_worker_view()), and only then parsed: a view that is refused creates no ASP and no socket. Parsing it
 * creates the ASP and opens the SCTP association; the worker then sets up an SCCP instance through the same
 * osmo_sccp_simple_client_on_ss7_id() call the in-process mode uses.
 *
 * fd: the CONTROL link to the Supervisor (CS7_INFO, ATTACH, DETACH, STATE, GOODBYE, ECHO). Its loss ends the worker.
 *
 * SCCP-user traffic runs on a DATA link to the attached BSC, whose descriptor arrives with ATTACH:
 *  - ATTACH(session, incarnation) is accepted only while DETACHED and only for this process' own incarnation
 *    (aworker_incarnation); otherwise the descriptor is closed unused and STATE(attach-refused) answers. The data link's
 *    HELLO asserts the Supervisor's boot nonce, the incarnation and the session: a BSC end of another session or worker
 *    is refused by the handshake;
 *  - the BSC binds its SCCP users and exchanges SCCP primitives over it, in both directions;
 *  - DETACH(session), or the data link's end (EOF: the BSC is gone; or an error), detaches: the data link is closed, the
 *    release of every SCCP connection is requested, and as soon as all of them are gone -- after
 *    'detach-release-timeout-ms' at the latest -- the SCCP users are unbound and STATE(detached, cause, report) is sent. A
 *    DETACH for a session this worker is not attached to is answered with STATE(detached) again (idempotent);
 *  - SS7, ASP/AS and SCTP are never touched by attaching or detaching.
 *
 * The process exits with one of the AWORKER_EXIT_* codes. */
void aworker_run(void *ctx, int fd, int snapshot_fd) __attribute__((noreturn));
