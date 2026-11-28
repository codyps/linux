// SPDX-License-Identifier: GPL-2.0-only
/* Online FAT32 shrinking. */

#include <linux/blkdev.h>
#include <linux/capability.h>
#include <linux/fs/super.h>
#include <linux/mount.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/unaligned.h>
#include "fat.h"

/* Called with the filesystem frozen and fat_lock held. */
static int fat_shrink_check_fats(struct super_block *sb, u32 max_cluster,
				 unsigned int *free_clusters)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	unsigned int entries = sb->s_blocksize / sizeof(__le32);
	unsigned int fat, cluster, first, last, next;
	struct buffer_head *bh;
	sector_t sector;

	*free_clusters = 0;
	for (fat = 0; fat < sbi->fats; fat++) {
		for (first = 0; first < sbi->max_cluster; first += entries) {
			if (fatal_signal_pending(current))
				return -ERESTARTSYS;
			sector = sbi->fat_start + (sector_t)fat * sbi->fat_length;
			sector += first / entries;
			bh = sb_bread(sb, sector);
			if (!bh)
				return -EIO;
			last = min_t(unsigned long, first + entries,
				     sbi->max_cluster);
			for (cluster = max(first, FAT_START_ENT);
			     cluster < last; cluster++) {
				next = le32_to_cpu(((__le32 *)bh->b_data)
						  [cluster - first]) & 0x0fffffff;
				if (cluster >= max_cluster && next != FAT_ENT_FREE) {
					brelse(bh);
					return -EBUSY;
				}
				/* Also reject a retained chain pointing into the tail. */
				if (next >= max_cluster && next < BAD_FAT32) {
					brelse(bh);
					return -EUCLEAN;
				}
				if (!fat && cluster < max_cluster &&
				    next == FAT_ENT_FREE)
					(*free_clusters)++;
			}
			brelse(bh);
			cond_resched();
		}
	}
	return 0;
}

static int fat_shrink_write_boot(struct buffer_head *bh, u32 sectors)
{
	struct fat_boot_sector *b = (void *)bh->b_data;

	lock_buffer(bh);
	b->total_sect = cpu_to_le32(sectors);
	mark_buffer_dirty(bh);
	unlock_buffer(bh);
	return sync_dirty_buffer(bh);
}

static int fat_shrink_write_fsinfo(struct buffer_head *bh,
				   u32 free_clusters, u32 next_cluster)
{
	struct fat_boot_fsinfo *info = (void *)bh->b_data;

	lock_buffer(bh);
	info->free_clusters = cpu_to_le32(free_clusters);
	info->next_cluster = cpu_to_le32(next_cluster);
	mark_buffer_dirty(bh);
	unlock_buffer(bh);
	return sync_dirty_buffer(bh);
}

/* Persist unknown counts before geometry, and exact counts after geometry. */
static int fat_shrink_commit(struct super_block *sb, u32 sectors,
			     struct buffer_head *boot,
			     struct buffer_head *backup,
			     struct buffer_head *info,
			     struct buffer_head *backup_info)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	int err;

	/* Either the old or new geometry must be able to use the saved hints. */
	err = fat_shrink_write_fsinfo(info, U32_MAX, FAT_START_ENT);
	if (!err && backup_info)
		err = fat_shrink_write_fsinfo(backup_info, U32_MAX, FAT_START_ENT);
	if (!err)
		err = blkdev_issue_flush(sb->s_bdev);
	/* Keep a durable backup before attempting the primary boot sector. */
	if (!err && backup)
		err = fat_shrink_write_boot(backup, sectors);
	if (!err)
		err = blkdev_issue_flush(sb->s_bdev);
	if (!err)
		err = fat_shrink_write_boot(boot, sectors);
	if (!err)
		err = blkdev_issue_flush(sb->s_bdev);
	/* The new geometry is now durable, so exact counts are safe to publish. */
	if (!err)
		err = fat_shrink_write_fsinfo(info, sbi->free_clusters, sbi->prev_free);
	if (!err && backup_info)
		err = fat_shrink_write_fsinfo(backup_info, sbi->free_clusters, sbi->prev_free);
	if (!err)
		err = blkdev_issue_flush(sb->s_bdev);
	return err;
}

static int fat_shrink(struct super_block *sb, u32 sectors, bool relocate,
		      struct fat_move_ctx *ctx)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct buffer_head *boot, *backup = NULL;
	struct buffer_head *info = NULL, *backup_info = NULL;
	struct fat_boot_sector *b, *bb;
	u32 old_sectors, clusters, max_cluster, data_start;
	u32 start = sbi->volume_start;
	unsigned int free_clusters, backup_sector;
	int err = -EINVAL;

	data_start = sbi->data_start - start;
	boot = sb_bread(sb, start);
	if (!boot)
		return -EIO;
	b = (void *)boot->b_data;
	old_sectors = le32_to_cpu(b->total_sect);
	/* Preserve the mounted geometry and the interoperable FAT32 format. */
	if (get_unaligned_le16(boot->b_data + 510) != 0xaa55 ||
	    get_unaligned_le16(b->sectors) || b->fat_length ||
	    get_unaligned_le16(b->dir_entries) ||
	    get_unaligned_le16(b->fat32.version) ||
	    get_unaligned_le16(b->sector_size) != sb->s_blocksize ||
	    b->sec_per_clus != sbi->sec_per_clus ||
	    le16_to_cpu(b->reserved) != sbi->fat_start - start ||
	    b->fats != sbi->fats ||
	    le32_to_cpu(b->fat32.length) != sbi->fat_length ||
	    le32_to_cpu(b->fat32.root_cluster) != sbi->root_cluster ||
	    le16_to_cpu(b->fat32.info_sector) != sbi->fsinfo_sector - start ||
	    le16_to_cpu(b->fat32.flags) & 0x80 ||
	    sectors > old_sectors || sectors <= data_start ||
	    old_sectors <= data_start ||
	    (old_sectors - data_start) / sbi->sec_per_clus !=
				sbi->max_cluster - FAT_START_ENT)
		goto out;
	clusters = (sectors - data_start) / sbi->sec_per_clus;
	if (clusters <= MAX_FAT16)
		goto out;
	max_cluster = clusters + FAT_START_ENT;
	if (!relocate && sbi->root_cluster >= max_cluster) {
		err = -EBUSY;
		goto out;
	}
	if (sectors == old_sectors) {
		err = 0;
		goto out;
	}

	if (sbi->fsinfo_sector <= start || sbi->fsinfo_sector >= sbi->fat_start)
		goto out;
	info = sb_bread(sb, sbi->fsinfo_sector);
	if (!info) {
		err = -EIO;
		goto out;
	}
	if (!IS_FSINFO((struct fat_boot_fsinfo *)info->b_data))
		goto out;
	backup_sector = le16_to_cpu(b->fat32.backup_boot);
	if (backup_sector && backup_sector != 0xffff) {
		if (backup_sector >= sbi->fat_start - start ||
		    backup_sector == sbi->fsinfo_sector - start)
			goto out;
		backup = sb_bread(sb, start + backup_sector);
		if (!backup) {
			err = -EIO;
			goto out;
		}
		bb = (void *)backup->b_data;
		/* Ignore TotSec32 and mount-state differences in the backup. */
		if (get_unaligned_le16(backup->b_data + 510) != 0xaa55 ||
		    memcmp(b->sector_size, bb->sector_size,
			   offsetof(struct fat_boot_sector, total_sect) -
			   offsetof(struct fat_boot_sector, sector_size)) ||
		    memcmp(&b->fat32, &bb->fat32,
			   offsetof(struct fat_boot_sector, fat32.drive_number) -
			   offsetof(struct fat_boot_sector, fat32)))
			goto out;
		if (backup_sector + sbi->fsinfo_sector < sbi->fat_start) {
			backup_info = sb_bread(sb, backup_sector + sbi->fsinfo_sector);
			if (!backup_info) {
				err = -EIO;
				goto out;
			}
			/* A backup FSInfo sector is optional. */
			if (!IS_FSINFO((struct fat_boot_fsinfo *)backup_info->b_data)) {
				brelse(backup_info);
				backup_info = NULL;
			}
		}
	}
	if (relocate) {
		err = fat_relocate_tail(sb, max_cluster, ctx);
		if (err)
			goto out;
	}
	err = fat_shrink_check_fats(sb, max_cluster, &free_clusters);
	if (err)
		goto out;

	/*
	 * Never restore the old limit after attempting a metadata write: an I/O
	 * error does not tell us whether the smaller size reached the device.
	 */
	WRITE_ONCE(sbi->max_cluster, max_cluster);
	sbi->free_clusters = free_clusters;
	sbi->free_clus_valid = 1;
	if (sbi->prev_free >= max_cluster)
		sbi->prev_free = FAT_START_ENT;
	sbi->shrink_pending = true;
	err = fat_shrink_commit(sb, sectors, boot, backup, info, backup_info);
	if (err)
		fat_msg(sb, KERN_ERR,
			"shrink metadata write failed; do not shorten the backing device");
	else
		sbi->shrink_pending = false;
out:
	brelse(backup_info);
	brelse(info);
	brelse(backup);
	brelse(boot);
	return err;
}

static int fat_read_volume_geometry(struct super_block *sb,
				    struct fat_volume_geometry *geometry)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	const struct fat_boot_sector *boot;
	struct buffer_head *bh;
	u32 start = sbi->volume_start;
	u32 sectors;

	lockdep_assert_held(&sbi->s_lock);
	/* A cached boot sector may contain an update that never reached disk. */
	if (sbi->shrink_pending)
		return -EIO;
	bh = sb_bread(sb, start);
	if (!bh)
		return -EIO;
	boot = (const void *)bh->b_data;
	sectors = get_unaligned_le16(boot->sectors);
	if (!sectors)
		sectors = le32_to_cpu(boot->total_sect);
	brelse(bh);
	if (!sectors)
		return -EINVAL;
	geometry->start = (u64)start << sb->s_blocksize_bits;
	geometry->size = (u64)sectors << sb->s_blocksize_bits;
	return 0;
}

int fat_get_volume_geometry(struct super_block *sb, struct fat_volume_geometry *geometry)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	int err;

	if (!is_fat32(sbi))
		return -EOPNOTSUPP;
	err = fat_move_read_lock(sb);
	if (err)
		return err;
	mutex_lock(&sbi->s_lock);
	err = fat_read_volume_geometry(sb, geometry);
	mutex_unlock(&sbi->s_lock);
	fat_move_read_unlock(sb);
	return err;
}

enum fat_resize_op {
	FAT_SHRINK,
	FAT_SHRINK_TAIL,
	FAT_SHRINK_FRONT,
	FAT_MOVE_VOLUME,
	FAT_MOVE_FILE,
};

static int fat_volume_change_op(struct super_block *sb, const struct fat_volume_change *change)
{
	u64 geometry = change->old_start | change->old_size |
		       change->new_start | change->new_size;
	u64 old_end, new_end;

	if (!change->new_size || change->new_size > change->old_size ||
	    !IS_ALIGNED(geometry, sb->s_blocksize) ||
	    (geometry >> sb->s_blocksize_bits) > U32_MAX)
		return -EINVAL;
	if (change->flags) {
		if (change->flags != FAT_VOLUME_CHANGE_RELOCATE_TAIL ||
		    change->old_start != change->new_start ||
		    change->old_size == change->new_size)
			return -EINVAL;
		return FAT_SHRINK_TAIL;
	}
	if (change->old_start == change->new_start)
		return FAT_SHRINK;

	/* Starts and sizes are bounded to 32-bit sector counts above. */
	old_end = change->old_start + change->old_size;
	new_end = change->new_start + change->new_size;
	if (change->old_start < change->new_start && new_end == old_end)
		return FAT_SHRINK_FRONT;
	if (change->old_size == change->new_size &&
	    (old_end <= change->new_start || new_end <= change->old_start))
		return FAT_MOVE_VOLUME;
	return -EINVAL;
}

static int fat_apply_volume_change(struct super_block *sb,
				   const struct fat_volume_change *change,
				   enum fat_resize_op op, struct fat_move_ctx *ctx)
{
	struct fat_volume_geometry geometry;
	int err;

	err = fat_read_volume_geometry(sb, &geometry);
	if (err)
		return err;
	if (geometry.start == change->new_start && geometry.size == change->new_size)
		return 0;
	if (geometry.start != change->old_start || geometry.size != change->old_size)
		return -ESTALE;
	if (op == FAT_SHRINK_FRONT)
		return fat_relocate_front(sb, change->new_start >> sb->s_blocksize_bits, ctx);
	if (op == FAT_MOVE_VOLUME)
		return fat_relocate_volume(sb, change->new_start >> sb->s_blocksize_bits, ctx);
	return fat_shrink(sb, change->new_size >> sb->s_blocksize_bits,
			  op == FAT_SHRINK_TAIL, ctx);
}

static int fat_resize_or_move(struct file *file, const struct fat_volume_change *change,
			      enum fat_resize_op op,
			      const struct fat_move_clusters *move)
{
	struct super_block *sb = file_inode(file)->i_sb;
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_move_ctx ctx = { .target = move ? file_inode(file) : NULL };
	unsigned int nofs_flag;
	bool relocate = op != FAT_SHRINK;
	int err, thaw_err;

	if (!is_fat32(sbi))
		return -EOPNOTSUPP;
	if (READ_ONCE(sbi->relocate_failed))
		return -EIO;
	err = mnt_get_write_access(file->f_path.mnt);
	if (err)
		return err;

	/* Do not enter filesystem reclaim while eviction is frozen. */
	nofs_flag = memalloc_nofs_save();
	err = freeze_super(sb, FREEZE_HOLDER_KERNEL | FREEZE_EXCL, &ctx);
	if (err)
		goto out_access;
	down_read(&sb->s_umount);
	if (relocate)
		down_write(&sbi->relocate_lock);
	if (READ_ONCE(sbi->relocate_failed)) {
		err = -EIO;
		goto out_thaw;
	}
	if (sb_rdonly(sb) || bdev_read_only(sb->s_bdev)) {
		err = -EROFS;
		goto out_thaw;
	}
	/* Flush metadata dirtied by inode eviction during the freeze. */
	err = sync_filesystem(sb);
	if (!err)
		err = blkdev_issue_flush(sb->s_bdev);
	if (!err) {
		mutex_lock(&sbi->s_lock);
		mutex_lock(&sbi->fat_lock);
		if (op == FAT_MOVE_FILE)
			err = fat_relocate_file(ctx.target, move, &ctx);
		else
			err = fat_apply_volume_change(sb, change, op, &ctx);
		mutex_unlock(&sbi->fat_lock);
		mutex_unlock(&sbi->s_lock);
	}
out_thaw:
	if (relocate) {
		fat_move_unlock(&ctx);
		up_write(&sbi->relocate_lock);
	}
	up_read(&sb->s_umount);
	thaw_err = thaw_super(sb, FREEZE_HOLDER_KERNEL | FREEZE_EXCL, &ctx);
	if (!err)
		err = thaw_err;
	if (relocate) {
		/* Leave uncertain mappings inaccessible until mount-time replay. */
		if (sbi->relocate_failed) {
			down_write(&sb->s_umount);
			if (sb->s_writers.frozen == SB_UNFROZEN)
				sb->s_flags |= SB_RDONLY;
			up_write(&sb->s_umount);
		}
		fat_move_release(&ctx);
	}
out_access:
	memalloc_nofs_restore(nofs_flag);
	mnt_put_write_access(file->f_path.mnt);
	return err;
}

int fat_change_volume(struct file *file, const struct fat_volume_change *change)
{
	struct super_block *sb = file_inode(file)->i_sb;
	int op;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!is_fat32(MSDOS_SB(sb)))
		return -EOPNOTSUPP;
	op = fat_volume_change_op(sb, change);
	if (op < 0)
		return op;
	return fat_resize_or_move(file, change, op, NULL);
}

int fat_move_file(struct file *file, const struct fat_move_clusters *move)
{
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!S_ISREG(file_inode(file)->i_mode))
		return -EINVAL;
	if (!(file->f_mode & FMODE_WRITE))
		return -EBADF;
	if (move->flags || !move->count)
		return -EINVAL;
	if (move->count > FAT_MOVE_MAX_CLUSTERS)
		return -E2BIG;
	return fat_resize_or_move(file, NULL, FAT_MOVE_FILE, move);
}

int fat_partition_shrink(struct super_block *sb, u64 size, void **cookie)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_boot_sector *boot;
	struct fat_move_ctx *ctx;
	struct buffer_head *bh;
	u64 sectors = size >> sb->s_blocksize_bits;
	int err;

	if (!is_fat32(sbi) || !sbi->options.isvfat || sbi->options.nfs)
		return -EOPNOTSUPP;
	if (!IS_ALIGNED(size, sb->s_blocksize))
		return -EINVAL;
	if (sbi->volume_start)
		return -EOPNOTSUPP;
	if (READ_ONCE(sbi->relocate_failed))
		return -EIO;
	/* A failed write can leave an uptodate BPB that is not on disk. */
	if (sbi->shrink_pending)
		return -EBUSY;

	ctx = kzalloc_obj(*ctx, GFP_NOFS);
	if (!ctx)
		return -ENOMEM;
	*cookie = ctx;

	down_write(&sbi->relocate_lock);
	mutex_lock(&sbi->s_lock);
	mutex_lock(&sbi->fat_lock);
	bh = sb_bread(sb, 0);
	if (!bh) {
		err = -EIO;
	} else {
		boot = (void *)bh->b_data;
		sectors = min_t(u64, sectors, le32_to_cpu(boot->total_sect));
		brelse(bh);
		err = fat_shrink(sb, sectors, true, ctx);
	}
	mutex_unlock(&sbi->fat_lock);
	mutex_unlock(&sbi->s_lock);
	fat_move_unlock(ctx);
	up_write(&sbi->relocate_lock);
	return err;
}

void fat_partition_stage_done(struct super_block *sb, void *cookie)
{
	struct fat_move_ctx *ctx = cookie;

	if (!ctx)
		return;
	if (READ_ONCE(MSDOS_SB(sb)->relocate_failed)) {
		down_write(&sb->s_umount);
		if (sb->s_writers.frozen == SB_UNFROZEN)
			sb->s_flags |= SB_RDONLY;
		up_write(&sb->s_umount);
	}
	fat_move_release(ctx);
	kfree(ctx);
}
