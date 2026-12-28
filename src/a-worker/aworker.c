/* A-worker: the worker process that owns the A-interface SIGTRAN stack (see aworker.h) */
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

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <osmocom/core/application.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/select.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/timer.h>
#include <osmocom/core/utils.h>
#include <osmocom/sigtran/osmo_ss7.h>
#include <osmocom/sigtran/sccp_helpers.h>
#include <osmocom/sigtran/sccp_sap.h>
#include <osmocom/vty/command.h>
#include <osmocom/vty/vty.h>

#include <osmocom/bsc/aworker.h>
#include <osmocom/bsc/aworker_cfg.h>
#include <osmocom/bsc/aworker_cfg_view.h>
#include <osmocom/bsc/aworker_ipc.h>
#include <osmocom/bsc/aworker_ipc_link.h>
#include <osmocom/bsc/aworker_log.h>
#include <osmocom/bsc/aworker_snapshot.h>

/* One SCCP User the BSC asked this worker to bind. */
struct aworker_wuser {
	struct llist_head entry;
	uint32_t user_ref;		/*!< assigned by the BSC */
	uint32_t cs7_id;
	uint16_t ssn;
	char name[AWORKER_IPC_MAX_USER_NAME + 1];
	struct osmo_sccp_user *scu;
	struct llist_head conns;	/*!< struct aworker_wconn: what a detach must release */
};

/* An SCCP connection of a user, as far as this worker has seen it go by. */
enum wconn_state {
	WC_OUT_PEND,	/* our CR executed, no CC yet (CONN_PEND_OUT / WAIT_CONN_CONF) */
	WC_IN_PEND,	/* the peer's CR delivered to the BSC, not answered yet (CONN_PEND_IN) */
	WC_ACTIVE,	/* CC received, or our CC executed */
	WC_RELEASING,	/* our RLSD requested before the detach (DISCONN_PEND) */
};

struct aworker_wconn {
	struct llist_head entry;
	uint32_t conn_id;
	enum wconn_state st;
	bool disconn_requested;		/* WC_OUT_PEND: N-DISCONNECT.req already given */
	bool watched;			/* detaching: release requested, waiting for its removal */
	bool wait_cc;			/* detaching: our CR is not confirmed yet; SCOC releases it when the CC comes */
	struct timespec rel_at;		/* ... since */
};

static struct {
	void *ctx;
	char prefix[32];		/*!< of every LOGAW() line, set first thing in aworker_run() */
	struct aworker_ipc_link *link;	/*!< the control link to the Supervisor */
	struct aworker_ipc_link *data;	/*!< the data link to the attached BSC, NULL while DETACHED */
	uint32_t session_id;		/*!< the session attached to (valid while data != NULL) */
	/* DETACHING: the release window of detach_session is running. */
	bool detaching;
	uint32_t detach_session;
	uint8_t detach_cause;
	struct aworker_ipc_detach_report rep;
	struct timespec detach_t0;
	struct osmo_timer_list win_timer;
	struct osmo_timer_list poll_timer;
	uint64_t boot_nonce;		/*!< the Supervisor's, from its HELLO on the control link */
	/* The cs7 instance this worker owns, with its SCCP instance */
	struct osmo_ss7_instance *ss7;
	uint32_t cs7_id;
	enum osmo_ss7_asp_protocol proto;
	struct osmo_sccp_instance *sccp;
	struct llist_head users;	/*!< struct aworker_wuser */
	int exit_code;
	bool link_down;
	/*! CS7_INFO, encoded once the cs7 instance is up and sent as soon as the handshake completes. */
	struct msgb *cs7_info;
} g_w;

/* "aworker inc <incarnation>: " */
#define LOGAW(lvl, fmt, args...) LOGP(aworker_log_cat, lvl, "%s" fmt, g_w.prefix, ## args)
#define LOGWU(wu, lvl, fmt, args...) \
	LOGP(aworker_log_cat, lvl, "%suser '%s' (cs7 %u ssn %u, ref %u): " fmt, g_w.prefix, (wu)->name, \
	     (wu)->cs7_id, (wu)->ssn, (wu)->user_ref, ## args)

/***********************************************************************
 * Helpers
 ***********************************************************************/

static struct aworker_wuser *user_by_ref(uint32_t user_ref)
{
	struct aworker_wuser *wu;

	llist_for_each_entry(wu, &g_w.users, entry) {
		if (wu->user_ref == user_ref)
			return wu;
	}
	return NULL;
}

static struct aworker_wuser *user_by_ssn(uint16_t ssn)
{
	struct aworker_wuser *wu;

	llist_for_each_entry(wu, &g_w.users, entry) {
		if (wu->ssn == ssn)
			return wu;
	}
	return NULL;
}

/***********************************************************************
 * The SCCP connections a detach must release
 ***********************************************************************/

static unsigned int ms_since_ts(const struct timespec *t0)
{
	struct timespec t;
	osmo_clock_gettime(CLOCK_MONOTONIC, &t);
	return (t.tv_sec - t0->tv_sec) * 1000 + (t.tv_nsec - t0->tv_nsec) / 1000000;
}

static struct aworker_wconn *wconn_find(struct aworker_wuser *wu, uint32_t conn_id)
{
	struct aworker_wconn *c;

	llist_for_each_entry(c, &wu->conns, entry) {
		if (c->conn_id == conn_id)
			return c;
	}
	return NULL;
}

static void wconn_del(struct aworker_wconn *c)
{
	llist_del(&c->entry);
	talloc_free(c);
}

/* Forget the released connections that are gone. SCOC reports the end of a release we requested to nobody (RLC in
 * DISCONN_PEND, or CREF / a timeout in WAIT_CONN_CONF: no N-DISCONNECT.ind), so nothing else would ever remove them. */
static void wconns_purge(struct aworker_wuser *wu)
{
	struct aworker_wconn *c, *c2;

	llist_for_each_entry_safe(c, c2, &wu->conns, entry) {
		if ((c->st == WC_RELEASING || c->disconn_requested)
		    && !osmo_sccp_conn_id_exists(g_w.sccp, c->conn_id))
			wconn_del(c);
	}
}

static struct aworker_wconn *wconn_set(struct aworker_wuser *wu, uint32_t conn_id, enum wconn_state st)
{
	struct aworker_wconn *c;

	if (st == WC_OUT_PEND || st == WC_IN_PEND)
		wconns_purge(wu);	/* a new connection: so the list is bounded by the connections that exist */
	c = wconn_find(wu, conn_id);
	if (!c) {
		c = talloc_zero(wu, struct aworker_wconn);
		if (!c)
			return NULL;
		c->conn_id = conn_id;
		llist_add_tail(&c->entry, &wu->conns);
	}
	c->st = st;
	c->disconn_requested = false;
	return c;
}

/* An executed TX_CONN_REQ / TX_CONN_RESP / TX_DISCONN (the helper returned >= 0). */
static void track_tx(struct aworker_wuser *wu, uint8_t type, uint32_t conn_id)
{
	struct aworker_wconn *c = wconn_find(wu, conn_id);

	switch (type) {
	case AWORKER_IPC_MT_TX_CONN_REQ:
		wconn_set(wu, conn_id, WC_OUT_PEND);
		return;
	case AWORKER_IPC_MT_TX_CONN_RESP:
		wconn_set(wu, conn_id, WC_ACTIVE);
		return;
	case AWORKER_IPC_MT_TX_DISCONN:
		if (!c)
			return;
		if (c->st == WC_ACTIVE)
			c->st = WC_RELEASING;
		else if (c->st == WC_OUT_PEND)
			c->disconn_requested = true;
		else if (c->st == WC_IN_PEND)
			wconn_del(c);	/* CREF: the connection is gone */
		return;
	default:
		return;
	}
}

/* An indication delivered (or, detaching, received) for a user. */
static void track_up(struct aworker_wuser *wu, const struct osmo_scu_prim *prim)
{
	struct aworker_wconn *c;

	switch (OSMO_PRIM_HDR(&prim->oph)) {
	case OSMO_PRIM(OSMO_SCU_PRIM_N_CONNECT, PRIM_OP_INDICATION):
		wconn_set(wu, prim->u.connect.conn_id, WC_IN_PEND);
		return;
	case OSMO_PRIM(OSMO_SCU_PRIM_N_CONNECT, PRIM_OP_CONFIRM):
		if ((c = wconn_find(wu, prim->u.connect.conn_id)) && c->st == WC_OUT_PEND)
			c->st = WC_ACTIVE;
		return;
	case OSMO_PRIM(OSMO_SCU_PRIM_N_DISCONNECT, PRIM_OP_INDICATION):
		if ((c = wconn_find(wu, prim->u.disconnect.conn_id)) && !c->watched)
			wconn_del(c);	/* a watched one is counted by the poll */
		return;
	default:
		return;
	}
}

/* Send one encoded record to the BSC. A failure takes the data link down, which detaches. While detached the record is
 * dropped. */
static void link_send(struct msgb *rec, const char *what)
{
	int rc;

	if (!g_w.data) {
		LOGAW(LOGL_NOTICE, "not attached to a BSC: dropping %s\n", what);
		msgb_free(rec);
		return;
	}
	rc = aworker_ipc_link_send(g_w.data, rec, NULL);
	if (rc < 0)
		LOGAW(LOGL_ERROR, "cannot send %s to the BSC: %s\n", what, strerror(-rc));
}

/* Send a control record (CS7_INFO, STATE, GOODBYE) to the Supervisor. */
static void ctrl_send(struct msgb *rec, const char *what)
{
	int rc = aworker_ipc_link_send(g_w.link, rec, NULL);

	if (rc < 0)
		LOGAW(LOGL_ERROR, "cannot send %s to the Supervisor: %s\n", what, strerror(-rc));
}

static void tx_failed(const struct aworker_wuser *wu, uint32_t ref_seq, uint8_t ref_type, uint8_t disposition,
		      uint16_t code, uint32_t conn_id, int32_t lib_rc, uint8_t post_conn)
{
	struct aworker_ipc_tx_failed f = {
		.ref_seq = ref_seq,
		.ref_type = ref_type,
		.disposition = disposition,
		.code = code,
		.conn_id = conn_id,
		.lib_rc = lib_rc,
		.post_conn = post_conn,
	};
	struct msgb *rec;
	int rc;

	rc = aworker_ipc_enc_tx_failed(g_w.ctx, &rec, wu->user_ref, &f);
	if (rc < 0) {
		LOGWU(wu, LOGL_ERROR, "cannot encode TX_FAILED for %s: %s\n",
		      aworker_ipc_msg_type_name(ref_type), strerror(-rc));
		return;
	}
	link_send(rec, "TX_FAILED");
}

/* Report that the libosmo-sigtran helper was not called at all. */
static void tx_not_executed(const struct aworker_wuser *wu, const struct aworker_ipc_msg *m, uint16_t code,
			    uint32_t conn_id)
{
	LOGWU(wu, LOGL_ERROR, "%s (seq %u, conn_id %u) not executed: code %u\n",
	      aworker_ipc_msg_type_name(m->type), m->seq, conn_id, code);
	tx_failed(wu, m->seq, m->type, AWORKER_IPC_TXF_NOT_EXECUTED, code, conn_id, 0,
		  AWORKER_IPC_POST_CONN_NA);
}

/* Report the result of a libosmo-sigtran helper that was called and failed. */
static void tx_executed(const struct aworker_wuser *wu, const struct aworker_ipc_msg *m, int lib_rc,
			uint32_t conn_id)
{
	uint8_t post_conn = AWORKER_IPC_POST_CONN_NA;

	if (lib_rc >= 0)
		return;
	if (m->type != AWORKER_IPC_MT_TX_UNITDATA)
		post_conn = osmo_sccp_conn_id_exists(g_w.sccp, conn_id) ? AWORKER_IPC_POST_CONN_PRESENT
									    : AWORKER_IPC_POST_CONN_ABSENT;
	LOGWU(wu, LOGL_ERROR, "%s (seq %u, conn_id %u) failed in libosmo-sigtran: rc %d."
	      " Whether anything reached the network is unknown; it is NOT retried here.\n",
	      aworker_ipc_msg_type_name(m->type), m->seq, conn_id, lib_rc);
	tx_failed(wu, m->seq, m->type, AWORKER_IPC_TXF_EXECUTED_ERROR, AWORKER_IPC_TXF_LIB_ERROR, conn_id,
		  lib_rc, post_conn);
}

/* A msgb holding exactly the DATA of a received record, for the osmo_sccp_tx_*_msg() helpers. On allocation
 * failure the link is closed (and the worker detaches), as everywhere else in this IPC: there is no protocol code
 * for "out of memory", and silently reporting a different reason would misinform the BSC. */
static struct msgb *data_to_msgb(const struct aworker_ipc_data *d)
{
	struct msgb *msg = msgb_alloc_c(g_w.ctx, OSMO_MAX(d->len, 1), "aworker-ipc tx data");

	if (!msg) {
		LOGAW(LOGL_FATAL, "cannot allocate a %u octet msgb for a transmit request; closing link\n",
		      d->len);
		aworker_ipc_link_close(g_w.data);
		return NULL;
	}
	if (d->len)
		memcpy(msgb_put(msg, d->len), d->buf, d->len);
	return msg;
}

/***********************************************************************
 * SCCP -> BSC
 ***********************************************************************/

/* osmo_prim_cb of every SCCP user this worker binds: forward the primitive to the BSC. */
static int worker_sap_up(struct osmo_prim_hdr *oph, void *_scu)
{
	struct osmo_sccp_user *scu = _scu;
	struct aworker_wuser *wu = osmo_sccp_user_get_priv(scu);
	struct osmo_scu_prim *prim = (struct osmo_scu_prim *)oph;
	const uint8_t *data = NULL;
	unsigned int len = 0;
	struct msgb *rec;
	int rc;

	OSMO_ASSERT(wu);

	/* DETACHING: nothing reaches a BSC any more. A new connection is refused at once, a
	 * connectionless indication is dropped and counted; the others only update what the release is waiting for. */
	if (g_w.detaching) {
		switch (OSMO_PRIM_HDR(oph)) {
		case OSMO_PRIM(OSMO_SCU_PRIM_N_CONNECT, PRIM_OP_INDICATION):
			rc = osmo_sccp_tx_disconn(scu, prim->u.connect.conn_id, NULL, 0);
			g_w.rep.refused_new++;
			LOGWU(wu, LOGL_NOTICE, "detaching: new connection %u refused (CREF, rc %d)\n",
			      prim->u.connect.conn_id, rc);
			break;
		case OSMO_PRIM(OSMO_SCU_PRIM_N_UNITDATA, PRIM_OP_INDICATION):
		case OSMO_PRIM(OSMO_SCU_PRIM_N_NOTICE, PRIM_OP_INDICATION):
		case OSMO_PRIM(OSMO_SCU_PRIM_N_STATE, PRIM_OP_INDICATION):
		case OSMO_PRIM(OSMO_SCU_PRIM_N_PCSTATE, PRIM_OP_INDICATION):
			g_w.rep.dropped_connectionless++;
			break;
		default:
			track_up(wu, prim);
			break;
		}
		msgb_free(oph->msg);
		return 0;
	}
	track_up(wu, prim);

	/* N-STATE.ind and N-PCSTATE.ind carry no user data in this protocol (and osmo-bsc reads none). */
	if (oph->primitive != OSMO_SCU_PRIM_N_STATE && oph->primitive != OSMO_SCU_PRIM_N_PCSTATE
	    && oph->msg && msgb_l2(oph->msg) && msgb_l2len(oph->msg) > 0) {
		data = msgb_l2(oph->msg);
		len = msgb_l2len(oph->msg);
	}

	rc = aworker_ipc_enc_scu_up(g_w.ctx, &rec, wu->user_ref, prim, data, len);
	if (rc < 0) {
		/* -ENOTSUP: a primitive the protocol does not carry (and that osmo-bsc does not act on either);
		 * -EMSGSIZE: more user data than the IPC transport carries. Both are dropped, loudly. */
		LOGWU(wu, rc == -ENOTSUP ? LOGL_INFO : LOGL_ERROR,
		      "dropping %s.%s (%u octets of data): %s\n", osmo_scu_prim_type_name(oph->primitive),
		      get_value_string(osmo_prim_op_names, oph->operation), len, strerror(-rc));
		msgb_free(oph->msg);
		return 0;
	}
	link_send(rec, "SCU_UP");
	msgb_free(oph->msg);
	return 0;
}

/***********************************************************************
 * BSC -> SCCP
 ***********************************************************************/

static void handle_user_bind(const struct aworker_ipc_msg *m)
{
	const struct aworker_ipc_user_bind *b = &m->u.user_bind;
	struct aworker_wuser *wu;
	struct msgb *rec;
	uint16_t result;
	int rc;

	if (user_by_ref(m->user_ref)) {
		LOGAW(LOGL_ERROR, "USER_BIND with user_ref %u already in use; closing link\n", m->user_ref);
		aworker_ipc_link_close(g_w.data);
		return;
	}

	if (b->cs7_id != g_w.cs7_id) {
		LOGAW(LOGL_ERROR, "USER_BIND '%s' for cs7 instance %u, which this worker does not own\n",
		      b->name, b->cs7_id);
		result = AWORKER_IPC_BIND_NO_SUCH_CS7;
		goto reply;
	}
	if (user_by_ssn(b->ssn)) {
		LOGAW(LOGL_ERROR, "USER_BIND '%s': cs7 instance %u SSN %u is already bound\n", b->name,
		      b->cs7_id, b->ssn);
		result = AWORKER_IPC_BIND_ALREADY_BOUND;
		goto reply;
	}

	wu = talloc_zero(g_w.ctx, struct aworker_wuser);
	if (!wu) {
		result = AWORKER_IPC_BIND_FAILED;
		goto reply;
	}
	wu->user_ref = m->user_ref;
	wu->cs7_id = b->cs7_id;
	wu->ssn = b->ssn;
	OSMO_STRLCPY_ARRAY(wu->name, b->name);
	INIT_LLIST_HEAD(&wu->conns);

	wu->scu = osmo_sccp_user_bind(g_w.sccp, wu->name, worker_sap_up, wu->ssn);
	if (!wu->scu) {
		LOGAW(LOGL_ERROR, "USER_BIND '%s': osmo_sccp_user_bind() failed for cs7 instance %u SSN %u\n",
		      b->name, b->cs7_id, b->ssn);
		talloc_free(wu);
		result = AWORKER_IPC_BIND_FAILED;
		goto reply;
	}
	osmo_sccp_user_set_priv(wu->scu, wu);
	llist_add_tail(&wu->entry, &g_w.users);
	LOGWU(wu, LOGL_NOTICE, "SCCP user bound\n");
	result = AWORKER_IPC_BIND_OK;

reply:
	rc = aworker_ipc_enc_user_bind_result(g_w.ctx, &rec, m->user_ref, result);
	if (rc < 0) {
		LOGAW(LOGL_ERROR, "cannot encode USER_BIND_RESULT: %s\n", strerror(-rc));
		return;
	}
	link_send(rec, "USER_BIND_RESULT");
}

static void user_free(struct aworker_wuser *wu)
{
	llist_del(&wu->entry);
	if (wu->scu)
		osmo_sccp_user_unbind(wu->scu);
	talloc_free(wu);
}

static void handle_user_unbind(const struct aworker_ipc_msg *m)
{
	struct aworker_wuser *wu = user_by_ref(m->user_ref);

	if (!wu) {
		LOGAW(LOGL_NOTICE, "USER_UNBIND for unknown user_ref %u, ignoring\n", m->user_ref);
		return;
	}
	LOGWU(wu, LOGL_NOTICE, "SCCP user unbound\n");
	user_free(wu);
}

static void handle_tx(const struct aworker_ipc_msg *m)
{
	struct aworker_wuser *wu = user_by_ref(m->user_ref);
	uint32_t conn_id = AWORKER_IPC_CONN_ID_NONE;
	struct msgb *data;
	int rc;

	switch (m->type) {
	case AWORKER_IPC_MT_TX_CONN_REQ:
		conn_id = m->u.tx_conn_req.conn_id;
		break;
	case AWORKER_IPC_MT_TX_CONN_RESP:
		conn_id = m->u.tx_conn_resp.conn_id;
		break;
	case AWORKER_IPC_MT_TX_DATA:
		conn_id = m->u.tx_data.conn_id;
		break;
	case AWORKER_IPC_MT_TX_DISCONN:
		conn_id = m->u.tx_disconn.conn_id;
		break;
	default:
		break;
	}

	if (!wu) {
		/* No user: there is nobody to attribute a TX_FAILED to either, so just report it on the link. */
		struct aworker_ipc_tx_failed f = {
			.ref_seq = m->seq,
			.ref_type = m->type,
			.disposition = AWORKER_IPC_TXF_NOT_EXECUTED,
			.code = AWORKER_IPC_TXF_NO_SUCH_USER,
			.conn_id = conn_id,
		};
		struct msgb *rec;

		LOGAW(LOGL_ERROR, "%s (seq %u) for unknown user_ref %u\n", aworker_ipc_msg_type_name(m->type),
		      m->seq, m->user_ref);
		if (aworker_ipc_enc_tx_failed(g_w.ctx, &rec, m->user_ref, &f) == 0)
			link_send(rec, "TX_FAILED");
		return;
	}

	/* The transport accepts more user data than the pinned libosmo-sigtran transmit path can encode. The BSC
	 * checks this too; checking again here is what keeps a malformed or oversized request from
	 * reaching an encoder that would panic, drop the data or emit a wrong length. */
	if (m->type != AWORKER_IPC_MT_TX_DISCONN
	    && aworker_ipc_sccp_check_data(m->type, m->data.len) < 0) {
		tx_not_executed(wu, m, AWORKER_IPC_TXF_DATA_TOO_LONG, conn_id);
		return;
	}

	switch (m->type) {
	case AWORKER_IPC_MT_TX_UNITDATA:
		if (!(data = data_to_msgb(&m->data)))
			return;
		rc = osmo_sccp_tx_unitdata_msg(wu->scu, &m->u.tx_unitdata.calling, &m->u.tx_unitdata.called,
					       data);
		tx_executed(wu, m, rc, conn_id);
		return;

	case AWORKER_IPC_MT_TX_CONN_REQ:
		if (osmo_sccp_conn_id_exists(g_w.sccp, conn_id)) {
			tx_not_executed(wu, m, AWORKER_IPC_TXF_CONN_ID_IN_USE, conn_id);
			return;
		}
		if (!(data = data_to_msgb(&m->data)))
			return;
		rc = osmo_sccp_tx_conn_req_msg(wu->scu, conn_id,
					       m->u.tx_conn_req.calling_present ? &m->u.tx_conn_req.calling
										: NULL,
					       &m->u.tx_conn_req.called, data);
		if (rc >= 0)
			track_tx(wu, m->type, conn_id);
		tx_executed(wu, m, rc, conn_id);
		return;

	case AWORKER_IPC_MT_TX_CONN_RESP:
		if (!osmo_sccp_conn_id_exists(g_w.sccp, conn_id)) {
			tx_not_executed(wu, m, AWORKER_IPC_TXF_CONN_UNKNOWN, conn_id);
			return;
		}
		rc = osmo_sccp_tx_conn_resp(wu->scu, conn_id, &m->u.tx_conn_resp.resp, m->data.buf, m->data.len);
		if (rc >= 0)
			track_tx(wu, m->type, conn_id);
		tx_executed(wu, m, rc, conn_id);
		return;

	case AWORKER_IPC_MT_TX_DATA:
		if (!osmo_sccp_conn_id_exists(g_w.sccp, conn_id)) {
			tx_not_executed(wu, m, AWORKER_IPC_TXF_CONN_UNKNOWN, conn_id);
			return;
		}
		if (!(data = data_to_msgb(&m->data)))
			return;
		rc = osmo_sccp_tx_data_msg(wu->scu, conn_id, data);
		tx_executed(wu, m, rc, conn_id);
		return;

	case AWORKER_IPC_MT_TX_DISCONN:
		if (!osmo_sccp_conn_id_exists(g_w.sccp, conn_id)) {
			tx_not_executed(wu, m, AWORKER_IPC_TXF_CONN_UNKNOWN, conn_id);
			return;
		}
		rc = osmo_sccp_tx_disconn(wu->scu, conn_id,
					  m->u.tx_disconn.resp_present ? &m->u.tx_disconn.resp : NULL,
					  m->u.tx_disconn.cause);
		if (rc >= 0)
			track_tx(wu, m->type, conn_id);
		tx_executed(wu, m, rc, conn_id);
		return;

	default:
		OSMO_ASSERT(0);
	}
}

/***********************************************************************
 * IPC link call-backs
 ***********************************************************************/

static void send_cs7_info(void);
static void handle_attach(struct aworker_ipc_link *link, const struct aworker_ipc_msg *m);
static void handle_detach(const struct aworker_ipc_msg *m);

static void w_ready_cb(struct aworker_ipc_link *link, const struct aworker_ipc_hello *peer)
{
	LOGAW(LOGL_INFO, "IPC handshake with the Supervisor complete (pid %u, ident '%s')\n", peer->pid,
	      peer->ident);
	g_w.boot_nonce = peer->id.boot_nonce;
	send_cs7_info();
}

static bool user_rx(const struct aworker_ipc_msg *m)
{
	switch (m->type) {
	case AWORKER_IPC_MT_USER_BIND:
		handle_user_bind(m);
		return true;
	case AWORKER_IPC_MT_USER_UNBIND:
		handle_user_unbind(m);
		return true;
	case AWORKER_IPC_MT_TX_UNITDATA:
	case AWORKER_IPC_MT_TX_CONN_REQ:
	case AWORKER_IPC_MT_TX_CONN_RESP:
	case AWORKER_IPC_MT_TX_DATA:
	case AWORKER_IPC_MT_TX_DISCONN:
		handle_tx(m);
		return true;
	default:
		return false;
	}
}

static void w_rx_cb(struct aworker_ipc_link *link, const struct aworker_ipc_msg *m)
{
	switch (m->type) {
	case AWORKER_IPC_MT_ATTACH:
		handle_attach(link, m);
		return;
	case AWORKER_IPC_MT_DETACH:
		handle_detach(m);
		return;
	case AWORKER_IPC_MT_GOODBYE:
		LOGAW(LOGL_NOTICE, "the Supervisor says GOODBYE (reason %u); shutting down\n", m->u.goodbye_reason);
		g_w.exit_code = AWORKER_EXIT_OK;
		aworker_ipc_link_close(link);
		return;
	default:
		/* The control link's class set and aworker_ipc_dec() already rejected everything else. */
		LOGAW(LOGL_ERROR, "unexpected %s from the Supervisor; closing link\n", aworker_ipc_msg_type_name(m->type));
		aworker_ipc_link_close(link);
		return;
	}
}

/***********************************************************************
 * Attaching to and detaching from a BSC session
 ***********************************************************************/

static void send_state(uint32_t session_id, uint8_t state, uint8_t cause, uint16_t users_unbound)
{
	struct msgb *rec;

	if (aworker_ipc_enc_state(g_w.ctx, &rec, session_id, state, cause, users_unbound) < 0) {
		LOGAW(LOGL_ERROR, "cannot encode STATE\n");
		return;
	}
	ctrl_send(rec, "STATE");
}

/* How often a detaching worker looks whether the connections it released are gone. */
#define DETACH_POLL_US	2000

/* Is the Application Server of the cs7 instance active (can anything be sent at all)? */
static bool cs7_transport_up(void)
{
	struct osmo_ss7_as *as = osmo_ss7_as_find_by_proto(g_w.ss7, g_w.proto);
	return as && osmo_ss7_as_active(as);
}

/* The end of the detach (every release confirmed, or the window over): what is
 * still watched is unconfirmed; unbind every SCCP user (libosmo-sigtran frees what remains, silently); DETACHED, with
 * the report. */
static void detach_finish(void)
{
	struct aworker_wuser *wu, *wu2;
	struct aworker_wconn *c, *c2;
	unsigned int n = 0;

	osmo_timer_del(&g_w.win_timer);
	osmo_timer_del(&g_w.poll_timer);
	llist_for_each_entry_safe(wu, wu2, &g_w.users, entry) {
		llist_for_each_entry_safe(c, c2, &wu->conns, entry) {
			if (!c->watched)
				continue;
			if (osmo_sccp_conn_id_exists(g_w.sccp, c->conn_id)) {
				g_w.rep.unconfirmed++;
				LOGWU(wu, LOGL_NOTICE, "detach: connection %u not released within %u ms\n", c->conn_id,
				      g_w.rep.window_ms);
			} else {
				g_w.rep.confirmed++;
			}
		}
		LOGWU(wu, LOGL_NOTICE, "SCCP user unbound (detach)\n");
		user_free(wu);
		n++;
	}
	g_w.rep.users_unbound = (uint16_t)OSMO_MIN(n, 0xffff);
	g_w.detaching = false;
	LOGAW(LOGL_NOTICE, "detached from session %u (%s) after %u ms: %u SCCP user(s) unbound; releases: %u confirmed,"
	      " %u unconfirmed, %u not issued, %u transport down; %u awaiting CC, %u incoming refused; during the window"
	      " %u new refused, %u connectionless dropped; SS7 and SCTP unchanged\n", g_w.detach_session,
	      aworker_ipc_state_cause_name(g_w.detach_cause), ms_since_ts(&g_w.detach_t0), n, g_w.rep.confirmed,
	      g_w.rep.unconfirmed, g_w.rep.not_issued, g_w.rep.not_issued_transport_down, g_w.rep.pending_conn_conf,
	      g_w.rep.refused_incoming, g_w.rep.refused_new, g_w.rep.dropped_connectionless);
	{
		struct msgb *rec;
		if (aworker_ipc_enc_state_report(g_w.ctx, &rec, g_w.detach_session, AWORKER_IPC_ATT_DETACHED,
						 g_w.detach_cause, &g_w.rep) == 0)
			ctrl_send(rec, "STATE");
	}
}

/* During the window: a watched connection that is gone was released by the peer (its RLC, or its own RLSD). \returns
 * whether there is still one to wait for. */
static bool detach_poll(void)
{
	struct aworker_wuser *wu;
	struct aworker_wconn *c, *c2;
	bool any = false;

	llist_for_each_entry(wu, &g_w.users, entry) {
		llist_for_each_entry_safe(c, c2, &wu->conns, entry) {
			if (!c->watched && !c->wait_cc)
				continue;
			if (osmo_sccp_conn_id_exists(g_w.sccp, c->conn_id)) {
				any = true;
				continue;
			}
			if (c->wait_cc) {
				wconn_del(c);	/* counted already (pending_conn_conf) */
				continue;
			}
			g_w.rep.confirmed++;
			LOGWU(wu, LOGL_NOTICE, "detach: connection %u released, gone %u ms after the request\n",
			      c->conn_id, ms_since_ts(&c->rel_at));
			wconn_del(c);
		}
	}
	return any;
}

static void poll_timer_cb(void *data)
{
	if (!g_w.detaching)
		return;
	if (detach_poll())
		osmo_timer_schedule(&g_w.poll_timer, 0, DETACH_POLL_US);
	else
		detach_finish();	/* nothing left to wait for: no need to sit out the window */
}

static void win_timer_cb(void *data)
{
	if (!g_w.detaching)
		return;
	detach_poll();
	detach_finish();
}

/* DETACHING: stop accepting, request the release of every SCCP connection that still exists, wait
 * until all of them are gone, at most for the window, then unbind and report. SS7, ASP/AS and SCTP are never touched.
 * Until the unbind the SSN looks available to the MSC (SST answered SSA) and no new BSC is admitted: it is not put off
 * any longer than there is a release to wait for. */
static void detach(uint8_t cause)
{
	struct aworker_wuser *wu;
	struct aworker_wconn *c, *c2;
	unsigned int watched = 0;
	int rc;

	if (!g_w.data || g_w.detaching)
		return;
	/* Freed here even from within its own call-back: the link defers that until the call-back returns. */
	aworker_ipc_link_free(g_w.data);
	g_w.data = NULL;
	g_w.detaching = true;
	g_w.detach_session = g_w.session_id;
	g_w.session_id = 0;
	g_w.detach_cause = cause;
	memset(&g_w.rep, 0, sizeof(g_w.rep));
	g_w.rep.window_ms = aworker_cfg()->detach_release_timeout_ms;
	osmo_clock_gettime(CLOCK_MONOTONIC, &g_w.detach_t0);

	llist_for_each_entry(wu, &g_w.users, entry) {
		llist_for_each_entry_safe(c, c2, &wu->conns, entry) {
			if (!osmo_sccp_conn_id_exists(g_w.sccp, c->conn_id)) {
				wconn_del(c);	/* ended already */
				continue;
			}
			if (!cs7_transport_up()) {
				g_w.rep.not_issued_transport_down++;
				wconn_del(c);
				continue;
			}
			switch (c->st) {
			case WC_RELEASING:
				/* A release is in progress (DISCONN_PEND): no second RLSD. */
				c->watched = true;
				osmo_clock_gettime(CLOCK_MONOTONIC, &c->rel_at);
				watched++;
				continue;
			case WC_ACTIVE:
				osmo_clock_gettime(CLOCK_MONOTONIC, &c->rel_at);
				rc = osmo_sccp_tx_disconn(wu->scu, c->conn_id, NULL, 0);
				if (rc < 0) {
					g_w.rep.not_issued++;
					LOGWU(wu, LOGL_ERROR, "detach: release of connection %u not issued: rc %d\n",
					      c->conn_id, rc);
					wconn_del(c);
					continue;
				}
				c->watched = true;
				watched++;
				continue;
			case WC_OUT_PEND:
				/* Our CR is not confirmed yet: SCOC sends no RLSD now (CONN_PEND_OUT -> WAIT_CONN_CONF). */
				rc = c->disconn_requested ? 0 : osmo_sccp_tx_disconn(wu->scu, c->conn_id, NULL, 0);
				if (rc < 0) {
					g_w.rep.not_issued++;
					wconn_del(c);
					continue;
				}
				g_w.rep.pending_conn_conf++;
				/* Kept: should the CC come within the window, SCOC answers it with the RLSD. */
				c->wait_cc = true;
				continue;
			case WC_IN_PEND:
				/* The peer's CR not answered: refused (CREF). */
				rc = osmo_sccp_tx_disconn(wu->scu, c->conn_id, NULL, 0);
				if (rc < 0)
					g_w.rep.not_issued++;
				else
					g_w.rep.refused_incoming++;
				wconn_del(c);
				continue;
			}
		}
	}
	LOGAW(LOGL_NOTICE, "detaching from session %u (%s): %u release(s) requested or in progress, window %u ms\n",
	      g_w.detach_session, aworker_ipc_state_cause_name(cause), watched, g_w.rep.window_ms);
	/* From the event loop, never from here: this may run within a call-back of the very user to be unbound. */
	osmo_timer_schedule(&g_w.poll_timer, 0, watched ? DETACH_POLL_US : 0);
	osmo_timer_schedule(&g_w.win_timer, g_w.rep.window_ms / 1000, (g_w.rep.window_ms % 1000) * 1000);
}

static void d_ready_cb(struct aworker_ipc_link *link, const struct aworker_ipc_hello *peer)
{
	LOGAW(LOGL_NOTICE, "data link of session %u up (BSC pid %u, ident '%s')\n", g_w.session_id, peer->pid,
	      peer->ident);
}

static void d_rx_cb(struct aworker_ipc_link *link, const struct aworker_ipc_msg *m)
{
	if (user_rx(m))
		return;
	/* The data link's class set admits nothing else but LINK records, which the link handles itself. */
	LOGAW(LOGL_ERROR, "unexpected %s on the data link; closing it\n", aworker_ipc_msg_type_name(m->type));
	aworker_ipc_link_close(link);
}

static void d_closed_cb(struct aworker_ipc_link *link, const struct aworker_ipc_link_close_info *info)
{
	bool eof = info->reason == AWORKER_IPC_CLOSE_PEER_EOF;

	if (link != g_w.data)
		return;
	LOGAW(eof ? LOGL_NOTICE : LOGL_ERROR, "data link of session %u closed: %s (%d)%s\n", g_w.session_id,
	      aworker_ipc_close_reason_name(info->reason), info->err, eof ? ": the BSC end is gone" : "");
	detach(eof ? AWORKER_IPC_SC_DATA_EOF : AWORKER_IPC_SC_DATA_ERROR);
}

static const struct aworker_ipc_link_ops d_link_ops = {
	.ready_cb = d_ready_cb,
	.rx_cb = d_rx_cb,
	.closed_cb = d_closed_cb,
};

static void handle_attach(struct aworker_ipc_link *link, const struct aworker_ipc_msg *m)
{
	struct aworker_ipc_link_cfg cfg = {
		.role = AWORKER_IPC_ROLE_WORKER,
		.pid = (uint32_t)getpid(),
		.ident = aworker_program_name,
		.log_cat = aworker_log_cat,
		.classes = AWORKER_IPC_CLASS_DATA,
		/* Only the BSC end of this very session, for this very process, completes the handshake. */
		.id = { .boot_nonce = g_w.boot_nonce, .incarnation = m->u.attach.incarnation,
			.session_id = m->u.attach.session_id },
	};
	int fd, rc;

	if (g_w.detaching) {
		LOGAW(LOGL_ERROR, "ATTACH to session %u refused: still detaching from session %u\n",
		      m->u.attach.session_id, g_w.detach_session);
		send_state(m->u.attach.session_id, AWORKER_IPC_ATT_DETACHED, AWORKER_IPC_SC_ATTACH_REFUSED, 0);
		return;
	}
	if (g_w.data) {
		/* The descriptor is not taken: the link closes it when this call-back returns. */
		LOGAW(LOGL_ERROR, "ATTACH to session %u refused: attached to session %u (ATTACH only while"
		      " DETACHED)\n", m->u.attach.session_id, g_w.session_id);
		send_state(m->u.attach.session_id, AWORKER_IPC_ATT_ATTACHED, AWORKER_IPC_SC_ATTACH_REFUSED, 0);
		return;
	}
	if (!aworker_incarnation || m->u.attach.incarnation != aworker_incarnation) {
		LOGAW(LOGL_ERROR, "ATTACH to session %u refused: it is for incarnation %u, this process is %u\n",
		      m->u.attach.session_id, m->u.attach.incarnation, aworker_incarnation);
		send_state(m->u.attach.session_id, AWORKER_IPC_ATT_DETACHED, AWORKER_IPC_SC_ATTACH_REFUSED, 0);
		return;
	}
	fd = aworker_ipc_link_take_fd(link);
	rc = aworker_ipc_link_alloc(&g_w.data, g_w.ctx, fd, &cfg, &d_link_ops, NULL);
	if (rc < 0) {
		/* aworker_ipc_link_alloc() leaves the descriptor to us on failure. */
		close(fd);
		g_w.data = NULL;
		LOGAW(LOGL_ERROR, "ATTACH to session %u refused: cannot set up the data link: %s\n",
		      m->u.attach.session_id, strerror(-rc));
		send_state(m->u.attach.session_id, AWORKER_IPC_ATT_DETACHED, AWORKER_IPC_SC_ATTACH_REFUSED, 0);
		return;
	}
	g_w.session_id = m->u.attach.session_id;
	LOGAW(LOGL_NOTICE, "attached to session %u\n", g_w.session_id);
	send_state(g_w.session_id, AWORKER_IPC_ATT_ATTACHED, AWORKER_IPC_SC_ATTACH_OK, 0);
}

static void handle_detach(const struct aworker_ipc_msg *m)
{
	if (g_w.data && g_w.session_id == m->u.detach.session_id) {
		detach(AWORKER_IPC_SC_DETACH_REQ);
		return;
	}
	if (g_w.detaching && g_w.detach_session == m->u.detach.session_id) {
		/* Its STATE follows at the end of the window. */
		LOGAW(LOGL_INFO, "DETACH from session %u: detaching already\n", m->u.detach.session_id);
		return;
	}
	/* Idempotent: not attached to that session (any more). */
	LOGAW(LOGL_INFO, "DETACH from session %u: not attached to it%s\n", m->u.detach.session_id,
	      g_w.data ? " (attached to another session)" : "");
	send_state(m->u.detach.session_id, AWORKER_IPC_ATT_DETACHED, AWORKER_IPC_SC_DETACH_REQ, 0);
}

static void w_closed_cb(struct aworker_ipc_link *link, const struct aworker_ipc_link_close_info *info)
{
	LOGAW(info->reason == AWORKER_IPC_CLOSE_LOCAL ? LOGL_NOTICE : LOGL_ERROR,
	      "IPC link closed: %s (%d), last record written %u, last queued %u\n",
	      aworker_ipc_close_reason_name(info->reason), info->err, info->last_written_seq,
	      info->last_queued_seq);
	if (info->reason != AWORKER_IPC_CLOSE_LOCAL)
		g_w.exit_code = AWORKER_EXIT_LINK;
	g_w.link_down = true;
	osmo_select_shutdown_request();
}

static const struct aworker_ipc_link_ops w_link_ops = {
	.ready_cb = w_ready_cb,
	.rx_cb = w_rx_cb,
	.closed_cb = w_closed_cb,
};

/***********************************************************************
 * Start-up
 ***********************************************************************/

static void w_signal_handler(int sig)
{
	switch (sig) {
	case SIGINT:
	case SIGTERM:
		/* Asynchronous-signal-safe enough for a shutdown request flag. */
		osmo_select_shutdown_request();
		break;
	default:
		break;
	}
}

/* Default point-code of the BSC, identical to the in-process mode (osmo_bsc_sigtran.c). */
#define BSC_DEFAULT_PC "0.23.3"

/* The view was parsed: attach an SCCP instance to what that made of the worker's cs7 instance. c: that instance's section in
 * the text (the public libosmo-sigtran API cannot enumerate ASPs, so the protocol is taken from there). */
static int cs7_setup(const struct aworker_cfg_cs7 *c)
{
	char inst_name[32];

	if (c->proto_conflict || c->proto == OSMO_SS7_ASP_PROT_NONE) {
		LOGAW(LOGL_FATAL, "cs7 instance %u (line %u) must name exactly one ASP protocol\n", g_w.cs7_id, c->lineno);
		return -EINVAL;
	}
	/* xua_as_encode_msg() of the pinned libosmo-sigtran only encodes M3UA and IPA and calls OSMO_ASSERT(0) for an SUA
	 * Application Server, so the first message sent towards an SUA peer would abort the process. */
	if (c->proto == OSMO_SS7_ASP_PROT_SUA) {
		LOGAW(LOGL_FATAL, "cs7 instance %u is configured for SUA, which the installed libosmo-sigtran cannot transmit."
		      " Use M3UA.\n", g_w.cs7_id);
		return -ENOTSUP;
	}
	g_w.proto = c->proto;
	g_w.ss7 = osmo_ss7_instance_find(g_w.cs7_id);
	if (!g_w.ss7) {
		LOGAW(LOGL_FATAL, "cs7 instance %u was not created by parsing the configuration snapshot\n", g_w.cs7_id);
		return -EINVAL;
	}

	snprintf(inst_name, sizeof(inst_name), "A-%u-%s", g_w.cs7_id, osmo_ss7_asp_protocol_name(g_w.proto));
	LOGAW(LOGL_NOTICE, "initializing SCCP for A/%s on cs7 instance %u\n", osmo_ss7_asp_protocol_name(g_w.proto),
	      g_w.cs7_id);
	/* The same call the in-process mode makes: it reuses the ASP and AS the configuration created (which libosmo-sigtran
	 * already started while reading it) and attaches an SCCP instance. */
	g_w.sccp = osmo_sccp_simple_client_on_ss7_id(g_w.ctx, g_w.cs7_id, inst_name,
						     osmo_ss7_pointcode_parse(NULL, BSC_DEFAULT_PC), g_w.proto,
						     0, NULL, 0, NULL);
	if (!g_w.sccp) {
		LOGAW(LOGL_FATAL, "cannot set up SCCP on cs7 instance %u. Its asp node must set both 'role' and"
		      " 'transport-role'.\n", g_w.cs7_id);
		return -EINVAL;
	}
	return 0;
}

/* Encode CS7_INFO. It is sent from w_ready_cb(), i.e. as soon as the IPC handshake completes: the link rejects
 * anything sent before that, and this function can run before the Supervisor's HELLO has arrived. */
static int encode_cs7_info(void)
{
	struct aworker_ipc_cs7_info info = {
		.count = 1,
		.e[0] = {
			.cs7_id = g_w.cs7_id,
			.primary_pc = osmo_ss7_instance_get_primary_pc(g_w.ss7),
			.asp_proto = g_w.proto,
		},
	};
	enum osmo_ss7_asp_protocol p;
	int rc;

	/* What libosmo-sigtran really has now. */
	for (p = OSMO_SS7_ASP_PROT_SUA; p < _NUM_OSMO_SS7_ASP_PROT; p++) {
		if (osmo_ss7_as_find_by_proto(g_w.ss7, p))
			info.e[0].num_as++;
	}
	rc = aworker_ipc_enc_cs7_info(g_w.ctx, &g_w.cs7_info, &info);
	if (rc < 0)
		LOGAW(LOGL_FATAL, "cannot encode CS7_INFO: %s\n", strerror(-rc));
	return rc;
}

static void send_cs7_info(void)
{
	struct msgb *rec = g_w.cs7_info;

	if (!rec)
		return;
	g_w.cs7_info = NULL;
	ctrl_send(rec, "CS7_INFO");
}

static void worker_cleanup(void)
{
	struct aworker_wuser *wu, *wu2;

	osmo_timer_del(&g_w.win_timer);
	osmo_timer_del(&g_w.poll_timer);
	g_w.detaching = false;
	llist_for_each_entry_safe(wu, wu2, &g_w.users, entry)
		user_free(wu);
	if (g_w.data) {
		aworker_ipc_link_free(g_w.data);
		g_w.data = NULL;
	}
	msgb_free(g_w.cs7_info);
	g_w.cs7_info = NULL;
	if (g_w.link) {
		/* Only once the handshake is complete: the link rejects anything sent before that, and there is
		 * nothing to say goodbye to if the Supervisor never answered. */
		if (!g_w.link_down && aworker_ipc_link_get_state(g_w.link) == AWORKER_IPC_LINK_READY) {
			struct msgb *rec;
			if (aworker_ipc_enc_goodbye(g_w.ctx, &rec, AWORKER_IPC_GOODBYE_SHUTDOWN) == 0)
				ctrl_send(rec, "GOODBYE");
		}
		aworker_ipc_link_free(g_w.link);
		g_w.link = NULL;
	}
}

/* Before anything is parsed: read the snapshot (its descriptor is closed whatever happens) and check the view. Exits with
 * AWORKER_EXIT_CONFIG on any refusal. \returns the model of the view. */
static struct aworker_cfg_model *snapshot_take(int snapshot_fd, int ipc_fd, char **text, size_t *len)
{
	struct aworker_cfg_problem p[16];
	struct aworker_cfg_model *m;
	char why[256];
	unsigned int n, i;

	if (aworker_snapshot_read(g_w.ctx, snapshot_fd, ipc_fd, text, len, why, sizeof(why)) < 0) {
		LOGAW(LOGL_FATAL, "configuration snapshot refused: %s\n", why);
		exit(AWORKER_EXIT_CONFIG);
	}
	n = aworker_cfg_check_worker_view(*text, *len, p, ARRAY_SIZE(p));
	if (n) {
		for (i = 0; i < n && i < ARRAY_SIZE(p); i++)
			LOGAW(LOGL_FATAL, "configuration snapshot refused: line %u: %s\n", p[i].lineno, p[i].msg);
		if (n > ARRAY_SIZE(p))
			LOGAW(LOGL_FATAL, "configuration snapshot refused: %u more problem(s)\n",
			      n - (unsigned int)ARRAY_SIZE(p));
		exit(AWORKER_EXIT_CONFIG);
	}
	if (aworker_cfg_model_build_buf(g_w.ctx, "configuration snapshot", *text, *len, &m) < 0) {
		LOGAW(LOGL_FATAL, "configuration snapshot refused: cannot read it\n");
		exit(AWORKER_EXIT_CONFIG);
	}
	return m;
}

/* Reading the view is what creates the ASP and opens the SCTP association -- in this process only. */
static int parse_view(char *text, size_t len)
{
	FILE *f = fmemopen(text, len, "r");
	int rc;

	if (!f)
		return -errno;
	rc = vty_read_config_filep(f, NULL);
	fclose(f);
	if (rc < 0)
		LOGAW(LOGL_FATAL, "cannot parse the configuration snapshot: %s\n", strerror(-rc));
	return rc;
}

void aworker_run(void *ctx, int fd, int snapshot_fd)
{
	struct aworker_ipc_link_cfg cfg = {
		.role = AWORKER_IPC_ROLE_WORKER,
		.pid = (uint32_t)getpid(),
		.ident = aworker_program_name,
		.log_cat = aworker_log_cat,
		.id = { .incarnation = aworker_incarnation },
		.classes = AWORKER_IPC_CLASS_CONTROL,
		.fd_passing = true,	/* ATTACH brings a descriptor */
	};
	struct aworker_cfg_model *m;
	size_t len;
	char *text;
	int rc;

	g_w.ctx = talloc_named_const(ctx, 0, "aworker");
	OSMO_ASSERT(g_w.ctx);
	snprintf(g_w.prefix, sizeof(g_w.prefix), "aworker inc %u: ", aworker_incarnation);
	g_w.exit_code = AWORKER_EXIT_OK;
	INIT_LLIST_HEAD(&g_w.users);
	osmo_timer_setup(&g_w.win_timer, win_timer_cb, NULL);
	osmo_timer_setup(&g_w.poll_timer, poll_timer_cb, NULL);

	/* aworker_ipc_link_alloc() refuses to run unless SIGPIPE is ignored. */
	osmo_init_ignore_signals();
	signal(SIGINT, w_signal_handler);
	signal(SIGTERM, w_signal_handler);

	LOGAW(LOGL_NOTICE, "A-worker starting: pid %ld, IPC fd %d, configuration snapshot on fd %d\n", (long)getpid(), fd,
	      snapshot_fd);
	m = snapshot_take(snapshot_fd, fd, &text, &len);
	g_w.cs7_id = m->own_cs7;	/* there is one: the view was checked */

	rc = aworker_ipc_link_alloc(&g_w.link, g_w.ctx, fd, &cfg, &w_link_ops, NULL);
	if (rc < 0) {
		LOGAW(LOGL_FATAL, "cannot set up the IPC link on fd %d: %s\n", fd, strerror(-rc));
		exit(AWORKER_EXIT_LINK);
	}
	if (parse_view(text, len) < 0 || cs7_setup(&m->cs7[g_w.cs7_id]) < 0 || encode_cs7_info() < 0) {
		worker_cleanup();
		exit(AWORKER_EXIT_CONFIG);
	}
	talloc_free(m);
	talloc_free(text);
	/* If the handshake already completed while the view was read, send it now. */
	if (aworker_ipc_link_get_state(g_w.link) == AWORKER_IPC_LINK_READY)
		send_cs7_info();

	while (!osmo_select_shutdown_done())
		osmo_select_main_ctx(0);

	LOGAW(LOGL_NOTICE, "A-worker shutting down (exit code %d)\n", g_w.exit_code);
	worker_cleanup();
	exit(g_w.exit_code);
}
