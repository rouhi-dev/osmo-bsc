/* A-worker: the canonical configuration document */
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

/* WHAT IS COMPARED
 * ================
 *
 * The BSC and the Supervisor read the same osmo-bsc.cfg independently. Before a BSC session is admitted, the
 * Supervisor compares the BSC's canonical document with its own, byte for byte (no hash). The document is built
 * by this code in both processes, from what each of them parsed; raw files are never compared. Text, one line per
 * item, each ending in '\n'; three parts:
 *
 *   H  "aworker-single-canonical-config 1"
 *      What it represents (the one worker of an 'a-worker' section) and the representation version. ANY change to what this
 *      file writes -- a key added, an order or a format changed -- changes the version; a different H is a mismatch.
 *   P  "P <key> <value...>", the EFFECTIVE 'a-worker' section: every value after parsing, defaults written out, in this
 *      fixed order:
 *        cs7-instance X
 *        supervisor-socket PATH | none
 *        startup-timeout, restart-delay, restart-delay-max, stable-time S
 *        max-restarts N window S
 *        echo-interval S, echo-misses N
 *        session-echo-interval S, session-echo-misses N
 *        detach-release-timeout-ms N
 *      Integers in decimal.
 *   C  "C <depth> <token> <token>...", the worker's cs7 subtree: every command line of the 'cs7 instance X' section of the
 *      file, the head included, in file order (VTY order is significant). depth is the node depth the parser derives from
 *      the indentation; the tokens are those of libosmovty's cmd_make_strvec2(), joined by one space. Comments, blank lines
 *      and the indentation characters are dropped.
 *
 * C is SYNTACTIC, not effective: defaults omitted in the file stay implicit, and two spellings of
 * the same value (a point code in another format) differ. Such a difference makes a FALSE MISMATCH -- a refusal,
 * which is safe -- never a false match. Effective cs7 facts are cross-checked at runtime (CS7_INFO).
 */

#include <stddef.h>

struct aworker_cfg;
struct aworker_cfg_model;

#define AWORKER_CANON_VERSION	1
#define AWORKER_CANON_HEADER	"aworker-single-canonical-config"
/*! Largest document either side builds or accepts (SESSION_OPEN passes it in a sealed memfd). */
#define AWORKER_CANON_MAX	(512 * 1024)

/*! Build the canonical document of the 'a-worker' section (cfg, as parsed) and the configuration file it came from
 * (m: the worker's cs7 subtree). NUL-terminated; *len excludes the NUL.
 * \returns the document (talloc'ed under ctx), or NULL: a line cannot be represented (overlong, or a tokenizer error), the
 * document would exceed AWORKER_CANON_MAX, or out of memory (why says which). */
char *aworker_canon_build(void *ctx, const struct aworker_cfg *cfg, const struct aworker_cfg_model *m, size_t *len,
			  char *why, size_t why_len);

/*! Compare two documents exactly. \returns 0 if they are identical; otherwise the 1-based number of the first line
 * that differs (a line missing on one side counts), with a description of it in why: the part (H, P, C) and both
 * lines as they are, the first as "ours". */
unsigned int aworker_canon_compare(const char *ours, size_t ours_len, const char *theirs, size_t theirs_len,
				   char *why, size_t why_len);
