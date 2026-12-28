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
#include <osmocom/bsc/aworker_cfg_scan.h>
#include <osmocom/bsc/aworker_cfg_view.h>
#include <osmocom/bsc/aworker_ipc.h>
#include <osmocom/bsc/aworker_ipc_link.h>
#include <osmocom/bsc/aworker_pool.h>
#include <osmocom/bsc/aworker_log.h>
#include <osmocom/bsc/aworker_snapshot.h>

/* One cs7 instance this worker owns, with its SCCP instance. */
struct aworker_cs7 {
	struct llist_head entry;
	struct osmo_ss7_instance *ss7;
	uint32_t cs7_id;
	enum osmo_ss7_asp_protocol proto;
	unsigned int num_as;
	struct osmo_sccp_instance *sccp;
};

/* One SCCP User the main process asked this worker to bind. */
struct aworker_wuser {
	struct llist_head entry;
	uint32_t user_ref;		/*!< assigned by the main process */
	uint32_t cs7_id;
	uint16_t ssn;
	char name[AWORKER_IPC_MAX_USER_NAME + 1];
	struct aworker_cs7 *cs7;
	struct osmo_sccp_user *scu;
	struct llist_head conns;	/*!< struct aworker_wconn (split links only): what a detach must release */
};

/* Split links (S2-6): an SCCP connection of a user, as far as this worker has seen it go by. */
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
	unsigned int idx;
	char prefix[48];		/*!< of every LOGAW() line, set first thing in aworker_run() */
	const char *cfg_file;		/*!< legacy config file, or the snapshot's name (diagnostics) */
	bool snapshot;			/*!< snapshot mode: the configuration is snap_text, not the file */
	const char *snap_text;
	size_t snap_len;
	int own_cs7;			/*!< snapshot mode: the cs7 instance the view declares for this worker */
	struct aworker_ipc_link *link;	/*!< to the main process / Supervisor (split links: the control link) */
	/* Split links (aworker_split_links): the data link to the attached BSC, NULL while DETACHED. */
	struct aworker_ipc_link *data;
	uint32_t session_id;		/*!< the session attached to (valid while data != NULL) */
	/* DETACHING (S2-6, SUP 10.1): the release window of detach_session is running. */
	bool detaching;
	uint32_t detach_session;
	uint8_t detach_cause;
	struct aworker_ipc_detach_report rep;
	struct timespec detach_t0;
	struct osmo_timer_list win_timer;
	struct osmo_timer_list poll_timer;
	uint64_t boot_nonce;		/*!< the Supervisor's, from its HELLO on the control link */
	struct llist_head cs7s;		/*!< struct aworker_cs7 */
	struct llist_head users;	/*!< struct aworker_wuser */
	int exit_code;
	bool link_down;
	/*! CS7_INFO, encoded once the cs7 instances are up and sent as soon as the handshake completes. */
	struct msgb *cs7_info;
} g_w;

bool aworker_split_links;

/* "aworker <idx>: ", or with a known incarnation (bsc-aworker, B5) "aworker <idx> inc <n>: ". */
#define LOGAW(lvl, fmt, args...) LOGP(aworker_log_cat, lvl, "%s" fmt, g_w.prefix, ## args)
#define LOGWU(wu, lvl, fmt, args...) \
	LOGP(aworker_log_cat, lvl, "aworker %u user '%s' (cs7 %u ssn %u, ref %u): " fmt, g_w.idx, (wu)->name, \
	     (wu)->cs7_id, (wu)->ssn, (wu)->user_ref, ## args)

/***********************************************************************
 * Helpers
 ***********************************************************************/

static struct aworker_cs7 *cs7_by_id(uint32_t cs7_id)
{
	struct aworker_cs7 *c;

	llist_for_each_entry(c, &g_w.cs7s, entry) {
		if (c->cs7_id == cs7_id)
			return c;
	}
	return NULL;
}

static struct aworker_wuser *user_by_ref(uint32_t user_ref)
{
	struct aworker_wuser *wu;

	llist_for_each_entry(wu, &g_w.users, entry) {
		if (wu->user_ref == user_ref)
			return wu;
	}
	return NULL;
}

static struct aworker_wuser *user_by_cs7_ssn(uint32_t cs7_id, uint16_t ssn)
{
	struct aworker_wuser *wu;

	llist_for_each_entry(wu, &g_w.users, entry) {
		if (wu->cs7_id == cs7_id && wu->ssn == ssn)
			return wu;
	}
	return NULL;
}

/***********************************************************************
 * Split links: SCCP connections a detach must release (S2-6)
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
		    && !osmo_sccp_conn_id_exists(wu->cs7->sccp, c->conn_id))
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

/* The link SCCP-user traffic uses: the data link (split links; NULL while detached), or the one link (legacy). */
static struct aworker_ipc_link *user_link(void)
{
	return aworker_split_links ? g_w.data : g_w.link;
}

/* Send one encoded SCCP-user record; a send failure takes its link down (legacy: and with it the worker; split: that
 * detaches). Without a data link (detached) the record is dropped. */
static void link_send(struct msgb *rec, const char *what)
{
	struct aworker_ipc_link *l = user_link();
	uint32_t seq = 0;
	int rc;

	if (!l) {
		LOGAW(LOGL_NOTICE, "not attached to a BSC: dropping %s\n", what);
		msgb_free(rec);
		return;
	}
	rc = aworker_ipc_link_send(l, rec, &seq);
	if (rc < 0)
		LOGAW(LOGL_ERROR, "cannot send %s to the %s: %s\n", what, aworker_split_links ? "BSC" : "main process",
		      strerror(-rc));
}

/* Send a control record (CS7_INFO, STATE, GOODBYE) on the link to the main process / Supervisor. */
static void ctrl_send(struct msgb *rec, const char *what)
{
	uint32_t seq = 0;
	int rc;

	rc = aworker_ipc_link_send(g_w.link, rec, &seq);
	if (rc < 0)
		LOGAW(LOGL_ERROR, "cannot send %s to the main process: %s\n", what, strerror(-rc));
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
		post_conn = osmo_sccp_conn_id_exists(wu->cs7->sccp, conn_id) ? AWORKER_IPC_POST_CONN_PRESENT
									    : AWORKER_IPC_POST_CONN_ABSENT;
	LOGWU(wu, LOGL_ERROR, "%s (seq %u, conn_id %u) failed in libosmo-sigtran: rc %d."
	      " Whether anything reached the network is unknown; it is NOT retried here.\n",
	      aworker_ipc_msg_type_name(m->type), m->seq, conn_id, lib_rc);
	tx_failed(wu, m->seq, m->type, AWORKER_IPC_TXF_EXECUTED_ERROR, AWORKER_IPC_TXF_LIB_ERROR, conn_id,
		  lib_rc, post_conn);
}

/* A msgb holding exactly the DATA of a received record, for the osmo_sccp_tx_*_msg() helpers. On allocation
 * failure the link is closed (and the worker exits), as everywhere else in this IPC: there is no protocol code
 * for "out of memory", and silently reporting a different reason would misinform the main process. */
static struct msgb *data_to_msgb(const struct aworker_ipc_data *d)
{
	struct msgb *msg = msgb_alloc_c(g_w.ctx, OSMO_MAX(d->len, 1), "aworker-ipc tx data");

	if (!msg) {
		LOGAW(LOGL_FATAL, "cannot allocate a %u octet msgb for a transmit request; closing link\n",
		      d->len);
		aworker_ipc_link_close(user_link());
		return NULL;
	}
	if (d->len)
		memcpy(msgb_put(msg, d->len), d->buf, d->len);
	return msg;
}

/***********************************************************************
 * SCCP -> main process
 ***********************************************************************/

/* osmo_prim_cb of every SCCP user this worker binds: forward the primitive to the main process. */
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

	/* DETACHING (S2-6, SUP 10.1 step 1): nothing reaches a BSC any more. A new connection is refused at once, a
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
	if (aworker_split_links)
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
 * main process -> SCCP
 ***********************************************************************/

static void handle_user_bind(const struct aworker_ipc_msg *m)
{
	const struct aworker_ipc_user_bind *b = &m->u.user_bind;
	struct aworker_wuser *wu;
	struct aworker_cs7 *cs7;
	struct msgb *rec;
	uint16_t result;
	int rc;

	if (user_by_ref(m->user_ref)) {
		LOGAW(LOGL_ERROR, "USER_BIND with user_ref %u already in use; closing link\n", m->user_ref);
		aworker_ipc_link_close(user_link());
		return;
	}

	cs7 = cs7_by_id(b->cs7_id);
	if (!cs7) {
		LOGAW(LOGL_ERROR, "USER_BIND '%s' for cs7 instance %u, which this worker does not own\n",
		      b->name, b->cs7_id);
		result = AWORKER_IPC_BIND_NO_SUCH_CS7;
		goto reply;
	}
	if (user_by_cs7_ssn(b->cs7_id, b->ssn)) {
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
	wu->cs7 = cs7;
	INIT_LLIST_HEAD(&wu->conns);

	wu->scu = osmo_sccp_user_bind(cs7->sccp, wu->name, worker_sap_up, wu->ssn);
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

	/* The transport accepts more user data than the pinned libosmo-sigtran transmit path can encode. The main
	 * process checks this too; checking again here is what keeps a malformed or oversized request from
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
		if (osmo_sccp_conn_id_exists(wu->cs7->sccp, conn_id)) {
			tx_not_executed(wu, m, AWORKER_IPC_TXF_CONN_ID_IN_USE, conn_id);
			return;
		}
		if (!(data = data_to_msgb(&m->data)))
			return;
		rc = osmo_sccp_tx_conn_req_msg(wu->scu, conn_id,
					       m->u.tx_conn_req.calling_present ? &m->u.tx_conn_req.calling
										: NULL,
					       &m->u.tx_conn_req.called, data);
		if (aworker_split_links && rc >= 0)
			track_tx(wu, m->type, conn_id);
		tx_executed(wu, m, rc, conn_id);
		return;

	case AWORKER_IPC_MT_TX_CONN_RESP:
		if (!osmo_sccp_conn_id_exists(wu->cs7->sccp, conn_id)) {
			tx_not_executed(wu, m, AWORKER_IPC_TXF_CONN_UNKNOWN, conn_id);
			return;
		}
		rc = osmo_sccp_tx_conn_resp(wu->scu, conn_id, &m->u.tx_conn_resp.resp, m->data.buf, m->data.len);
		if (aworker_split_links && rc >= 0)
			track_tx(wu, m->type, conn_id);
		tx_executed(wu, m, rc, conn_id);
		return;

	case AWORKER_IPC_MT_TX_DATA:
		if (!osmo_sccp_conn_id_exists(wu->cs7->sccp, conn_id)) {
			tx_not_executed(wu, m, AWORKER_IPC_TXF_CONN_UNKNOWN, conn_id);
			return;
		}
		if (!(data = data_to_msgb(&m->data)))
			return;
		rc = osmo_sccp_tx_data_msg(wu->scu, conn_id, data);
		tx_executed(wu, m, rc, conn_id);
		return;

	case AWORKER_IPC_MT_TX_DISCONN:
		if (!osmo_sccp_conn_id_exists(wu->cs7->sccp, conn_id)) {
			tx_not_executed(wu, m, AWORKER_IPC_TXF_CONN_UNKNOWN, conn_id);
			return;
		}
		rc = osmo_sccp_tx_disconn(wu->scu, conn_id,
					  m->u.tx_disconn.resp_present ? &m->u.tx_disconn.resp : NULL,
					  m->u.tx_disconn.cause);
		if (aworker_split_links && rc >= 0)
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
	LOGAW(LOGL_INFO, "IPC handshake with the main process complete (pid %u, ident '%s')\n", peer->pid,
	      peer->ident);
	g_w.boot_nonce = peer->id.boot_nonce;
	send_cs7_info();
}

/* SCCP-user records: on the one link (legacy) or on the data link (split). */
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
	/* Split links: the control link carries no SCCP-user records (its class set refuses them already). */
	if (!aworker_split_links && user_rx(m))
		return;
	switch (m->type) {
	case AWORKER_IPC_MT_ATTACH:
		if (aworker_split_links) {
			handle_attach(link, m);
			return;
		}
		break;
	case AWORKER_IPC_MT_DETACH:
		if (aworker_split_links) {
			handle_detach(m);
			return;
		}
		break;
	case AWORKER_IPC_MT_GOODBYE:
		LOGAW(LOGL_NOTICE, "the main process says GOODBYE (reason %u); shutting down\n",
		      m->u.goodbye_reason);
		g_w.exit_code = AWORKER_EXIT_OK;
		aworker_ipc_link_close(link);
		return;
	default:
		break;
	}
	/* aworker_ipc_dec() already rejected everything a worker may not receive; ATTACH/DETACH are only for split links. */
	LOGAW(LOGL_ERROR, "unexpected %s from the main process; closing link\n", aworker_ipc_msg_type_name(m->type));
	aworker_ipc_link_close(link);
}

/***********************************************************************
 * Split links: attaching to and detaching from a BSC session (S2-5)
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

/* Is the Application Server of this cs7 instance active (can anything be sent at all)? */
static bool cs7_transport_up(const struct aworker_cs7 *c)
{
	struct osmo_ss7_as *as = osmo_ss7_as_find_by_proto(c->ss7, c->proto);
	return as && osmo_ss7_as_active(as);
}

/* The end of the detach (SUP 10.1 steps 4 and 5; every release confirmed, or the window over): what is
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
			if (osmo_sccp_conn_id_exists(wu->cs7->sccp, c->conn_id)) {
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
			if (osmo_sccp_conn_id_exists(wu->cs7->sccp, c->conn_id)) {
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

/* DETACHING (S2-6, SUP 10.1): stop accepting, request the release of every SCCP connection that still exists, wait
 * until all of them are gone, at most for the window, then unbind and report. SS7, ASP/AS and SCTP are never touched.
 * Until the unbind the SSN looks available to the MSC (SST answered SSA) and no new BSC is admitted: it is not put off
 * any longer than there is a release to wait for. */
static void detach(uint8_t cause)
{
	const struct aworker_pool_cfg *cfg = aworker_pool_cfg();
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
	/* D-S9: 'detach-release-timeout-ms', default AWORKER_DETACH_RELEASE_TIMEOUT_DEFAULT_MS. */
	g_w.rep.window_ms = cfg->detach_release_timeout_ms;
	osmo_clock_gettime(CLOCK_MONOTONIC, &g_w.detach_t0);

	llist_for_each_entry(wu, &g_w.users, entry) {
		llist_for_each_entry_safe(c, c2, &wu->conns, entry) {
			if (!osmo_sccp_conn_id_exists(wu->cs7->sccp, c->conn_id)) {
				wconn_del(c);	/* ended already */
				continue;
			}
			if (!cs7_transport_up(wu->cs7)) {
				g_w.rep.not_issued_transport_down++;
				wconn_del(c);
				continue;
			}
			switch (c->st) {
			case WC_RELEASING:
				/* A release is in progress (DISCONN_PEND): no second RLSD (case D1). */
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
		.worker_idx = (uint16_t)g_w.idx,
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
	cfg.pid = (uint32_t)getpid();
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

/* The cs7 instances this worker owns are exactly those for which its own config file defines an asp, as or
 * listen node: reading those is what created the ASPs and opened the SCTP associations in this process. The
 * public libosmo-sigtran API cannot enumerate ASPs, and the usual osmo-bsc configuration defines only an 'asp'
 * and lets osmo_sccp_simple_client_on_ss7_id() create the AS, so the list and the protocol are taken from the
 * file (see aworker_cfg_scan.h) and then checked against what the VTY parser actually created. */
static int cs7_collect(void)
{
	struct aworker_cfg_scan scan;
	unsigned int i, count = 0;
	int rc;

	/* What was parsed: the snapshot's buffer itself, or (legacy) the file. */
	rc = g_w.snapshot ? aworker_cfg_scan_buf(g_w.snap_text, g_w.snap_len, &scan) : aworker_cfg_scan(g_w.cfg_file, &scan);
	if (rc < 0) {
		LOGAW(LOGL_FATAL, "cannot read the worker config file '%s': %s\n", g_w.cfg_file, strerror(-rc));
		return rc;
	}
	/* The view of the inline form includes the 'a-worker-pool' section (D-6); a legacy config file must not. */
	if (scan.num_workers && !g_w.snapshot) {
		LOGAW(LOGL_FATAL, "the worker config file '%s' has an 'a-worker-pool' section. A worker must not"
		      " start workers of its own; that section belongs in the main configuration file.\n",
		      g_w.cfg_file);
		return -EINVAL;
	}

	for (i = 0; i < scan.num_cs7; i++) {
		const struct aworker_cfg_scan_cs7 *sc = &scan.cs7[i];
		struct osmo_ss7_instance *inst;
		struct aworker_cs7 *c;

		if (!sc->num_asp && !sc->num_as && !sc->num_listen)
			continue;	/* configuration only (point code, address book): nothing to own */

		if (sc->proto_conflict) {
			LOGAW(LOGL_FATAL, "cs7 instance %u (line %u) names more than one ASP protocol. One cs7"
			      " instance of the A interface must use exactly one protocol.\n", sc->id, sc->lineno);
			return -EINVAL;
		}
		if (sc->asp_proto == OSMO_SS7_ASP_PROT_NONE) {
			LOGAW(LOGL_FATAL, "cannot tell which protocol cs7 instance %u uses: its '%s' node on"
			      " line %u names none.\n", sc->id, sc->node, sc->node_lineno);
			return -EINVAL;
		}

		/* SUA transmit is not usable in the pinned libosmo-sigtran (2.3.0): xua_as_encode_msg() in
		 * src/xua_as_fsm.c only encodes M3UA and IPA and calls OSMO_ASSERT(0) for an SUA Application
		 * Server, so the first message sent towards an SUA peer aborts the process. Refuse the
		 * configuration instead of claiming support for it. */
		if (sc->asp_proto == OSMO_SS7_ASP_PROT_SUA) {
			LOGAW(LOGL_FATAL, "cs7 instance %u is configured for SUA, which the installed"
			      " libosmo-sigtran cannot transmit (xua_as_encode_msg() asserts for an SUA"
			      " Application Server). Use M3UA, or IPA for SCCPlite.\n", sc->id);
			return -ENOTSUP;
		}

		inst = osmo_ss7_instance_find(sc->id);
		if (!inst) {
			LOGAW(LOGL_FATAL, "cs7 instance %u was not created while reading '%s'\n", sc->id,
			      g_w.cfg_file);
			return -EINVAL;
		}
		if (count >= AWORKER_IPC_MAX_CS7) {
			LOGAW(LOGL_FATAL, "more than %u cs7 instances in '%s'; split them over more workers\n",
			      AWORKER_IPC_MAX_CS7, g_w.cfg_file);
			return -E2BIG;
		}

		c = talloc_zero(g_w.ctx, struct aworker_cs7);
		if (!c)
			return -ENOMEM;
		c->ss7 = inst;
		c->cs7_id = sc->id;
		c->proto = sc->asp_proto;
		c->num_as = sc->num_as;
		llist_add_tail(&c->entry, &g_w.cs7s);
		count++;
	}

	if (!count) {
		LOGAW(LOGL_FATAL, "config file '%s' defines no cs7 instance with an asp, as or listen node."
		      " A worker config file must contain the cs7 instance(s) this worker owns, with their"
		      " asp / as nodes.\n", g_w.cfg_file);
		return -EINVAL;
	}
	if (g_w.snapshot) {
		/* What the parse created must be exactly what the view declares for this worker: its one cs7
		 * instance (D-13 checked the text; this checks the result). */
		struct aworker_cs7 *c;
		llist_for_each_entry(c, &g_w.cs7s, entry) {
			if (count != 1 || (int)c->cs7_id != g_w.own_cs7) {
				LOGAW(LOGL_FATAL, "%s: the cs7 instances with transport nodes (%u, among them cs7 instance"
				      " %u) are not exactly the cs7 instance %d declared for this worker\n", g_w.cfg_file,
				      count, c->cs7_id, g_w.own_cs7);
				return -EINVAL;
			}
		}
	}
	return 0;
}

/* Default point-code of the BSC, identical to the in-process mode (osmo_bsc_sigtran.c). */
#define BSC_DEFAULT_PC "0.23.3"

static int cs7_setup_sccp(void)
{
	struct aworker_cs7 *c;

	llist_for_each_entry(c, &g_w.cs7s, entry) {
		enum osmo_ss7_asp_protocol p;
		char inst_name[32];

		snprintf(inst_name, sizeof(inst_name), "A-%u-%s", c->cs7_id,
			 osmo_ss7_asp_protocol_name(c->proto));
		LOGAW(LOGL_NOTICE, "initializing SCCP for A/%s on cs7 instance %u\n",
		      osmo_ss7_asp_protocol_name(c->proto), c->cs7_id);

		/* The same call the in-process mode makes: it reuses the ASP and AS the config file created
		 * (which libosmo-sigtran already started while reading it) and attaches an SCCP instance. */
		c->sccp = osmo_sccp_simple_client_on_ss7_id(g_w.ctx, c->cs7_id, inst_name,
							    osmo_ss7_pointcode_parse(NULL, BSC_DEFAULT_PC),
							    c->proto, 0, NULL, 0, NULL);
		if (!c->sccp) {
			LOGAW(LOGL_FATAL, "cannot set up SCCP on cs7 instance %u. If the asp node of that"
			      " instance comes from the config file, it must set both 'role' and"
			      " 'transport-role'.\n", c->cs7_id);
			return -EINVAL;
		}
		/* Count what libosmo-sigtran really has now: the config file may define the Application
		 * Server(s), or osmo_sccp_simple_client_on_ss7_id() may just have created one. */
		c->num_as = 0;
		for (p = OSMO_SS7_ASP_PROT_SUA; p < _NUM_OSMO_SS7_ASP_PROT; p++) {
			if (osmo_ss7_as_find_by_proto(c->ss7, p))
				c->num_as++;
		}
	}
	return 0;
}

/* Encode CS7_INFO. It is sent from w_ready_cb(), i.e. as soon as the IPC handshake completes: the link rejects
 * anything sent before that, and this function can run before the main process' HELLO has arrived. */
static int encode_cs7_info(void)
{
	struct aworker_ipc_cs7_info info = {};
	struct aworker_cs7 *c;
	int rc;

	llist_for_each_entry(c, &g_w.cs7s, entry) {
		struct aworker_ipc_cs7_entry *e = &info.e[info.count++];
		e->cs7_id = c->cs7_id;
		e->primary_pc = osmo_ss7_instance_get_primary_pc(c->ss7);
		e->asp_proto = c->proto;
		e->num_as = c->num_as > 255 ? 255 : (uint8_t)c->num_as;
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
		 * nothing to say goodbye to if the main process never answered. */
		if (!g_w.link_down && aworker_ipc_link_get_state(g_w.link) == AWORKER_IPC_LINK_READY) {
			struct msgb *rec;
			if (aworker_ipc_enc_goodbye(g_w.ctx, &rec, AWORKER_IPC_GOODBYE_SHUTDOWN) == 0)
				ctrl_send(rec, "GOODBYE");
		}
		aworker_ipc_link_free(g_w.link);
		g_w.link = NULL;
	}
}

/* Snapshot mode, before anything is parsed: read the snapshot (its descriptor is closed whatever happens), check the
 * view (D-13), and find the cs7 instance it declares for this worker. Exits with AWORKER_EXIT_CONFIG on any refusal. */
static void snapshot_take(int snapshot_fd, int ipc_fd)
{
	struct aworker_cfg_problem p[16];
	struct aworker_cfg_model *m;
	char why[256], *text;
	size_t len;
	unsigned int n, i;
	int rc;

	rc = aworker_snapshot_read(g_w.ctx, snapshot_fd, ipc_fd, &text, &len, why, sizeof(why));
	if (rc < 0) {
		LOGAW(LOGL_FATAL, "configuration snapshot refused: %s\n", why);
		exit(AWORKER_EXIT_CONFIG);
	}
	n = aworker_cfg_check_worker_view(text, len, g_w.idx, p, ARRAY_SIZE(p));
	if (n) {
		for (i = 0; i < n && i < ARRAY_SIZE(p); i++)
			LOGAW(LOGL_FATAL, "configuration snapshot refused: line %u: %s\n", p[i].lineno, p[i].msg);
		if (n > ARRAY_SIZE(p))
			LOGAW(LOGL_FATAL, "configuration snapshot refused: %u more problem(s)\n",
			      n - (unsigned int)ARRAY_SIZE(p));
		exit(AWORKER_EXIT_CONFIG);
	}
	if (aworker_cfg_model_build_buf(g_w.ctx, g_w.cfg_file, text, len, &m) < 0) {
		LOGAW(LOGL_FATAL, "configuration snapshot refused: cannot read it\n");
		exit(AWORKER_EXIT_CONFIG);
	}
	/* aworker_cfg_check_worker_view() made sure this worker is declared inline, and only inline. */
	g_w.own_cs7 = (int)m->decl[g_w.idx].cs7_id;
	talloc_free(m);
	g_w.snapshot = true;
	g_w.snap_text = text;
	g_w.snap_len = len;
}

/* Parse the configuration: the snapshot's buffer, or (legacy) the file. */
static int parse_config(void)
{
	FILE *f;
	int rc;

	if (!g_w.snapshot)
		return vty_read_config_file(g_w.cfg_file, NULL);
	f = fmemopen((void *)g_w.snap_text, g_w.snap_len, "r");
	if (!f)
		return -errno;
	rc = vty_read_config_filep(f, NULL);
	fclose(f);
	return rc;
}

void aworker_run(void *ctx, int fd, unsigned int worker_idx, const char *cfg_file, int snapshot_fd)
{
	struct aworker_ipc_link_cfg cfg = {
		.role = AWORKER_IPC_ROLE_WORKER,
		.worker_idx = (uint16_t)worker_idx,
		.ident = aworker_program_name,
		.log_cat = aworker_log_cat,
		/* What this process knows of its identity: its start number, if bsc-aworker's Supervisor passed it. */
		.id = { .incarnation = aworker_incarnation },
		/* Split links: the control link only (ATTACH brings a descriptor); legacy: control and data. */
		.classes = aworker_split_links ? AWORKER_IPC_CLASS_CONTROL : 0,
		.fd_passing = aworker_split_links,
	};
	int rc;

	g_w.ctx = talloc_named_const(ctx, 0, "aworker");
	OSMO_ASSERT(g_w.ctx);
	g_w.idx = worker_idx;
	if (aworker_incarnation)
		snprintf(g_w.prefix, sizeof(g_w.prefix), "aworker %u inc %u: ", worker_idx, aworker_incarnation);
	else
		snprintf(g_w.prefix, sizeof(g_w.prefix), "aworker %u: ", worker_idx);
	g_w.cfg_file = cfg_file ? cfg_file : talloc_asprintf(g_w.ctx, "configuration snapshot (fd %d)", snapshot_fd);
	OSMO_ASSERT(g_w.cfg_file);
	g_w.own_cs7 = -1;
	g_w.exit_code = AWORKER_EXIT_OK;
	INIT_LLIST_HEAD(&g_w.cs7s);
	INIT_LLIST_HEAD(&g_w.users);
	osmo_timer_setup(&g_w.win_timer, win_timer_cb, NULL);
	osmo_timer_setup(&g_w.poll_timer, poll_timer_cb, NULL);
	cfg.pid = (uint32_t)getpid();

	/* aworker_ipc_link_alloc() refuses to run unless SIGPIPE is ignored. */
	osmo_init_ignore_signals();
	signal(SIGINT, w_signal_handler);
	signal(SIGTERM, w_signal_handler);

	if (cfg_file)
		LOGAW(LOGL_NOTICE, "A-worker starting: pid %ld, IPC fd %d, config file '%s'\n", (long)getpid(), fd,
		      cfg_file);
	else
		LOGAW(LOGL_NOTICE, "A-worker starting: pid %ld, IPC fd %d, configuration snapshot on fd %d\n",
		      (long)getpid(), fd, snapshot_fd);
	/* Snapshot mode: read it (and close its descriptor) and check it first, before anything else is done. */
	if (!cfg_file)
		snapshot_take(snapshot_fd, fd);

	rc = aworker_ipc_link_alloc(&g_w.link, g_w.ctx, fd, &cfg, &w_link_ops, NULL);
	if (rc < 0) {
		LOGAW(LOGL_FATAL, "cannot set up the IPC link on fd %d: %s\n", fd, strerror(-rc));
		exit(AWORKER_EXIT_LINK);
	}

	/* Reading this file is what creates the ASPs and opens the SCTP associations -- in this process only. */
	rc = parse_config();
	if (rc < 0) {
		LOGAW(LOGL_FATAL, "cannot parse the worker config file '%s': %s\n", g_w.cfg_file, strerror(-rc));
		worker_cleanup();
		exit(AWORKER_EXIT_CONFIG);
	}

	if (cs7_collect() < 0 || cs7_setup_sccp() < 0) {
		worker_cleanup();
		exit(AWORKER_EXIT_CONFIG);
	}
	if (encode_cs7_info() < 0) {
		worker_cleanup();
		exit(AWORKER_EXIT_CONFIG);
	}
	/* If the handshake already completed while the config file was read, send it now. */
	if (aworker_ipc_link_get_state(g_w.link) == AWORKER_IPC_LINK_READY)
		send_cs7_info();

	while (!osmo_select_shutdown_done())
		osmo_select_main_ctx(0);

	LOGAW(LOGL_NOTICE, "A-worker shutting down (exit code %d)\n", g_w.exit_code);
	worker_cleanup();
	exit(g_w.exit_code);
}
