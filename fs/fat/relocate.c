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
#include <linux/bio.h>
#include <linux/bitmap.h>
#include <linux/blkdev.h>
#include <linux/build_bug.h>
#include <linux/crc32.h>
#include <linux/gcd.h>
#include <linux/math64.h>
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
	primary = sb_bread(sb, sbi->volume_start);
	if (!primary)
		return -EIO;
	b = (void *)primary->b_data;
	backup_sector = le16_to_cpu(b->fat32.backup_boot);
	if (backup_sector && backup_sector != 0xffff) {
		if (backup_sector >= sbi->fat_start - sbi->volume_start) {
			err = -EUCLEAN;
			goto out;
		}
		backup = sb_bread(sb, sbi->volume_start + backup_sector);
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

/* File data written through a file inode can leave a stale device alias. */
static int fat_move_refresh_data(struct buffer_head *bh)
{
	lock_buffer(bh);
	if (buffer_dirty(bh)) {
		unlock_buffer(bh);
		return -EBUSY;
	}
	clear_buffer_uptodate(bh);
	unlock_buffer(bh);
	return bh_read(bh, REQ_SYNC);
}

static int fat_copy_cluster(struct super_block *sb, sector_t source, sector_t destination)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct buffer_head *src, *dst;
	u32 n;
	int err;

	for (n = 0; n < sbi->sec_per_clus; n++) {
		src = sb_bread(sb, source + n);
		dst = sb_getblk(sb, destination + n);
		if (!src || !dst) {
			brelse(src);
			brelse(dst);
			return -EIO;
		}
		err = fat_move_refresh_data(src);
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

static int fat_move_copy(struct super_block *sb, u32 source, u32 destination)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);

	return fat_copy_cluster(sb, fat_clus_to_blknr(sbi, source),
				fat_clus_to_blknr(sbi, destination));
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

	sbi->resize_pending = true;
	err = fat_clusters_flush(sb);
	if (!err)
		err = sync_blockdev(sb->s_bdev);
	return err ?: blkdev_issue_flush(sb->s_bdev);
}

/*
 * A direct boot-sector cutover has no locator to signal that the
 * selector may need a flush on the next writable mount. Leave this
 * marker in the last eight bytes of FSInfo reserved1, outside the
 * cluster redo record.
 */
#define FAT_ORIGIN_MAGIC "FATBAS01"
#define FAT_ORIGIN_LEN (sizeof(FAT_ORIGIN_MAGIC) - 1)
#define FAT_ORIGIN_OFFSET (sizeof_field(struct fat_boot_fsinfo, reserved1) - FAT_ORIGIN_LEN)

bool fat_has_origin_marker(const struct fat_boot_fsinfo *info)
{
	const u8 *reserved = (const u8 *)info->reserved1;

	return !memcmp(reserved + FAT_ORIGIN_OFFSET, FAT_ORIGIN_MAGIC, FAT_ORIGIN_LEN);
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
	if (sbi->fsinfo_sector <= sbi->volume_start || sbi->fsinfo_sector >= sbi->fat_start)
		return -EUCLEAN;
	bh = sb_bread(sb, sbi->fsinfo_sector);
	if (!bh)
		return -EIO;
	info = (void *)bh->b_data;
	if (!IS_FSINFO(info))
		err = -EUCLEAN;
	else
		err = memchr_inv(info->reserved1, 0, fat_has_origin_marker(info) ?
				 FAT_ORIGIN_OFFSET : sizeof(info->reserved1)) ? -EOPNOTSUPP : 0;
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
	rec.data_start = cpu_to_le32(sbi->data_start - sbi->volume_start);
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
	if (sbi->resize_pending)
		return -EBUSY;
	if (!fat_valid_entry(sbi, dest) || move->count > sbi->max_cluster - dest)
		return -EINVAL;
	clusters = DIV_ROUND_UP_ULL(i_size_read(inode), sbi->cluster_size);
	if (move->file_cluster >= clusters || move->count > clusters - move->file_cluster)
		return -EINVAL;
	bh = sb_bread(sb, sbi->volume_start);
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

/*
 * The replacement layout is durable before publishing this locator at
 * device sector zero. The locator fits in one atomic 512-byte sector.
 * The replacement boot sector is an ordinary FAT32 boot sector.
 */
struct fat_front_locator {
	u8 magic[8];
	__le32 start;
	__le32 sector_size;
	__le32 vol_id;
	__le32 crc;
};

static_assert(sizeof(struct fat_front_locator) == 24);

int fat_front_read_locator(struct super_block *sb, const void *data, u64 *start,
			   u32 *sector_size, u32 *vol_id,
			   enum fat_partition_locator *partition_front)
{
	const struct fat_front_locator *loc = data;
	u64 bytes = bdev_nr_bytes(sb->s_bdev);

	*start = 0;
	*partition_front = FAT_LOCATOR_VOLUME;
	if (!memcmp(loc->magic, "FATGPT01", sizeof(loc->magic)))
		*partition_front = FAT_LOCATOR_SHRINK;
	else if (!memcmp(loc->magic, "FATGPG01", sizeof(loc->magic)))
		*partition_front = FAT_LOCATOR_GROW;
	else if (memcmp(loc->magic, "FATFRN01", sizeof(loc->magic)))
		return 0;
	if (loc->crc != cpu_to_le32(crc32_le(~0U, data, offsetof(typeof(*loc), crc))))
		return -EUCLEAN;
	*sector_size = le32_to_cpu(loc->sector_size);
	*vol_id = le32_to_cpu(loc->vol_id);
	if (*sector_size < sb->s_blocksize || *sector_size > 4096 ||
	    !is_power_of_2(*sector_size))
		return -EUCLEAN;
	*start = (u64)le32_to_cpu(loc->start) * *sector_size;
	if (!*start || *start > bytes || bytes - *start < *sector_size)
		return -EUCLEAN;
	return 0;
}

struct fat_relayout {
	u32 start;
	u32 data_start;
	s64 shift;
	u32 limit;
	u32 arena;
	u32 sectors;
	u32 hidden;
	u32 backup;
	u32 free_clusters;
	u32 max_cluster;
	u32 fat_length;
	u32 reserved_image;
	u32 scratch_first;
	u32 scratch_end;
	/* First sectors of selected clusters, with the map before the image. */
	u32 *scratch_blocks;
	u32 scratch_maps;
	u32 scratch_count;
	bool anchored;
	enum fat_partition_locator locator;
	__le32 *fat;
};

static int fat_check_move_geometry(struct super_block *sb, const void *block,
				   u32 *sectors, u32 *backup)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	const struct fat_boot_sector *boot = block;
	u32 data_start = sbi->data_start - sbi->volume_start;
	u32 total = le32_to_cpu(boot->total_sect);

	if (get_unaligned_le16((const u8 *)block + 510) != 0xaa55 ||
	    get_unaligned_le16(boot->sector_size) != sb->s_blocksize ||
	    get_unaligned_le16(boot->sectors) || boot->fat_length ||
	    get_unaligned_le16(boot->dir_entries) ||
	    get_unaligned_le16(boot->fat32.version) ||
	    (le16_to_cpu(boot->fat32.flags) & 0x80) ||
	    boot->sec_per_clus != sbi->sec_per_clus ||
	    le16_to_cpu(boot->reserved) != sbi->fat_start - sbi->volume_start ||
	    boot->fats != sbi->fats ||
	    le32_to_cpu(boot->fat32.length) != sbi->fat_length ||
	    le32_to_cpu(boot->fat32.root_cluster) != sbi->root_cluster ||
	    le16_to_cpu(boot->fat32.info_sector) != sbi->fsinfo_sector - sbi->volume_start ||
	    total <= data_start ||
	    (total - data_start) / sbi->sec_per_clus != sbi->max_cluster - FAT_START_ENT ||
	    (((u64)sbi->volume_start + total) << sb->s_blocksize_bits) > bdev_nr_bytes(sb->s_bdev))
		return -EUCLEAN;
	*backup = le16_to_cpu(boot->fat32.backup_boot);
	if (*backup == 0xffff)
		*backup = 0;
	if (*backup >= sbi->fat_start - sbi->volume_start ||
	    *backup == sbi->fsinfo_sector - sbi->volume_start)
		return -EUCLEAN;
	*sectors = total;
	return 0;
}

/*
 * The new reserved region and FATs occupy the same number of sectors
 * as the original ones. Requiring disjoint metadata permits staging
 * without changing the original geometry. limit is the first old
 * cluster that lies in the new data region.
 */
static int fat_front_geometry(struct super_block *sb, struct fat_relayout *layout,
			      struct buffer_head *boot_bh, const u32 *hidden)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_boot_sector *boot = (void *)boot_bh->b_data;
	u32 total;
	u32 start = layout->start;
	int err;

	err = fat_check_move_geometry(sb, boot_bh->b_data, &total, &layout->backup);
	if (err)
		return err;

	if (start < sbi->data_start || start >= total ||
	    !IS_ALIGNED(start, sbi->sec_per_clus))
		return -EINVAL;
	layout->shift = start / sbi->sec_per_clus;
	if (layout->shift >= sbi->max_cluster - FAT_START_ENT)
		return -EINVAL;
	layout->limit = FAT_START_ENT + layout->shift;
	if (sbi->max_cluster - layout->limit <= MAX_FAT16)
		return -EINVAL;
	layout->arena = FAT_START_ENT + (start - sbi->data_start) / sbi->sec_per_clus;
	layout->sectors = total - start;
	layout->max_cluster = sbi->max_cluster - layout->shift;
	layout->data_start = sbi->data_start + start;
	layout->fat_length = sbi->fat_length;
	if (hidden)
		layout->hidden = *hidden;
	else if (check_add_overflow(le32_to_cpu(boot->hidden), start, &layout->hidden))
		return -EOVERFLOW;
	return 0;
}

static void fat_relayout_mark_dirs(struct msdos_sb_info *sbi, struct fat_move_state *st)
{
	struct fat_move_dir *dir;
	u32 c;

	bitmap_zero(st->seen, sbi->max_cluster);
	list_for_each_entry(dir, &st->dirs, list)
		for (c = dir->head; fat_move_data(sbi, c); c = st->fat[c])
			__set_bit(c, st->seen);
}

static int fat_front_evacuate(struct super_block *sb, struct fat_move_ctx *ctx,
			      const struct fat_relayout *layout)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_move_state *st = ctx->state;
	u32 dest = layout->limit, free = 0, need = 0, c;
	int err;

	fat_relayout_mark_dirs(sbi, st);
	for (c = FAT_START_ENT; c < sbi->max_cluster; c++) {
		if (st->fat[c] == BAD_FAT32) {
			if (c >= layout->arena && c < layout->limit)
				return -EBUSY;
		} else if (st->fat[c]) {
			if (c < layout->limit || test_bit(c, st->seen))
				need++;
			/* A directory staged out of the arena also needs a shadow. */
			if (c >= layout->arena && c < layout->limit && test_bit(c, st->seen))
				need++;
		} else if (c >= layout->limit) {
			free++;
		}
	}
	if (need > free)
		return -ENOSPC;

	for (c = layout->arena; c < layout->limit; c++) {
		if (!st->fat[c])
			continue;
		if (fatal_signal_pending(current))
			return -ERESTARTSYS;
		while (dest < sbi->max_cluster && st->fat[dest])
			dest++;
		if (dest >= sbi->max_cluster)
			return -ENOSPC;
		err = fat_move_one(sb, ctx, c, dest);
		if (err)
			return err;
		cond_resched();
	}
	return 0;
}

static sector_t fat_relayout_sector(const struct msdos_sb_info *sbi,
				    const struct fat_relayout *layout, u32 c)
{
	return layout->data_start + (sector_t)(c - FAT_START_ENT) * sbi->sec_per_clus;
}

static bool fat_relayout_free(const struct msdos_sb_info *sbi,
			      const struct fat_move_state *st,
			      const struct fat_relayout *layout, u32 dest)
{
	s64 old = dest + layout->shift;

	/* The old reserved area and FATs must survive until cutover. */
	if (old < FAT_START_ENT)
		return fat_relayout_sector(sbi, layout, dest) + sbi->sec_per_clus <=
		       sbi->volume_start;
	return old >= sbi->max_cluster || !st->fat[old];
}

static int fat_relayout_index(struct super_block *sb, struct fat_move_state *st,
			      struct fat_relayout *layout)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	u32 c, next, dest = FAT_START_ENT, scratch = 0;
	struct buffer_head *bh;

	fat_relayout_mark_dirs(sbi, st);
	/* Reuse the predecessor index to map old clusters to new numbers. */
	memset(st->prev, 0, sbi->max_cluster * sizeof(*st->prev));
	layout->free_clusters = layout->max_cluster - FAT_START_ENT;
	for (c = FAT_START_ENT; c < sbi->max_cluster; c++) {
		if (!st->fat[c])
			continue;
		if (c >= layout->limit && c - layout->shift < layout->max_cluster &&
		    !test_bit(c, st->seen)) {
			st->prev[c] = c - layout->shift;
		} else if (st->fat[c] != BAD_FAT32) {
			while (dest < layout->max_cluster) {
				if (dest == layout->scratch_first) {
					dest = layout->scratch_end;
					continue;
				}
				if (scratch < layout->scratch_count &&
				    fat_relayout_sector(sbi, layout, dest) ==
				    layout->scratch_blocks[scratch]) {
					scratch++;
					dest++;
					continue;
				}
				if (fat_relayout_free(sbi, st, layout, dest))
					break;
				dest++;
			}
			if (dest >= layout->max_cluster)
				return -ENOSPC;
			st->prev[c] = dest++;
		}
	}
	bh = sb_bread(sb, sbi->fat_start);
	if (!bh)
		return -EIO;
	memcpy(layout->fat, bh->b_data, FAT_START_ENT * sizeof(__le32));
	brelse(bh);
	for (c = FAT_START_ENT; c < sbi->max_cluster; c++) {
		if (!st->prev[c])
			continue;
		next = st->fat[c];
		if (fat_move_data(sbi, next))
			next = st->prev[next];
		layout->fat[st->prev[c]] = cpu_to_le32(next);
		layout->free_clusters--;
	}
	return 0;
}

static int fat_stage_write(struct super_block *sb, sector_t sector, const void *block)
{
	struct buffer_head *bh = sb_getblk(sb, sector);
	int err;

	if (!bh)
		return -ENOMEM;
	lock_buffer(bh);
	memcpy(bh->b_data, block, sb->s_blocksize);
	set_buffer_uptodate(bh);
	unlock_buffer(bh);
	err = fat_move_flush_bh(bh);
	brelse(bh);
	return err;
}

static int fat_stage_read(struct super_block *sb, sector_t sector, void *block, bool fresh)
{
	struct buffer_head *bh = fresh ? sb_getblk(sb, sector) : sb_bread(sb, sector);
	int err = 0;

	if (!bh)
		return -EIO;
	if (fresh)
		err = fat_move_refresh_data(bh);
	if (!err)
		memcpy(block, bh->b_data, sb->s_blocksize);
	brelse(bh);
	return err;
}

static int fat_relayout_directories(struct super_block *sb, struct fat_move_state *st,
				    const struct fat_relayout *layout, void *block)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_move_dir *dir;
	struct msdos_dir_entry *de;
	u32 c, n, i, head;
	bool end;
	int err;

	list_for_each_entry(dir, &st->dirs, list) {
		end = false;
		for (c = dir->head; fat_move_data(sbi, c); c = st->fat[c]) {
			for (n = 0; n < sbi->sec_per_clus; n++) {
				if (fatal_signal_pending(current))
					return -ERESTARTSYS;
				err = fat_stage_read(sb, fat_clus_to_blknr(sbi, c) + n,
						     block, false);
				if (err)
					return err;
				de = block;
				for (i = 0; i < sbi->dir_per_block && !end; i++, de++) {
					if (!de->name[0]) {
						end = true;
						break;
					}
					if (de->name[0] == DELETED_FLAG || de->attr & ATTR_VOLUME)
						continue;
					head = fat_get_start(sbi, de);
					if (!head)
						continue;
					if (!fat_move_data(sbi, head) || !st->prev[head] ||
					    st->fat[head] == BAD_FAT32)
						return -EUCLEAN;
					fat_set_start(de, st->prev[head]);
				}
				err = fat_stage_write(sb, fat_relayout_sector(sbi, layout,
									      st->prev[c]) + n,
						      block);
				if (err)
					return err;
			}
		}
	}
	return 0;
}

static int fat_front_stage(struct super_block *sb, struct fat_move_state *st,
			   const struct fat_relayout *layout, void *block,
			   struct buffer_head *boot_bh)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_boot_sector *boot = block;
	struct fat_boot_fsinfo *info = block;
	u32 c, n, count = sb->s_blocksize / sizeof(__le32);
	u32 max = layout->max_cluster;
	unsigned int copy;
	int err;

	for (c = FAT_START_ENT; c < layout->limit; c++) {
		if (!st->prev[c] || test_bit(c, st->seen))
			continue;
		if (fatal_signal_pending(current))
			return -ERESTARTSYS;
		err = fat_copy_cluster(sb, fat_clus_to_blknr(sbi, c),
				       fat_relayout_sector(sbi, layout, st->prev[c]));
		if (err)
			return err;
	}
	err = fat_relayout_directories(sb, st, layout, block);
	if (err)
		return err;
	for (n = 0; n < sbi->fat_start; n++) {
		if (!n || n == layout->backup) {
			memcpy(block, boot_bh->b_data, sb->s_blocksize);
			boot->total_sect = cpu_to_le32(layout->sectors);
			boot->hidden = cpu_to_le32(layout->hidden);
			boot->fat32.root_cluster = cpu_to_le32(st->prev[sbi->root_cluster]);
			if (n)
				boot->fat32.state &= ~FAT_STATE_DIRTY;
		} else {
			err = fat_stage_read(sb, n, block, false);
			if (err)
				return err;
			if (n == sbi->fsinfo_sector ||
			    (layout->backup && n == layout->backup + sbi->fsinfo_sector &&
			     IS_FSINFO(info))) {
				info->free_clusters = cpu_to_le32(layout->free_clusters);
				info->next_cluster = cpu_to_le32(FAT_START_ENT);
			}
		}
		err = fat_stage_write(sb, layout->start + n, block);
		if (err)
			return err;
	}
	for (n = 0; n < sbi->fat_length; n++) {
		u64 first = (u64)n * count;

		if (fatal_signal_pending(current))
			return -ERESTARTSYS;
		memset(block, 0, sb->s_blocksize);
		if (first < max)
			memcpy(block, &layout->fat[first],
			       min_t(u64, count, max - first) * sizeof(__le32));
		for (copy = 0; copy < sbi->fats; copy++) {
			err = fat_stage_write(sb, layout->start + sbi->fat_start +
					      (sector_t)copy * sbi->fat_length + n, block);
			if (err)
				return err;
		}
	}
	return blkdev_issue_flush(sb->s_bdev);
}

static int fat_relayout_check_inodes(struct super_block *sb, struct fat_move_ctx *ctx)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_move_state *st = ctx->state;
	struct msdos_inode_info *mi;
	sector_t block;
	unsigned int i;
	u32 c;

	for (i = 0; i < ctx->nr_inodes; i++) {
		mi = MSDOS_I(ctx->inodes[i]);
		if (mi->i_start &&
		    (!fat_move_data(sbi, mi->i_start) || !st->prev[mi->i_start]))
			return -EUCLEAN;
		if (mi->i_logstart &&
		    (!fat_move_data(sbi, mi->i_logstart) || !st->prev[mi->i_logstart]))
			return -EUCLEAN;
		if (!mi->i_pos || ctx->inodes[i]->i_ino == MSDOS_ROOT_INO)
			continue;
		block = mi->i_pos >> sbi->dir_per_block_bits;
		if (block < sbi->data_start ||
		    block >= fat_clus_to_blknr(sbi, sbi->max_cluster))
			return -EUCLEAN;
		c = FAT_START_ENT + (block - sbi->data_start) / sbi->sec_per_clus;
		if (!test_bit(c, st->seen) || !st->prev[c])
			return -EUCLEAN;
	}
	return 0;
}

static void fat_relayout_activate(struct super_block *sb, struct fat_move_ctx *ctx,
				  const struct fat_relayout *layout)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_move_state *st = ctx->state;
	struct msdos_inode_info *mi;
	struct inode *inode;
	sector_t block;
	unsigned int i;
	loff_t pos;
	u32 c, old_start = sbi->volume_start;

	for (i = 0; i < ctx->nr_inodes; i++) {
		inode = ctx->inodes[i];
		mi = MSDOS_I(inode);
		pos = mi->i_pos;
		if (mi->i_start)
			mi->i_start = st->prev[mi->i_start];
		if (mi->i_logstart)
			mi->i_logstart = st->prev[mi->i_logstart];
		if (pos && inode->i_ino != MSDOS_ROOT_INO) {
			block = pos >> sbi->dir_per_block_bits;
			c = FAT_START_ENT + (block - sbi->data_start) / sbi->sec_per_clus;
			pos += ((loff_t)fat_relayout_sector(sbi, layout, st->prev[c]) -
				(loff_t)fat_clus_to_blknr(sbi, c)) * sbi->dir_per_block;
			fat_detach(inode);
			fat_attach(inode, pos);
		}
		fat_cache_inval_inode(inode);
		mmb_invalidate(&mi->i_metadata_bhs);
	}
	sbi->volume_start = layout->start;
	sbi->fat_start = layout->start + (sbi->fat_start - old_start);
	sbi->fsinfo_sector = layout->start + (sbi->fsinfo_sector - old_start);
	sbi->fat_length = layout->fat_length;
	sbi->data_start = layout->data_start;
	sbi->dir_start = sbi->data_start;
	sbi->root_cluster = st->prev[sbi->root_cluster];
	WRITE_ONCE(sbi->max_cluster, layout->max_cluster);
	sbi->prev_free = FAT_START_ENT;
	sbi->free_clusters = layout->free_clusters;
	sbi->free_clus_valid = 1;
}

static void fat_make_locator(struct super_block *sb, u32 start, u32 id,
			     enum fat_partition_locator kind, void *block)
{
	struct fat_front_locator *loc = block;
	const char *magic = "FATFRN01";

	if (kind == FAT_LOCATOR_SHRINK)
		magic = "FATGPT01";
	else if (kind == FAT_LOCATOR_GROW)
		magic = "FATGPG01";
	memset(block, 0, 512);
	memcpy(loc->magic, magic, sizeof(loc->magic));
	loc->start = cpu_to_le32(start);
	loc->sector_size = cpu_to_le32(sb->s_blocksize);
	loc->vol_id = cpu_to_le32(id);
	loc->crc = cpu_to_le32(crc32_le(~0U, block, offsetof(typeof(*loc), crc)));
}

static int fat_publish_start(struct super_block *sb, struct buffer_head *anchor, void *block)
{
	int err;

	err = fat_stage_write(sb, 0, block);
	if (!err)
		err = blkdev_issue_flush(sb->s_bdev);
	if (err) {
		/* A later mount must read the result from the device itself. */
		lock_buffer(anchor);
		clear_buffer_uptodate(anchor);
		unlock_buffer(anchor);
		WRITE_ONCE(MSDOS_SB(sb)->relocate_failed, true);
		fat_msg(sb, KERN_ERR, "volume move cutover uncertain; remount to recover");
	}
	return err;
}

static int fat_relocate_front_at(struct super_block *sb, u32 start, const u32 *hidden,
				 struct fat_move_ctx *ctx)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_relayout layout = { .start = start };
	struct buffer_head *boot;
	void *block = NULL;
	int err;

	if (sbi->volume_start)
		return sbi->volume_start == start ? 0 : -EOPNOTSUPP;
	if (sbi->resize_pending)
		return -EBUSY;
	boot = sb_bread(sb, 0);
	if (!boot)
		return -EIO;
	err = fat_front_geometry(sb, &layout, boot, hidden);
	if (err)
		goto out;
	err = fat_move_prepare(sb, ctx);
	if (err)
		goto out;
	layout.fat = kvcalloc(layout.max_cluster, sizeof(__le32), GFP_NOFS);
	block = kmalloc(sb->s_blocksize, GFP_NOFS);
	if (!layout.fat || !block) {
		err = -ENOMEM;
		goto out;
	}
	err = fat_front_evacuate(sb, ctx, &layout);
	if (!err)
		err = fat_relayout_index(sb, ctx->state, &layout);
	if (!err)
		err = fat_relayout_check_inodes(sb, ctx);
	if (!err)
		err = fat_front_stage(sb, ctx->state, &layout, block, boot);
	if (err)
		goto out;

	/* Until this write is durable, either layout can be the next mount. */
	memcpy(block, boot->b_data, sb->s_blocksize);
	fat_make_locator(sb, start, sbi->vol_id,
			 hidden ? FAT_LOCATOR_SHRINK : FAT_LOCATOR_VOLUME, block);
	err = fat_publish_start(sb, boot, block);
	if (!err) {
		fat_relayout_activate(sb, ctx, &layout);
		sbi->partition_front = hidden ? FAT_LOCATOR_SHRINK : FAT_LOCATOR_VOLUME;
	}
out:
	kfree(block);
	kvfree(layout.fat);
	brelse(boot);
	return err;
}

int fat_relocate_front(struct super_block *sb, u32 start, struct fat_move_ctx *ctx)
{
	return fat_relocate_front_at(sb, start, NULL, ctx);
}

#define FAT_GROW_MAGIC "FATGRW01"
#define FAT_FRONT_GROW_MAGIC "FATFGW01"
#define FAT_RESIZE_MAGIC "FATRSZ01"
#define FAT_PARTITION_RESIZE_MAGIC "FATRSG01"
#define FAT_RESIZE_MAP_MAGIC "FATRSZ02"
#define FAT_PARTITION_RESIZE_MAP_MAGIC "FATRSG02"
#define FAT_RESIZE_MAP_BLOCK "FRM2"

static bool fat_resize_has_map(const u8 *magic)
{
	return !memcmp(magic, FAT_RESIZE_MAP_MAGIC, 8) ||
	       !memcmp(magic, FAT_PARTITION_RESIZE_MAP_MAGIC, 8);
}

static bool fat_resize_at_anchor(const u8 *magic)
{
	return !memcmp(magic, FAT_RESIZE_MAGIC, 8) ||
	       !memcmp(magic, FAT_PARTITION_RESIZE_MAGIC, 8) || fat_resize_has_map(magic);
}

static enum fat_partition_locator fat_resize_locator(const u8 *magic)
{
	return !memcmp(magic, FAT_PARTITION_RESIZE_MAGIC, 8) ||
	       !memcmp(magic, FAT_PARTITION_RESIZE_MAP_MAGIC, 8) ?
		FAT_LOCATOR_SHRINK : FAT_LOCATOR_VOLUME;
}

/*
 * Sector-atomic selector at the volume boot sector or device sector zero.
 * Scratch holds the replacement boot sector or reserved region followed by
 * one FAT image. All data and directory blocks referenced by that image are
 * durable before the selector is written.
 */
struct fat_grow_record {
	u8 magic[8];
	__le32 sector_size;
	__le32 start;
	__le32 sectors;
	__le32 scratch;
	__le32 free_clusters;
	__le32 boot_crc;
	__le32 fat_crc;
	__le32 crc;
	/* Covered by crc for the mapped formats. */
	__le32 map_crc;
};

static_assert(offsetof(struct fat_grow_record, map_crc) == 40);
static_assert(sizeof(struct fat_grow_record) == 44);

struct fat_resize_map {
	u8 magic[4];
	__le32 next;
	__le32 blocks[];
};

struct fat_resize_scratch {
	u32 first;
	const u32 *blocks;
	u32 spc;
};

static u32 fat_resize_map_slots(struct super_block *sb)
{
	return (sb->s_blocksize - sizeof(struct fat_resize_map)) / sizeof(__le32);
}

static u32 fat_resize_scratch_block(const struct fat_resize_scratch *scratch, u32 n)
{
	if (scratch->blocks)
		return scratch->blocks[n / scratch->spc] + n % scratch->spc;
	return scratch->first + n;
}

static __le32 fat_grow_record_crc(const struct fat_grow_record *rec)
{
	u32 crc = crc32_le(~0U, rec, offsetof(typeof(*rec), crc));

	if (fat_resize_has_map(rec->magic))
		crc = crc32_le(crc, &rec->map_crc, sizeof(rec->map_crc));
	return cpu_to_le32(crc);
}

static int fat_grow_geometry(struct super_block *sb, struct fat_relayout *layout,
			     u32 start, u32 sectors)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	u32 entries = sb->s_blocksize / sizeof(__le32);
	u32 reserved = sbi->fat_start - sbi->volume_start;
	u32 spc = sbi->sec_per_clus;
	u32 align = spc / gcd(spc, sbi->fats);
	u64 length, data;

	if ((u64)start + sectors > U32_MAX || sectors <= reserved ||
	    start % spc != sbi->volume_start % spc)
		return -EINVAL;
	/* floor((sectors - reserved - fats * length) / spc) + 2 <= entries * length */
	length = DIV_ROUND_UP_ULL((u64)sectors - reserved + spc + 1,
				  entries * spc + sbi->fats);
	length = sbi->fat_length + round_up(max_t(u64, length, sbi->fat_length) -
					   sbi->fat_length, align);
	data = reserved + length * sbi->fats;
	if (data >= sectors)
		return -ENOSPC;

	layout->start = start;
	layout->sectors = sectors;
	layout->fat_length = length;
	layout->reserved_image = layout->anchored || start != sbi->volume_start ? reserved : 1;
	layout->max_cluster = div_u64(sectors - data, spc) + FAT_START_ENT;
	layout->data_start = start + data;
	layout->shift = div_s64((s64)layout->data_start - sbi->data_start, spc);
	layout->limit = FAT_START_ENT + max_t(s64, layout->shift, 0);
	if ((!layout->anchored && layout->max_cluster < sbi->max_cluster) ||
	    layout->max_cluster - FAT_START_ENT <= MAX_FAT16 || layout->max_cluster > BAD_FAT32 ||
	    layout->max_cluster - FAT_START_ENT < DIV_ROUND_UP(length + layout->reserved_image,
							      spc))
		return -ENOSPC;
	return 0;
}

static int fat_resize_find_fragments(struct super_block *sb, struct fat_move_state *st,
				     struct fat_relayout *layout, u32 data_clusters, u32 free)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	u32 maps = DIV_ROUND_UP(data_clusters, fat_resize_map_slots(sb));
	u32 need = data_clusters + maps;
	u32 c, *blocks;

	if (need > free)
		return -ENOSPC;
	blocks = kvmalloc_array(need, sizeof(*blocks), GFP_NOFS);
	if (!blocks)
		return -ENOMEM;
	for (c = layout->max_cluster; c > FAT_START_ENT;) {
		c--;
		if (fat_relayout_free(sbi, st, layout, c)) {
			blocks[--need] = fat_relayout_sector(sbi, layout, c);
			if (!need) {
				layout->scratch_blocks = blocks;
				layout->scratch_maps = maps;
				layout->scratch_count = data_clusters + maps;
				return 0;
			}
		}
		cond_resched();
	}
	kvfree(blocks);
	return -ENOSPC;
}

static int fat_grow_find_scratch(struct super_block *sb, struct fat_move_state *st,
				 struct fat_relayout *layout)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	u32 need = DIV_ROUND_UP(layout->fat_length + layout->reserved_image, sbi->sec_per_clus);
	u32 c, run = 0, free = 0;

	for (c = FAT_START_ENT; c < min_t(u32, layout->limit, sbi->max_cluster); c++)
		if (st->fat[c] == BAD_FAT32 &&
		    fat_clus_to_blknr(sbi, c) + sbi->sec_per_clus > layout->start)
			return -EBUSY;

	for (c = layout->max_cluster; c > FAT_START_ENT;) {
		c--;
		if (!fat_relayout_free(sbi, st, layout, c)) {
			run = 0;
		} else {
			free++;
			if (++run == need) {
				layout->scratch_first = c;
				layout->scratch_end = c + run;
				return 0;
			}
		}
		cond_resched();
	}
	return layout->anchored ? fat_resize_find_fragments(sb, st, layout, need, free) : -ENOSPC;
}

static int fat_resize_stage_map(struct super_block *sb, const struct fat_relayout *layout,
				struct fat_grow_record *rec, void *block)
{
	struct fat_resize_map *map = block;
	u32 slots = fat_resize_map_slots(sb);
	u32 i, j, pos = layout->scratch_maps, crc = ~0U;
	int err;

	for (i = 0; i < layout->scratch_maps; i++) {
		memset(block, 0, sb->s_blocksize);
		memcpy(map->magic, FAT_RESIZE_MAP_BLOCK, sizeof(map->magic));
		if (i + 1 < layout->scratch_maps)
			map->next = cpu_to_le32(layout->scratch_blocks[i + 1]);
		for (j = 0; j < slots && pos < layout->scratch_count; j++, pos++)
			map->blocks[j] = cpu_to_le32(layout->scratch_blocks[pos]);
		crc = crc32_le(crc, block, sb->s_blocksize);
		err = fat_stage_write(sb, layout->scratch_blocks[i], block);
		if (err)
			return err;
		cond_resched();
	}
	rec->map_crc = cpu_to_le32(crc);
	return 0;
}

static void fat_grow_update_fsinfo(struct fat_boot_fsinfo *info, __le32 free_clusters)
{
	info->free_clusters = free_clusters;
	info->next_cluster = cpu_to_le32(FAT_START_ENT);
	memcpy((u8 *)info->reserved1 + FAT_ORIGIN_OFFSET, FAT_ORIGIN_MAGIC, FAT_ORIGIN_LEN);
}

static int fat_grow_stage(struct super_block *sb, struct fat_move_state *st,
			  const struct fat_relayout *layout, struct buffer_head *old_boot,
			  struct fat_grow_record *rec, void *block)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_boot_sector *boot = block;
	struct fat_boot_fsinfo *info = block;
	struct fat_resize_scratch scratch = { .spc = sbi->sec_per_clus };
	u32 fsinfo = sbi->fsinfo_sector - sbi->volume_start;
	u32 entries = sb->s_blocksize / sizeof(__le32);
	u32 cluster, n, crc = ~0U;
	int err;

	if (layout->scratch_blocks) {
		scratch.first = layout->scratch_blocks[0];
		scratch.blocks = layout->scratch_blocks + layout->scratch_maps;
	} else {
		scratch.first = fat_relayout_sector(sbi, layout, layout->scratch_first);
	}

	for (cluster = FAT_START_ENT; cluster < sbi->max_cluster; cluster++) {
		if (!st->prev[cluster] || test_bit(cluster, st->seen))
			continue;
		if (fat_clus_to_blknr(sbi, cluster) ==
		    fat_relayout_sector(sbi, layout, st->prev[cluster]))
			continue;
		if (fatal_signal_pending(current))
			return -ERESTARTSYS;
		err = fat_copy_cluster(sb, fat_clus_to_blknr(sbi, cluster),
				       fat_relayout_sector(sbi, layout, st->prev[cluster]));
		if (err)
			return err;
	}
	err = fat_relayout_directories(sb, st, layout, block);
	if (err)
		return err;

	for (n = 0; n < layout->reserved_image; n++) {
		if (!n || n == layout->backup) {
			memcpy(block, old_boot->b_data, sb->s_blocksize);
			boot->total_sect = cpu_to_le32(layout->sectors);
			boot->hidden = cpu_to_le32(layout->hidden);
			boot->fat32.length = cpu_to_le32(layout->fat_length);
			boot->fat32.root_cluster = cpu_to_le32(st->prev[sbi->root_cluster]);
			if (n)
				boot->fat32.state &= ~FAT_STATE_DIRTY;
		} else {
			err = fat_stage_read(sb, sbi->volume_start + n, block, false);
			if (err)
				return err;
			if (n == fsinfo ||
			    (layout->backup && n == layout->backup + fsinfo && IS_FSINFO(info)))
				fat_grow_update_fsinfo(info, cpu_to_le32(layout->free_clusters));
		}
		crc = crc32_le(crc, block, sb->s_blocksize);
		err = fat_stage_write(sb, fat_resize_scratch_block(&scratch, n), block);
		if (err)
			return err;
	}
	rec->boot_crc = cpu_to_le32(crc);
	crc = ~0U;
	for (n = 0; n < layout->fat_length; n++) {
		u64 first = (u64)n * entries;
		u32 sector = fat_resize_scratch_block(&scratch, layout->reserved_image + n);

		if (fatal_signal_pending(current))
			return -ERESTARTSYS;
		memset(block, 0, sb->s_blocksize);
		if (first < layout->max_cluster)
			memcpy(block, &layout->fat[first],
			       min_t(u64, entries, layout->max_cluster - first) * sizeof(__le32));
		crc = crc32_le(crc, block, sb->s_blocksize);
		err = fat_stage_write(sb, sector, block);
		if (err)
			return err;
		cond_resched();
	}
	if (scratch.blocks) {
		err = fat_resize_stage_map(sb, layout, rec, block);
		if (err)
			return err;
		memcpy(rec->magic, layout->locator == FAT_LOCATOR_SHRINK ?
		       FAT_PARTITION_RESIZE_MAP_MAGIC : FAT_RESIZE_MAP_MAGIC, sizeof(rec->magic));
	} else if (layout->anchored) {
		memcpy(rec->magic, layout->locator == FAT_LOCATOR_SHRINK ?
		       FAT_PARTITION_RESIZE_MAGIC : FAT_RESIZE_MAGIC, sizeof(rec->magic));
	} else {
		memcpy(rec->magic, layout->start == sbi->volume_start ?
		       FAT_GROW_MAGIC : FAT_FRONT_GROW_MAGIC, sizeof(rec->magic));
	}
	rec->sector_size = cpu_to_le32(sb->s_blocksize);
	rec->start = cpu_to_le32(layout->start);
	rec->sectors = cpu_to_le32(layout->sectors);
	rec->scratch = cpu_to_le32(scratch.first);
	rec->free_clusters = cpu_to_le32(layout->free_clusters);
	rec->fat_crc = cpu_to_le32(crc);
	rec->crc = fat_grow_record_crc(rec);
	return blkdev_issue_flush(sb->s_bdev);
}

static int fat_grow_fsinfo(struct super_block *sb, u32 sector, __le32 free_clusters,
			   void *block, bool optional)
{
	struct fat_boot_fsinfo *info = block;
	int err;

	err = fat_stage_read(sb, sector, block, false);
	if (err)
		return err;
	if (!IS_FSINFO(info))
		return optional ? 0 : -EUCLEAN;
	fat_grow_update_fsinfo(info, free_clusters);
	return fat_stage_write(sb, sector, block);
}

static int fat_grow_publish(struct super_block *sb, u32 start, void *block)
{
	struct buffer_head *anchor = sb_getblk(sb, start);
	int err;

	if (!anchor)
		return -ENOMEM;
	err = fat_stage_write(sb, start, block);
	if (!err)
		err = blkdev_issue_flush(sb->s_bdev);
	if (err) {
		lock_buffer(anchor);
		clear_buffer_uptodate(anchor);
		unlock_buffer(anchor);
	}
	brelse(anchor);
	return err;
}

static bool fat_resize_data_block(u32 sector, u32 start, u32 end, u32 spc)
{
	return sector >= start && sector < end && IS_ALIGNED(sector - start, spc);
}

static int fat_resize_read_map(struct super_block *sb, const struct fat_grow_record *rec,
			       struct fat_resize_scratch *scratch, u32 boot_sector,
			       u32 data_start, u32 clusters, u32 image_sectors, void *block)
{
	struct fat_resize_map *map = block;
	u32 slots = fat_resize_map_slots(sb);
	u32 spc = scratch->spc;
	u32 count = DIV_ROUND_UP(image_sectors, spc);
	u32 end = data_start + clusters * spc;
	u32 sector = scratch->first, previous = boot_sector - 1;
	u32 i = 0, j, crc = ~0U;
	u32 *blocks;
	int err;

	if (count + DIV_ROUND_UP(count, slots) > clusters)
		return -EUCLEAN;
	blocks = kvmalloc_array(count, sizeof(*blocks), GFP_NOFS);
	if (!blocks)
		return -ENOMEM;

	/* The map chain is ordered and precedes all of the image clusters. */
	while (i < count) {
		if (!fat_resize_data_block(sector, data_start, boot_sector, spc))
			goto corrupt;
		err = fat_stage_read(sb, sector, block, false);
		if (err)
			goto out;
		if (memcmp(map->magic, FAT_RESIZE_MAP_BLOCK, sizeof(map->magic)))
			goto corrupt;
		crc = crc32_le(crc, block, sb->s_blocksize);
		for (j = 0; j < slots && i < count; j++, i++) {
			u32 entry = le32_to_cpu(map->blocks[j]);

			if (entry <= previous ||
			    !fat_resize_data_block(entry, data_start, end, spc))
				goto corrupt;
			blocks[i] = entry;
			previous = entry;
		}
		if (i < count && le32_to_cpu(map->next) <= sector)
			goto corrupt;
		sector = le32_to_cpu(map->next);
		cond_resched();
	}
	if (sector || blocks[0] != boot_sector || rec->map_crc != cpu_to_le32(crc))
		goto corrupt;
	scratch->blocks = blocks;
	return 0;

corrupt:
	err = -EUCLEAN;
out:
	kvfree(blocks);
	return err;
}

/* Install the staged layout while the durable selector remains in place. */
static int fat_grow_finish(struct super_block *sb, const struct fat_grow_record *rec,
			   void *boot_block, void *block, const u32 *volume_id)
{
	struct fat_boot_sector *boot = boot_block;
	u32 start = le32_to_cpu(rec->start), sectors = le32_to_cpu(rec->sectors);
	struct fat_resize_scratch scratch = { .first = le32_to_cpu(rec->scratch) };
	bool mapped = fat_resize_has_map(rec->magic);
	bool reserved_staged = memcmp(rec->magic, FAT_GROW_MAGIC, sizeof(rec->magic));
	u32 length, reserved, reserved_image, backup, info, clusters, n, copy, crc;
	u32 boot_sector = scratch.first;
	u64 data;
	int err;

	if (mapped) {
		struct fat_resize_map *map = block;

		err = fat_stage_read(sb, scratch.first, block, false);
		if (err)
			return err;
		boot_sector = le32_to_cpu(map->blocks[0]);
		if (memcmp(map->magic, FAT_RESIZE_MAP_BLOCK, sizeof(map->magic)) ||
		    boot_sector <= scratch.first || boot_sector >= start + sectors)
			return -EUCLEAN;
	}
	err = fat_stage_read(sb, boot_sector, boot_block, false);
	if (err)
		return err;
	length = le32_to_cpu(boot->fat32.length);
	reserved = le16_to_cpu(boot->reserved);
	reserved_image = reserved_staged ? reserved : 1;
	info = le16_to_cpu(boot->fat32.info_sector);
	backup = le16_to_cpu(boot->fat32.backup_boot);
	if (backup == 0xffff)
		backup = 0;
	data = reserved + (u64)boot->fats * length;
	if (get_unaligned_le16((u8 *)boot_block + 510) != 0xaa55 ||
	    get_unaligned_le16(boot->sector_size) != sb->s_blocksize ||
	    !is_power_of_2(boot->sec_per_clus) || boot->sec_per_clus > 128 ||
	    !boot->fats || !length || data >= sectors ||
	    get_unaligned_le16(boot->sectors) || boot->fat_length ||
	    get_unaligned_le16(boot->dir_entries) ||
	    get_unaligned_le16(boot->fat32.version) ||
	    (le16_to_cpu(boot->fat32.flags) & 0x80) ||
	    le32_to_cpu(boot->total_sect) != sectors ||
	    !info || info >= reserved || backup >= reserved || backup == info ||
	    scratch.first < start + data ||
	    (!mapped && (u64)scratch.first + reserved_image + length > (u64)start + sectors) ||
	    (volume_id && *volume_id != get_unaligned_le32(boot->fat32.vol_id)))
		return -EUCLEAN;
	clusters = div_u64(sectors - data, boot->sec_per_clus);
	if (clusters <= MAX_FAT16 || clusters + FAT_START_ENT > BAD_FAT32 ||
	    clusters + FAT_START_ENT > (u64)length * sb->s_blocksize / sizeof(__le32) ||
	    le32_to_cpu(rec->free_clusters) > clusters ||
	    le32_to_cpu(boot->fat32.root_cluster) < FAT_START_ENT ||
	    le32_to_cpu(boot->fat32.root_cluster) >= clusters + FAT_START_ENT)
		return -EUCLEAN;

	if (mapped) {
		scratch.spc = boot->sec_per_clus;
		err = fat_resize_read_map(sb, rec, &scratch, boot_sector, start + data,
					  clusters, reserved_image + length, block);
		if (err)
			return err;
	}
	crc = crc32_le(~0U, boot_block, sb->s_blocksize);
	for (n = 1; n < reserved_image; n++) {
		err = fat_stage_read(sb, fat_resize_scratch_block(&scratch, n), block, false);
		if (err)
			goto out;
		crc = crc32_le(crc, block, sb->s_blocksize);
	}
	if (rec->boot_crc != cpu_to_le32(crc)) {
		err = -EUCLEAN;
		goto out;
	}

	crc = ~0U;
	for (n = 0; n < length; n++) {
		err = fat_stage_read(sb, fat_resize_scratch_block(&scratch, reserved_image + n),
				     block, false);
		if (err)
			goto out;
		crc = crc32_le(crc, block, sb->s_blocksize);
		cond_resched();
	}
	if (rec->fat_crc != cpu_to_le32(crc)) {
		err = -EUCLEAN;
		goto out;
	}

	/* A remount may have read a selector whose last flush failed. */
	err = blkdev_issue_flush(sb->s_bdev);
	if (err)
		goto out;
	for (n = 0; n < length; n++) {
		err = fat_stage_read(sb, fat_resize_scratch_block(&scratch, reserved_image + n),
				     block, false);
		if (err)
			goto out;
		for (copy = 0; copy < boot->fats; copy++) {
			err = fat_stage_write(sb, start + reserved + copy * length + n, block);
			if (err)
				goto out;
		}
		cond_resched();
	}

	if (reserved_staged) {
		for (n = 1; n < reserved; n++) {
			err = fat_stage_read(sb, fat_resize_scratch_block(&scratch, n), block,
					     false);
			if (!err)
				err = fat_stage_write(sb, start + n, block);
			if (err)
				goto out;
		}
	} else {
		err = fat_grow_fsinfo(sb, start + info, rec->free_clusters, block, false);
		if (!err && backup && backup + info < reserved)
			err = fat_grow_fsinfo(sb, start + backup + info, rec->free_clusters,
					      block, true);
		if (!err && backup) {
			memcpy(block, boot_block, sb->s_blocksize);
			((struct fat_boot_sector *)block)->fat32.state &= ~FAT_STATE_DIRTY;
			err = fat_stage_write(sb, start + backup, block);
		}
	}
	if (!err)
		err = blkdev_issue_flush(sb->s_bdev);
	if (!err)
		err = fat_grow_publish(sb, start, boot_block);
	if (!err && start && fat_resize_at_anchor(rec->magic)) {
		err = fat_stage_read(sb, 0, block, false);
		if (!err) {
			fat_make_locator(sb, start, get_unaligned_le32(boot->fat32.vol_id),
					 fat_resize_locator(rec->magic), block);
			err = fat_grow_publish(sb, 0, block);
		}
	}
out:
	kvfree(scratch.blocks);
	return err;
}

int fat_recover_grow(struct super_block *sb, struct buffer_head **bh, u64 *volume_bytes,
		     u32 *locator_size, u32 *locator_id, enum fat_partition_locator *locator)
{
	struct fat_grow_record rec;
	struct fat_boot_sector *boot;
	void *block;
	u32 size, start, sectors, scratch;
	bool anchored;
	int err;

	anchored = fat_resize_at_anchor((*bh)->b_data);
	if (memcmp((*bh)->b_data, FAT_GROW_MAGIC, sizeof(rec.magic)) &&
	    memcmp((*bh)->b_data, FAT_FRONT_GROW_MAGIC, sizeof(rec.magic)) && !anchored)
		return 0;
	memcpy(&rec, (*bh)->b_data, sizeof(rec));
	if (rec.crc != fat_grow_record_crc(&rec))
		return -EUCLEAN;
	if (sb_rdonly(sb))
		return -EROFS;

	size = le32_to_cpu(rec.sector_size);
	start = le32_to_cpu(rec.start);
	sectors = le32_to_cpu(rec.sectors);
	scratch = le32_to_cpu(rec.scratch);
	if (size < sb->s_blocksize || size > 4096 || !is_power_of_2(size) ||
	    (*volume_bytes && size != *locator_size) ||
	    (anchored ? *volume_bytes != 0 : (u64)start * size != *volume_bytes) ||
	    (u64)start + sectors > U32_MAX ||
	    ((u64)start + sectors) * size > bdev_nr_bytes(sb->s_bdev) ||
	    scratch <= start || scratch >= start + sectors)
		return -EUCLEAN;
	brelse(*bh);
	*bh = NULL;
	if (!sb_set_blocksize(sb, size))
		return -EINVAL;
	block = kmalloc(2 * size, GFP_KERNEL);
	if (!block)
		return -ENOMEM;
	boot = block + size;
	err = fat_grow_finish(sb, &rec, boot, block, *volume_bytes ? locator_id : NULL);
	if (!err && anchored) {
		*volume_bytes = (u64)start * size;
		*locator_size = size;
		*locator_id = get_unaligned_le32(boot->fat32.vol_id);
		*locator = fat_resize_locator(rec.magic);
	}
	kfree(block);
	if (err)
		return err;
	*bh = sb_bread(sb, start);
	return *bh ? 0 : -EIO;
}

static int fat_grow_relayout(struct super_block *sb, struct fat_relayout *layout,
			     struct buffer_head *old_boot, struct fat_move_ctx *ctx)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_grow_record rec = {};
	bool retarget = !layout->anchored && layout->start &&
			layout->start != sbi->volume_start;
	void *block;
	int err;

	err = fat_move_prepare(sb, ctx);
	if (err)
		return err;
	err = fat_grow_find_scratch(sb, ctx->state, layout);
	if (err)
		return err;
	layout->fat = kvcalloc(layout->max_cluster, sizeof(__le32), GFP_NOFS);
	block = kmalloc(2 * sb->s_blocksize, GFP_NOFS);
	if (!layout->fat || !block) {
		err = -ENOMEM;
		goto out;
	}
	err = fat_relayout_index(sb, ctx->state, layout);
	if (!err)
		err = fat_relayout_check_inodes(sb, ctx);
	if (!err)
		err = fat_grow_stage(sb, ctx->state, layout, old_boot, &rec, block);
	if (err)
		goto out;

	memcpy(block, old_boot->b_data, sb->s_blocksize);
	memset(block, 0, 512);
	memcpy(block, &rec, sizeof(rec));
	err = fat_grow_publish(sb, layout->anchored ? 0 : layout->start, block);
	if (retarget) {
		/* The old locator is still active until the new record is durable. */
		if (!err)
			err = fat_stage_read(sb, 0, block, false);
		if (err)
			goto out;
		fat_make_locator(sb, layout->start, sbi->vol_id, FAT_LOCATOR_VOLUME, block);
		err = fat_grow_publish(sb, 0, block);
	}
	if (!err)
		err = fat_grow_finish(sb, &rec, block + sb->s_blocksize, block, NULL);
	if (err) {
		WRITE_ONCE(sbi->relocate_failed, true);
		fat_msg(sb, KERN_ERR, "resize cutover interrupted; remount to recover");
	} else {
		mmb_invalidate(&MSDOS_I(sbi->fat_inode)->i_metadata_bhs);
		fat_relayout_activate(sb, ctx, layout);
		sbi->volume_at_origin = !layout->start;
		sbi->partition_front = layout->locator;
	}
out:
	kfree(block);
	kvfree(layout->fat);
	kvfree(layout->scratch_blocks);
	return err;
}

int fat_relayout_grow(struct super_block *sb, u32 sectors, struct buffer_head *old_boot,
		      struct fat_move_ctx *ctx, bool prepare)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_boot_sector *boot = (void *)old_boot->b_data;
	struct fat_relayout layout = { .hidden = le32_to_cpu(boot->hidden) };
	int err;

	if (!sbi->options.isvfat || sbi->options.nfs || sbi->partition_front)
		return -EOPNOTSUPP;
	err = fat_grow_geometry(sb, &layout, sbi->volume_start, sectors);
	return err || prepare ? err : fat_grow_relayout(sb, &layout, old_boot, ctx);
}

static int fat_grow_front_at(struct super_block *sb, u32 start, const u32 *hidden,
			     struct fat_move_ctx *ctx)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_relayout layout = {};
	struct fat_boot_sector *boot;
	struct buffer_head *bh;
	u32 delta, old_size, new_size;
	int err;

	if (!sbi->options.isvfat || sbi->options.nfs)
		return -EOPNOTSUPP;
	if (sbi->resize_pending)
		return -EBUSY;
	if (start >= sbi->volume_start)
		return -EINVAL;
	delta = sbi->volume_start - start;
	if (!IS_ALIGNED(delta, sbi->sec_per_clus))
		return -EINVAL;
	bh = sb_bread(sb, sbi->volume_start);
	if (!bh)
		return -EIO;
	boot = (void *)bh->b_data;
	err = fat_check_move_geometry(sb, boot, &old_size, &layout.backup);
	if (err)
		goto out;
	if (check_add_overflow(old_size, delta, &new_size)) {
		err = -EOVERFLOW;
		goto out;
	}
	if (hidden) {
		layout.hidden = *hidden;
	} else if (check_sub_overflow(le32_to_cpu(boot->hidden), delta, &layout.hidden)) {
		err = -EOVERFLOW;
		goto out;
	}
	err = fat_grow_geometry(sb, &layout, start, new_size);
	if (!err)
		err = fat_grow_relayout(sb, &layout, bh, ctx);
out:
	brelse(bh);
	return err;
}

int fat_relocate_front_grow(struct super_block *sb, u32 start, struct fat_move_ctx *ctx)
{
	if (MSDOS_SB(sb)->partition_front)
		return -EBUSY;
	return fat_grow_front_at(sb, start, NULL, ctx);
}

static int fat_relayout_both(struct super_block *sb, struct buffer_head *bh,
			     u32 start, u32 size, u32 hidden, bool partition,
			     struct fat_move_ctx *ctx)
{
	struct fat_relayout layout = {
		.anchored = true,
		.hidden = hidden,
		.locator = partition && start ? FAT_LOCATOR_SHRINK : FAT_LOCATOR_VOLUME,
	};
	u32 old_size;
	int err;

	if (((u64)start + size) * sb->s_blocksize > bdev_nr_bytes(sb->s_bdev))
		return -EINVAL;
	err = fat_check_move_geometry(sb, bh->b_data, &old_size, &layout.backup);
	if (!err)
		err = fat_grow_geometry(sb, &layout, start, size);
	return err ?: fat_grow_relayout(sb, &layout, bh, ctx);
}

int fat_relocate_both(struct super_block *sb, u32 start, u32 size, struct fat_move_ctx *ctx)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_boot_sector *boot;
	struct buffer_head *bh;
	s64 hidden;
	int err;

	if (!sbi->options.isvfat || sbi->options.nfs)
		return -EOPNOTSUPP;
	if (sbi->resize_pending || sbi->partition_front)
		return -EBUSY;
	bh = sb_bread(sb, sbi->volume_start);
	if (!bh)
		return -EIO;
	boot = (void *)bh->b_data;
	hidden = (s64)le32_to_cpu(boot->hidden) + start - sbi->volume_start;
	if (hidden < 0 || hidden > U32_MAX)
		err = -EOVERFLOW;
	else
		err = fat_relayout_both(sb, bh, start, size, hidden, false, ctx);
	brelse(bh);
	return err;
}

struct fat_volume_copy {
	struct block_device *whole;
	sector_t scratch;
	sector_t start;
	u32 backup;
	u32 hidden;
};

static int fat_volume_io(struct super_block *sb, struct block_device *whole,
			 sector_t sector, void *block, blk_opf_t opf)
{
	struct bio_vec bvec;
	struct bio bio;
	int err;

	/* Use the staging page directly, independent of the GPT buffer cache. */
	bio_init(&bio, whole, &bvec, 1, opf);
	bio.bi_iter.bi_sector = sector << (sb->s_blocksize_bits - SECTOR_SHIFT);
	__bio_add_page(&bio, virt_to_page(block), sb->s_blocksize, 0);
	err = submit_bio_wait(&bio);
	bio_uninit(&bio);
	return err;
}

static int fat_volume_read(struct super_block *sb, const struct fat_volume_copy *copy,
			   sector_t sector, void *block, bool fresh)
{
	if (copy->scratch)
		return fat_volume_io(sb, copy->whole, copy->scratch + sector, block, REQ_OP_READ);
	return fat_stage_read(sb, MSDOS_SB(sb)->volume_start + sector, block, fresh);
}

static int fat_volume_write(struct super_block *sb, const struct fat_volume_copy *copy,
			    sector_t sector, void *block)
{
	sector += copy->start;
	if (copy->whole)
		return fat_volume_io(sb, copy->whole, sector, block, REQ_OP_WRITE | REQ_SYNC);
	return fat_stage_write(sb, sector, block);
}

static int fat_stage_volume(struct super_block *sb, struct fat_move_state *st,
			    const struct fat_volume_copy *copy, void *block)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_boot_sector *boot = block;
	struct fat_boot_fsinfo *info = block;
	bool local = !copy->whole;
	u32 old = sbi->volume_start;
	u32 fsinfo = sbi->fsinfo_sector - old;
	u32 data = sbi->data_start - old;
	u32 c, n;
	sector_t sector;
	int err;

	/* An in-device move publishes its locator at sector zero separately. */
	for (n = local && !copy->start ? 1 : 0; n < data; n++) {
		bool is_boot = !n || n == copy->backup;

		if (fatal_signal_pending(current))
			return -ERESTARTSYS;
		err = fat_volume_read(sb, copy, is_boot ? 0 : n, block, false);
		if (err)
			return err;
		if (is_boot) {
			boot->hidden = cpu_to_le32(copy->hidden);
			if (n)
				boot->fat32.state &= ~FAT_STATE_DIRTY;
		} else if (local && n == fsinfo) {
			u8 *marker = (u8 *)info->reserved1 + FAT_ORIGIN_OFFSET;

			if (!copy->start)
				memcpy(marker, FAT_ORIGIN_MAGIC, FAT_ORIGIN_LEN);
			else if (fat_has_origin_marker(info))
				memset(marker, 0, FAT_ORIGIN_LEN);
		}
		err = fat_volume_write(sb, copy, n, block);
		if (err)
			return err;
		cond_resched();
	}

	/* FAT entries and directory references are relative to the volume. */
	for (c = FAT_START_ENT; c < sbi->max_cluster; c++) {
		if (fatal_signal_pending(current))
			return -ERESTARTSYS;
		if (st->fat[c] && st->fat[c] != BAD_FAT32) {
			sector = fat_clus_to_blknr(sbi, c) - old;
			for (n = 0; n < sbi->sec_per_clus; n++) {
				err = fat_volume_read(sb, copy, sector + n, block, true);
				if (err)
					return err;
				err = fat_volume_write(sb, copy, sector + n, block);
				if (err)
					return err;
			}
		}
		cond_resched();
	}
	return 0;
}

static int fat_check_volume_positions(struct super_block *sb, struct fat_move_ctx *ctx)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct inode *inode;
	sector_t sector;
	unsigned int i;

	for (i = 0; i < ctx->nr_inodes; i++) {
		inode = ctx->inodes[i];
		if (!MSDOS_I(inode)->i_pos || inode->i_ino == MSDOS_ROOT_INO)
			continue;
		sector = MSDOS_I(inode)->i_pos >> sbi->dir_per_block_bits;
		if (sector < sbi->data_start ||
		    sector >= fat_clus_to_blknr(sbi, sbi->max_cluster))
			return -EUCLEAN;
	}
	return 0;
}

static void fat_activate_volume(struct super_block *sb, struct fat_move_ctx *ctx, u32 start)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	u32 old = sbi->volume_start;
	loff_t dir_delta = ((loff_t)start - old) * sbi->dir_per_block;
	struct inode *inode;
	loff_t pos;
	unsigned int i;

	for (i = 0; i < ctx->nr_inodes; i++) {
		inode = ctx->inodes[i];
		pos = MSDOS_I(inode)->i_pos;
		if (pos && inode->i_ino != MSDOS_ROOT_INO) {
			fat_detach(inode);
			fat_attach(inode, pos + dir_delta);
		}
		fat_cache_inval_inode(inode);
		mmb_invalidate(&MSDOS_I(inode)->i_metadata_bhs);
	}
	mmb_invalidate(&MSDOS_I(sbi->fat_inode)->i_metadata_bhs);
	sbi->fat_start = start + (sbi->fat_start - old);
	sbi->fsinfo_sector = start + (sbi->fsinfo_sector - old);
	sbi->dir_start = start + (sbi->dir_start - old);
	sbi->data_start = start + (sbi->data_start - old);
	sbi->volume_start = start;
}

int fat_relocate_volume(struct super_block *sb, u32 start, struct fat_move_ctx *ctx)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	u32 old = sbi->volume_start;
	struct fat_volume_copy copy = { .start = start };
	u32 sectors, hidden, end;
	struct buffer_head *boot, *anchor = NULL;
	struct fat_boot_sector *new_boot;
	void *block = NULL;
	int err;

	if (sbi->resize_pending || sbi->partition_front)
		return -EBUSY;
	if (start == old)
		return 0;
	boot = sb_bread(sb, old);
	if (!boot)
		return -EIO;
	err = fat_check_move_geometry(sb, boot->b_data, &sectors, &copy.backup);
	if (err)
		goto out;
	err = -EOVERFLOW;
	if (check_add_overflow(start, sectors, &end))
		goto out;
	err = -ENOSPC;
	if (((u64)end << sb->s_blocksize_bits) > bdev_nr_bytes(sb->s_bdev))
		goto out;
	err = -EINVAL;
	if (start < (u64)old + sectors && end > old)
		goto out;
	new_boot = (void *)boot->b_data;
	err = -EOVERFLOW;
	if (check_sub_overflow(le32_to_cpu(new_boot->hidden), old, &hidden) ||
	    check_add_overflow(hidden, start, &hidden))
		goto out;

	err = fat_move_prepare(sb, ctx);
	if (err)
		goto out;
	err = fat_check_volume_positions(sb, ctx);
	if (err)
		goto out;
	block = kmalloc(sb->s_blocksize, GFP_NOFS);
	if (!block) {
		err = -ENOMEM;
		goto out;
	}
	anchor = sb_bread(sb, 0);
	if (!anchor) {
		err = -EIO;
		goto out;
	}
	copy.hidden = hidden;
	err = fat_stage_volume(sb, ctx->state, &copy, block);
	if (err)
		goto out;

	/*
	 * When returning to zero, stage the tail of a large boot sector
	 * with the old first 512 bytes. Only those 512 bytes change at
	 * publication, so an interrupted write can select either layout.
	 */
	if (!start && sb->s_blocksize > 512) {
		memcpy(block, boot->b_data, sb->s_blocksize);
		memcpy(block, anchor->b_data, 512);
		err = fat_stage_write(sb, 0, block);
		if (err)
			goto out;
	}
	err = blkdev_issue_flush(sb->s_bdev);
	if (err)
		goto out;

	if (start) {
		memcpy(block, anchor->b_data, sb->s_blocksize);
		fat_make_locator(sb, start, sbi->vol_id, FAT_LOCATOR_VOLUME, block);
	} else {
		memcpy(block, boot->b_data, sb->s_blocksize);
		new_boot = block;
		new_boot->hidden = cpu_to_le32(hidden);
	}
	err = fat_publish_start(sb, anchor, block);
	if (!err) {
		fat_activate_volume(sb, ctx, start);
		sbi->volume_at_origin = !start;
	}
out:
	kfree(block);
	brelse(anchor);
	brelse(boot);
	return err;
}

int fat_validate_partition_move(struct super_block *sb, u64 start)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	u64 old_start = (u64)get_start_sect(sb->s_bdev) << SECTOR_SHIFT;

	if (!is_fat32(sbi) || !sbi->options.isvfat || sbi->options.nfs || sbi->volume_start)
		return -EOPNOTSUPP;
	if (!IS_ALIGNED(start | old_start, sb->s_blocksize) ||
	    start >> sb->s_blocksize_bits > U32_MAX)
		return -EINVAL;
	if (sbi->resize_pending)
		return -EBUSY;
	if (READ_ONCE(sbi->relocate_failed))
		return -EIO;
	return 0;
}

/* Drain buffers indexed by the old partition-relative sector numbers. */
static int fat_drop_partition_cache(struct super_block *sb, struct fat_move_ctx *ctx)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	unsigned int i;
	int err;

	for (i = 0; i < ctx->nr_inodes; i++) {
		fat_cache_inval_inode(ctx->inodes[i]);
		mmb_invalidate(&MSDOS_I(ctx->inodes[i])->i_metadata_bhs);
	}
	mmb_invalidate(&MSDOS_I(sbi->fat_inode)->i_metadata_bhs);
	mmb_invalidate(&MSDOS_I(sbi->fsinfo_inode)->i_metadata_bhs);
	err = sync_blockdev(sb->s_bdev);
	if (err)
		return err;
	invalidate_bdev(sb->s_bdev);
	return invalidate_inode_pages2(sb->s_bdev->bd_mapping);
}

int fat_stage_partition_move(struct super_block *sb, struct block_device *whole,
			     u64 start, void **cookie)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_volume_copy copy = {
		.whole = whole,
		.start = start >> sb->s_blocksize_bits,
		.hidden = start >> sb->s_blocksize_bits,
	};
	struct fat_move_ctx *ctx;
	struct buffer_head *boot;
	u32 sectors;
	struct page *page;
	int err;

	ctx = kzalloc_obj(*ctx, GFP_NOFS);
	if (!ctx)
		return -ENOMEM;
	*cookie = ctx;
	down_write(&sbi->relocate_lock);
	mutex_lock(&sbi->s_lock);
	mutex_lock(&sbi->fat_lock);

	page = alloc_page(GFP_NOFS);
	boot = sb_bread(sb, 0);
	if (!page || !boot) {
		err = page ? -EIO : -ENOMEM;
		goto out;
	}
	err = fat_check_move_geometry(sb, boot->b_data, &sectors, &copy.backup);
	if (!err)
		err = fat_move_prepare(sb, ctx);
	if (!err)
		err = fat_check_volume_positions(sb, ctx);
	if (!err)
		err = fat_stage_volume(sb, ctx->state, &copy, page_address(page));
	if (!err)
		err = blkdev_issue_flush(whole);
out:
	brelse(boot);
	if (page)
		__free_page(page);
	mutex_unlock(&sbi->fat_lock);
	mutex_unlock(&sbi->s_lock);
	if (err)
		return err;

	return fat_drop_partition_cache(sb, ctx);
}

int fat_copy_partition_move(struct super_block *sb, struct block_device *whole,
			    u64 scratch, u64 start, void *cookie)
{
	struct fat_move_ctx *ctx = cookie;
	struct fat_volume_copy copy = {
		.whole = whole,
		.scratch = scratch >> sb->s_blocksize_bits,
		.start = start >> sb->s_blocksize_bits,
		.hidden = start >> sb->s_blocksize_bits,
	};
	struct fat_boot_sector *boot;
	struct page *page;
	u32 sectors;
	int err;

	page = alloc_page(GFP_NOFS);
	if (!page)
		return -ENOMEM;

	boot = page_address(page);
	err = fat_volume_read(sb, &copy, 0, boot, false);
	if (err)
		goto out;
	err = fat_check_move_geometry(sb, boot, &sectors, &copy.backup);
	if (!err && le32_to_cpu(boot->hidden) != copy.scratch)
		err = -EUCLEAN;
	if (err)
		goto out;

	err = fat_stage_volume(sb, ctx->state, &copy, boot);
	if (!err)
		err = blkdev_issue_flush(whole);
out:
	__free_page(page);
	return err;
}

int fat_prepare_partition_move(struct super_block *sb, u64 start,
			       struct partition_move_fixup *fixups, void **cookie)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_move_ctx *ctx;
	struct buffer_head *boot;
	u32 sectors, backup;
	int err;

	ctx = kzalloc_obj(*ctx, GFP_NOFS);
	if (!ctx)
		return -ENOMEM;
	*cookie = ctx;
	down_write(&sbi->relocate_lock);
	boot = sb_bread(sb, 0);
	if (!boot)
		return -EIO;
	err = fat_check_move_geometry(sb, boot->b_data, &sectors, &backup);
	brelse(boot);
	if (err)
		return err;
	err = fat_move_pin(sb, ctx);
	if (err)
		return err;

	fixups[0].offset = offsetof(struct fat_boot_sector, hidden);
	fixups[0].value = cpu_to_le32(start >> sb->s_blocksize_bits);
	if (backup) {
		fixups[1].offset = ((u64)backup << sb->s_blocksize_bits) + fixups[0].offset;
		fixups[1].value = fixups[0].value;
	}
	return fat_drop_partition_cache(sb, ctx);
}

int fat_stage_partition_front(struct super_block *sb, u64 start, bool reuse_only,
			      void **cookie)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	u64 mounted = (u64)get_start_sect(sb->s_bdev) << SECTOR_SHIFT;
	struct fat_move_ctx *ctx;
	struct fat_boot_sector *boot;
	struct buffer_head *bh;
	u32 offset, hidden, sectors, backup;
	int err;

	if (!is_fat32(sbi) || !sbi->options.isvfat || sbi->options.nfs)
		return -EOPNOTSUPP;
	if (start < mounted || !IS_ALIGNED(start | mounted, sb->s_blocksize) ||
	    start >> sb->s_blocksize_bits > U32_MAX)
		return -EINVAL;
	if (READ_ONCE(sbi->relocate_failed))
		return -EIO;
	if (sbi->resize_pending)
		return -EBUSY;
	offset = (start - mounted) >> sb->s_blocksize_bits;
	hidden = start >> sb->s_blocksize_bits;
	if (sbi->volume_start &&
	    (sbi->partition_front != FAT_LOCATOR_SHRINK || sbi->volume_start != offset))
		return -EBUSY;
	if (reuse_only && sbi->volume_start != offset)
		return -EUCLEAN;

	ctx = kzalloc_obj(*ctx, GFP_NOFS);
	if (!ctx)
		return -ENOMEM;
	*cookie = ctx;
	down_write(&sbi->relocate_lock);
	mutex_lock(&sbi->s_lock);
	mutex_lock(&sbi->fat_lock);
	if (sbi->volume_start != offset) {
		err = fat_relocate_front_at(sb, offset, &hidden, ctx);
	} else {
		/* A previous attempt already activated this FAT layout. */
		bh = sb_bread(sb, offset);
		if (bh) {
			boot = (void *)bh->b_data;
			err = fat_check_move_geometry(sb, bh->b_data, &sectors, &backup);
			if (!err && le32_to_cpu(boot->hidden) != hidden)
				err = -EUCLEAN;
			brelse(bh);
		} else {
			err = -EIO;
		}
		if (!err && offset)
			err = fat_move_pin(sb, ctx);
	}
	mutex_unlock(&sbi->fat_lock);
	mutex_unlock(&sbi->s_lock);
	if (err || !offset)
		return err;

	return fat_drop_partition_cache(sb, ctx);
}

int fat_stage_partition_front_grow(struct super_block *sb, struct block_device *whole,
				   u64 start, u64 grow_by, void **cookie)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	u64 offset = grow_by >> sb->s_blocksize_bits;
	u64 target = start >> sb->s_blocksize_bits;
	struct fat_move_ctx *ctx;
	struct buffer_head *boot;
	struct page *page;
	u32 sectors, backup;
	int err;

	if (!is_fat32(sbi) || !sbi->options.isvfat || sbi->options.nfs)
		return -EOPNOTSUPP;
	if (!IS_ALIGNED(start | grow_by, sb->s_blocksize) || target > U32_MAX ||
	    !offset || offset > U32_MAX || !IS_ALIGNED(offset, sbi->sec_per_clus))
		return -EINVAL;
	if (READ_ONCE(sbi->relocate_failed))
		return -EIO;
	if (sbi->resize_pending || sbi->volume_start)
		return -EBUSY;

	ctx = kzalloc_obj(*ctx, GFP_NOFS);
	if (!ctx)
		return -ENOMEM;
	*cookie = ctx;
	down_write(&sbi->relocate_lock);
	mutex_lock(&sbi->s_lock);
	mutex_lock(&sbi->fat_lock);
	boot = sb_bread(sb, 0);
	if (!boot) {
		err = -EIO;
	} else {
		err = fat_check_move_geometry(sb, boot->b_data, &sectors, &backup);
		if (!err && sectors + offset > U32_MAX)
			err = -EOVERFLOW;
		brelse(boot);
	}
	if (!err)
		err = fat_move_pin(sb, ctx);
	if (!err)
		err = fat_check_volume_positions(sb, ctx);
	mutex_unlock(&sbi->fat_lock);
	mutex_unlock(&sbi->s_lock);
	if (err)
		return err;

	err = fat_drop_partition_cache(sb, ctx);
	if (err)
		return err;
	page = alloc_page(GFP_NOFS | __GFP_ZERO);
	if (!page)
		return -ENOMEM;
	fat_make_locator(sb, offset, sbi->vol_id, FAT_LOCATOR_GROW, page_address(page));
	err = fat_volume_io(sb, whole, target, page_address(page), REQ_OP_WRITE | REQ_SYNC);
	__free_page(page);
	if (!err)
		err = blkdev_issue_flush(whole);
	if (!err)
		ctx->partition_grow_offset = offset;
	return err;
}

int fat_complete_partition_front_grow(struct super_block *sb, u64 grow_by, void **cookie)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	u64 offset = grow_by >> sb->s_blocksize_bits;
	u64 start = (u64)get_start_sect(sb->s_bdev) << SECTOR_SHIFT;
	u32 hidden = start >> sb->s_blocksize_bits;
	struct fat_move_ctx *ctx;
	int err;

	if (!is_fat32(sbi) || !sbi->options.isvfat || sbi->options.nfs)
		return -EOPNOTSUPP;
	if (READ_ONCE(sbi->relocate_failed))
		return -EIO;
	if (sbi->resize_pending)
		return -EBUSY;
	if (!sbi->volume_start)
		return 0;
	if (sbi->partition_front != FAT_LOCATOR_GROW || sbi->volume_start != offset)
		return -ESTALE;
	if (!IS_ALIGNED(start | grow_by, sb->s_blocksize) ||
	    start >> sb->s_blocksize_bits > U32_MAX)
		return -EINVAL;

	ctx = kzalloc_obj(*ctx, GFP_NOFS);
	if (!ctx)
		return -ENOMEM;
	*cookie = ctx;
	down_write(&sbi->relocate_lock);
	mutex_lock(&sbi->s_lock);
	mutex_lock(&sbi->fat_lock);
	err = fat_grow_front_at(sb, 0, &hidden, ctx);
	mutex_unlock(&sbi->fat_lock);
	mutex_unlock(&sbi->s_lock);
	fat_move_unlock(ctx);
	up_write(&sbi->relocate_lock);
	return err;
}

int fat_resize_partition_both(struct super_block *sb, const struct fs_partition_change *req,
			      enum partition_resize_phase phase, void **cookie)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	u64 mounted = (u64)get_start_sect(sb->s_bdev) << SECTOR_SHIFT;
	u64 source = mounted + ((u64)sbi->volume_start << sb->s_blocksize_bits);
	u64 cover_start = min(req->old_start, req->new_start);
	u64 delta = max(req->old_start, req->new_start) - cover_start;
	u64 offset;
	u64 size = req->new_size >> sb->s_blocksize_bits;
	u64 hidden = req->new_start >> sb->s_blocksize_bits;
	struct fat_boot_sector *boot;
	struct buffer_head *bh;
	struct fat_move_ctx *ctx;
	u32 sectors, backup;
	int err;

	if (!is_fat32(sbi) || !sbi->options.isvfat || sbi->options.nfs)
		return -EOPNOTSUPP;
	if (READ_ONCE(sbi->relocate_failed))
		return -EIO;
	if (sbi->resize_pending)
		return -EBUSY;
	if (hidden > U32_MAX || (delta >> sb->s_blocksize_bits) > U32_MAX ||
	    !IS_ALIGNED(mounted | delta | req->new_start | req->new_size, sb->s_blocksize) ||
	    !IS_ALIGNED(delta >> sb->s_blocksize_bits, sbi->sec_per_clus))
		return -EINVAL;
	if (phase == PARTITION_RESIZE_CHECK) {
		struct fat_relayout layout = { .anchored = true };

		offset = (req->new_start - cover_start) >> sb->s_blocksize_bits;
		if (offset + size > U32_MAX)
			return -EINVAL;
		if (source != req->old_start || sbi->volume_start)
			return -ESTALE;
		return fat_grow_geometry(sb, &layout, 0, size);
	}
	if (req->new_start < mounted)
		return -ESTALE;
	offset = (req->new_start - mounted) >> sb->s_blocksize_bits;
	if (offset + size > U32_MAX)
		return -EINVAL;

	ctx = kzalloc_obj(*ctx, GFP_NOFS);
	if (!ctx)
		return -ENOMEM;
	*cookie = ctx;
	down_write(&sbi->relocate_lock);
	mutex_lock(&sbi->s_lock);
	mutex_lock(&sbi->fat_lock);
	bh = sb_bread(sb, sbi->volume_start);
	if (!bh) {
		err = -EIO;
		goto unlock;
	}
	boot = (void *)bh->b_data;
	err = fat_check_move_geometry(sb, bh->b_data, &sectors, &backup);
	if (err)
		goto out;
	if (source == req->new_start && sectors == size) {
		if (le32_to_cpu(boot->hidden) != hidden ||
		    sbi->partition_front != (offset ? FAT_LOCATOR_SHRINK : FAT_LOCATOR_VOLUME)) {
			err = -EUCLEAN;
		} else if (offset) {
			err = fat_move_pin(sb, ctx);
			if (!err)
				err = fat_check_volume_positions(sb, ctx);
		}
	} else if (phase == PARTITION_RESIZE_VERIFY || source != req->old_start ||
		   ((u64)sectors << sb->s_blocksize_bits) > req->old_size ||
		   sbi->partition_front != (sbi->volume_start ? FAT_LOCATOR_GROW :
					    FAT_LOCATOR_VOLUME)) {
		err = -ESTALE;
	} else {
		err = fat_relayout_both(sb, bh, offset, size, hidden, true, ctx);
	}
out:
	brelse(bh);
unlock:
	mutex_unlock(&sbi->fat_lock);
	mutex_unlock(&sbi->s_lock);
	if (err || !offset)
		return err;
	return fat_drop_partition_cache(sb, ctx);
}

void fat_finish_partition_move(struct super_block *sb, void *cookie, bool rebased, bool failed)
{
	struct fat_move_ctx *ctx = cookie;
	struct msdos_sb_info *sbi = MSDOS_SB(sb);

	if (!ctx)
		return;
	if (failed)
		WRITE_ONCE(sbi->relocate_failed, true);
	else if (rebased && ctx->partition_grow_offset) {
		fat_activate_volume(sb, ctx, ctx->partition_grow_offset);
		sbi->partition_front = FAT_LOCATOR_GROW;
	} else if (rebased && sbi->partition_front == FAT_LOCATOR_SHRINK) {
		fat_activate_volume(sb, ctx, 0);
		sbi->partition_front = FAT_LOCATOR_VOLUME;
	}
	fat_move_unlock(ctx);
	up_write(&sbi->relocate_lock);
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
	    le32_to_cpu(rec.data_start) != sbi->data_start - sbi->volume_start ||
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
		sbi->resize_pending = false;
	}
	fat_move_free_state(st);
	return err;
}
