// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/blkpg.h>
#include <linux/fs.h>
#include <linux/fiemap.h>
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
#include "fault_nbd.h"

#define IMAGE_SIZE (128ULL << 20)
#define SHRINK_SIZE (64ULL << 20)
#define GROW_SECTORS 8
#define GROW_OLD_SIZE (IMAGE_SIZE - GROW_SECTORS * 512)
#define TABLE_GROW_SIZE (IMAGE_SIZE + (256ULL << 10))
#define FRONT_START (8ULL << 20)
#define FRONT_GROW_BYTES (256ULL << 10)
#define BOTH_REAR_BYTES (512ULL << 10)
#define VOLUME_OFFSET (144ULL << 20)

FIXTURE(shrink_fault) {
	char dir[64];
	char image[96];
	char mountpoint[96];
	char nbd[32];
	char data_path[80];
	unsigned long command;
	uint64_t gpt_capacity;
	uint64_t gpt_start, gpt_target, gpt_neighbor, gpt_size;
	uint64_t gpt_new_size;
	struct fat_volume_change change;
	struct fat_move_clusters move;
	int image_fd;
	int nbd_fd;
	int mount_fd;
	int loop;
	pid_t server;
	pid_t client;
	bool gpt_front;
	bool gpt_overlap;
	bool gpt_journal;
	bool grow;
	bool grow_tables;
	bool front_grow;
	bool both_ends;
	bool fragmented;
	bool mounted;
	bool owned;
	struct fault_disk *disk;
	struct fat_boot_sector boot;
};

FIXTURE_VARIANT(shrink_fault) {
	unsigned int sectors_per_cluster;
	bool write_through;
	bool reverse;
	bool relocate;
	bool directory;
	bool root;
	bool two_tail;
	bool defrag;
	bool interior;
	bool front;
	bool volume;
	bool gpt;
	bool gpt_only_backup;
	bool gpt_move;
	bool gpt_front;
	bool gpt_overlap;
	bool gpt_journal;
	bool grow;
	bool grow_tables;
	bool front_grow;
	bool both_ends;
	bool fragmented;
	bool head_grow;
	bool tail_grow;
};

FIXTURE_VARIANT_ADD(shrink_fault, volatile_cache) {};
FIXTURE_VARIANT_ADD(shrink_fault, reverse_flush) { .reverse = true };
FIXTURE_VARIANT_ADD(shrink_fault, write_through) { .write_through = true };
FIXTURE_VARIANT_ADD(shrink_fault, grow_cache) { .grow = true };
FIXTURE_VARIANT_ADD(shrink_fault, grow_reverse) { .grow = true, .reverse = true };
FIXTURE_VARIANT_ADD(shrink_fault, grow_through) { .grow = true, .write_through = true };
FIXTURE_VARIANT_ADD(shrink_fault, grow_tables_cache) { .grow_tables = true, .directory = true };
FIXTURE_VARIANT_ADD(shrink_fault, grow_tables_reverse) {
	.grow_tables = true, .directory = true, .reverse = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, grow_tables_through) {
	.grow_tables = true, .directory = true, .write_through = true,
};
FIXTURE_VARIANT_ADD(shrink_fault, move_cache) { .relocate = true };
FIXTURE_VARIANT_ADD(shrink_fault, move_reverse) { .relocate = true, .reverse = true };
FIXTURE_VARIANT_ADD(shrink_fault, move_through) { .relocate = true, .write_through = true };
FIXTURE_VARIANT_ADD(shrink_fault, move_chain) { .relocate = true, .two_tail = true };
FIXTURE_VARIANT_ADD(shrink_fault, move_directory) { .relocate = true, .directory = true };
FIXTURE_VARIANT_ADD(shrink_fault, move_root) { .relocate = true, .root = true };

FIXTURE_VARIANT_ADD(shrink_fault, defrag_cache) { .defrag = true };
FIXTURE_VARIANT_ADD(shrink_fault, defrag_reverse) {
	.defrag = true, .interior = true, .reverse = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, defrag_through) { .defrag = true, .write_through = true };

FIXTURE_VARIANT_ADD(shrink_fault, front_cache) { .front = true, .directory = true };
FIXTURE_VARIANT_ADD(shrink_fault, front_reverse) {
	.front = true, .directory = true, .reverse = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, front_through) { .front = true, .write_through = true };
FIXTURE_VARIANT_ADD(shrink_fault, front_grow_cache) { .front_grow = true, .directory = true };
FIXTURE_VARIANT_ADD(shrink_fault, front_grow_reverse) {
	.front_grow = true, .directory = true, .reverse = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, front_grow_through) {
	.front_grow = true, .directory = true, .write_through = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, both_in_cache) {
	.both_ends = true, .directory = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, both_out_reverse) {
	.both_ends = true, .head_grow = true, .tail_grow = true, .reverse = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_both_in_cache) {
	.gpt = true, .both_ends = true, .directory = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_both_out_reverse) {
	.gpt = true, .both_ends = true, .head_grow = true, .tail_grow = true, .reverse = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_head_out_through) {
	.gpt = true, .both_ends = true, .head_grow = true, .write_through = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_tail_out_cache) {
	.gpt = true, .both_ends = true, .tail_grow = true, .directory = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, both_fragmented_cache) {
	.both_ends = true, .fragmented = true, .directory = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_both_fragmented_cache) {
	.gpt = true, .both_ends = true, .fragmented = true, .directory = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_tail_fragmented_reverse) {
	.gpt = true, .both_ends = true, .fragmented = true, .tail_grow = true, .reverse = true,
	.sectors_per_cluster = 2,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_head_fragmented_through) {
	.gpt = true, .both_ends = true, .fragmented = true, .head_grow = true,
	.write_through = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, volume_cache) { .volume = true, .directory = true };
FIXTURE_VARIANT_ADD(shrink_fault, volume_reverse) {
	.volume = true, .directory = true, .reverse = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, volume_through) { .volume = true, .write_through = true };

FIXTURE_VARIANT_ADD(shrink_fault, gpt_cache) { .gpt = true };
FIXTURE_VARIANT_ADD(shrink_fault, gpt_reverse) { .gpt = true, .reverse = true };
FIXTURE_VARIANT_ADD(shrink_fault, gpt_through) { .gpt = true, .write_through = true };
FIXTURE_VARIANT_ADD(shrink_fault, gpt_grow_cache) { .gpt = true, .grow = true };
FIXTURE_VARIANT_ADD(shrink_fault, gpt_grow_reverse) {
	.gpt = true, .grow = true, .reverse = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_grow_through) {
	.gpt = true, .grow = true, .write_through = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_grow_tables_cache) {
	.gpt = true, .grow_tables = true, .directory = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_grow_tables_reverse) {
	.gpt = true, .grow_tables = true, .directory = true, .reverse = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_grow_tables_through) {
	.gpt = true, .grow_tables = true, .directory = true, .write_through = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_move_cache) {
	.gpt = true, .gpt_move = true, .directory = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_move_reverse) {
	.gpt = true, .gpt_move = true, .reverse = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_move_through) {
	.gpt = true, .gpt_move = true, .write_through = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_front_cache) {
	.gpt = true, .gpt_front = true, .directory = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_front_reverse) {
	.gpt = true, .gpt_front = true, .directory = true, .reverse = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_front_through) {
	.gpt = true, .gpt_front = true, .write_through = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_front_grow_cache) {
	.gpt = true, .front_grow = true, .directory = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_front_grow_reverse) {
	.gpt = true, .front_grow = true, .directory = true, .reverse = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_front_grow_through) {
	.gpt = true, .front_grow = true, .directory = true, .write_through = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_overlap_cache) {
	.gpt = true, .gpt_overlap = true, .directory = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_overlap_reverse) {
	.gpt = true, .gpt_overlap = true, .reverse = true, .directory = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_overlap_through) {
	.gpt = true, .gpt_overlap = true, .write_through = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_journal_cache) {
	.gpt = true, .gpt_journal = true, .directory = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_journal_reverse) {
	.gpt = true, .gpt_journal = true, .reverse = true, .directory = true,
};

FIXTURE_VARIANT_ADD(shrink_fault, gpt_journal_through) {
	.gpt = true, .gpt_journal = true, .write_through = true,
};

#define GPT_JOURNAL_OFFSET (34 * 512ULL)
#define GPT_JOURNAL_BATCH (128 * 1024)
#define GPT_JOURNAL_IMAGE (40ULL << 20)
#define GPT_OFFSET (1UL << 20)
#define GPT_DISK_SIZE (IMAGE_SIZE + (8UL << 20))
#define GPT_ARRAY_BYTES (128 * 128)
#define GPT_MOVE_OFFSET VOLUME_OFFSET
#define GPT_FRONT_OFFSET (GPT_OFFSET + FRONT_START)
#define GPT_FRONT_SIZE (IMAGE_SIZE - FRONT_START)

static void store32(unsigned char *p, uint32_t value)
{
	value = htole32(value);
	memcpy(p, &value, sizeof(value));
}

static void store64(unsigned char *p, uint64_t value)
{
	value = htole64(value);
	memcpy(p, &value, sizeof(value));
}

static uint32_t get32(const unsigned char *p)
{
	uint32_t value;

	memcpy(&value, p, sizeof(value));
	return le32toh(value);
}

static uint64_t get64(const unsigned char *p)
{
	uint64_t value;

	memcpy(&value, p, sizeof(value));
	return le64toh(value);
}

static uint32_t gpt_crc(const unsigned char *data, size_t size)
{
	uint32_t crc = ~0U;

	while (size--) {
		crc ^= *data++;
		for (int bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320U : 0);
	}
	return ~crc;
}

static void prepare_gpt(struct __test_metadata *_metadata,
			struct _test_data_shrink_fault *self)
{
	unsigned char block[512] = {}, table[GPT_ARRAY_BYTES] = {};
	uint64_t first = self->gpt_start / 512;
	uint64_t neighbor = self->gpt_neighbor / 512;
	uint64_t last_lba = self->gpt_capacity / 512 - 1;
	unsigned int fd = self->image_fd;

	block[446 + 4] = 0xee;
	store32(block + 446 + 8, 1);
	store32(block + 446 + 12, last_lba);
	block[510] = 0x55;
	block[511] = 0xaa;
	ASSERT_EQ(sizeof(block), pwrite(fd, block, sizeof(block), 0));

	table[0] = 0xf1;
	table[16] = 0xa1;
	store64(table + 32, first);
	store64(table + 40, first + self->gpt_size / 512 - 1);
	table[128] = 0xf2;
	table[128 + 16] = 0xa2;
	store64(table + 128 + 32, neighbor);
	store64(table + 128 + 40, neighbor + 15);
	for (int alternate = 0; alternate < 2; alternate++) {
		uint64_t header = alternate ? last_lba : 1;
		uint64_t entries = alternate ? last_lba - GPT_ARRAY_BYTES / 512 : 2;

		memset(block, 0, sizeof(block));
		memcpy(block, "EFI PART", 8);
		store32(block + 8, 0x10000);
		store32(block + 12, 92);
		store64(block + 24, header);
		store64(block + 32, alternate ? 1 : last_lba);
		store64(block + 40, 34);
		store64(block + 48, last_lba - 33);
		block[56] = 0x57;
		store64(block + 72, entries);
		store32(block + 80, 128);
		store32(block + 84, 128);
		store32(block + 88, gpt_crc(table, sizeof(table)));
		store32(block + 16, gpt_crc(block, 92));
		ASSERT_EQ(sizeof(block), pwrite(fd, block, sizeof(block), header * 512));
		ASSERT_EQ(sizeof(table), pwrite(fd, table, sizeof(table), entries * 512));
	}
	memset(block, 0x9e, sizeof(block));
	ASSERT_EQ(sizeof(block), pwrite(fd, block, sizeof(block), neighbor * 512));
	ASSERT_EQ(0, fsync(fd));
}

static uint64_t gpt_length_at(struct __test_metadata *_metadata,
			      struct _test_data_shrink_fault *self, bool alternate,
			      uint64_t *offset)
{
	unsigned char block[512], table[GPT_ARRAY_BYTES];
	uint64_t last_lba = self->gpt_capacity / 512 - 1;
	uint64_t header = alternate ? last_lba : 1;
	uint64_t entries = alternate ? last_lba - GPT_ARRAY_BYTES / 512 : 2;
	uint32_t crc;
	uint64_t start, end, new_size = self->grow ? IMAGE_SIZE : SHRINK_SIZE;

	if (self->grow_tables)
		new_size = TABLE_GROW_SIZE;

	ASSERT_EQ(sizeof(block), pread(self->image_fd, block, sizeof(block), header * 512));
	if (memcmp(block, "EFI PART", 8) || get32(block + 12) != 92)
		return 0;
	crc = get32(block + 16);
	store32(block + 16, 0);
	if (gpt_crc(block, 92) != crc)
		return 0;
	ASSERT_EQ(entries, get64(block + 72));
	ASSERT_EQ(sizeof(table), pread(self->image_fd, table, sizeof(table), entries * 512));
	if (gpt_crc(table, sizeof(table)) != get32(block + 88))
		return 0;
	start = get64(table + 32);
	end = get64(table + 40);
	if (offset) {
		ASSERT_TRUE(start == GPT_OFFSET / 512 || start == GPT_MOVE_OFFSET / 512 ||
			    start == GPT_FRONT_OFFSET / 512 || start == self->gpt_start / 512 ||
			    start == self->gpt_target / 512);
		*offset = start * 512;
	} else {
		ASSERT_EQ(GPT_OFFSET / 512, start);
	}
	if (self->both_ends) {
		uint64_t old_end = self->gpt_start + self->gpt_size;
		uint64_t new_end = self->gpt_target + self->gpt_new_size;
		uint64_t cover_start = self->gpt_start < self->gpt_target ?
			self->gpt_start : self->gpt_target;
		uint64_t cover_end = old_end > new_end ? old_end : new_end;

		ASSERT_TRUE((start * 512 == self->gpt_start && (end + 1) * 512 == old_end) ||
			    (start * 512 == self->gpt_target && (end + 1) * 512 == new_end) ||
			    (start * 512 == cover_start && (end + 1) * 512 == cover_end));
	} else if (self->gpt_front && start == GPT_FRONT_OFFSET / 512) {
		ASSERT_EQ((GPT_OFFSET + IMAGE_SIZE) / 512 - 1, end);
	} else if (self->front_grow) {
		ASSERT_EQ(self->gpt_neighbor / 512 - 1, end);
	} else {
		ASSERT_TRUE(end == start + self->gpt_size / 512 - 1 ||
			    end == start + new_size / 512 - 1);
	}
	ASSERT_EQ(self->gpt_neighbor / 512, get64(table + 128 + 32));
	ASSERT_EQ(self->gpt_neighbor / 512 + 15, get64(table + 128 + 40));
	return (end - start + 1) * 512;
}

static uint64_t gpt_length(struct __test_metadata *_metadata,
			   struct _test_data_shrink_fault *self, bool alternate)
{
	return gpt_length_at(_metadata, self, alternate, NULL);
}

static void bind_gpt(struct __test_metadata *_metadata, struct _test_data_shrink_fault *self,
		     int source, bool direct, char *part, size_t part_len)
{
	struct loop_info64 info = { .lo_flags = LO_FLAGS_PARTSCAN };
	char loop[32];
	int fd;

	self->loop = loop_bind(source);
	ASSERT_LE(0, self->loop);
	snprintf(loop, sizeof(loop), "/dev/loop%d", self->loop);
	fd = open(loop, O_RDWR);
	ASSERT_LE(0, fd);
	if (direct)
		ASSERT_EQ(0, ioctl(fd, LOOP_SET_DIRECT_IO, 1));
	ASSERT_EQ(0, ioctl(fd, LOOP_SET_STATUS64, &info));
	close(fd);
	snprintf(part, part_len, "/dev/loop%dp1", self->loop);
}

static void stop_disk(struct _test_data_shrink_fault *self)
{
	int status;

	/* Kill the server before unmounting: cleanup must not flush its cache. */
	if (self->server > 0) {
		kill(self->server, SIGTERM);
		waitpid(self->server, &status, 0);
		self->server = -1;
	}
	if (self->client > 0) {
		waitpid(self->client, &status, 0);
		self->client = -1;
	}
	if (self->mount_fd >= 0) {
		close(self->mount_fd);
		self->mount_fd = -1;
	}
	if (self->mounted) {
		umount(self->mountpoint);
		self->mounted = false;
	}
	if (self->command == FS_IOC_CHANGE_PARTITION && self->loop >= 0) {
		loop_clear(self->loop);
		self->loop = -1;
	}
	if (self->nbd_fd >= 0) {
		if (self->owned)
			ioctl(self->nbd_fd, NBD_CLEAR_SOCK);
		close(self->nbd_fd);
		self->nbd_fd = -1;
		self->owned = false;
	}
}

FIXTURE_SETUP(shrink_fault)
{
	self->image_fd = -1;
	self->nbd_fd = -1;
	self->mount_fd = -1;
	self->loop = -1;
	self->server = -1;
	self->client = -1;
	self->disk = MAP_FAILED;
	if (geteuid())
		SKIP(return, "requires root");
	if (system("mkfs.fat --help >/dev/null 2>&1") ||
	    system("fsck.fat --help >/dev/null 2>&1"))
		SKIP(return, "requires dosfstools");
	ASSERT_EQ(0, unshare(CLONE_NEWNS));
	ASSERT_EQ(0, mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL));
	strcpy(self->dir, "/tmp/fat-fault.XXXXXX");
	ASSERT_NE(NULL, mkdtemp(self->dir));
	snprintf(self->image, sizeof(self->image), "%s/image", self->dir);
	snprintf(self->mountpoint, sizeof(self->mountpoint), "%s/mnt", self->dir);
	ASSERT_EQ(0, mkdir(self->mountpoint, 0700));
	self->image_fd = open(self->image, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	ASSERT_LE(0, self->image_fd);
	self->disk = mmap(NULL, sizeof(*self->disk), PROT_READ | PROT_WRITE,
			  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(MAP_FAILED, self->disk);
	/* Check availability; start_disk claims a device with NBD_SET_SOCK. */
	for (int i = 0; i < 16; i++) {
		snprintf(self->nbd, sizeof(self->nbd), "/dev/nbd%d", i);
		self->nbd_fd = open(self->nbd, O_RDWR | O_CLOEXEC);
		if (self->nbd_fd >= 0)
			break;
	}
	if (self->nbd_fd < 0)
		SKIP(return, "requires CONFIG_BLK_DEV_NBD and /dev/nbd*");
	close(self->nbd_fd);
	self->nbd_fd = -1;
}

FIXTURE_TEARDOWN(shrink_fault)
{
	stop_disk(self);
	if (self->loop >= 0)
		loop_clear(self->loop);
	if (self->disk != MAP_FAILED)
		munmap(self->disk, sizeof(*self->disk));
	if (self->image_fd >= 0)
		close(self->image_fd);
	if (self->dir[0]) {
		unlink(self->image);
		rmdir(self->mountpoint);
		rmdir(self->dir);
	}
}

static unsigned char expected_byte(struct _test_data_shrink_fault *self, unsigned int offset)
{
	if (self->gpt_front || self->gpt_overlap || self->front_grow || self->both_ends ||
	    self->command == FAT_IOCTL_MOVE_CLUSTERS ||
	    self->change.old_start != self->change.new_start)
		return 0xa5 ^ (offset / 512);
	return 0xa5;
}

static struct fs_partition_change gpt_request(const struct _test_data_shrink_fault *self)
{
	struct fs_partition_change req = {
		.old_start = self->gpt_start,
		.old_size = self->gpt_size,
		.new_start = self->gpt_target,
		.new_size = self->gpt_size,
	};

	if (self->both_ends)
		req.new_size = self->gpt_new_size;
	else if (self->gpt_front)
		req.new_size = GPT_FRONT_SIZE;
	else if (self->front_grow)
		req.new_size += FRONT_GROW_BYTES;
	else if (self->grow_tables)
		req.new_size = TABLE_GROW_SIZE;
	else if (req.old_start == req.new_start)
		req.new_size = self->grow ? IMAGE_SIZE : SHRINK_SIZE;
	if (self->gpt_journal) {
		req.scratch_start = GPT_JOURNAL_OFFSET;
		req.flags = FS_PARTITION_CHANGE_JOURNAL;
	} else if (self->gpt_overlap) {
		req.scratch_start = GPT_MOVE_OFFSET;
	}
	return req;
}

static int run_operation(struct _test_data_shrink_fault *self, int fd)
{
	if (self->command == FS_IOC_CHANGE_PARTITION) {
		struct fs_partition_change req = gpt_request(self);

		return ioctl(self->mount_fd, self->command, &req);
	}
	if (self->command == FAT_IOCTL_MOVE_CLUSTERS)
		return ioctl(fd, self->command, &self->move);
	return ioctl(self->mount_fd, FAT_IOCTL_CHANGE_VOLUME, &self->change);
}

static void prepare_tail(struct __test_metadata *_metadata,
			 struct _test_data_shrink_fault *self,
			 const struct _fixture_variant_shrink_fault *variant)
{
	uint32_t start = le16toh(self->boot.reserved);
	uint32_t data_start = start + self->boot.fats * le32toh(self->boot.fat32.length);
	uint32_t last = IMAGE_SIZE / 512 - data_start + 1;
	uint32_t value;
	char data[512];

	self->change = (struct fat_volume_change) {
		.old_size = IMAGE_SIZE,
		.new_size = SHRINK_SIZE,
		.flags = variant->relocate ? FAT_VOLUME_CHANGE_RELOCATE_TAIL : 0,
	};
	self->command = FAT_IOCTL_CHANGE_VOLUME;
	strcpy(self->data_path, variant->directory ?
	       "directory/preserved long filename" : "preserved long filename");
	if (variant->defrag) {
		self->command = FAT_IOCTL_MOVE_CLUSTERS;
		self->move = (struct fat_move_clusters) {
			.file_cluster = variant->interior ? 5 : 0,
			.dest_cluster = 128,
			.count = 2,
		};
	}
	if (variant->front) {
		self->change.new_start = FRONT_START;
		self->change.new_size = IMAGE_SIZE - FRONT_START;
		if (variant->reverse) {
			/* Put the first directory cluster in the replacement FAT area. */
			value = htole32(FRONT_START / 512);
			ASSERT_EQ(4, pwrite(self->image_fd, &value, 4,
					    le16toh(self->boot.fat32.info_sector) * 512 +
					    offsetof(struct fat_boot_fsinfo, next_cluster)));
			ASSERT_EQ(0, fsync(self->image_fd));
		}
	}
	if (variant->volume) {
		self->change.new_size = IMAGE_SIZE;
		self->change.old_start = variant->reverse ? VOLUME_OFFSET : 0;
		self->change.new_start = variant->reverse ? 0 : VOLUME_OFFSET;
	}
	if (!variant->relocate)
		return;
	if (variant->root) {
		ASSERT_EQ(sizeof(data), pread(self->image_fd, data, sizeof(data),
					      (off_t)data_start * 512));
		ASSERT_EQ(sizeof(data), pwrite(self->image_fd, data, sizeof(data),
					       (data_start + (uint64_t)last - 2) * 512));
		for (unsigned int copy = 0; copy < self->boot.fats; copy++) {
			off_t base = (start + (uint64_t)copy *
				le32toh(self->boot.fat32.length)) * 512;

			value = 0;
			ASSERT_EQ(4, pwrite(self->image_fd, &value, 4, base + 8));
			value = htole32(EOF_FAT32);
			ASSERT_EQ(4, pwrite(self->image_fd, &value, 4, base + last * 4));
		}
		value = htole32(last);
		ASSERT_EQ(4, pwrite(self->image_fd, &value, 4,
				    offsetof(struct fat_boot_sector, fat32.root_cluster)));
		ASSERT_EQ(4, pwrite(self->image_fd, &value, 4,
				    le16toh(self->boot.fat32.backup_boot) * 512 +
				    offsetof(struct fat_boot_sector, fat32.root_cluster)));
	} else {
		value = htole32(last - (variant->two_tail ? 2 : 1));
		ASSERT_EQ(4, pwrite(self->image_fd, &value, 4,
				    le16toh(self->boot.fat32.info_sector) * 512 +
				    offsetof(struct fat_boot_fsinfo, next_cluster)));
	}
	ASSERT_EQ(0, fsync(self->image_fd));
}

static uint64_t growth_fat_offset(const struct fat_boot_sector *boot,
				  uint64_t start, unsigned int copy)
{
	uint32_t fat_length = le32toh(boot->fat32.length);
	uint32_t reserved = le16toh(boot->reserved);
	uint32_t first = GROW_OLD_SIZE / 512 - reserved - boot->fats * fat_length +
		FAT_START_ENT;

	return start + (reserved + (uint64_t)copy * fat_length) * 512 +
		first * sizeof(uint32_t);
}

static void prepare_growth(struct __test_metadata *_metadata,
			   struct _test_data_shrink_fault *self, uint64_t start)
{
	struct fat_boot_sector *boot = &self->boot;
	uint32_t unused[GROW_SECTORS];
	uint32_t unknown = htole32(UINT32_MAX);
	uint16_t backup = le16toh(boot->fat32.backup_boot);
	uint16_t info = le16toh(boot->fat32.info_sector);
	int fd = self->image_fd;

	ASSERT_EQ(1, boot->sec_per_clus);
	ASSERT_EQ(IMAGE_SIZE / 512, le32toh(boot->total_sect));
	boot->total_sect = htole32(GROW_OLD_SIZE / 512);
	ASSERT_EQ(sizeof(*boot), pwrite(fd, boot, sizeof(*boot), start));
	ASSERT_EQ(sizeof(*boot), pwrite(fd, boot, sizeof(*boot), start + backup * 512));
	ASSERT_EQ(sizeof(unknown), pwrite(fd, &unknown, sizeof(unknown),
					  start + info * 512 +
					  offsetof(struct fat_boot_fsinfo, free_clusters)));

	/* The unexposed entries need not contain valid FAT values. */
	for (unsigned int i = 0; i < GROW_SECTORS; i++)
		unused[i] = htole32(BAD_FAT32);
	for (unsigned int copy = 0; copy < boot->fats; copy++) {
		uint64_t offset = growth_fat_offset(boot, start, copy);

		ASSERT_EQ(sizeof(unused), pwrite(fd, unused, sizeof(unused), offset));
	}
	ASSERT_EQ(0, fsync(fd));
}

static void check_growth_fats(struct __test_metadata *_metadata,
			      struct _test_data_shrink_fault *self, uint64_t start)
{
	uint32_t primary[GROW_SECTORS], mirror[GROW_SECTORS];
	int fd = self->image_fd;

	ASSERT_EQ(sizeof(primary), pread(fd, primary, sizeof(primary),
					 growth_fat_offset(&self->boot, start, 0)));
	for (unsigned int i = 0; i < GROW_SECTORS; i++)
		ASSERT_NE(BAD_FAT32, le32toh(primary[i]) & 0x0fffffff);
	for (unsigned int i = 1; i < self->boot.fats; i++) {
		ASSERT_EQ(sizeof(mirror), pread(fd, mirror, sizeof(mirror),
						growth_fat_offset(&self->boot, start, i)));
		ASSERT_EQ(0, memcmp(primary, mirror, sizeof(primary)));
	}
}

static void fragment_staging_space(struct __test_metadata *_metadata,
				   struct _test_data_shrink_fault *self, uint64_t start)
{
	struct fat_boot_sector *boot = &self->boot;
	uint32_t length = le32toh(boot->fat32.length);
	uint32_t reserved = le16toh(boot->reserved);
	uint32_t data_start = reserved + boot->fats * length;
	uint32_t spc = boot->sec_per_clus;
	uint32_t max_cluster = (le32toh(boot->total_sect) - data_start) / spc + FAT_START_ENT;
	uint32_t first = FAT_START_ENT + FRONT_GROW_BYTES / (spc * 512) + 128;
	uint32_t unknown = htole32(UINT32_MAX);
	uint32_t *fat = malloc(length * 512);

	ASSERT_NE(NULL, fat);
	/* Leave the replacement metadata range clear and break up its data area. */
	for (unsigned int copy = 0; copy < boot->fats; copy++) {
		off_t offset = start + (reserved + copy * length) * 512;

		ASSERT_EQ(length * 512, pread(self->image_fd, fat, length * 512, offset));
		for (uint32_t c = first; c < max_cluster; c += 128) {
			ASSERT_EQ(0, fat[c]);
			fat[c] = htole32(BAD_FAT32);
		}
		ASSERT_EQ(length * 512, pwrite(self->image_fd, fat, length * 512, offset));
	}
	free(fat);
	ASSERT_EQ(sizeof(unknown), pwrite(self->image_fd, &unknown, sizeof(unknown),
					  start + le16toh(boot->fat32.info_sector) * 512 +
					  offsetof(struct fat_boot_fsinfo, free_clusters)));
	ASSERT_EQ(0, fsync(self->image_fd));
}

static void start_disk(struct __test_metadata *_metadata,
		       struct _test_data_shrink_fault *self,
		       const struct _fixture_variant_shrink_fault *variant)
{
	char cmd[192], data[8192];
	int sock[2], ready[2], fd;
	uint64_t bytes;
	uint64_t capacity = IMAGE_SIZE + (variant->volume ? VOLUME_OFFSET : 0);
	unsigned int spc = variant->sectors_per_cluster ?: 1;
	char part[32];
	const char *device = self->nbd;
	bool staged = variant->front || variant->volume || variant->gpt_move ||
		variant->gpt_front || variant->gpt_overlap || variant->gpt_journal ||
		variant->grow_tables || variant->front_grow || variant->both_ends;

	ASSERT_EQ(0, ftruncate(self->image_fd, 0));
	self->gpt_front = variant->gpt_front;
	self->gpt_overlap = variant->gpt_overlap || variant->gpt_journal;
	self->gpt_journal = variant->gpt_journal;
	self->grow = variant->grow;
	self->grow_tables = variant->grow_tables;
	self->front_grow = variant->front_grow;
	self->both_ends = variant->both_ends;
	self->fragmented = variant->fragmented;
	if (variant->gpt) {
		capacity = GPT_DISK_SIZE;
		self->gpt_size = IMAGE_SIZE;
		self->gpt_start = GPT_OFFSET;
		self->gpt_target = variant->gpt_front ? GPT_FRONT_OFFSET : GPT_OFFSET;
		self->gpt_neighbor = GPT_OFFSET + IMAGE_SIZE;
		self->command = FS_IOC_CHANGE_PARTITION;
		if (variant->front_grow) {
			self->gpt_start += FRONT_GROW_BYTES;
			self->gpt_neighbor += FRONT_GROW_BYTES;
		}
		if (variant->gpt_move || variant->gpt_overlap)
			capacity += GPT_MOVE_OFFSET;
		if (variant->gpt_move)
			self->gpt_target = GPT_MOVE_OFFSET;
		if (variant->gpt_overlap) {
			self->gpt_start = variant->reverse ? GPT_FRONT_OFFSET : GPT_OFFSET;
			self->gpt_target = variant->reverse ? GPT_OFFSET : GPT_FRONT_OFFSET;
			self->gpt_neighbor = GPT_FRONT_OFFSET + IMAGE_SIZE;
		}
		if (variant->gpt_journal) {
			uint64_t high = variant->write_through ? GPT_FRONT_OFFSET :
				GPT_OFFSET + 512;

			self->gpt_start = variant->reverse ? high : GPT_OFFSET;
			self->gpt_target = variant->reverse ? GPT_OFFSET : high;
			self->gpt_size = GPT_JOURNAL_IMAGE;
			self->gpt_neighbor = high + self->gpt_size;
			capacity = self->gpt_neighbor + (1UL << 20);
		}
		if (variant->both_ends) {
			uint64_t new_end, rear = spc > 1 ? BOTH_REAR_BYTES * 3 / 4 :
				BOTH_REAR_BYTES;

			self->gpt_start += FRONT_GROW_BYTES;
			self->gpt_target = variant->head_grow ?
				self->gpt_start - FRONT_GROW_BYTES :
				self->gpt_start + FRONT_GROW_BYTES;
			self->gpt_neighbor = self->gpt_start + self->gpt_size;
			new_end = variant->tail_grow ? self->gpt_neighbor + rear :
				self->gpt_neighbor - rear;
			self->gpt_new_size = new_end - self->gpt_target;
			if (variant->tail_grow)
				self->gpt_neighbor = new_end;
		}
		self->gpt_capacity = capacity;
		ASSERT_EQ(0, ftruncate(self->image_fd, capacity));
		snprintf(cmd, sizeof(cmd),
			 "mkfs.fat -F 32 -s %u --offset=%llu %s %llu >/dev/null 2>&1", spc,
			 (unsigned long long)self->gpt_start / 512, self->image,
			 (unsigned long long)self->gpt_size / 1024);
		ASSERT_EQ(0, system(cmd));
		ASSERT_EQ(sizeof(self->boot), pread(self->image_fd, &self->boot,
						    sizeof(self->boot), self->gpt_start));
		if (variant->grow) {
			prepare_growth(_metadata, self, self->gpt_start);
			self->gpt_size = GROW_OLD_SIZE;
			self->gpt_neighbor += 1UL << 20;
		}
		if (variant->grow_tables)
			self->gpt_neighbor = GPT_OFFSET + TABLE_GROW_SIZE;
		strcpy(self->data_path, variant->directory ?
		       "directory/preserved long filename" : "preserved long filename");
		prepare_gpt(_metadata, self);
		if (variant->gpt_front && variant->reverse) {
			uint32_t next = htole32(FRONT_START / 512);
			off_t info = GPT_OFFSET + le16toh(self->boot.fat32.info_sector) * 512;

			/* Put directory clusters in the replacement metadata area. */
			ASSERT_EQ(4, pwrite(self->image_fd, &next, 4,
					    info + offsetof(struct fat_boot_fsinfo, next_cluster)));
			ASSERT_EQ(0, fsync(self->image_fd));
		}
		if (variant->gpt_only_backup) {
			ASSERT_EQ(1, pwrite(self->image_fd, "?", 1, 512));
			ASSERT_EQ(0, fsync(self->image_fd));
		}
	} else {
		ASSERT_EQ(0, ftruncate(self->image_fd, IMAGE_SIZE));
		snprintf(cmd, sizeof(cmd), "mkfs.fat -F 32 -s %u %s >/dev/null 2>&1",
			 spc, self->image);
		ASSERT_EQ(0, system(cmd));
		ASSERT_EQ(sizeof(self->boot), pread(self->image_fd, &self->boot,
						    sizeof(self->boot), 0));
		prepare_tail(_metadata, self, variant);
		if (variant->grow) {
			prepare_growth(_metadata, self, 0);
			self->change.old_size = GROW_OLD_SIZE;
			self->change.new_size = IMAGE_SIZE;
		}
		if (variant->grow_tables) {
			self->change.new_size = TABLE_GROW_SIZE;
			capacity = TABLE_GROW_SIZE;
		}
		if (variant->both_ends && !variant->head_grow) {
			self->change.new_start = FRONT_GROW_BYTES;
			self->change.new_size = IMAGE_SIZE - FRONT_GROW_BYTES - BOTH_REAR_BYTES;
		}
		ASSERT_EQ(0, ftruncate(self->image_fd, capacity));
	}
	if (variant->fragmented)
		fragment_staging_space(_metadata, self, variant->gpt ? self->gpt_start : 0);
	memset(self->disk, 0, sizeof(*self->disk));
	self->disk->write_through = variant->write_through;
	self->disk->reverse = variant->reverse;
	self->disk->host_cache = staged;
	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sock));
	ASSERT_EQ(0, pipe(ready));
	for (int i = 0; i < 16; i++) {
		snprintf(self->nbd, sizeof(self->nbd), "/dev/nbd%d", i);
		self->nbd_fd = open(self->nbd, O_RDWR | O_CLOEXEC);
		if (self->nbd_fd < 0)
			continue;
		if (!ioctl(self->nbd_fd, NBD_SET_SOCK, sock[0])) {
			self->owned = true;
			break;
		}
		close(self->nbd_fd);
		self->nbd_fd = -1;
	}
	ASSERT_TRUE(self->owned);
	ASSERT_EQ(0, ioctl(self->nbd_fd, NBD_SET_BLKSIZE, 512));
	ASSERT_EQ(0, ioctl(self->nbd_fd, NBD_SET_SIZE, capacity));
	ASSERT_EQ(0, ioctl(self->nbd_fd, NBD_SET_FLAGS,
			   NBD_FLAG_HAS_FLAGS | NBD_FLAG_SEND_FLUSH));
	ASSERT_EQ(0, ioctl(self->nbd_fd, NBD_SET_TIMEOUT, staged ? 30 : 1));
	self->server = fork();
	ASSERT_LE(0, self->server);
	if (!self->server) {
		close(sock[0]);
		close(self->nbd_fd);
		close(ready[0]);
		close(ready[1]);
		fault_serve(sock[1], self->image_fd, capacity, self->disk);
	}
	self->client = fork();
	ASSERT_LE(0, self->client);
	if (!self->client) {
		close(sock[0]);
		close(sock[1]);
		close(ready[0]);
		if (write(ready[1], "r", 1) != 1)
			_exit(1);
		close(ready[1]);
		ioctl(self->nbd_fd, NBD_DO_IT);
		_exit(0);
	}
	close(sock[0]);
	close(sock[1]);
	close(ready[1]);
	ASSERT_EQ(1, read(ready[0], data, 1));
	close(ready[0]);
	/* NBD_DO_IT publishes capacity after starting its receive workers. */
	for (int i = 0; i < 5000; i++) {
		ASSERT_EQ(0, ioctl(self->nbd_fd, BLKGETSIZE64, &bytes));
		if (bytes == capacity)
			break;
		poll(NULL, 0, 1);
	}
	ASSERT_EQ(capacity, bytes);
	if (variant->gpt) {
		bind_gpt(_metadata, self, self->nbd_fd, true, part, sizeof(part));
		device = part;
	}
	ASSERT_EQ(0, mount(device, self->mountpoint, "vfat", 0, "usefree"));
	self->mounted = true;
	self->mount_fd = open(self->mountpoint, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, self->mount_fd);
	if (variant->directory) {
		ASSERT_EQ(0, mkdirat(self->mount_fd, "directory", 0700));
		ASSERT_EQ(0, mkdirat(self->mount_fd, "directory/nested", 0700));
	}
	fd = openat(self->mount_fd, self->data_path, O_CREAT | O_RDWR, 0600);
	ASSERT_LE(0, fd);
	for (unsigned int i = 0; i < sizeof(data); i++)
		data[i] = expected_byte(self, i);
	ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
	if ((variant->gpt && !variant->grow && !variant->grow_tables && !variant->front_grow) ||
	    variant->both_ends) {
		uint32_t data_start = le16toh(self->boot.reserved) +
			self->boot.fats * le32toh(self->boot.fat32.length);
		struct fat_move_clusters tail = {
			.dest_cluster = (le32toh(self->boot.total_sect) - data_start) / spc +
				FAT_START_ENT - 1,
			.count = 1,
		};

		if (variant->gpt_front)
			tail.dest_cluster = FAT_START_ENT + FRONT_START / 512 - data_start;
		ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_MOVE_CLUSTERS, &tail));
		if (variant->gpt_overlap) {
			/* One copy will overwrite the boot sector or live file data. */
			tail.dest_cluster = FAT_START_ENT + FRONT_START / 512 - data_start;
			tail.file_cluster = 1;
			ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_MOVE_CLUSTERS, &tail));
		}
	}
	ASSERT_EQ(0, fsync(fd));
	close(fd);
	ASSERT_EQ(0, syncfs(self->mount_fd));
	ASSERT_EQ(0, fsync(self->nbd_fd));
	if ((variant->front_grow || (variant->both_ends && variant->head_grow)) && !variant->gpt) {
		struct fat_volume_change setup = {
			.old_size = IMAGE_SIZE,
			.new_start = FRONT_START,
			.new_size = IMAGE_SIZE - FRONT_START,
		};

		ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_CHANGE_VOLUME, &setup));
		self->change.old_start = setup.new_start;
		self->change.old_size = setup.new_size;
		self->change.new_start = setup.new_start - FRONT_GROW_BYTES;
		self->change.new_size = setup.new_size + FRONT_GROW_BYTES;
		if (variant->both_ends) {
			setup.old_start = setup.new_start;
			setup.old_size = setup.new_size;
			setup.new_size -= BOTH_REAR_BYTES;
			setup.flags = FAT_VOLUME_CHANGE_RELOCATE_TAIL;
			ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_CHANGE_VOLUME, &setup));
			self->change.old_size = setup.new_size;
			self->change.new_start = 0;
			self->change.new_size = IMAGE_SIZE;
		}
		return;
	}
	if (self->change.old_start) {
		struct fat_volume_change setup = {
			.old_size = IMAGE_SIZE,
			.new_start = self->change.old_start,
			.new_size = IMAGE_SIZE,
		};

		ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_CHANGE_VOLUME, &setup));
	}
}

static unsigned int count_free(struct __test_metadata *_metadata,
			       struct _test_data_shrink_fault *self,
			       struct fat_boot_sector *boot, uint64_t offset)
{
	uint32_t fat[1024], value, first, last, count = 0;
	uint32_t start = le16toh(boot->reserved);
	uint32_t data_start = start + boot->fats * le32toh(boot->fat32.length);
	uint32_t max_cluster = (le32toh(boot->total_sect) - data_start) /
		boot->sec_per_clus + FAT_START_ENT;

	for (first = 0; first < max_cluster; first += 1024) {
		ASSERT_EQ(sizeof(fat), pread(self->image_fd, fat, sizeof(fat),
					     offset + (off_t)start * 512 + first * 4));
		last = first + 1024 < max_cluster ? first + 1024 : max_cluster;
		for (uint32_t c = first < 2 ? 2 : first; c < last; c++) {
			value = le32toh(fat[c - first]) & 0x0fffffff;
			if (!value)
				count++;
			ASSERT_FALSE(value >= max_cluster && value < BAD_FAT32);
		}
	}
	return count;
}

static unsigned int defrag_prefix(struct __test_metadata *_metadata,
				  struct _test_data_shrink_fault *self, int fd)
{
	struct fiemap *map = calloc(1, sizeof(*map) + 16 * sizeof(struct fiemap_extent));
	uint64_t data_start = le16toh(self->boot.reserved) +
		self->boot.fats * le32toh(self->boot.fat32.length);
	unsigned int prefix = 0;

	ASSERT_NE(NULL, map);
	map->fm_extent_count = 16;
	map->fm_start = self->move.file_cluster * 512;
	map->fm_length = self->move.count * 512;
	ASSERT_EQ(0, ioctl(fd, FS_IOC_FIEMAP, map));
	for (unsigned int i = 0; i < self->move.count; i++) {
		uint64_t logical = (self->move.file_cluster + i) * 512;
		uint64_t expected = (data_start + self->move.dest_cluster - 2 + i) * 512;
		uint64_t original = (data_start + self->move.file_cluster + i + 1) * 512;
		uint64_t physical = 0;

		for (unsigned int j = 0; j < map->fm_mapped_extents; j++) {
			struct fiemap_extent *ex = &map->fm_extents[j];

			if (logical >= ex->fe_logical && logical < ex->fe_logical + ex->fe_length)
				physical = ex->fe_physical + logical - ex->fe_logical;
		}
		if (physical == expected) {
			ASSERT_EQ(i, prefix);
			prefix++;
		} else {
			ASSERT_EQ(original, physical);
		}
	}
	free(map);
	return prefix;
}

static void recover_gpt(struct __test_metadata *_metadata,
			struct _test_data_shrink_fault *self, bool completed)
{
	struct fs_partition_change req = gpt_request(self);
	struct fat_volume_geometry geometry;
	struct fat_boot_sector boot;
	struct statfs stat;
	unsigned char block[512];
	char part[32], data[8192], cmd[192];
	uint64_t primary, backup, length;
	bool pending;
	int fd;

	stop_disk(self);
	primary = gpt_length(_metadata, self, false);
	backup = gpt_length(_metadata, self, true);
	ASSERT_TRUE(primary || backup);
	ASSERT_TRUE(!primary || primary == req.old_size || primary == req.new_size);
	ASSERT_TRUE(!backup || backup == req.old_size || backup == req.new_size);
	bind_gpt(_metadata, self, self->image_fd, false, part, sizeof(part));
	fd = open(part, O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, ioctl(fd, BLKGETSIZE64, &length));
	ASSERT_EQ(primary ? primary : backup, length);
	close(fd);
	ASSERT_EQ(sizeof(boot), pread(self->image_fd, &boot, sizeof(boot), GPT_OFFSET));
	pending = self->grow_tables && !memcmp(&boot, "FATGRW01", 8);
	if (pending) {
		ASSERT_EQ(req.new_size, primary);
		ASSERT_EQ(req.new_size, backup);
		ASSERT_EQ(-1, mount(part, self->mountpoint, "vfat", MS_RDONLY, "usefree"));
		ASSERT_EQ(EROFS, errno);
	} else {
		ASSERT_LE((uint64_t)le32toh(boot.total_sect) * 512, length);
	}
	if (self->grow && le32toh(boot.total_sect) == IMAGE_SIZE / 512)
		check_growth_fats(_metadata, self, GPT_OFFSET);
	if (completed) {
		ASSERT_EQ(req.new_size, length);
		ASSERT_EQ(req.new_size, primary);
		ASSERT_EQ(req.new_size, backup);
	}
	ASSERT_EQ(0, mount(part, self->mountpoint, "vfat", 0, "usefree"));
	self->mounted = true;
	self->mount_fd = open(self->mountpoint, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, self->mount_fd);
	if (pending) {
		ASSERT_EQ(sizeof(boot), pread(self->image_fd, &boot, sizeof(boot), GPT_OFFSET));
		ASSERT_EQ(req.new_size / 512, le32toh(boot.total_sect));
	}
	ASSERT_EQ(0, fstatfs(self->mount_fd, &stat));
	ASSERT_EQ(count_free(_metadata, self, &boot, GPT_OFFSET), stat.f_bfree);
	fd = openat(self->mount_fd, self->data_path, O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(sizeof(data), read(fd, data, sizeof(data)));
	for (unsigned int i = 0; i < sizeof(data); i++)
		ASSERT_EQ(expected_byte(self, i), (unsigned char)data[i]);
	ASSERT_EQ(0, run_operation(self, fd));
	ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(0, geometry.start);
	ASSERT_EQ(req.new_size, geometry.size);
	close(fd);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;
	fd = open(part, O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, ioctl(fd, BLKGETSIZE64, &length));
	ASSERT_EQ(req.new_size, length);
	close(fd);
	ASSERT_EQ(req.new_size, gpt_length(_metadata, self, false));
	ASSERT_EQ(req.new_size, gpt_length(_metadata, self, true));
	if (self->grow)
		check_growth_fats(_metadata, self, GPT_OFFSET);
	ASSERT_EQ(sizeof(block), pread(self->image_fd, block, sizeof(block),
				       self->gpt_neighbor));
	for (unsigned int i = 0; i < sizeof(block); i++)
		ASSERT_EQ(0x9e, block[i]);

	/* Acknowledge only the dirty bit retained from the simulated crash. */
	ASSERT_EQ(sizeof(boot), pread(self->image_fd, &boot, sizeof(boot), GPT_OFFSET));
	if (self->grow_tables)
		ASSERT_GT(le32toh(boot.fat32.length), le32toh(self->boot.fat32.length));
	boot.fat32.state &= ~1;
	ASSERT_EQ(1, pwrite(self->image_fd, &boot.fat32.state, 1,
			    GPT_OFFSET + offsetof(struct fat_boot_sector, fat32.state)));
	ASSERT_EQ(0, fsync(self->image_fd));
	snprintf(cmd, sizeof(cmd), "fsck.fat -n %s >%s/fsck.log 2>&1", part, self->dir);
	ASSERT_EQ(0, system(cmd));
	snprintf(cmd, sizeof(cmd), "%s/fsck.log", self->dir);
	unlink(cmd);
	loop_clear(self->loop);
	self->loop = -1;
}

static void check_gpt_start(struct __test_metadata *_metadata,
			    struct _test_data_shrink_fault *self, uint64_t expected)
{
	char path[64];
	unsigned long long start;
	FILE *start_file;

	snprintf(path, sizeof(path), "/sys/class/block/loop%dp1/start", self->loop);
	start_file = fopen(path, "r");
	ASSERT_NE(NULL, start_file);
	ASSERT_EQ(1, fscanf(start_file, "%llu", &start));
	fclose(start_file);
	ASSERT_EQ(expected, start * 512);
}

static void replay_gpt_journal(struct __test_metadata *_metadata,
			       struct _test_data_shrink_fault *self)
{
	struct fs_partition_change req = gpt_request(self);
	char whole[32], path[64];
	int raw;

	snprintf(path, sizeof(path), "/sys/class/block/loop%dp1/start", self->loop);
	ASSERT_EQ(-1, access(path, F_OK));
	ASSERT_EQ(ENOENT, errno);
	snprintf(whole, sizeof(whole), "/dev/loop%d", self->loop);
	raw = open(whole, O_RDWR | O_EXCL);
	ASSERT_LE(0, raw);
	req.flags |= FS_PARTITION_CHANGE_RECOVER;
	ASSERT_EQ(0, ioctl(raw, FS_IOC_CHANGE_PARTITION, &req));
	close(raw);
	check_gpt_start(_metadata, self, self->gpt_target);
}

static void recover_gpt_start_change(struct __test_metadata *_metadata,
				     struct _test_data_shrink_fault *self, bool completed)
{
	struct fat_boot_sector boot, boot_backup;
	unsigned char block[512], data[8192];
	uint64_t primary_start = 0, backup_start = 0, selected, length;
	char part[32], cmd[192];
	uint64_t target = self->gpt_target;
	uint64_t new_size = self->gpt_front ? GPT_FRONT_SIZE : self->gpt_size;
	uint64_t primary, backup;
	uint32_t sectors = le32toh(self->boot.total_sect);
	off_t backup_offset;
	int fd;
	bool locator = false;

	stop_disk(self);
	primary = gpt_length_at(_metadata, self, false, &primary_start);
	backup = gpt_length_at(_metadata, self, true, &backup_start);
	ASSERT_TRUE(primary || backup);
	if (self->gpt_overlap && !self->gpt_journal && primary && backup) {
		ASSERT_FALSE(primary_start == self->gpt_start && backup_start == target);
		ASSERT_FALSE(backup_start == self->gpt_start && primary_start == target);
	}
	if (primary)
		ASSERT_EQ(primary_start == target ? new_size : self->gpt_size, primary);
	if (backup)
		ASSERT_EQ(backup_start == target ? new_size : self->gpt_size, backup);
	if (self->gpt_front)
		sectors -= FRONT_START / 512;
	if (self->gpt_front) {
		ASSERT_EQ(sizeof(block), pread(self->image_fd, block, sizeof(block), GPT_OFFSET));
		locator = !memcmp(block, "FATGPT01", 8);
		if (primary_start == target || backup_start == target)
			ASSERT_TRUE(locator);
	}
	selected = primary ? primary_start : backup_start;
	if (completed) {
		ASSERT_EQ(target, primary_start);
		ASSERT_EQ(target, backup_start);
	}
	bind_gpt(_metadata, self, self->image_fd, false, part, sizeof(part));
	if (self->gpt_journal) {
		ASSERT_EQ(sizeof(block), pread(self->image_fd, block, sizeof(block),
					       GPT_JOURNAL_OFFSET));
		if (!memcmp(block, "GPTMV001", 8)) {
			ASSERT_FALSE(completed);
			replay_gpt_journal(_metadata, self);
			selected = target;
		}
	}
	check_gpt_start(_metadata, self, selected);
	ASSERT_EQ(0, mount(part, self->mountpoint, "vfat", 0, "usefree"));
	self->mounted = true;
	self->mount_fd = open(self->mountpoint, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, self->mount_fd);
	fd = openat(self->mount_fd, self->data_path, O_RDWR);
	ASSERT_LE(0, fd);
	ASSERT_EQ(sizeof(data), pread(fd, data, sizeof(data), 0));
	for (unsigned int i = 0; i < sizeof(data); i++)
		ASSERT_EQ(expected_byte(self, i), data[i]);

	if (locator && selected == GPT_OFFSET) {
		struct fat_volume_change change = {
			.old_start = FRONT_START,
			.old_size = GPT_FRONT_SIZE,
			.new_start = IMAGE_SIZE,
			.new_size = GPT_FRONT_SIZE,
		};

		ASSERT_EQ(-1, ioctl(self->mount_fd, FAT_IOCTL_CHANGE_VOLUME, &change));
		ASSERT_EQ(EBUSY, errno);
	}

	/* A retry must retain new writes, including when a stale GPT copy exists. */
	ASSERT_EQ(1, pwrite(fd, "+", 1, sizeof(data)));
	ASSERT_EQ(0, fsync(fd));
	ASSERT_EQ(0, run_operation(self, fd));
	check_gpt_start(_metadata, self, target);
	ASSERT_EQ(1, pread(fd, data, 1, sizeof(data)));
	ASSERT_EQ('+', data[0]);
	close(fd);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;

	ASSERT_EQ(new_size, gpt_length_at(_metadata, self, false, &primary_start));
	ASSERT_EQ(new_size, gpt_length_at(_metadata, self, true, &backup_start));
	ASSERT_EQ(target, primary_start);
	ASSERT_EQ(target, backup_start);
	if (self->gpt_journal) {
		ASSERT_EQ(sizeof(block), pread(self->image_fd, block, sizeof(block),
					       GPT_JOURNAL_OFFSET));
		for (unsigned int i = 0; i < sizeof(block); i++)
			ASSERT_EQ(0, block[i]);
	}
	fd = open(part, O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, ioctl(fd, BLKGETSIZE64, &length));
	ASSERT_EQ(new_size, length);
	ASSERT_EQ(sizeof(boot), pread(fd, &boot, sizeof(boot), 0));
	ASSERT_EQ(target / 512, le32toh(boot.hidden));
	ASSERT_EQ(sectors, le32toh(boot.total_sect));
	backup_offset = (off_t)le16toh(boot.fat32.backup_boot) * 512;
	ASSERT_EQ(sizeof(boot_backup), pread(fd, &boot_backup, sizeof(boot_backup), backup_offset));
	ASSERT_EQ(boot.hidden, boot_backup.hidden);
	ASSERT_EQ(boot.total_sect, boot_backup.total_sect);
	close(fd);
	ASSERT_EQ(sizeof(block), pread(self->image_fd, block, sizeof(block),
				       self->gpt_neighbor));
	for (unsigned int i = 0; i < sizeof(block); i++)
		ASSERT_EQ(0x9e, block[i]);

	ASSERT_EQ(0, mount(part, self->mountpoint, "vfat", 0, "usefree"));
	self->mounted = true;
	self->mount_fd = open(self->mountpoint, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, self->mount_fd);
	fd = openat(self->mount_fd, self->data_path, O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(sizeof(data), pread(fd, data, sizeof(data), 0));
	for (unsigned int i = 0; i < sizeof(data); i++)
		ASSERT_EQ(expected_byte(self, i), data[i]);
	ASSERT_EQ(1, pread(fd, data, 1, sizeof(data)));
	ASSERT_EQ('+', data[0]);
	close(fd);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;

	/* Remove the crash dirty bit before checking space and chain consistency. */
	boot.fat32.state &= ~1;
	ASSERT_EQ(1, pwrite(self->image_fd, &boot.fat32.state, 1,
			    target + offsetof(struct fat_boot_sector, fat32.state)));
	ASSERT_EQ(0, fsync(self->image_fd));
	snprintf(cmd, sizeof(cmd), "fsck.fat -n %s >%s/fsck.log 2>&1", part, self->dir);
	ASSERT_EQ(0, system(cmd));
	snprintf(cmd, sizeof(cmd), "%s/fsck.log", self->dir);
	unlink(cmd);
	loop_clear(self->loop);
	self->loop = -1;
}

static void recover_relayout(struct __test_metadata *_metadata,
			     struct _test_data_shrink_fault *self, bool completed)
{
	struct fs_partition_change req = gpt_request(self);
	struct fat_volume_geometry geometry;
	struct fat_boot_sector boot;
	struct loop_info64 loop = {};
	struct statfs stat;
	unsigned char block[512];
	char device[32], data[8192], cmd[160];
	bool gpt = self->command == FS_IOC_CHANGE_PARTITION;
	bool published = self->both_ends && atomic_load(&self->disk->grow_publish_persist);
	uint64_t primary_start = 0, backup_start = 0, selected = 0, length;
	uint64_t expected_start, initial_start, initial_size, final_start, final_size, end;
	uint64_t primary = 0, backup = 0;
	bool bridge, located, pending, mapped;
	int fd;

	stop_disk(self);
	initial_start = gpt ? req.old_start : self->change.old_start;
	initial_size = gpt ? req.old_size : self->change.old_size;
	final_start = gpt ? req.new_start : self->change.new_start;
	final_size = gpt ? req.new_size : self->change.new_size;
	if (gpt) {
		primary = gpt_length_at(_metadata, self, false, &primary_start);
		backup = gpt_length_at(_metadata, self, true, &backup_start);
		ASSERT_TRUE(primary || backup);
		selected = primary ? primary_start : backup_start;
		length = primary ? primary : backup;
		ASSERT_TRUE(selected == req.old_start || selected == req.new_start);
		if (!self->both_ends)
			ASSERT_EQ(self->gpt_neighbor, selected + length);
		bind_gpt(_metadata, self, self->image_fd, false, device, sizeof(device));
		check_gpt_start(_metadata, self, selected);
		fd = open(device, O_RDONLY);
		ASSERT_LE(0, fd);
		ASSERT_EQ(0, ioctl(fd, BLKGETSIZE64, &end));
		ASSERT_EQ(length, end);
		close(fd);
	} else {
		length = IMAGE_SIZE;
		self->loop = loop_bind(self->image_fd);
		ASSERT_LE(0, self->loop);
		snprintf(device, sizeof(device), "/dev/loop%d", self->loop);
	}
	ASSERT_EQ(sizeof(block), pread(self->image_fd, block, sizeof(block), selected));
	bridge = gpt && !memcmp(block, "FATGPG01", 8);
	located = !memcmp(block, gpt ? "FATGPT01" : "FATFRN01", 8);
	mapped = !memcmp(block, "FATRSZ02", 8) || !memcmp(block, "FATRSG02", 8);
	pending = mapped || !memcmp(block, "FATRSZ01", 8) || !memcmp(block, "FATRSG01", 8);
	if (pending)
		ASSERT_EQ(self->fragmented, mapped);
	expected_start = 0;
	if (bridge || located) {
		expected_start = (uint64_t)get32(block + 8) * 512;
		if (bridge) {
			ASSERT_EQ(req.new_start, selected);
			ASSERT_EQ(FRONT_GROW_BYTES, expected_start);
		}
		ASSERT_EQ(sizeof(block), pread(self->image_fd, block, sizeof(block),
					       selected + expected_start));
	} else if (pending) {
		expected_start = (uint64_t)get32(block + 12) * 512;
	}
	pending |= !memcmp(block, "FATFGW01", 8);
	if (gpt && self->both_ends && pending) {
		uint64_t cover_start = req.old_start < req.new_start ?
			req.old_start : req.new_start;
		uint64_t old_end = req.old_start + req.old_size;
		uint64_t new_end = req.new_start + req.new_size;
		uint64_t cover_size = (old_end > new_end ? old_end : new_end) - cover_start;

		ASSERT_EQ(cover_start, primary_start);
		ASSERT_EQ(cover_start, backup_start);
		ASSERT_EQ(cover_size, primary);
		ASSERT_EQ(cover_size, backup);
	}
	if (gpt && !self->both_ends && selected == req.new_start && !bridge) {
		ASSERT_EQ(req.new_start, primary_start);
		ASSERT_EQ(req.new_start, backup_start);
	}
	if (pending) {
		ASSERT_EQ(-1, mount(device, self->mountpoint, "vfat", MS_RDONLY, "usefree"));
		ASSERT_EQ(EROFS, errno);
	}

	ASSERT_EQ(0, mount(device, self->mountpoint, "vfat", 0, "usefree"));
	self->mounted = true;
	self->mount_fd = open(self->mountpoint, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, self->mount_fd);
	ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(expected_start, geometry.start);
	ASSERT_LE(geometry.start + geometry.size, length);
	ASSERT_TRUE((selected + geometry.start == initial_start && geometry.size == initial_size) ||
		    (selected + geometry.start == final_start && geometry.size == final_size));
	if (completed || published) {
		ASSERT_EQ(final_size, geometry.size);
		ASSERT_EQ(final_start, selected + geometry.start);
	} else if (self->both_ends) {
		ASSERT_EQ(initial_size, geometry.size);
		ASSERT_EQ(initial_start, selected + geometry.start);
	}
	ASSERT_EQ(sizeof(boot), pread(self->image_fd, &boot, sizeof(boot),
				      selected + geometry.start));
	ASSERT_EQ(0, fstatfs(self->mount_fd, &stat));
	ASSERT_EQ(count_free(_metadata, self, &boot, selected + geometry.start), stat.f_bfree);

	fd = openat(self->mount_fd, self->data_path, O_RDWR);
	ASSERT_LE(0, fd);
	ASSERT_EQ(sizeof(data), pread(fd, data, sizeof(data), 0));
	for (unsigned int i = 0; i < sizeof(data); i++)
		ASSERT_EQ(expected_byte(self, i), (unsigned char)data[i]);
	if (bridge && !self->both_ends) {
		struct fat_volume_change direct = {
			.old_start = geometry.start,
			.old_size = geometry.size,
			.new_size = length,
		};

		ASSERT_EQ(-1, ioctl(self->mount_fd, FAT_IOCTL_CHANGE_VOLUME, &direct));
		ASSERT_EQ(EBUSY, errno);
	}
	ASSERT_EQ(1, pwrite(fd, "+", 1, sizeof(data)));
	ASSERT_EQ(0, fsync(fd));
	ASSERT_EQ(0, run_operation(self, fd));
	ASSERT_EQ(1, pread(fd, data, 1, sizeof(data)));
	ASSERT_EQ('+', data[0]);
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(gpt ? 0 : self->change.new_start, geometry.start);
	ASSERT_EQ(gpt ? req.new_size : self->change.new_size, geometry.size);
	close(fd);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;

	ASSERT_EQ(sizeof(boot), pread(self->image_fd, &boot, sizeof(boot), final_start));
	ASSERT_EQ(geometry.size / 512, le32toh(boot.total_sect));
	if (gpt) {
		ASSERT_EQ(req.new_size, gpt_length_at(_metadata, self, false, &primary_start));
		ASSERT_EQ(req.new_size, gpt_length_at(_metadata, self, true, &backup_start));
		ASSERT_EQ(final_start, primary_start);
		ASSERT_EQ(final_start, backup_start);
		check_gpt_start(_metadata, self, final_start);
		ASSERT_EQ(sizeof(block), pread(self->image_fd, block, sizeof(block),
					       self->gpt_neighbor));
		for (unsigned int i = 0; i < sizeof(block); i++)
			ASSERT_EQ(0x9e, block[i]);
		if (!self->both_ends || final_size > initial_size + FRONT_GROW_BYTES)
			ASSERT_GT(le32toh(boot.fat32.length), le32toh(self->boot.fat32.length));
	} else {
		loop.lo_offset = final_start;
		loop.lo_sizelimit = geometry.size;
		fd = open(device, O_RDWR);
		ASSERT_LE(0, fd);
		ASSERT_EQ(0, ioctl(fd, LOOP_SET_STATUS64, &loop));
		close(fd);
	}
	boot.fat32.state &= ~1;
	ASSERT_EQ(1, pwrite(self->image_fd, &boot.fat32.state, 1,
			    final_start + offsetof(struct fat_boot_sector, fat32.state)));
	ASSERT_EQ(0, fsync(self->image_fd));
	snprintf(cmd, sizeof(cmd), "fsck.fat -n %s >%s/fsck.log 2>&1", device, self->dir);
	ASSERT_EQ(0, system(cmd));
	snprintf(cmd, sizeof(cmd), "%s/fsck.log", self->dir);
	unlink(cmd);
	loop_clear(self->loop);
	self->loop = -1;
}

static void recover_disk(struct __test_metadata *_metadata,
			 struct _test_data_shrink_fault *self, bool completed, bool committed)
{
	struct fat_boot_sector boot, backup;
	struct fat_volume_geometry geometry;
	char device[32], data[8192], cmd[256];
	struct statfs stat;
	uint64_t size = self->change.new_size, start = 0, expected_start = 0;
	struct loop_info64 loop = {};
	unsigned int free;
	bool defrag = self->command == FAT_IOCTL_MOVE_CLUSTERS;
	bool moved = self->change.old_start != self->change.new_start;
	bool pending;
	int fd, check_fd;

	if (self->front_grow || self->both_ends) {
		recover_relayout(_metadata, self, completed);
		return;
	}
	if (self->command == FS_IOC_CHANGE_PARTITION) {
		if (self->gpt_start == self->gpt_target)
			recover_gpt(_metadata, self, completed);
		else
			recover_gpt_start_change(_metadata, self, completed);
		return;
	}
	if (defrag)
		size = IMAGE_SIZE;
	if (moved)
		expected_start = committed ? self->change.new_start : self->change.old_start;
	stop_disk(self);
	ASSERT_EQ(sizeof(boot), pread(self->image_fd, &boot, sizeof(boot), expected_start));
	pending = self->grow_tables && !memcmp(&boot, "FATGRW01", 8);
	if (!pending) {
		ASSERT_TRUE(le32toh(boot.total_sect) == self->change.old_size / 512 ||
			    le32toh(boot.total_sect) == size / 512);
		if (self->grow && le32toh(boot.total_sect) == IMAGE_SIZE / 512)
			check_growth_fats(_metadata, self, 0);
	}
	self->loop = loop_bind(self->image_fd);
	ASSERT_LE(0, self->loop);
	snprintf(device, sizeof(device), "/dev/loop%d", self->loop);
	if (pending) {
		ASSERT_EQ(-1, mount(device, self->mountpoint, "vfat", MS_RDONLY, "usefree"));
		ASSERT_EQ(EROFS, errno);
	} else {
		struct fat_boot_fsinfo info;
		uint64_t info_offset = expected_start + le16toh(boot.fat32.info_sector) * 512;

		ASSERT_EQ(sizeof(info), pread(self->image_fd, &info, sizeof(info),
					      info_offset));
		if (!memcmp(info.reserved1, "FATMOV01", 8)) {
			ASSERT_EQ(-1, mount(device, self->mountpoint, "vfat",
					    MS_RDONLY, "usefree"));
			ASSERT_EQ(EROFS, errno);
		}
	}
	ASSERT_EQ(0, mount(device, self->mountpoint, "vfat", 0, "usefree"));
	self->mounted = true;
	self->mount_fd = open(self->mountpoint, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, self->mount_fd);
	ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(expected_start, geometry.start);
	if (pending)
		ASSERT_EQ(size, geometry.size);
	start = geometry.start;
	ASSERT_EQ(sizeof(boot), pread(self->image_fd, &boot, sizeof(boot), start));
	ASSERT_EQ((uint64_t)le32toh(boot.total_sect) * 512, geometry.size);
	free = count_free(_metadata, self, &boot, start);
	fd = openat(self->mount_fd, self->data_path, defrag ? O_RDWR : O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(sizeof(data), read(fd, data, sizeof(data)));
	for (unsigned int i = 0; i < sizeof(data); i++)
		ASSERT_EQ(expected_byte(self, i), (unsigned char)data[i]);
	ASSERT_EQ(0, fstatfs(self->mount_fd, &stat));
	ASSERT_EQ(free, stat.f_bfree);
	if (defrag) {
		unsigned int prefix = defrag_prefix(_metadata, self, fd);

		if (completed)
			ASSERT_EQ(self->move.count, prefix);
		if (prefix < self->move.count) {
			struct fat_move_clusters remaining = self->move;

			remaining.file_cluster += prefix;
			remaining.dest_cluster += prefix;
			remaining.count -= prefix;
			ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_MOVE_CLUSTERS, &remaining));
			ASSERT_EQ(self->move.count, defrag_prefix(_metadata, self, fd));
			ASSERT_EQ(sizeof(data), pread(fd, data, sizeof(data), 0));
			for (unsigned int i = 0; i < sizeof(data); i++)
				ASSERT_EQ(expected_byte(self, i), (unsigned char)data[i]);
		}
	} else if (moved) {
		ASSERT_EQ(0, run_operation(self, fd));
		ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
		ASSERT_EQ(self->change.new_start, geometry.start);
		ASSERT_EQ(size, geometry.size);
		start = geometry.start;
		ASSERT_EQ(sizeof(data), pread(fd, data, sizeof(data), 0));
		for (unsigned int i = 0; i < sizeof(data); i++)
			ASSERT_EQ(expected_byte(self, i), (unsigned char)data[i]);
	} else {
		ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_CHANGE_VOLUME, &self->change));
	}
	close(fd);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;
	if (!moved) {
		loop_clear(self->loop);
		self->loop = -1;
	}
	ASSERT_EQ(sizeof(boot), pread(self->image_fd, &boot, sizeof(boot), start));
	ASSERT_EQ(size / 512, le32toh(boot.total_sect));
	if (self->grow_tables)
		ASSERT_GT(le32toh(boot.fat32.length), le32toh(self->boot.fat32.length));
	ASSERT_EQ(sizeof(backup), pread(self->image_fd, &backup, sizeof(backup),
					start + le16toh(boot.fat32.backup_boot) * 512));
	ASSERT_EQ(boot.total_sect, backup.total_sect);
	if (self->grow)
		check_growth_fats(_metadata, self, 0);
	if (!moved)
		ASSERT_EQ(0, ftruncate(self->image_fd, size));
	/*
	 * FAT deliberately retains a preexisting dirty mount bit. Acknowledge
	 * the simulated crash without repairing any allocation or size metadata,
	 * then require a read-only fsck to find no structural inconsistencies.
	 */
	boot.fat32.state &= ~1;
	ASSERT_EQ(1, pwrite(self->image_fd, &boot.fat32.state, 1,
			    start + offsetof(struct fat_boot_sector, fat32.state)));
	ASSERT_EQ(0, fsync(self->image_fd));
	if (moved) {
		loop.lo_offset = start;
		loop.lo_sizelimit = size;
		check_fd = open(device, O_RDWR);
		ASSERT_LE(0, check_fd);
		ASSERT_EQ(0, ioctl(check_fd, LOOP_SET_STATUS64, &loop));
		close(check_fd);
	}
	snprintf(cmd, sizeof(cmd), "fsck.fat -n %s >%s/fsck.log 2>&1",
		 moved ? device : self->image, self->dir);
	ASSERT_EQ(0, system(cmd));
	if (moved) {
		loop_clear(self->loop);
		self->loop = -1;
	}
	snprintf(cmd, sizeof(cmd), "%s/fsck.log", self->dir);
	unlink(cmd);
}

enum fault_mode {
	WRITE_ERROR, WRITE_ERROR_AFTER, FLUSH_ERROR, FLUSH_ERROR_AFTER, POWER_CUT,
	PERSISTENT_WRITE_ERROR, PERSISTENT_FLUSH_ERROR, WRITE_ERROR_CRASH, FLUSH_ERROR_CRASH,
};

static void run_faults(struct __test_metadata *_metadata,
		       struct _test_data_shrink_fault *self,
		       const struct _fixture_variant_shrink_fault *variant,
		       enum fault_mode mode)
{
	unsigned int limit, writes, flushes, persists, metadata, tail, publish = 0;
	unsigned int first_map = 0, last_map = 0;
	int fd;
	bool flush = mode == FLUSH_ERROR || mode == FLUSH_ERROR_AFTER ||
		mode == PERSISTENT_FLUSH_ERROR || mode == FLUSH_ERROR_CRASH;
	bool persistent = mode == PERSISTENT_WRITE_ERROR || mode == PERSISTENT_FLUSH_ERROR;
	bool staged = variant->front || variant->volume || variant->gpt_move ||
		variant->gpt_front || variant->gpt_overlap || variant->gpt_journal ||
		variant->grow_tables || variant->front_grow || variant->both_ends;

	/* Discover the operation's I/O boundaries; never depend on fixed counts. */
	start_disk(_metadata, self, variant);
	fd = openat(self->mount_fd, self->data_path, O_RDWR);
	ASSERT_LE(0, fd);
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(0, run_operation(self, fd));
	close(fd);
	writes = atomic_load(&self->disk->writes);
	flushes = atomic_load(&self->disk->flushes);
	persists = atomic_load(&self->disk->persists);
	if (variant->grow_tables || variant->front_grow || variant->both_ends) {
		publish = mode == POWER_CUT ? atomic_load(&self->disk->grow_publish_persist) :
			  atomic_load(&self->disk->grow_publish_write);
		ASSERT_GT(publish, 0);
	}
	if (variant->fragmented) {
		first_map = mode == POWER_CUT ? atomic_load(&self->disk->first_map_persist) :
			    atomic_load(&self->disk->first_map_write);
		last_map = mode == POWER_CUT ? atomic_load(&self->disk->last_map_persist) :
			   atomic_load(&self->disk->last_map_write);
		ASSERT_GT(first_map, 0);
		ASSERT_GT(last_map, first_map);
		ASSERT_GT(publish, last_map);
	}
	TH_LOG("commit trace: %u writes, %u flushes, %u persistence boundaries",
	       writes, flushes, persists);
	ASSERT_GE(writes, 4);
	ASSERT_GE(flushes, 3);
	recover_disk(_metadata, self, true, true);
	limit = mode == POWER_CUT ? persists :
		(flush ? flushes : writes);
	tail = variant->gpt_front ? (mode == POWER_CUT ? 11 : 4) :
		((variant->gpt_move || variant->gpt_overlap) && mode == POWER_CUT ? 9 : 3);
	if (variant->grow_tables || variant->front_grow)
		tail = 7;
	if (variant->both_ends)
		tail = 12;
	metadata = le16toh(self->boot.reserved) +
		self->boot.fats * le32toh(self->boot.fat32.length);
	for (unsigned int step = 1; step <= limit; step++) {
		bool committed = false;
		int live_fd;

		if (variant->gpt_journal) {
			unsigned int phase = GPT_JOURNAL_BATCH / 512;

			/* Sample both data phases, the progress records and GPT cutover. */
			if (step > 10 && step + (mode == POWER_CUT ? 10 : 6) < limit &&
			    step != limit / 2 &&
			    (mode != POWER_CUT ||
			     ((step + 6 < phase || step > phase + 17) &&
			      (step + 6 < 2 * phase || step > 2 * phase + 19))))
				continue;
		}

		/* The staged FAT can span thousands of sectors. Sample it, but
		 * exercise each flush and the writes around publication.
		 */
		if (staged && !variant->gpt_journal && !flush && step > 16 &&
		    step + tail < limit &&
		    (!publish || step + 3 < publish || step > publish + 3) &&
		    (step < first_map || step > last_map) &&
		    step + metadata != limit && step + metadata + 1 != limit &&
		    !(variant->gpt_overlap && step + 10 >= limit / 2 && step <= limit / 2 + 10) &&
		    !(variant->gpt_move && (step == metadata + 1 || step + 4 == limit)) &&
		    step != limit / 4 && step != limit / 2 && step != 3 * limit / 4)
			continue;
		if (staged) {
			if (mode == POWER_CUT)
				committed = step + 1 >= limit;
			else if (step == limit)
				committed = mode == WRITE_ERROR_AFTER ||
					    mode == FLUSH_ERROR_AFTER ||
					    (flush && variant->write_through);
		}
		TH_LOG("injecting mode %u at boundary %u/%u", mode, step, limit);
		start_disk(_metadata, self, variant);
		live_fd = openat(self->mount_fd, self->data_path, O_RDWR);
		ASSERT_LE(0, live_fd);
		if (staged && mode == POWER_CUT)
			ASSERT_EQ(0, ioctl(self->nbd_fd, NBD_SET_TIMEOUT, 2));
		self->disk->fail_after = mode == WRITE_ERROR_AFTER || mode == FLUSH_ERROR_AFTER;
		self->disk->persistent = persistent;
		if (mode == POWER_CUT)
			self->disk->cut = step;
		else if (flush)
			self->disk->fail_flush = step;
		else
			self->disk->fail_write = step;
		atomic_store(&self->disk->armed, 1);
		errno = 0;
		ASSERT_EQ(-1, run_operation(self, live_fd));
		ASSERT_EQ(EIO, errno);
		ASSERT_EQ(1, atomic_load(&self->disk->hit));
		if (variant->grow && (mode == WRITE_ERROR || mode == WRITE_ERROR_AFTER)) {
			struct statfs stat;
			uint32_t data_start = le16toh(self->boot.reserved) +
				self->boot.fats * le32toh(self->boot.fat32.length);

			ASSERT_EQ(0, fstatfs(self->mount_fd, &stat));
			ASSERT_EQ(GROW_OLD_SIZE / 512 - data_start, stat.f_blocks);
		}
		if (persistent || (staged && mode != POWER_CUT)) {
			char got[8192];
			ssize_t ret = pread(live_fd, got, sizeof(got), 0);

			/* A failure during GPT publication must fence the mount. */
			if (((variant->gpt_move || variant->gpt_overlap) && step + 3 >= limit) ||
			    (variant->gpt_front && step + 4 >= limit) ||
			    (variant->both_ends && atomic_load(&self->disk->grow_publish_write))) {
				ASSERT_EQ(-1, ret);
				ASSERT_EQ(EIO, errno);
				ASSERT_EQ(-1, pwrite(live_fd, "?", 1, 0));
				ASSERT_TRUE(errno == EIO || errno == EROFS);
			}
			/* A failed move must preserve the live view or fence it. */
			if (ret < 0) {
				ASSERT_EQ(EIO, errno);
			} else {
				ASSERT_EQ(sizeof(got), ret);
				for (unsigned int i = 0; i < sizeof(got); i++)
					ASSERT_EQ(expected_byte(self, i), (unsigned char)got[i]);
			}
		}
		close(live_fd);
		if (!variant->gpt && !staged && mode != POWER_CUT && !persistent &&
		    mode != WRITE_ERROR_CRASH && mode != FLUSH_ERROR_CRASH) {
			char data[512];
			int fd, ret;

			/* Error paths must thaw writes and keep later FSInfo safe. */
			fd = openat(self->mount_fd, "after error", O_CREAT | O_RDWR, 0600);
			ASSERT_LE(0, fd);
			memset(data, 0x3c, sizeof(data));
			ASSERT_EQ(sizeof(data), write(fd, data, sizeof(data)));
			ASSERT_EQ(0, fsync(fd));
			close(fd);
			/* These descriptors may report the earlier injected EIO once. */
			ret = syncfs(self->mount_fd);
			ASSERT_TRUE(!ret || errno == EIO);
			ASSERT_EQ(0, syncfs(self->mount_fd));
			ret = fsync(self->nbd_fd);
			ASSERT_TRUE(!ret || errno == EIO);
			ASSERT_EQ(0, fsync(self->nbd_fd));
		}
		recover_disk(_metadata, self, false, committed);
	}
}

TEST_F_TIMEOUT(shrink_fault, write_errors, 300)
{
	run_faults(_metadata, self, variant, WRITE_ERROR);
}

TEST_F_TIMEOUT(shrink_fault, write_errors_after_persistence, 300)
{
	run_faults(_metadata, self, variant, WRITE_ERROR_AFTER);
}

TEST_F_TIMEOUT(shrink_fault, flush_errors, 300)
{
	run_faults(_metadata, self, variant, FLUSH_ERROR);
}

TEST_F_TIMEOUT(shrink_fault, flush_errors_after_persistence, 300)
{
	run_faults(_metadata, self, variant, FLUSH_ERROR_AFTER);
}

TEST_F_TIMEOUT(shrink_fault, power_loss, 600)
{
	run_faults(_metadata, self, variant, POWER_CUT);
}

TEST_F_TIMEOUT(shrink_fault, persistent_errors, 900)
{
	if ((!variant->relocate && !variant->defrag && !variant->front && !variant->volume &&
	     !variant->gpt) ||
	    variant->write_through || (variant->reverse && !variant->volume) || variant->two_tail)
		SKIP(return, "persistent errors covered by volatile cache variants");
	run_faults(_metadata, self, variant, WRITE_ERROR_CRASH);
	run_faults(_metadata, self, variant, FLUSH_ERROR_CRASH);
	run_faults(_metadata, self, variant, PERSISTENT_WRITE_ERROR);
	run_faults(_metadata, self, variant, PERSISTENT_FLUSH_ERROR);
}

TEST_F_TIMEOUT(shrink_fault, cutover_same_device_remount, 180)
{
	char magic[8], byte;
	unsigned int flushes;
	struct fat_volume_geometry geometry;
	int fd;

	bool front = variant->front && !variant->reverse;
	bool origin = variant->volume && variant->reverse;

	if ((!front && !origin) || variant->write_through)
		SKIP(return, "requires front shrink or return to sector zero with volatile cache");
	start_disk(_metadata, self, variant);
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(0, run_operation(self, -1));
	flushes = atomic_load(&self->disk->flushes);
	ASSERT_GT(flushes, 1);
	recover_disk(_metadata, self, true, true);

	start_disk(_metadata, self, variant);
	self->disk->fail_flush = flushes;
	atomic_store(&self->disk->armed, 1);
	fd = openat(self->mount_fd, self->data_path, O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(-1, run_operation(self, fd));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(1, atomic_load(&self->disk->hit));
	ASSERT_EQ(-1, pread(fd, &byte, 1, 0));
	ASSERT_EQ(EIO, errno);
	close(fd);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;

	ASSERT_EQ(0, mount(self->nbd, self->mountpoint, "vfat", MS_RDONLY, "usefree"));
	self->mounted = true;
	self->mount_fd = open(self->mountpoint, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, self->mount_fd);
	ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(self->change.new_start, geometry.start);
	ASSERT_EQ(self->change.new_size, geometry.size);
	ASSERT_EQ(sizeof(magic), pread(self->image_fd, magic, sizeof(magic), 0));
	ASSERT_EQ(origin, !memcmp(magic, "FATFRN01", sizeof(magic)));
	/* A writable remount must fail if the selector still cannot be flushed. */
	atomic_store(&self->disk->armed, 0);
	self->disk->fail_flush = atomic_load(&self->disk->flushes) + 1;
	atomic_store(&self->disk->hit, 0);
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(-1, mount(self->nbd, self->mountpoint, "vfat", MS_REMOUNT, "usefree"));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(1, atomic_load(&self->disk->hit));
	ASSERT_EQ(0, mount(self->nbd, self->mountpoint, "vfat", MS_REMOUNT, "usefree"));
	ASSERT_EQ(sizeof(magic), pread(self->image_fd, magic, sizeof(magic), 0));
	ASSERT_EQ(!origin, !memcmp(magic, "FATFRN01", sizeof(magic)));
	recover_disk(_metadata, self, false, true);
}

TEST_F_TIMEOUT(shrink_fault, gpt_live_contract, 180)
{
	struct _fixture_variant_shrink_fault damaged = *variant;
	struct fs_partition_change req = {
		.old_start = GPT_OFFSET, .old_size = IMAGE_SIZE,
		.new_start = GPT_OFFSET, .new_size = SHRINK_SIZE,
	};
	char whole[32], part[32], data[8192];
	uint64_t bytes;
	int fd;
	bool needs_remount = false;

	if (!variant->gpt || variant->gpt_move || variant->gpt_front ||
	    variant->gpt_overlap || variant->gpt_journal ||
	    variant->grow || variant->grow_tables || variant->front_grow ||
	    variant->both_ends || variant->reverse || variant->write_through)
		SKIP(return, "requires the GPT volatile cache variant");
	start_disk(_metadata, self, variant);
	snprintf(whole, sizeof(whole), "/dev/loop%d", self->loop);
	fd = open(whole, O_RDWR);
	ASSERT_LE(0, fd);
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EBUSY, errno);
	close(fd);

	req.old_start += 512;
	req.new_start += 512;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(ESTALE, errno);
	req = gpt_request(self);

	req.new_size = IMAGE_SIZE + 512;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EBUSY, errno);
	req.new_size = SHRINK_SIZE;
	req.scratch_start = GPT_MOVE_OFFSET;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EINVAL, errno);
	req.scratch_start = 0;

	/* An EIO on the primary BPB must not let a retry trust its cached copy. */
	self->disk->fail_write = 1;
	self->disk->fail_write_sector = GPT_OFFSET / 512;
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(1, atomic_load(&self->disk->hit));
	for (int retry = 0; retry < 3; retry++) {
		ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
		if (errno == EBUSY) {
			needs_remount = true;
			break;
		}
		/* The covering block device may report the first EIO again. */
		ASSERT_EQ(EIO, errno);
	}
	ASSERT_TRUE(needs_remount);
	ASSERT_EQ(IMAGE_SIZE, gpt_length(_metadata, self, false));
	ASSERT_EQ(IMAGE_SIZE, gpt_length(_metadata, self, true));
	recover_gpt(_metadata, self, false);

	start_disk(_metadata, self, variant);
	ASSERT_EQ(0, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	snprintf(part, sizeof(part), "/dev/loop%dp1", self->loop);
	fd = open(part, O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, ioctl(fd, BLKGETSIZE64, &bytes));
	ASSERT_EQ(SHRINK_SIZE, bytes);
	close(fd);
	fd = openat(self->mount_fd, self->data_path, O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(sizeof(data), read(fd, data, sizeof(data)));
	for (unsigned int i = 0; i < sizeof(data); i++)
		ASSERT_EQ(expected_byte(self, i), (unsigned char)data[i]);
	close(fd);
	recover_gpt(_metadata, self, true);

	/* Repair an invalid primary before changing the only valid table. */
	damaged.gpt_only_backup = true;
	start_disk(_metadata, self, &damaged);
	ASSERT_EQ(0, gpt_length(_metadata, self, false));
	ASSERT_EQ(IMAGE_SIZE, gpt_length(_metadata, self, true));
	ASSERT_EQ(0, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	recover_gpt(_metadata, self, true);
}

TEST_F_TIMEOUT(shrink_fault, gpt_grow_live_contract, 180)
{
	struct fs_partition_change req;
	struct fat_volume_geometry geometry;
	struct statfs before, after;
	struct fat_move_clusters move = { .count = 1 };
	char part[32], byte;
	uint64_t bytes;
	int fd, part_fd;

	if (!variant->gpt || !variant->grow || variant->reverse || variant->write_through)
		SKIP(return, "requires GPT growth with volatile cache");
	start_disk(_metadata, self, variant);
	req = gpt_request(self);
	req.new_size = self->gpt_neighbor - req.old_start + 512;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EBUSY, errno);
	req.new_size = TABLE_GROW_SIZE;
	req.new_start++;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EINVAL, errno);
	ASSERT_EQ(GROW_OLD_SIZE, gpt_length(_metadata, self, false));
	ASSERT_EQ(GROW_OLD_SIZE, gpt_length(_metadata, self, true));

	req = gpt_request(self);
	fd = openat(self->mount_fd, self->data_path, O_RDWR);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, fstatfs(fd, &before));
	ASSERT_EQ(0, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(0, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(0, fstatfs(fd, &after));
	ASSERT_EQ(GROW_SECTORS, after.f_bfree - before.f_bfree);

	snprintf(part, sizeof(part), "/dev/loop%dp1", self->loop);
	part_fd = open(part, O_RDONLY);
	ASSERT_LE(0, part_fd);
	ASSERT_EQ(0, ioctl(part_fd, BLKGETSIZE64, &bytes));
	ASSERT_EQ(IMAGE_SIZE, bytes);
	close(part_fd);
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(0, geometry.start);
	ASSERT_EQ(IMAGE_SIZE, geometry.size);
	move.dest_cluster = IMAGE_SIZE / 512 - le16toh(self->boot.reserved) -
		self->boot.fats * le32toh(self->boot.fat32.length) + FAT_START_ENT - 1;
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_MOVE_CLUSTERS, &move));
	ASSERT_EQ(1, pread(fd, &byte, 1, 0));
	ASSERT_EQ(expected_byte(self, 0), (unsigned char)byte);
	close(fd);
	ASSERT_EQ(0, syncfs(self->mount_fd));
	recover_gpt(_metadata, self, true);
}

static void check_relayout_replay_retry(struct __test_metadata *_metadata,
					struct _test_data_shrink_fault *self,
					const struct _fixture_variant_shrink_fault *variant)
{
	char part[32], magic[8], byte;
	const char *device = self->nbd;
	const char *record = "FATGRW01";
	struct fat_volume_geometry geometry;
	uint64_t offset, target, size;
	int fd;

	start_disk(_metadata, self, variant);
	offset = variant->gpt ? self->gpt_start : 0;
	target = offset;
	size = TABLE_GROW_SIZE;
	if (variant->both_ends) {
		target = variant->gpt ? self->gpt_target : self->change.new_start;
		size = variant->gpt ? self->gpt_new_size : self->change.new_size;
		record = variant->gpt ? "FATRSG01" : "FATRSZ01";
		if (variant->fragmented)
			record = variant->gpt ? "FATRSG02" : "FATRSZ02";
	}
	if (variant->gpt) {
		snprintf(part, sizeof(part), "/dev/loop%dp1", self->loop);
		device = part;
	}
	fd = openat(self->mount_fd, self->data_path, O_RDONLY);
	ASSERT_LE(0, fd);
	self->disk->fail_write = 1;
	self->disk->fail_write_sector = target / 512 + le16toh(self->boot.reserved);
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(-1, run_operation(self, fd));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(1, atomic_load(&self->disk->hit));
	ASSERT_EQ(-1, pread(fd, &byte, 1, 0));
	ASSERT_EQ(EIO, errno);
	close(fd);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;
	ASSERT_EQ(sizeof(magic), pread(self->image_fd, magic, sizeof(magic), offset));
	ASSERT_EQ(0, memcmp(magic, record, sizeof(magic)));

	/* Interrupt the first replay as well, then reopen the very same device. */
	self->disk->fail_write = atomic_load(&self->disk->writes) + 1;
	atomic_store(&self->disk->hit, 0);
	ASSERT_EQ(-1, mount(device, self->mountpoint, "vfat", 0, "usefree"));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(1, atomic_load(&self->disk->hit));
	atomic_store(&self->disk->armed, 0);
	ASSERT_EQ(0, mount(device, self->mountpoint, "vfat", 0, "usefree"));
	self->mounted = true;
	self->mount_fd = open(self->mountpoint, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, self->mount_fd);
	ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(target - offset, geometry.start);
	ASSERT_EQ(size, geometry.size);
	if (variant->both_ends)
		ASSERT_EQ(0, run_operation(self, -1));
	recover_disk(_metadata, self, true, true);
}

TEST_F_TIMEOUT(shrink_fault, grow_tables_replay_retry, 180)
{
	if (!variant->grow_tables || variant->reverse || variant->write_through)
		SKIP(return, "requires FAT table growth with volatile cache");
	check_relayout_replay_retry(_metadata, self, variant);
}

TEST_F_TIMEOUT(shrink_fault, both_ends_replay_retry, 180)
{
	if (!variant->both_ends || variant->head_grow || variant->tail_grow ||
	    variant->reverse || variant->write_through)
		SKIP(return, "requires shrinking both ends with volatile cache");
	check_relayout_replay_retry(_metadata, self, variant);
}

TEST_F_TIMEOUT(shrink_fault, fragmented_map_checksum, 180)
{
	unsigned char record[512], unchanged[512], map[512], fat[512];
	uint64_t fat_start;
	uint32_t sector, blocks, slots = (sizeof(map) - 8) / sizeof(uint32_t);
	char device[32];

	if (!variant->fragmented || variant->gpt)
		SKIP(return, "requires standalone fragmented staging");
	start_disk(_metadata, self, variant);
	fat_start = self->change.new_start + le16toh(self->boot.reserved) * 512;
	ASSERT_EQ(sizeof(fat), pread(self->image_fd, fat, sizeof(fat), fat_start));
	self->disk->fail_write = 1;
	self->disk->fail_write_sector = fat_start / 512;
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(-1, run_operation(self, -1));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(1, atomic_load(&self->disk->hit));
	stop_disk(self);

	ASSERT_EQ(sizeof(record), pread(self->image_fd, record, sizeof(record), 0));
	ASSERT_EQ(0, memcmp(record, "FATRSZ02", 8));
	sector = get32(record + 20);
	blocks = le16toh(self->boot.reserved) + le32toh(self->boot.fat32.length);
	ASSERT_EQ(1, self->boot.sec_per_clus);
	ASSERT_NE(0, blocks % slots);
	for (uint32_t n = 0; n < blocks; n += slots) {
		ASSERT_GT(sector, 0);
		ASSERT_EQ(sizeof(map), pread(self->image_fd, map, sizeof(map),
					     (uint64_t)sector * 512));
		ASSERT_EQ(0, memcmp(map, "FRM2", 4));
		if (!get32(map + 4))
			break;
		sector = get32(map + 4);
	}
	ASSERT_EQ(0, get32(map + 4));
	/* Change padding so that the pointers and image CRCs are still valid. */
	map[sizeof(map) - 1] ^= 1;
	ASSERT_EQ(sizeof(map), pwrite(self->image_fd, map, sizeof(map), (uint64_t)sector * 512));
	ASSERT_EQ(0, fsync(self->image_fd));
	self->loop = loop_bind(self->image_fd);
	ASSERT_LE(0, self->loop);
	snprintf(device, sizeof(device), "/dev/loop%d", self->loop);
	ASSERT_EQ(-1, mount(device, self->mountpoint, "vfat", 0, "usefree"));
	ASSERT_EQ(EUCLEAN, errno);
	ASSERT_EQ(sizeof(unchanged), pread(self->image_fd, unchanged, sizeof(unchanged), 0));
	ASSERT_EQ(0, memcmp(unchanged, record, sizeof(record)));
	ASSERT_EQ(sizeof(unchanged), pread(self->image_fd, unchanged, sizeof(unchanged),
					   fat_start));
	ASSERT_EQ(0, memcmp(unchanged, fat, sizeof(fat)));
	loop_clear(self->loop);
	self->loop = -1;

	map[sizeof(map) - 1] ^= 1;
	ASSERT_EQ(sizeof(map), pwrite(self->image_fd, map, sizeof(map), (uint64_t)sector * 512));
	ASSERT_EQ(0, fsync(self->image_fd));
	recover_relayout(_metadata, self, false);
}

TEST_F_TIMEOUT(shrink_fault, gpt_move_live_contract, 180)
{
	struct _fixture_variant_shrink_fault damaged = *variant;
	struct fs_partition_change req = {
		.old_start = GPT_OFFSET, .old_size = IMAGE_SIZE,
		.new_start = GPT_MOVE_OFFSET, .new_size = IMAGE_SIZE,
	};
	struct blkpg_partition extra = { .start = GPT_MOVE_OFFSET, .length = 512, .pno = 3 };
	struct blkpg_ioctl_arg add = {
		.op = BLKPG_ADD_PARTITION, .datalen = sizeof(extra), .data = &extra,
	};
	struct stat before, after;
	char whole[32], part[32], byte, *map;
	uint64_t start;
	int fd, raw;

	if (!variant->gpt_move || variant->reverse || variant->write_through)
		SKIP(return, "requires the GPT move volatile cache variant");

	start_disk(_metadata, self, variant);
	snprintf(whole, sizeof(whole), "/dev/loop%d", self->loop);
	snprintf(part, sizeof(part), "/dev/loop%dp1", self->loop);
	raw = open(whole, O_RDONLY);
	ASSERT_LE(0, raw);
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EBUSY, errno);
	close(raw);

	req.old_start += 512;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(ESTALE, errno);
	req.old_start = GPT_OFFSET;
	req.new_start = GPT_OFFSET + 512;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EINVAL, errno);
	req.new_start = GPT_OFFSET + IMAGE_SIZE;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EBUSY, errno);
	req.new_start = GPT_MOVE_OFFSET;

	/* Also exclude live partitions created outside the on-disk GPT. */
	raw = open(whole, O_RDWR);
	ASSERT_LE(0, raw);
	ASSERT_EQ(0, ioctl(raw, BLKPG, &add));
	close(raw);
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EBUSY, errno);
	raw = open(whole, O_RDWR);
	ASSERT_LE(0, raw);
	add.op = BLKPG_DEL_PARTITION;
	ASSERT_EQ(0, ioctl(raw, BLKPG, &add));
	close(raw);

	fd = openat(self->mount_fd, self->data_path, O_RDWR);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, fstat(fd, &before));
	map = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ASSERT_NE(MAP_FAILED, map);
	ASSERT_EQ(expected_byte(self, 5), (unsigned char)map[5]);
	ASSERT_EQ(0, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	check_gpt_start(_metadata, self, GPT_MOVE_OFFSET);
	ASSERT_EQ(0, fstat(fd, &after));
	ASSERT_EQ(before.st_dev, after.st_dev);
	ASSERT_EQ(before.st_ino, after.st_ino);
	ASSERT_EQ(expected_byte(self, 5), (unsigned char)map[5]);
	map[5] = 'n';
	ASSERT_EQ(0, msync(map, 8192, MS_SYNC));
	ASSERT_EQ(0, fsync(fd));

	req.old_start = GPT_MOVE_OFFSET;
	req.new_start = GPT_OFFSET;
	ASSERT_EQ(0, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	check_gpt_start(_metadata, self, GPT_OFFSET);
	ASSERT_EQ('n', map[5]);
	ASSERT_EQ(0, munmap(map, 8192));
	close(fd);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;
	ASSERT_EQ(0, mount(part, self->mountpoint, "vfat", 0, "usefree"));
	self->mounted = true;
	self->mount_fd = open(self->mountpoint, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, self->mount_fd);
	fd = openat(self->mount_fd, self->data_path, O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(1, pread(fd, &byte, 1, 5));
	ASSERT_EQ('n', byte);
	close(fd);
	stop_disk(self);

	damaged.gpt_only_backup = true;
	start_disk(_metadata, self, &damaged);
	ASSERT_EQ(0, gpt_length_at(_metadata, self, false, &start));
	ASSERT_EQ(0, run_operation(self, -1));
	recover_gpt_start_change(_metadata, self, true);
}

TEST_F_TIMEOUT(shrink_fault, gpt_move_repair_error, 180)
{
	struct _fixture_variant_shrink_fault damaged = *variant;
	uint64_t start;
	char byte;
	int fd;

	if (!variant->gpt_move || variant->reverse || variant->write_through)
		SKIP(return, "requires the GPT move volatile cache variant");

	damaged.gpt_only_backup = true;
	start_disk(_metadata, self, &damaged);
	ASSERT_EQ(0, gpt_length_at(_metadata, self, false, &start));

	/* Fail the primary header while repairing from the only valid GPT. */
	self->disk->fail_write = 1;
	self->disk->fail_write_sector = 1;
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(-1, run_operation(self, -1));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(1, atomic_load(&self->disk->hit));
	ASSERT_EQ(0, gpt_length_at(_metadata, self, false, &start));
	ASSERT_EQ(IMAGE_SIZE, gpt_length_at(_metadata, self, true, &start));
	ASSERT_EQ(GPT_OFFSET, start);
	check_gpt_start(_metadata, self, GPT_OFFSET);

	/* Publication never started, so the mounted source remains usable. */
	fd = openat(self->mount_fd, self->data_path, O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(1, pread(fd, &byte, 1, 0));
	ASSERT_EQ(expected_byte(self, 0), (unsigned char)byte);
	close(fd);
	recover_gpt_start_change(_metadata, self, false);
}

TEST_F_TIMEOUT(shrink_fault, gpt_move_same_device_rescan, 180)
{
	char whole[32], part[32], path[64], byte;
	uint64_t start;
	unsigned int flushes;
	int raw, fd;

	if (!variant->gpt_move || variant->reverse || variant->write_through)
		SKIP(return, "requires the GPT move volatile cache variant");

	start_disk(_metadata, self, variant);
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(0, run_operation(self, -1));
	flushes = atomic_load(&self->disk->flushes);
	ASSERT_GE(flushes, 4);
	stop_disk(self);

	start_disk(_metadata, self, variant);
	/* New primary array visible in cache, old primary still durable. */
	self->disk->fail_flush = flushes - 1;
	self->disk->persistent = true;
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(-1, run_operation(self, -1));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(1, atomic_load(&self->disk->hit));
	ASSERT_EQ(IMAGE_SIZE, gpt_length_at(_metadata, self, false, &start));
	ASSERT_EQ(GPT_OFFSET, start);
	ASSERT_EQ(IMAGE_SIZE, gpt_length_at(_metadata, self, true, &start));
	ASSERT_EQ(GPT_MOVE_OFFSET, start);

	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;
	snprintf(whole, sizeof(whole), "/dev/loop%d", self->loop);
	raw = open(whole, O_RDONLY);
	ASSERT_LE(0, raw);
	ASSERT_EQ(-1, ioctl(raw, BLKRRPART));
	ASSERT_EQ(EIO, errno);
	snprintf(path, sizeof(path), "/sys/class/block/loop%dp1/start", self->loop);
	ASSERT_EQ(-1, access(path, F_OK));
	ASSERT_EQ(ENOENT, errno);

	atomic_store(&self->disk->armed, 0);
	ASSERT_EQ(0, ioctl(raw, BLKRRPART));
	close(raw);
	check_gpt_start(_metadata, self, GPT_MOVE_OFFSET);
	ASSERT_EQ(0, gpt_length_at(_metadata, self, false, &start));
	snprintf(part, sizeof(part), "/dev/loop%dp1", self->loop);
	ASSERT_EQ(0, mount(part, self->mountpoint, "vfat", 0, "usefree"));
	self->mounted = true;
	self->mount_fd = open(self->mountpoint, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, self->mount_fd);
	fd = openat(self->mount_fd, self->data_path, O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(1, pread(fd, &byte, 1, 0));
	ASSERT_EQ(expected_byte(self, 0), (unsigned char)byte);
	close(fd);
	recover_gpt_start_change(_metadata, self, false);
}

TEST_F_TIMEOUT(shrink_fault, gpt_move_rescan_read_error, 180)
{
	char whole[32], path[64];
	uint64_t start;
	int raw;

	if (!variant->gpt_move || variant->reverse || variant->write_through)
		SKIP(return, "requires the GPT move volatile cache variant");

	start_disk(_metadata, self, variant);
	/* Leave both GPT copies valid, with the primary still at the source. */
	self->disk->fail_write = 1;
	self->disk->fail_write_sector = 2;
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(-1, run_operation(self, -1));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(1, atomic_load(&self->disk->hit));
	ASSERT_EQ(IMAGE_SIZE, gpt_length_at(_metadata, self, false, &start));
	ASSERT_EQ(GPT_OFFSET, start);
	ASSERT_EQ(IMAGE_SIZE, gpt_length_at(_metadata, self, true, &start));
	ASSERT_EQ(GPT_MOVE_OFFSET, start);

	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;
	snprintf(whole, sizeof(whole), "/dev/loop%d", self->loop);
	raw = open(whole, O_RDONLY);
	ASSERT_LE(0, raw);

	/* Fail a primary array read beyond the page containing the PMBR. */
	atomic_store(&self->disk->armed, 0);
	atomic_store(&self->disk->hit, 0);
	self->disk->fail_read_sector = 16;
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(-1, ioctl(raw, BLKRRPART));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(1, atomic_load(&self->disk->hit));
	snprintf(path, sizeof(path), "/sys/class/block/loop%dp1/start", self->loop);
	ASSERT_EQ(-1, access(path, F_OK));
	ASSERT_EQ(ENOENT, errno);

	atomic_store(&self->disk->armed, 0);
	ASSERT_EQ(0, ioctl(raw, BLKRRPART));
	close(raw);
	check_gpt_start(_metadata, self, GPT_OFFSET);
	recover_gpt_start_change(_metadata, self, false);
}

TEST_F_TIMEOUT(shrink_fault, gpt_resize_ends_live, 180)
{
	struct fs_partition_change req, invalid;
	struct fat_volume_geometry geometry;
	struct stat before, after;
	char *mapped, byte;
	int fd;
	bool front = variant->front_grow && !variant->reverse && !variant->write_through;

	if (!variant->gpt || (!variant->both_ends && !front))
		SKIP(return, "requires GPT front growth or resize at both ends");
	start_disk(_metadata, self, variant);
	req = gpt_request(self);
	if (variant->both_ends) {
		invalid = req;
		invalid.new_size = self->gpt_neighbor - req.new_start + 512;
		ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &invalid));
		ASSERT_EQ(EBUSY, errno);
		invalid.new_start = req.old_start - FRONT_GROW_BYTES;
		invalid.new_size = 16ULL << 20;
		ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &invalid));
		ASSERT_EQ(ENOSPC, errno);
		check_gpt_start(_metadata, self, req.old_start);
	}
	invalid = req;
	invalid.new_size--;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &invalid));
	ASSERT_EQ(EINVAL, errno);

	fd = openat(self->mount_fd, self->data_path, O_RDWR);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, fstat(fd, &before));
	mapped = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ASSERT_NE(MAP_FAILED, mapped);
	ASSERT_EQ(expected_byte(self, 0), (unsigned char)mapped[0]);
	ASSERT_EQ(0, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(0, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	check_gpt_start(_metadata, self, req.new_start);
	ASSERT_EQ(0, ioctl(fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(0, geometry.start);
	ASSERT_EQ(req.new_size, geometry.size);
	ASSERT_EQ(0, fstatat(self->mount_fd, self->data_path, &after, 0));
	ASSERT_EQ(before.st_ino, after.st_ino);
	ASSERT_EQ(expected_byte(self, 0), (unsigned char)mapped[0]);
	mapped[0] = 'g';
	ASSERT_EQ(0, msync(mapped, 8192, MS_SYNC));
	ASSERT_EQ(1, pread(fd, &byte, 1, 0));
	ASSERT_EQ('g', byte);
	mapped[0] = expected_byte(self, 0);
	ASSERT_EQ(0, msync(mapped, 8192, MS_SYNC));
	ASSERT_EQ(0, munmap(mapped, 8192));
	close(fd);
	recover_relayout(_metadata, self, true);
}

TEST_F_TIMEOUT(shrink_fault, gpt_front_live_contract, 180)
{
	struct _fixture_variant_shrink_fault damaged = *variant;
	struct fs_partition_change req = {
		.old_start = GPT_OFFSET, .old_size = IMAGE_SIZE,
		.new_start = GPT_FRONT_OFFSET, .new_size = GPT_FRONT_SIZE,
	};
	struct stat before, after;
	char whole[32], part[32], *map, byte;
	uint64_t bytes, start;
	int fd, raw;

	if (!variant->gpt_front || variant->reverse || variant->write_through)
		SKIP(return, "requires the GPT front shrink volatile cache variant");

	start_disk(_metadata, self, variant);
	snprintf(whole, sizeof(whole), "/dev/loop%d", self->loop);
	snprintf(part, sizeof(part), "/dev/loop%dp1", self->loop);
	raw = open(whole, O_RDONLY);
	ASSERT_LE(0, raw);
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EBUSY, errno);
	close(raw);
	req.old_start += 512;
	req.new_start += 512;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(ESTALE, errno);
	req = gpt_request(self);

	req.new_start++;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EINVAL, errno);
	req.new_start = GPT_OFFSET + 512;
	req.new_size = IMAGE_SIZE - 512;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EINVAL, errno);
	req = gpt_request(self);

	fd = openat(self->mount_fd, self->data_path, O_RDWR);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, fstat(fd, &before));
	map = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ASSERT_NE(MAP_FAILED, map);
	ASSERT_EQ(expected_byte(self, 512), (unsigned char)map[512]);
	ASSERT_EQ(0, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	check_gpt_start(_metadata, self, GPT_FRONT_OFFSET);
	raw = open(part, O_RDONLY);
	ASSERT_LE(0, raw);
	ASSERT_EQ(0, ioctl(raw, BLKGETSIZE64, &bytes));
	ASSERT_EQ(GPT_FRONT_SIZE, bytes);
	close(raw);
	ASSERT_EQ(0, fstat(fd, &after));
	ASSERT_EQ(before.st_dev, after.st_dev);
	ASSERT_EQ(before.st_ino, after.st_ino);
	ASSERT_EQ(expected_byte(self, 512), (unsigned char)map[512]);
	map[512] = 'g';
	ASSERT_EQ(0, msync(map, 8192, MS_SYNC));
	ASSERT_EQ(0, fsync(fd));

	/* Run a second shrink through the same open file and live partition. */
	req.old_start = GPT_FRONT_OFFSET;
	req.old_size = GPT_FRONT_SIZE;
	req.new_start += FRONT_START;
	req.new_size -= FRONT_START;
	ASSERT_EQ(0, ioctl(fd, FS_IOC_CHANGE_PARTITION, &req));
	check_gpt_start(_metadata, self, GPT_FRONT_OFFSET + FRONT_START);
	ASSERT_EQ('g', map[512]);
	ASSERT_EQ(0, munmap(map, 8192));
	close(fd);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;
	raw = open(whole, O_RDONLY);
	ASSERT_LE(0, raw);
	ASSERT_EQ(0, ioctl(raw, BLKRRPART));
	close(raw);
	check_gpt_start(_metadata, self, GPT_FRONT_OFFSET + FRONT_START);
	ASSERT_EQ(0, mount(part, self->mountpoint, "vfat", 0, "usefree"));
	self->mounted = true;
	self->mount_fd = open(self->mountpoint, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, self->mount_fd);
	fd = openat(self->mount_fd, self->data_path, O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(1, pread(fd, &byte, 1, 512));
	ASSERT_EQ('g', byte);
	close(fd);
	stop_disk(self);

	damaged.gpt_only_backup = true;
	start_disk(_metadata, self, &damaged);
	ASSERT_EQ(0, gpt_length_at(_metadata, self, false, &start));
	ASSERT_EQ(0, run_operation(self, -1));
	recover_gpt_start_change(_metadata, self, true);
}

TEST_F_TIMEOUT(shrink_fault, gpt_front_locator_retry, 180)
{
	char part[32], magic[8], byte;
	unsigned int flushes;
	int fd;

	if (!variant->gpt_front || variant->reverse || variant->write_through)
		SKIP(return, "requires the GPT front shrink volatile cache variant");

	start_disk(_metadata, self, variant);
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(0, run_operation(self, -1));
	flushes = atomic_load(&self->disk->flushes);
	ASSERT_GT(flushes, 4);
	stop_disk(self);

	start_disk(_metadata, self, variant);
	/* The four GPT flushes follow the FAT locator flush. */
	self->disk->fail_flush = flushes - 4;
	self->disk->persistent = true;
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(-1, run_operation(self, -1));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(1, atomic_load(&self->disk->hit));
	ASSERT_EQ(IMAGE_SIZE, gpt_length(_metadata, self, false));
	ASSERT_EQ(IMAGE_SIZE, gpt_length(_metadata, self, true));
	ASSERT_EQ(sizeof(magic), pread(self->image_fd, magic, sizeof(magic), GPT_OFFSET));
	ASSERT_NE(0, memcmp(magic, "FATGPT01", sizeof(magic)));

	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;
	snprintf(part, sizeof(part), "/dev/loop%dp1", self->loop);
	/* The cached locator must be durable before reopening writable. */
	ASSERT_EQ(-1, mount(part, self->mountpoint, "vfat", 0, "usefree"));
	ASSERT_EQ(EIO, errno);
	atomic_store(&self->disk->armed, 0);
	ASSERT_EQ(0, mount(part, self->mountpoint, "vfat", 0, "usefree"));
	self->mounted = true;
	self->mount_fd = open(self->mountpoint, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, self->mount_fd);
	ASSERT_EQ(sizeof(magic), pread(self->image_fd, magic, sizeof(magic), GPT_OFFSET));
	ASSERT_EQ(0, memcmp(magic, "FATGPT01", sizeof(magic)));

	fd = openat(self->mount_fd, self->data_path, O_RDWR);
	ASSERT_LE(0, fd);
	ASSERT_EQ(1, pwrite(fd, "+", 1, 8192));
	ASSERT_EQ(0, fsync(fd));
	ASSERT_EQ(0, run_operation(self, fd));
	ASSERT_EQ(1, pread(fd, &byte, 1, 8192));
	ASSERT_EQ('+', byte);
	close(fd);
	recover_gpt_start_change(_metadata, self, true);
}

TEST_F_TIMEOUT(shrink_fault, gpt_overlap_live_contract, 180)
{
	struct fs_partition_change req = {
		.old_start = GPT_OFFSET, .old_size = IMAGE_SIZE,
		.new_start = GPT_FRONT_OFFSET, .new_size = IMAGE_SIZE,
		.scratch_start = GPT_MOVE_OFFSET,
	};
	struct stat before, after;
	char whole[32], part[32], *map, byte;
	uint64_t start, bytes;
	int fd, raw;

	if (!variant->gpt_overlap || variant->reverse || variant->write_through)
		SKIP(return, "requires the overlapping GPT move volatile cache variant");

	start_disk(_metadata, self, variant);
	req.scratch_start = GPT_FRONT_OFFSET;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EINVAL, errno);
	req.scratch_start = self->gpt_neighbor;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EBUSY, errno);
	req.scratch_start = GPT_MOVE_OFFSET;
	req.old_start += 512;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(ESTALE, errno);
	req.old_start = GPT_OFFSET;
	snprintf(whole, sizeof(whole), "/dev/loop%d", self->loop);
	snprintf(part, sizeof(part), "/dev/loop%dp1", self->loop);
	raw = open(whole, O_RDONLY);
	ASSERT_LE(0, raw);
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EBUSY, errno);
	close(raw);

	fd = openat(self->mount_fd, self->data_path, O_RDWR);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, fstat(fd, &before));
	map = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ASSERT_NE(MAP_FAILED, map);
	ASSERT_EQ(expected_byte(self, 512), (unsigned char)map[512]);
	ASSERT_EQ(0, ioctl(fd, FS_IOC_CHANGE_PARTITION, &req));
	check_gpt_start(_metadata, self, GPT_FRONT_OFFSET);
	ASSERT_EQ(IMAGE_SIZE, gpt_length_at(_metadata, self, false, &start));
	ASSERT_EQ(GPT_FRONT_OFFSET, start);
	ASSERT_EQ(IMAGE_SIZE, gpt_length_at(_metadata, self, true, &start));
	ASSERT_EQ(GPT_FRONT_OFFSET, start);
	ASSERT_EQ(0, fstat(fd, &after));
	ASSERT_EQ(before.st_dev, after.st_dev);
	ASSERT_EQ(before.st_ino, after.st_ino);
	ASSERT_EQ(expected_byte(self, 512), (unsigned char)map[512]);
	map[512] = 's';
	ASSERT_EQ(0, msync(map, 8192, MS_SYNC));
	ASSERT_EQ(0, fsync(fd));

	req.old_start = GPT_FRONT_OFFSET;
	req.new_start = GPT_OFFSET;
	ASSERT_EQ(0, ioctl(fd, FS_IOC_CHANGE_PARTITION, &req));
	check_gpt_start(_metadata, self, GPT_OFFSET);
	ASSERT_EQ('s', map[512]);

	/* Also move by a single sector, with almost the entire extent shared. */
	req.old_start = GPT_OFFSET;
	req.new_start = GPT_OFFSET + 512;
	ASSERT_EQ(0, ioctl(fd, FS_IOC_CHANGE_PARTITION, &req));
	check_gpt_start(_metadata, self, GPT_OFFSET + 512);
	ASSERT_EQ('s', map[512]);
	ASSERT_EQ(0, munmap(map, 8192));
	close(fd);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;
	raw = open(part, O_RDONLY);
	ASSERT_LE(0, raw);
	ASSERT_EQ(0, ioctl(raw, BLKGETSIZE64, &bytes));
	ASSERT_EQ(IMAGE_SIZE, bytes);
	close(raw);
	ASSERT_EQ(0, mount(part, self->mountpoint, "vfat", 0, "usefree"));
	self->mounted = true;
	self->mount_fd = open(self->mountpoint, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, self->mount_fd);
	fd = openat(self->mount_fd, self->data_path, O_RDONLY);
	ASSERT_LE(0, fd);
	ASSERT_EQ(1, pread(fd, &byte, 1, 512));
	ASSERT_EQ('s', byte);
	close(fd);
}

TEST_F_TIMEOUT(shrink_fault, gpt_overlap_scratch_retry, 180)
{
	struct _fixture_variant_shrink_fault damaged = *variant;
	char whole[32], part[32], byte;
	uint64_t start;
	int fd, raw;

	if (!variant->gpt_overlap || variant->reverse || variant->write_through)
		SKIP(return, "requires the overlapping GPT move volatile cache variant");

	damaged.gpt_only_backup = true;
	start_disk(_metadata, self, &damaged);
	fd = openat(self->mount_fd, self->data_path, O_RDWR);
	ASSERT_LE(0, fd);
	/* Persist the first destructive write to the overlapping destination. */
	self->disk->fail_write = 1;
	self->disk->fail_write_sector = GPT_FRONT_OFFSET / 512;
	self->disk->fail_after = true;
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(-1, run_operation(self, fd));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(1, atomic_load(&self->disk->hit));
	ASSERT_EQ(-1, pread(fd, &byte, 1, 0));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(-1, pwrite(fd, "x", 1, 0));
	ASSERT_TRUE(errno == EIO || errno == EROFS);
	ASSERT_EQ(IMAGE_SIZE, gpt_length_at(_metadata, self, false, &start));
	ASSERT_EQ(GPT_MOVE_OFFSET, start);
	ASSERT_EQ(IMAGE_SIZE, gpt_length_at(_metadata, self, true, &start));
	ASSERT_EQ(GPT_MOVE_OFFSET, start);

	/* Rescan the same device, then write to the mounted scratch copy. */
	atomic_store(&self->disk->armed, 0);
	close(fd);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;
	snprintf(whole, sizeof(whole), "/dev/loop%d", self->loop);
	raw = open(whole, O_RDONLY);
	ASSERT_LE(0, raw);
	ASSERT_EQ(0, ioctl(raw, BLKRRPART));
	close(raw);
	check_gpt_start(_metadata, self, GPT_MOVE_OFFSET);
	snprintf(part, sizeof(part), "/dev/loop%dp1", self->loop);
	ASSERT_EQ(0, mount(part, self->mountpoint, "vfat", 0, "usefree"));
	self->mounted = true;
	self->mount_fd = open(self->mountpoint, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, self->mount_fd);
	fd = openat(self->mount_fd, self->data_path, O_RDWR);
	ASSERT_LE(0, fd);
	ASSERT_EQ(1, pwrite(fd, "+", 1, 8192));
	ASSERT_EQ(0, fsync(fd));
	ASSERT_EQ(0, run_operation(self, fd));
	ASSERT_EQ(1, pread(fd, &byte, 1, 8192));
	ASSERT_EQ('+', byte);
	close(fd);
	recover_gpt_start_change(_metadata, self, true);
}

TEST_F_TIMEOUT(shrink_fault, gpt_journal_live_contract, 180)
{
	struct fs_partition_change req;
	struct stat before, after;
	char *map;
	int fd;

	if (!variant->gpt_journal || variant->reverse || variant->write_through)
		SKIP(return, "requires the journaled GPT move volatile cache variant");

	start_disk(_metadata, self, variant);
	req = gpt_request(self);
	req.flags |= FS_PARTITION_CHANGE_RECOVER;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EINVAL, errno);
	req = gpt_request(self);
	req.scratch_start += 512;
	ASSERT_EQ(-1, ioctl(self->mount_fd, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EINVAL, errno);
	req = gpt_request(self);

	fd = openat(self->mount_fd, self->data_path, O_RDWR);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, fstat(fd, &before));
	map = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ASSERT_NE(MAP_FAILED, map);
	ASSERT_EQ(expected_byte(self, 512), (unsigned char)map[512]);
	ASSERT_EQ(0, ioctl(fd, FS_IOC_CHANGE_PARTITION, &req));
	check_gpt_start(_metadata, self, self->gpt_target);
	ASSERT_EQ(0, fstat(fd, &after));
	ASSERT_EQ(before.st_dev, after.st_dev);
	ASSERT_EQ(before.st_ino, after.st_ino);
	ASSERT_EQ(expected_byte(self, 512), (unsigned char)map[512]);
	map[512] = 'j';
	ASSERT_EQ(0, msync(map, 8192, MS_SYNC));
	ASSERT_EQ(0, fsync(fd));

	req.old_start = self->gpt_target;
	req.new_start = self->gpt_start;
	ASSERT_EQ(0, ioctl(fd, FS_IOC_CHANGE_PARTITION, &req));
	check_gpt_start(_metadata, self, self->gpt_start);
	ASSERT_EQ('j', map[512]);
	ASSERT_EQ(0, munmap(map, 8192));
	close(fd);
}

TEST_F_TIMEOUT(shrink_fault, gpt_journal_retry, 180)
{
	char whole[32], path[64], byte, entry_type[16];
	struct fs_partition_change req;
	struct blkpg_partition alias;
	struct blkpg_ioctl_arg add = {
		.op = BLKPG_ADD_PARTITION, .datalen = sizeof(alias), .data = &alias,
	};
	int fd, raw;

	if (!variant->gpt_journal || variant->reverse || variant->write_through)
		SKIP(return, "requires the journaled GPT move volatile cache variant");

	start_disk(_metadata, self, variant);
	fd = openat(self->mount_fd, self->data_path, O_RDWR);
	ASSERT_LE(0, fd);
	/* Persist a destructive write after the first redo batch is durable. */
	self->disk->fail_write = 1;
	self->disk->fail_write_sector = (self->gpt_target + self->gpt_size - 512) / 512;
	self->disk->fail_after = true;
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(-1, run_operation(self, fd));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(1, atomic_load(&self->disk->hit));
	ASSERT_EQ(-1, pread(fd, &byte, 1, 0));
	ASSERT_EQ(EIO, errno);

	/* Both GPTs hide the damaged start even from readers without journal support. */
	ASSERT_EQ(sizeof(entry_type), pread(self->image_fd, entry_type, sizeof(entry_type), 1024));
	for (unsigned int i = 0; i < sizeof(entry_type); i++)
		ASSERT_EQ(0, entry_type[i]);
	ASSERT_EQ(sizeof(entry_type), pread(self->image_fd, entry_type, sizeof(entry_type),
					    self->gpt_capacity - 512 - GPT_ARRAY_BYTES));
	for (unsigned int i = 0; i < sizeof(entry_type); i++)
		ASSERT_EQ(0, entry_type[i]);

	close(fd);
	close(self->mount_fd);
	self->mount_fd = -1;
	ASSERT_EQ(0, umount(self->mountpoint));
	self->mounted = false;
	snprintf(whole, sizeof(whole), "/dev/loop%d", self->loop);
	raw = open(whole, O_RDWR | O_EXCL);
	ASSERT_LE(0, raw);
	ASSERT_EQ(0, ioctl(raw, BLKRRPART));
	snprintf(path, sizeof(path), "/sys/class/block/loop%dp1/start", self->loop);
	ASSERT_EQ(-1, access(path, F_OK));
	ASSERT_EQ(ENOENT, errno);

	req = gpt_request(self);
	alias = (struct blkpg_partition) {
		.start = req.old_start, .length = req.old_size, .pno = 3,
	};
	ASSERT_EQ(-1, ioctl(raw, BLKPG, &add));
	ASSERT_EQ(EBUSY, errno);

	/* Neither the descriptor nor the journal flag alone requests replay. */
	ASSERT_EQ(-1, ioctl(raw, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EINVAL, errno);
	req.flags = FS_PARTITION_CHANGE_RECOVER;
	ASSERT_EQ(-1, ioctl(raw, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EINVAL, errno);
	req.flags |= FS_PARTITION_CHANGE_JOURNAL;

	req.new_start += 512;
	ASSERT_EQ(-1, ioctl(raw, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(ESTALE, errno);
	req = gpt_request(self);
	req.flags |= FS_PARTITION_CHANGE_RECOVER;
	req.new_size -= 512;
	ASSERT_EQ(-1, ioctl(raw, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EINVAL, errno);
	req.new_size = req.old_size;

	/* A failed recovery must leave the same redo available on retry. */
	atomic_store(&self->disk->hit, 0);
	ASSERT_EQ(-1, ioctl(raw, FS_IOC_CHANGE_PARTITION, &req));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(1, atomic_load(&self->disk->hit));
	ASSERT_EQ(-1, access(path, F_OK));
	ASSERT_EQ(ENOENT, errno);
	atomic_store(&self->disk->armed, 0);
	ASSERT_EQ(0, ioctl(raw, FS_IOC_CHANGE_PARTITION, &req));
	close(raw);
	recover_gpt_start_change(_metadata, self, true);
}

TEST_F_TIMEOUT(shrink_fault, volume_geometry_uncertain, 180)
{
	struct fat_volume_geometry geometry;
	unsigned int flushes;

	if (variant->write_through || variant->reverse || variant->relocate || variant->grow ||
	    variant->grow_tables || variant->front_grow ||
	    variant->defrag || variant->front || variant->volume || variant->gpt)
		SKIP(return, "requires an unused-tail shrink with volatile cache");
	start_disk(_metadata, self, variant);
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(0, ioctl(self->mount_fd, FAT_IOCTL_CHANGE_VOLUME, &self->change));
	flushes = atomic_load(&self->disk->flushes);
	ASSERT_GT(flushes, 1);
	stop_disk(self);

	/* The primary boot sector is already durable at the final FSInfo flush. */
	start_disk(_metadata, self, variant);
	self->disk->fail_flush = flushes;
	atomic_store(&self->disk->armed, 1);
	ASSERT_EQ(-1, ioctl(self->mount_fd, FAT_IOCTL_CHANGE_VOLUME, &self->change));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(1, atomic_load(&self->disk->hit));
	ASSERT_EQ(-1, ioctl(self->mount_fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &geometry));
	ASSERT_EQ(EIO, errno);
	ASSERT_EQ(-1, ioctl(self->mount_fd, FAT_IOCTL_CHANGE_VOLUME, &self->change));
	ASSERT_EQ(EIO, errno);
}

TEST_HARNESS_MAIN
