/* A-worker pool: worker configuration snapshots (sealed memfd) */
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

/* SNAPSHOTS
 * =========
 *
 * A worker parses its view of the configuration (aworker_cfg_model_view()) from a snapshot: a memfd that holds the view
 * and can no longer change (all four seals; Linux 3.17). The parent makes it once, before the first start of the
 * worker, and hands the same one to every start; the worker reads it completely and closes it before parsing.
 * Reading is with pread() from offset 0: the file offset is shared by every process that inherited the descriptor. */

#include <stdbool.h>
#include <stddef.h>

/*! A worker's snapshot, as the parent holds it. */
struct aworker_snapshot {
	int fd;				/*!< sealed memfd, close-on-exec; the parent passes it on at each start */
	size_t len;			/*!< octets of the view */
};

/*! A memfd named \a name with \a len octets of \a text that nobody can change any more. \returns the descriptor
 * (close-on-exec) or -errno. */
int aworker_sealed_memfd(const char *name, const char *text, size_t len);

/*! Make the snapshot of worker \a idx from \a len octets of \a text (talloc'ed under \a ctx).
 * \returns 0, -EINVAL if len is 0, -EFBIG if len is above AWORKER_CFG_SNAPSHOT_MAX, or another negative errno. */
int aworker_snapshot_create(void *ctx, unsigned int idx, const char *text, size_t len, struct aworker_snapshot **out);

/*! Close the descriptor and free the snapshot (NULL is fine). */
void aworker_snapshot_close(struct aworker_snapshot *s);

/*! Worker side: take the snapshot on \a fd (refusing it unless it is acceptable, see SNAPSHOTS), read it completely
 * with pread() from offset 0, and close \a fd -- on success and on every refusal, except when \a fd is 0, 1, 2 or
 * \a ipc_fd: those are not a snapshot, and are left alone. On success, *text (talloc'ed under \a ctx, NUL-terminated)
 * and *len hold the view. \a why, if not NULL, receives the reason of a refusal.
 * \returns 0, or a negative errno: -EBADF (no open descriptor), -EINVAL (not a snapshot descriptor, wrong file type,
 *	    empty), -EPERM (not sealed), -EFBIG (too large), -EIO (could not be read
 *	    completely). */
int aworker_snapshot_read(void *ctx, int fd, int ipc_fd, char **text, size_t *len, char *why, size_t why_len);
