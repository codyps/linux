/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _BLOCK_PARTITIONS_GPT_MOVE_H
#define _BLOCK_PARTITIONS_GPT_MOVE_H

#include <linux/sizes.h>

#define GPT_MOVE_MAGIC "GPTMV001"
#define GPT_MOVE_BATCH SZ_128K
#define GPT_MOVE_PATCHES 2

/* Geometry and progress are in disk logical blocks. Patch offsets are bytes. */
struct gpt_move_log {
	u8 magic[8];
	efi_guid_t disk_guid;
	efi_guid_t part_guid;
	efi_guid_t part_type;
	__le64 old_start;
	__le64 new_start;
	__le64 blocks;
	__le64 done;
	__le32 entry;
	__le32 redo;
	__le32 data_crc;
	__le32 crc;
	__le64 patch_offset[GPT_MOVE_PATCHES];
	__le32 patch_value[GPT_MOVE_PATCHES];
};

int gpt_move_log_write(struct block_device *bdev, sector_t lba, struct page *page,
		       struct gpt_move_log *log);
bool gpt_move_log_valid(const struct gpt_move_log *log, unsigned int block_size);
int gpt_move_copy(struct block_device *bdev, sector_t lba, struct page *log_page,
		  struct gpt_move_log *log);

#endif
