/* osmo-bsc's SCCP users behind an A-worker (aworker_users.c) and the session client that finds it (aworker_client.c) */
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

/* The production code of osmo-bsc's side is exercised: the real session client, IPC links, osmo_io event loop and the
 * worker-backed SCCP User backend, reached through bsc_sccp_tx_*(). This test plays the other two processes by hand, with the
 * same codec: the Supervisor, on a real 'supervisor-socket', and the worker's end of the data link.
 *
 * What is checked: how the users are bound, every transmit operation as it appears on the wire, the up-call path, the
 * reaction to TX_FAILED, the data limits, and what happens when the worker or the Supervisor goes away or misbehaves. */

#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/select.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/utils.h>
#include <osmocom/sigtran/osmo_ss7.h>
#include <osmocom/sigtran/sccp_sap.h>
#include <osmocom/vty/command.h>
#include <osmocom/vty/logging.h>
#include <osmocom/vty/vty.h>

#include <osmocom/bsc/aworker_cfg.h>
#include <osmocom/bsc/aworker_client.h>
#include <osmocom/bsc/aworker_ipc.h>
#include <osmocom/bsc/aworker_ipc_link.h>
#include <osmocom/bsc/aworker_log.h>
#include <osmocom/bsc/aworker_sccp_user.h>
#include <osmocom/bsc/bsc_sccp_backend.h>
#include <osmocom/bsc/gsm_data.h>

extern void *tall_bsc_ctx;	/* defined in libbsc */
static void *ctx;
static unsigned int failures;
static char g_dir[100];

#define CHECK(exp) do { \
		if (!(exp)) { \
			printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #exp); \
			failures++; \
		} \
	} while (0)

static const struct log_info test_log_info = { .cat = osmo_bsc_categories, .num_cat = Debug_LastEntry };

/* Run the event loop a few times, so that queued records are written and received ones are processed. */
static void pump(void)
{
	unsigned int i;
	for (i = 0; i < 8; i++)
		osmo_select_main(1);
}

/***********************************************************************
 * The worker end of the data link, played by hand
 ***********************************************************************/

struct fake_worker {
	int fd;				/* worker end of the socketpair */
	uint16_t idx;
	uint32_t tx_seq;		/* next sequence number we send */
	uint32_t rx_seq;		/* sequence number we expect next */
	/*! The real worker's link layer answers ECHO_REQ by itself; so does this one, unless a test (T13) handles
	 * ECHO by hand. */
	bool manual_echo;
	/*! Receive buffer. A decoded message points its DATA view into the buffer it was decoded from, so the
	 * buffer must outlive the struct aworker_ipc_msg the caller inspects -- exactly as the link keeps the
	 * received record alive for the duration of its rx_cb. */
	uint8_t rxbuf[AWORKER_IPC_MAX_FRAME + 1];
};

static void fw_send(struct fake_worker *fw, struct msgb *msg)
{
	ssize_t rc;

	OSMO_ASSERT(msg);
	aworker_ipc_frame_set_seq(msgb_data(msg), fw->tx_seq++);
	rc = send(fw->fd, msgb_data(msg), msgb_length(msg), 0);
	CHECK(rc == (ssize_t)msgb_length(msg));
	msgb_free(msg);
}

/* Receive one record, or return false if none is pending. ECHO_REQ is answered here like the real link layer does
 * (unless manual_echo). */
static bool fw_recv(struct fake_worker *fw, struct aworker_ipc_msg *m)
{
	ssize_t len;
	int rc;

	for (;;) {
		len = recv(fw->fd, fw->rxbuf, sizeof(fw->rxbuf), MSG_DONTWAIT);
		if (len <= 0)
			return false;
		rc = aworker_ipc_dec(m, fw->rxbuf, (size_t)len, AWORKER_IPC_ROLE_WORKER);
		CHECK(rc == 0);
		if (rc < 0)
			return false;
		CHECK(m->seq == fw->rx_seq);
		fw->rx_seq++;
		if (m->type == AWORKER_IPC_MT_ECHO_REQ && !fw->manual_echo) {
			struct msgb *rsp;
			OSMO_ASSERT(aworker_ipc_enc_echo(ctx, &rsp, true, m->u.echo_token) == 0);
			fw_send(fw, rsp);
			continue;
		}
		return true;
	}
}

/* Receive the next record and check its type. */
static bool fw_expect(struct fake_worker *fw, uint8_t type, struct aworker_ipc_msg *m)
{
	if (!fw_recv(fw, m)) {
		printf("  FAIL worker: expected %s, nothing received\n",
		       aworker_ipc_msg_type_name(type));
		failures++;
		return false;
	}
	if (m->type != type) {
		printf("  FAIL worker: expected %s, got %s\n", aworker_ipc_msg_type_name(type),
		       aworker_ipc_msg_type_name(m->type));
		failures++;
		return false;
	}
	return true;
}

static bool fw_idle(struct fake_worker *fw)
{
	struct aworker_ipc_msg m;
	if (!fw_recv(fw, &m))
		return true;
	printf("  FAIL worker: unexpected %s\n", aworker_ipc_msg_type_name(m.type));
	failures++;
	return false;
}

/* The main side queues its HELLO for every worker when the pool starts; read it and answer it. */
static void fw_hello(struct fake_worker *fw)
{
	struct aworker_ipc_msg m;
	struct msgb *msg;

	CHECK(fw_expect(fw, AWORKER_IPC_MT_HELLO, &m));
	CHECK(m.u.hello.role == AWORKER_IPC_ROLE_MAIN);
	CHECK(m.u.hello.worker_idx == fw->idx);
	CHECK(m.u.hello.max_frame == AWORKER_IPC_MAX_FRAME && m.u.hello.max_data == AWORKER_IPC_MAX_DATA);
	CHECK(aworker_ipc_enc_hello(ctx, &msg, AWORKER_IPC_ROLE_WORKER, fw->idx, 4242, "test-worker") == 0);
	fw_send(fw, msg);
}

/***********************************************************************
 * The SCCP user
 ***********************************************************************/

struct user_state {
	const char *name;
	struct bsc_sccp_user *user;
	struct bsc_sccp_inst *bsc_sccp;
	unsigned int available;
	unsigned int unavailable;
	unsigned int prims;
	unsigned int tx_failed;
	/* last up-call */
	unsigned int last_prim;
	unsigned int last_op;
	uint32_t last_conn_id;
	unsigned int last_len;
	uint8_t last_data0;
	/* last TX_FAILED */
	struct aworker_ipc_tx_failed last_f;
};

static struct user_state us0;

static struct user_state *us_of(struct bsc_sccp_user *user)
{
	OSMO_ASSERT(us0.user == user);
	return &us0;
}

static int test_prim_cb(struct bsc_sccp_user *user, struct osmo_prim_hdr *oph)
{
	struct user_state *u = us_of(user);
	struct osmo_scu_prim *prim = (struct osmo_scu_prim *)oph;

	u->prims++;
	u->last_prim = oph->primitive;
	u->last_op = oph->operation;
	u->last_conn_id = AWORKER_IPC_CONN_ID_NONE;
	switch (oph->primitive) {
	case OSMO_SCU_PRIM_N_CONNECT:
		u->last_conn_id = prim->u.connect.conn_id;
		break;
	case OSMO_SCU_PRIM_N_DATA:
		u->last_conn_id = prim->u.data.conn_id;
		break;
	case OSMO_SCU_PRIM_N_DISCONNECT:
		u->last_conn_id = prim->u.disconnect.conn_id;
		break;
	default:
		break;
	}
	u->last_len = oph->msg && msgb_l2(oph->msg) ? msgb_l2len(oph->msg) : 0;
	u->last_data0 = u->last_len ? ((uint8_t *)msgb_l2(oph->msg))[0] : 0;
	/* Same contract as the in-process backend: we own the msgb. */
	msgb_free(oph->msg);
	return 0;
}

static void test_available(struct bsc_sccp_user *user)
{
	us_of(user)->available++;
}

static void test_unavailable(struct bsc_sccp_user *user)
{
	us_of(user)->unavailable++;
}

static void test_tx_failed(struct bsc_sccp_user *user, const struct aworker_ipc_tx_failed *f)
{
	struct user_state *u = us_of(user);
	u->tx_failed++;
	u->last_f = *f;
}

static const struct aworker_sccp_user_ops test_ops = {
	.tx_failed = test_tx_failed,
	.unavailable = test_unavailable,
	.available = test_available,
};

/***********************************************************************
 * The Supervisor, played by hand
 ***********************************************************************/

#define NONCE	0x1122334455667788ULL

static struct fake_worker fw = { .fd = -1 };
static struct osmo_ss7_instance *ss7;
static int g_lfd = -1;

static struct {
	struct aworker_ipc_link *link;
	unsigned int opened, closes;
	uint32_t session;
} sup;

static void s_rx(struct aworker_ipc_link *link, const struct aworker_ipc_msg *m)
{
	if (m->type == AWORKER_IPC_MT_SESSION_OPEN) {
		struct msgb *msg;

		sup.opened++;
		OSMO_ASSERT(aworker_ipc_enc_session_accept(ctx, &msg, ++sup.session, NONCE, 1) == 0);
		CHECK(aworker_ipc_link_send(link, msg, NULL) == 0);
	} else if (m->type == AWORKER_IPC_MT_SESSION_CLOSE) {
		sup.closes++;
	}
}

static void s_closed(struct aworker_ipc_link *link, const struct aworker_ipc_link_close_info *info)
{
	aworker_ipc_link_free(link);
	sup.link = NULL;
}

static const struct aworker_ipc_link_ops s_ops = { .rx_cb = s_rx, .closed_cb = s_closed };

/* Accept the client (it retries within 1 s) and its session. */
static void sup_accept(void)
{
	struct aworker_ipc_link_cfg cfg = {
		.role = AWORKER_IPC_ROLE_SUPERVISOR, .pid = getpid(), .ident = "test", .log_cat = DLGLOBAL,
		.classes = AWORKER_IPC_CLASS_SESSION, .fd_passing = true,
	};
	unsigned int i, opened = sup.opened;
	int fd = -1;

	for (i = 0; i < 3000 && fd < 0; i++) {
		osmo_select_main(1);
		fd = accept4(g_lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (fd < 0)
			usleep(1000);
	}
	OSMO_ASSERT(fd >= 0 && aworker_ipc_link_alloc(&sup.link, ctx, fd, &cfg, &s_ops, NULL) == 0);
	for (i = 0; i < 1000 && sup.opened == opened; i++)
		osmo_select_main(1);
	CHECK(sup.opened == opened + 1);
	pump();
}

/* WORKER_UP with a new worker end in fw. */
static void sup_worker_up(uint32_t cs7_id, uint32_t incarnation)
{
	struct aworker_ipc_cs7_info info = {
		.count = 1,
		.e[0] = { .cs7_id = cs7_id, .primary_pc = 0x17, .asp_proto = OSMO_SS7_ASP_PROT_M3UA, .num_as = 1 },
	};
	struct msgb *msg;
	int sv[2];

	OSMO_ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);
	if (fw.fd >= 0)
		close(fw.fd);
	fw = (struct fake_worker){ .fd = sv[1], .tx_seq = 1, .rx_seq = 1 };
	OSMO_ASSERT(aworker_ipc_enc_worker_up(ctx, &msg, 0, incarnation, sup.session, &info) == 0);
	CHECK(aworker_ipc_link_send_fd(sup.link, msg, sv[0], NULL) == 0);
	pump();
}

static void addr_pc(struct osmo_sccp_addr *a, uint32_t pc, uint32_t ssn)
{
	memset(a, 0, sizeof(*a));
	a->presence = OSMO_SCCP_ADDR_T_PC | OSMO_SCCP_ADDR_T_SSN;
	a->ri = OSMO_SCCP_RI_SSN_PC;
	a->pc = pc;
	a->ssn = ssn;
}

static struct msgb *data_msgb(unsigned int len, uint8_t seed)
{
	struct msgb *msg = msgb_alloc_c(ctx, OSMO_MAX(len, 1) + 16, "test data");
	unsigned int i;

	OSMO_ASSERT(msg);
	for (i = 0; i < len; i++)
		msgb_put_u8(msg, (uint8_t)(seed + i));
	return msg;
}

static void user_bind(void)
{
	us0 = (struct user_state){ .name = "msc-0" };
	us0.bsc_sccp = bsc_sccp_inst_alloc(ctx);
	us0.user = aworker_sccp_user_bind(ctx, ss7, us0.bsc_sccp, us0.name, test_prim_cb, OSMO_SCCP_SSN_BSSAP, &test_ops);
}

/* The worker answers the USER_BIND it must have got. \returns its user_ref. */
static uint32_t fw_bind_result(uint16_t result)
{
	struct aworker_ipc_msg m;
	struct msgb *msg;

	if (!fw_expect(&fw, AWORKER_IPC_MT_USER_BIND, &m))
		return 0;
	CHECK(m.u.user_bind.cs7_id == 0 && m.u.user_bind.ssn == OSMO_SCCP_SSN_BSSAP && m.user_ref != 0);
	CHECK(!strcmp(m.u.user_bind.name, "msc-0"));
	CHECK(aworker_ipc_enc_user_bind_result(ctx, &msg, m.user_ref, result) == 0);
	fw_send(&fw, msg);
	pump();
	return m.user_ref;
}

/***********************************************************************
 * T1: binding
 ***********************************************************************/

static uint32_t g_ref1;

static void test_t1_bind(void)
{
	struct aworker_ipc_cs7_entry e;
	struct osmo_ss7_instance *other = osmo_ss7_instance_find_or_create(ctx, 1);

	printf("T1: binding a user\n");
	user_bind();
	CHECK(us0.user);
	CHECK(us0.user->ops == &bsc_sccp_backend_worker_ops);
	CHECK(bsc_sccp_user_get_sccp(us0.user) == NULL);
	CHECK(bsc_sccp_user_get_ss7(us0.user) == ss7);
	CHECK(bsc_sccp_user_get_bsc_sccp(us0.user) == us0.bsc_sccp);
	CHECK(!aworker_sccp_user_ready(us0.user));
	CHECK(bsc_sccp_tx_data_msg(us0.user, 1, data_msgb(4, 0)) == -ENOTCONN);
	printf("  before there is a worker: not ready, transmit gives -ENOTCONN\n");

	CHECK(aworker_sccp_user_bind(ctx, ss7, us0.bsc_sccp, "dup", test_prim_cb, OSMO_SCCP_SSN_BSSAP, &test_ops) == NULL);
	CHECK(aworker_sccp_user_bind(ctx, other, us0.bsc_sccp, "other", test_prim_cb, OSMO_SCCP_SSN_BSSAP, &test_ops) == NULL);
	CHECK(aworker_sccp_user_find(0, OSMO_SCCP_SSN_BSSAP) == us0.user);
	CHECK(aworker_sccp_user_find(1, OSMO_SCCP_SSN_BSSAP) == NULL);
	CHECK(aworker_sccp_user_find(0, OSMO_SCCP_SSN_SMLC_BSSAP_LE) == NULL);
	printf("  a duplicate, and a user of a cs7 instance the worker does not own, are refused; find() works\n");

	sup_accept();
	CHECK(!aworker_client_link());
	printf("  a session alone does not make the worker available\n");
	sup_worker_up(0, 1);
	CHECK(!aworker_client_link() && !aworker_client_cs7_info(0, &e));
	fw_hello(&fw);
	pump();
	CHECK(aworker_client_link() != NULL);
	g_ref1 = fw_bind_result(AWORKER_IPC_BIND_OK);
	CHECK(us0.available == 1 && us0.unavailable == 0 && aworker_sccp_user_ready(us0.user));
	CHECK(aworker_client_cs7_info(0, &e) && e.primary_pc == 0x17 && e.asp_proto == OSMO_SS7_ASP_PROT_M3UA);
	CHECK(!aworker_client_cs7_info(7, &e));
	printf("  WORKER_UP and its handshake: USER_BIND, and the user is available; the worker's cs7 facts too\n");
	osmo_ss7_instance_destroy(other);
}

/***********************************************************************
 * T2: every transmit operation, as it appears on the worker's end
 ***********************************************************************/

static void test_t2_transmit(void)
{
	struct osmo_sccp_addr calling, called, resp;
	struct aworker_ipc_msg m;
	uint8_t co_data[8];
	unsigned int i;

	printf("T2: transmit operations\n");
	addr_pc(&calling, 0x17, OSMO_SCCP_SSN_BSSAP);
	addr_pc(&called, 0x18, OSMO_SCCP_SSN_BSSAP);
	addr_pc(&resp, 0x19, OSMO_SCCP_SSN_BSSAP);
	for (i = 0; i < sizeof(co_data); i++)
		co_data[i] = (uint8_t)(0xa0 + i);

	CHECK(bsc_sccp_tx_unitdata_msg(us0.user, &calling, &called, data_msgb(20, 0x10)) == 0);
	pump();
	CHECK(fw_expect(&fw, AWORKER_IPC_MT_TX_UNITDATA, &m));
	CHECK(!memcmp(&m.u.tx_unitdata.calling, &calling, sizeof(calling)));
	CHECK(!memcmp(&m.u.tx_unitdata.called, &called, sizeof(called)));
	CHECK(m.data.len == 20 && m.data.buf[0] == 0x10);
	printf("  TX_UNITDATA: addresses and %u octets of data\n", m.data.len);

	CHECK(bsc_sccp_tx_conn_req_msg(us0.user, 0x101, &calling, &called, data_msgb(30, 0x20)) == 0);
	pump();
	CHECK(fw_expect(&fw, AWORKER_IPC_MT_TX_CONN_REQ, &m));
	CHECK(m.u.tx_conn_req.conn_id == 0x101);
	CHECK(m.u.tx_conn_req.calling_present);
	CHECK(!memcmp(&m.u.tx_conn_req.calling, &calling, sizeof(calling)));
	CHECK(m.data.len == 30 && m.data.buf[0] == 0x20);
	printf("  TX_CONN_REQ: conn_id %u, calling address present\n", m.u.tx_conn_req.conn_id);

	/* No calling address: the optional address must be reported absent. */
	CHECK(bsc_sccp_tx_conn_req_msg(us0.user, 0x102, NULL, &called, data_msgb(0, 0)) == 0);
	pump();
	CHECK(fw_expect(&fw, AWORKER_IPC_MT_TX_CONN_REQ, &m));
	CHECK(m.u.tx_conn_req.conn_id == 0x102 && !m.u.tx_conn_req.calling_present && m.data.len == 0);
	printf("  TX_CONN_REQ without a calling address, empty data\n");

	CHECK(bsc_sccp_tx_conn_resp(us0.user, 0x103, &resp, co_data, sizeof(co_data)) == 0);
	pump();
	CHECK(fw_expect(&fw, AWORKER_IPC_MT_TX_CONN_RESP, &m));
	CHECK(m.u.tx_conn_resp.conn_id == 0x103);
	CHECK(!memcmp(&m.u.tx_conn_resp.resp, &resp, sizeof(resp)));
	CHECK(m.data.len == sizeof(co_data) && m.data.buf[0] == 0xa0);
	printf("  TX_CONN_RESP: conn_id %u, responding address, %u octets\n", m.u.tx_conn_resp.conn_id,
	       m.data.len);

	CHECK(bsc_sccp_tx_data_msg(us0.user, 0x104, data_msgb(40, 0x30)) == 0);
	pump();
	CHECK(fw_expect(&fw, AWORKER_IPC_MT_TX_DATA, &m));
	CHECK(m.u.tx_data.conn_id == 0x104 && m.data.len == 40 && m.data.buf[0] == 0x30);
	printf("  TX_DATA: conn_id %u, %u octets\n", m.u.tx_data.conn_id, m.data.len);

	CHECK(bsc_sccp_tx_disconn(us0.user, 0x105, &resp, 0x42) == 0);
	pump();
	CHECK(fw_expect(&fw, AWORKER_IPC_MT_TX_DISCONN, &m));
	CHECK(m.u.tx_disconn.conn_id == 0x105 && m.u.tx_disconn.cause == 0x42);
	CHECK(m.u.tx_disconn.resp_present);
	printf("  TX_DISCONN: conn_id %u, cause %u\n", m.u.tx_disconn.conn_id, m.u.tx_disconn.cause);

	CHECK(bsc_sccp_tx_disconn(us0.user, 0x106, NULL, 0) == 0);
	pump();
	CHECK(fw_expect(&fw, AWORKER_IPC_MT_TX_DISCONN, &m));
	CHECK(!m.u.tx_disconn.resp_present);
	printf("  TX_DISCONN without a responding address\n");

	CHECK(fw_idle(&fw));
}

/***********************************************************************
 * T3: data limits of the A interface are enforced before anything is sent
 ***********************************************************************/

static void test_t3_limits(void)
{
	struct osmo_sccp_addr calling, called;
	size_t blocks;
	int max;

	printf("T3: per-operation data limits\n");
	addr_pc(&calling, 0x17, OSMO_SCCP_SSN_BSSAP);
	addr_pc(&called, 0x18, OSMO_SCCP_SSN_BSSAP);
	blocks = talloc_total_blocks(ctx);

	max = aworker_ipc_sccp_max_data(AWORKER_IPC_MT_TX_UNITDATA);
	CHECK(bsc_sccp_tx_unitdata_msg(us0.user, &calling, &called, data_msgb(max, 1)) == 0);
	pump();
	{
		struct aworker_ipc_msg m;
		CHECK(fw_expect(&fw, AWORKER_IPC_MT_TX_UNITDATA, &m));
		CHECK(m.data.len == (unsigned int)max);
	}
	CHECK(bsc_sccp_tx_unitdata_msg(us0.user, &calling, &called, data_msgb(max + 1, 1)) == -EMSGSIZE);
	CHECK(fw_idle(&fw));
	printf("  TX_UNITDATA: %d octets accepted, %d rejected with -EMSGSIZE\n", max, max + 1);

	max = aworker_ipc_sccp_max_data(AWORKER_IPC_MT_TX_DATA);
	CHECK(bsc_sccp_tx_data_msg(us0.user, 7, data_msgb(max, 1)) == 0);
	pump();
	{
		struct aworker_ipc_msg m;
		CHECK(fw_expect(&fw, AWORKER_IPC_MT_TX_DATA, &m));
		CHECK(m.data.len == (unsigned int)max);
	}
	CHECK(bsc_sccp_tx_data_msg(us0.user, 7, data_msgb(max + 1, 1)) == -EMSGSIZE);
	CHECK(bsc_sccp_tx_conn_req_msg(us0.user, 8, &calling, &called, data_msgb(max + 1, 1)) == -EMSGSIZE);
	CHECK(bsc_sccp_tx_conn_resp(us0.user, 9, &called, (const uint8_t *)"x", max + 1) == -EMSGSIZE);
	CHECK(fw_idle(&fw));
	printf("  connection-oriented: %d octets accepted, %d rejected on all three operations\n", max, max + 1);

	/* The rejected msgbs were consumed, exactly as the libosmo-sigtran helpers do it. */
	CHECK(talloc_total_blocks(ctx) == blocks);
	printf("  rejected transmit requests free their msgb: talloc blocks %s\n",
	       talloc_total_blocks(ctx) == blocks ? "unchanged" : "LEAKED");
}

/***********************************************************************
 * T4: the up-call path and TX_FAILED
 ***********************************************************************/

static void test_t4_uplink(void)
{
	struct osmo_scu_prim p;
	struct msgb *msg;
	uint8_t data[6] = { 0x90, 1, 2, 3, 4, 5 };

	printf("T4: SCU_UP and TX_FAILED\n");

	/* N-DATA.ind reaches the user's prim_cb, with the data and the connection id. */
	memset(&p, 0, sizeof(p));
	osmo_prim_init(&p.oph, SCCP_SAP_USER, OSMO_SCU_PRIM_N_DATA, PRIM_OP_INDICATION, NULL);
	p.u.data.conn_id = 0x301;
	CHECK(aworker_ipc_enc_scu_up(ctx, &msg, aworker_sccp_user_ready(us0.user) ? 1 : 1, &p, data,
				     sizeof(data)) == 0);
	/* The user_ref must be the one osmo-bsc assigned; take it from the USER_BIND we answered. */
	msgb_free(msg);
	{
		/* Re-derive the live user_ref by provoking a TX and reading it back from the wire. */
		struct aworker_ipc_msg m;
		uint32_t user_ref;

		CHECK(bsc_sccp_tx_data_msg(us0.user, 0x300, data_msgb(1, 0)) == 0);
		pump();
		CHECK(fw_expect(&fw, AWORKER_IPC_MT_TX_DATA, &m));
		user_ref = m.user_ref;

		CHECK(aworker_ipc_enc_scu_up(ctx, &msg, user_ref, &p, data, sizeof(data)) == 0);
		fw_send(&fw, msg);
		pump();
		CHECK(us0.prims == 1);
		CHECK(us0.last_prim == OSMO_SCU_PRIM_N_DATA && us0.last_op == PRIM_OP_INDICATION);
		CHECK(us0.last_conn_id == 0x301);
		CHECK(us0.last_len == sizeof(data) && us0.last_data0 == 0x90);
		printf("  N-DATA.ind delivered to the user: conn_id %u, %u octets\n", us0.last_conn_id,
		       us0.last_len);

		/* N-DISCONNECT.ind with no user data. */
		memset(&p, 0, sizeof(p));
		osmo_prim_init(&p.oph, SCCP_SAP_USER, OSMO_SCU_PRIM_N_DISCONNECT, PRIM_OP_INDICATION, NULL);
		p.u.disconnect.conn_id = 0x301;
		p.u.disconnect.cause = 5;
		CHECK(aworker_ipc_enc_scu_up(ctx, &msg, user_ref, &p, NULL, 0) == 0);
		fw_send(&fw, msg);
		pump();
		CHECK(us0.prims == 2 && us0.last_prim == OSMO_SCU_PRIM_N_DISCONNECT && us0.last_len == 0);
		printf("  N-DISCONNECT.ind delivered, no user data\n");

		/* An unknown user_ref is dropped; it must not take the link down. */
		CHECK(aworker_ipc_enc_scu_up(ctx, &msg, user_ref + 0x1000, &p, NULL, 0) == 0);
		fw_send(&fw, msg);
		pump();
		CHECK(us0.prims == 2);
		CHECK(aworker_sccp_user_ready(us0.user));
		printf("  SCU_UP with an unknown user_ref is dropped, the link stays up\n");

		/* TX_FAILED, both dispositions. */
		{
			struct aworker_ipc_tx_failed f = {
				.ref_seq = 7,
				.ref_type = AWORKER_IPC_MT_TX_DATA,
				.disposition = AWORKER_IPC_TXF_NOT_EXECUTED,
				.code = AWORKER_IPC_TXF_CONN_UNKNOWN,
				.conn_id = 0x300,
			};
			CHECK(aworker_ipc_enc_tx_failed(ctx, &msg, user_ref, &f) == 0);
			fw_send(&fw, msg);
			pump();
			CHECK(us0.tx_failed == 1);
			CHECK(us0.last_f.disposition == AWORKER_IPC_TXF_NOT_EXECUTED);
			CHECK(us0.last_f.code == AWORKER_IPC_TXF_CONN_UNKNOWN);
			CHECK(us0.last_f.conn_id == 0x300);
			printf("  TX_FAILED NOT_EXECUTED reported to the A interface (conn_id %u)\n",
			       us0.last_f.conn_id);

			f.disposition = AWORKER_IPC_TXF_EXECUTED_ERROR;
			f.code = AWORKER_IPC_TXF_LIB_ERROR;
			f.lib_rc = -1;
			f.post_conn = AWORKER_IPC_POST_CONN_ABSENT;
			CHECK(aworker_ipc_enc_tx_failed(ctx, &msg, user_ref, &f) == 0);
			fw_send(&fw, msg);
			pump();
			CHECK(us0.tx_failed == 2);
			CHECK(us0.last_f.disposition == AWORKER_IPC_TXF_EXECUTED_ERROR);
			CHECK(us0.last_f.lib_rc == -1);
			CHECK(us0.last_f.post_conn == AWORKER_IPC_POST_CONN_ABSENT);
			printf("  TX_FAILED EXECUTED_ERROR reported with lib_rc %d (delivery unknown)\n",
			       us0.last_f.lib_rc);
		}
	}
}

/***********************************************************************
 * T5: the worker goes away, is replaced, misbehaves
 ***********************************************************************/

static void test_t5_worker_lost(void)
{
	struct aworker_ipc_cs7_entry e;
	struct osmo_scu_prim p = {};
	struct msgb *msg;
	uint32_t ref2;

	printf("T5: losing the worker\n");
	close(fw.fd);
	fw.fd = -1;
	pump();
	CHECK(us0.unavailable == 1 && !aworker_sccp_user_ready(us0.user) && !aworker_client_link());
	CHECK(bsc_sccp_tx_data_msg(us0.user, 1, data_msgb(4, 0)) == -ENOTCONN);
	CHECK(!aworker_client_cs7_info(0, &e));
	printf("  its data link ends: the user is unavailable and cannot transmit\n");
	OSMO_ASSERT(aworker_ipc_enc_worker_down(ctx, &msg, 0, AWORKER_IPC_DOWN_LOST, 1, sup.session) == 0);
	CHECK(aworker_ipc_link_send(sup.link, msg, NULL) == 0);
	pump();
	CHECK(us0.unavailable == 1);
	printf("  the WORKER_DOWN that follows changes nothing\n");

	sup_worker_up(0, 2);
	fw_hello(&fw);
	pump();
	ref2 = fw_bind_result(AWORKER_IPC_BIND_OK);
	CHECK(us0.available == 2 && ref2 != g_ref1);
	printf("  its replacement: bound again, with a new user_ref\n");
	osmo_prim_init(&p.oph, SCCP_SAP_USER, OSMO_SCU_PRIM_N_DISCONNECT, PRIM_OP_INDICATION, NULL);
	us0.prims = 0;
	CHECK(aworker_ipc_enc_scu_up(ctx, &msg, g_ref1, &p, NULL, 0) == 0);
	fw_send(&fw, msg);
	pump();
	CHECK(us0.prims == 0);
	printf("  a record with the old user_ref reaches nobody\n");

	/* A record the BSC may not receive: the link closes (fail closed). */
	CHECK(aworker_ipc_enc_user_bind(ctx, &msg, 1, 0, OSMO_SCCP_SSN_BSSAP, "bogus") == 0);
	fw_send(&fw, msg);
	pump();
	CHECK(us0.unavailable == 2 && !aworker_sccp_user_ready(us0.user));
	printf("  a USER_BIND from the worker closes the data link\n");

	sup_worker_up(5, 3);
	fw_hello(&fw);
	pump();
	CHECK(us0.available == 2 && !aworker_client_link());
	printf("  a worker that owns another cs7 instance is not used\n");

	sup_worker_up(0, 4);
	fw_hello(&fw);
	pump();
	fw_bind_result(AWORKER_IPC_BIND_FAILED);
	CHECK(us0.available == 2 && !aworker_sccp_user_ready(us0.user));
	CHECK(bsc_sccp_tx_data_msg(us0.user, 1, data_msgb(4, 0)) == -ENOTCONN);
	pump();
	CHECK(fw_idle(&fw));
	printf("  a refused bind leaves the user unusable and is not retried on that worker\n");
}

/* The worker stops reading: the transmit queue is bounded. */
static void test_t6_queue_full(void)
{
	unsigned int n;
	int rc = 0;

	printf("T6: the worker does not read\n");
	sup_worker_up(0, 5);
	fw_hello(&fw);
	pump();
	fw_bind_result(AWORKER_IPC_BIND_OK);
	CHECK(us0.available == 3 && us0.unavailable == 2);
	for (n = 0; n < 20000 && rc == 0; n++) {
		rc = bsc_sccp_tx_data_msg(us0.user, 1, data_msgb(200, 0));
		if (n % 16 == 0)
			osmo_select_main(1);
	}
	CHECK(rc == -ENOSPC && n > 1024 && n < 20000);
	CHECK(us0.unavailable == 3 && !aworker_sccp_user_ready(us0.user));
	pump();
	printf("  once the queue is full (-ENOSPC): the link closes, the user is unavailable once\n");
}

static void test_t7_supervisor_lost(void)
{
	printf("T7: losing the Supervisor\n");
	sup_worker_up(0, 6);
	fw_hello(&fw);
	pump();
	fw_bind_result(AWORKER_IPC_BIND_OK);
	CHECK(us0.available == 4);
	aworker_ipc_link_free(sup.link);
	sup.link = NULL;
	pump();
	CHECK(us0.unavailable == 4 && !aworker_client_link());
	printf("  the session ends: the worker is unavailable\n");
	sup_accept();
	sup_worker_up(0, 1);
	fw_hello(&fw);
	pump();
	fw_bind_result(AWORKER_IPC_BIND_OK);
	CHECK(us0.available == 5 && aworker_sccp_user_ready(us0.user));
	printf("  the client connects again: bound again\n");
}

static void test_t8_stop(void)
{
	printf("T8: a planned stop\n");
	aworker_client_stop();
	pump();
	CHECK(sup.closes == 1);
	CHECK(us0.unavailable == 4);
	/* A user that outlives the client must not be usable, and must not crash. */
	CHECK(!aworker_sccp_user_ready(us0.user));
	CHECK(bsc_sccp_tx_data_msg(us0.user, 1, data_msgb(4, 0)) == -ENOTCONN);
	printf("  SESSION_CLOSE sent; the user is inert\n");
	aworker_sccp_user_unbind(us0.user);
	CHECK(aworker_sccp_user_find(0, OSMO_SCCP_SSN_BSSAP) == NULL);
	talloc_free(us0.bsc_sccp);
	printf("  and can be unbound\n");
}

int main(int argc, char **argv)
{
	static struct vty_app_info vty_info = { .name = "aworker_users_test", .go_parent_cb = osmo_ss7_vty_go_parent };
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	char cfg[200], cmd[200];
	size_t blocks;
	FILE *f;

	ctx = talloc_named_const(NULL, 0, "aworker_users_test");
	tall_bsc_ctx = ctx;
	msgb_talloc_ctx_init(ctx, 0);
	osmo_init_logging2(ctx, &test_log_info);
	log_set_print_filename2(osmo_stderr_target, LOG_FILENAME_NONE);
	vty_info.tall_ctx = ctx;
	vty_init(&vty_info);
	logging_vty_add_cmds();
	OSMO_ASSERT(osmo_ss7_init() == 0);
	osmo_ss7_vty_init_asp(ctx);
	osmo_sccp_vty_init();
	aworker_vty_init(ctx);
	signal(SIGPIPE, SIG_IGN);

	OSMO_STRLCPY_ARRAY(g_dir, "/tmp/aworker_users.XXXXXX");
	OSMO_ASSERT(mkdtemp(g_dir));
	snprintf(cfg, sizeof(cfg), "%s/osmo-bsc.cfg", g_dir);
	snprintf(a.sun_path, sizeof(a.sun_path), "%s/s.sock", g_dir);
	f = fopen(cfg, "w");
	OSMO_ASSERT(f);
	fprintf(f, "cs7 instance 0\n point-code 0.23.3\n asp a 2905 0 m3ua\n  remote-ip 127.0.0.1\n"
		"a-worker\n cs7-instance 0\n supervisor-socket %s\n", a.sun_path);
	fclose(f);
	OSMO_ASSERT(aworker_cfg_read_bsc(cfg) == 0 && aworker_cfg_check_bsc() == 0);
	ss7 = osmo_ss7_instance_find(0);
	OSMO_ASSERT(ss7);
	g_lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	OSMO_ASSERT(g_lfd >= 0 && bind(g_lfd, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(g_lfd, 4) == 0);
	OSMO_ASSERT(aworker_client_start(ctx) == 0);

	test_t1_bind();
	blocks = talloc_total_blocks(ctx);
	test_t2_transmit();
	test_t3_limits();
	test_t4_uplink();
	CHECK(talloc_total_blocks(ctx) == blocks);
	test_t5_worker_lost();
	test_t6_queue_full();
	test_t7_supervisor_lost();
	CHECK(talloc_total_blocks(ctx) == blocks);
	printf("talloc blocks after all that: %s\n", talloc_total_blocks(ctx) == blocks ? "unchanged" : "CHANGED");
	test_t8_stop();

	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_dir);
	if (system(cmd)) {}
	printf("%s\n", failures ? "FAILED" : "PASSED");
	return failures ? 1 : 0;
}
