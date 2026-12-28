/* Tests of the A-worker's configuration snapshots (aworker_snapshot.h) */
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
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <osmocom/core/talloc.h>
#include <osmocom/core/utils.h>

#include <osmocom/bsc/aworker_cfg_view.h>
#include <osmocom/bsc/aworker_snapshot.h>

#define SEALS	(F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL)
#ifndef MFD_NOEXEC_SEAL
#define MFD_NOEXEC_SEAL	0x0008U
#endif

static void *ctx;
static unsigned int failures;
static const char view[] = "cs7 instance 0\n point-code 0.23.3\n";

#define CHECK(exp) do { \
		if (!(exp)) { \
			printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #exp); \
			failures++; \
		} \
	} while (0)

/* memfd_create(): the errno of the first and second call from now on (0: the real one) */
static int g_err[2], g_calls;
int __real_memfd_create(const char *name, unsigned int flags);
int __wrap_memfd_create(const char *name, unsigned int flags);
int __wrap_memfd_create(const char *name, unsigned int flags)
{
	int err = g_calls < 2 ? g_err[g_calls] : 0;

	CHECK(flags == (MFD_CLOEXEC | MFD_ALLOW_SEALING | (g_calls ? 0 : MFD_NOEXEC_SEAL)));
	g_calls++;
	if (err) {
		errno = err;
		return -1;
	}
	/* an old kernel is the same as no NOEXEC_SEAL */
	return __real_memfd_create(name, flags & (MFD_CLOEXEC | MFD_ALLOW_SEALING));
}

static unsigned int count_fds(void)
{
	unsigned int n = 0;
	struct dirent *de;
	DIR *d = opendir("/proc/self/fd");

	while ((de = readdir(d)))
		n += de->d_name[0] != '.';
	closedir(d);
	return n;
}

static int create(const char *text, size_t len, int err1, int err2, struct aworker_snapshot **s)
{
	g_calls = 0;
	g_err[0] = err1;
	g_err[1] = err2;
	return aworker_snapshot_create(ctx, 3, text, len, s);
}

static void test_create(void)
{
	struct aworker_snapshot *s;
	char p[64], link[128] = "", buf[sizeof(view)];
	char *big = talloc_zero_size(ctx, AWORKER_CFG_SNAPSHOT_MAX + 1);
	unsigned int fds = count_fds();
	int fd;

	printf("a snapshot: a memfd that nobody can change\n");
	OSMO_ASSERT(create(view, strlen(view), 0, 0, &s) == 0 && g_calls == 1);
	snprintf(p, sizeof(p), "/proc/self/fd/%d", s->fd);
	CHECK(readlink(p, link, sizeof(link) - 1) > 0 && !strcmp(link, "/memfd:bsc-aworker-3 (deleted)"));
	CHECK((fcntl(s->fd, F_GET_SEALS) & SEALS) == SEALS && (fcntl(s->fd, F_GETFD) & FD_CLOEXEC));
	fd = open(p, O_RDWR | O_CLOEXEC);
	CHECK(write(s->fd, "X", 1) < 0 && errno == EPERM);
	CHECK(fd < 0 || (pwrite(fd, "X", 1, 0) < 0 && errno == EPERM));
	CHECK(ftruncate(s->fd, 1) < 0 && errno == EPERM);
	CHECK(ftruncate(s->fd, 1000) < 0 && errno == EPERM);
	CHECK(mmap(NULL, 1, PROT_WRITE, MAP_SHARED, s->fd, 0) == MAP_FAILED && errno == EPERM);
	if (fd >= 0)
		close(fd);
	CHECK(s->len == strlen(view) && pread(s->fd, buf, sizeof(buf), 0) == (ssize_t)s->len && !memcmp(buf, view, s->len));
	aworker_snapshot_close(s);
	aworker_snapshot_close(NULL);

	printf("a kernel without MFD_NOEXEC_SEAL: tried again without it; any other error is final\n");
	CHECK(create(view, strlen(view), EINVAL, 0, &s) == 0 && g_calls == 2);
	CHECK((fcntl(s->fd, F_GET_SEALS) & SEALS) == SEALS);
	aworker_snapshot_close(s);
	CHECK(create(view, strlen(view), EINVAL, EINVAL, &s) == -EINVAL && g_calls == 2 && !s);
	CHECK(create(view, strlen(view), EMFILE, 0, &s) == -EMFILE && g_calls == 1 && !s);
	CHECK(create(view, strlen(view), ENOSYS, 0, &s) == -ENOSYS && g_calls == 1 && !s);

	printf("sizes: 1 to AWORKER_CFG_SNAPSHOT_MAX octets\n");
	CHECK(create("", 0, 0, 0, &s) == -EINVAL && !s);
	CHECK(create(big, AWORKER_CFG_SNAPSHOT_MAX + 1, 0, 0, &s) == -EFBIG && !s);
	CHECK(create(big, AWORKER_CFG_SNAPSHOT_MAX, 0, 0, &s) == 0);
	aworker_snapshot_close(s);
	talloc_free(big);
	CHECK(count_fds() == fds);
}

static int own_memfd(const char *text, size_t len, int seals)
{
	int fd = __real_memfd_create("own", MFD_CLOEXEC | MFD_ALLOW_SEALING);

	OSMO_ASSERT(fd > 2 && write(fd, text, len) == (ssize_t)len && fcntl(fd, F_ADD_SEALS, seals) == 0);
	return fd;
}

/* The worker takes fd: result as expected, the contents if 0; fd closed afterwards unless left_open. */
static void take(const char *label, int fd, int ipc_fd, int expect, bool left_open)
{
	char *text, why[256] = "";
	size_t len;
	int rc = aworker_snapshot_read(ctx, fd, ipc_fd, &text, &len, why, sizeof(why));

	printf("  %s: %s\n", label, rc == expect ? rc ? "refused" : "accepted" : "WRONG RESULT");
	CHECK(rc == expect);
	if (rc == 0)
		CHECK(len == strlen(view) && !strcmp(text, view));
	else
		CHECK(!text && why[0]);
	if (fd >= 0)
		CHECK((fcntl(fd, F_GETFD) >= 0) == left_open);
	talloc_free(text);
}

static void test_read(void)
{
	static const int seal[] = { F_SEAL_SHRINK, F_SEAL_GROW, F_SEAL_WRITE, F_SEAL_SEAL };
	char *big = talloc_zero_size(ctx, AWORKER_CFG_SNAPSHOT_MAX + 1), name[] = "/tmp/aworker_snapshot.XXXXXX";
	struct aworker_snapshot *s;
	unsigned int i;
	int fd, pp[2], ipc[2];

	printf("what a worker takes\n");
	OSMO_ASSERT(create(view, strlen(view), 0, 0, &s) == 0);
	OSMO_ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ipc) == 0);
	take("the snapshot", dup(s->fd), ipc[0], 0, false);
	lseek(s->fd, 0, SEEK_END);
	take("the snapshot again, the shared file offset at its end", dup(s->fd), ipc[0], 0, false);
	CHECK(lseek(s->fd, 0, SEEK_CUR) == (off_t)strlen(view));
	take("a memfd without seals", own_memfd(view, strlen(view), 0), ipc[0], -EPERM, false);
	for (i = 0; i < ARRAY_SIZE(seal); i++)
		take("a memfd with three of the four seals", own_memfd(view, strlen(view), SEALS & ~seal[i]), ipc[0], -EPERM, false);
	take("an empty one", own_memfd("", 0, SEALS), ipc[0], -EINVAL, false);
	take("one that is too large", own_memfd(big, AWORKER_CFG_SNAPSHOT_MAX + 1, SEALS), ipc[0], -EFBIG, false);
	fd = mkstemp(name);
	OSMO_ASSERT(fd > 2 && write(fd, view, strlen(view)) == (ssize_t)strlen(view) && unlink(name) == 0);
	take("an unlinked file", fd, ipc[0], -EPERM, false);
	OSMO_ASSERT(pipe2(pp, O_CLOEXEC) == 0);
	take("a pipe", pp[0], ipc[0], -EINVAL, false);
	close(pp[1]);
	take("no descriptor", -1, ipc[0], -EBADF, false);
	fd = dup(s->fd);
	close(fd);
	take("a closed descriptor", fd, ipc[0], -EBADF, false);
	take("standard error: left open", 2, ipc[0], -EINVAL, true);
	take("the IPC socket: left open", ipc[0], ipc[0], -EINVAL, true);
	close(ipc[0]);
	close(ipc[1]);
	aworker_snapshot_close(s);
	talloc_free(big);
}

int main(int argc, char **argv)
{
	ctx = talloc_named_const(NULL, 0, "aworker_snapshot_test");
	setvbuf(stdout, NULL, _IOLBF, 0);
	test_create();
	test_read();
	printf("%s\n", failures ? "FAILED" : "PASSED");
	talloc_free(ctx);
	return failures ? 1 : 0;
}
