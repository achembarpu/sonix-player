#ifndef SONIX_CHILDFDS_H
#define SONIX_CHILDFDS_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <unistd.h>

// Use the kernel directory iterator after fork to avoid inherited libc locks.
static inline bool close_inherited_fds(void) {
	int dir = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dir < 0) {
		return false;
	}
	struct linux_dirent64 {
		uint64_t inode;
		int64_t offset;
		unsigned short length;
		unsigned char type;
		char name[];
	};
	_Alignas(struct linux_dirent64) char buffer[1024];
	long count;
	do {
		count = syscall(SYS_getdents64, dir, buffer, sizeof(buffer));
		if (count < 0 && errno == EINTR) {
			continue;
		}
		for (long i = 0; i < count;) {
			const struct linux_dirent64 *entry = (const void *)(buffer + i);
			int fd = 0;
			const char *digit = entry->name;
			for (; *digit >= '0' && *digit <= '9'; digit++) {
				fd = fd * 10 + (*digit - '0');
			}
			if (!*digit && fd > STDERR_FILENO && fd != dir) {
				close(fd);
			}
			i += entry->length;
		}
	} while (count > 0 || (count < 0 && errno == EINTR));
	close(dir);
	return count == 0;
}

#endif
