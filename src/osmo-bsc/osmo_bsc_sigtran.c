/* (C) 2017-2025 by sysmocom s.f.m.c. GmbH, Author: Philipp Maier
 * (C) 2017-2018 by Harald Welte <laforge@gnumonks.org>
 * All Rights Reserved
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
 *
 */

#include <osmocom/core/utils.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/fsm.h>
#include <osmocom/sigtran/osmo_ss7.h>
#include <osmocom/sigtran/sccp_sap.h>
#include <osmocom/sigtran/protocol/mtp.h>
#include <osmocom/sigtran/mtp_sap.h>
#include <osmocom/sccp/sccp_types.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/gsm/gsm0808.h>
#include <osmocom/gsm/protocol/ipaccess.h>
#include <osmocom/core/msgb.h>
#include <osmocom/bsc/bsc_msc_data.h>
#include <osmocom/bsc/debug.h>
#include <osmocom/bsc/osmo_bsc.h>
#include <osmocom/bsc/osmo_bsc_grace.h>
#include <osmocom/bsc/osmo_bsc_sigtran.h>
#include <osmocom/bsc/a_reset.h>
#include <osmocom/bsc/bsc_subscr_conn_fsm.h>
#include <osmocom/bsc/gsm_data.h>
#include <osmocom/bsc/bts.h>
#include <osmocom/bsc/paging.h>
#include <osmocom/bsc/bssmap_reset.h>
#include <osmocom/bsc/bsc_sccp_backend.h>
#include <osmocom/bsc/aworker_pool.h>
#include <osmocom/bsc/aworker_sccp_user.h>
#include <osmocom/mgcp_client/mgcp_common.h>
#include <osmocom/netif/ipa.h>

/* A pointer to a list with all involved MSCs
 * (a copy of the pointer location submitted with osmo_bsc_sigtran_init() */
static struct llist_head *msc_list;

#define DEFAULT_ASP_LOCAL_IP "localhost"
#define DEFAULT_ASP_REMOTE_IP "localhost"

/* Patch regular BSSMAP RESET to add extra T to announce Osmux support (osmocom extension) */
static void _gsm0808_extend_announce_osmux(struct msgb *msg)
{
	OSMO_ASSERT(msg->l3h[1] == msgb_l3len(msg) - 2); /*TL not in len */
	msgb_put_u8(msg, GSM0808_IE_OSMO_OSMUX_SUPPORT);
	msg->l3h[1] = msgb_l3len(msg) - 2;
}

/* Send reset to MSC */
void osmo_bsc_sigtran_tx_reset(const struct bsc_msc_data *msc)
{
	struct osmo_ss7_instance *ss7;
	struct msgb *msg;

	ss7 = osmo_ss7_instance_find(msc->a.cs7_instance);
	OSMO_ASSERT(ss7);
	LOG_MSC_CAT(msc, DRESET, LOGL_INFO, "Sending RESET to MSC: %s\n", osmo_sccp_addr_name(ss7, &msc->a.msc_addr));
	msg = gsm0808_create_reset();

	if (msc_is_aoip(msc) && msc->use_osmux != OSMUX_USAGE_OFF)
		_gsm0808_extend_announce_osmux(msg);

	rate_ctr_inc(rate_ctr_group_get_ctr(msc->msc_ctrs, MSC_CTR_BSSMAP_TX_UDT_RESET));
	bsc_sccp_tx_unitdata_msg(msc->a.sccp_user, &msc->a.bsc_addr,
				 &msc->a.msc_addr, msg);
}

/* Send reset-ack to MSC */
void osmo_bsc_sigtran_tx_reset_ack(const struct bsc_msc_data *msc)
{
	struct osmo_ss7_instance *ss7;
	struct msgb *msg;
	OSMO_ASSERT(msc);

	ss7 = osmo_ss7_instance_find(msc->a.cs7_instance);
	OSMO_ASSERT(ss7);
	LOG_MSC_CAT(msc, DRESET, LOGL_NOTICE, "Sending RESET ACK to MSC: %s\n", osmo_sccp_addr_name(ss7, &msc->a.msc_addr));
	msg = gsm0808_create_reset_ack();

	if (msc_is_aoip(msc) && msc->use_osmux != OSMUX_USAGE_OFF)
		_gsm0808_extend_announce_osmux(msg);

	rate_ctr_inc(rate_ctr_group_get_ctr(msc->msc_ctrs, MSC_CTR_BSSMAP_TX_UDT_RESET_ACK));
	bsc_sccp_tx_unitdata_msg(msc->a.sccp_user, &msc->a.bsc_addr,
				 &msc->a.msc_addr, msg);
}

/* Find an MSC by its remote SCCP address on a given cs7 instance: the same MSC may be reached over several of them, each
 * with an 'msc' of its own (and a RESET procedure of its own), see the check in osmo_bsc_sigtran_init(). */
static struct bsc_msc_data *get_msc_by_addr(const struct osmo_ss7_instance *cs7, const struct osmo_sccp_addr *msc_addr)
{
	struct bsc_msc_data *msc;
	uint32_t cs7_id = osmo_ss7_instance_get_id(cs7);
	llist_for_each_entry(msc, msc_list, entry) {
		if (msc->a.cs7_instance != cs7_id)
			continue;
		if (osmo_sccp_addr_ri_cmp(msc_addr, &msc->a.msc_addr) == 0)
			return msc;
	}
	LOGP(DMSC, LOGL_ERROR, "Unable to find MSC data under address: %s\n",
	     osmo_sccp_addr_dump(msc_addr));
	return NULL;
}

/* Find an MSC by its remote sigtran point code on a given cs7 instance. */
static struct bsc_msc_data *get_msc_by_pc(struct osmo_ss7_instance *cs7, uint32_t pc)
{
	struct bsc_msc_data *msc;
	uint32_t cs7_id = osmo_ss7_instance_get_id(cs7);
	llist_for_each_entry(msc, msc_list, entry) {
		if (msc->a.cs7_instance != cs7_id)
			continue;
		if ((msc->a.msc_addr.presence & OSMO_SCCP_ADDR_T_PC) == 0)
			continue;
		if (msc->a.msc_addr.pc == pc)
			return msc;
	}
	return NULL;
}

/* Received data from MSC, use the connection id which MSC it is */
static int handle_data_from_msc(struct gsm_subscriber_connection *conn, struct msgb *msg)
{
	msg->l3h = msgb_l2(msg);
	return bsc_handle_dt(conn, msg, msgb_l2len(msg));
}

/* Received unitdata from MSC, use the point code to determine which MSC it is */
static int handle_unitdata_from_msc(const struct osmo_sccp_addr *msc_addr, struct msgb *msg,
				    const struct bsc_sccp_user *user)
{
	struct osmo_ss7_instance *ss7 = bsc_sccp_user_get_ss7(user);
	struct bsc_msc_data *msc;
	int rc = -EINVAL;

	OSMO_ASSERT(ss7);
	msc = get_msc_by_addr(ss7, msc_addr);

	if (msc) {
		msg->l3h = msgb_l2(msg);
		rc = bsc_handle_udt(msc, msg, msgb_l2len(msg));
	} else {
		LOGP(DMSC, LOGL_NOTICE, "incoming unitdata data from unknown remote address: %s\n",
		     osmo_sccp_addr_name(ss7, msc_addr));
	}
	return rc;
}

static int handle_notice_ind(struct osmo_ss7_instance *cs7, const struct osmo_scu_notice_param *ni)
{
	int rc = 0;
	struct bsc_msc_data *msc = get_msc_by_addr(cs7, &ni->calling_addr);
	if (!msc) {
		LOGP(DMSC, LOGL_DEBUG, "(calling_addr=%s) N-NOTICE.ind cause=%u='%s' importance=%u didn't match any MSC, ignoring\n",
		     osmo_sccp_addr_dump(&ni->calling_addr),
		     ni->cause, osmo_sccp_return_cause_name(ni->cause),
		     ni->importance);
		return rc;
	}

	LOG_MSC(msc, LOGL_NOTICE, "(calling_addr=%s) N-NOTICE.ind cause=%u='%s' importance=%u\n",
		osmo_sccp_addr_dump(&ni->calling_addr),
		ni->cause, osmo_sccp_return_cause_name(ni->cause),
		ni->importance);

	switch (ni->cause) {
	case SCCP_RETURN_CAUSE_SUBSYSTEM_CONGESTION:
	case SCCP_RETURN_CAUSE_NETWORK_CONGESTION:
		/* Transient failures (hopefully), keep going. */
		return rc;
	default:
		break;
	}

	/* Messages are not arriving to MSC. Kick the BSSMAP back to DISC state. */
	bssmap_reset_set_disconnected(msc->a.bssmap_reset);
	return rc;
}

static int handle_n_connect_from_msc(struct bsc_sccp_user *user, struct osmo_scu_prim *scu_prim)
{
	struct bsc_msc_data *msc = get_msc_by_addr(bsc_sccp_user_get_ss7(user),
						   &scu_prim->u.connect.calling_addr);
	struct bsc_sccp_inst *bsc_sccp = bsc_sccp_user_get_bsc_sccp(user);
	struct gsm_subscriber_connection *conn;
	int rc = 0;

	conn = bsc_sccp_inst_get_gscon_by_conn_id(bsc_sccp, scu_prim->u.connect.conn_id);
	if (conn) {
		LOGP(DMSC, LOGL_NOTICE,
		     "(calling_addr=%s conn_id=%u) N-CONNECT.ind with already used conn_id, ignoring\n",
		     osmo_sccp_addr_dump(&scu_prim->u.connect.calling_addr),
		     scu_prim->u.connect.conn_id);
		/* The situation is illogical. A conn was already established with this conn id, if we
		 * would like to reply with a disconn onto this conn id, we would close the existing
		 * conn. So just ignore this impossible N-CONNECT completely (including the BSSMAP PDU). */
		return -EINVAL;
	}

	if (!msc) {
		LOGP(DMSC, LOGL_NOTICE, "(calling_addr=%s conn_id=%u) N-CONNECT.ind from unknown MSC\n",
		     osmo_sccp_addr_dump(&scu_prim->u.connect.calling_addr),
		     scu_prim->u.connect.conn_id);
		rc = -ENOENT;
		goto refuse;
	}

	LOG_MSC(msc, LOGL_DEBUG, "(calling_addr=%s conn_id=%u) N-CONNECT.ind\n",
		osmo_sccp_addr_dump(&scu_prim->u.connect.calling_addr),
		scu_prim->u.connect.conn_id);

	conn = bsc_subscr_con_allocate(bsc_gsmnet);
	if (!conn)
		return -ENOMEM;
	conn->sccp.msc = msc;
	conn->sccp.conn.conn_id = scu_prim->u.connect.conn_id;
	if (bsc_sccp_inst_register_gscon(bsc_sccp, &conn->sccp.conn) < 0) {
		LOG_MSC(msc, LOGL_NOTICE, "(calling_addr=%s conn_id=%u) N-CONNECT.ind failed registering conn\n",
			osmo_sccp_addr_dump(&scu_prim->u.connect.calling_addr), scu_prim->u.connect.conn_id);
		osmo_fsm_inst_term(conn->fi, OSMO_FSM_TERM_REQUEST, NULL);
		rc = -ENOENT;
		goto refuse;
	}

	/* Take actions asked for by the enclosed PDU */
	osmo_fsm_inst_dispatch(conn->fi, GSCON_EV_A_CONN_IND, scu_prim);

	return 0;
refuse:
	bsc_sccp_tx_disconn(user, scu_prim->u.connect.conn_id, &scu_prim->u.connect.called_addr, 0);
	return rc;
}

static void handle_pcstate_ind(struct osmo_ss7_instance *cs7, const struct osmo_scu_pcstate_param *pcst)
{
	struct bsc_msc_data *msc;
	bool connected;
	bool disconnected;

	LOGP(DMSC, LOGL_DEBUG, "N-PCSTATE ind: affected_pc=%u=%s sp_status=%s remote_sccp_status=%s\n",
	     pcst->affected_pc, osmo_ss7_pointcode_print(cs7, pcst->affected_pc),
	     osmo_sccp_sp_status_name(pcst->sp_status),
	     osmo_sccp_rem_sccp_status_name(pcst->remote_sccp_status));

	/* If we don't care about that point-code, ignore PCSTATE. */
	msc = get_msc_by_pc(cs7, pcst->affected_pc);
	if (!msc)
		return;

	/* See if this marks the point code to have become available, or to have been lost.
	 *
	 * I want to detect two events:
	 * - connection event (both indicators say PC is reachable).
	 * - disconnection event (at least one indicator says the PC is not reachable).
	 *
	 * There are two separate incoming indicators with various possible values -- the incoming events can be:
	 *
	 * - neither connection nor disconnection indicated -- just indicating congestion
	 *   connected == false, disconnected == false --> do nothing.
	 * - both incoming values indicate that we are connected
	 *   --> trigger connected
	 * - both indicate we are disconnected
	 *   --> trigger disconnected
	 * - one value indicates 'connected', the other indicates 'disconnected'
	 *   --> trigger disconnected
	 *
	 * Congestion could imply that we're connected, but it does not indicate that a PC's reachability changed, so no need to
	 * trigger on that.
	 */
	connected = false;
	disconnected = false;

	switch (pcst->sp_status) {
	case OSMO_SCCP_SP_S_ACCESSIBLE:
		connected = true;
		break;
	case OSMO_SCCP_SP_S_INACCESSIBLE:
		disconnected = true;
		break;
	default:
	case OSMO_SCCP_SP_S_CONGESTED:
		/* Neither connecting nor disconnecting */
		break;
	}

	switch (pcst->remote_sccp_status) {
	case OSMO_SCCP_REM_SCCP_S_AVAILABLE:
		if (!disconnected)
			connected = true;
		break;
	case OSMO_SCCP_REM_SCCP_S_UNAVAILABLE_UNKNOWN:
	case OSMO_SCCP_REM_SCCP_S_UNEQUIPPED:
	case OSMO_SCCP_REM_SCCP_S_INACCESSIBLE:
		disconnected = true;
		connected = false;
		break;
	default:
	case OSMO_SCCP_REM_SCCP_S_CONGESTED:
		/* Neither connecting nor disconnecting */
		break;
	}

	if (disconnected && a_reset_conn_ready(msc)) {
		LOG_MSC(msc, LOGL_NOTICE,
			"now unreachable: N-PCSTATE ind: pc=%u=%s sp_status=%s remote_sccp_status=%s\n",
			pcst->affected_pc, osmo_ss7_pointcode_print(cs7, pcst->affected_pc),
			osmo_sccp_sp_status_name(pcst->sp_status),
			osmo_sccp_rem_sccp_status_name(pcst->remote_sccp_status));
		/* A previously usable MSC has disconnected. Kick the BSSMAP back to DISC state. */
		bssmap_reset_set_disconnected(msc->a.bssmap_reset);
	} else if (connected && !a_reset_conn_ready(msc)) {
		LOG_MSC(msc, LOGL_NOTICE,
			"now available: N-PCSTATE ind: pc=%u=%s sp_status=%s remote_sccp_status=%s\n",
			pcst->affected_pc, osmo_ss7_pointcode_print(cs7, pcst->affected_pc),
			osmo_sccp_sp_status_name(pcst->sp_status),
			osmo_sccp_rem_sccp_status_name(pcst->remote_sccp_status));
		/* A previously unusable MSC has become reachable. Trigger immediate BSSMAP RESET -- we would resend a
		 * RESET either way, but we might as well do it now to speed up connecting. */
		bssmap_reset_resend_reset(msc->a.bssmap_reset);
	}
}

/* Callback function, called by the SCCP stack when data arrives */
static int sccp_sap_up(struct bsc_sccp_user *user, struct osmo_prim_hdr *oph)
{
	struct osmo_scu_prim *scu_prim = (struct osmo_scu_prim *)oph;
	struct bsc_sccp_inst *bsc_sccp = bsc_sccp_user_get_bsc_sccp(user);
	struct gsm_subscriber_connection *conn;
	int rc = 0;

	switch (OSMO_PRIM_HDR(&scu_prim->oph)) {
	case OSMO_PRIM(OSMO_SCU_PRIM_N_UNITDATA, PRIM_OP_INDICATION):
		/* Handle inbound UNITDATA */
		DEBUGP(DMSC, "N-UNITDATA.ind(%s)\n", osmo_hexdump(msgb_l2(oph->msg), msgb_l2len(oph->msg)));
		rc = handle_unitdata_from_msc(&scu_prim->u.unitdata.calling_addr, oph->msg, user);
		break;

	case OSMO_PRIM(OSMO_SCU_PRIM_N_NOTICE, PRIM_OP_INDICATION):
		DEBUGP(DMSC, "N-NOTICE.ind(%s)\n", osmo_hexdump(msgb_l2(oph->msg), msgb_l2len(oph->msg)));
		rc = handle_notice_ind(bsc_sccp_user_get_ss7(user), &scu_prim->u.notice);
		break;

	case OSMO_PRIM(OSMO_SCU_PRIM_N_CONNECT, PRIM_OP_INDICATION):
		/* Handle inbound connections */
		DEBUGP(DMSC, "N-CONNECT.ind(X->%u)\n", scu_prim->u.connect.conn_id);
		rc = handle_n_connect_from_msc(user, scu_prim);
		break;

	case OSMO_PRIM(OSMO_SCU_PRIM_N_CONNECT, PRIM_OP_CONFIRM):
		/* Handle outbound connection confirmation */
		DEBUGP(DMSC, "N-CONNECT.cnf(%u, %s)\n", scu_prim->u.connect.conn_id,
		       osmo_hexdump(msgb_l2(oph->msg), msgb_l2len(oph->msg)));
		conn = bsc_sccp_inst_get_gscon_by_conn_id(bsc_sccp, scu_prim->u.connect.conn_id);
		if (conn) {
			osmo_fsm_inst_dispatch(conn->fi, GSCON_EV_A_CONN_CFM, scu_prim);
			conn->sccp.state = SUBSCR_SCCP_ST_CONNECTED;
			if (msgb_l2len(oph->msg) > 0)
				handle_data_from_msc(conn, oph->msg);
		} else {
			LOGP(DMSC, LOGL_ERROR, "N-CONNECT.cfm(%u, %s) for unknown conn?!?\n",
				scu_prim->u.connect.conn_id, osmo_hexdump(msgb_l2(oph->msg),
				msgb_l2len(oph->msg)));
		}
		break;

	case OSMO_PRIM(OSMO_SCU_PRIM_N_DATA, PRIM_OP_INDICATION):
		/* Handle incoming connection oriented data */
		DEBUGP(DMSC, "N-DATA.ind(%u, %s)\n", scu_prim->u.data.conn_id,
		       osmo_hexdump(msgb_l2(oph->msg), msgb_l2len(oph->msg)));

		/* Incoming data is a sign of a vital connection */
		conn = bsc_sccp_inst_get_gscon_by_conn_id(bsc_sccp, scu_prim->u.data.conn_id);
		if (conn) {
			a_reset_conn_success(conn->sccp.msc);
			handle_data_from_msc(conn, oph->msg);
		}
		break;

	case OSMO_PRIM(OSMO_SCU_PRIM_N_DISCONNECT, PRIM_OP_INDICATION):
		DEBUGP(DMSC, "N-DISCONNECT.ind(%u, %s, cause=%i)\n", scu_prim->u.disconnect.conn_id,
		       osmo_hexdump(msgb_l2(oph->msg), msgb_l2len(oph->msg)),
		       scu_prim->u.disconnect.cause);
		/* indication of disconnect */
		conn = bsc_sccp_inst_get_gscon_by_conn_id(bsc_sccp, scu_prim->u.disconnect.conn_id);
		if (conn) {
			conn->sccp.state = SUBSCR_SCCP_ST_NONE;
			if (msgb_l2len(oph->msg) > 0)
				handle_data_from_msc(conn, oph->msg);
			osmo_fsm_inst_dispatch(conn->fi, GSCON_EV_A_DISC_IND, scu_prim);
		}
		break;

	case OSMO_PRIM(OSMO_SCU_PRIM_N_PCSTATE, PRIM_OP_INDICATION):
		handle_pcstate_ind(bsc_sccp_user_get_ss7(user), &scu_prim->u.pcstate);
		break;

	case OSMO_PRIM(OSMO_SCU_PRIM_N_STATE, PRIM_OP_INDICATION):
		LOGP(DMSC, LOGL_DEBUG, "SCCP-User-SAP: Ignoring %s.%s\n",
		     osmo_scu_prim_type_name(oph->primitive),
		     get_value_string(osmo_prim_op_names, oph->operation));
		break;

	default:
		LOGP(DMSC, LOGL_ERROR, "SCCP-User-SAP: Unhandled %s.%s\n",
		     osmo_scu_prim_type_name(oph->primitive),
		     get_value_string(osmo_prim_op_names, oph->operation));
		break;
	}

	msgb_free(oph->msg);
	return rc;
}

/* Determine MSC based on OPC/DPC of received message. */
static struct bsc_msc_data *msc_from_mtp_label(const struct osmo_mtp_transfer_param *param)
{
	struct bsc_msc_data *msc;
	llist_for_each_entry(msc, &bsc_gsmnet->mscs, entry) {
		if (msc->a.bsc_addr.pc != param->dpc)
			continue;
		if (msc->a.msc_addr.pc != param->opc)
			continue;
		return msc;
	}

	return NULL;
}

/* Callback function, called by the MTP stack for MGCP/CTRL over IPA from MSC (SCCPlite).
 * msgb ownership is transferred to this callback and hence must be freed. */
static int mtp_sap_up(struct osmo_prim_hdr *oph, void *data)
{
	struct osmo_mtp_prim *mtp_prim = (struct osmo_mtp_prim *)oph;
	struct osmo_ss7_instance *s7i = data;
	struct msgb *msg = oph->msg;
	struct bsc_msc_data *msc;
	struct ipa_head *ih;
	struct ipa_head_ext *ihext;
	int rc = 0;

	switch (OSMO_PRIM_HDR(&mtp_prim->oph)) {
	case OSMO_PRIM(OSMO_MTP_PRIM_TRANSFER, PRIM_OP_INDICATION):
		LOGP(DMSC, LOGL_DEBUG, "MTP-User-SAP: %s: %s\n",
		     osmo_mtp_prim_name(oph), msgb_hexdump(msg));

		OSMO_ASSERT((mtp_prim->u.transfer.sio & 0xF) == MTP_SI_NI11_OSMO_IPA);

		msc = msc_from_mtp_label(&mtp_prim->u.transfer);
		if (!msc) {
			char str_opc[32];
			char str_dpc[32];
			LOGP(DMSC, LOGL_NOTICE, "MTP-User-SAP: %s: Unknown MSC OPC=%u=%s DPC=%u=%s\n",
			     osmo_mtp_prim_name(oph),
			     mtp_prim->u.transfer.opc,
			     osmo_ss7_pointcode_print_buf(str_opc, sizeof(str_opc), s7i, mtp_prim->u.transfer.opc),
			     mtp_prim->u.transfer.dpc,
			     osmo_ss7_pointcode_print_buf(str_dpc, sizeof(str_dpc), s7i, mtp_prim->u.transfer.dpc));
			rc = -ENOENT;
			goto ret_free;
		}
		msgb_pull_to_l2(msg);

		ih = (struct ipa_head *)msgb_data(msg);
		osmo_ipa_msgb_cb_proto(msg) = ih->proto;
		msg->l2h = msgb_pull(msg, sizeof(struct ipa_head));

		switch (osmo_ipa_msgb_cb_proto(msg)) {
		case IPAC_PROTO_OSMO:
			ihext = (struct ipa_head_ext *)msgb_data(msg);
			osmo_ipa_msgb_cb_proto_ext(msg) = ihext->proto;
			msg->l2h = msgb_pull(msg, sizeof(struct ipa_head_ext));

			switch (osmo_ipa_msgb_cb_proto_ext(msg)) {
			case IPAC_PROTO_EXT_CTRL:
				rc = bsc_sccplite_rx_ctrl(msc, msg);
				break;
			case IPAC_PROTO_EXT_MGCP:
				rc = bsc_sccplite_rx_mgcp(msc, msg);
				break;
			}
			break;
		case IPAC_PROTO_MGCP_OLD:
			rc = bsc_sccplite_rx_mgcp(msc, msg);
			break;
		default:
			LOG_MSC(msc, LOGL_NOTICE, "MTP-User-SAP: %s: Unexpected IPA proto %u\n",
				osmo_mtp_prim_name(oph), ih->proto);
			break;
		}
		break;
	case OSMO_PRIM(OSMO_MTP_PRIM_PAUSE, PRIM_OP_INDICATION):
		LOGP(DMSC, LOGL_NOTICE, "MTP-User-SAP: Unhandled %s\n",
		     osmo_mtp_prim_name(oph));
		break;
	case OSMO_PRIM(OSMO_MTP_PRIM_RESUME, PRIM_OP_INDICATION):
		LOGP(DMSC, LOGL_NOTICE, "MTP-User-SAP: Unhandled %s\n",
		     osmo_mtp_prim_name(oph));
		break;
	case OSMO_PRIM(OSMO_MTP_PRIM_STATUS, PRIM_OP_INDICATION):
		LOGP(DMSC, LOGL_NOTICE, "MTP-User-SAP: Unhandled %s\n",
		     osmo_mtp_prim_name(oph));
		break;
	default:
		LOGP(DMSC, LOGL_ERROR, "MTP-User-SAP: Unhandled %s\n",
		     osmo_mtp_prim_name(oph));
		break;
	}

ret_free:
	msgb_free(oph->msg);
	return rc;
}

/* Allocate resources to make a new connection oriented sigtran connection
 * (not the connection ittself!) */
enum bsc_con osmo_bsc_sigtran_new_conn(struct gsm_subscriber_connection *conn, struct bsc_msc_data *msc)
{
	struct osmo_ss7_instance *ss7;
	struct gsm_bts *bts = conn_get_bts(conn);

	OSMO_ASSERT(conn);
	OSMO_ASSERT(msc);

	ss7 = osmo_ss7_instance_find(msc->a.cs7_instance);
	OSMO_ASSERT(ss7);
	LOG_MSC(msc, LOGL_INFO, "Initializing resources for new SCCP connection: %s...\n",
		osmo_sccp_addr_name(ss7, &msc->a.msc_addr));

	if (a_reset_conn_ready(msc) == false) {
		LOG_MSC(msc, LOGL_ERROR, "MSC is not connected. Dropping.\n");
		return BSC_CON_REJECT_NO_LINK;
	}

	if (bts && !bsc_grace_allow_new_connection(bts->network, bts)) {
		LOG_MSC(msc, LOGL_NOTICE, "BSC in grace period. No new connections.\n");
		return BSC_CON_REJECT_RF_GRACE;
	}

	conn->sccp.msc = msc;

	return BSC_CON_SUCCESS;
}

/* Open a new connection oriented sigtran connection */
/* Allow test to overwrite it */
__attribute__((weak)) int osmo_bsc_sigtran_open_conn(struct gsm_subscriber_connection *conn, struct msgb *msg)
{
	struct osmo_ss7_instance *ss7;
	struct bsc_msc_data *msc;
	struct bsc_sccp_inst *bsc_sccp;
	uint32_t conn_id;
	int rc;

	OSMO_ASSERT(conn);
	OSMO_ASSERT(msg);
	OSMO_ASSERT(conn->sccp.msc);
	OSMO_ASSERT(conn->sccp.conn.conn_id == SCCP_CONN_ID_UNSET);

	msc = conn->sccp.msc;

	if (a_reset_conn_ready(msc) == false) {
		LOG_MSC(msc, LOGL_ERROR, "MSC is not connected. Dropping.\n");
		return -EINVAL;
	}

	bsc_sccp = bsc_sccp_user_get_bsc_sccp(msc->a.sccp_user);
	conn->sccp.conn.conn_id = conn_id = bsc_sccp_inst_next_conn_id(bsc_sccp);
	if (conn->sccp.conn.conn_id == SCCP_CONN_ID_UNSET) {
		LOG_MSC(msc, LOGL_ERROR, "Unable to allocate SCCP Connection ID\n");
		return -1;
	}
	if (bsc_sccp_inst_register_gscon(bsc_sccp, &conn->sccp.conn) < 0) {
		LOG_MSC(msc, LOGL_ERROR, "Unable to register SCCP connection (id=%u)\n", conn->sccp.conn.conn_id);
		return -1;
	}
	LOG_MSC(msc, LOGL_DEBUG, "Allocated new connection id: %u\n", conn->sccp.conn.conn_id);
	ss7 = osmo_ss7_instance_find(msc->a.cs7_instance);
	OSMO_ASSERT(ss7);
	LOG_MSC(msc, LOGL_INFO, "Opening new SCCP connection (id=%u): %s\n",
		conn_id, osmo_sccp_addr_name(ss7, &msc->a.msc_addr));

	rc = bsc_sccp_tx_conn_req_msg(msc->a.sccp_user, conn_id, &msc->a.bsc_addr,
				      &msc->a.msc_addr, msg);
	if (rc >= 0)
		conn->sccp.state = SUBSCR_SCCP_ST_WAIT_CONN_CONF;

	return rc;
}

/* Send data to MSC, the function will take ownership of *msg */
int osmo_bsc_sigtran_send(struct gsm_subscriber_connection *conn, struct msgb *msg)
{
	struct osmo_ss7_instance *ss7;
	int conn_id;
	int rc;
	struct bsc_msc_data *msc;

	OSMO_ASSERT(conn);
	OSMO_ASSERT(msg);

	if (!conn->sccp.msc) {
		LOGP(DMSC, LOGL_ERROR, "MSC is not connected. Dropping.\n");
		msgb_free(msg);
		return -EINVAL;
	}

	msc = conn->sccp.msc;

	/* Log the type of the message we are sending. This is just
	 * informative, do not stop if detecting the type fails */
	if (msg->len >= 3) {
		switch (msg->data[0]) {
		case BSSAP_MSG_BSS_MANAGEMENT:
			rate_ctr_inc(rate_ctr_group_get_ctr(msc->msc_ctrs, MSC_CTR_BSSMAP_TX_BSS_MANAGEMENT));
			LOG_MSC(msc, LOGL_INFO, "Tx MSC: BSSMAP: %s\n",
			     gsm0808_bssmap_name(msg->data[2]));
			break;
		case BSSAP_MSG_DTAP:
			rate_ctr_inc(rate_ctr_group_get_ctr(msc->msc_ctrs, MSC_CTR_BSSMAP_TX_DTAP));
			LOG_MSC(msc, LOGL_INFO, "Tx MSC: DTAP\n");
			break;
		default:
			rate_ctr_inc(rate_ctr_group_get_ctr(msc->msc_ctrs, MSC_CTR_BSSMAP_TX_UNKNOWN));
			LOG_MSC(msc, LOGL_ERROR, "Tx MSC: unknown message type: 0x%x\n",
			     msg->data[0]);
		}
	} else {
		rate_ctr_inc(rate_ctr_group_get_ctr(msc->msc_ctrs, MSC_CTR_BSSMAP_TX_SHORT));
		LOG_MSC(msc, LOGL_ERROR, "Tx MSC: message too short: %u\n", msg->len);
	}

	if (a_reset_conn_ready(msc) == false) {
		rate_ctr_inc(rate_ctr_group_get_ctr(msc->msc_ctrs, MSC_CTR_BSSMAP_TX_ERR_CONN_NOT_READY));
		LOG_MSC(msc, LOGL_ERROR, "MSC is not connected. Dropping.\n");
		msgb_free(msg);
		return -EINVAL;
	}

	conn_id = conn->sccp.conn.conn_id;

	ss7 = osmo_ss7_instance_find(msc->a.cs7_instance);
	OSMO_ASSERT(ss7);
	LOG_MSC(msc, LOGL_DEBUG, "Sending connection (id=%d) oriented data to MSC: %s (%s)\n",
		conn_id, osmo_sccp_addr_name(ss7, &msc->a.msc_addr), osmo_hexdump(msg->data, msg->len));

	rc = bsc_sccp_tx_data_msg(msc->a.sccp_user, conn_id, msg);
	if (rc >= 0)
		rate_ctr_inc(rate_ctr_group_get_ctr(msc->msc_ctrs, MSC_CTR_BSSMAP_TX_SUCCESS));
	else
		rate_ctr_inc(rate_ctr_group_get_ctr(msc->msc_ctrs, MSC_CTR_BSSMAP_TX_ERR_SEND));

	return rc;
}

/* Close all open sigtran connections and channels */
void osmo_bsc_sigtran_reset(struct bsc_msc_data *msc)
{
	struct gsm_subscriber_connection *conn, *conn_temp;
	OSMO_ASSERT(msc);

	/* Drop all ongoing paging requests that this MSC has created on any BTS */
	paging_flush_network(msc->network, msc);

	/* Close all open connections */
	llist_for_each_entry_safe(conn, conn_temp, &bsc_gsmnet->subscr_conns, entry) {

		/* We only may close connections which actually belong to this
		 * MSC. All other open connections are left untouched */
		if (conn->sccp.msc == msc) {
			/* Take down all occopied RF channels */
			/* Disconnect all Sigtran connections */
			/* Delete subscriber connection */
			osmo_fsm_inst_term(conn->fi, OSMO_FSM_TERM_REQUEST, NULL);
		}
	}
}

/***********************************************************************
 * A-worker pool: reacting to what a worker reports
 ***********************************************************************/

/* Forget the SCCP connections of this MSC without disconnecting them: the SCCP connection state they refer to
 * lives in the worker and is gone with it, and an SCCP operation whose delivery is uncertain must never be
 * repeated. Clearing sccp.state keeps gscon_cleanup() from sending an N-DISCONNECT.req for them. */
static void msc_forget_sccp_conns(const struct bsc_msc_data *msc)
{
	struct gsm_subscriber_connection *conn;

	llist_for_each_entry(conn, &bsc_gsmnet->subscr_conns, entry) {
		if (conn->sccp.msc != msc)
			continue;
		conn->sccp.state = SUBSCR_SCCP_ST_NONE;
	}
}

/* The worker that owns this user's cs7 instance is gone (crash, IPC failure or a refused bind). */
static void a_worker_unavailable(struct bsc_sccp_user *user)
{
	uint32_t cs7_id = osmo_ss7_instance_get_id(bsc_sccp_user_get_ss7(user));
	struct bsc_msc_data *msc;

	llist_for_each_entry(msc, msc_list, entry) {
		if (msc->a.sccp_user != user)
			continue;
		LOG_MSC(msc, LOGL_ERROR, "the A-worker of cs7 instance %u is gone: dropping all SCCP"
			" connections and restarting the BSSMAP RESET procedure\n", cs7_id);
		bssmap_reset_set_disconnected(msc->a.bssmap_reset);
		msc_forget_sccp_conns(msc);
		osmo_bsc_sigtran_reset(msc);
	}
}

/* The user is bound in its worker. Check that the worker's cs7 instance really is the one this MSC is
 * configured for: the main process and the worker read separate configuration files, so a mismatch of the local
 * point code or of the ASP protocol is a configuration error that would otherwise only show up as traffic that
 * the MSC does not answer. */
static void a_worker_available(struct bsc_sccp_user *user)
{
	struct osmo_ss7_instance *ss7 = bsc_sccp_user_get_ss7(user);
	uint32_t cs7_id = osmo_ss7_instance_get_id(ss7);
	struct aworker_ipc_cs7_entry info;
	struct bsc_msc_data *msc;
	bool have_info;

	have_info = aworker_pool_cs7_info(cs7_id, &info);

	llist_for_each_entry(msc, msc_list, entry) {
		if (msc->a.sccp_user != user)
			continue;
		if (have_info) {
			if (msc->a.bsc_addr.pc != info.primary_pc)
				LOG_MSC(msc, LOGL_ERROR,
					"local (BSC) SCCP address uses point-code %s, but the A-worker's"
					" cs7 instance %u has primary point-code %s. Make the 'point-code' of"
					" cs7 instance %u identical in both configuration files.\n",
					osmo_ss7_pointcode_print(ss7, msc->a.bsc_addr.pc), cs7_id,
					osmo_ss7_pointcode_print2(ss7, info.primary_pc), cs7_id);
			if (msc->a.asp_proto != (enum osmo_ss7_asp_protocol)info.asp_proto)
				LOG_MSC(msc, LOGL_ERROR,
					"configured for %s, but the A-worker's cs7 instance %u runs %s\n",
					osmo_ss7_asp_protocol_name(msc->a.asp_proto), cs7_id,
					osmo_ss7_asp_protocol_name(info.asp_proto));
		}
		LOG_MSC(msc, LOGL_NOTICE, "A-worker of cs7 instance %u is ready\n", cs7_id);
		/* We would send a RESET anyway when the timer fires; do it now to connect faster. */
		bssmap_reset_resend_reset(msc->a.bssmap_reset);
	}
}

/* A transmit request could not be executed by the worker. See the TX_FAILED contract in aworker_ipc.h. */
static void a_worker_tx_failed(struct bsc_sccp_user *user, const struct aworker_ipc_tx_failed *f)
{
	struct bsc_sccp_inst *bsc_sccp = bsc_sccp_user_get_bsc_sccp(user);
	struct gsm_subscriber_connection *conn;

	if (f->ref_type == AWORKER_IPC_MT_TX_UNITDATA || f->conn_id == AWORKER_IPC_CONN_ID_NONE) {
		/* Connectionless: the BSSMAP RESET FSM repeats its own RESET, and a lost RESET ACK or paging
		 * message needs no action here beyond the log message the pool already wrote. */
		return;
	}

	conn = bsc_sccp_inst_get_gscon_by_conn_id(bsc_sccp, f->conn_id);
	if (!conn)
		return;

	/* Whether the request reached the network is either known to be "no" (NOT_EXECUTED) or unknown
	 * (EXECUTED_ERROR). In both cases this SCCP connection cannot be used any more, and in neither case may
	 * the operation be repeated. Drop the connection locally; the MSC will clear its side. */
	LOGPFSML(conn->fi, LOGL_ERROR, "A-worker could not send %s on this SCCP connection (conn_id %u);"
		 " releasing the connection without repeating the operation\n",
		 aworker_ipc_msg_type_name(f->ref_type), f->conn_id);
	conn->sccp.state = SUBSCR_SCCP_ST_NONE;
	osmo_fsm_inst_term(conn->fi, OSMO_FSM_TERM_ERROR, NULL);
}

static const struct aworker_sccp_user_ops a_worker_ops = {
	.tx_failed = a_worker_tx_failed,
	.unavailable = a_worker_unavailable,
	.available = a_worker_available,
};

/* Default point-code to be used as local address (BSC) */
#define BSC_DEFAULT_PC "0.23.3"

/* Default point-code to be used as remote address (MSC) */
#define MSC_DEFAULT_PC "0.23.1"

/* Default point-code to be used as remote address (MSC) */
#define MSC_DEFAULT_ADDR_NAME "addr-dyn-msc-default"

/* Initialize osmo sigtran backhaul */
int osmo_bsc_sigtran_init(struct llist_head *mscs)
{
	struct bsc_msc_data *msc;
	uint32_t default_pc;
	struct llist_head *ll_it;
	int rc;

	OSMO_ASSERT(mscs);
	msc_list = mscs;

	/* Apply default address on each MSC and validate which ss7 instance it runs on. */
	llist_for_each_entry(msc, msc_list, entry) {
		struct osmo_ss7_instance *s7i;

		/* An MSC with invalid cs7 instance defaults to cs7 instance 0 */
		if (!msc->a.cs7_instance_valid) {
			s7i = osmo_ss7_instance_find(0);
			if (!s7i) {
				LOG_MSC(msc, LOGL_NOTICE, "To auto-configure msc, creating cs7 instance 0 implicitly\n");
				s7i = osmo_ss7_instance_find_or_create(tall_bsc_ctx, 0);
				OSMO_ASSERT(s7i);
			}
			msc->a.cs7_instance = osmo_ss7_instance_get_id(s7i);
			msc->a.cs7_instance_valid = true;
		} else {
			s7i = osmo_ss7_instance_find(msc->a.cs7_instance);
			if (!s7i && aworker_pool_enabled()) {
				/* With a worker pool nothing else creates the instance: the main process has no
				 * SCCP client, and it needs the instance for the point-code format, the address
				 * book and as the key of the cs7 instance -> worker routing. */
				LOG_MSC(msc, LOGL_NOTICE, "creating cs7 instance %u implicitly\n",
					msc->a.cs7_instance);
				s7i = osmo_ss7_instance_find_or_create(tall_bsc_ctx, msc->a.cs7_instance);
				OSMO_ASSERT(s7i);
			}
		}

		/* User didn't configure an 'msc-addr' in VTY for this msc, add
		 * default SCCP address for the MSC to the address book */
		if (!msc->a.msc_addr_name) {
			msc->a.msc_addr_name = talloc_strdup(msc, MSC_DEFAULT_ADDR_NAME);
			LOG_MSC(msc, LOGL_NOTICE, "To auto-configure msc, adding address '%s' to cs7 instance 0 address-book implicitly\n",
				msc->a.msc_addr_name);
		}
		if (!msc->a.msc_addr.presence) {
			struct osmo_ss7_instance *ss7;
			ss7 = osmo_sccp_addr_by_name(&msc->a.msc_addr, msc->a.msc_addr_name);
			if (!ss7) {
				osmo_sccp_make_addr_pc_ssn(&msc->a.msc_addr,
							   osmo_ss7_pointcode_parse(s7i, MSC_DEFAULT_PC),
							   OSMO_SCCP_SSN_BSSAP);
				rc = osmo_sccp_addr_create(s7i, msc->a.msc_addr_name, &msc->a.msc_addr);
				if (rc < 0)
					return -EINVAL;
			} else {
				OSMO_ASSERT(s7i == ss7);
				osmo_sccp_make_addr_pc_ssn(&msc->a.msc_addr,
							   osmo_ss7_pointcode_parse(s7i, MSC_DEFAULT_PC),
							   OSMO_SCCP_SSN_BSSAP);
				rc = osmo_sccp_addr_update(s7i, msc->a.msc_addr_name, &msc->a.msc_addr);
				if (rc < 0)
					return -EINVAL;
			}
		}
	}

	/* Guard against multiple MSCs with identical config */
	/* (more optimally, we'd only iterate the remaining other mscs after this msc, but this happens only
	 * during startup, so nevermind that complexity and rather check each pair twice. That also ensures to
	 * compare all MSCs that have no explicit msc_addr set, see osmo_sccp_make_addr_pc_ssn() above.) */
	llist_for_each_entry(msc, msc_list, entry) {
		struct bsc_msc_data *msc2;
		llist_for_each_entry(msc2, msc_list, entry) {
			if (msc2 == msc)
				continue;
			if (msc->a.cs7_instance != msc2->a.cs7_instance)
				continue;
			if (osmo_sccp_addr_cmp(&msc->a.msc_addr, &msc2->a.msc_addr, OSMO_SCCP_ADDR_T_PC) == 0) {
				LOGP(DMSC, LOGL_ERROR, "'msc %d' and 'msc %d' cannot use the same remote PC"
					" %s on the same cs7 instance %u\n",
					msc->nr, msc2->nr, osmo_sccp_addr_dump(&msc->a.msc_addr), msc->a.cs7_instance);
				return -EINVAL;
			}
		}
	}

	/* Set up exactly one SCCP user and one ASP+AS per cs7 instance.
	 * Iterate cs7 instance indexes and see for each one whether an MSC is configured for it.
	 * The 'msc' / 'msc-addr' command selects the cs7 instance used for an MSC.
	 */
	llist_for_each(ll_it, &osmo_ss7_instances) {
		struct osmo_ss7_instance *inst = osmo_ss7_instances_llist_entry(ll_it);
		char inst_name[32];
		enum osmo_ss7_asp_protocol used_proto = OSMO_SS7_ASP_PROT_NONE;
		int prev_msc_nr;
		uint32_t inst_id = osmo_ss7_instance_get_id(inst);

		struct osmo_sccp_instance *sccp;
		struct bsc_sccp_inst *bsc_sccp;

		llist_for_each_entry(msc, msc_list, entry) {
			/* An MSC with invalid cs7 instance id defaults to cs7 instance 0 */
			if (inst_id != msc->a.cs7_instance)
				continue;

			/* This msc runs on this cs7 inst. Check the asp_proto. */
			if (used_proto != OSMO_SS7_ASP_PROT_NONE
			    && used_proto != msc->a.asp_proto) {
				LOGP(DMSC, LOGL_ERROR, "'msc %d' and 'msc %d' with differing ASP protocols"
				     " %s and %s cannot use the same cs7 instance %u\n",
				     prev_msc_nr, msc->nr,
				     osmo_ss7_asp_protocol_name(used_proto),
				     osmo_ss7_asp_protocol_name(msc->a.asp_proto),
				     inst_id);
				return -EINVAL;
			}

			used_proto = msc->a.asp_proto;
			prev_msc_nr = msc->nr;
			/* still run through the other MSCs to catch asp_proto mismatches */
		}

		if (used_proto == OSMO_SS7_ASP_PROT_NONE) {
			/* This instance has no MSC associated with it */
			LOGP(DMSC, LOGL_ERROR, "cs7 instance %u has no MSCs configured to run on it\n", inst_id);
			continue;
		}

		snprintf(inst_name, sizeof(inst_name), "A-%u-%s", inst_id, osmo_ss7_asp_protocol_name(used_proto));

		if (aworker_pool_enabled()) {
			/* The A-worker owns the SIGTRAN stack of this cs7 instance: there is no SCCP instance in
			 * this process. The main process keeps the conn_id registry, because it is the side that
			 * allocates connection ids and knows the subscriber connections. */
			LOGP(DAWORKER, LOGL_NOTICE, "A/%s on cs7 instance %u is owned by an A-worker\n",
			     osmo_ss7_asp_protocol_name(used_proto), inst_id);
			if (used_proto == OSMO_SS7_ASP_PROT_IPA) {
				LOGP(DAWORKER, LOGL_FATAL,
				     "cs7 instance %u runs SCCPlite (IPA), which the A-worker pool does not"
				     " support: SCCPlite carries MGCP and CTRL inside the SIGTRAN multiplex,"
				     " so those would have to be proxied through the workers as well."
				     " Use AoIP (M3UA), or do not configure 'a-worker-pool'.\n", inst_id);
				return -ENOTSUP;
			}
			if (!osmo_ss7_pc_is_valid(osmo_ss7_instance_get_primary_pc(inst))) {
				LOGP(DAWORKER, LOGL_FATAL,
				     "cs7 instance %u has no valid 'point-code'. With an A-worker pool the main"
				     " configuration file must set it, so that the local (BSC) SCCP address can"
				     " be derived without an SCCP instance.\n", inst_id);
				return -EINVAL;
			}
			sccp = NULL;
			bsc_sccp = bsc_sccp_inst_alloc(tall_bsc_ctx);
		} else {
			LOGP(DMSC, LOGL_NOTICE, "Initializing SCCP connection for A/%s on cs7 instance %u\n",
			     osmo_ss7_asp_protocol_name(used_proto), inst_id);

			/* SS7 Protocol stack */
			default_pc = osmo_ss7_pointcode_parse(NULL, BSC_DEFAULT_PC);
			sccp = osmo_sccp_simple_client_on_ss7_id(tall_bsc_ctx, inst_id, inst_name,
								 default_pc, used_proto,
								 0, DEFAULT_ASP_LOCAL_IP,
								 0, DEFAULT_ASP_REMOTE_IP);
			if (!sccp)
				return -EINVAL;

			bsc_sccp = bsc_sccp_inst_alloc(tall_bsc_ctx);
			bsc_sccp->sccp = sccp;
			osmo_sccp_set_priv(sccp, bsc_sccp);
		}

		/* Now that the SCCP client is set up, configure all MSCs on this cs7 instance to use it */
		llist_for_each_entry(msc, msc_list, entry) {
			char msc_name[32];

			/* Skip MSCs that don't run on this cs7 instance */
			if (inst_id != msc->a.cs7_instance)
				continue;

			snprintf(msc_name, sizeof(msc_name), "msc-%d", msc->nr);

			msc->a.sccp = sccp;

			/* In SCCPlite, the MSC side of the MGW endpoint is configured by the MSC. Since we have
			 * no way to figure out which CallID ('C:') the MSC will issue in its CRCX command, set
			 * an X-Osmo-IGN flag telling osmo-mgw to ignore CallID mismatches for this endpoint.
			 * If an explicit VTY command has already indicated whether or not to send X-Osmo-IGN, do
			 * not overwrite that setting. */
			if (msc_is_sccplite(msc) && !msc->x_osmo_ign_configured)
				msc->x_osmo_ign |= MGCP_X_OSMO_IGN_CALLID;

			/* If unset, use default local SCCP address */
			if (!msc->a.bsc_addr.presence) {
				if (sccp)
					osmo_sccp_local_addr_by_instance(&msc->a.bsc_addr, sccp,
									 OSMO_SCCP_SSN_BSSAP);
				else
					/* Same address osmo_sccp_local_addr_by_instance() would build, but
					 * taken from the cs7 instance directly: in worker mode there is no
					 * SCCP instance here. */
					osmo_sccp_make_addr_pc_ssn(&msc->a.bsc_addr,
								   osmo_ss7_instance_get_primary_pc(inst),
								   OSMO_SCCP_SSN_BSSAP);
			}

			if (!osmo_sccp_check_addr(&msc->a.bsc_addr, OSMO_SCCP_ADDR_T_SSN | OSMO_SCCP_ADDR_T_PC)) {
				LOG_MSC(msc, LOGL_ERROR, "%s: invalid local (BSC) SCCP address: %s\n",
					inst_name, osmo_sccp_addr_name(inst, &msc->a.bsc_addr));
				return -EINVAL;
			}

			if (!osmo_sccp_check_addr(&msc->a.msc_addr, OSMO_SCCP_ADDR_T_SSN | OSMO_SCCP_ADDR_T_PC)) {
				LOG_MSC(msc, LOGL_ERROR, "%s: invalid remote (MSC) SCCP address: %s\n",
					inst_name, osmo_sccp_addr_name(inst, &msc->a.msc_addr));
				return -EINVAL;
			}

			LOG_MSC(msc, LOGL_NOTICE, "%s: local (BSC) SCCP address: %s\n",
				inst_name, osmo_sccp_addr_name(inst, &msc->a.bsc_addr));
			LOG_MSC(msc, LOGL_NOTICE, "%s: remote (MSC) SCCP address: %s\n",
				inst_name, osmo_sccp_addr_name(inst, &msc->a.msc_addr));

			/* Bind SCCP user. Bind only one user per cs7 instance and bsc_addr. */
			if (aworker_pool_enabled()) {
				msc->a.sccp_user = aworker_sccp_user_find(inst_id, msc->a.bsc_addr.ssn);
				LOG_MSC(msc, LOGL_NOTICE, "%s: %s\n", inst_name,
					msc->a.sccp_user ? "user already registered for this cs7 instance"
							 : "registering SCCP user with the A-worker pool");
				if (!msc->a.sccp_user)
					msc->a.sccp_user = aworker_sccp_user_bind(tall_bsc_ctx, inst, bsc_sccp,
										  msc_name, sccp_sap_up,
										  msc->a.bsc_addr.ssn,
										  &a_worker_ops);
			} else {
				msc->a.sccp_user = bsc_sccp_user_find(sccp, msc->a.bsc_addr.ssn,
								      msc->a.bsc_addr.pc);
				LOG_MSC(msc, LOGL_NOTICE, "%s: %s\n", inst_name,
					msc->a.sccp_user ? "user already bound for this SCCP instance"
							 : "binding SCCP user");
				if (!msc->a.sccp_user)
					msc->a.sccp_user = bsc_sccp_user_bind(tall_bsc_ctx, sccp, msc_name,
									      sccp_sap_up,
									      msc->a.bsc_addr.ssn);
			}
			if (!msc->a.sccp_user)
				return -EINVAL;

			if (msc_is_sccplite(msc)) {
				/* Bind MTP user to Tx/RxMGCP/CTRL over the SCCPlite IPA multiplex.
				 * Bind only one user per osmo_ss7_instance. */
				struct osmo_ss7_instance *s7i = osmo_sccp_get_ss7(msc->a.sccp);
				msc->a.mtp_user = osmo_ss7_user_find_by_si(s7i, MTP_SI_NI11_OSMO_IPA);
				if (!msc->a.mtp_user) {
					msc->a.mtp_user = osmo_ss7_user_create(s7i, "MGCP/CTRL-IPA");
					if (!msc->a.mtp_user)
						return -EINVAL;
					osmo_ss7_user_set_prim_cb(msc->a.mtp_user, mtp_sap_up);
					osmo_ss7_user_set_priv(msc->a.mtp_user, s7i);
					osmo_ss7_user_register(msc->a.mtp_user, MTP_SI_NI11_OSMO_IPA);
				}
			}

			/* Start MSC-Reset procedure */
			a_reset_alloc(msc, msc_name);
		}
	}

	return 0;
}
