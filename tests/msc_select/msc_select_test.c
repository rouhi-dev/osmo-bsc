/* bsc_find_msc() with an A-worker pool: several A links to one MSC, links behind SUSPECT workers */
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

#include <stdio.h>
#include <string.h>

#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/talloc.h>
#include <osmocom/gsm/gsm23236.h>
#include <osmocom/gsm/gsm48.h>
#include <osmocom/sigtran/sccp_helpers.h>

#include <osmocom/bsc/bsc_msc_data.h>
#include <osmocom/bsc/bss.h>
#include <osmocom/bsc/gsm_08_08.h>
#include <osmocom/bsc/gsm_data.h>

#define NRI_BITLEN	10
#define NUM_MSC		4

static struct bsc_msc_data *msc[NUM_MSC];
static bool connected[NUM_MSC], suspect[NUM_MSC], pool;
static unsigned int failures;

bool __wrap_a_reset_conn_ready(struct bsc_msc_data *m)
{
	return connected[m->nr];
}

bool __wrap_aworker_pool_enabled(void)
{
	return pool;
}

bool __wrap_aworker_pool_cs7_suspect(uint32_t cs7_id)
{
	return suspect[cs7_id];
}

/* n selections for this NRI (-1: an IMSI), each connection staying up if 'keep'; prints how many each msc got. */
static void select_n(const char *what, int nri, unsigned int n, bool keep, const unsigned int expect[NUM_MSC])
{
	struct osmo_mobile_identity mi = { .type = GSM_MI_TYPE_IMSI, .imsi = "001010000000001" };
	unsigned int got[NUM_MSC] = {}, none = 0, i;
	struct gsm_subscriber_connection *conn[64] = {};

	if (nri >= 0) {
		mi = (struct osmo_mobile_identity){ .type = GSM_MI_TYPE_TMSI, .tmsi = 0xc0000000 };
		OSMO_ASSERT(osmo_tmsi_nri_v_set(&mi.tmsi, nri, NRI_BITLEN) == 0);
	}
	OSMO_ASSERT(n <= ARRAY_SIZE(conn));
	for (i = 0; i < n; i++) {
		struct bsc_msc_data *m;

		conn[i] = talloc_zero(bsc_gsmnet, struct gsm_subscriber_connection);
		conn[i]->network = bsc_gsmnet;
		llist_add_tail(&conn[i]->entry, &bsc_gsmnet->subscr_conns);
		m = bsc_find_msc(conn[i], &mi, false, false);
		if (m) {
			got[m->nr]++;
			conn[i]->sccp.msc = m;
		} else {
			none++;
		}
		if (!keep) {
			llist_del(&conn[i]->entry);
			TALLOC_FREE(conn[i]);
		}
	}
	for (i = 0; i < n; i++) {
		if (conn[i]) {
			llist_del(&conn[i]->entry);
			talloc_free(conn[i]);
		}
	}
	printf(" %s: msc 0: %u, 1: %u, 2: %u, 3: %u, none: %u\n", what, got[0], got[1], got[2], got[3], none);
	if (memcmp(got, expect, sizeof(got))) {
		printf("  FAIL: expected %u, %u, %u, %u\n", expect[0], expect[1], expect[2], expect[3]);
		failures++;
	}
}
#define SELECT(what, nri, n, keep, a, b, c, d) \
	select_n(what, nri, n, keep, (const unsigned int[NUM_MSC]){ a, b, c, d })

static void nri_add(struct bsc_msc_data *m, int16_t v)
{
	struct osmo_nri_range r = { .first = v, .last = v };

	OSMO_ASSERT(osmo_nri_range_validate(&r, NRI_BITLEN) == 0);
	OSMO_ASSERT(osmo_nri_ranges_add(m->nri_ranges, &r) == 0);
}

static const struct log_info_cat log_categories[] = {};
static const struct log_info log_info = { .cat = log_categories, .num_cat = ARRAY_SIZE(log_categories) };

int main(int argc, char **argv)
{
	void *ctx = talloc_named_const(NULL, 0, "msc_select_test");
	extern void *tall_bsc_ctx;
	unsigned int i;

	osmo_init_logging2(ctx, &log_info);
	log_set_log_level(osmo_stderr_target, LOGL_FATAL);
	tall_bsc_ctx = ctx;
	OSMO_ASSERT(bsc_network_alloc() == 0);
	bsc_gsmnet->nri_bitlen = NRI_BITLEN;

	/* msc 0, 1 and 2: three links (cs7 instances) to MSC A, NRI 1. msc 3: MSC B, NRI 2. */
	for (i = 0; i < NUM_MSC; i++) {
		msc[i] = osmo_msc_data_alloc(bsc_gsmnet, i);
		OSMO_ASSERT(msc[i]);
		msc[i]->a.cs7_instance = i;
		osmo_sccp_make_addr_pc_ssn(&msc[i]->a.msc_addr, i < 3 ? 185 : 186, OSMO_SCCP_SSN_BSSAP);
		nri_add(msc[i], i < 3 ? 1 : 2);
		connected[i] = true;
	}

	printf("Without a pool: the first msc with the NRI, as ever\n");
	SELECT("NRI 1", 1, 9, true, 9, 0, 0, 0);
	SELECT("NRI 2", 2, 3, true, 0, 0, 0, 3);
	SELECT("IMSI", -1, 8, true, 2, 2, 2, 2);

	pool = true;
	printf("With a pool: the links to the MSC share its subscribers by load\n");
	SELECT("NRI 1", 1, 9, true, 3, 3, 3, 0);
	SELECT("NRI 1, no load", 1, 5, false, 5, 0, 0, 0);
	SELECT("NRI 2", 2, 3, true, 0, 0, 0, 3);
	SELECT("IMSI", -1, 8, true, 2, 2, 2, 2);

	printf("msc 1 is not connected\n");
	connected[1] = false;
	SELECT("NRI 1", 1, 8, true, 4, 0, 4, 0);
	connected[1] = true;

	printf("The worker of msc 0 is SUSPECT\n");
	suspect[0] = true;
	SELECT("NRI 1", 1, 8, true, 0, 4, 4, 0);
	SELECT("IMSI", -1, 9, true, 0, 3, 3, 3);

	printf("Every worker is SUSPECT: no better choice, so as if none were\n");
	suspect[1] = suspect[2] = suspect[3] = true;
	SELECT("NRI 1", 1, 9, true, 3, 3, 3, 0);
	SELECT("NRI 2", 2, 3, true, 0, 0, 0, 3);

	printf("The only healthy link is to an MSC without 'allow-attach' that does not know the subscriber\n");
	suspect[3] = false;
	msc[3]->allow_attach = false;
	SELECT("NRI 1", 1, 6, true, 2, 2, 2, 0);
	SELECT("NRI 2", 2, 3, true, 0, 0, 0, 3);

	printf("%s\n", failures ? "FAILED" : "PASSED");
	return failures ? 1 : 0;
}
