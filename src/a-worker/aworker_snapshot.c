/* A-worker pool: worker configuration snapshots (see aworker_snapshot.h) */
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

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "bscconfig.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <osmocom/core/logging.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/utils.h>

#include <osmocom/bsc/aworker_cfg_view.h>
#include <osmocom/bsc/aworker_log.h>
#include <osmocom/bsc/aworker_snapshot.h>

/* Older C library headers may lack these; the values are the kernel's ABI. */
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC		0x0001U
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING	0x0002U
#endif
#ifndef MFD_NOEXEC_SEAL
#define MFD_NOEXEC_SEAL		0x0008U
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS		1033
#define F_GET_SEALS		1034
#define F_SEAL_SEAL		0x0001
#define F_SEAL_SHRINK		0x0002
#define F_SEAL_GROW		0x0004
#define F_SEAL_WRITE		0x0008
#endif

/* The four seals every snapshot has. */
#define SNAP_SEALS	(F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL)

int aworker_sealed_memfd(const char *name, const char *text, size_t len)
{
	size_t done = 0;
	int fd, rc;

	fd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
	if (fd < 0 && errno == EINVAL)	/* before Linux 6.3 */
		fd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (fd < 0)
		return -errno;
	while (done < len) {
		ssize_t n = write(fd, text + done, len - done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			rc = n < 0 ? -errno : -EIO;
			goto fail;
		}
		done += (size_t)n;
	}
	if (fcntl(fd, F_ADD_SEALS, SNAP_SEALS) < 0) {
		rc = -errno;
		goto fail;
	}
	return fd;

fail:
	close(fd);
	return rc;
}

int aworker_snapshot_create(void *ctx, unsigned int idx, const char *text, size_t len, struct aworker_snapshot **out)
{
	struct aworker_snapshot *s;
	char name[32];
	int fd;

	*out = NULL;
	if (!len)
		return -EINVAL;
	if (len > AWORKER_CFG_SNAPSHOT_MAX)
		return -EFBIG;
	snprintf(name, sizeof(name), "bsc-aworker-%u", idx);
	fd = aworker_sealed_memfd(name, text, len);
	if (fd < 0)
		return fd;
	s = talloc_zero(ctx, struct aworker_snapshot);
	OSMO_ASSERT(s);
	s->fd = fd;
	s->len = len;
	*out = s;
	return 0;
}

void aworker_snapshot_close(struct aworker_snapshot *s)
{
	if (!s)
		return;
	if (s->fd >= 0)
		close(s->fd);
	talloc_free(s);
}

/* Read len octets from offset 0 with pread(); \returns the number read (short only at end-of-file), -1 on error. */
static ssize_t pread_full(int fd, char *buf, size_t len)
{
	size_t got = 0;

	while (got < len) {
		ssize_t n = pread(fd, buf + got, len - got, (off_t)got);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			return -1;
		if (!n)
			break;
		got += (size_t)n;
	}
	return (ssize_t)got;
}

static int refuse(int rc, char *why, size_t why_len, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static int refuse(int rc, char *why, size_t why_len, const char *fmt, ...)
{
	va_list ap;

	if (why && why_len) {
		va_start(ap, fmt);
		vsnprintf(why, why_len, fmt, ap);
		va_end(ap);
	}
	return rc;
}

int aworker_snapshot_read(void *ctx, int fd, int ipc_fd, char **text, size_t *len, char *why, size_t why_len)
{
	struct stat st;
	char *buf;
	size_t size;
	ssize_t n;
	int seals, rc;

	*text = NULL;
	*len = 0;
	if (why && why_len)
		why[0] = '\0';

	/* Not a snapshot descriptor at all: left alone (closing stdio or the IPC socket would only do harm). */
	if (fd < 0)
		return refuse(-EBADF, why, why_len, "no snapshot descriptor (%d)", fd);
	if (fd <= 2)
		return refuse(-EINVAL, why, why_len, "descriptor %d is a standard stream, not a snapshot", fd);
	if (fd == ipc_fd)
		return refuse(-EINVAL, why, why_len, "descriptor %d is the IPC socket, not a snapshot", fd);

	/* From here on, fd is the snapshot descriptor, and it is closed whatever happens. */
	if (fstat(fd, &st) < 0) {
		rc = -errno;
		refuse(rc, why, why_len, "snapshot descriptor %d: %s", fd, strerror(errno));
		goto out_close;
	}
	if (!S_ISREG(st.st_mode)) {
		rc = refuse(-EINVAL, why, why_len, "snapshot descriptor %d is not a regular file", fd);
		goto out_close;
	}
	seals = fcntl(fd, F_GET_SEALS);
	if (seals < 0 || (seals & SNAP_SEALS) != SNAP_SEALS) {
		rc = refuse(-EPERM, why, why_len, "snapshot descriptor %d is not a memfd with all four seals", fd);
		goto out_close;
	}
	if (st.st_size <= 0) {
		rc = refuse(-EINVAL, why, why_len, "snapshot is empty");
		goto out_close;
	}
	if ((unsigned long long)st.st_size > AWORKER_CFG_SNAPSHOT_MAX) {
		rc = refuse(-EFBIG, why, why_len, "snapshot has %lld octets, more than the %u accepted",
			    (long long)st.st_size, AWORKER_CFG_SNAPSHOT_MAX);
		goto out_close;
	}
	size = (size_t)st.st_size;

	buf = talloc_size(ctx, size + 1);
	OSMO_ASSERT(buf);
	/* From offset 0, whatever the (shared) file offset is; it is not changed. */
	n = pread_full(fd, buf, size);
	if (n != (ssize_t)size) {
		talloc_free(buf);
		rc = refuse(-EIO, why, why_len, "snapshot could not be read completely (%zd of %zu octets)", n, size);
		goto out_close;
	}
	buf[size] = '\0';
	close(fd);
	*text = buf;
	*len = size;
	return 0;

out_close:
	close(fd);
	return rc;
}
