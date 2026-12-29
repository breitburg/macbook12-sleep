// SPDX-License-Identifier: GPL-2.0
/*
 * swap_offset.c - Distro-independent physical swapfile resume_offset resolver.
 *
 * Queries FS_IOC_FIEMAP on an ext4/xfs swapfile and prints its starting
 * physical offset on the underlying block device in PAGE_SIZE units, matching
 * Linux's /sys/power/resume_offset and resume_offset= kernel cmdline format
 * without requiring e2fsprogs-extra (filefrag) or Python.
 */

#include <errno.h>
#include <fcntl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	struct {
		struct fiemap fm;
		struct fiemap_extent ext[1];
	} req;
	long page_sz;
	uint64_t phys;
	uint32_t bad_flags;
	int fd;

	if (argc != 2) {
		fprintf(stderr, "usage: %s <swapfile>\n", argv[0]);
		return 2;
	}

	page_sz = sysconf(_SC_PAGESIZE);
	if (page_sz <= 0)
		page_sz = 4096;

	fd = open(argv[1], O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "open(%s): %s\n", argv[1], strerror(errno));
		return 1;
	}

	memset(&req, 0, sizeof(req));
	req.fm.fm_start = 0;
	req.fm.fm_length = (uint64_t)page_sz;
	req.fm.fm_flags = FIEMAP_FLAG_SYNC;
	req.fm.fm_extent_count = 1;

	if (ioctl(fd, FS_IOC_FIEMAP, &req.fm) < 0) {
		fprintf(stderr, "FS_IOC_FIEMAP(%s): %s\n", argv[1], strerror(errno));
		close(fd);
		return 1;
	}
	close(fd);

	if (req.fm.fm_mapped_extents < 1) {
		fprintf(stderr, "%s: no mapped extents (sparse hole at offset 0)\n", argv[1]);
		return 1;
	}

	bad_flags = FIEMAP_EXTENT_UNKNOWN |
		    FIEMAP_EXTENT_UNWRITTEN |
		    FIEMAP_EXTENT_ENCODED |
		    FIEMAP_EXTENT_NOT_ALIGNED |
		    FIEMAP_EXTENT_SHARED;
	if (req.ext[0].fe_flags & bad_flags) {
		fprintf(stderr, "%s: unsuitable extent flags 0x%x for hibernation\n",
			argv[1], req.ext[0].fe_flags);
		return 1;
	}

	if (req.ext[0].fe_logical != 0) {
		fprintf(stderr, "%s: first extent logical offset is %llu, expected 0\n",
			argv[1], (unsigned long long)req.ext[0].fe_logical);
		return 1;
	}

	phys = req.ext[0].fe_physical;
	if ((phys % (uint64_t)page_sz) != 0) {
		fprintf(stderr, "%s: physical byte offset %llu not aligned to page size %ld\n",
			argv[1], (unsigned long long)phys, page_sz);
		return 1;
	}

	printf("%llu\n", (unsigned long long)(phys / (uint64_t)page_sz));
	return 0;
}
