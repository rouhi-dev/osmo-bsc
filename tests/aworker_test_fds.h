/* A-worker tests: close every descriptor from first on, between fork() and exec() of a test's child.
 * close_range() needs glibc >= 2.34 and Linux >= 5.9; the laboratory's Ubuntu 18.04 (glibc 2.27) has neither for sure,
 * so: the system call if the kernel has it (its number is the same on every architecture), else /proc/self/fd. */
#pragma once

#include <dirent.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/syscall.h>

#ifndef SYS_close_range
#define SYS_close_range 436
#endif

static inline void test_close_fds_from(int first)
{
	if (syscall(SYS_close_range, (unsigned int)first, ~0U, 0) == 0)
		return;
	for (;;) {
		int batch[128], n = 0, i;
		struct dirent *de;
		DIR *d = opendir("/proc/self/fd");

		if (!d)
			_exit(97);	/* cannot know which descriptors are open: the test must not go on silently */
		while ((de = readdir(d)) && n < 128) {
			char *end;
			long fd = strtol(de->d_name, &end, 10);
			if (!*end && end != de->d_name && fd >= first && fd != dirfd(d))
				batch[n++] = (int)fd;
		}
		closedir(d);
		if (!n)
			return;
		for (i = 0; i < n; i++)
			close(batch[i]);
	}
}
