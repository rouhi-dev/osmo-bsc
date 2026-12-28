/* A-worker: VTY configuration and introspection */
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
#include <stdlib.h>
#include <string.h>

#include <osmocom/core/talloc.h>
#include <osmocom/core/utils.h>
#include <osmocom/vty/command.h>
#include <osmocom/vty/vty.h>

#include <osmocom/bsc/aworker_client.h>
#include <osmocom/bsc/aworker_cfg.h>
#include <osmocom/bsc/vty.h>

/* This configuration only takes effect at start-up, in every process that reads it. */
#define AWORKER_RESTART_NOTE(vty) do { \
	if ((vty)->type != VTY_FILE) \
		vty_out((vty), "%% Changes to 'a-worker' take effect after restarting bsc-aworker and osmo-bsc%s", \
			VTY_NEWLINE); \
	} while (0)

/* Parent of the string the configuration commands store, see aworker_vty_init(). */
static void *g_vty_ctx;

static struct cmd_node aworker_node = {
	AWORKER_NODE,
	"%s(config-a-worker)# ",
	1,
};

DEFUN(cfg_aworker, cfg_aworker_cmd,
      "a-worker",
      "Configure the A-interface worker process, which runs the SIGTRAN stack in place of osmo-bsc\n")
{
	vty->node = AWORKER_NODE;
	return CMD_SUCCESS;
}

DEFUN_ATTR(cfg_aworker_cs7_instance, cfg_aworker_cs7_instance_cmd,
	   "cs7-instance <0-15>",
	   "The cs7 instance of this configuration file that the A-worker owns: its asp / as / listen nodes are parsed by the"
	   " worker only, never by osmo-bsc. Without this there is no A-worker, and osmo-bsc runs the SIGTRAN stack itself\n"
	   "cs7 instance number\n",
	   CMD_ATTR_IMMEDIATE)
{
	aworker_cfg()->has_cs7_instance = true;
	aworker_cfg()->cs7_instance = atoi(argv[0]);
	AWORKER_RESTART_NOTE(vty);
	return CMD_SUCCESS;
}

DEFUN_ATTR(cfg_aworker_no_cs7_instance, cfg_aworker_no_cs7_instance_cmd,
	   "no cs7-instance",
	   NO_STR "No A-worker: osmo-bsc runs the SIGTRAN stack itself (the default)\n",
	   CMD_ATTR_IMMEDIATE)
{
	aworker_cfg()->has_cs7_instance = false;
	aworker_cfg()->cs7_instance = 0;
	AWORKER_RESTART_NOTE(vty);
	return CMD_SUCCESS;
}

DEFUN_ATTR(cfg_aworker_startup_timeout, cfg_aworker_startup_timeout_cmd,
	   "startup-timeout <1-600>",
	   "How long each started worker process has to report its cs7 instance; one that does not is treated as lost\n"
	   "Timeout in seconds\n",
	   CMD_ATTR_IMMEDIATE)
{
	aworker_cfg()->startup_timeout = atoi(argv[0]);
	AWORKER_RESTART_NOTE(vty);
	return CMD_SUCCESS;
}

DEFUN_ATTR(cfg_aworker_restart_delay, cfg_aworker_restart_delay_cmd,
	   "restart-delay <0-600>",
	   "How long to wait before restarting the worker after its first unplanned loss; every further loss in a row"
	   " doubles the delay, up to 'restart-delay-max'\n"
	   "Delay in seconds\n",
	   CMD_ATTR_IMMEDIATE)
{
	aworker_cfg()->restart_delay = atoi(argv[0]);
	AWORKER_RESTART_NOTE(vty);
	return CMD_SUCCESS;
}

DEFUN_ATTR(cfg_aworker_restart_delay_max, cfg_aworker_restart_delay_max_cmd,
	   "restart-delay-max <1-3600>",
	   "Longest restart delay the exponential backoff reaches (never less than 'restart-delay')\n"
	   "Delay in seconds\n",
	   CMD_ATTR_IMMEDIATE)
{
	aworker_cfg()->restart_delay_max = atoi(argv[0]);
	AWORKER_RESTART_NOTE(vty);
	return CMD_SUCCESS;
}

DEFUN_ATTR(cfg_aworker_stable_time, cfg_aworker_stable_time_cmd,
	   "stable-time <1-3600>",
	   "How long the worker must have been READY before it was lost for its restart delay to start over at"
	   " 'restart-delay'\n"
	   "Time in seconds\n",
	   CMD_ATTR_IMMEDIATE)
{
	aworker_cfg()->stable_time = atoi(argv[0]);
	AWORKER_RESTART_NOTE(vty);
	return CMD_SUCCESS;
}

DEFUN_ATTR(cfg_aworker_max_restarts, cfg_aworker_max_restarts_cmd,
	   "max-restarts <1-32> window <1-86400>",
	   "Stop restarting a worker that keeps being lost: an unplanned loss that would be the N-th restart within"
	   " the window (counted from the oldest restart recorded in it) makes the worker FAILED instead, so at"
	   " most N-1 restarts happen within any window; 'a-worker reset' starts it again\n"
	   "N; 1: no automatic restart at all\n"
	   "The window\n"
	   "Window in seconds\n",
	   CMD_ATTR_IMMEDIATE)
{
	aworker_cfg()->max_restarts = atoi(argv[0]);
	aworker_cfg()->restart_window = atoi(argv[1]);
	AWORKER_RESTART_NOTE(vty);
	return CMD_SUCCESS;
}

DEFUN_ATTR(cfg_aworker_supervisor_socket, cfg_aworker_supervisor_socket_cmd,
	   "supervisor-socket PATH",
	   "The Supervisor's (bsc-aworker's) session socket: an AF_UNIX path, absolute; its directory must exist, belong to"
	   " the Supervisor's user and be writable by nobody else. Mandatory\n"
	   "Absolute path of the socket\n",
	   CMD_ATTR_IMMEDIATE)
{
	struct aworker_cfg *cfg = aworker_cfg();
	const char *path = argv[0];

	/* N5: a path in the file system only (no abstract namespace), and one that fits sun_path with its NUL. */
	if (path[0] != '/') {
		vty_out(vty, "%% supervisor-socket must be an absolute path%s", VTY_NEWLINE);
		return CMD_WARNING;
	}
	if (strlen(path) >= AWORKER_SOCKET_PATH_MAX) {
		vty_out(vty, "%% supervisor-socket is too long (at most %u characters)%s", AWORKER_SOCKET_PATH_MAX - 1,
			VTY_NEWLINE);
		return CMD_WARNING;
	}
	osmo_talloc_replace_string(g_vty_ctx, &cfg->supervisor_socket, path);
	AWORKER_RESTART_NOTE(vty);
	return CMD_SUCCESS;
}

DEFUN_ATTR(cfg_aworker_no_supervisor_socket, cfg_aworker_no_supervisor_socket_cmd,
	   "no supervisor-socket",
	   NO_STR "Forget the Supervisor's session socket\n",
	   CMD_ATTR_IMMEDIATE)
{
	TALLOC_FREE(aworker_cfg()->supervisor_socket);
	AWORKER_RESTART_NOTE(vty);
	return CMD_SUCCESS;
}

DEFUN_ATTR(cfg_aworker_echo_interval, cfg_aworker_echo_interval_cmd,
	   "echo-interval <1-3600>",
	   "Seconds between the ECHO requests the Supervisor sends a READY worker (worker liveness)\n"
	   "Seconds (default 2)\n",
	   CMD_ATTR_IMMEDIATE)
{
	aworker_cfg()->echo_interval = atoi(argv[0]);
	AWORKER_RESTART_NOTE(vty);
	return CMD_SUCCESS;
}

DEFUN_ATTR(cfg_aworker_echo_misses, cfg_aworker_echo_misses_cmd,
	   "echo-misses <1-100>",
	   "Consecutive unanswered worker ECHO requests after which the worker is lost, killed and replaced (it is"
	   " SUSPECT from the first)\n"
	   "Number (default 3)\n",
	   CMD_ATTR_IMMEDIATE)
{
	aworker_cfg()->echo_misses = atoi(argv[0]);
	AWORKER_RESTART_NOTE(vty);
	return CMD_SUCCESS;
}

DEFUN_ATTR(cfg_aworker_session_echo_interval, cfg_aworker_session_echo_interval_cmd,
	   "session-echo-interval <1-3600>",
	   "Seconds between the Supervisor's ECHO requests to an attached BSC (session health; never affects the"
	   " worker)\n"
	   "Seconds (default 2)\n",
	   CMD_ATTR_IMMEDIATE)
{
	aworker_cfg()->session_echo_interval = atoi(argv[0]);
	AWORKER_RESTART_NOTE(vty);
	return CMD_SUCCESS;
}

DEFUN_ATTR(cfg_aworker_session_echo_misses, cfg_aworker_session_echo_misses_cmd,
	   "session-echo-misses <1-100>",
	   "Consecutive unanswered session ECHO requests that are reported as the threshold (the session is UNRESPONSIVE"
	   " from the first; nothing is done to the worker)\n"
	   "Number (default 3)\n",
	   CMD_ATTR_IMMEDIATE)
{
	aworker_cfg()->session_echo_misses = atoi(argv[0]);
	AWORKER_RESTART_NOTE(vty);
	return CMD_SUCCESS;
}

DEFUN_ATTR(cfg_aworker_detach_release_timeout, cfg_aworker_detach_release_timeout_cmd,
	   "detach-release-timeout-ms <0-600000>",
	   "How long the worker, once its BSC session ends, waits at most for the MSC to confirm the release of its SCCP connections"
	   " before it unbinds its SCCP users\n"
	   "Milliseconds (default 2000); 0: unbind right after requesting the releases\n",
	   CMD_ATTR_IMMEDIATE)
{
	aworker_cfg()->detach_release_timeout_ms = atoi(argv[0]);
	AWORKER_RESTART_NOTE(vty);
	return CMD_SUCCESS;
}

DEFUN_ATTR(cfg_aworker_no_detach_release_timeout, cfg_aworker_no_detach_release_timeout_cmd,
	   "no detach-release-timeout-ms",
	   NO_STR "The default detach release window (2000 ms)\n",
	   CMD_ATTR_IMMEDIATE)
{
	aworker_cfg()->detach_release_timeout_ms = AWORKER_DETACH_RELEASE_TIMEOUT_DEFAULT_MS;
	AWORKER_RESTART_NOTE(vty);
	return CMD_SUCCESS;
}

int aworker_vty_config_is_consistent(struct vty *vty)
{
	const char *refusal = aworker_cfg_write_refusal();

	if (!refusal)
		return 1;
	vty_out(vty, "%% %s%s", refusal, VTY_NEWLINE);
	return 0;
}

static int config_write_aworker(struct vty *vty)
{
	const struct aworker_cfg *cfg = aworker_cfg();
	bool any = cfg->has_cs7_instance
		   || cfg->supervisor_socket
		   || cfg->startup_timeout != AWORKER_STARTUP_TIMEOUT_DEFAULT
		   || cfg->restart_delay != AWORKER_RESTART_DELAY_DEFAULT
		   || cfg->restart_delay_max != AWORKER_RESTART_DELAY_MAX_DEFAULT
		   || cfg->stable_time != AWORKER_STABLE_TIME_DEFAULT
		   || cfg->max_restarts != AWORKER_MAX_RESTARTS_DEFAULT
		   || cfg->restart_window != AWORKER_RESTART_WINDOW_DEFAULT
		   || cfg->echo_interval != AWORKER_ECHO_INTERVAL_DEFAULT
		   || cfg->echo_misses != AWORKER_ECHO_MISSES_DEFAULT
		   || cfg->session_echo_interval != AWORKER_SESSION_ECHO_INTERVAL_DEFAULT
		   || cfg->session_echo_misses != AWORKER_SESSION_ECHO_MISSES_DEFAULT
		   || cfg->detach_release_timeout_ms != AWORKER_DETACH_RELEASE_TIMEOUT_DEFAULT_MS;

	if (!any)
		return CMD_SUCCESS;

	vty_out(vty, "a-worker%s", VTY_NEWLINE);
	if (cfg->has_cs7_instance)
		vty_out(vty, " cs7-instance %u%s", cfg->cs7_instance, VTY_NEWLINE);
	if (cfg->startup_timeout != AWORKER_STARTUP_TIMEOUT_DEFAULT)
		vty_out(vty, " startup-timeout %u%s", cfg->startup_timeout, VTY_NEWLINE);
	if (cfg->restart_delay != AWORKER_RESTART_DELAY_DEFAULT)
		vty_out(vty, " restart-delay %u%s", cfg->restart_delay, VTY_NEWLINE);
	if (cfg->restart_delay_max != AWORKER_RESTART_DELAY_MAX_DEFAULT)
		vty_out(vty, " restart-delay-max %u%s", cfg->restart_delay_max, VTY_NEWLINE);
	if (cfg->stable_time != AWORKER_STABLE_TIME_DEFAULT)
		vty_out(vty, " stable-time %u%s", cfg->stable_time, VTY_NEWLINE);
	if (cfg->max_restarts != AWORKER_MAX_RESTARTS_DEFAULT || cfg->restart_window != AWORKER_RESTART_WINDOW_DEFAULT)
		vty_out(vty, " max-restarts %u window %u%s", cfg->max_restarts, cfg->restart_window, VTY_NEWLINE);
	if (cfg->echo_interval != AWORKER_ECHO_INTERVAL_DEFAULT)
		vty_out(vty, " echo-interval %u%s", cfg->echo_interval, VTY_NEWLINE);
	if (cfg->echo_misses != AWORKER_ECHO_MISSES_DEFAULT)
		vty_out(vty, " echo-misses %u%s", cfg->echo_misses, VTY_NEWLINE);
	if (cfg->supervisor_socket)
		vty_out(vty, " supervisor-socket %s%s", cfg->supervisor_socket, VTY_NEWLINE);
	if (cfg->session_echo_interval != AWORKER_SESSION_ECHO_INTERVAL_DEFAULT)
		vty_out(vty, " session-echo-interval %u%s", cfg->session_echo_interval, VTY_NEWLINE);
	if (cfg->session_echo_misses != AWORKER_SESSION_ECHO_MISSES_DEFAULT)
		vty_out(vty, " session-echo-misses %u%s", cfg->session_echo_misses, VTY_NEWLINE);
	if (cfg->detach_release_timeout_ms != AWORKER_DETACH_RELEASE_TIMEOUT_DEFAULT_MS)
		vty_out(vty, " detach-release-timeout-ms %u%s", cfg->detach_release_timeout_ms, VTY_NEWLINE);
	return CMD_SUCCESS;
}

DEFUN(show_aworker, show_aworker_cmd,
      "show a-worker",
      SHOW_STR "Display the state of the A-interface worker\n")
{
	aworker_client_dump_vty(vty);
	return CMD_SUCCESS;
}

DEFUN(aworker_reset, aworker_reset_cmd,
      "a-worker reset",
      "A-interface worker\n"
      "Leave the FAILED state: forget the failure and start the worker again\n")
{
	/* The Supervisor runs the worker; its answer comes later and is logged. */
	int rc = aworker_client_forward_reset();

	if (rc < 0) {
		vty_out(vty, "%% cannot forward the reset to the Supervisor: %s%s", strerror(-rc), VTY_NEWLINE);
		return CMD_WARNING;
	}
	vty_out(vty, "reset of the worker forwarded to the Supervisor; its answer is logged%s", VTY_NEWLINE);
	return CMD_SUCCESS;
}

void aworker_vty_init(void *ctx)
{
	g_vty_ctx = ctx;
	install_element_ve(&show_aworker_cmd);
	install_element(ENABLE_NODE, &aworker_reset_cmd);

	install_element(CONFIG_NODE, &cfg_aworker_cmd);
	install_node(&aworker_node, config_write_aworker);
	install_element(AWORKER_NODE, &cfg_aworker_cs7_instance_cmd);
	install_element(AWORKER_NODE, &cfg_aworker_no_cs7_instance_cmd);
	install_element(AWORKER_NODE, &cfg_aworker_startup_timeout_cmd);
	install_element(AWORKER_NODE, &cfg_aworker_restart_delay_cmd);
	install_element(AWORKER_NODE, &cfg_aworker_restart_delay_max_cmd);
	install_element(AWORKER_NODE, &cfg_aworker_stable_time_cmd);
	install_element(AWORKER_NODE, &cfg_aworker_max_restarts_cmd);
	install_element(AWORKER_NODE, &cfg_aworker_echo_interval_cmd);
	install_element(AWORKER_NODE, &cfg_aworker_echo_misses_cmd);
	install_element(AWORKER_NODE, &cfg_aworker_supervisor_socket_cmd);
	install_element(AWORKER_NODE, &cfg_aworker_no_supervisor_socket_cmd);
	install_element(AWORKER_NODE, &cfg_aworker_session_echo_interval_cmd);
	install_element(AWORKER_NODE, &cfg_aworker_session_echo_misses_cmd);
	install_element(AWORKER_NODE, &cfg_aworker_detach_release_timeout_cmd);
	install_element(AWORKER_NODE, &cfg_aworker_no_detach_release_timeout_cmd);
}
