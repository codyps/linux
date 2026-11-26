// SPDX-License-Identifier: GPL-2.0-only
/* Extent and allocation maps for FAT32 defragmentation. */
#include <linux/blkdev.h>
#include <linux/fiemap.h>
#include <linux/fsmap.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include "fat.h"

static u64 fat_cluster_offset(struct super_block *sb, u32 cluster)
{
	return (u64)fat_clus_to_blknr(MSDOS_SB(sb), cluster) << sb->s_blocksize_bits;
}

int fat_fiemap(struct inode *inode, struct fiemap_extent_info *info, u64 start, u64 len)
{
	struct super_block *sb = inode->i_sb;
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fiemap_extent *extents = NULL;
	struct fat_entry fatent;
	u32 first, end, eof, logical, run, nr = 0, limit, capacity = 0;
	u32 flags = FIEMAP_EXTENT_MERGED;
	int cluster, file_cluster, next, err;

	if (!is_fat32(sbi))
		return -EOPNOTSUPP;
	inode_lock_shared(inode);
	err = fat_move_read_lock(sb);
	if (err)
		goto unlock_inode;
	err = fiemap_prep(inode, info, start, &len, 0);
	if (err)
		goto unlock_move;
	eof = DIV_ROUND_UP_ULL(i_size_read(inode), sbi->cluster_size);
	first = start >> sbi->cluster_bits;
	end = min_t(u64, eof, DIV_ROUND_UP_ULL(start + len, sbi->cluster_size));
	if (first >= end)
		goto unlock_move;

	limit = min(info->fi_extents_max, end - first);
	if (!MSDOS_I(inode)->i_start) {
		err = -EUCLEAN;
		goto unlock_move;
	}
	err = fat_get_cluster(inode, first, &file_cluster, &cluster);
	if (err) {
		err = err < 0 ? err : -EUCLEAN;
		goto unlock_move;
	}
	fatent_init(&fatent);
	run = cluster;
	for (logical = first; logical < end; logical++) {
		if (fatal_signal_pending(current)) {
			err = -EINTR;
			break;
		}
		next = fat_ent_read(inode, &fatent, cluster);
		if (next < 0) {
			err = next;
			break;
		}
		if (!fat_valid_entry(sbi, next) && (next != FAT_ENT_EOF || logical + 1 < eof)) {
			err = -EUCLEAN;
			break;
		}
		if (logical + 1 == eof)
			flags |= FIEMAP_EXTENT_LAST;
		if (logical + 1 == end || next != cluster + 1) {
			if (limit && nr == capacity) {
				struct fiemap_extent *new_extents;
				size_t bytes;

				capacity = min(limit, max(16U, capacity * 2));
				bytes = array_size(capacity, sizeof(*extents));
				new_extents = kvrealloc(extents, bytes, GFP_NOFS);
				if (!new_extents) {
					err = -ENOMEM;
					break;
				}
				extents = new_extents;
			}
			if (extents) {
				extents[nr].fe_logical = (u64)first << sbi->cluster_bits;
				extents[nr].fe_physical = fat_cluster_offset(sb, run);
				extents[nr].fe_length = (u64)(logical + 1 - first) <<
					sbi->cluster_bits;
				extents[nr].fe_flags = flags;
			}
			nr++;
			if (limit && nr == limit)
				break;
			first = logical + 1;
			run = next;
		}
		cluster = next;
		cond_resched();
	}
	fatent_brelse(&fatent);
unlock_move:
	fat_move_read_unlock(sb);
unlock_inode:
	inode_unlock_shared(inode);

	/* Output buffers can fault on this volume while relocation is waiting. */
	if (!err && !extents)
		info->fi_extents_mapped = nr;
	for (u32 i = 0; !err && extents && i < nr; i++) {
		struct fiemap_extent *ex = &extents[i];

		err = fiemap_fill_next_extent(info, ex->fe_logical, ex->fe_physical,
					      ex->fe_length, ex->fe_flags);
		if (err > 0) {
			err = 0;
			break;
		}
	}
	kvfree(extents);
	return err;
}

#define FAT_FSMAP_BATCH 256

struct fat_fsmap_query {
	struct fsmap *records;
	u32 capacity;
	u32 entries;
	u32 dev;
};

static bool fat_fsmap_add(struct fat_fsmap_query *query, u64 start, u64 end, u64 owner)
{
	if (query->records) {
		if (query->entries == query->capacity)
			return false;
		query->records[query->entries] = (struct fsmap) {
			.fmr_device = query->dev,
			.fmr_flags = FMR_OF_SPECIAL_OWNER,
			.fmr_physical = start,
			.fmr_owner = owner,
			.fmr_length = end - start,
		};
	}
	query->entries++;
	return true;
}

static int fat_fsmap_scan(struct super_block *sb, struct fat_fsmap_query *query,
			  u64 low, u64 high)
{
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fat_entry fatent;
	u64 data = fat_cluster_offset(sb, FAT_START_ENT);
	u32 first, end, run, cluster;
	bool free = false, is_free, complete = true;
	int entry, err = 0;

	end = sbi->max_cluster;
	low = max(low, (u64)sbi->volume_start << sb->s_blocksize_bits);
	if (low >= high || low >= fat_cluster_offset(sb, end))
		return 0;
	if (low < data)
		fat_fsmap_add(query, low, min(data, high), FMR_OWN_METADATA);
	if (high <= data)
		goto out;
	first = FAT_START_ENT + DIV_ROUND_UP_ULL(max(low, data) - data, sbi->cluster_size);
	high = min(high, fat_cluster_offset(sb, end));
	end = FAT_START_ENT + DIV_ROUND_UP_ULL(high - data, sbi->cluster_size);
	if (first >= end)
		goto out;

	fatent_init(&fatent);
	run = first;
	for (cluster = first; cluster < end; cluster++) {
		if (fatal_signal_pending(current)) {
			err = -EINTR;
			break;
		}
		entry = fat_ent_read(sbi->fat_inode, &fatent, cluster);
		if (entry < 0) {
			err = entry;
			break;
		}
		is_free = entry == FAT_ENT_FREE;
		if (cluster != first && free != is_free) {
			complete = fat_fsmap_add(query, fat_cluster_offset(sb, run),
						 fat_cluster_offset(sb, cluster),
						 free ? FMR_OWN_FREE : FMR_OWN_UNKNOWN);
			if (!complete)
				break;
			run = cluster;
		}
		free = is_free;
		cond_resched();
	}
	fatent_brelse(&fatent);
	if (!err && complete)
		complete = fat_fsmap_add(query, fat_cluster_offset(sb, run),
					 fat_cluster_offset(sb, end),
					 free ? FMR_OWN_FREE : FMR_OWN_UNKNOWN);
out:
	if (complete && query->records && query->entries)
		query->records[query->entries - 1].fmr_flags |= FMR_OF_LAST;
	return err;
}

int fat_getfsmap(struct super_block *sb, void __user *arg)
{
	struct fsmap_head __user *user = arg;
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	struct fsmap_head head;
	struct fsmap *low = &head.fmh_keys[0], *high = &head.fmh_keys[1];
	struct fat_fsmap_query query = { .dev = new_encode_dev(sb->s_bdev->bd_dev) };
	u64 start, end;
	int err;

	if (!is_fat32(sbi))
		return -EOPNOTSUPP;
	if (copy_from_user(&head, user, sizeof(head)))
		return -EFAULT;
	if (head.fmh_iflags & ~FMH_IF_VALID ||
	    memchr_inv(head.fmh_reserved, 0, sizeof(head.fmh_reserved)) ||
	    memchr_inv(low->fmr_reserved, 0, sizeof(low->fmr_reserved)) ||
	    memchr_inv(high->fmr_reserved, 0, sizeof(high->fmr_reserved)) ||
	    low->fmr_offset || (high->fmr_offset && high->fmr_offset != U64_MAX) ||
	    (low->fmr_device && low->fmr_device != query.dev && low->fmr_device != U32_MAX) ||
	    (high->fmr_device && high->fmr_device != query.dev && high->fmr_device != U32_MAX) ||
	    low->fmr_device > high->fmr_device)
		return -EINVAL;
	start = low->fmr_device == query.dev ? low->fmr_physical : 0;
	if (low->fmr_device == query.dev &&
	    check_add_overflow(start, low->fmr_length, &start))
		return -EINVAL;
	end = high->fmr_device == query.dev && high->fmr_physical != U64_MAX ?
		high->fmr_physical + 1 : U64_MAX;
	if (low->fmr_device == high->fmr_device && low->fmr_physical > high->fmr_physical)
		return -EINVAL;

	query.capacity = min_t(u32, head.fmh_count, FAT_FSMAP_BATCH);
	if (query.capacity) {
		query.records = kvmalloc_array(query.capacity, sizeof(*query.records), GFP_KERNEL);
		if (!query.records)
			return -ENOMEM;
	}
	err = fat_move_read_lock(sb);
	if (err)
		goto out;
	if (low->fmr_device <= query.dev && high->fmr_device >= query.dev && start < end) {
		mutex_lock(&sbi->fat_lock);
		err = fat_fsmap_scan(sb, &query, start, end);
		mutex_unlock(&sbi->fat_lock);
	}
	fat_move_read_unlock(sb);

	if (err)
		goto out;
	head.fmh_entries = query.entries;
	head.fmh_oflags = FMH_OF_DEV_T;
	if ((query.records &&
	     copy_to_user(user->fmh_recs, query.records, query.entries * sizeof(struct fsmap))) ||
	    copy_to_user(user, &head, sizeof(head)))
		err = -EFAULT;
out:
	kvfree(query.records);
	return err;
}
