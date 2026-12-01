// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/fiemap.h>
#include <linux/fsmap.h>
#include <linux/falloc.h>
#include <linux/msdos_fs.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../kselftest_harness.h"
#include "../freeze/loop_util.h"

#define IMAGE_SIZE (128ULL << 20)
#define SHRINK_SIZE (64ULL << 20)

FIXTURE(fat_shrink) {
	char dir[64];
	char image[96];
	char mountpoint[96];
	char device[32];
	int image_fd;
	int device_fd;
	int mount_fd;
	int loop;
	bool mounted;
	struct fat_boot_sector boot;
	uint32_t data_start;
	uint32_t max_cluster;
};

static int format_volume(const char *path, int bits)
{
	char cmd[160];

	snprintf(cmd, sizeof(cmd), "mkfs.fat -F %d -s %d %s >/dev/null 2>&1",
		 bits, bits == 32 ? 1 : 4, path);
	return system(cmd);
}

FIXTURE_SETUP(fat_shrink)
{
	self->image_fd = -1;
	self->device_fd = -1;
	self->mount_fd = -1;
	self->loop = -1;
	self->mounted = false;
	if (geteuid())
		SKIP(return, "requires root");
	if (system("mkfs.fat --help >/dev/null 2>&1"))
		SKIP(return, "requires mkfs.fat (dosfstools)");
	ASSERT_EQ(0, unshare(CLONE_NEWNS));
	ASSERT_EQ(0, mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL));
	strcpy(self->dir, "/tmp/fat-shrink.XXXXXX");
	ASSERT_NE(NULL, mkdtemp(self->dir));
	snprintf(self->image, sizeof(self->image), "%s/image", self->dir);
	snprintf(self->mountpoint, sizeof(self->mountpoint), "%s/mnt", self->dir);
	ASSERT_EQ(0, mkdir(self->mountpoint, 0700));
	self->image_fd = open(self->image, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	ASSERT_LE(0, self->image_fd);
	ASSERT_EQ(0, ftruncate(self->image_fd, IMAGE_SIZE));
	ASSERT_EQ(0, format_volume(self->image, 32));
	self->loop = loop_bind(self->image_fd);
	if (loop_missing(self->loop))
		SKIP(return, "requires loop devices");
	ASSERT_LE(0, self->loop);
	snprintf(self->device, sizeof(self->device), "/dev/loop%d", self->loop);
	self->device_fd = open(self->device, O_RDWR | O_CLOEXEC);
	ASSERT_LE(0, self->device_fd);
	ASSERT_EQ(sizeof(self->boot), pread(self->device_fd, &self->boot,
					    sizeof(self->boot), 0));
	self->data_start = le16toh(self->boot.reserved) +
		self->boot.fats * le32toh(self->boot.fat32.length);
	self->max_cluster = (IMAGE_SIZE / 512 - self->data_start) /
		self->boot.sec_per_clus + FAT_START_ENT;
}

FIXTURE_TEARDOWN(fat_shrink)
{
	if (self->mount_fd >= 0)
		close(self->mount_fd);
	if (self->mounted)
		umount2(self->mountpoint, MNT_DETACH);
	if (self->device_fd >= 0)
		close(self->device_fd);
	if (self->loop >= 0)
		loop_clear(self->loop);
	if (self->image_fd >= 0)
		close(self->image_fd);
	if (self->dir[0]) {
		unlink(self->image);
		rmdir(self->mountpoint);
		rmdir(self->dir);
	}
}

static void mount_volume(struct __test_metadata *_metadata,
			 struct _test_data_fat_shrink *self, unsigned long flags)
{
	ASSERT_EQ(0, mount(self->device, self->mountpoint, "vfat", flags, NULL));
	self->mounted = true;
	self->mount_fd = open(self->mountpoint, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, self->mount_fd);
}

static void set_fat_entry(struct __test_metadata *_metadata,
			  struct _test_data_fat_shrink *self, unsigned int fat,
			  uint32_t cluster, uint32_t value)
{
	off_t offset = (le16toh(self->boot.reserved) +
			(uint64_t)fat * le32toh(self->boot.fat32.length)) * 512;
	uint32_t entry = htole32(value);

	ASSERT_EQ(sizeof(entry), pwrite(self->device_fd, &entry, sizeof(entry),
					offset + cluster * sizeof(entry)));
	ASSERT_EQ(0, fsync(self->device_fd));
}

static int change_volume(int fd, uint64_t old_start, uint64_t old_size,
			 uint64_t new_start, uint64_t new_size, uint64_t flags)
{
	struct fat_volume_change change = {
		.old_start = old_start,
		.old_size = old_size,
		.new_start = new_start,
		.new_size = new_size,
		.flags = flags,
	};

	return ioctl(fd, FAT_IOCTL_CHANGE_VOLUME, &change);
}

static int shrink_to(int fd, uint64_t size, uint64_t flags)
{
	struct fat_volume_geometry current;

	if (ioctl(fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &current))
		return -1;
	return change_volume(fd, current.start, current.size, current.start, size, flags);
}

static void expect_error(struct __test_metadata *_metadata,
			 struct _test_data_fat_shrink *self, uint64_t size, int error)
{
	struct statfs before, after;
	struct fat_boot_sector boot;

	ASSERT_EQ(0, fstatfs(self->mount_fd, &before));
	errno = 0;
	ASSERT_EQ(-1, change_volume(self->mount_fd, 0, IMAGE_SIZE, 0, size, 0));
	ASSERT_EQ(error, errno);
	ASSERT_EQ(0, fstatfs(self->mount_fd, &after));
	ASSERT_EQ(before.f_blocks, after.f_blocks);
	ASSERT_EQ(sizeof(boot), pread(self->device_fd, &boot, sizeof(boot), 0));
	ASSERT_EQ(self->boot.total_sect, boot.total_sect);
}

TEST_F(fat_shrink, persist_and_truncate)
{
	struct fat_boot_sector boot, backup;
	struct fat_boot_fsinfo info;
	struct statfs stat;
	uint64_t size = SHRINK_SIZE;
	char buf[16] = {};
	int fd;

	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "data", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	ASSERT_EQ(8, write(fd, "contents", 8));
	ASSERT_EQ(0, shrink_to(self->mount_fd, size, 0));
	ASSERT_EQ(0, fstatfs(self->mount_fd, &stat));
	ASSERT_EQ((size / 512 - self->data_start) / self->boot.sec_per_clus,
		  stat.f_blocks);
	ASSERT_EQ(sizeof(boot), pread(self->device_fd, &boot, sizeof(boot), 0));
	ASSERT_EQ(size / 512, le32toh(boot.total_sect));
	ASSERT_EQ(sizeof(backup), pread(self->device_fd, &backup, sizeof(backup),
					le16toh(boot.fat32.backup_boot) * 512));
	ASSERT_EQ(boot.total_sect, backup.total_sect);
	ASSERT_EQ(sizeof(info), pread(self->device_fd, &info, sizeof(info),
				      le16toh(boot.fat32.info_sector) * 512));
	ASSERT_EQ(stat.f_bfree, le32toh(info.free_clusters));
	ASSERT_EQ(sizeof(info), pread(self->device_fd, &info, sizeof(info),
				      (le16toh(boot.fat32.backup_boot) +
				      le16toh(boot.fat32.info_sector)) * 512));
	ASSERT_EQ(stat.f_bfree, le32toh(info.free_clusters));
	ASSERT_EQ(8, pread(fd, buf, sizeof(buf), 0));
	ASSERT_STREQ("contents", buf);
	ASSERT_EQ(1, pwrite(fd, "!", 1, 8));
	close(fd);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;
	ASSERT_EQ(0, ftruncate(self->image_fd, size));
	ASSERT_EQ(0, ioctl(self->device_fd, LOOP_SET_CAPACITY, 0));
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "data", O_RDONLY);
	ASSERT_LE(0, fd);
	memset(buf, 0, sizeof(buf));
	ASSERT_EQ(9, read(fd, buf, sizeof(buf)));
	ASSERT_STREQ("contents!", buf);
	close(fd);
	ASSERT_EQ(0, fstatfs(self->mount_fd, &stat));
	ASSERT_EQ((size / 512 - self->data_start) / self->boot.sec_per_clus,
		  stat.f_blocks);
}

TEST_F(fat_shrink, allocated_tail)
{
	set_fat_entry(_metadata, self, 0, self->max_cluster - 1, EOF_FAT32);
	set_fat_entry(_metadata, self, 1, self->max_cluster - 1, EOF_FAT32);
	mount_volume(_metadata, self, 0);
	expect_error(_metadata, self, SHRINK_SIZE, EBUSY);
}

TEST_F(fat_shrink, allocated_tail_in_secondary_fat)
{
	set_fat_entry(_metadata, self, 1, self->max_cluster - 1, EOF_FAT32);
	mount_volume(_metadata, self, 0);
	expect_error(_metadata, self, SHRINK_SIZE, EBUSY);
}

TEST_F(fat_shrink, bad_tail_cluster)
{
	set_fat_entry(_metadata, self, 0, self->max_cluster - 1, BAD_FAT32);
	mount_volume(_metadata, self, 0);
	expect_error(_metadata, self, SHRINK_SIZE, EBUSY);
}

TEST_F(fat_shrink, reference_into_free_tail)
{
	set_fat_entry(_metadata, self, 0, 3, self->max_cluster - 1);
	mount_volume(_metadata, self, 0);
	expect_error(_metadata, self, SHRINK_SIZE, EUCLEAN);
}

TEST_F(fat_shrink, invalid_sizes)
{
	uint64_t minimum = (self->data_start +
		(uint64_t)MAX_FAT16 * self->boot.sec_per_clus) * 512;

	mount_volume(_metadata, self, 0);
	expect_error(_metadata, self, 0, EINVAL);
	expect_error(_metadata, self, SHRINK_SIZE + 1, EINVAL);
	expect_error(_metadata, self, IMAGE_SIZE + 512, ENOSPC);
	expect_error(_metadata, self, minimum, EINVAL);
	expect_error(_metadata, self, UINT64_MAX - 511, EINVAL);
}

TEST_F(fat_shrink, unchanged_size)
{
	uint64_t size = IMAGE_SIZE;

	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, shrink_to(self->mount_fd, size, 0));
}

TEST_F(fat_shrink, grow_volume)
{
	struct fat_volume_geometry geometry;
	struct statfs before, after;
	struct fat_move_clusters move = {
		.dest_cluster = self->max_cluster - 1,
		.count = 1,
	};
	uint64_t too_large = IMAGE_SIZE + (1ULL << 20);
	char byte;
	int fd;

	ASSERT_EQ(0, ftruncate(self->image_fd, too_large));
	ASSERT_EQ(0, ioctl(self->device_fd, LOOP_SET_CAPACITY, 0));
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, shrink_to(self->mount_fd, SHRINK_SIZE, 0));
	fd = openat(self->mount_fd, "preserved", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	ASSERT_EQ(1, write(fd, "g", 1));
	ASSERT_EQ(0, fstatfs(self->mount_fd, &before));
	ASSERT_EQ(-1, change_volume(self->mount_fd, 0, SHRINK_SIZE, 0, IMAGE_SIZE,
				    FAT_VOLUME_CHANGE_RELOCATE_TAIL));
	ASSERT_EQ(EINVAL, errno);
	ASSERT_EQ(-1, change_volume(self->mount_fd, 0, SHRINK_SIZE, 0, too_large + 512, 0));
	ASSERT_EQ(ENOSPC, errno);
	ASSERT_EQ(0, change_volume(self->mount_fd, 0, SHRINK_SIZE, 0, IMAGE_SIZE, 0));
	ASSERT_EQ(0, change_volume(self->mount_fd, 0, SHRINK_SIZE, 0, IMAGE_SIZE, 0));
	ASSERT_EQ(0, fstatfs(self->mount_fd, &after));
	ASSERT_EQ((IMAGE_SIZE - SHRINK_SIZE) / 512, after.f_bfree - before.f_bfree);
	ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(0, geometry.start);
	ASSERT_EQ(IMAGE_SIZE, geometry.size);
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_MOVE_CLUSTERS, &move));
	ASSERT_EQ(1, pread(fd, &byte, 1, 0));
	ASSERT_EQ('g', byte);
	close(fd);
}

TEST_F_TIMEOUT(fat_shrink, grow_fat_tables, 90)
{
	struct fat_boot_sector boot;
	struct fat_volume_geometry geometry;
	uint64_t size = IMAGE_SIZE + (256ULL << 10);
	struct statfs before, after;
	struct stat st, found;
	char *map, byte;
	int dir, fd;

	ASSERT_EQ(0, ftruncate(self->image_fd, size));
	ASSERT_EQ(0, ioctl(self->device_fd, LOOP_SET_CAPACITY, 0));
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, mkdirat(self->mount_fd, "long directory name", 0700));
	dir = openat(self->mount_fd, "long directory name", O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, dir);
	fd = openat(dir, "long file name", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, ftruncate(fd, 4096));
	map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ASSERT_NE(MAP_FAILED, map);
	map[0] = 'a';
	ASSERT_EQ(0, msync(map, 4096, MS_SYNC));
	ASSERT_EQ(0, fstat(fd, &st));
	ASSERT_EQ(0, fstatfs(fd, &before));

	ASSERT_EQ(0, change_volume(self->mount_fd, 0, IMAGE_SIZE, 0, size, 0));
	ASSERT_EQ(0, change_volume(self->mount_fd, 0, IMAGE_SIZE, 0, size, 0));
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(0, geometry.start);
	ASSERT_EQ(size, geometry.size);
	ASSERT_EQ(0, fstatfs(fd, &after));
	ASSERT_GT(after.f_blocks, before.f_blocks);
	ASSERT_EQ(sizeof(boot), pread(self->device_fd, &boot, sizeof(boot), 0));
	ASSERT_GT(le32toh(boot.fat32.length), le32toh(self->boot.fat32.length));
	ASSERT_EQ(0, fstatat(dir, "long file name", &found, 0));
	ASSERT_EQ(st.st_ino, found.st_ino);
	ASSERT_EQ('a', map[0]);
	map[0] = 'b';
	ASSERT_EQ(0, msync(map, 4096, MS_SYNC));
	ASSERT_EQ(1, pread(fd, &byte, 1, 0));
	ASSERT_EQ('b', byte);
	ASSERT_EQ(0, munmap(map, 4096));
	close(fd);
	close(dir);
}

TEST_F_TIMEOUT(fat_shrink, grow_fat_tables_at_offset, 90)
{
	struct fat_boot_sector boot, grown;
	struct fat_volume_geometry geometry;
	uint64_t start = 512ULL << 20;
	uint64_t old_size, new_size;
	char cmd[160], data[4096], got[4096];
	int fd;

	ASSERT_EQ(0, ftruncate(self->image_fd, start));
	ASSERT_EQ(0, ioctl(self->device_fd, LOOP_SET_CAPACITY, 0));
	snprintf(cmd, sizeof(cmd),
		 "mkfs.fat -F 32 -s 1 -S 4096 %s >/dev/null 2>&1", self->device);
	ASSERT_EQ(0, system(cmd));
	ASSERT_EQ(sizeof(boot), pread(self->device_fd, &boot, sizeof(boot), 0));
	old_size = (uint64_t)le32toh(boot.total_sect) * 4096;
	new_size = old_size + (8ULL << 20);
	ASSERT_EQ(0, ftruncate(self->image_fd, start + new_size));
	ASSERT_EQ(0, ioctl(self->device_fd, LOOP_SET_CAPACITY, 0));
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "large sectors", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	memset(data, 0x5c, sizeof(data));
	ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
	ASSERT_EQ(0, change_volume(self->mount_fd, 0, old_size, start, old_size, 0));
	ASSERT_EQ(0, change_volume(self->mount_fd, start, old_size, start, new_size, 0));
	ASSERT_EQ(sizeof(got), pread(fd, got, sizeof(got), 0));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	close(fd);
	ASSERT_EQ(sizeof(grown), pread(self->device_fd, &grown, sizeof(grown), start));
	ASSERT_GT(le32toh(grown.fat32.length), le32toh(boot.fat32.length));

	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(start, geometry.start);
	ASSERT_EQ(new_size, geometry.size);
	fd = openat(self->mount_fd, "large sectors", O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(sizeof(got), read(fd, got, sizeof(got)));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	close(fd);
}

TEST_F(fat_shrink, volume_change_geometry)
{
	struct fat_volume_geometry geometry;
	uint64_t size = SHRINK_SIZE + 512;

	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(0, geometry.start);
	ASSERT_EQ(IMAGE_SIZE, geometry.size);
	ASSERT_EQ(-1, change_volume(self->mount_fd, 0, IMAGE_SIZE, 0, size, 1ULL << 63));
	ASSERT_EQ(EINVAL, errno);
	ASSERT_EQ(-1, change_volume(self->mount_fd, 0, IMAGE_SIZE - 512, 0, size, 0));
	ASSERT_EQ(ESTALE, errno);
	ASSERT_EQ(0, change_volume(self->mount_fd, 0, IMAGE_SIZE, 0, size, 0));
	ASSERT_EQ(0, change_volume(self->mount_fd, 0, IMAGE_SIZE, 0, size, 0));
	ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(0, geometry.start);
	ASSERT_EQ(size, geometry.size);
}

TEST_F(fat_shrink, readonly_mount)
{
	mount_volume(_metadata, self, MS_RDONLY);
	expect_error(_metadata, self, SHRINK_SIZE, EROFS);
}

TEST_F(fat_shrink, unprivileged)
{
	uint64_t size = SHRINK_SIZE;
	pid_t pid;
	int status;

	mount_volume(_metadata, self, 0);
	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid) {
		if (setuid(65534))
			_exit(1);
		_exit(shrink_to(self->mount_fd, size, 0) == -1 &&
		      errno == EPERM ? 0 : 1);
	}
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(0, WEXITSTATUS(status));
}

TEST_F(fat_shrink, fat16_unsupported)
{
	ASSERT_EQ(0, format_volume(self->device, 16));
	ASSERT_EQ(sizeof(self->boot), pread(self->device_fd, &self->boot,
					    sizeof(self->boot), 0));
	mount_volume(_metadata, self, 0);
	expect_error(_metadata, self, SHRINK_SIZE, EOPNOTSUPP);
}

TEST_F(fat_shrink, concurrent_writer)
{
	uint64_t size = SHRINK_SIZE;
	char buffer[4096] = {};
	int fd, pipefd[2], status;
	pid_t pid;

	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "writer", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	ASSERT_EQ(sizeof(buffer), write(fd, buffer, sizeof(buffer)));
	ASSERT_EQ(0, pipe(pipefd));
	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid) {
		close(pipefd[0]);
		if (write(pipefd[1], "r", 1) != 1)
			_exit(1);
		for (int i = 0; i < 256; i++) {
			if (pwrite(fd, buffer, sizeof(buffer), 0) != sizeof(buffer) ||
			    fsync(fd))
				_exit(1);
		}
		_exit(0);
	}
	close(pipefd[1]);
	ASSERT_EQ(1, read(pipefd[0], buffer, 1));
	close(pipefd[0]);
	ASSERT_EQ(0, shrink_to(self->mount_fd, size, 0));
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(0, WEXITSTATUS(status));
	close(fd);
}

TEST_F(fat_shrink, allocator_respects_new_end)
{
	char buffer[65536] = {};
	uint64_t size = SHRINK_SIZE, written = 0;
	struct statfs stat;
	ssize_t ret;
	int fd;

	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, shrink_to(self->mount_fd, size, 0));
	fd = openat(self->mount_fd, "fill", O_CREAT | O_WRONLY, 0600);
	ASSERT_LE(0, fd);
	while ((ret = write(fd, buffer, sizeof(buffer))) > 0)
		written += ret;
	ASSERT_EQ(-1, ret);
	ASSERT_EQ(ENOSPC, errno);
	ASSERT_GT(written, SHRINK_SIZE / 2);
	ASSERT_LT(written, SHRINK_SIZE);
	ASSERT_EQ(0, fstatfs(self->mount_fd, &stat));
	/* Buffered writes may need more than one free cluster at a time. */
	ASSERT_LT(stat.f_bfree * stat.f_bsize, sizeof(buffer));
	close(fd);
}

static void allocate_at_tail(struct __test_metadata *_metadata,
			     struct _test_data_fat_shrink *self)
{
	uint32_t next = htole32(self->max_cluster - 2);
	off_t offset = le16toh(self->boot.fat32.info_sector) * 512 +
		offsetof(struct fat_boot_fsinfo, next_cluster);

	ASSERT_EQ(sizeof(next), pwrite(self->device_fd, &next, sizeof(next), offset));
	ASSERT_EQ(0, fsync(self->device_fd));
}

TEST_F(fat_shrink, preallocated_tail)
{
	struct stat st;
	int fd;

	allocate_at_tail(_metadata, self);
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "prealloc", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, fallocate(fd, FALLOC_FL_KEEP_SIZE, 0, 512));
	ASSERT_EQ(0, fstat(fd, &st));
	ASSERT_EQ(0, st.st_size);
	expect_error(_metadata, self, SHRINK_SIZE, EBUSY);
	close(fd);
}

TEST_F(fat_shrink, open_unlinked_tail)
{
	uint64_t size = SHRINK_SIZE;
	int fd;

	allocate_at_tail(_metadata, self);
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "unlinked", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	ASSERT_EQ(1, write(fd, "x", 1));
	ASSERT_EQ(0, unlinkat(self->mount_fd, "unlinked", 0));
	expect_error(_metadata, self, size, EBUSY);
	close(fd);
	ASSERT_EQ(0, shrink_to(self->mount_fd, size, 0));
}

TEST_F(fat_shrink, repeated_shrinks_on_file)
{
	struct fat_boot_sector boot;
	uint64_t old_size = IMAGE_SIZE;
	int fd;

	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "file", O_CREAT | O_RDONLY, 0600);
	ASSERT_LE(0, fd);
	for (uint64_t size = 96ULL << 20; size >= SHRINK_SIZE; size -= 16ULL << 20) {
		ASSERT_EQ(0, change_volume(fd, 0, old_size, 0, size, 0));
		ASSERT_EQ(sizeof(boot), pread(self->device_fd, &boot, sizeof(boot), 0));
		ASSERT_EQ(size / 512, le32toh(boot.total_sect));
		ASSERT_EQ(0, change_volume(fd, 0, old_size, 0, size, 0));
		old_size = size;
	}
	close(fd);
}

TEST_F(fat_shrink, malformed_backup)
{
	uint16_t reserved = htole16(1);
	off_t offset = le16toh(self->boot.fat32.backup_boot) * 512 +
		offsetof(struct fat_boot_sector, reserved);

	ASSERT_EQ(sizeof(reserved), pwrite(self->device_fd, &reserved,
					   sizeof(reserved), offset));
	ASSERT_EQ(0, fsync(self->device_fd));
	mount_volume(_metadata, self, 0);
	expect_error(_metadata, self, SHRINK_SIZE, EINVAL);
}

TEST_F(fat_shrink, no_backup)
{
	uint16_t backup = 0;
	uint64_t size = SHRINK_SIZE;

	ASSERT_EQ(sizeof(backup), pwrite(self->device_fd, &backup, sizeof(backup),
					 offsetof(struct fat_boot_sector, fat32.backup_boot)));
	ASSERT_EQ(0, fsync(self->device_fd));
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, shrink_to(self->mount_fd, size, 0));
}

TEST_F(fat_shrink, large_logical_sectors)
{
	struct fat_boot_sector boot, backup;
	uint64_t size = 384ULL << 20;
	struct statfs stat;
	char cmd[160];

	ASSERT_EQ(0, ftruncate(self->image_fd, 512ULL << 20));
	ASSERT_EQ(0, ioctl(self->device_fd, LOOP_SET_CAPACITY, 0));
	snprintf(cmd, sizeof(cmd),
		 "mkfs.fat -F 32 -s 1 -S 4096 %s >/dev/null 2>&1", self->device);
	ASSERT_EQ(0, system(cmd));
	ASSERT_EQ(sizeof(boot), pread(self->device_fd, &boot, sizeof(boot), 0));
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, shrink_to(self->mount_fd, size, 0));
	ASSERT_EQ(sizeof(boot), pread(self->device_fd, &boot, sizeof(boot), 0));
	ASSERT_EQ(size / 4096, le32toh(boot.total_sect));
	ASSERT_EQ(sizeof(backup), pread(self->device_fd, &backup, sizeof(backup),
					le16toh(boot.fat32.backup_boot) * 4096));
	ASSERT_EQ(boot.total_sect, backup.total_sect);
	ASSERT_EQ(0, fstatfs(self->mount_fd, &stat));
	ASSERT_EQ(size / 4096 - le16toh(boot.reserved) -
		  boot.fats * le32toh(boot.fat32.length), stat.f_blocks);
}

static void move_shrink(struct __test_metadata *_metadata,
			struct _test_data_fat_shrink *self)
{
	uint64_t size = SHRINK_SIZE;
	struct fat_boot_fsinfo info;

	ASSERT_EQ(0, shrink_to(self->mount_fd, size, FAT_VOLUME_CHANGE_RELOCATE_TAIL));
	ASSERT_EQ(sizeof(info), pread(self->device_fd, &info, sizeof(info),
				      le16toh(self->boot.fat32.info_sector) * 512));
	for (unsigned int i = 0; i < ARRAY_SIZE(info.reserved1); i++)
		ASSERT_EQ(0, info.reserved1[i]);
}

TEST_F(fat_shrink, relocate_file_and_mmap)
{
	uint32_t next = htole32(self->max_cluster - 3);
	char data[1536], got[1536], *mapped, *private;
	struct stat before, after;
	int fd;

	ASSERT_EQ(sizeof(next), pwrite(self->device_fd, &next, sizeof(next),
				       le16toh(self->boot.fat32.info_sector) * 512 +
				       offsetof(struct fat_boot_fsinfo, next_cluster)));
	ASSERT_EQ(0, fsync(self->device_fd));
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "mapped long filename", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	memset(data, 0xa5, sizeof(data));
	ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
	ASSERT_EQ(0, fstat(fd, &before));
	mapped = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ASSERT_NE(MAP_FAILED, mapped);
	ASSERT_EQ(0, memcmp(mapped, data, sizeof(data)));
	private = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	ASSERT_NE(MAP_FAILED, private);
	private[35] = 0x17;
	move_shrink(_metadata, self);
	ASSERT_EQ(0x17, private[35]);
	ASSERT_EQ(0, munmap(private, 4096));
	ASSERT_EQ(0, fstat(fd, &after));
	ASSERT_EQ(before.st_ino, after.st_ino);
	ASSERT_EQ(0, memcmp(mapped, data, sizeof(data)));
	mapped[33] = 0x42;
	data[33] = 0x42;
	ASSERT_EQ(0, msync(mapped, 4096, MS_SYNC));
	ASSERT_EQ(sizeof(got), pread(fd, got, sizeof(got), 0));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	ASSERT_EQ(0, munmap(mapped, 4096));
	close(fd);
}

TEST_F(fat_shrink, relocate_directory)
{
	struct stat before, after;
	char data[512], got[512];
	int dir, fd;

	allocate_at_tail(_metadata, self);
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, mkdirat(self->mount_fd, "directory", 0700));
	dir = openat(self->mount_fd, "directory", O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, dir);
	fd = openat(dir, "child long filename", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	memset(data, 0x37, sizeof(data));
	ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
	ASSERT_EQ(0, fstat(fd, &before));
	move_shrink(_metadata, self);
	ASSERT_EQ(0, fstatat(dir, "child long filename", &after, 0));
	ASSERT_EQ(before.st_ino, after.st_ino);
	memset(data, 0x63, sizeof(data));
	ASSERT_EQ(sizeof(data), pwrite(fd, data, sizeof(data), 0));
	ASSERT_EQ(0, fsync(fd));
	ASSERT_EQ(sizeof(got), pread(fd, got, sizeof(got), 0));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	ASSERT_EQ(0, renameat(dir, "child long filename", dir, "renamed"));
	ASSERT_EQ(0, unlinkat(dir, "renamed", 0));
	close(fd);
	close(dir);
	ASSERT_EQ(0, unlinkat(self->mount_fd, "directory", AT_REMOVEDIR));
}

TEST_F(fat_shrink, relocate_directory_continuation)
{
	struct stat before[40], after;
	char name[32];
	int fd;

	allocate_at_tail(_metadata, self);
	mount_volume(_metadata, self, 0);
	for (unsigned int i = 0; i < 40; i++) {
		snprintf(name, sizeof(name), "entry-%u", i);
		fd = openat(self->mount_fd, name, O_CREAT | O_RDWR, 0600);
		ASSERT_LE(0, fd);
		ASSERT_EQ(0, fstat(fd, &before[i]));
		close(fd);
	}
	move_shrink(_metadata, self);
	for (unsigned int i = 0; i < 40; i++) {
		snprintf(name, sizeof(name), "entry-%u", i);
		fd = openat(self->mount_fd, name, O_RDWR);
		ASSERT_LE(0, fd);
		ASSERT_EQ(0, fstat(fd, &after));
		ASSERT_EQ(before[i].st_ino, after.st_ino);
		ASSERT_EQ(1, write(fd, "x", 1));
		ASSERT_EQ(0, fsync(fd));
		close(fd);
	}
}

TEST_F(fat_shrink, relocate_root)
{
	struct fat_boot_sector boot;
	uint32_t root = htole32(self->max_cluster - 1);
	char data[512], got[512];
	off_t old = (off_t)self->data_start * 512;
	off_t dest = old + (self->max_cluster - 3ULL) * 512;
	int fd;

	ASSERT_EQ(sizeof(data), pread(self->device_fd, data, sizeof(data), old));
	ASSERT_EQ(sizeof(data), pwrite(self->device_fd, data, sizeof(data), dest));
	for (int copy = 0; copy < 2; copy++) {
		set_fat_entry(_metadata, self, copy, 2, 0);
		set_fat_entry(_metadata, self, copy, self->max_cluster - 1, EOF_FAT32);
	}
	ASSERT_EQ(sizeof(root), pwrite(self->device_fd, &root, sizeof(root),
				       offsetof(struct fat_boot_sector, fat32.root_cluster)));
	ASSERT_EQ(sizeof(root), pwrite(self->device_fd, &root, sizeof(root),
				       le16toh(self->boot.fat32.backup_boot) * 512 +
				       offsetof(struct fat_boot_sector, fat32.root_cluster)));
	ASSERT_EQ(0, fsync(self->device_fd));
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "root child", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	memset(data, 0x35, sizeof(data));
	ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
	move_shrink(_metadata, self);
	ASSERT_EQ(sizeof(boot), pread(self->device_fd, &boot, sizeof(boot), 0));
	ASSERT_EQ(2, le32toh(boot.fat32.root_cluster));
	ASSERT_EQ(sizeof(got), pread(fd, got, sizeof(got), 0));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	ASSERT_EQ(1, pwrite(fd, "y", 1, 0));
	ASSERT_EQ(0, fsync(fd));
	close(fd);
}

TEST_F(fat_shrink, relocate_open_unlinked)
{
	char data[512], got[512];
	int fd;

	allocate_at_tail(_metadata, self);
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "unlinked", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	memset(data, 0x73, sizeof(data));
	ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
	ASSERT_EQ(0, unlinkat(self->mount_fd, "unlinked", 0));
	move_shrink(_metadata, self);
	ASSERT_EQ(sizeof(got), pread(fd, got, sizeof(got), 0));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	ASSERT_EQ(1, pwrite(fd, "z", 1, 0));
	close(fd);
}

TEST_F(fat_shrink, relocate_preallocation)
{
	struct stat st;
	int fd;

	allocate_at_tail(_metadata, self);
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "prealloc", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, fallocate(fd, FALLOC_FL_KEEP_SIZE, 0, 512));
	move_shrink(_metadata, self);
	ASSERT_EQ(0, fstat(fd, &st));
	ASSERT_EQ(0, st.st_size);
	ASSERT_EQ(1, st.st_blocks);
	ASSERT_EQ(1, write(fd, "x", 1));
	ASSERT_EQ(0, fsync(fd));
	close(fd);
}

TEST_F(fat_shrink, relocate_after_raw_read)
{
	char old[512], latest[512], got[512];
	off_t source = (self->data_start + (self->max_cluster - 3ULL)) * 512;
	int fd;

	allocate_at_tail(_metadata, self);
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "updated", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	memset(old, 0x15, sizeof(old));
	memset(latest, 0x29, sizeof(latest));
	ASSERT_EQ(sizeof(old), write(fd, old, sizeof(old)));
	ASSERT_EQ(0, fsync(fd));
	ASSERT_EQ(sizeof(got), pread(self->device_fd, got, sizeof(got), source));
	ASSERT_EQ(0, memcmp(got, old, sizeof(old)));
	ASSERT_EQ(sizeof(latest), pwrite(fd, latest, sizeof(latest), 0));
	ASSERT_EQ(0, fsync(fd));
	move_shrink(_metadata, self);
	ASSERT_EQ(sizeof(got), pread(fd, got, sizeof(got), 0));
	ASSERT_EQ(0, memcmp(got, latest, sizeof(got)));
	close(fd);
}

TEST_F(fat_shrink, relocate_large_sectors)
{
	struct fat_boot_sector boot;
	uint64_t size = 384ULL << 20;
	uint32_t data_start, last, next;
	char data[4096], got[4096], cmd[160];
	int fd;

	ASSERT_EQ(0, ftruncate(self->image_fd, 512ULL << 20));
	ASSERT_EQ(0, ioctl(self->device_fd, LOOP_SET_CAPACITY, 0));
	snprintf(cmd, sizeof(cmd),
		 "mkfs.fat -F 32 -s 1 -S 4096 %s >/dev/null 2>&1", self->device);
	ASSERT_EQ(0, system(cmd));
	ASSERT_EQ(sizeof(boot), pread(self->device_fd, &boot, sizeof(boot), 0));
	data_start = le16toh(boot.reserved) + boot.fats * le32toh(boot.fat32.length);
	last = le32toh(boot.total_sect) - data_start + 1;
	next = htole32(last - 1);
	ASSERT_EQ(4, pwrite(self->device_fd, &next, 4,
			    le16toh(boot.fat32.info_sector) * 4096 +
			    offsetof(struct fat_boot_fsinfo, next_cluster)));
	ASSERT_EQ(0, fsync(self->device_fd));
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "large sectors", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	memset(data, 0x71, sizeof(data));
	ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
	ASSERT_EQ(0, shrink_to(self->mount_fd, size, FAT_VOLUME_CHANGE_RELOCATE_TAIL));
	ASSERT_EQ(sizeof(got), pread(fd, got, sizeof(got), 0));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	close(fd);
}

TEST_F(fat_shrink, relocate_with_readers)
{
	char data[512], got[512], *mapped;
	int fd, output, ready[2], status;
	pid_t child;

	allocate_at_tail(_metadata, self);
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "reader", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	memset(data, 0x68, sizeof(data));
	ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
	output = openat(self->mount_fd, "output", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, output);
	ASSERT_EQ(0, ftruncate(output, 4096));
	mapped = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, output, 0);
	ASSERT_NE(MAP_FAILED, mapped);
	ASSERT_EQ(0, pipe(ready));
	child = fork();
	ASSERT_LE(0, child);
	if (!child) {
		struct stat st;
		char name[32];

		close(ready[0]);
		if (write(ready[1], "r", 1) != 1)
			_exit(1);
		for (unsigned int i = 0; i < 1000; i++) {
			if (madvise(mapped, 4096, MADV_DONTNEED) ||
			    pread(fd, mapped, sizeof(data), 0) != sizeof(data) ||
			    memcmp(data, mapped, sizeof(data)))
				_exit(1);
			if (madvise(mapped, 4096, MADV_DONTNEED) ||
			    lseek(self->mount_fd, 0, SEEK_SET) ||
			    syscall(SYS_getdents64, self->mount_fd, mapped, 4096) <= 0)
				_exit(1);
			snprintf(name, sizeof(name), "missing-%u", i);
			if (!fstatat(self->mount_fd, name, &st, 0) || errno != ENOENT)
				_exit(1);
		}
		_exit(0);
	}
	close(ready[1]);
	ASSERT_EQ(1, read(ready[0], got, 1));
	close(ready[0]);
	move_shrink(_metadata, self);
	ASSERT_EQ(child, waitpid(child, &status, 0));
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(0, WEXITSTATUS(status));
	ASSERT_EQ(0, munmap(mapped, 4096));
	close(output);
	close(fd);
}

TEST_F(fat_shrink, relocate_direct_read)
{
	char data[512];
	void *got;
	int fd;

	allocate_at_tail(_metadata, self);
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "direct", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	memset(data, 0x34, sizeof(data));
	ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
	ASSERT_EQ(0, fsync(fd));
	close(fd);
	fd = openat(self->mount_fd, "direct", O_RDONLY | O_DIRECT);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, posix_memalign(&got, 4096, 4096));
	ASSERT_EQ(sizeof(data), pread(fd, got, sizeof(data), 0));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	move_shrink(_metadata, self);
	ASSERT_EQ(sizeof(data), pread(fd, got, sizeof(data), 0));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	free(got);
	close(fd);
}

TEST_F(fat_shrink, relocate_readdir)
{
	struct __fat_dirent entries[2];
	struct dirent *entry;
	bool found = false;
	DIR *dir;
	int fd;

	allocate_at_tail(_metadata, self);
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, mkdirat(self->mount_fd, "listing", 0700));
	fd = openat(self->mount_fd, "listing/a long filename", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	ASSERT_EQ(1, write(fd, "a", 1));
	close(fd);
	move_shrink(_metadata, self);
	fd = openat(self->mount_fd, "listing", O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, fd);
	for (unsigned int i = 0; i < 4; i++) {
		memset(entries, 0, sizeof(entries));
		ASSERT_LE(0, ioctl(fd, VFAT_IOCTL_READDIR_BOTH, entries));
		if (entries[1].d_reclen) {
			ASSERT_STREQ("a long filename", entries[1].d_name);
			ASSERT_GT(entries[0].d_reclen, 0);
			found = true;
		}
	}
	ASSERT_TRUE(found);
	ASSERT_EQ(0, lseek(fd, 0, SEEK_SET));
	dir = fdopendir(fd);
	ASSERT_NE(NULL, dir);
	found = false;
	while ((entry = readdir(dir)))
		if (!strcmp(entry->d_name, "a long filename"))
			found = true;
	ASSERT_TRUE(found);
	closedir(dir);
}

TEST_F(fat_shrink, relocate_partial_read)
{
	char data[8192], *output;
	int fd;

	allocate_at_tail(_metadata, self);
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "partial", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	memset(data, 0x28, sizeof(data));
	ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
	move_shrink(_metadata, self);
	output = mmap(NULL, 8192, PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(MAP_FAILED, output);
	ASSERT_EQ(0, mprotect(output + 4096, 4096, PROT_NONE));
	ASSERT_EQ(0, lseek(fd, 0, SEEK_SET));
	ASSERT_EQ(4096, read(fd, output, sizeof(data)));
	ASSERT_EQ(4096, lseek(fd, 0, SEEK_CUR));
	ASSERT_EQ(0, memcmp(data, output, 4096));
	ASSERT_EQ(0, munmap(output, 8192));
	close(fd);
}

TEST_F(fat_shrink, relocate_no_space)
{
	uint32_t limit = (SHRINK_SIZE / 512 - self->data_start) + FAT_START_ENT;
	uint64_t size = SHRINK_SIZE;
	uint32_t *fat;
	size_t bytes = limit * sizeof(*fat);
	char data[512], got[512];
	int fd;

	/* Bad clusters are unavailable below the target, but have no owner. */
	fat = malloc(bytes);
	ASSERT_NE(NULL, fat);
	for (unsigned int copy = 0; copy < 2; copy++) {
		off_t offset = (le16toh(self->boot.reserved) +
			       (uint64_t)copy * le32toh(self->boot.fat32.length)) * 512;

		ASSERT_EQ(bytes, pread(self->device_fd, fat, bytes, offset));
		for (uint32_t c = 3; c < limit; c++)
			fat[c] = htole32(BAD_FAT32);
		ASSERT_EQ(bytes, pwrite(self->device_fd, fat, bytes, offset));
	}
	free(fat);
	ASSERT_EQ(0, fsync(self->device_fd));
	allocate_at_tail(_metadata, self);
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "full", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	memset(data, 0x51, sizeof(data));
	ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
	ASSERT_EQ(-1, shrink_to(self->mount_fd, size, FAT_VOLUME_CHANGE_RELOCATE_TAIL));
	ASSERT_EQ(ENOSPC, errno);
	ASSERT_EQ(sizeof(got), pread(fd, got, sizeof(got), 0));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	close(fd);
}

TEST_F(fat_shrink, relocate_unowned_chain)
{
	uint64_t size = SHRINK_SIZE;

	for (unsigned int copy = 0; copy < 2; copy++)
		set_fat_entry(_metadata, self, copy, self->max_cluster - 1, EOF_FAT32);
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(-1, shrink_to(self->mount_fd, size, FAT_VOLUME_CHANGE_RELOCATE_TAIL));
	ASSERT_EQ(EUCLEAN, errno);
}

TEST_F(fat_shrink, relocate_mismatched_fats)
{
	uint64_t size = SHRINK_SIZE;

	set_fat_entry(_metadata, self, 1, self->max_cluster - 1, EOF_FAT32);
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(-1, shrink_to(self->mount_fd, size, FAT_VOLUME_CHANGE_RELOCATE_TAIL));
	ASSERT_EQ(EUCLEAN, errno);
}

TEST_F(fat_shrink, relocate_bad_tail)
{
	uint64_t size = SHRINK_SIZE;

	for (unsigned int copy = 0; copy < 2; copy++)
		set_fat_entry(_metadata, self, copy, self->max_cluster - 1, BAD_FAT32);
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(-1, shrink_to(self->mount_fd, size, FAT_VOLUME_CHANGE_RELOCATE_TAIL));
	ASSERT_EQ(EBUSY, errno);
}

TEST_F(fat_shrink, relocate_reserved_info_rejected)
{
	uint64_t size = SHRINK_SIZE;
	uint32_t value = htole32(0x12345678);

	ASSERT_EQ(4, pwrite(self->device_fd, &value, 4,
			    le16toh(self->boot.fat32.info_sector) * 512 +
			    offsetof(struct fat_boot_fsinfo, reserved1)));
	ASSERT_EQ(0, fsync(self->device_fd));
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(-1, shrink_to(self->mount_fd, size, FAT_VOLUME_CHANGE_RELOCATE_TAIL));
	ASSERT_EQ(EOPNOTSUPP, errno);
}

TEST_F(fat_shrink, relocate_corrupt_redo_rejected)
{
	char record[44] = "FATMOV01";

	ASSERT_EQ(sizeof(record), pwrite(self->device_fd, record, sizeof(record),
					 le16toh(self->boot.fat32.info_sector) * 512 +
					 offsetof(struct fat_boot_fsinfo, reserved1)));
	ASSERT_EQ(0, fsync(self->device_fd));
	ASSERT_EQ(-1, mount(self->device, self->mountpoint, "vfat", 0, NULL));
	ASSERT_EQ(EUCLEAN, errno);
}

static void expect_free_run(struct __test_metadata *_metadata, int dir,
			    uint64_t offset, uint64_t length)
{
	struct fsmap_head *map = calloc(1, fsmap_sizeof(1));
	unsigned int pages = 0;
	bool found = false;

	ASSERT_NE(NULL, map);
	map->fmh_keys[1].fmr_device = UINT32_MAX;
	ASSERT_EQ(0, ioctl(dir, FS_IOC_GETFSMAP, map));
	ASSERT_GT(map->fmh_entries, 1);
	map->fmh_count = 1;
	do {
		struct fsmap *rec = &map->fmh_recs[0];

		ASSERT_LT(pages++, 32);
		ASSERT_EQ(0, ioctl(dir, FS_IOC_GETFSMAP, map));
		ASSERT_EQ(1, map->fmh_entries);
		ASSERT_EQ(FMH_OF_DEV_T, map->fmh_oflags);
		ASSERT_TRUE(rec->fmr_flags & FMR_OF_SPECIAL_OWNER);
		if (rec->fmr_owner == FMR_OWN_FREE && rec->fmr_physical <= offset &&
		    rec->fmr_physical + rec->fmr_length >= offset + length)
			found = true;
		fsmap_advance(map);
	} while (!(map->fmh_recs[0].fmr_flags & FMR_OF_LAST));
	ASSERT_TRUE(found);
	free(map);
}

TEST_F(fat_shrink, defrag_maps_and_moves)
{
	struct fat_move_clusters move = { .file_cluster = 1, .dest_cluster = 128, .count = 2 };
	struct fiemap *map = calloc(1, sizeof(*map) + 4 * sizeof(struct fiemap_extent));
	uint64_t data_start = (uint64_t)self->data_start * 512;
	uint64_t destination = data_start + (move.dest_cluster - 2) * 512;
	char data[2048], got[sizeof(data)], *mapped;
	struct statfs before, after;
	uint64_t original;
	int fd;

	ASSERT_NE(NULL, map);
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "defrag long filename", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	for (unsigned int i = 0; i < sizeof(data); i++)
		data[i] = (i >> 9) + 1;
	ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
	ASSERT_EQ(0, fstatfs(fd, &before));
	mapped = mmap(NULL, sizeof(data), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ASSERT_NE(MAP_FAILED, mapped);
	ASSERT_EQ(0, memcmp(mapped, data, sizeof(data)));

	map->fm_length = UINT64_MAX;
	map->fm_flags = FIEMAP_FLAG_SYNC;
	ASSERT_EQ(0, ioctl(fd, FS_IOC_FIEMAP, map));
	ASSERT_EQ(1, map->fm_mapped_extents);
	map->fm_extent_count = 4;
	ASSERT_EQ(0, ioctl(fd, FS_IOC_FIEMAP, map));
	ASSERT_EQ(1, map->fm_mapped_extents);
	ASSERT_EQ(sizeof(data), map->fm_extents[0].fe_length);
	original = map->fm_extents[0].fe_physical;
	expect_free_run(_metadata, self->mount_fd, destination, 1024);

	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_MOVE_CLUSTERS, &move));
	ASSERT_EQ(0, memcmp(mapped, data, sizeof(data)));
	ASSERT_EQ(0, ioctl(fd, FS_IOC_FIEMAP, map));
	ASSERT_EQ(3, map->fm_mapped_extents);
	ASSERT_EQ(original, map->fm_extents[0].fe_physical);
	ASSERT_EQ(512, map->fm_extents[1].fe_logical);
	ASSERT_EQ(destination, map->fm_extents[1].fe_physical);
	ASSERT_EQ(1024, map->fm_extents[1].fe_length);
	ASSERT_EQ(original + 1536, map->fm_extents[2].fe_physical);
	ASSERT_TRUE(map->fm_extents[2].fe_flags & FIEMAP_EXTENT_LAST);
	map->fm_extent_count = 1;
	ASSERT_EQ(0, ioctl(fd, FS_IOC_FIEMAP, map));
	ASSERT_EQ(1, map->fm_mapped_extents);
	ASSERT_FALSE(map->fm_extents[0].fe_flags & FIEMAP_EXTENT_LAST);
	map->fm_start = 513;
	map->fm_length = 1;
	ASSERT_EQ(0, ioctl(fd, FS_IOC_FIEMAP, map));
	ASSERT_EQ(1, map->fm_mapped_extents);
	ASSERT_EQ(512, map->fm_extents[0].fe_logical);
	ASSERT_EQ(destination, map->fm_extents[0].fe_physical);
	map->fm_extent_count = 0;
	map->fm_start = 0;
	map->fm_length = UINT64_MAX;
	ASSERT_EQ(0, ioctl(fd, FS_IOC_FIEMAP, map));
	ASSERT_EQ(3, map->fm_mapped_extents);
	expect_free_run(_metadata, self->mount_fd, original + 512, 1024);
	ASSERT_EQ(0, fstatfs(fd, &after));
	ASSERT_EQ(before.f_bfree, after.f_bfree);
	ASSERT_EQ(before.f_blocks, after.f_blocks);

	/* Move the head below a previously moved range. */
	move = (struct fat_move_clusters) { .dest_cluster = (original - data_start) / 512 + 3,
					   .count = 1 };
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_MOVE_CLUSTERS, &move));
	mapped[0] = 0x4f;
	data[0] = 0x4f;
	ASSERT_EQ(0, msync(mapped, sizeof(data), MS_SYNC));
	ASSERT_EQ(sizeof(got), pread(fd, got, sizeof(got), 0));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	ASSERT_EQ(0, munmap(mapped, sizeof(data)));
	free(map);
	close(fd);
}

TEST_F(fat_shrink, defrag_rejects_bad_requests)
{
	struct fat_move_clusters move = { .dest_cluster = 128, .count = 2 };
	char data[1024] = { 'x' }, got[sizeof(data)];
	struct fiemap map = { .fm_length = UINT64_MAX, .fm_flags = FIEMAP_FLAG_XATTR };
	int fd, other;

	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "source", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
	ASSERT_EQ(-1, ioctl(fd, FS_IOC_FIEMAP, &map));
	ASSERT_EQ(EBADR, errno);
	move.flags = 1;
	ASSERT_EQ(-1, ioctl(fd, FAT_IOCTL_MOVE_CLUSTERS, &move));
	ASSERT_EQ(EINVAL, errno);
	move.flags = 0;
	move.count = FAT_MOVE_MAX_CLUSTERS + 1;
	ASSERT_EQ(-1, ioctl(fd, FAT_IOCTL_MOVE_CLUSTERS, &move));
	ASSERT_EQ(E2BIG, errno);
	move.count = 2;
	move.file_cluster = 1;
	ASSERT_EQ(-1, ioctl(fd, FAT_IOCTL_MOVE_CLUSTERS, &move));
	ASSERT_EQ(EINVAL, errno);
	move.file_cluster = 0;
	move.dest_cluster = self->max_cluster - 1;
	ASSERT_EQ(-1, ioctl(fd, FAT_IOCTL_MOVE_CLUSTERS, &move));
	ASSERT_EQ(EINVAL, errno);
	move.dest_cluster = le32toh(self->boot.fat32.root_cluster) - 1;
	ASSERT_EQ(-1, ioctl(fd, FAT_IOCTL_MOVE_CLUSTERS, &move));
	ASSERT_EQ(EINVAL, errno);
	move.dest_cluster++;
	ASSERT_EQ(-1, ioctl(fd, FAT_IOCTL_MOVE_CLUSTERS, &move));
	ASSERT_EQ(ENOSPC, errno);
	other = openat(self->mount_fd, "source", O_RDONLY);
	ASSERT_LE(0, other);
	ASSERT_EQ(-1, ioctl(other, FAT_IOCTL_MOVE_CLUSTERS, &move));
	ASSERT_EQ(EBADF, errno);
	close(other);
	ASSERT_EQ(-1, ioctl(self->mount_fd, FAT_IOCTL_MOVE_CLUSTERS, &move));
	ASSERT_EQ(EINVAL, errno);
	ASSERT_EQ(sizeof(got), pread(fd, got, sizeof(got), 0));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	close(fd);
}

TEST_F(fat_shrink, defrag_max_batch_large_sectors)
{
	struct fat_move_clusters move = { .dest_cluster = 512, .count = FAT_MOVE_MAX_CLUSTERS };
	struct fat_boot_sector boot;
	struct fiemap *map = calloc(1, sizeof(*map) + move.count * sizeof(struct fiemap_extent));
	size_t bytes = FAT_MOVE_MAX_CLUSTERS * 4096;
	char *data = malloc(bytes), *got = malloc(bytes);
	uint64_t data_start, destination;
	char cmd[160];
	int fd, keeper;

	ASSERT_NE(NULL, map);
	ASSERT_NE(NULL, data);
	ASSERT_NE(NULL, got);
	ASSERT_EQ(0, ftruncate(self->image_fd, 512ULL << 20));
	ASSERT_EQ(0, ioctl(self->device_fd, LOOP_SET_CAPACITY, 0));
	snprintf(cmd, sizeof(cmd),
		 "mkfs.fat -F 32 -s 1 -S 4096 %s >/dev/null 2>&1", self->device);
	ASSERT_EQ(0, system(cmd));
	ASSERT_EQ(sizeof(boot), pread(self->device_fd, &boot, sizeof(boot), 0));
	data_start = le16toh(boot.reserved) + boot.fats * le32toh(boot.fat32.length);
	destination = (data_start + move.dest_cluster - 2) * 4096;

	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "batch", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	keeper = openat(self->mount_fd, "keeper", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, keeper);
	for (unsigned int i = 0; i < move.count; i++) {
		char *cluster = data + i * 4096;

		memset(cluster, i + 1, 4096);
		ASSERT_EQ(4096, write(fd, cluster, 4096));
		ASSERT_EQ(4096, write(keeper, cluster, 4096));
	}
	map->fm_extent_count = move.count;
	map->fm_length = UINT64_MAX;
	ASSERT_EQ(0, ioctl(fd, FS_IOC_FIEMAP, map));
	ASSERT_EQ(move.count, map->fm_mapped_extents);
	expect_free_run(_metadata, self->mount_fd, destination, bytes);
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_MOVE_CLUSTERS, &move));
	map->fm_extent_count = 1;
	ASSERT_EQ(0, ioctl(fd, FS_IOC_FIEMAP, map));
	ASSERT_EQ(1, map->fm_mapped_extents);
	ASSERT_EQ(destination, map->fm_extents[0].fe_physical);
	ASSERT_EQ(bytes, map->fm_extents[0].fe_length);
	ASSERT_TRUE(map->fm_extents[0].fe_flags & FIEMAP_EXTENT_LAST);
	ASSERT_EQ(bytes, pread(fd, got, bytes, 0));
	ASSERT_EQ(0, memcmp(data, got, bytes));
	ASSERT_EQ(bytes, pread(keeper, got, bytes, 0));
	ASSERT_EQ(0, memcmp(data, got, bytes));
	close(keeper);
	close(fd);
	free(got);
	free(data);
	free(map);
}

TEST_F_TIMEOUT(fat_shrink, front_shrink_live_and_rebase, 60)
{
	uint64_t start = 8ULL << 20, tail = 96ULL << 20;
	struct fat_volume_geometry volume;
	struct loop_info64 loop = { .lo_offset = start };
	struct fat_move_clusters move = { .count = 1 };
	struct fat_boot_sector boot;
	struct statfs before, after;
	struct stat st, new_st;
	char bytes[512], got[512], *mapped;
	int dir, fd, arena, retained;

	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, mkdirat(self->mount_fd, "directory long name", 0700));
	dir = openat(self->mount_fd, "directory long name", O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, dir);
	fd = openat(dir, "prefix file", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	arena = openat(dir, "arena file", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, arena);
	retained = openat(dir, "retained file", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, retained);
	memset(bytes, 0x41, sizeof(bytes));
	ASSERT_EQ(sizeof(bytes), write(fd, bytes, sizeof(bytes)));
	memset(bytes, 0x72, sizeof(bytes));
	ASSERT_EQ(sizeof(bytes), write(arena, bytes, sizeof(bytes)));
	memset(bytes, 0x5a, sizeof(bytes));
	ASSERT_EQ(sizeof(bytes), write(retained, bytes, sizeof(bytes)));

	move.dest_cluster = start / 512 - self->data_start + 2;
	ASSERT_EQ(0, ioctl(arena, FAT_IOCTL_MOVE_CLUSTERS, &move));
	move.dest_cluster = start / 512 + 512;
	ASSERT_EQ(0, ioctl(retained, FAT_IOCTL_MOVE_CLUSTERS, &move));
	ASSERT_EQ(0, fstat(fd, &st));
	ASSERT_EQ(0, fstatfs(fd, &before));

	mapped = mmap(NULL, sizeof(bytes), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ASSERT_NE(MAP_FAILED, mapped);
	ASSERT_EQ(0x41, mapped[0]);
	ASSERT_EQ(0, change_volume(dir, 0, IMAGE_SIZE, start, IMAGE_SIZE - start, 0));
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &volume));
	ASSERT_EQ(start, volume.start);
	ASSERT_EQ(IMAGE_SIZE - start, volume.size);
	ASSERT_EQ(0, fstatfs(fd, &after));
	ASSERT_EQ(before.f_blocks - start / 512, after.f_blocks);
	ASSERT_EQ(before.f_bfree - start / 512, after.f_bfree);
	ASSERT_EQ(0, fstatat(dir, "prefix file", &new_st, 0));
	ASSERT_EQ(st.st_ino, new_st.st_ino);

	memset(bytes, 0x41, sizeof(bytes));
	ASSERT_EQ(0, memcmp(bytes, mapped, sizeof(bytes)));
	memset(bytes, 0x72, sizeof(bytes));
	ASSERT_EQ(sizeof(got), pread(arena, got, sizeof(got), 0));
	ASSERT_EQ(0, memcmp(bytes, got, sizeof(bytes)));
	memset(bytes, 0x5a, sizeof(bytes));
	ASSERT_EQ(sizeof(got), pread(retained, got, sizeof(got), 0));
	ASSERT_EQ(0, memcmp(bytes, got, sizeof(bytes)));
	move.dest_cluster = 256;
	ASSERT_EQ(0, ioctl(retained, FAT_IOCTL_MOVE_CLUSTERS, &move));
	ASSERT_EQ(sizeof(got), pread(retained, got, sizeof(got), 0));
	ASSERT_EQ(0, memcmp(bytes, got, sizeof(bytes)));

	mapped[0] = 0x26;
	ASSERT_EQ(0, msync(mapped, sizeof(bytes), MS_SYNC));
	ASSERT_EQ(0, munmap(mapped, sizeof(bytes)));
	ASSERT_EQ(0, renameat(dir, "prefix file", dir, "renamed file"));
	ASSERT_EQ(0, change_volume(dir, 0, IMAGE_SIZE, start, IMAGE_SIZE - start, 0));
	ASSERT_EQ(0, shrink_to(dir, tail, 0));
	ASSERT_EQ(sizeof(boot), pread(self->device_fd, &boot, sizeof(boot), start));
	ASSERT_EQ(tail / 512, le32toh(boot.total_sect));
	ASSERT_EQ(start / 512, le32toh(boot.hidden));

	close(retained);
	close(arena);
	close(fd);
	close(dir);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;
	mount_volume(_metadata, self, MS_RDONLY);
	ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &volume));
	ASSERT_EQ(start, volume.start);
	ASSERT_EQ(tail, volume.size);
	fd = openat(self->mount_fd, "directory long name/renamed file", O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(1, read(fd, got, 1));
	ASSERT_EQ(0x26, got[0]);
	close(fd);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;

	ASSERT_EQ(0, ioctl(self->device_fd, LOOP_SET_STATUS64, &loop));
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &volume));
	ASSERT_EQ(0, volume.start);
	ASSERT_EQ(tail, volume.size);
	fd = openat(self->mount_fd, "directory long name/renamed file", O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(1, read(fd, got, 1));
	ASSERT_EQ(0x26, got[0]);
	close(fd);
}

TEST_F_TIMEOUT(fat_shrink, front_growth_live, 90)
{
	uint64_t old_start = 8ULL << 20, new_start = old_start - (256ULL << 10);
	struct fat_volume_geometry geometry;
	struct stat before, after;
	char *map, byte;
	int fd;

	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "file", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, ftruncate(fd, 4096));
	map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ASSERT_NE(MAP_FAILED, map);
	map[0] = 'g';
	ASSERT_EQ(0, msync(map, 4096, MS_SYNC));
	ASSERT_EQ(0, fstat(fd, &before));

	ASSERT_EQ(0, change_volume(self->mount_fd, 0, IMAGE_SIZE,
				   old_start, IMAGE_SIZE - old_start, 0));
	ASSERT_EQ(-1, change_volume(self->mount_fd, old_start, IMAGE_SIZE - old_start,
				    new_start, IMAGE_SIZE - new_start + 512, 0));
	ASSERT_EQ(EINVAL, errno);
	ASSERT_EQ(0, change_volume(self->mount_fd, old_start, IMAGE_SIZE - old_start,
				   new_start, IMAGE_SIZE - new_start, 0));
	ASSERT_EQ(0, change_volume(self->mount_fd, old_start, IMAGE_SIZE - old_start,
				   new_start, IMAGE_SIZE - new_start, 0));
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(new_start, geometry.start);
	ASSERT_EQ(IMAGE_SIZE, geometry.start + geometry.size);
	ASSERT_EQ(0, fstatat(self->mount_fd, "file", &after, 0));
	ASSERT_EQ(before.st_ino, after.st_ino);
	ASSERT_EQ('g', map[0]);

	ASSERT_EQ(0, change_volume(self->mount_fd, new_start, IMAGE_SIZE - new_start,
				   0, IMAGE_SIZE, 0));
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(0, geometry.start);
	ASSERT_EQ(IMAGE_SIZE, geometry.size);
	map[0] = 'h';
	ASSERT_EQ(0, msync(map, 4096, MS_SYNC));
	ASSERT_EQ(0, munmap(map, 4096));
	ASSERT_EQ(1, pread(fd, &byte, 1, 0));
	ASSERT_EQ('h', byte);
	close(fd);
}

TEST_F(fat_shrink, front_shrink_invalid_start)
{
	uint64_t start = 512;
	struct fat_volume_geometry volume;

	mount_volume(_metadata, self, 0);
	ASSERT_EQ(-1, change_volume(self->mount_fd, 0, IMAGE_SIZE,
				    start, IMAGE_SIZE - start, 0));
	ASSERT_EQ(EINVAL, errno);
	ASSERT_EQ(-1, change_volume(self->mount_fd, 0, IMAGE_SIZE,
				    8ULL << 20, IMAGE_SIZE - (7ULL << 20), 0));
	ASSERT_EQ(EINVAL, errno);
	start = IMAGE_SIZE - (1ULL << 20);
	ASSERT_EQ(-1, change_volume(self->mount_fd, 0, IMAGE_SIZE,
				    start, IMAGE_SIZE - start, 0));
	ASSERT_EQ(EINVAL, errno);
	ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &volume));
	ASSERT_EQ(0, volume.start);
}

TEST_F_TIMEOUT(fat_shrink, resize_both_ends_live, 90)
{
	uint64_t start = 256ULL << 10, end = IMAGE_SIZE - (512ULL << 10);
	struct fat_volume_geometry geometry;
	struct fat_move_clusters move = { .count = 1 };
	struct stat before, after;
	char *map, got[512];
	int fd;

	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "file", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	memset(got, 'a', sizeof(got));
	ASSERT_EQ(sizeof(got), write(fd, got, sizeof(got)));
	memset(got, 'b', sizeof(got));
	ASSERT_EQ(sizeof(got), write(fd, got, sizeof(got)));
	move.file_cluster = 1;
	move.dest_cluster = self->max_cluster - 1;
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_MOVE_CLUSTERS, &move));
	ASSERT_EQ(0, fstat(fd, &before));
	map = mmap(NULL, 1024, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ASSERT_NE(MAP_FAILED, map);

	ASSERT_EQ(0, change_volume(fd, 0, IMAGE_SIZE, start, end - start, 0));
	ASSERT_EQ(0, change_volume(fd, 0, IMAGE_SIZE, start, end - start, 0));
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(start, geometry.start);
	ASSERT_EQ(end - start, geometry.size);
	ASSERT_EQ(0, fstatat(self->mount_fd, "file", &after, 0));
	ASSERT_EQ(before.st_ino, after.st_ino);
	ASSERT_EQ('a', map[0]);
	ASSERT_EQ('b', map[512]);
	map[512] = 'c';
	ASSERT_EQ(0, msync(map, 1024, MS_SYNC));

	ASSERT_EQ(0, change_volume(fd, start, end - start, 0, IMAGE_SIZE, 0));
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(0, geometry.start);
	ASSERT_EQ(IMAGE_SIZE, geometry.size);
	ASSERT_EQ('c', map[512]);
	ASSERT_EQ(0, munmap(map, 1024));
	ASSERT_EQ(sizeof(got), pread(fd, got, sizeof(got), 512));
	ASSERT_EQ('c', got[0]);
	close(fd);
}

TEST_F_TIMEOUT(fat_shrink, front_shrink_large_sectors, 60)
{
	uint64_t start = 8ULL << 20;
	struct fat_volume_geometry volume;
	char cmd[160], data[4096], got[4096], tag[512];
	struct fat_boot_sector boot;
	uint32_t sectors;
	int fd;

	ASSERT_EQ(0, ftruncate(self->image_fd, 512ULL << 20));
	ASSERT_EQ(0, ioctl(self->device_fd, LOOP_SET_CAPACITY, 0));
	snprintf(cmd, sizeof(cmd),
		 "mkfs.fat -F 32 -s 1 -S 4096 %s >/dev/null 2>&1", self->device);
	ASSERT_EQ(0, system(cmd));
	ASSERT_EQ(sizeof(boot), pread(self->device_fd, &boot, sizeof(boot), 0));
	sectors = le32toh(boot.total_sect);
	memset(tag, 0x69, sizeof(tag));
	ASSERT_EQ(sizeof(tag), pwrite(self->device_fd, tag, sizeof(tag), 512));
	ASSERT_EQ(0, fsync(self->device_fd));
	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "large logical sector", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	memset(data, 0x78, sizeof(data));
	ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
	ASSERT_EQ(0, change_volume(self->mount_fd, 0, (uint64_t)sectors * 4096,
				   start, (uint64_t)sectors * 4096 - start, 0));
	ASSERT_EQ(sizeof(tag), pread(self->device_fd, got, sizeof(tag), 512));
	ASSERT_EQ(0, memcmp(tag, got, sizeof(tag)));
	ASSERT_EQ(sizeof(boot), pread(self->device_fd, &boot, sizeof(boot), start));
	ASSERT_EQ(sectors - start / 4096, le32toh(boot.total_sect));
	close(fd);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &volume));
	ASSERT_EQ(start, volume.start);
	ASSERT_EQ((uint64_t)sectors * 4096 - start, volume.size);
	fd = openat(self->mount_fd, "large logical sector", O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(sizeof(got), read(fd, got, sizeof(got)));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	close(fd);
}

TEST_F(fat_shrink, front_shrink_corrupt_locator)
{
	static const char magic[] = "FATFRN01";

	ASSERT_EQ(sizeof(magic) - 1, pwrite(self->device_fd, magic, sizeof(magic) - 1, 0));
	ASSERT_EQ(0, fsync(self->device_fd));
	ASSERT_EQ(-1, mount(self->device, self->mountpoint, "vfat", MS_RDONLY, NULL));
	ASSERT_EQ(EUCLEAN, errno);
}

TEST_F_TIMEOUT(fat_shrink, move_volume_round_trip, 60)
{
	uint64_t dest = 144ULL << 20, offset = 512, original;
	struct fat_volume_geometry geometry;
	uint64_t far = 288ULL << 20;
	struct loop_info64 loop = { .lo_offset = far, .lo_sizelimit = IMAGE_SIZE };
	struct fiemap *map = calloc(1, sizeof(*map) + sizeof(struct fiemap_extent));
	struct fat_boot_sector boot;
	struct statfs before, after;
	struct stat held, found;
	char data[512], got[512], *mapped;
	int dir, fd, unlinked;

	ASSERT_NE(NULL, map);
	ASSERT_EQ(0, ftruncate(self->image_fd, IMAGE_SIZE + far));
	ASSERT_EQ(0, ioctl(self->device_fd, LOOP_SET_CAPACITY, 0));
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, mkdirat(self->mount_fd, "directory long name", 0700));
	dir = openat(self->mount_fd, "directory long name", O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, dir);
	fd = openat(dir, "held long name", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	unlinked = openat(dir, "unlinked", O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, unlinked);
	ASSERT_EQ(1, write(unlinked, "U", 1));
	ASSERT_EQ(0, unlinkat(dir, "unlinked", 0));

	memset(data, 0x32, sizeof(data));
	ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
	ASSERT_EQ(0, fstat(fd, &held));
	ASSERT_EQ(0, fstatfs(fd, &before));
	map->fm_flags = FIEMAP_FLAG_SYNC;
	map->fm_extent_count = 1;
	map->fm_length = UINT64_MAX;
	ASSERT_EQ(0, ioctl(fd, FS_IOC_FIEMAP, map));
	ASSERT_EQ(1, map->fm_mapped_extents);
	original = map->fm_extents[0].fe_physical;
	/* Prime the source alias, then update the file through its own mapping. */
	ASSERT_EQ(sizeof(got), pread(self->device_fd, got, sizeof(got), original));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	memset(data, 0x63, sizeof(data));
	ASSERT_EQ(sizeof(data), pwrite(fd, data, sizeof(data), 0));

	mapped = mmap(NULL, sizeof(data), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ASSERT_NE(MAP_FAILED, mapped);
	ASSERT_EQ(-1, change_volume(dir, 0, IMAGE_SIZE, offset, IMAGE_SIZE, 0));
	ASSERT_EQ(EINVAL, errno);
	offset = far + 512;
	ASSERT_EQ(-1, change_volume(dir, 0, IMAGE_SIZE, offset, IMAGE_SIZE, 0));
	ASSERT_EQ(ENOSPC, errno);
	ASSERT_EQ(0, change_volume(dir, 0, IMAGE_SIZE, dest, IMAGE_SIZE, 0));
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(dest, geometry.start);
	ASSERT_EQ(IMAGE_SIZE, geometry.size);
	ASSERT_EQ(0, change_volume(dir, 0, IMAGE_SIZE, dest, IMAGE_SIZE, 0));
	ASSERT_EQ(0, fstatfs(fd, &after));
	ASSERT_EQ(before.f_blocks, after.f_blocks);
	ASSERT_EQ(before.f_bfree, after.f_bfree);
	ASSERT_EQ(0, fstatat(dir, "held long name", &found, 0));
	ASSERT_EQ(held.st_ino, found.st_ino);
	ASSERT_EQ(0, memcmp(data, mapped, sizeof(data)));
	ASSERT_EQ(1, pread(unlinked, got, 1, 0));
	ASSERT_EQ('U', got[0]);
	ASSERT_EQ(0, ioctl(fd, FS_IOC_FIEMAP, map));
	ASSERT_EQ(original + dest, map->fm_extents[0].fe_physical);
	ASSERT_EQ(sizeof(boot), pread(self->device_fd, &boot, sizeof(boot), dest));
	ASSERT_EQ(self->boot.total_sect, boot.total_sect);
	ASSERT_EQ(self->boot.fat32.root_cluster, boot.fat32.root_cluster);
	ASSERT_EQ(dest / 512 + le32toh(self->boot.hidden), le32toh(boot.hidden));

	/* Use the new directory and file mappings before moving back. */
	ASSERT_EQ(0, renameat(dir, "held long name", dir, "renamed"));
	mapped[0] = 0x42;
	data[0] = 0x42;
	ASSERT_EQ(0, msync(mapped, sizeof(data), MS_SYNC));
	ASSERT_EQ(0, change_volume(dir, dest, IMAGE_SIZE, 0, IMAGE_SIZE, 0));
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(0, geometry.start);
	ASSERT_EQ(IMAGE_SIZE, geometry.size);
	ASSERT_EQ(0, ioctl(fd, FS_IOC_FIEMAP, map));
	ASSERT_EQ(original, map->fm_extents[0].fe_physical);
	ASSERT_EQ(0, memcmp(data, mapped, sizeof(data)));
	ASSERT_EQ(0, fstatat(dir, "renamed", &found, 0));
	ASSERT_EQ(held.st_ino, found.st_ino);
	ASSERT_EQ(1, pread(unlinked, got, 1, 0));
	ASSERT_EQ('U', got[0]);
	ASSERT_EQ(0, munmap(mapped, sizeof(data)));
	close(unlinked);
	close(fd);
	close(dir);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;

	mount_volume(_metadata, self, 0);
	fd = openat(self->mount_fd, "directory long name/renamed", O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(sizeof(got), read(fd, got, sizeof(got)));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	close(fd);
	ASSERT_EQ(0, change_volume(self->mount_fd, 0, IMAGE_SIZE, dest, IMAGE_SIZE, 0));
	ASSERT_EQ(0, change_volume(self->mount_fd, dest, IMAGE_SIZE, far, IMAGE_SIZE, 0));
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;

	ASSERT_EQ(0, ioctl(self->device_fd, LOOP_SET_STATUS64, &loop));
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(0, geometry.start);
	ASSERT_EQ(IMAGE_SIZE, geometry.size);
	fd = openat(self->mount_fd, "directory long name/renamed", O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(sizeof(got), read(fd, got, sizeof(got)));
	ASSERT_EQ(0, memcmp(data, got, sizeof(data)));
	close(fd);
	free(map);
}

TEST_F_TIMEOUT(fat_shrink, move_volume_large_sectors, 60)
{
	uint64_t dest = 512ULL << 20, size;
	char cmd[160], tag[512], got[512];
	struct fat_boot_sector boot;

	ASSERT_EQ(0, ftruncate(self->image_fd, dest));
	ASSERT_EQ(0, ioctl(self->device_fd, LOOP_SET_CAPACITY, 0));
	snprintf(cmd, sizeof(cmd),
		 "mkfs.fat -F 32 -s 1 -S 4096 %s >/dev/null 2>&1", self->device);
	ASSERT_EQ(0, system(cmd));
	memset(tag, 0x5a, sizeof(tag));
	ASSERT_EQ(sizeof(tag), pwrite(self->device_fd, tag, sizeof(tag), 512));
	ASSERT_EQ(0, fsync(self->device_fd));
	ASSERT_EQ(0, ftruncate(self->image_fd, dest * 2));
	ASSERT_EQ(0, ioctl(self->device_fd, LOOP_SET_CAPACITY, 0));
	ASSERT_EQ(sizeof(self->boot), pread(self->device_fd, &self->boot, sizeof(self->boot), 0));
	size = (uint64_t)le32toh(self->boot.total_sect) * 4096;
	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, change_volume(self->mount_fd, 0, size, dest, size, 0));
	ASSERT_EQ(sizeof(tag), pread(self->device_fd, got, sizeof(got), dest + 512));
	ASSERT_EQ(0, memcmp(tag, got, sizeof(tag)));
	ASSERT_EQ(0, change_volume(self->mount_fd, dest, size, 0, size, 0));
	ASSERT_EQ(sizeof(boot), pread(self->device_fd, &boot, sizeof(boot), 0));
	ASSERT_EQ(self->boot.total_sect, boot.total_sect);
	ASSERT_EQ(self->boot.hidden, boot.hidden);
	ASSERT_EQ(sizeof(tag), pread(self->device_fd, got, sizeof(got), 512));
	ASSERT_EQ(0, memcmp(tag, got, sizeof(tag)));
}

TEST_HARNESS_MAIN
