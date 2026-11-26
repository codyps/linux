// SPDX-License-Identifier: GPL-2.0-only
/*
 * FAT32 cluster relocation, with a sector-atomic FSInfo redo record.
 *
 * The caller freezes writers and holds relocate_lock for write, s_lock and
 * fat_lock. The gate drains readers before pinning inodes and invalidating
 * mappings. Only regular inodes are locked: a directory reader may already
 * hold its inode lock while waiting for the gate. Inode references survive
 * until after thaw, but inode locks and the gate must be dropped before thaw.
 *
 * User copies must run outside the gate: they can fault on a FAT mapping and
 * wait for the freeze, or recursively enter a reader behind the gate's writer.
 */
#include <linux/bitmap.h>
#include <linux/blkdev.h>
#include <linux/build_bug.h>
#include <linux/crc32.h>
#include <linux/pagemap.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include "fat.h"

struct fat_move_record {
	u8 magic[8];
	__le32 source;
	__le32 destination;
	__le32 next;
	__le32 predecessor;
	__le32 max_cluster;
	__le32 data_start;
	__le32 sec_per_clus;
	__le32 root;
	__le32 crc;
};

static_assert(sizeof(struct fat_move_record) == 44);
static_assert(offsetof(struct fat_boot_fsinfo, reserved1) +
	      sizeof(struct fat_move_record) <= 512);

struct fat_move_dir {
	struct list_head list;
	u32 head;
};

struct fat_move_state {
	u32 *fat;
	u32 *prev;
	unsigned long *seen;
	struct list_head dirs;
};

static bool fat_move_data(struct msdos_sb_info *sbi, u32 value)
{
	return value >= FAT_START_ENT && value < sbi->max_cluster;
}

static int fat_move_flush_bh(struct buffer_head *bh)
{
	mark_buffer_dirty(bh);
	return sync_dirty_buffer(bh);
}

static int fat_move_log(struct super_block *sb, const struct fat_move_record *rec)
{
	struct buffer_head *bh = sb_bread(sb, MSDOS_SB(sb)->fsinfo_sector);
	struct fat_boot_fsinfo *info;
	int err;

	if (!bh)
		return -EIO;
	info = (void *)bh->b_data;
	lock_buffer(bh);
	if (rec)
		memcpy(info->reserved1, rec, sizeof(*rec));
	else
		memset(info->reserved1, 0, sizeof(struct fat_move_record));
	unlock_buffer(bh);
	err = fat_move_flush_bh(bh);
	brelse(bh);
	return err ?: blkdev_issue_flush(sb->s_bdev);
}

static void fat_move_free_state(struct fat_move_state *st)
{
	struct fat_move_dir *dir, *tmp;

	if (!st)
		return;
	list_for_each_entry_safe(dir, tmp, &st->dirs, list) {
		list_del(&dir->list);
		kfree(dir);
	}
	bitmap_free(st->seen);
	kvfree(st->prev);
	kvfree(st->fat);
	kfree(st);
}

void fat_move_unlock(struct fat_move_ctx *ctx)
{
	if (ctx->target && ctx->nr_locked) {
		inode_unlock(ctx->target);
		ctx->nr_locked = 0;
	}
	while (ctx->nr_locked)
		inode_unlock(ctx->inodes[--ctx->nr_locked]);
}

void fat_move_release(struct fat_move_ctx *ctx)
{
	unsigned int i;

	for (i = 0; i < ctx->nr_inodes; i++)
		iput(ctx->inodes[i]);
	kvfree(ctx->inodes);
	fat_move_free_state(ctx->state);
}

static struct fat_move_state *fat_move_load(struct super_block *sb, bool mirrors)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_move_state *st;
	struct buffer_head *bh;
	u32 first, last, c, value, entries = sb->s_blocksize / 4;
	unsigned int copy;
	int err = -ENOMEM;

	st = kzalloc_obj(*st, GFP_NOFS);
	if (!st)
		return ERR_PTR(err);
	INIT_LIST_HEAD(&st->dirs);
	st->fat = kvcalloc(sbi->max_cluster, sizeof(u32), GFP_NOFS);
	st->prev = kvcalloc(sbi->max_cluster, sizeof(u32), GFP_NOFS);
	st->seen = bitmap_zalloc(sbi->max_cluster, GFP_NOFS);
	if (!st->fat || !st->prev || !st->seen)
		goto fail;
	for (copy = 0; copy < (mirrors ? sbi->fats : 1); copy++) {
		for (first = 0; first < sbi->max_cluster; first += entries) {
			bh = sb_bread(sb, sbi->fat_start +
				      (sector_t)copy * sbi->fat_length + first / entries);
			if (!bh) {
				err = -EIO;
				goto fail;
			}
			last = min_t(unsigned long, first + entries, sbi->max_cluster);
			for (c = first; c < last; c++) {
				value = le32_to_cpu(((__le32 *)bh->b_data)[c - first]);
				value &= 0x0fffffff;
				if (!copy) {
					st->fat[c] = value;
				} else if (st->fat[c] != value) {
					brelse(bh);
					err = -EUCLEAN;
					goto fail;
				}
			}
			brelse(bh);
			cond_resched();
		}
	}
	return st;
fail:
	fat_move_free_state(st);
	return ERR_PTR(err);
}

static int fat_move_put(struct super_block *sb, u32 cluster, u32 next)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct buffer_head *bh;
	__le32 *entry;
	u32 value;
	unsigned int copy;
	int err = 0;

	for (copy = 0; copy < sbi->fats; copy++) {
		bh = sb_bread(sb, sbi->fat_start + (sector_t)copy * sbi->fat_length +
			      ((sector_t)cluster * 4 >> sb->s_blocksize_bits));
		if (!bh)
			return -EIO;
		entry = (__le32 *)(bh->b_data + (cluster * 4 & (sb->s_blocksize - 1)));
		value = le32_to_cpu(*entry);
		/* A failed write can leave an uptodate, clean, uncommitted buffer. */
		lock_buffer(bh);
		*entry = cpu_to_le32((value & 0xf0000000) | next);
		unlock_buffer(bh);
		err = fat_move_flush_bh(bh);
		brelse(bh);
		if (err)
			return err;
	}
	return blkdev_issue_flush(sb->s_bdev);
}

static int fat_move_queue(struct fat_move_state *st, u32 head)
{
	struct fat_move_dir *dir = kmalloc_obj(*dir, GFP_NOFS);

	if (!dir)
		return -ENOMEM;
	dir->head = head;
	list_add_tail(&dir->list, &st->dirs);
	return 0;
}

static int fat_move_mark_chain(struct super_block *sb, struct fat_move_state *st,
			       u32 head, u32 bytes)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	u32 c = head, count = 0, next;

	if (!head)
		return bytes ? -EUCLEAN : 0;
	for (;;) {
		if (!fat_move_data(sbi, c) || test_and_set_bit(c, st->seen))
			return -EUCLEAN;
		count++;
		next = st->fat[c];
		if (next >= 0x0ffffff8)
			break;
		if (!fat_move_data(sbi, next))
			return -EUCLEAN;
		c = next;
	}
	return (u64)count * sbi->cluster_size < bytes ? -EUCLEAN : 0;
}

static bool fat_move_dot(const struct msdos_dir_entry *de)
{
	return de->name[0] == '.' &&
		(de->name[1] == ' ' || (de->name[1] == '.' && de->name[2] == ' '));
}

/* In replay, resolve both sides of a partially published FAT link. */
static u32 fat_move_resolve(u32 c, const struct fat_move_record *rec)
{
	return rec && c == le32_to_cpu(rec->source) ?
		le32_to_cpu(rec->destination) : c;
}

static int fat_move_entries(struct super_block *sb, struct fat_move_state *st,
			    const struct fat_move_record *rec, bool discover,
			    struct buffer_head *bh, bool *end)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct msdos_dir_entry *de = (void *)bh->b_data;
	bool changed = false;
	u32 n, head;
	int err;

	for (n = 0; n < sbi->dir_per_block; n++, de++) {
		if (!de->name[0]) {
			*end = true;
			break;
		}
		if (de->name[0] == DELETED_FLAG || de->attr & ATTR_VOLUME)
			continue;
		head = fat_get_start(sbi, de);
		if (rec) {
			head = fat_move_resolve(head, rec);
			if (head == le32_to_cpu(rec->destination)) {
				fat_set_start(de, head);
				changed = true;
			}
		}
		if (fat_move_dot(de))
			continue;
		if (!rec) {
			err = fat_move_mark_chain(sb, st, head, le32_to_cpu(de->size));
			if (err)
				return err;
		}
		if (discover && de->attr & ATTR_DIR) {
			if (!fat_move_data(sbi, head))
				return -EUCLEAN;
			err = fat_move_queue(st, head);
			if (err)
				return err;
		}
	}
	return changed ? fat_move_flush_bh(bh) : 0;
}

static int fat_move_walk(struct super_block *sb, struct fat_move_state *st,
			 const struct fat_move_record *rec, bool discover)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_move_dir *dir;
	struct buffer_head *bh;
	u32 c, next, sector, steps;
	bool end;
	int err;

	if (rec)
		bitmap_zero(st->seen, sbi->max_cluster);
	list_for_each_entry(dir, &st->dirs, list) {
		c = fat_move_resolve(dir->head, rec);
		end = false;
		steps = 0;
		while (fat_move_data(sbi, c)) {
			if (++steps >= sbi->max_cluster ||
			    (rec && test_and_set_bit(c, st->seen)))
				return -EUCLEAN;
			for (sector = 0; sector < sbi->sec_per_clus && !end; sector++) {
				bh = sb_bread(sb, fat_clus_to_blknr(sbi, c) + sector);
				if (!bh)
					return -EIO;
				err = fat_move_entries(sb, st, rec, discover, bh, &end);
				brelse(bh);
				if (err)
					return err;
			}
			next = st->fat[c];
			if (next >= 0x0ffffff8)
				break;
			c = fat_move_resolve(next, rec);
			if (!fat_move_data(sbi, c))
				return -EUCLEAN;
		}
		cond_resched();
	}
	return rec ? blkdev_issue_flush(sb->s_bdev) : 0;
}

static int fat_move_root(struct super_block *sb, u32 source, u32 destination)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct buffer_head *primary, *backup = NULL;
	struct fat_boot_sector *b;
	u32 backup_sector;
	int err = 0;

	if (sbi->root_cluster != source && sbi->root_cluster != destination)
		return 0;
	primary = sb_bread(sb, 0);
	if (!primary)
		return -EIO;
	b = (void *)primary->b_data;
	backup_sector = le16_to_cpu(b->fat32.backup_boot);
	if (backup_sector && backup_sector != 0xffff) {
		if (backup_sector >= sbi->fat_start) {
			err = -EUCLEAN;
			goto out;
		}
		backup = sb_bread(sb, backup_sector);
		if (!backup) {
			err = -EIO;
			goto out;
		}
		b = (void *)backup->b_data;
		b->fat32.root_cluster = cpu_to_le32(destination);
		err = fat_move_flush_bh(backup);
		if (!err)
			err = blkdev_issue_flush(sb->s_bdev);
	}
	if (!err) {
		b = (void *)primary->b_data;
		b->fat32.root_cluster = cpu_to_le32(destination);
		err = fat_move_flush_bh(primary);
		if (!err)
			err = blkdev_issue_flush(sb->s_bdev);
		if (!err)
			sbi->root_cluster = destination;
	}
out:
	brelse(backup);
	brelse(primary);
	return err;
}

static void fat_move_update_inodes(struct super_block *sb,
				   struct fat_move_ctx *ctx, u32 source, u32 destination)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_move_state *st = ctx->state;
	struct fat_move_dir *dir;
	struct msdos_inode_info *mi;
	sector_t block, first = fat_clus_to_blknr(sbi, source);
	loff_t pos;
	unsigned int i;

	for (i = 0; i < ctx->nr_inodes; i++) {
		if (ctx->target && ctx->inodes[i] != ctx->target)
			continue;
		mi = MSDOS_I(ctx->inodes[i]);
		pos = mi->i_pos;
		fat_detach(ctx->inodes[i]);
		if (mi->i_start == source)
			mi->i_start = destination;
		if (mi->i_logstart == source)
			mi->i_logstart = destination;
		block = pos >> sbi->dir_per_block_bits;
		if (pos && block >= first && block < first + sbi->sec_per_clus)
			pos += ((loff_t)destination - source) * sbi->sec_per_clus *
				 sbi->dir_per_block;
		if (pos && ctx->inodes[i]->i_ino != MSDOS_ROOT_INO)
			fat_attach(ctx->inodes[i], pos);
		else
			mi->i_pos = pos;
		fat_cache_inval_inode(ctx->inodes[i]);
		mmb_invalidate(&mi->i_metadata_bhs);
	}
	list_for_each_entry(dir, &st->dirs, list)
		if (dir->head == source)
			dir->head = destination;
}

static int fat_move_apply(struct super_block *sb, struct fat_move_state *st,
			  const struct fat_move_record *rec, bool discover)
{
	u32 source = le32_to_cpu(rec->source);
	u32 destination = le32_to_cpu(rec->destination);
	u32 next = le32_to_cpu(rec->next);
	u32 pred = le32_to_cpu(rec->predecessor);
	int err;

	err = fat_move_put(sb, destination, next);
	if (err)
		return err;
	st->fat[destination] = next;
	if (pred) {
		if (st->fat[pred] != source && st->fat[pred] != destination)
			return -EUCLEAN;
		err = fat_move_put(sb, pred, destination);
		if (err)
			return err;
		st->fat[pred] = destination;
	} else {
		err = fat_move_walk(sb, st, rec, discover);
		if (!err)
			err = fat_move_root(sb, source, destination);
		if (err)
			return err;
	}
	err = fat_move_put(sb, source, FAT_ENT_FREE);
	if (err)
		return err;
	st->fat[source] = FAT_ENT_FREE;
	st->prev[destination] = pred;
	st->prev[source] = 0;
	if (fat_move_data(MSDOS_SB(sb), next))
		st->prev[next] = destination;
	return 0;
}

static int fat_move_copy(struct super_block *sb, u32 source, u32 destination)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct buffer_head *src, *dst;
	u32 n;
	int err;

	for (n = 0; n < sbi->sec_per_clus; n++) {
		src = sb_bread(sb, fat_clus_to_blknr(sbi, source) + n);
		dst = sb_getblk(sb, fat_clus_to_blknr(sbi, destination) + n);
		if (!src || !dst) {
			brelse(src);
			brelse(dst);
			return -EIO;
		}
		/* File data writes need not update a raw-device read's alias. */
		lock_buffer(src);
		if (buffer_dirty(src)) {
			unlock_buffer(src);
			brelse(src);
			brelse(dst);
			return -EBUSY;
		}
		clear_buffer_uptodate(src);
		unlock_buffer(src);
		err = bh_read(src, REQ_SYNC);
		if (err) {
			brelse(src);
			brelse(dst);
			return err;
		}
		lock_buffer(dst);
		memcpy(dst->b_data, src->b_data, sb->s_blocksize);
		set_buffer_uptodate(dst);
		unlock_buffer(dst);
		err = fat_move_flush_bh(dst);
		brelse(src);
		brelse(dst);
		if (err)
			return err;
	}
	return blkdev_issue_flush(sb->s_bdev);
}

static int fat_move_invalidate_inode(struct inode *inode)
{
	struct address_space *mapping = inode->i_mapping;
	struct folio_batch fbatch;
	pgoff_t index = 0;
	unsigned int i;
	int err = 0;

	if (IS_SWAPFILE(inode))
		return -EBUSY;
	inode_dio_wait(inode);
	filemap_invalidate_lock(mapping);
	unmap_mapping_range(mapping, 0, 0, 0);
	folio_batch_init(&fbatch);
	while (filemap_get_folios(mapping, &index, (pgoff_t)-1, &fbatch)) {
		for (i = 0; i < folio_batch_count(&fbatch); i++)
			if (folio_maybe_dma_pinned(fbatch.folios[i]))
				err = -EBUSY;
		folio_batch_release(&fbatch);
		if (err)
			break;
	}
	if (!err)
		err = invalidate_inode_pages2(mapping);
	filemap_invalidate_unlock(mapping);
	return err;
}

static int fat_move_pin(struct super_block *sb, struct fat_move_ctx *ctx)
{
	struct inode *inode;
	u32 count = 0;
	unsigned int pass;
	int err;

	spin_lock(&sb->s_inode_list_lock);
	list_for_each_entry(inode, &sb->s_inodes, i_sb_list)
		count++;
	spin_unlock(&sb->s_inode_list_lock);
	ctx->inodes = kvmalloc_array(count, sizeof(*ctx->inodes), GFP_NOFS);
	if (!ctx->inodes)
		return -ENOMEM;
	spin_lock(&sb->s_inode_list_lock);
	for (pass = 0; pass < 2; pass++) {
		list_for_each_entry(inode, &sb->s_inodes, i_sb_list) {
			if (inode == MSDOS_SB(sb)->fat_inode || inode == MSDOS_SB(sb)->fsinfo_inode)
				continue;
			if (S_ISREG(inode->i_mode) != !pass)
				continue;
			if (ctx->nr_inodes >= count || !igrab(inode)) {
				spin_unlock(&sb->s_inode_list_lock);
				return -EBUSY;
			}
			ctx->inodes[ctx->nr_inodes++] = inode;
		}
		if (!pass)
			ctx->nr_regular = ctx->nr_inodes;
	}
	spin_unlock(&sb->s_inode_list_lock);
	if (ctx->target) {
		if (!inode_trylock(ctx->target))
			return -EBUSY;
		ctx->nr_locked = 1;
		return fat_move_invalidate_inode(ctx->target);
	}
	for (count = 0; count < ctx->nr_regular; count++) {
		inode = ctx->inodes[count];
		if (!inode_trylock(inode))
			return -EBUSY;
		ctx->nr_locked++;
		err = fat_move_invalidate_inode(inode);
		if (err)
			return err;
	}
	return 0;
}

static int fat_move_invalidate_hints(struct super_block *sb)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	int err;

	sbi->shrink_pending = true;
	err = fat_clusters_flush(sb);
	if (!err)
		err = sync_blockdev(sb->s_bdev);
	return err ?: blkdev_issue_flush(sb->s_bdev);
}

static int fat_move_prepare(struct super_block *sb, struct fat_move_ctx *ctx)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_move_state *st;
	struct buffer_head *bh;
	struct fat_boot_fsinfo *info;
	u32 c, next, i;
	int err;

	if (!sbi->options.isvfat || sbi->options.nfs)
		return -EOPNOTSUPP;
	if (!sbi->fsinfo_sector || sbi->fsinfo_sector >= sbi->fat_start)
		return -EUCLEAN;
	bh = sb_bread(sb, sbi->fsinfo_sector);
	if (!bh)
		return -EIO;
	info = (void *)bh->b_data;
	if (!IS_FSINFO(info))
		err = -EUCLEAN;
	else
		err = memchr_inv(info->reserved1, 0, sizeof(info->reserved1)) ?
			-EOPNOTSUPP : 0;
	brelse(bh);
	if (err)
		return err;
	err = fat_move_pin(sb, ctx);
	if (err)
		return err;
	st = fat_move_load(sb, true);
	if (IS_ERR(st))
		return PTR_ERR(st);
	ctx->state = st;
	for (c = FAT_START_ENT; c < sbi->max_cluster; c++) {
		next = st->fat[c];
		if (fat_move_data(sbi, next)) {
			if (st->prev[next])
				return -EUCLEAN;
			st->prev[next] = c;
		}
	}
	err = fat_move_mark_chain(sb, st, sbi->root_cluster, 0);
	if (!err)
		err = fat_move_queue(st, sbi->root_cluster);
	if (!err)
		err = fat_move_walk(sb, st, NULL, true);
	if (err)
		return err;
	for (i = 0; i < ctx->nr_inodes; i++) {
		if (!ctx->inodes[i]->i_nlink) {
			err = fat_move_mark_chain(sb, st, MSDOS_I(ctx->inodes[i])->i_start, 0);
			if (err)
				return err;
		}
	}
	for (c = FAT_START_ENT; c < sbi->max_cluster; c++)
		if (st->fat[c] && st->fat[c] != BAD_FAT32 && !test_bit(c, st->seen))
			return -EUCLEAN;
	return 0;
}

static int fat_move_one(struct super_block *sb, struct fat_move_ctx *ctx,
			u32 source, u32 destination)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_move_state *st = ctx->state;
	struct fat_move_record rec;
	int err, retry;

	err = fat_move_copy(sb, source, destination);
	if (err)
		return err;
	memset(&rec, 0, sizeof(rec));
	memcpy(rec.magic, "FATMOV01", sizeof(rec.magic));
	rec.source = cpu_to_le32(source);
	rec.destination = cpu_to_le32(destination);
	rec.next = cpu_to_le32(st->fat[source]);
	rec.predecessor = cpu_to_le32(st->prev[source]);
	rec.max_cluster = cpu_to_le32(sbi->max_cluster);
	rec.data_start = cpu_to_le32(sbi->data_start);
	rec.sec_per_clus = cpu_to_le32(sbi->sec_per_clus);
	rec.root = cpu_to_le32(sbi->root_cluster);
	rec.crc = cpu_to_le32(crc32_le(~0U, (void *)&rec, offsetof(typeof(rec), crc)));
	err = fat_move_log(sb, &rec);
	if (!err)
		err = fat_move_apply(sb, st, &rec, false);
	if (!err) {
		fat_move_update_inodes(sb, ctx, source, destination);
		err = fat_move_log(sb, NULL);
	}
	if (err) {
		/* A reported EIO may have persisted the intent or pointer. */
		retry = fat_move_log(sb, &rec);
		if (!retry)
			retry = fat_move_apply(sb, st, &rec, false);
		if (!retry) {
			fat_move_update_inodes(sb, ctx, source, destination);
			retry = fat_move_log(sb, NULL);
		}
		if (retry)
			WRITE_ONCE(sbi->relocate_failed, true);
		return err;
	}
	return 0;
}

int fat_relocate_tail(struct super_block *sb, u32 limit, struct fat_move_ctx *ctx)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_move_state *st;
	u32 c, next, destination = FAT_START_ENT, tail = 0, available = 0;
	int err;

	err = fat_move_prepare(sb, ctx);
	if (err)
		return err;
	st = ctx->state;
	for (c = FAT_START_ENT; c < sbi->max_cluster; c++) {
		next = st->fat[c];
		if (c < limit && !next)
			available++;
		if (c >= limit && next) {
			if (next == BAD_FAT32)
				return -EBUSY;
			tail++;
		}
	}
	if (tail > available)
		return -ENOSPC;
	if (!tail)
		return 0;
	err = fat_move_invalidate_hints(sb);
	if (err)
		return err;
	for (c = limit; c < sbi->max_cluster; c++) {
		if (!st->fat[c])
			continue;
		if (fatal_signal_pending(current))
			return -ERESTARTSYS;
		while (destination < limit && st->fat[destination])
			destination++;
		if (destination >= limit)
			return -ENOSPC;
		err = fat_move_one(sb, ctx, c, destination);
		if (err)
			return err;
		cond_resched();
	}
	return 0;
}

int fat_relocate_file(struct inode *inode, const struct fat_move_clusters *move,
		      struct fat_move_ctx *ctx)
{
	struct super_block *sb = inode->i_sb;
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_move_state *st;
	struct fat_boot_sector *boot;
	struct buffer_head *bh;
	u64 clusters;
	u32 i, source, next, first, dest = move->dest_cluster;
	int err;

	/* A failed shrink can leave the mounted limit different from the BPB. */
	if (sbi->shrink_pending)
		return -EBUSY;
	if (!fat_valid_entry(sbi, dest) || move->count > sbi->max_cluster - dest)
		return -EINVAL;
	clusters = DIV_ROUND_UP_ULL(i_size_read(inode), sbi->cluster_size);
	if (move->file_cluster >= clusters || move->count > clusters - move->file_cluster)
		return -EINVAL;
	bh = sb_bread(sb, 0);
	if (!bh)
		return -EIO;
	boot = (void *)bh->b_data;
	err = le16_to_cpu(boot->fat32.flags) & 0x80 ? -EOPNOTSUPP : 0;
	brelse(bh);
	if (err)
		return err;
	err = fat_move_prepare(sb, ctx);
	if (err)
		return err;
	st = ctx->state;
	for (i = 0; i < move->count; i++)
		if (st->fat[dest + i])
			return -ENOSPC;

	next = MSDOS_I(inode)->i_start;
	for (i = 0; i < move->file_cluster; i++) {
		if (!fat_move_data(sbi, next))
			return -EUCLEAN;
		next = st->fat[next];
	}
	first = next;
	for (i = 0; i < move->count; i++) {
		if (!fat_move_data(sbi, next) || !st->fat[next])
			return -EUCLEAN;
		next = st->fat[next];
	}

	source = first;
	/* Each completed move replaces one allocated cluster with another. */
	for (i = 0; i < move->count; i++) {
		if (fatal_signal_pending(current))
			return -ERESTARTSYS;
		next = st->fat[source];
		err = fat_move_one(sb, ctx, source, dest + i);
		if (err)
			return err;
		source = next;
	}
	return 0;
}

int fat_recover_move(struct super_block *sb)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_move_state *st;
	struct fat_move_record rec;
	struct fat_boot_fsinfo *info;
	struct buffer_head *bh;
	u32 source, destination, next, pred, root;
	int err;

	if (!is_fat32(sbi))
		return 0;
	bh = sb_bread(sb, sbi->fsinfo_sector);
	if (!bh)
		return -EIO;
	info = (void *)bh->b_data;
	memcpy(&rec, info->reserved1, sizeof(rec));
	err = IS_FSINFO(info) ? 0 : -EUCLEAN;
	brelse(bh);
	if (memcmp(rec.magic, "FATMOV01", sizeof(rec.magic)))
		return 0;
	if (err)
		return err;
	if (sb_rdonly(sb) || bdev_read_only(sb->s_bdev))
		return -EROFS;
	source = le32_to_cpu(rec.source);
	destination = le32_to_cpu(rec.destination);
	next = le32_to_cpu(rec.next);
	pred = le32_to_cpu(rec.predecessor);
	root = le32_to_cpu(rec.root);
	if (rec.crc != cpu_to_le32(crc32_le(~0U, (void *)&rec, offsetof(typeof(rec), crc))) ||
	    le32_to_cpu(rec.max_cluster) != sbi->max_cluster ||
	    le32_to_cpu(rec.data_start) != sbi->data_start ||
	    le32_to_cpu(rec.sec_per_clus) != sbi->sec_per_clus ||
	    !fat_move_data(sbi, source) || !fat_move_data(sbi, destination) ||
	    !fat_move_data(sbi, root) ||
	    source == destination || (pred && !fat_move_data(sbi, pred)) ||
	    pred == source || pred == destination || next == source || next == destination ||
	    (!fat_move_data(sbi, next) && next < 0x0ffffff8) ||
	    (root != sbi->root_cluster &&
	     (root != source || sbi->root_cluster != destination)))
		return -EUCLEAN;
	st = fat_move_load(sb, false);
	if (IS_ERR(st))
		return PTR_ERR(st);
	if ((st->fat[source] && st->fat[source] != next) ||
	    (st->fat[destination] && st->fat[destination] != next)) {
		fat_move_free_state(st);
		return -EUCLEAN;
	}
	err = fat_move_queue(st, fat_move_resolve(sbi->root_cluster, &rec));
	if (!err)
		err = fat_move_invalidate_hints(sb);
	if (!err)
		err = fat_move_apply(sb, st, &rec, true);
	if (!err)
		err = fat_move_log(sb, NULL);
	if (!err) {
		sbi->free_clusters = -1;
		sbi->free_clus_valid = 0;
		sbi->shrink_pending = false;
	}
	fat_move_free_state(st);
	return err;
}
