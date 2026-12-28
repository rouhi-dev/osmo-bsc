/* A detaching worker against a real SCCP peer (S2-6, plan 13.4 / SUP 10): what is sent, answered and removed */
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

/* THE PEER. This process is the MSC side: an M3UA ASP server over TCP on a free local port (the worker's asp is a
 * client, 'm3ua tcp'), with an SCCP endpoint (PC 0.23.1, SSN 254) encoded and decoded here by hand, so that it can
 * answer or withhold CC and RLC, answer late, send CR, UDT and SST, and record every message it receives with a
 * timestamp. The wire is observed here, independently of what the worker reports.
 * THE WORKER is the real bsc-aworker (argv[1]) in its worker role; this process is also its Supervisor (control link)
 * and its BSC (data link, SCCP user on SSN 254), as in aworker_wsplit.
 * For each case the output records separately: API acceptance (TX_FAILED or not), wire transmission (at the peer),
 * the peer's response, local removal (the worker's report), and the counters. Timings go to the measurement file
 * named by AWORKER_DETACH_MEASURE (if set), not to the output, which must not depend on them. */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/select.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/timer.h>
#include <osmocom/core/utils.h>
#include <osmocom/sigtran/sccp_helpers.h>
#include <osmocom/sigtran/sccp_sap.h>

#include <osmocom/bsc/aworker_ipc.h>
#include <osmocom/bsc/aworker_ipc_link.h>
#include <osmocom/bsc/aworker_pool.h>
#include <osmocom/bsc/aworker_snapshot.h>
#include "../aworker_test_fds.h"

#define NONCE	0x5a5a00002468aceeULL
#define PC_BSC	187	/* 0.23.3 */
#define PC_MSC	185	/* 0.23.1 */
#define SSN_BSSAP 254

static void *ctx;
static unsigned int failures;
static const char *g_bin;
static char g_dir[256];
static FILE *g_measure;

#define CHECK(exp) do { \
		if (!(exp)) { \
			printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #exp); \
			fflush(stdout); \
			failures++; \
		} \
	} while (0)

#define MEASURE(fmt, args...) do { if (g_measure) { fprintf(g_measure, fmt, ## args); fflush(g_measure); } } while (0)

static const struct log_info test_log_info = {};

static void now(struct timespec *t)
{
	clock_gettime(CLOCK_MONOTONIC, t);
}

static long ms_between(const struct timespec *a, const struct timespec *b)
{
	return (b->tv_sec - a->tv_sec) * 1000 + (b->tv_nsec - a->tv_nsec) / 1000000;
}

static unsigned int ms_since(const struct timespec *t0)
{
	struct timespec t;
	now(&t);
	return (unsigned int)ms_between(t0, &t);
}

#define WAIT_FOR(cond, ms) do { \
		struct timespec _t0; \
		now(&_t0); \
		while (!(cond) && ms_since(&_t0) < (ms)) { \
			osmo_select_main(1); \
			usleep(500); \
		} \
	} while (0)

static void pump_ms(unsigned int ms)
{
	struct timespec t0;
	now(&t0);
	while (ms_since(&t0) < ms) {
		osmo_select_main(1);
		usleep(500);
	}
}

/***********************************************************************
 * The peer: M3UA over TCP, SCCP by hand
 ***********************************************************************/

enum sccp_type {
	S_CR = 0x01, S_CC = 0x02, S_CREF = 0x03, S_RLSD = 0x04, S_RLC = 0x05, S_DT1 = 0x06, S_UDT = 0x09,
	S_UDTS = 0x0a, S_ERR = 0x0f, S_IT = 0x10,
};

static const char *sccp_name(uint8_t t)
{
	switch (t) {
	case S_CR: return "CR";
	case S_CC: return "CC";
	case S_CREF: return "CREF";
	case S_RLSD: return "RLSD";
	case S_RLC: return "RLC";
	case S_DT1: return "DT1";
	case S_UDT: return "UDT";
	case S_UDTS: return "UDTS";
	case S_ERR: return "ERR";
	case S_IT: return "IT";
	default: return "?";
	}
}

/* One SCCP message the peer received. */
struct rxm {
	struct timespec t;
	uint8_t type;
	uint32_t dst, src;		/* local references as on the wire (dst: ours, src: the worker's) */
	uint8_t cause;
	uint8_t scmg;			/* UDT/UDTS to SSN 1: the SCMG message type (1 SSA, 2 SSP, 3 SST); 0 otherwise */
};

#define MAX_RX 4096
#define MAX_DELAYED 512

static struct {
	int lfd;
	struct osmo_fd lofd, cofd;
	unsigned int port;
	uint8_t buf[65536];
	size_t len;
	bool asp_active;
	uint8_t ni;
	bool have_rc;
	uint32_t rc;
	struct rxm rx[MAX_RX];
	unsigned int n_rx;
	/* behaviour */
	bool auto_cc;			/* answer the worker's CR with CC */
	bool auto_rlc;			/* answer the worker's RLSD with RLC ... */
	unsigned int rlc_delay_ms;	/* ... this much later */
	uint32_t next_lr;
	struct {
		struct osmo_timer_list t;
		uint32_t dst, src;
		bool used;
	} delayed[MAX_DELAYED];
} P;

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static uint32_t lr_get(const uint8_t *p)
{
	return p[0] | p[1] << 8 | p[2] << 16;
}

static void lr_put(uint8_t *p, uint32_t v)
{
	p[0] = v; p[1] = v >> 8; p[2] = v >> 16;
}

/* Send an M3UA message: class, type, then IEs (tag, value, length) given as an array. */
struct ie {
	uint16_t tag;
	const void *val;
	uint16_t len;
};

static void m3ua_send(uint8_t cls, uint8_t type, const struct ie *ies, unsigned int n)
{
	uint8_t out[4096];
	size_t l = 8;
	unsigned int i;

	for (i = 0; i < n; i++) {
		out[l] = ies[i].tag >> 8; out[l + 1] = ies[i].tag;
		out[l + 2] = (ies[i].len + 4) >> 8; out[l + 3] = ies[i].len + 4;
		memcpy(out + l + 4, ies[i].val, ies[i].len);
		l += 4 + ies[i].len;
		while (l % 4)
			out[l++] = 0;
	}
	out[0] = 1; out[1] = 0; out[2] = cls; out[3] = type;
	put32(out + 4, l);
	if (P.cofd.fd >= 0 && send(P.cofd.fd, out, l, MSG_NOSIGNAL) != (ssize_t)l)
		fprintf(stderr, "peer: short send\n");
}

/* An SCCP message to the worker (OPC MSC, DPC BSC, SI SCCP). */
static void peer_tx_sccp(const uint8_t *sccp, size_t len)
{
	uint8_t pd[1024];
	struct ie ies[2];
	unsigned int n = 0;
	uint8_t rc[4];

	put32(pd, PC_MSC);
	put32(pd + 4, PC_BSC);
	pd[8] = 3;		/* SI: SCCP */
	pd[9] = P.ni;
	pd[10] = 0;		/* MP */
	pd[11] = 0;		/* SLS */
	memcpy(pd + 12, sccp, len);
	if (P.have_rc) {
		put32(rc, P.rc);
		ies[n++] = (struct ie){ 0x0006, rc, 4 };
	}
	ies[n++] = (struct ie){ 0x0210, pd, 12 + len };
	m3ua_send(1, 1, ies, n);
}

static size_t addr(uint8_t *p, uint16_t pc, uint8_t ssn)
{
	p[0] = 4;		/* length */
	p[1] = 0x43;		/* route on SSN, SSN present, PC present */
	p[2] = pc & 0xff;
	p[3] = (pc >> 8) & 0x3f;
	p[4] = ssn;
	return 5;
}

static void peer_tx_cc(uint32_t dst, uint32_t src)
{
	uint8_t m[9] = { S_CC };
	lr_put(m + 1, dst);
	lr_put(m + 4, src);
	m[7] = 0x02;		/* class 2 */
	m[8] = 0;		/* no optional part */
	peer_tx_sccp(m, sizeof(m));
}

static void peer_tx_rlc(uint32_t dst, uint32_t src)
{
	uint8_t m[7] = { S_RLC };
	lr_put(m + 1, dst);
	lr_put(m + 4, src);
	peer_tx_sccp(m, sizeof(m));
}

/* A CR from the MSC to the BSC's SSN 254, with a little user data. \returns our local reference. */
static uint32_t peer_tx_cr(void)
{
	uint8_t m[64];
	size_t l = 0;
	uint32_t lr = ++P.next_lr;

	m[l++] = S_CR;
	lr_put(m + l, lr);
	l += 3;
	m[l++] = 0x02;		/* class 2 */
	m[l++] = 2;		/* -> called party, at 7 */
	m[l++] = 6;		/* -> optional part, at 12 */
	l += addr(m + l, PC_BSC, SSN_BSSAP);
	m[l++] = 0x04;		/* calling party */
	l += addr(m + l, PC_MSC, SSN_BSSAP);
	m[l++] = 0x0f;		/* data */
	m[l++] = 3;
	m[l++] = 0x00; m[l++] = 0x01; m[l++] = 0x02;
	m[l++] = 0x00;		/* end of optional part */
	peer_tx_sccp(m, l);
	return lr;
}

/* A UDT to (pc, ssn) from (opc's MSC, calling ssn); data as given. */
static void peer_tx_udt(uint8_t called_ssn, uint8_t calling_ssn, const uint8_t *data, uint8_t dlen)
{
	uint8_t m[64];
	size_t l = 0;

	m[l++] = S_UDT;
	m[l++] = 0x00;		/* class 0 */
	m[l++] = 3;		/* -> called at 5 */
	m[l++] = 7;		/* -> calling at 10 */
	m[l++] = 11;		/* -> data at 15 */
	l += addr(m + l, PC_BSC, called_ssn);
	l += addr(m + l, PC_MSC, calling_ssn);
	m[l++] = dlen;
	memcpy(m + l, data, dlen);
	l += dlen;
	peer_tx_sccp(m, l);
}

static void peer_tx_sst(void)
{
	uint8_t d[5] = { 0x03, SSN_BSSAP, PC_BSC & 0xff, (PC_BSC >> 8) & 0x3f, 0x00 };
	peer_tx_udt(1, 1, d, sizeof(d));
}

static void delayed_cb(void *data)
{
	unsigned int i = (uintptr_t)data;
	P.delayed[i].used = false;
	peer_tx_rlc(P.delayed[i].dst, P.delayed[i].src);
}

/* Parse an SCCP address at p (length byte first): the SSN, 0 if none. */
static uint8_t addr_ssn(const uint8_t *p, size_t avail)
{
	uint8_t ai, off = 2;

	if (avail < 2 || p[0] < 1 || p[0] + 1u > avail)
		return 0;
	ai = p[1];
	if (ai & 0x01)
		off += 2;
	if (!(ai & 0x02) || off > p[0])
		return 0;
	return p[off];
}

static void peer_rx_sccp(const uint8_t *p, size_t len)
{
	static struct rxm overflow;
	struct rxm *r;

	if (!len)
		return;
	/* A full log only stops the recording, never the answers. */
	r = P.n_rx < MAX_RX ? &P.rx[P.n_rx++] : &overflow;
	memset(r, 0, sizeof(*r));
	now(&r->t);
	r->type = p[0];
	switch (p[0]) {
	case S_CR:
		r->src = lr_get(p + 1);
		if (P.auto_cc)
			peer_tx_cc(r->src, ++P.next_lr);
		break;
	case S_CC:
		r->dst = lr_get(p + 1);
		r->src = lr_get(p + 4);
		break;
	case S_CREF:
	case S_ERR:
		r->dst = lr_get(p + 1);
		r->cause = len > 4 ? p[4] : 0;
		break;
	case S_RLSD:
		r->dst = lr_get(p + 1);
		r->src = lr_get(p + 4);
		r->cause = len > 7 ? p[7] : 0;
		if (P.auto_rlc) {
			if (!P.rlc_delay_ms) {
				peer_tx_rlc(r->src, r->dst);
			} else {
				unsigned int i;
				for (i = 0; i < MAX_DELAYED && P.delayed[i].used; i++)
					;
				if (i < MAX_DELAYED) {
					P.delayed[i].used = true;
					P.delayed[i].dst = r->src;
					P.delayed[i].src = r->dst;
					osmo_timer_setup(&P.delayed[i].t, delayed_cb, (void *)(uintptr_t)i);
					osmo_timer_schedule(&P.delayed[i].t, P.rlc_delay_ms / 1000,
							    (P.rlc_delay_ms % 1000) * 1000);
				}
			}
		}
		break;
	case S_RLC:
	case S_DT1:
		r->dst = lr_get(p + 1);
		if (p[0] == S_RLC)
			r->src = lr_get(p + 4);
		break;
	case S_UDT:
	case S_UDTS:
		if (p[0] == S_UDTS)
			r->cause = p[1];
		if (len > 4 && 2u + p[2] < len && addr_ssn(p + 2 + p[2], len - 2 - p[2]) == 1) {
			size_t d = 4 + p[4];
			if (d + 1 < len)
				r->scmg = p[d + 1];
		}
		break;
	default:
		break;
	}
}

static void m3ua_rx(const uint8_t *m, size_t len)
{
	uint8_t cls = m[2], type = m[3];
	if (getenv("AWORKER_DETACH_DEBUG"))
		fprintf(stderr, "peer: M3UA class %u type %u len %zu\n", cls, type, len);
	const uint8_t *ie = m + 8, *pd = NULL, *rc = NULL, *tm = NULL;
	size_t pdlen = 0;

	while (ie + 4 <= m + len) {
		uint16_t tag = ie[0] << 8 | ie[1], l = ie[2] << 8 | ie[3];
		if (l < 4 || ie + l > m + len)
			break;
		if (tag == 0x0210) {
			pd = ie + 4;
			pdlen = l - 4;
		} else if (tag == 0x0006 && l == 8) {
			rc = ie + 4;
		} else if (tag == 0x000b && l == 8) {
			tm = ie + 4;
		}
		ie += (l + 3) & ~3u;
	}
	if (cls == 9 && type == 1) {		/* RKM REG_REQ (dynamic routing key) -> REG_RSP, routing context 1 */
		const uint8_t *rk = m + 8, *lrk = NULL;
		while (rk + 4 <= m + len) {
			uint16_t tag = rk[0] << 8 | rk[1], l = rk[2] << 8 | rk[3];
			if (l < 4 || rk + l > m + len)
				break;
			if (tag == 0x0207) {	/* Routing Key: find its Local-RK-Identifier */
				const uint8_t *in = rk + 4;
				while (in + 4 <= rk + l) {
					uint16_t t2 = in[0] << 8 | in[1], l2 = in[2] << 8 | in[3];
					if (l2 < 4)
						break;
					if (t2 == 0x020a && l2 == 8)
						lrk = in + 4;
					in += (l2 + 3) & ~3u;
				}
			}
			rk += (l + 3) & ~3u;
		}
		if (lrk) {
			uint8_t res[24];
			struct ie ie = { 0x0208, res, sizeof(res) };
			/* Registration Result: Local-RK-Identifier, Registration Status 0 (success), Routing Context 1 */
			res[0] = 0x02; res[1] = 0x0a; res[2] = 0; res[3] = 8; memcpy(res + 4, lrk, 4);
			res[8] = 0x02; res[9] = 0x12; res[10] = 0; res[11] = 8; put32(res + 12, 0);
			res[16] = 0x00; res[17] = 0x06; res[18] = 0; res[19] = 8; put32(res + 20, 1);
			m3ua_send(9, 2, &ie, 1);
			{
				/* NOTIFY AS-INACTIVE for that routing context: the ASP then sends ASPAC */
				uint8_t st[4] = { 0, 1, 0, 2 }, rcb[4];
				struct ie ies[2] = { { 0x000d, st, 4 }, { 0x0006, rcb, 4 } };
				put32(rcb, 1);
				m3ua_send(0, 1, ies, 2);
			}
		}
	} else if (cls == 3 && type == 1) {	/* ASPUP -> ASPUP_ACK */
		m3ua_send(3, 4, NULL, 0);
	} else if (cls == 3 && type == 3) {	/* BEAT -> BEAT_ACK */
		m3ua_send(3, 6, NULL, 0);
	} else if (cls == 4 && type == 1) {	/* ASPAC -> ASPAC_ACK, NTFY(AS-ACTIVE) */
		struct ie ies[2];
		unsigned int n = 0;
		uint8_t st[4] = { 0, 1, 0, 3 };	/* AS state change, AS-ACTIVE */
		if (tm)
			ies[n++] = (struct ie){ 0x000b, tm, 4 };
		if (rc) {
			P.have_rc = true;
			P.rc = get32(rc);
			ies[n++] = (struct ie){ 0x0006, rc, 4 };
		}
		m3ua_send(4, 3, ies, n);
		n = 0;
		ies[n++] = (struct ie){ 0x000d, st, 4 };
		if (rc)
			ies[n++] = (struct ie){ 0x0006, rc, 4 };
		m3ua_send(0, 1, ies, n);
		P.asp_active = true;
	} else if (cls == 1 && type == 1 && pd && pdlen > 12) {	/* DATA */
		P.ni = pd[9];
		if (pd[8] == 3)
			peer_rx_sccp(pd + 12, pdlen - 12);
	}
}

static int peer_conn_cb(struct osmo_fd *ofd, unsigned int what)
{
	ssize_t r = recv(ofd->fd, P.buf + P.len, sizeof(P.buf) - P.len, 0);

	if (r <= 0) {
		if (getenv("AWORKER_DETACH_DEBUG"))
			fprintf(stderr, "peer: recv %zd (%s), closing\n", r, r < 0 ? strerror(errno) : "EOF");
		osmo_fd_unregister(ofd);
		close(ofd->fd);
		ofd->fd = -1;
		P.asp_active = false;
		return 0;
	}
	P.len += r;
	while (P.len >= 8) {
		uint32_t l = get32(P.buf + 4);
		if (l < 8 || l > sizeof(P.buf)) {
			P.len = 0;
			break;
		}
		if (P.len < l)
			break;
		m3ua_rx(P.buf, l);
		memmove(P.buf, P.buf + l, P.len - l);
		P.len -= l;
	}
	return 0;
}

static int peer_listen_cb(struct osmo_fd *ofd, unsigned int what)
{
	int fd = accept4(ofd->fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);

	if (fd < 0)
		return 0;
	if (P.cofd.fd >= 0) {	/* one association at a time */
		close(fd);
		return 0;
	}
	P.len = 0;
	{
		/* Answer without Nagle's algorithm: otherwise a burst of RLCs waits for the worker's delayed ACK
		 * (about 40 ms), which is an artefact of this test's M3UA-over-TCP, not of the worker. */
		int one = 1;
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	}
	osmo_fd_setup(&P.cofd, fd, OSMO_FD_READ, peer_conn_cb, NULL, 0);
	osmo_fd_register(&P.cofd);
	return 0;
}

static void peer_start(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t l = sizeof(a);
	int one = 1;

	P.cofd.fd = -1;
	P.lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	OSMO_ASSERT(P.lfd >= 0);
	setsockopt(P.lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	OSMO_ASSERT(bind(P.lfd, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(P.lfd, 4) == 0);
	OSMO_ASSERT(getsockname(P.lfd, (struct sockaddr *)&a, &l) == 0);
	P.port = ntohs(a.sin_port);
	osmo_fd_setup(&P.lofd, P.lfd, OSMO_FD_READ, peer_listen_cb, NULL, 0);
	OSMO_ASSERT(osmo_fd_register(&P.lofd) == 0);
	P.next_lr = 0x100;
}

/* Drop the association (transport down). */
static void peer_drop(void)
{
	if (P.cofd.fd >= 0) {
		osmo_fd_unregister(&P.cofd);
		close(P.cofd.fd);
		P.cofd.fd = -1;
	}
	P.asp_active = false;
}

static unsigned int peer_count(uint8_t type, unsigned int from)
{
	unsigned int i, n = 0;
	for (i = from; i < P.n_rx; i++)
		n += P.rx[i].type == type;
	return n;
}

static unsigned int peer_count_scmg(uint8_t scmg, unsigned int from)
{
	unsigned int i, n = 0;
	for (i = from; i < P.n_rx; i++)
		n += (P.rx[i].type == S_UDT || P.rx[i].type == S_UDTS) && P.rx[i].scmg == scmg;
	return n;
}

/* The sequence of message types received since from, e.g. "RLSD RLSD UDTS". */
static const char *peer_seq(unsigned int from)
{
	static char s[1024];
	unsigned int i;
	size_t n = 0;

	s[0] = '\0';
	for (i = from; i < P.n_rx && n < sizeof(s) - 16; i++) {
		if (P.rx[i].scmg)
			n += snprintf(s + n, sizeof(s) - n, "%s%s(SCMG %u)", n ? " " : "", sccp_name(P.rx[i].type),
				      P.rx[i].scmg);
		else
			n += snprintf(s + n, sizeof(s) - n, "%s%s", n ? " " : "", sccp_name(P.rx[i].type));
	}
	return n ? s : "(nothing)";
}

/***********************************************************************
 * The worker, its Supervisor end and its BSC end
 ***********************************************************************/

struct end {
	struct aworker_ipc_link *link;
	unsigned int ready, closed, rx;
	struct aworker_ipc_link_close_info ci;
	struct aworker_ipc_msg last;
	unsigned int n_state;
	struct aworker_ipc_msg state;
	/* BSC end: what reached the BSC */
	unsigned int n_bind_ok, n_txf, n_conn_cnf, n_conn_ind, n_disc_ind, n_unitdata;
	uint32_t last_conn_ind;
};

static void e_ready(struct aworker_ipc_link *link, const struct aworker_ipc_hello *peer)
{
	((struct end *)aworker_ipc_link_get_priv(link))->ready++;
}

static void e_rx(struct aworker_ipc_link *link, const struct aworker_ipc_msg *m)
{
	struct end *e = aworker_ipc_link_get_priv(link);

	e->rx++;
	e->last = *m;
	switch (m->type) {
	case AWORKER_IPC_MT_STATE:
		e->n_state++;
		e->state = *m;
		break;
	case AWORKER_IPC_MT_USER_BIND_RESULT:
		e->n_bind_ok += m->u.bind_result == AWORKER_IPC_BIND_OK;
		break;
	case AWORKER_IPC_MT_TX_FAILED:
		e->n_txf++;
		break;
	case AWORKER_IPC_MT_SCU_UP:
		switch (OSMO_PRIM_HDR(&m->u.scu_up.oph)) {
		case OSMO_PRIM(OSMO_SCU_PRIM_N_CONNECT, PRIM_OP_CONFIRM):
			e->n_conn_cnf++;
			break;
		case OSMO_PRIM(OSMO_SCU_PRIM_N_CONNECT, PRIM_OP_INDICATION):
			e->n_conn_ind++;
			e->last_conn_ind = m->u.scu_up.u.connect.conn_id;
			break;
		case OSMO_PRIM(OSMO_SCU_PRIM_N_DISCONNECT, PRIM_OP_INDICATION):
			e->n_disc_ind++;
			break;
		case OSMO_PRIM(OSMO_SCU_PRIM_N_UNITDATA, PRIM_OP_INDICATION):
			e->n_unitdata++;
			break;
		default:
			break;
		}
		break;
	default:
		break;
	}
}

static void e_closed(struct aworker_ipc_link *link, const struct aworker_ipc_link_close_info *info)
{
	struct end *e = aworker_ipc_link_get_priv(link);
	e->closed++;
	e->ci = *info;
}

static const struct aworker_ipc_link_ops e_ops = { .ready_cb = e_ready, .rx_cb = e_rx, .closed_cb = e_closed };

struct worker {
	pid_t pid;
	struct end sup;
	struct end bsc;
	struct aworker_snapshot *snap;
	char log[300];
	uint32_t session;
	int window_ms;
};

static void end_alloc(struct end *e, int fd, unsigned int classes, uint32_t session)
{
	struct aworker_ipc_link_cfg cfg = {
		.role = AWORKER_IPC_ROLE_MAIN, .worker_idx = 0, .pid = (uint32_t)getpid(), .ident = "test",
		.log_cat = DLGLOBAL, .classes = classes,
		.id = { .boot_nonce = NONCE, .incarnation = 1, .session_id = session },
	};
	memset(e, 0, sizeof(*e));
	OSMO_ASSERT(aworker_ipc_link_alloc(&e->link, ctx, fd, &cfg, &e_ops, e) == 0);
}

static void end_free(struct end *e)
{
	if (e->link)
		aworker_ipc_link_free(e->link);
	e->link = NULL;
}

/* Start a worker whose asp connects to the peer, with the window (-1: none) and extra cs7 lines. */
static void worker_start(struct worker *w, int window_ms, const char *cs7_extra)
{
	char text[2048], win[64] = "";
	int sv[2], logfd;

	if (window_ms >= 0)
		snprintf(win, sizeof(win), " detach-release-timeout-ms %d\n", window_ms);
	snprintf(text, sizeof(text),
		 "log stderr\n"
		 " logging filter all 1\n"
		 " logging color 0\n"
		 " logging print category 1\n"
		 " logging print file 0\n"
		 " logging level set-all notice\n"
		 " logging level aworker info\n"
		 "%s"
		 "cs7 instance 0\n"
		 " point-code 0.23.3\n"
		 "%s"
		 " asp asp-w0 %u 0 m3ua tcp\n"
		 "  remote-ip 127.0.0.1\n"
		 "  local-ip 127.0.0.1\n"
		 "  role asp\n"
		 "  transport-role client\n"
		 "a-worker-pool\n"
		 " workers 1\n"
		 " worker 0 cs7-instance 0\n"
		 "%s", getenv("AWORKER_DETACH_DEBUG") ? " logging level lm3ua debug\n logging level lss7 debug\n"
		 " logging level lsccp debug\n" : "", cs7_extra ? cs7_extra : "", P.port, win);
	memset(w, 0, sizeof(*w));
	w->window_ms = window_ms;
	OSMO_ASSERT(aworker_snapshot_create(ctx, 0, text, strlen(text), &w->snap) == 0);
	OSMO_ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);
	snprintf(w->log, sizeof(w->log), "%s/worker.%d.log", g_dir, window_ms);
	w->pid = fork();
	OSMO_ASSERT(w->pid >= 0);
	if (w->pid == 0) {
		prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0);
		logfd = open(w->log, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (logfd < 0 || dup2(logfd, 2) < 0 || dup2(sv[1], 10) < 0 || dup2(w->snap->fd, 11) < 0)
			_exit(99);
		test_close_fds_from(12);
		for (int fd = 3; fd < 10; fd++)
			close(fd);
		execl(g_bin, g_bin, "--aworker-fd", "10", "--aworker-index", "0", "--aworker-snapshot-fd", "11",
		      "--aworker-incarnation", "1", (char *)NULL);
		_exit(98);
	}
	close(sv[1]);
	end_alloc(&w->sup, sv[0], AWORKER_IPC_CLASS_CONTROL, 0);
	WAIT_FOR(w->sup.last.type == AWORKER_IPC_MT_CS7_INFO || w->sup.closed, 10000);
	CHECK(w->sup.last.type == AWORKER_IPC_MT_CS7_INFO);
	WAIT_FOR(P.asp_active, 10000);
	CHECK(P.asp_active);
	pump_ms(300);		/* the ASP's own state settles */
}

static void worker_stop(struct worker *w)
{
	struct msgb *msg;
	int status;

	end_free(&w->bsc);
	OSMO_ASSERT(aworker_ipc_enc_goodbye(ctx, &msg, AWORKER_IPC_GOODBYE_SHUTDOWN) == 0);
	aworker_ipc_link_send(w->sup.link, msg, NULL);
	WAIT_FOR(waitpid(w->pid, &status, WNOHANG) == w->pid, 10000);
	end_free(&w->sup);
	aworker_snapshot_close(w->snap);
	peer_drop();
	pump_ms(100);
}

/* ATTACH a new session; the BSC end's data link up and an SCCP user bound on SSN 254 (user_ref 1). */
static bool attach(struct worker *w)
{
	struct msgb *msg;
	unsigned int n = w->sup.n_state;
	int sp[2];

	w->session++;
	OSMO_ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sp) == 0);
	OSMO_ASSERT(aworker_ipc_enc_attach(ctx, &msg, w->session, 1) == 0);
	CHECK(aworker_ipc_link_send_fd(w->sup.link, msg, sp[1], NULL) == 0);
	WAIT_FOR(w->sup.n_state > n, 5000);
	if (w->sup.state.u.state.cause != AWORKER_IPC_SC_ATTACH_OK) {
		close(sp[0]);
		return false;
	}
	end_alloc(&w->bsc, sp[0], AWORKER_IPC_CLASS_DATA, w->session);
	WAIT_FOR(w->bsc.ready, 5000);
	OSMO_ASSERT(aworker_ipc_enc_user_bind(ctx, &msg, 1, 0, SSN_BSSAP, "msc-0") == 0);
	CHECK(aworker_ipc_link_send(w->bsc.link, msg, NULL) == 0);
	WAIT_FOR(w->bsc.n_bind_ok, 5000);
	return w->bsc.n_bind_ok == 1;
}

/* The BSC opens a connection (TX_CONN_REQ, conn_id). */
static void bsc_cr(struct worker *w, uint32_t conn_id)
{
	struct osmo_sccp_addr calling, called;
	struct msgb *data = msgb_alloc(64, "cr"), *msg;

	osmo_sccp_make_addr_pc_ssn(&calling, PC_BSC, SSN_BSSAP);
	osmo_sccp_make_addr_pc_ssn(&called, PC_MSC, SSN_BSSAP);
	memcpy(msgb_put(data, 3), "\x00\x01\x02", 3);
	OSMO_ASSERT(aworker_ipc_enc_tx_conn_req(ctx, &msg, 1, conn_id, &calling, &called, data) == 0);
	CHECK(aworker_ipc_link_send(w->bsc.link, msg, NULL) == 0);
}

/* The BSC accepts the MSC's connection (TX_CONN_RESP). */
static void bsc_conn_resp(struct worker *w, uint32_t conn_id)
{
	struct osmo_sccp_addr resp;
	struct msgb *msg;

	osmo_sccp_make_addr_pc_ssn(&resp, PC_BSC, SSN_BSSAP);
	OSMO_ASSERT(aworker_ipc_enc_tx_conn_resp(ctx, &msg, 1, conn_id, &resp, NULL, 0) == 0);
	CHECK(aworker_ipc_link_send(w->bsc.link, msg, NULL) == 0);
}

static void bsc_disconn(struct worker *w, uint32_t conn_id)
{
	struct msgb *msg;

	OSMO_ASSERT(aworker_ipc_enc_tx_disconn(ctx, &msg, 1, conn_id, NULL, 0) == 0);
	CHECK(aworker_ipc_link_send(w->bsc.link, msg, NULL) == 0);
}

/* DETACH the current session; wait for the report. \returns ms until it came, -1 if it did not. */
static long detach(struct worker *w, unsigned int max_ms)
{
	struct timespec t0;
	struct msgb *msg;
	unsigned int n = w->sup.n_state;

	now(&t0);
	OSMO_ASSERT(aworker_ipc_enc_detach(ctx, &msg, w->session) == 0);
	CHECK(aworker_ipc_link_send(w->sup.link, msg, NULL) == 0);
	WAIT_FOR(w->sup.n_state > n, max_ms);
	end_free(&w->bsc);
	if (w->sup.n_state == n)
		return -1;
	return ms_since(&t0);
}

static void print_report(const char *what, const struct worker *w)
{
	const struct aworker_ipc_detach_report *r = &w->sup.state.u.state.report;
	printf("  %s: report: confirmed %u, unconfirmed %u, not issued %u, transport down %u, pending CC %u,"
	       " incoming refused %u, new refused %u, connectionless dropped %u, users unbound %u, window %u ms\n", what,
	       r->confirmed, r->unconfirmed, r->not_issued, r->not_issued_transport_down, r->pending_conn_conf,
	       r->refused_incoming, r->refused_new, r->dropped_connectionless, r->users_unbound, r->window_ms);
}

/***********************************************************************
 * The cases (plan 13.4)
 ***********************************************************************/

static uint32_t g_conn_id = 1000;

/* The worker's local reference of the i-th CR the peer received since from (for answering it later). */
static uint32_t peer_cr_src(unsigned int from, unsigned int i)
{
	unsigned int k, n = 0;
	for (k = from; k < P.n_rx; k++) {
		if (P.rx[k].type == S_CR && n++ == i)
			return P.rx[k].src;
	}
	return 0;
}

/* Open n connections from the BSC, the peer answering CC: all ACTIVE. */
static unsigned int open_active(struct worker *w, unsigned int n)
{
	unsigned int i, cnf0 = w->bsc.n_conn_cnf;

	P.auto_cc = true;
	for (i = 0; i < n; i++)
		bsc_cr(w, ++g_conn_id);
	WAIT_FOR(w->bsc.n_conn_cnf - cnf0 == n, 5000);
	return w->bsc.n_conn_cnf - cnf0;
}

/* Every RLSD the peer got since from came before any UDTS or CREF (unbind-caused messages come only after). */
static bool rlsd_first(unsigned int from)
{
	unsigned int i;
	bool other = false;
	for (i = from; i < P.n_rx; i++) {
		if (P.rx[i].type == S_UDTS || P.rx[i].type == S_CREF)
			other = true;
		else if (P.rx[i].type == S_RLSD && other)
			return false;
	}
	return true;
}

/* Reattach after a case: a new session binds and a new connection works; nothing of the old session remains. */
static void ra(struct worker *w, const char *after)
{
	unsigned int from;

	P.auto_cc = true;
	P.auto_rlc = true;
	P.rlc_delay_ms = 0;
	CHECK(attach(w));
	from = P.n_rx;
	CHECK(open_active(w, 1) == 1);
	printf("  RA after %s: USER_BIND %s, a new connection %s\n", after, w->bsc.n_bind_ok == 1 ? "ok" : "FAILED",
	       peer_count(S_CR, from) == 1 && w->bsc.n_conn_cnf == 1 ? "confirmed" : "NOT confirmed");
	/* close it again by DETACH (peer answers): the next case starts clean. With window 0 the RLC cannot be
	 * awaited, so the release is only requested. */
	detach(w, 3000);
	CHECK(w->sup.state.u.state.report.confirmed + w->sup.state.u.state.report.unconfirmed == 1);
	CHECK(w->window_ms == 0 || w->sup.state.u.state.report.confirmed == 1);
}

/* The worker's resident memory in KiB, 0 if it cannot be read. */
static long worker_rss_kb(const struct worker *w)
{
	char path[64];
	long size, rss = 0;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%ld/statm", (long)w->pid);
	f = fopen(path, "r");
	if (f) {
		if (fscanf(f, "%ld %ld", &size, &rss) != 2)
			rss = 0;
		fclose(f);
	}
	return rss * (sysconf(_SC_PAGESIZE) / 1024);
}

/* The worker's own latency lines ("released, gone N ms after the request") into the measurement file. */
static void measure_worker_latencies(const struct worker *w, const char *label)
{
	char line[512];
	FILE *f = fopen(w->log, "r");
	unsigned int ms;

	while (f && fgets(line, sizeof(line), f)) {
		char *p = strstr(line, "released, gone ");
		if (p && sscanf(p + 15, "%u", &ms) == 1)
			MEASURE("%s worker_removal_ms %u\n", label, ms);
	}
	if (f)
		fclose(f);
	/* consume: start the next case's lines afresh */
	if (f)
		truncate(w->log, 0);
}

static void case_a1(struct worker *w, unsigned int n, const char *label, bool print)
{
	struct timespec t0;
	unsigned int from, i;
	long ms;

	CHECK(attach(w));
	if (!print)
		P.n_rx = 0;	/* measurement series: a fresh log per detach */
	CHECK(open_active(w, n) == n);
	P.auto_rlc = true;
	from = P.n_rx;
	now(&t0);
	ms = detach(w, 5000);
	for (i = from; i < P.n_rx; i++) {
		if (P.rx[i].type == S_RLSD)
			MEASURE("%s detach_to_rlsd_at_peer_ms %ld\n", label, ms_between(&t0, &P.rx[i].t));
	}
	MEASURE("%s report_after_ms %ld window %u rlc_delay %u\n", label, ms, w->sup.state.u.state.report.window_ms,
		P.rlc_delay_ms);
	measure_worker_latencies(w, label);
	if (print) {
		printf("  peer saw: %s\n", peer_seq(from));
		print_report(label, w);
		printf("  the report came %s\n", ms >= 0 && ms < w->window_ms / 2
		       ? "with the last confirmation, before the window's end" : "LATE");
		CHECK(ms >= 0 && ms < w->window_ms / 2);
	}
	CHECK(peer_count(S_RLSD, from) == n && rlsd_first(from));
	CHECK(w->sup.state.u.state.report.confirmed == n && w->sup.state.u.state.report.unconfirmed == 0);
	CHECK(w->bsc.n_txf == 0);
}

static void cases_window(void)
{
	struct worker w;
	unsigned int from, i, cr_from;
	uint32_t lr;
	long ms;

	printf("Worker with a 500 ms window\n");
	worker_start(&w, 500, NULL);

	printf("A1: 5 ACTIVE connections, the peer answers every RLSD with RLC\n");
	case_a1(&w, 5, "A1", true);
	printf("  each release requested and on the wire once, before anything the unbind causes; all confirmed\n");
	ra(&w, "A1");

	printf("A2: 3 ACTIVE connections, the peer withholds RLC\n");
	CHECK(attach(&w));
	CHECK(open_active(&w, 3) == 3);
	P.auto_rlc = false;
	from = P.n_rx;
	ms = detach(&w, 5000);
	printf("  peer saw: %s\n", peer_seq(from));
	print_report("A2", &w);
	CHECK(peer_count(S_RLSD, from) == 3 && w.sup.state.u.state.report.unconfirmed == 3);
	CHECK(ms >= 490);
	pump_ms(1500);
	printf("  after the unbind (1.5 s, T(rel) 10 s not reached): %s more RLSD\n",
	       peer_count(S_RLSD, from) == 3 ? "no" : "SOME");
	CHECK(peer_count(S_RLSD, from) == 3);
	ra(&w, "A2");

	printf("A3: 2 ACTIVE connections, the peer answers 800 ms late (window 500 ms)\n");
	CHECK(attach(&w));
	CHECK(open_active(&w, 2) == 2);
	P.auto_rlc = true;
	P.rlc_delay_ms = 800;
	from = P.n_rx;
	detach(&w, 5000);
	print_report("A3", &w);
	CHECK(w.sup.state.u.state.report.unconfirmed == 2);
	i = P.n_rx;
	pump_ms(800);
	printf("  the late RLCs reach unknown references: the worker answers %s\n", peer_seq(i));
	CHECK(P.n_rx == i);
	P.rlc_delay_ms = 0;
	ra(&w, "A3");

	printf("A4: the MSC's connection, accepted by the BSC (CC), is released like the BSC's own\n");
	CHECK(attach(&w));
	i = w.bsc.n_conn_ind;
	from = P.n_rx;
	peer_tx_cr();
	WAIT_FOR(w.bsc.n_conn_ind > i, 3000);
	bsc_conn_resp(&w, w.bsc.last_conn_ind);
	WAIT_FOR(peer_count(S_CC, from) == 1, 3000);
	P.auto_rlc = true;
	from = P.n_rx;
	detach(&w, 5000);
	printf("  peer saw: %s\n", peer_seq(from));
	print_report("A4", &w);
	CHECK(peer_count(S_RLSD, from) == 1 && w.sup.state.u.state.report.confirmed == 1
	      && w.sup.state.u.state.report.refused_incoming == 0);
	CHECK(w.bsc.n_txf == 0);
	ra(&w, "A4");

	printf("P1: the BSC's CR not yet confirmed (the peer withholds CC)\n");
	CHECK(attach(&w));
	P.auto_cc = false;
	cr_from = P.n_rx;
	bsc_cr(&w, ++g_conn_id);
	WAIT_FOR(peer_count(S_CR, cr_from) == 1, 3000);
	from = P.n_rx;
	detach(&w, 5000);
	printf("  peer saw at the detach: %s\n", peer_seq(from));
	print_report("P1", &w);
	CHECK(peer_count(S_RLSD, from) == 0 && w.sup.state.u.state.report.pending_conn_conf == 1);
	lr = peer_cr_src(cr_from, 0);
	from = P.n_rx;
	peer_tx_cc(lr, ++P.next_lr);
	pump_ms(500);
	printf("  a CC after the unbind: the worker answers %s\n", peer_seq(from));
	ra(&w, "P1");

	printf("P3: as P1, but the CC comes within the window\n");
	CHECK(attach(&w));
	P.auto_cc = false;
	P.auto_rlc = true;
	cr_from = P.n_rx;
	bsc_cr(&w, ++g_conn_id);
	WAIT_FOR(peer_count(S_CR, cr_from) == 1, 3000);
	from = P.n_rx;
	{
		struct msgb *msg;
		unsigned int n = w.sup.n_state;
		struct timespec t0;

		now(&t0);
		OSMO_ASSERT(aworker_ipc_enc_detach(ctx, &msg, w.session) == 0);
		CHECK(aworker_ipc_link_send(w.sup.link, msg, NULL) == 0);
		pump_ms(100);
		CHECK(w.sup.n_state == n);	/* still waiting for the CC */
		peer_tx_cc(peer_cr_src(cr_from, 0), ++P.next_lr);
		WAIT_FOR(w.sup.n_state > n, 3000);
		ms = ms_since(&t0);
		end_free(&w.bsc);
	}
	printf("  peer saw after its CC: %s\n", peer_seq(from));
	print_report("P3", &w);
	printf("  the report came %s\n", ms >= 100 && ms < 400 ? "once that release was over, before the window's end"
	       : "AT THE WRONG TIME");
	CHECK(peer_count(S_RLSD, from) == 1 && peer_count(S_ERR, from) == 0 && ms >= 100 && ms < 400);
	ra(&w, "P3");

	printf("P2: the MSC's CR delivered to the BSC, not answered\n");
	CHECK(attach(&w));
	i = w.bsc.n_conn_ind;
	peer_tx_cr();
	WAIT_FOR(w.bsc.n_conn_ind > i, 3000);
	CHECK(w.bsc.n_conn_ind == i + 1);
	from = P.n_rx;
	detach(&w, 5000);
	printf("  peer saw: %s\n", peer_seq(from));
	print_report("P2", &w);
	CHECK(peer_count(S_CREF, from) == 1 && w.sup.state.u.state.report.refused_incoming == 1);
	ra(&w, "P2");

	printf("W1: CR not confirmed and already released by the BSC (WAIT_CONN_CONF)\n");
	CHECK(attach(&w));
	P.auto_cc = false;
	cr_from = P.n_rx;
	bsc_cr(&w, ++g_conn_id);
	WAIT_FOR(peer_count(S_CR, cr_from) == 1, 3000);
	bsc_disconn(&w, g_conn_id);
	pump_ms(100);
	from = P.n_rx;
	detach(&w, 5000);
	printf("  peer saw at the detach: %s\n", peer_seq(from));
	print_report("W1", &w);
	CHECK(peer_count(S_RLSD, from) == 0 && w.sup.state.u.state.report.pending_conn_conf == 1);
	CHECK(w.bsc.n_txf == 0);
	ra(&w, "W1");

	printf("D1: a release already in progress (the BSC's RLSD, RLC withheld): no second RLSD\n");
	CHECK(attach(&w));
	CHECK(open_active(&w, 1) == 1);
	P.auto_rlc = false;
	from = P.n_rx;
	bsc_disconn(&w, g_conn_id);
	WAIT_FOR(peer_count(S_RLSD, from) == 1, 3000);
	detach(&w, 5000);
	printf("  peer saw: %s\n", peer_seq(from));
	print_report("D1 (no answer)", &w);
	CHECK(peer_count(S_RLSD, from) == 1 && w.sup.state.u.state.report.unconfirmed == 1);
	ra(&w, "D1");
	CHECK(attach(&w));
	CHECK(open_active(&w, 1) == 1);
	P.auto_rlc = true;
	P.rlc_delay_ms = 200;		/* answered within the window */
	from = P.n_rx;
	bsc_disconn(&w, g_conn_id);
	WAIT_FOR(peer_count(S_RLSD, from) == 1, 3000);
	detach(&w, 5000);
	printf("  peer saw: %s\n", peer_seq(from));
	print_report("D1 (answered in the window)", &w);
	CHECK(peer_count(S_RLSD, from) == 1 && w.sup.state.u.state.report.confirmed == 1);
	P.rlc_delay_ms = 0;
	ra(&w, "D1");

	printf("U2: during the window (held by a connection whose RLC is withheld): the MSC's CR, SST and UDT\n");
	CHECK(attach(&w));
	CHECK(open_active(&w, 1) == 1);
	P.auto_rlc = false;
	{
		struct msgb *msg;
		uint8_t d[3] = { 0x00, 0x01, 0x02 };
		unsigned int n = w.sup.n_state;
		struct timespec t0;
		OSMO_ASSERT(aworker_ipc_enc_detach(ctx, &msg, w.session) == 0);
		now(&t0);
		CHECK(aworker_ipc_link_send(w.sup.link, msg, NULL) == 0);
		pump_ms(100);
		from = P.n_rx;
		peer_tx_cr();
		peer_tx_sst();
		peer_tx_udt(SSN_BSSAP, SSN_BSSAP, d, sizeof(d));
		pump_ms(150);
		printf("  answered during the window: %s\n", peer_seq(from));
		CHECK(peer_count(S_CREF, from) == 1 && peer_count_scmg(1, from) == 1 && peer_count(S_UDTS, from) == 0);
		WAIT_FOR(w.sup.n_state > n, 3000);
		MEASURE("U2 ssa_window_ms %u (the SST was answered SSA while the window ran)\n", ms_since(&t0));
		end_free(&w.bsc);
		print_report("U2", &w);
		CHECK(w.sup.state.u.state.report.refused_new == 1 && w.sup.state.u.state.report.dropped_connectionless == 1);
		CHECK(ms_since(&t0) >= 490);
	}

	printf("U1: after the unbind: UDT, CR and SST to SSN 254; no SSP at the unbind\n");
	{
		uint8_t d[3] = { 0x00, 0x01, 0x02 };
		from = P.n_rx;
		peer_tx_udt(SSN_BSSAP, SSN_BSSAP, d, sizeof(d));
		pump_ms(150);
		peer_tx_cr();
		pump_ms(150);
		peer_tx_sst();
		pump_ms(300);
		printf("  answered: %s\n", peer_seq(from));
		CHECK(peer_count(S_UDTS, from) == 1 && peer_count(S_CREF, from) == 1 && peer_count_scmg(1, from) == 0);
		CHECK(peer_count_scmg(2, 0) == 0);
	}
	ra(&w, "U1/U2");

	printf("U3: during the window: a second DETACH is ignored, an ATTACH is refused\n");
	CHECK(attach(&w));
	CHECK(open_active(&w, 1) == 1);
	P.auto_rlc = false;
	{
		struct msgb *msg;
		unsigned int n = w.sup.n_state;
		uint32_t old = w.session;
		struct timespec t0;

		now(&t0);
		for (i = 0; i < 2; i++) {
			OSMO_ASSERT(aworker_ipc_enc_detach(ctx, &msg, old) == 0);
			CHECK(aworker_ipc_link_send(w.sup.link, msg, NULL) == 0);
		}
		pump_ms(100);
		CHECK(w.sup.n_state == n);
		end_free(&w.bsc);
		CHECK(!attach(&w));
		printf("  ATTACH to the next session: %s\n", aworker_ipc_state_cause_name(w.sup.state.u.state.cause));
		CHECK(w.sup.state.u.state.cause == AWORKER_IPC_SC_ATTACH_REFUSED
		      && w.sup.state.u.state.session_id == old + 1);
		n = w.sup.n_state;
		WAIT_FOR(w.sup.n_state > n, 3000);
		print_report("U3", &w);
		CHECK(w.sup.state.u.state.session_id == old && ms_since(&t0) >= 490);
		pump_ms(100);
		CHECK(w.sup.n_state == n + 1);	/* one report only */
	}
	ra(&w, "U3");

	printf("E2: no connection at the detach: nothing to wait for\n");
	CHECK(attach(&w));
	ms = detach(&w, 5000);
	print_report("E2", &w);
	printf("  the report came %s\n", ms >= 0 && ms < 100 ? "at once" : "LATE");
	CHECK(ms >= 0 && ms < 100);
	ra(&w, "E2");

	printf("T1: the transport is down at the detach\n");
	CHECK(attach(&w));
	CHECK(open_active(&w, 1) == 1);
	peer_drop();
	pump_ms(300);
	from = P.n_rx;
	detach(&w, 5000);
	print_report("T1", &w);
	CHECK(w.sup.state.u.state.report.not_issued_transport_down == 1);
	WAIT_FOR(P.asp_active, 15000);
	pump_ms(300);
	printf("  the ASP comes back by itself: %s\n", P.asp_active ? "yes" : "NO");
	ra(&w, "T1");

	worker_stop(&w);
}

static void case_e1(void)
{
	struct worker w;
	unsigned int from, i;
	long ms;

	printf("E1: window 0: the releases are requested, then the users are unbound at once\n");
	worker_start(&w, 0, NULL);
	CHECK(attach(&w));
	CHECK(open_active(&w, 3) == 3);
	P.auto_rlc = true;
	from = P.n_rx;
	ms = detach(&w, 3000);
	pump_ms(300);
	printf("  peer saw: %s\n", peer_seq(from));
	/* (how many RLCs beat the unbind with window 0 is a matter of scheduling: only the sum is printed) */
	printf("  E1: releases requested 3, confirmed + unconfirmed %u, the report %s\n",
	       w.sup.state.u.state.report.confirmed + w.sup.state.u.state.report.unconfirmed,
	       ms < 200 ? "at once" : "LATE");
	MEASURE("E1 report_after_ms %ld confirmed %u unconfirmed %u\n", ms, w.sup.state.u.state.report.confirmed,
		w.sup.state.u.state.report.unconfirmed);
	CHECK(peer_count(S_RLSD, from) == 3 && rlsd_first(from));
	i = w.sup.state.u.state.report.confirmed + w.sup.state.u.state.report.unconfirmed;
	CHECK(i == 3 && ms < 200);
	ra(&w, "E1");
	worker_stop(&w);
}

/* Connections the BSC released are not remembered once they are gone. */
static void case_l1(void)
{
	const unsigned int warm = 2000, total = 12000, batch = 100;
	struct worker w;
	unsigned int i, k, first;
	long rss = 0, grown;

	printf("L1: %u connections opened and released by the BSC, one session\n", total);
	worker_start(&w, 500, NULL);
	CHECK(attach(&w));
	P.auto_rlc = true;
	for (i = 0; i < total && !failures; i += batch) {
		P.n_rx = 0;
		first = g_conn_id + 1;
		CHECK(open_active(&w, batch) == batch);
		for (k = 0; k < batch; k++)
			bsc_disconn(&w, first + k);
		WAIT_FOR(peer_count(S_RLSD, 0) == batch, 5000);
		CHECK(peer_count(S_RLSD, 0) == batch);
		if (i + batch == warm)
			rss = worker_rss_kb(&w);
	}
	pump_ms(100);
	grown = worker_rss_kb(&w) - rss;
	MEASURE("L1 rss_kb %ld grown_kb %ld\n", rss, grown);
	/* 10000 records of a connection each would be about 2 MiB */
	printf("  the worker's memory after the first %u: %s\n", warm, rss && grown < 600 ? "does not grow" : "GROWS");
	CHECK(rss && grown < 600);
	P.n_rx = 0;
	detach(&w, 3000);
	print_report("L1", &w);
	CHECK(w.sup.state.u.state.report.confirmed + w.sup.state.u.state.report.unconfirmed == 0);
	worker_stop(&w);
}

static void case_r1(void)
{
	struct worker w;
	unsigned int from, n_window;

	printf("R1: window 2.5 s longer than T(rel) 1 s (sccp-timer rel 1), RLC withheld\n");
	worker_start(&w, 2500, " sccp-timer rel 1\n sccp-timer repeat_rel 1\n");
	CHECK(attach(&w));
	CHECK(open_active(&w, 1) == 1);
	P.auto_rlc = false;
	from = P.n_rx;
	detach(&w, 5000);
	n_window = peer_count(S_RLSD, from);
	pump_ms(2500);
	printf("  RLSDs during the window: %s; after the unbind: %u\n", n_window >= 2 ? "repeated (T(rel), T(repeat_rel))"
	       : "NOT repeated", peer_count(S_RLSD, from) - n_window);
	MEASURE("R1 rlsd_in_window %u\n", n_window);
	print_report("R1", &w);
	CHECK(n_window >= 2 && peer_count(S_RLSD, from) == n_window);
	CHECK(w.sup.state.u.state.report.unconfirmed == 1);
	ra(&w, "R1");
	worker_stop(&w);
}

/* D-S9 measurement mode (not part of the test output): A1 repeatedly, with the peer's answer delayed to emulate a
 * round trip. AWORKER_DETACH_SAMPLES=rounds. */
static void measure_a1(unsigned int rounds)
{
	static const unsigned int delays[] = { 0, 20, 50, 100, 200 };
	struct worker w;
	unsigned int r, d;
	char label[32];

	worker_start(&w, 3000, NULL);
	for (d = 0; d < ARRAY_SIZE(delays); d++) {
		P.rlc_delay_ms = delays[d];
		for (r = 0; r < rounds; r++) {
			snprintf(label, sizeof(label), "M-A1-n20-rtt%u", delays[d]);
			case_a1(&w, 20, label, false);
		}
	}
	/* heavier load: 200 connections released at once */
	for (d = 0; d < ARRAY_SIZE(delays); d += 3) {
		P.rlc_delay_ms = delays[d];
		for (r = 0; r < 3; r++) {
			snprintf(label, sizeof(label), "M-A1-n200-rtt%u", delays[d]);
			case_a1(&w, 200, label, false);
		}
	}
	P.rlc_delay_ms = 0;
	worker_stop(&w);
}

int main(int argc, char **argv)
{
	char cmd[300];

	if (argc < 2) {
		fprintf(stderr, "usage: %s PATH-TO-bsc-aworker\n", argv[0]);
		return 2;
	}
	g_bin = argv[1];
	ctx = talloc_named_const(NULL, 0, "aworker_detach_test");
	msgb_talloc_ctx_init(ctx, 0);
	osmo_init_logging2(ctx, &test_log_info);
	log_set_log_level(osmo_stderr_target, LOGL_FATAL);
	signal(SIGPIPE, SIG_IGN);
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (getenv("AWORKER_DETACH_MEASURE"))
		g_measure = fopen(getenv("AWORKER_DETACH_MEASURE"), "a");
	snprintf(g_dir, sizeof(g_dir), "%s/aworker_detach.XXXXXX",
		 getenv("TMPDIR") && strlen(getenv("TMPDIR")) <= 100 ? getenv("TMPDIR") : "/tmp");
	OSMO_ASSERT(mkdtemp(g_dir));
	peer_start();

	if (getenv("AWORKER_DETACH_SAMPLES")) {
		measure_a1(atoi(getenv("AWORKER_DETACH_SAMPLES")));
	} else {
		cases_window();
		case_e1();
		case_r1();
		case_l1();
	}

	if (!failures) {
		snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_dir);
		if (system(cmd)) {}
	} else {
		printf("logs kept in %s\n", g_dir);
	}
	printf("%s\n", failures ? "FAILED" : "PASSED");
	return failures ? 1 : 0;
}
