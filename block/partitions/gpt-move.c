// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/crc32.h>
#include <linux/efi.h>
#include <linux/mm.h>
#include <linux/sched/signal.h>
#include <linux/unaligned.h>
#include "gpt-move.h"

static_assert(sizeof(struct gpt_move_log) <= 512);

static int gpt_move_io(struct block_device *bdev, sector_t lba, struct page **pages,
		       unsigned int bytes, blk_opf_t op)
{
	unsigned int n = DIV_ROUND_UP(bytes, PAGE_SIZE);
	struct bio *bio = bio_alloc(bdev, n, op, GFP_NOIO);
	unsigned int i;
	int err;

	bio->bi_iter.bi_sector = lba * (bdev_logical_block_size(bdev) >> SECTOR_SHIFT);
	for (i = 0; i < n; i++) {
		unsigned int len = min_t(unsigned int, bytes, PAGE_SIZE);

		__bio_add_page(bio, pages[i], len, 0);
		bytes -= len;
	}
	err = submit_bio_wait(bio);
	bio_put(bio);
	return err;
}

int gpt_move_log_write(struct block_device *bdev, sector_t lba, struct page *page,
		       struct gpt_move_log *log)
{
	unsigned int block_size = bdev_logical_block_size(bdev);
	void *data = page_address(page);
	int err;

	memset(data, 0, block_size);
	if (log) {
		log->crc = 0;
		log->crc = cpu_to_le32(crc32_le(~0, (const u8 *)log, sizeof(*log)));
		memcpy(data, log, sizeof(*log));
	}
	err = gpt_move_io(bdev, lba, &page, block_size, REQ_OP_WRITE | REQ_SYNC);
	return err ?: blkdev_issue_flush(bdev);
}

bool gpt_move_log_valid(const struct gpt_move_log *log, unsigned int block_size)
{
	struct gpt_move_log copy = *log;
	u64 blocks = le64_to_cpu(log->blocks), done = le64_to_cpu(log->done);
	u64 step = GPT_MOVE_BATCH / block_size, size;
	unsigned int i;

	copy.crc = 0;
	if (le32_to_cpu(log->crc) != crc32_le(~0, (const u8 *)&copy, sizeof(copy)) ||
	    check_mul_overflow(blocks, (u64)block_size, &size) || !size ||
	    done > blocks || (done < blocks && !IS_ALIGNED(done, step)) ||
	    le32_to_cpu(log->redo) > 1 || (log->redo && done == blocks))
		return false;
	for (i = 0; i < GPT_MOVE_PATCHES; i++) {
		u64 offset = le64_to_cpu(log->patch_offset[i]);

		if (offset && (offset > size - sizeof(__le32) ||
			       !IS_ALIGNED(offset, sizeof(__le32))))
			return false;
	}
	return true;
}

static u32 gpt_move_data_crc(struct page **pages, unsigned int bytes)
{
	u32 crc = ~0;
	unsigned int i;

	for (i = 0; bytes; i++) {
		unsigned int len = min_t(unsigned int, bytes, PAGE_SIZE);

		crc = crc32_le(crc, page_address(pages[i]), len);
		bytes -= len;
	}
	return crc;
}

static void gpt_move_patch(const struct gpt_move_log *log, struct page **pages,
			   u64 first_byte, unsigned int bytes)
{
	unsigned int i;

	for (i = 0; i < GPT_MOVE_PATCHES; i++) {
		u64 offset = le64_to_cpu(log->patch_offset[i]);

		if (offset && offset >= first_byte && offset - first_byte < bytes) {
			u64 pos = offset - first_byte;
			u8 *addr = page_address(pages[pos / PAGE_SIZE]);

			put_unaligned(log->patch_value[i], (__le32 *)(addr + offset_in_page(pos)));
		}
	}
}

int gpt_move_copy(struct block_device *bdev, sector_t lba, struct page *log_page,
		  struct gpt_move_log *log)
{
	struct page *pages[DIV_ROUND_UP(GPT_MOVE_BATCH, PAGE_SIZE)];
	unsigned int block_size = bdev_logical_block_size(bdev);
	u64 old = le64_to_cpu(log->old_start), new = le64_to_cpu(log->new_start);
	u64 blocks = le64_to_cpu(log->blocks), done = le64_to_cpu(log->done);
	u64 shift = old < new ? new - old : old - new;
	unsigned int n = 0;
	int err = 0;

	if (done == blocks)
		return 0;
	while (n < ARRAY_SIZE(pages)) {
		pages[n] = alloc_page(GFP_NOIO);
		if (!pages[n]) {
			err = -ENOMEM;
			goto out;
		}
		n++;
	}

	while (done < blocks) {
		u64 count = min_t(u64, GPT_MOVE_BATCH / block_size, blocks - done);
		u64 first = old < new ? blocks - done - count : done;
		unsigned int bytes = count * block_size;

		if (fatal_signal_pending(current)) {
			err = -EINTR;
			break;
		}

		if (log->redo) {
			err = gpt_move_io(bdev, lba + 1, pages, bytes, REQ_OP_READ);
			if (!err && gpt_move_data_crc(pages, bytes) != le32_to_cpu(log->data_crc))
				err = -EUCLEAN;
			if (err)
				break;
		} else {
			err = gpt_move_io(bdev, old + first, pages, bytes, REQ_OP_READ);
			if (err)
				break;
			gpt_move_patch(log, pages, first * block_size, bytes);

			/* A batch that overwrites its own source requires durable redo. */
			if (count > shift) {
				err = gpt_move_io(bdev, lba + 1, pages, bytes,
						  REQ_OP_WRITE | REQ_SYNC);
				if (!err)
					err = blkdev_issue_flush(bdev);
				if (err)
					break;
				log->redo = cpu_to_le32(1);
				log->data_crc = cpu_to_le32(gpt_move_data_crc(pages, bytes));
				err = gpt_move_log_write(bdev, lba, log_page, log);
				if (err)
					break;
			}
		}

		err = gpt_move_io(bdev, new + first, pages, bytes, REQ_OP_WRITE | REQ_SYNC);
		if (!err)
			err = blkdev_issue_flush(bdev);
		if (err)
			break;
		done += count;
		log->done = cpu_to_le64(done);
		log->redo = 0;
		log->data_crc = 0;
		err = gpt_move_log_write(bdev, lba, log_page, log);
		if (err)
			break;
		cond_resched();
	}

out:
	while (n)
		__free_page(pages[--n]);
	return err;
}
