// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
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
#include <sys/stat.h>
#include <sys/statfs.h>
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
	expect_error(_metadata, self, IMAGE_SIZE + 512, EINVAL);
	expect_error(_metadata, self, minimum, EINVAL);
	expect_error(_metadata, self, UINT64_MAX - 511, EINVAL);
}

TEST_F(fat_shrink, unchanged_size)
{
	uint64_t size = IMAGE_SIZE;

	mount_volume(_metadata, self, 0);
	ASSERT_EQ(0, shrink_to(self->mount_fd, size, 0));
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

TEST_HARNESS_MAIN
