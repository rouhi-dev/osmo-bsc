/* A-worker: loading osmo-bsc.cfg, and the view each process parses (see aworker_cfg.h) */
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
#include <stdio.h>
#include <string.h>

#include <osmocom/core/linuxlist.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/utils.h>
#include <osmocom/sigtran/osmo_ss7.h>
#include <osmocom/vty/command.h>
#include <osmocom/vty/vty.h>

#include <osmocom/bsc/aworker_canon.h>
#include <osmocom/bsc/aworker_cfg.h>
#include <osmocom/bsc/aworker_cfg_view.h>
#include <osmocom/bsc/aworker_log.h>

static struct aworker_cfg g_cfg = {
	.startup_timeout = AWORKER_STARTUP_TIMEOUT_DEFAULT,
	.restart_delay = AWORKER_RESTART_DELAY_DEFAULT,
	.restart_delay_max = AWORKER_RESTART_DELAY_MAX_DEFAULT,
	.stable_time = AWORKER_STABLE_TIME_DEFAULT,
	.max_restarts = AWORKER_MAX_RESTARTS_DEFAULT,
	.restart_window = AWORKER_RESTART_WINDOW_DEFAULT,
	.echo_interval = AWORKER_ECHO_INTERVAL_DEFAULT,
	.echo_misses = AWORKER_ECHO_MISSES_DEFAULT,
	.session_echo_interval = AWORKER_SESSION_ECHO_INTERVAL_DEFAULT,
	.session_echo_misses = AWORKER_SESSION_ECHO_MISSES_DEFAULT,
	.detach_release_timeout_ms = AWORKER_DETACH_RELEASE_TIMEOUT_DEFAULT_MS,
};

/* The configuration file, read once with an A-worker configured: the check, the canonical document and every process' view
 * come from this buffer, and the path is not opened again. */
static struct {
	char *path;				/*!< the file loaded, NULL if none yet */
	int read_rc;				/*!< 0, or the -errno of reading it */
	struct aworker_cfg_model *model;	/*!< NULL: no A-worker configured in it, or not readable */
	bool bsc_view;				/*!< osmo-bsc parsed its view of it: see aworker_cfg_write_refusal() */
} g_file;

struct aworker_cfg *aworker_cfg(void)
{
	return &g_cfg;
}

bool aworker_enabled(void)
{
	return g_cfg.has_cs7_instance;
}

const char *aworker_cfg_file_name(void)
{
	return g_file.path ? g_file.path : "osmo-bsc.cfg";
}

static int refuse(const char *why)
{
	/* Logging may not be configured yet, so say it on stderr as well. */
	fprintf(stderr, "%s: %s\n", aworker_cfg_file_name(), why);
	LOGPAW(LOGL_FATAL, "%s: %s\n", aworker_cfg_file_name(), why);
	return -EINVAL;
}

/* Read the file and find out whether it configures an A-worker (g_file.model). \returns 0, or -EINVAL if it is refused. A
 * file that cannot be read is not refused here (g_file.read_rc). */
static int load(const char *config_file)
{
	struct aworker_cfg_source *src;
	char why[200];
	bool worker;
	int rc;

	TALLOC_FREE(g_file.model);
	osmo_talloc_replace_string(NULL, &g_file.path, config_file);

	rc = g_file.read_rc = aworker_cfg_read_stable(NULL, config_file, AWORKER_CFG_SOURCE_MAX, &src);
	if (rc == 0) {
		rc = aworker_cfg_model_build_buf(NULL, config_file, src->buf, src->len, &g_file.model);
		talloc_free(src);
		if (rc < 0)
			return refuse("cannot read the configuration from memory");
		if (!g_file.model->has_own_cs7)
			TALLOC_FREE(g_file.model);
		return 0;
	}
	if (rc != -EFBIG && rc != -EINVAL && rc != -ESTALE)
		return 0;

	/* Not readable in one stable pass. Only a configuration with an A-worker has to be. */
	if (aworker_cfg_model_build(NULL, config_file, &g_file.model) < 0)
		return 0;
	worker = g_file.model->has_own_cs7;
	TALLOC_FREE(g_file.model);
	if (!worker)
		return 0;
	if (rc == -EFBIG)
		snprintf(why, sizeof(why), "a configuration file with an 'a-worker' must not be larger than %u octets",
			 AWORKER_CFG_SOURCE_MAX);
	else if (rc == -EINVAL)
		snprintf(why, sizeof(why), "a configuration with an 'a-worker' must be read from a regular file");
	else
		snprintf(why, sizeof(why), "the file changed while it was being read. Start %s again once it is no longer"
			 " being written", aworker_program_name);
	return refuse(why);
}

/* The rules of a configuration with an A-worker, every problem reported with its line. */
static int check_model(void)
{
	struct aworker_cfg_problem p[16];
	unsigned int n, i;

	n = aworker_cfg_model_check(g_file.model, p, ARRAY_SIZE(p));
	for (i = 0; i < n && i < ARRAY_SIZE(p); i++) {
		fprintf(stderr, "%s:%u: %s\n", g_file.path, p[i].lineno, p[i].msg);
		LOGPAW(LOGL_FATAL, "%s:%u: %s\n", g_file.path, p[i].lineno, p[i].msg);
	}
	if (n > ARRAY_SIZE(p))
		fprintf(stderr, "%s: %u more problem(s) not shown\n", g_file.path, n - (unsigned int)ARRAY_SIZE(p));
	return n ? -EINVAL : 0;
}

static int parse_view(enum aworker_cfg_view_role role)
{
	size_t len;
	char *view = aworker_cfg_model_view(NULL, g_file.model, role, &len);
	FILE *f;
	int rc;

	if (!view)
		return -ENOMEM;
	f = fmemopen(view, len, "r");
	if (!f) {
		rc = -errno;
	} else {
		rc = vty_read_config_filep(f, NULL);
		fclose(f);
	}
	talloc_free(view);
	return rc;
}

/***********************************************************************
 * osmo-bsc
 ***********************************************************************/

int aworker_cfg_prescan(const char *config_file)
{
	/* A file that cannot be read is vty_read_config_file()'s to report, the way it always has. */
	if (load(config_file) < 0)
		return -EINVAL;
	return g_file.model ? check_model() : 0;
}

int aworker_cfg_read_bsc(const char *config_file)
{
	int rc;

	/* Loaded by aworker_cfg_prescan() already, unless that was not called for this file. */
	if (!g_file.path || strcmp(g_file.path, config_file)) {
		rc = aworker_cfg_prescan(config_file);
		if (rc < 0)
			return rc;
	}
	if (!g_file.model)
		return vty_read_config_file(config_file, NULL);

	/* From here on the running configuration is never complete: refuse every write, even if parsing fails. */
	g_file.bsc_view = true;
	rc = parse_view(AWORKER_CFG_VIEW_BSC);
	if (rc == 0) {
		/* 'show startup-config' shows the file, and no command of libosmovty ever sees a NULL config file. */
		host_config_set(config_file);
		LOGPAW(LOGL_NOTICE, "'%s' configures an A-worker: parsed without the asp / as / listen nodes of its cs7"
		       " instance, which belong to the worker. Writing the configuration (VTY 'write ...', 'copy"
		       " running-config startup-config'; CTRL 'write-config-file') is refused, as it would write it"
		       " without those nodes.\n", config_file);
	}
	return rc;
}

const char *aworker_cfg_write_refusal(void)
{
	static char reason[512];

	if (!g_file.bsc_view)
		return NULL;
	snprintf(reason, sizeof(reason), "Writing the configuration is refused: '%s' configures an 'a-worker', and this"
		 " osmo-bsc holds only its view of it, without the asp, as and listen nodes of the worker's cs7 instance."
		 " A file written from it would lack them, and written over '%s' would delete them. Edit '%s' and restart"
		 " osmo-bsc instead.", g_file.path, g_file.path, g_file.path);
	return reason;
}

int aworker_cfg_check_bsc(void)
{
	struct llist_head *ll_it;
	char why[200];
	int rc = 0;

	if (!aworker_enabled())
		return 0;
	if (!g_file.model)
		return refuse("'a-worker' is configured, but not by the configuration file: the worker's cs7 instance must be"
			      " in the file the Supervisor reads");
	if (!g_cfg.supervisor_socket)
		rc = refuse("'a-worker' needs 'supervisor-socket PATH': the socket of the bsc-aworker Supervisor to attach to");

	/* The check of the file already refused every asp, as and listen outside the worker's cs7 instance, and the view left
	 * out those inside. This looks at the result, whatever way it came about. osmo_ss7_as_find_by_proto() is the only
	 * enumeration the public libosmo-sigtran API offers. */
	llist_for_each(ll_it, &osmo_ss7_instances) {
		struct osmo_ss7_instance *inst = osmo_ss7_instances_llist_entry(ll_it);
		enum osmo_ss7_asp_protocol p;

		for (p = OSMO_SS7_ASP_PROT_SUA; p < _NUM_OSMO_SS7_ASP_PROT; p++) {
			if (!osmo_ss7_as_find_by_proto(inst, p))
				continue;
			snprintf(why, sizeof(why), "'cs7 instance %u' of osmo-bsc has the %s Application Server, but with an"
				 " 'a-worker' the worker owns the SIGTRAN stack", osmo_ss7_instance_get_id(inst),
				 osmo_ss7_asp_protocol_name(p));
			rc = refuse(why);
		}
	}
	return rc;
}

/***********************************************************************
 * bsc-aworker
 ***********************************************************************/

int aworker_cfg_read_supervisor(const char *config_file)
{
	char why[200];

	if (load(config_file) < 0)
		return -EINVAL;
	if (g_file.read_rc < 0) {
		snprintf(why, sizeof(why), "cannot read it: %s", strerror(-g_file.read_rc));
		return refuse(why);
	}
	if (!g_file.model)
		return refuse("it configures no A-worker ('a-worker' with 'cs7-instance <N>'): the Supervisor has nothing to run");
	if (check_model() < 0)
		return -EINVAL;
	if (parse_view(AWORKER_CFG_VIEW_SUPERVISOR) < 0)
		return refuse("its log or 'a-worker' configuration cannot be parsed (see above)");
	if (!g_cfg.supervisor_socket)
		return refuse("'a-worker' needs 'supervisor-socket PATH': without it no BSC could ever attach to the worker");
	return 0;
}

char *aworker_cfg_worker_view(void *ctx, size_t *len)
{
	return g_file.model ? aworker_cfg_model_view(ctx, g_file.model, AWORKER_CFG_VIEW_WORKER, len) : NULL;
}

char *aworker_cfg_canon_document(void *ctx, size_t *len, char *why, size_t why_len)
{
	if (!g_file.model) {
		if (why_len)
			snprintf(why, why_len, "no A-worker configuration was loaded from a file");
		return NULL;
	}
	return aworker_canon_build(ctx, &g_cfg, g_file.model, len, why, why_len);
}
