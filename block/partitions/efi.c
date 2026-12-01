// SPDX-License-Identifier: GPL-2.0-or-later
/************************************************************
 * EFI GUID Partition Table handling
 *
 * http://www.uefi.org/specs/
 * http://www.intel.com/technology/efi/
 *
 * efi.[ch] by Matt Domsch <Matt_Domsch@dell.com>
 *   Copyright 2000,2001,2002,2004 Dell Inc.
 *
 * TODO:
 *
 * Changelog:
 * Mon August 5th, 2013 Davidlohr Bueso <davidlohr@hp.com>
 * - detect hybrid MBRs, tighter pMBR checking & cleanups.
 *
 * Mon Nov 09 2004 Matt Domsch <Matt_Domsch@dell.com>
 * - test for valid PMBR and valid PGPT before ever reading
 *   AGPT, allow override with 'gpt' kernel command line option.
 * - check for first/last_usable_lba outside of size of disk
 *
 * Tue  Mar 26 2002 Matt Domsch <Matt_Domsch@dell.com>
 * - Ported to 2.5.7-pre1 and 2.5.7-dj2
 * - Applied patch to avoid fault in alternate header handling
 * - cleaned up find_valid_gpt
 * - On-disk structure and copy in memory is *always* LE now - 
 *   swab fields as needed
 * - remove print_gpt_header()
 * - only use first max_p partition entries, to keep the kernel minor number
 *   and partition numbers tied.
 *
 * Mon  Feb 04 2002 Matt Domsch <Matt_Domsch@dell.com>
 * - Removed __PRIPTR_PREFIX - not being used
 *
 * Mon  Jan 14 2002 Matt Domsch <Matt_Domsch@dell.com>
 * - Ported to 2.5.2-pre11 + library crc32 patch Linus applied
 *
 * Thu Dec 6 2001 Matt Domsch <Matt_Domsch@dell.com>
 * - Added compare_gpts().
 * - moved le_efi_guid_to_cpus() back into this file.  GPT is the only
 *   thing that keeps EFI GUIDs on disk.
 * - Changed gpt structure names and members to be simpler and more Linux-like.
 * 
 * Wed Oct 17 2001 Matt Domsch <Matt_Domsch@dell.com>
 * - Removed CONFIG_DEVFS_VOLUMES_UUID code entirely per Martin Wilck
 *
 * Wed Oct 10 2001 Matt Domsch <Matt_Domsch@dell.com>
 * - Changed function comments to DocBook style per Andreas Dilger suggestion.
 *
 * Mon Oct 08 2001 Matt Domsch <Matt_Domsch@dell.com>
 * - Change read_lba() to use the page cache per Al Viro's work.
 * - print u64s properly on all architectures
 * - fixed debug_printk(), now Dprintk()
 *
 * Mon Oct 01 2001 Matt Domsch <Matt_Domsch@dell.com>
 * - Style cleanups
 * - made most functions static
 * - Endianness addition
 * - remove test for second alternate header, as it's not per spec,
 *   and is unnecessary.  There's now a method to read/write the last
 *   sector of an odd-sized disk from user space.  No tools have ever
 *   been released which used this code, so it's effectively dead.
 * - Per Asit Mallick of Intel, added a test for a valid PMBR.
 * - Added kernel command line option 'gpt' to override valid PMBR test.
 *
 * Wed Jun  6 2001 Martin Wilck <Martin.Wilck@Fujitsu-Siemens.com>
 * - added devfs volume UUID support (/dev/volumes/uuids) for
 *   mounting file systems by the partition GUID. 
 *
 * Tue Dec  5 2000 Matt Domsch <Matt_Domsch@dell.com>
 * - Moved crc32() to linux/lib, added efi_crc32().
 *
 * Thu Nov 30 2000 Matt Domsch <Matt_Domsch@dell.com>
 * - Replaced Intel's CRC32 function with an equivalent
 *   non-license-restricted version.
 *
 * Wed Oct 25 2000 Matt Domsch <Matt_Domsch@dell.com>
 * - Fixed the last_lba() call to return the proper last block
 *
 * Thu Oct 12 2000 Matt Domsch <Matt_Domsch@dell.com>
 * - Thanks to Andries Brouwer for his debugging assistance.
 * - Code works, detects all the partitions.
 *
 ************************************************************/
#include <linux/kernel.h>
#include <linux/crc32.h>
#include <linux/ctype.h>
#include <linux/err.h>
#include <linux/math64.h>
#include <linux/slab.h>
#include <linux/bio.h>
#include <linux/fs/super.h>
#include <linux/mount.h>
#include <linux/sched/mm.h>
#include "check.h"
#include "efi.h"
#include "gpt-move.h"

/* This allows a kernel command line option 'gpt' to override
 * the test for invalid PMBR.  Not __initdata because reloading
 * the partition tables happens after init too.
 */
static int force_gpt;
static int __init
force_gpt_fn(char *str)
{
	force_gpt = 1;
	return 1;
}
__setup("gpt", force_gpt_fn);


/**
 * efi_crc32() - EFI version of crc32 function
 * @buf: buffer to calculate crc32 of
 * @len: length of buf
 *
 * Description: Returns EFI-style CRC32 value for @buf
 * 
 * This function uses the little endian Ethernet polynomial
 * but seeds the function with ~0, and xor's with ~0 at the end.
 * Note, the EFI Specification, v1.02, has a reference to
 * Dr. Dobbs Journal, May 1994 (actually it's in May 1992).
 */
static inline u32
efi_crc32(const void *buf, unsigned long len)
{
	return (crc32(~0L, buf, len) ^ ~0L);
}

/**
 * last_lba(): return number of last logical block of device
 * @disk: block device
 * 
 * Description: Returns last LBA value on success, 0 on error.
 * This is stored (by sd and ide-geometry) in
 *  the part[0] entry for this disk, and is the number of
 *  physical sectors available on the disk.
 */
static u64 last_lba(struct gendisk *disk)
{
	return div_u64(bdev_nr_bytes(disk->part0),
		       queue_logical_block_size(disk->queue)) - 1ULL;
}

static inline int pmbr_part_valid(gpt_mbr_record *part)
{
	if (part->os_type != EFI_PMBR_OSTYPE_EFI_GPT)
		goto invalid;

	/* set to 0x00000001 (i.e., the LBA of the GPT Partition Header) */
	if (le32_to_cpu(part->starting_lba) != GPT_PRIMARY_PARTITION_TABLE_LBA)
		goto invalid;

	return GPT_MBR_PROTECTIVE;
invalid:
	return 0;
}

/**
 * is_pmbr_valid(): test Protective MBR for validity
 * @mbr: pointer to a legacy mbr structure
 * @total_sectors: amount of sectors in the device
 *
 * Description: Checks for a valid protective or hybrid
 * master boot record (MBR). The validity of a pMBR depends
 * on all of the following properties:
 *  1) MSDOS signature is in the last two bytes of the MBR
 *  2) One partition of type 0xEE is found
 *
 * In addition, a hybrid MBR will have up to three additional
 * primary partitions, which point to the same space that's
 * marked out by up to three GPT partitions.
 *
 * Returns 0 upon invalid MBR, or GPT_MBR_PROTECTIVE or
 * GPT_MBR_HYBRID depending on the device layout.
 */
static int is_pmbr_valid(legacy_mbr *mbr, sector_t total_sectors)
{
	uint32_t sz = 0;
	int i, part = 0, ret = 0; /* invalid by default */

	if (!mbr || le16_to_cpu(mbr->signature) != MSDOS_MBR_SIGNATURE)
		goto done;

	for (i = 0; i < 4; i++) {
		ret = pmbr_part_valid(&mbr->partition_record[i]);
		if (ret == GPT_MBR_PROTECTIVE) {
			part = i;
			/*
			 * Ok, we at least know that there's a protective MBR,
			 * now check if there are other partition types for
			 * hybrid MBR.
			 */
			goto check_hybrid;
		}
	}

	if (ret != GPT_MBR_PROTECTIVE)
		goto done;
check_hybrid:
	for (i = 0; i < 4; i++)
		if ((mbr->partition_record[i].os_type !=
			EFI_PMBR_OSTYPE_EFI_GPT) &&
		    (mbr->partition_record[i].os_type != 0x00))
			ret = GPT_MBR_HYBRID;

	/*
	 * Protective MBRs take up the lesser of the whole disk
	 * or 2 TiB (32bit LBA), ignoring the rest of the disk.
	 * Some partitioning programs, nonetheless, choose to set
	 * the size to the maximum 32-bit limitation, disregarding
	 * the disk size.
	 *
	 * Hybrid MBRs do not necessarily comply with this.
	 *
	 * Consider a bad value here to be a warning to support dd'ing
	 * an image from a smaller disk to a larger disk.
	 */
	if (ret == GPT_MBR_PROTECTIVE) {
		sz = le32_to_cpu(mbr->partition_record[part].size_in_lba);
		if (sz != (uint32_t) total_sectors - 1 && sz != 0xFFFFFFFF)
			pr_debug("GPT: mbr size in lba (%u) different than whole disk (%u).\n",
				 sz, (uint32_t)min(total_sectors - 1, 0xFFFFFFFF));
	}
done:
	return ret;
}

/**
 * read_lba(): Read bytes from disk, starting at given LBA
 * @state: disk parsed partitions
 * @lba: the Logical Block Address of the partition table
 * @buffer: destination buffer
 * @count: bytes to read
 *
 * Description: Reads @count bytes from @state->disk into @buffer.
 * Returns number of bytes read on success, 0 on error.
 */
static size_t read_lba(struct parsed_partitions *state,
		       u64 lba, u8 *buffer, size_t count)
{
	size_t totalreadcount = 0;
	sector_t n = lba *
		(queue_logical_block_size(state->disk->queue) / 512);

	if (!buffer || lba > last_lba(state->disk))
                return 0;

	while (count) {
		int copied = 512;
		Sector sect;
		unsigned char *data = read_part_sector(state, n++, &sect);
		if (!data)
			break;
		if (copied > count)
			copied = count;
		memcpy(buffer, data, copied);
		put_dev_sector(sect);
		buffer += copied;
		totalreadcount +=copied;
		count -= copied;
	}
	return totalreadcount;
}

/**
 * alloc_read_gpt_entries(): reads partition entries from disk
 * @state: disk parsed partitions
 * @gpt: GPT header
 * 
 * Return: Allocated entries on success, NULL for invalid geometry, or an
 * error pointer on allocation or I/O failure.
 * Allocates space for PTEs based on information found in @gpt.
 * Notes: remember to free pte when you're done!
 */
static gpt_entry *alloc_read_gpt_entries(struct parsed_partitions *state,
					 gpt_header *gpt)
{
	size_t count;
	gpt_entry *pte;

	if (!gpt)
		return NULL;

	count = (size_t)le32_to_cpu(gpt->num_partition_entries) *
                le32_to_cpu(gpt->sizeof_partition_entry);
	if (!count || le64_to_cpu(gpt->partition_entry_lba) > last_lba(state->disk))
		return NULL;
	pte = kmalloc(count, GFP_KERNEL);
	if (!pte)
		return ERR_PTR(-ENOMEM);

	if (read_lba(state, le64_to_cpu(gpt->partition_entry_lba),
			(u8 *) pte, count) < count) {
		kfree(pte);
		return ERR_PTR(-EIO);
	}
	return pte;
}

/**
 * alloc_read_gpt_header(): Allocates GPT header, reads into it from disk
 * @state: disk parsed partitions
 * @lba: the Logical Block Address of the partition table
 * 
 * Return: Allocated header on success, NULL for an invalid address, or an
 * error pointer on allocation or I/O failure.
 * Note: remember to free gpt when finished with it.
 */
static gpt_header *alloc_read_gpt_header(struct parsed_partitions *state,
					 u64 lba)
{
	gpt_header *gpt;
	unsigned ssz = queue_logical_block_size(state->disk->queue);

	if (lba > last_lba(state->disk))
		return NULL;
	gpt = kmalloc(ssz, GFP_KERNEL);
	if (!gpt)
		return ERR_PTR(-ENOMEM);

	if (read_lba(state, lba, (u8 *) gpt, ssz) < ssz) {
		kfree(gpt);
		return ERR_PTR(-EIO);
	}

	return gpt;
}

/**
 * is_gpt_valid() - tests one GPT header and PTEs for validity
 * @state: disk parsed partitions
 * @lba: logical block address of the GPT header to test
 * @gpt: GPT header ptr, filled on return.
 * @ptes: PTEs ptr, filled on return.
 *
 * Return: 1 with allocated header and entries if valid, 0 if invalid, or
 * a negative allocation or I/O error.
 */
static int is_gpt_valid(struct parsed_partitions *state, u64 lba,
			gpt_header **gpt, gpt_entry **ptes)
{
	u32 crc, origcrc;
	u64 lastlba, pt_size;
	int ret = 0;

	if (!ptes)
		return 0;
	*gpt = alloc_read_gpt_header(state, lba);
	if (IS_ERR_OR_NULL(*gpt)) {
		ret = PTR_ERR_OR_ZERO(*gpt);
		*gpt = NULL;
		return ret;
	}

	/* Check the GUID Partition Table signature */
	if (le64_to_cpu((*gpt)->signature) != GPT_HEADER_SIGNATURE) {
		pr_debug("GUID Partition Table Header signature is wrong:"
			 "%lld != %lld\n",
			 (unsigned long long)le64_to_cpu((*gpt)->signature),
			 (unsigned long long)GPT_HEADER_SIGNATURE);
		goto fail;
	}

	/* Check the GUID Partition Table header size is too big */
	if (le32_to_cpu((*gpt)->header_size) >
			queue_logical_block_size(state->disk->queue)) {
		pr_debug("GUID Partition Table Header size is too large: %u > %u\n",
			le32_to_cpu((*gpt)->header_size),
			queue_logical_block_size(state->disk->queue));
		goto fail;
	}

	/* Check the GUID Partition Table header size is too small */
	if (le32_to_cpu((*gpt)->header_size) < sizeof(gpt_header)) {
		pr_debug("GUID Partition Table Header size is too small: %u < %zu\n",
			le32_to_cpu((*gpt)->header_size),
			sizeof(gpt_header));
		goto fail;
	}

	/* Check the GUID Partition Table CRC */
	origcrc = le32_to_cpu((*gpt)->header_crc32);
	(*gpt)->header_crc32 = 0;
	crc = efi_crc32((const unsigned char *) (*gpt), le32_to_cpu((*gpt)->header_size));

	if (crc != origcrc) {
		pr_debug("GUID Partition Table Header CRC is wrong: %x != %x\n",
			 crc, origcrc);
		goto fail;
	}
	(*gpt)->header_crc32 = cpu_to_le32(origcrc);

	/* Check that the my_lba entry points to the LBA that contains
	 * the GUID Partition Table */
	if (le64_to_cpu((*gpt)->my_lba) != lba) {
		pr_debug("GPT my_lba incorrect: %lld != %lld\n",
			 (unsigned long long)le64_to_cpu((*gpt)->my_lba),
			 (unsigned long long)lba);
		goto fail;
	}

	/* Check the first_usable_lba and last_usable_lba are
	 * within the disk.
	 */
	lastlba = last_lba(state->disk);
	if (le64_to_cpu((*gpt)->first_usable_lba) > lastlba) {
		pr_debug("GPT: first_usable_lba incorrect: %lld > %lld\n",
			 (unsigned long long)le64_to_cpu((*gpt)->first_usable_lba),
			 (unsigned long long)lastlba);
		goto fail;
	}
	if (le64_to_cpu((*gpt)->last_usable_lba) > lastlba) {
		pr_debug("GPT: last_usable_lba incorrect: %lld > %lld\n",
			 (unsigned long long)le64_to_cpu((*gpt)->last_usable_lba),
			 (unsigned long long)lastlba);
		goto fail;
	}
	if (le64_to_cpu((*gpt)->last_usable_lba) < le64_to_cpu((*gpt)->first_usable_lba)) {
		pr_debug("GPT: last_usable_lba incorrect: %lld > %lld\n",
			 (unsigned long long)le64_to_cpu((*gpt)->last_usable_lba),
			 (unsigned long long)le64_to_cpu((*gpt)->first_usable_lba));
		goto fail;
	}
	/* Check that sizeof_partition_entry has the correct value */
	if (le32_to_cpu((*gpt)->sizeof_partition_entry) != sizeof(gpt_entry)) {
		pr_debug("GUID Partition Entry Size check failed.\n");
		goto fail;
	}

	/* Sanity check partition table size */
	pt_size = (u64)le32_to_cpu((*gpt)->num_partition_entries) *
		le32_to_cpu((*gpt)->sizeof_partition_entry);
	if (pt_size > KMALLOC_MAX_SIZE) {
		pr_debug("GUID Partition Table is too large: %llu > %lu bytes\n",
			 (unsigned long long)pt_size, KMALLOC_MAX_SIZE);
		goto fail;
	}

	*ptes = alloc_read_gpt_entries(state, *gpt);
	if (IS_ERR_OR_NULL(*ptes)) {
		ret = PTR_ERR_OR_ZERO(*ptes);
		*ptes = NULL;
		goto fail;
	}

	/* Check the GUID Partition Entry Array CRC */
	crc = efi_crc32((const unsigned char *) (*ptes), pt_size);

	if (crc != le32_to_cpu((*gpt)->partition_entry_array_crc32)) {
		pr_debug("GUID Partition Entry Array CRC check failed.\n");
		goto fail_ptes;
	}

	/* We're done, all's well */
	return 1;

 fail_ptes:
	kfree(*ptes);
	*ptes = NULL;
 fail:
	kfree(*gpt);
	*gpt = NULL;
	return ret;
}

/**
 * is_pte_valid() - tests one PTE for validity
 * @pte:pte to check
 * @lastlba: last lba of the disk
 *
 * Description: returns 1 if valid,  0 on error.
 */
static inline int
is_pte_valid(const gpt_entry *pte, const u64 lastlba)
{
	if ((!efi_guidcmp(pte->partition_type_guid, NULL_GUID)) ||
	    le64_to_cpu(pte->starting_lba) > le64_to_cpu(pte->ending_lba) ||
	    le64_to_cpu(pte->starting_lba) > lastlba         ||
	    le64_to_cpu(pte->ending_lba)   > lastlba)
		return 0;
	return 1;
}

/**
 * compare_gpts() - Search disk for valid GPT headers and PTEs
 * @pgpt: primary GPT header
 * @agpt: alternate GPT header
 * @lastlba: last LBA number
 *
 * Description: Returns nothing.  Sanity checks pgpt and agpt fields
 * and prints warnings on discrepancies.
 * 
 */
static void
compare_gpts(gpt_header *pgpt, gpt_header *agpt, u64 lastlba)
{
	int error_found = 0;
	if (!pgpt || !agpt)
		return;
	if (le64_to_cpu(pgpt->my_lba) != le64_to_cpu(agpt->alternate_lba)) {
		pr_warn("GPT:Primary header LBA != Alt. header alternate_lba\n");
		pr_warn("GPT:%lld != %lld\n",
		       (unsigned long long)le64_to_cpu(pgpt->my_lba),
                       (unsigned long long)le64_to_cpu(agpt->alternate_lba));
		error_found++;
	}
	if (le64_to_cpu(pgpt->alternate_lba) != le64_to_cpu(agpt->my_lba)) {
		pr_warn("GPT:Primary header alternate_lba != Alt. header my_lba\n");
		pr_warn("GPT:%lld != %lld\n",
		       (unsigned long long)le64_to_cpu(pgpt->alternate_lba),
                       (unsigned long long)le64_to_cpu(agpt->my_lba));
		error_found++;
	}
	if (le64_to_cpu(pgpt->first_usable_lba) !=
            le64_to_cpu(agpt->first_usable_lba)) {
		pr_warn("GPT:first_usable_lbas don't match.\n");
		pr_warn("GPT:%lld != %lld\n",
		       (unsigned long long)le64_to_cpu(pgpt->first_usable_lba),
                       (unsigned long long)le64_to_cpu(agpt->first_usable_lba));
		error_found++;
	}
	if (le64_to_cpu(pgpt->last_usable_lba) !=
            le64_to_cpu(agpt->last_usable_lba)) {
		pr_warn("GPT:last_usable_lbas don't match.\n");
		pr_warn("GPT:%lld != %lld\n",
		       (unsigned long long)le64_to_cpu(pgpt->last_usable_lba),
                       (unsigned long long)le64_to_cpu(agpt->last_usable_lba));
		error_found++;
	}
	if (efi_guidcmp(pgpt->disk_guid, agpt->disk_guid)) {
		pr_warn("GPT:disk_guids don't match.\n");
		error_found++;
	}
	if (le32_to_cpu(pgpt->num_partition_entries) !=
            le32_to_cpu(agpt->num_partition_entries)) {
		pr_warn("GPT:num_partition_entries don't match: "
		       "0x%x != 0x%x\n",
		       le32_to_cpu(pgpt->num_partition_entries),
		       le32_to_cpu(agpt->num_partition_entries));
		error_found++;
	}
	if (le32_to_cpu(pgpt->sizeof_partition_entry) !=
            le32_to_cpu(agpt->sizeof_partition_entry)) {
		pr_warn("GPT:sizeof_partition_entry values don't match: "
		       "0x%x != 0x%x\n",
                       le32_to_cpu(pgpt->sizeof_partition_entry),
		       le32_to_cpu(agpt->sizeof_partition_entry));
		error_found++;
	}
	if (le32_to_cpu(pgpt->partition_entry_array_crc32) !=
            le32_to_cpu(agpt->partition_entry_array_crc32)) {
		pr_warn("GPT:partition_entry_array_crc32 values don't match: "
		       "0x%x != 0x%x\n",
                       le32_to_cpu(pgpt->partition_entry_array_crc32),
		       le32_to_cpu(agpt->partition_entry_array_crc32));
		error_found++;
	}
	if (le64_to_cpu(pgpt->alternate_lba) != lastlba) {
		pr_warn("GPT:Primary header thinks Alt. header is not at the end of the disk.\n");
		pr_warn("GPT:%lld != %lld\n",
			(unsigned long long)le64_to_cpu(pgpt->alternate_lba),
			(unsigned long long)lastlba);
		error_found++;
	}

	if (le64_to_cpu(agpt->my_lba) != lastlba) {
		pr_warn("GPT:Alternate GPT header not at the end of the disk.\n");
		pr_warn("GPT:%lld != %lld\n",
			(unsigned long long)le64_to_cpu(agpt->my_lba),
			(unsigned long long)lastlba);
		error_found++;
	}

	if (error_found)
		pr_warn("GPT: Use GNU Parted to correct GPT errors.\n");
	return;
}

/**
 * find_valid_gpt() - Search disk for valid GPT headers and PTEs
 * @state: disk parsed partitions
 * @gpt: GPT header ptr, filled on return.
 * @ptes: PTEs ptr, filled on return.
 *
 * Return: 1 with freshly allocated headers and entries for a valid table,
 * 0 if neither GPT is usable, or a negative error if fallback is unsafe.
 * The primary GPT takes precedence. The alternate GPT can be used by itself
 * when there is a pure protective MBR or the 'gpt' option is set.
 */
static int find_valid_gpt(struct parsed_partitions *state, gpt_header **gpt,
			  gpt_entry **ptes)
{
	int good_pmbr = 0;
	bool good_pgpt, good_agpt = false;
	gpt_header *pgpt = NULL, *agpt = NULL;
	gpt_entry *pptes = NULL, *aptes = NULL;
	legacy_mbr *legacymbr;
	struct gendisk *disk = state->disk;
	const struct block_device_operations *fops = disk->fops;
	sector_t total_sectors = get_capacity(state->disk);
	u64 lastlba;
	int ret = 0;

	if (!ptes)
		return 0;

	lastlba = last_lba(state->disk);
        if (!force_gpt) {
		/* This will be added to the EFI Spec. per Intel after v1.02. */
		legacymbr = kzalloc_obj(*legacymbr);
		if (!legacymbr)
			goto fail;

		read_lba(state, 0, (u8 *)legacymbr, sizeof(*legacymbr));
		good_pmbr = is_pmbr_valid(legacymbr, total_sectors);
		kfree(legacymbr);

		if (!good_pmbr)
			goto fail;

		pr_debug("Device has a %s MBR\n",
			 good_pmbr == GPT_MBR_PROTECTIVE ?
						"protective" : "hybrid");
	}

	ret = is_gpt_valid(state, GPT_PRIMARY_PARTITION_TABLE_LBA, &pgpt, &pptes);
	/* An unreadable primary may still be valid at an older location. */
	if (ret < 0)
		goto fail;
	good_pgpt = ret > 0;
	ret = 0;

	if (good_pgpt) {
		u64 alt = le64_to_cpu(pgpt->alternate_lba);

		good_agpt = is_gpt_valid(state, alt, &agpt, &aptes) > 0;
	}
	/* A write interrupted between the array and header can invalidate GPT #1. */
	if (!good_agpt && (force_gpt || good_pmbr == GPT_MBR_PROTECTIVE))
		good_agpt = is_gpt_valid(state, lastlba, &agpt, &aptes) > 0;

	if (!good_agpt && force_gpt && fops->alternative_gpt_sector) {
		sector_t agpt_sector;
		int err;

		err = fops->alternative_gpt_sector(disk, &agpt_sector);
		if (!err)
			good_agpt = is_gpt_valid(state, agpt_sector, &agpt, &aptes) > 0;
	}

	if (!good_pgpt && !good_agpt)
		goto fail;

	compare_gpts(pgpt, agpt, lastlba);

	if (good_pgpt) {
		*gpt = pgpt;
		*ptes = pptes;
		kfree(agpt);
		kfree(aptes);
		if (!good_agpt)
			pr_warn("Alternate GPT is invalid, using primary GPT.\n");
		return 1;
	}

	/*
	 * A failed primary array flush can leave the old primary invalid
	 * in cache but valid on disk. Flush before exposing the alternate
	 * partition locations.
	 */
	ret = blkdev_issue_flush(disk->part0);
	if (ret)
		goto fail;

	*gpt = agpt;
	*ptes = aptes;
	kfree(pgpt);
	kfree(pptes);
	pr_warn("Primary GPT is invalid, using alternate GPT.\n");
	return 1;

fail:
	kfree(pgpt);
	kfree(agpt);
	kfree(pptes);
	kfree(aptes);
	*gpt = NULL;
	*ptes = NULL;
	return ret;
}

/**
 * utf16_le_to_7bit(): Naively converts a UTF-16LE string to 7-bit ASCII characters
 * @in: input UTF-16LE string
 * @size: size of the input string
 * @out: output string ptr, should be capable to store @size+1 characters
 *
 * Description: Converts @size UTF16-LE symbols from @in string to 7-bit
 * ASCII characters and stores them to @out. Adds trailing zero to @out array.
 */
static void utf16_le_to_7bit(const __le16 *in, unsigned int size, u8 *out)
{
	unsigned int i = 0;

	out[size] = 0;

	while (i < size) {
		u8 c = le16_to_cpu(in[i]) & 0x7f;

		if (c && !isprint(c))
			c = '!';
		out[i] = c;
		i++;
	}
}

/* First writable layout supported by FS_IOC_CHANGE_PARTITION. */
#define GPT_RESIZE_ENTRIES	128
#define GPT_RESIZE_ARRAY_SIZE	(GPT_RESIZE_ENTRIES * sizeof(gpt_entry))

static u64 gpt_move_log_lba(unsigned int block_size)
{
	return 2 + GPT_RESIZE_ARRAY_SIZE / block_size;
}

static int gpt_move_probe(struct parsed_partitions *state, const gpt_header *gpt,
			  const gpt_entry *ptes)
{
	struct gendisk *disk = state->disk;
	unsigned int block_size = bdev_logical_block_size(disk->part0);
	u64 lba = gpt_move_log_lba(block_size);
	u64 end = lba + GPT_MOVE_BATCH / block_size;
	u64 last = last_lba(disk);
	u64 header = le64_to_cpu(gpt->my_lba);
	unsigned int i;
	u8 magic[sizeof_field(struct gpt_move_log, magic)];
	int err;

	if (block_size > 4096 || block_size > PAGE_SIZE ||
	    le32_to_cpu(gpt->num_partition_entries) != GPT_RESIZE_ENTRIES ||
	    last <= GPT_RESIZE_ARRAY_SIZE / block_size ||
	    end >= last - GPT_RESIZE_ARRAY_SIZE / block_size ||
	    (header != 1 && header != last) ||
	    le64_to_cpu(gpt->partition_entry_lba) !=
		(header == 1 ? 2 : last - GPT_RESIZE_ARRAY_SIZE / block_size))
		return 0;
	for (i = 0; i < GPT_RESIZE_ENTRIES; i++) {
		if (efi_guidcmp(ptes[i].partition_type_guid, NULL_GUID) &&
		    le64_to_cpu(ptes[i].starting_lba) <= end &&
		    le64_to_cpu(ptes[i].ending_lba) >= lba)
			return 0;
	}

	if (read_lba(state, lba, magic, sizeof(magic)) != sizeof(magic)) {
		set_bit(GD_PARTITION_MOVE_PENDING, &disk->state);
		return -EIO;
	}
	if (!memcmp(magic, GPT_MOVE_MAGIC, sizeof(magic))) {
		set_bit(GD_PARTITION_MOVE_PENDING, &disk->state);
		pr_warn("%s: GPT move interrupted, partition mappings withheld for recovery\n",
			disk->disk_name);
		return 1;
	}
	if (test_bit(GD_PARTITION_MOVE_PENDING, &disk->state)) {
		err = blkdev_issue_flush(disk->part0);
		if (err)
			return err;
		clear_bit(GD_PARTITION_MOVE_PENDING, &disk->state);
	}
	return 0;
}

/**
 * efi_partition - scan for GPT partitions
 * @state: disk parsed partitions
 *
 * Description: called from check.c, if the disk contains GPT
 * partitions, sets up partition entries in the kernel.
 *
 * If the first block on the disk is a legacy MBR,
 * it will get handled by msdos_partition().
 * If it's a Protective MBR, we'll handle it here.
 *
 * We do not create a Linux partition for GPT, but
 * only for the actual data partitions.
 * Returns:
 * -1 if unable to read the partition table
 *  0 if this isn't our partition table
 *  1 if successful
 *
 */
int efi_partition(struct parsed_partitions *state)
{
	gpt_header *gpt = NULL;
	gpt_entry *ptes = NULL;
	u32 i;
	unsigned ssz = queue_logical_block_size(state->disk->queue) / 512;
	int ret;

	ret = find_valid_gpt(state, &gpt, &ptes);
	if (ret <= 0)
		return ret;

	ret = gpt_move_probe(state, gpt, ptes);
	if (ret) {
		kfree(ptes);
		kfree(gpt);
		/* A recognized GPT with a pending move must stop other parsers. */
		if (ret > 0)
			seq_buf_puts(&state->pp_buf, "\n");
		return ret;
	}

	pr_debug("GUID Partition Table is valid!  Yea!\n");

	for (i = 0; i < le32_to_cpu(gpt->num_partition_entries) && i < state->limit-1; i++) {
		struct partition_meta_info *info;
		unsigned label_max;
		u64 start = le64_to_cpu(ptes[i].starting_lba);
		u64 size = le64_to_cpu(ptes[i].ending_lba) -
			   le64_to_cpu(ptes[i].starting_lba) + 1ULL;

		if (!is_pte_valid(&ptes[i], last_lba(state->disk)))
			continue;

		put_partition(state, i+1, start * ssz, size * ssz);

		/* If this is a RAID volume, tell md */
		if (!efi_guidcmp(ptes[i].partition_type_guid, PARTITION_LINUX_RAID_GUID))
			state->parts[i + 1].flags = ADDPART_FLAG_RAID;

		info = &state->parts[i + 1].info;
		efi_guid_to_str(&ptes[i].unique_partition_guid, info->uuid);

		/* Naively convert UTF16-LE to 7 bits. */
		label_max = min(ARRAY_SIZE(info->volname) - 1,
				ARRAY_SIZE(ptes[i].partition_name));
		utf16_le_to_7bit(ptes[i].partition_name, label_max, info->volname);
		state->parts[i + 1].has_info = true;
	}
	kfree(ptes);
	kfree(gpt);
	seq_buf_puts(&state->pp_buf, "\n");
	return 1;
}

struct gpt_resize_copy {
	gpt_header header;
	gpt_entry *entries;
	u64 start;
	u64 end;
	bool valid;
	bool hidden;
};

struct gpt_resize {
	struct block_device *whole;
	const char *partuuid;
	struct page *page;
	unsigned int block_size;
	unsigned int array_blocks;
	u64 last;
	u64 start;
	u64 new_start;
	u64 old_end;
	u64 new_end;
	u64 cover_start;
	u64 cover_end;
	u64 scratch_start;
	u64 scratch_end;
	u64 log_lba;
	u64 log_end;
	efi_guid_t move_type;
	unsigned int entry;
	bool both_ends;
	struct gpt_resize_copy primary, backup;
};

static int gpt_resize_io(struct gpt_resize *tx, u64 lba, blk_opf_t opf)
{
	struct bio *bio;
	int err;

	bio = bio_alloc(tx->whole, 1, opf, GFP_NOIO);
	bio->bi_iter.bi_sector = lba * (tx->block_size >> SECTOR_SHIFT);
	if (bio_add_page(bio, tx->page, tx->block_size, 0) != tx->block_size)
		err = -EIO;
	else
		err = submit_bio_wait(bio);
	bio_put(bio);
	return err;
}

static u64 gpt_resize_array_lba(struct gpt_resize *tx, bool backup)
{
	return backup ? tx->last - tx->array_blocks : 2;
}

static int gpt_resize_read(struct gpt_resize *tx, struct gpt_resize_copy *copy, bool backup)
{
	u64 header_lba = backup ? tx->last : 1;
	u64 other_lba = backup ? 1 : tx->last;
	u64 array_lba = gpt_resize_array_lba(tx, backup);
	void *block = page_address(tx->page);
	gpt_header *h = &copy->header;
	u64 first, last, start, end;
	u32 crc;
	unsigned int i;
	int err;

	err = gpt_resize_io(tx, header_lba, REQ_OP_READ);
	if (err)
		return err;
	memcpy(h, block, sizeof(*h));
	if (le64_to_cpu(h->signature) != GPT_HEADER_SIGNATURE)
		return 0;
	if (le32_to_cpu(h->header_size) < sizeof(*h) ||
	    le32_to_cpu(h->header_size) > tx->block_size)
		return 0;
	crc = le32_to_cpu(h->header_crc32);
	((gpt_header *)block)->header_crc32 = 0;
	if (efi_crc32(block, le32_to_cpu(h->header_size)) != crc)
		return 0;
	if (le32_to_cpu(h->header_size) != sizeof(*h) ||
	    le32_to_cpu(h->revision) != GPT_HEADER_REVISION_V1 ||
	    h->reserved1 || le64_to_cpu(h->my_lba) != header_lba ||
	    le64_to_cpu(h->alternate_lba) != other_lba ||
	    le64_to_cpu(h->partition_entry_lba) != array_lba ||
	    le32_to_cpu(h->num_partition_entries) != GPT_RESIZE_ENTRIES ||
	    le32_to_cpu(h->sizeof_partition_entry) != sizeof(gpt_entry))
		return -EOPNOTSUPP;
	first = le64_to_cpu(h->first_usable_lba);
	last = le64_to_cpu(h->last_usable_lba);
	if (first < 2 + tx->array_blocks || first > last ||
	    last >= gpt_resize_array_lba(tx, true))
		return 0;
	for (i = 0; i < tx->array_blocks; i++) {
		err = gpt_resize_io(tx, array_lba + i, REQ_OP_READ);
		if (err)
			return err;
		memcpy((u8 *)copy->entries + i * tx->block_size, block, tx->block_size);
	}
	if (efi_crc32(copy->entries, GPT_RESIZE_ARRAY_SIZE) !=
	    le32_to_cpu(h->partition_entry_array_crc32))
		return 0;

	if (tx->start < first || tx->old_end > last ||
	    tx->new_start < first || tx->new_end > last ||
	    (tx->scratch_start && (tx->scratch_start < first || tx->scratch_end > last)))
		return -EINVAL;

	/* A valid table outside the expected transaction is never repaired. */
	for (i = 0; i < GPT_RESIZE_ENTRIES; i++) {
		gpt_entry *ent = &copy->entries[i];

		if (!efi_guidcmp(ent->partition_type_guid, NULL_GUID)) {
			if (i != tx->entry)
				continue;
			if (!efi_guidcmp(tx->move_type, NULL_GUID))
				return -ESTALE;
			copy->hidden = true;
		}
		start = le64_to_cpu(ent->starting_lba);
		end = le64_to_cpu(ent->ending_lba);
		if (start < first || end > last || start > end)
			return -EUCLEAN;
		if (i == tx->entry) {
			char uuid[PARTITION_META_INFO_UUIDLTH];

			efi_guid_to_str(&ent->unique_partition_guid, uuid);
			if (strcmp(uuid, tx->partuuid))
				return -ESTALE;
			if (copy->hidden && start != tx->start)
				return -EUCLEAN;
			if (!copy->hidden && efi_guidcmp(tx->move_type, NULL_GUID) &&
			    efi_guidcmp(tx->move_type, ent->partition_type_guid))
				return -EUCLEAN;
			if ((start != tx->start || end != tx->old_end) &&
			    (start != tx->new_start || end != tx->new_end) &&
			    (!tx->both_ends || start != tx->cover_start ||
			     end != tx->cover_end) &&
			    (!tx->scratch_start || start != tx->scratch_start ||
			     end != tx->scratch_end))
				return -ESTALE;
			copy->start = start;
			copy->end = end;
		} else if ((tx->both_ends ? start <= tx->cover_end && end >= tx->cover_start :
			    (start <= tx->old_end && end >= tx->start) ||
			    (start <= tx->new_end && end >= tx->new_start)) ||
			   (tx->scratch_start && start <= tx->scratch_end &&
			    end >= tx->scratch_start) ||
			   (tx->log_lba && start <= tx->log_end && end >= tx->log_lba)) {
			return -EBUSY;
		}
	}
	copy->valid = true;
	return 0;
}

static int gpt_resize_prepare(struct gpt_resize *tx)
{
	struct gpt_resize_copy *p = &tx->primary, *b = &tx->backup;
	__le64 b_start, b_end;
	efi_guid_t b_type;
	int err;

	if (!tx->page)
		tx->page = alloc_page(GFP_KERNEL);
	p->entries = kmalloc(GPT_RESIZE_ARRAY_SIZE, GFP_KERNEL);
	b->entries = kmalloc(GPT_RESIZE_ARRAY_SIZE, GFP_KERNEL);
	if (!tx->page || !p->entries || !b->entries)
		return -ENOMEM;

	/* Resolve writes from a prior failed attempt before trusting a copy. */
	err = sync_blockdev(tx->whole);
	if (!err)
		err = blkdev_issue_flush(tx->whole);
	if (err)
		return err;
	err = gpt_resize_io(tx, 0, REQ_OP_READ);
	if (err)
		return err;
	if (is_pmbr_valid(page_address(tx->page), bdev_nr_sectors(tx->whole)) !=
	    GPT_MBR_PROTECTIVE)
		return -EOPNOTSUPP;

	err = gpt_resize_read(tx, p, false);
	if (!err)
		err = gpt_resize_read(tx, b, true);
	if (err)
		return err;
	if (!p->valid && !b->valid)
		return -EUCLEAN;
	if (!p->valid || !b->valid)
		return 0;

	/* An overlapping move never publishes the two overlapping layouts together. */
	if (tx->scratch_start &&
	    ((p->start == tx->start && b->start == tx->new_start) ||
	     (b->start == tx->start && p->start == tx->new_start)))
		return -EUCLEAN;

	if (memcmp(&p->header.disk_guid, &b->header.disk_guid, sizeof(efi_guid_t)) ||
	    p->header.first_usable_lba != b->header.first_usable_lba ||
	    p->header.last_usable_lba != b->header.last_usable_lba)
		return -EUCLEAN;
	b_type = b->entries[tx->entry].partition_type_guid;
	b_start = b->entries[tx->entry].starting_lba;
	b_end = b->entries[tx->entry].ending_lba;
	if (efi_guidcmp(tx->move_type, NULL_GUID))
		b->entries[tx->entry].partition_type_guid =
			p->entries[tx->entry].partition_type_guid;
	b->entries[tx->entry].starting_lba = p->entries[tx->entry].starting_lba;
	b->entries[tx->entry].ending_lba = p->entries[tx->entry].ending_lba;
	err = memcmp(p->entries, b->entries, GPT_RESIZE_ARRAY_SIZE) ? -EUCLEAN : 0;
	b->entries[tx->entry].partition_type_guid = b_type;
	b->entries[tx->entry].starting_lba = b_start;
	b->entries[tx->entry].ending_lba = b_end;
	return err;
}

static int gpt_resize_write(struct gpt_resize *tx, struct gpt_resize_copy *source,
			    bool backup, bool repair, u64 start, u64 end, bool hidden)
{
	u64 header_lba = backup ? tx->last : 1;
	u64 array_lba = gpt_resize_array_lba(tx, backup);
	struct gpt_resize_copy *dest = backup ? &tx->backup : &tx->primary;
	gpt_header header = source->header;
	void *block = page_address(tx->page);
	unsigned int n = tx->entry * sizeof(gpt_entry) / tx->block_size;
	unsigned int first = repair ? 0 : n, last = repair ? tx->array_blocks : n + 1;
	int err;

	if (efi_guidcmp(tx->move_type, NULL_GUID))
		source->entries[tx->entry].partition_type_guid = hidden ? NULL_GUID : tx->move_type;
	source->entries[tx->entry].starting_lba = cpu_to_le64(start);
	source->entries[tx->entry].ending_lba = cpu_to_le64(end);
	for (n = first; n < last; n++) {
		memcpy(block, (u8 *)source->entries + n * tx->block_size, tx->block_size);
		err = gpt_resize_io(tx, array_lba + n, REQ_OP_WRITE | REQ_SYNC);
		if (err)
			return err;
	}
	err = blkdev_issue_flush(tx->whole);
	if (err)
		return err;

	header.my_lba = cpu_to_le64(header_lba);
	header.alternate_lba = cpu_to_le64(backup ? 1 : tx->last);
	header.partition_entry_lba = cpu_to_le64(array_lba);
	header.partition_entry_array_crc32 =
		cpu_to_le32(efi_crc32(source->entries, GPT_RESIZE_ARRAY_SIZE));
	header.header_crc32 = 0;
	header.header_crc32 = cpu_to_le32(efi_crc32(&header, sizeof(header)));
	memset(block, 0, tx->block_size);
	memcpy(block, &header, sizeof(header));
	err = gpt_resize_io(tx, header_lba, REQ_OP_WRITE | REQ_SYNC);
	if (!err)
		err = blkdev_issue_flush(tx->whole);
	if (!err) {
		if (source != dest)
			memcpy(dest->entries, source->entries, GPT_RESIZE_ARRAY_SIZE);
		dest->header = header;
		dest->start = start;
		dest->end = end;
		dest->hidden = hidden;
		dest->valid = true;
	}
	return err;
}

static bool gpt_resize_matches(const struct gpt_resize_copy *copy, u64 start, u64 end,
			       bool hidden)
{
	return copy->valid && copy->start == start && copy->end == end && copy->hidden == hidden;
}

static int gpt_resize_publish(struct gpt_resize *tx, u64 start, u64 end, bool hidden)
{
	struct gpt_resize_copy *p = &tx->primary, *b = &tx->backup;
	int err;

	/* Never overwrite the only valid copy. */
	if (!p->valid && !gpt_resize_matches(b, start, end, hidden)) {
		err = gpt_resize_write(tx, b, false, true, b->start, b->end, b->hidden);
		if (err)
			return err;
	}
	if (!gpt_resize_matches(b, start, end, hidden)) {
		err = gpt_resize_write(tx, p, true, !b->valid, start, end, hidden);
		if (err)
			return err;
	}
	if (!gpt_resize_matches(p, start, end, hidden))
		return gpt_resize_write(tx, p->valid ? p : b, false, !p->valid, start, end, hidden);
	return 0;
}

static int gpt_resize_commit(struct gpt_resize *tx, u64 start, u64 end)
{
	return gpt_resize_publish(tx, start, end, false);
}

static int gpt_resize_claim(struct block_device *part, const struct gpt_resize *tx,
			    const struct fs_partition_change *req)
{
	struct gendisk *disk = part->bd_disk;
	u64 start, size;
	u64 scratch_start = tx->scratch_start * tx->block_size;
	u64 cover_start = tx->cover_start * tx->block_size;
	u64 cover_size = (tx->cover_end - tx->cover_start + 1) * tx->block_size;
	int err = -EBUSY;

	mutex_lock(&disk->open_mutex);
	if (!disk_live(disk)) {
		err = -ENXIO;
		goto out;
	}
	if (disk_openers(disk) != 1 || atomic_read(&part->bd_openers) != 1 ||
	    test_bit(GD_PARTITION_RESIZE, &disk->state) ||
	    test_bit(GD_PARTITION_MOVE_PENDING, &disk->state))
		goto out;
	start = (u64)get_start_sect(part) << SECTOR_SHIFT;
	size = bdev_nr_bytes(part);
	if ((start != req->old_start || size != req->old_size) &&
	    (start != req->new_start || size != req->new_size) &&
	    (!tx->both_ends || start != cover_start || size != cover_size) &&
	    (!scratch_start || start != scratch_start || size != req->old_size)) {
		err = -ESTALE;
		goto out;
	}
	if (tx->both_ends) {
		if (partition_overlaps(disk, cover_start >> SECTOR_SHIFT,
				       cover_size >> SECTOR_SHIFT, bdev_partno(part)))
			goto out;
	} else if ((req->old_start != req->new_start || req->new_size > req->old_size) &&
	    partition_overlaps(disk, req->new_start >> SECTOR_SHIFT, req->new_size >> SECTOR_SHIFT,
			       bdev_partno(part))) {
		goto out;
	}

	if (scratch_start &&
	    partition_overlaps(disk, scratch_start >> SECTOR_SHIFT, req->old_size >> SECTOR_SHIFT,
			       bdev_partno(part)))
		goto out;

	if (tx->log_lba &&
	    partition_overlaps(disk, tx->log_lba * (tx->block_size >> SECTOR_SHIFT),
			       (tx->block_size + GPT_MOVE_BATCH) >> SECTOR_SHIFT,
			       bdev_partno(part)))
		goto out;

	set_bit(GD_PARTITION_RESIZE, &disk->state);
	err = 0;
out:
	mutex_unlock(&disk->open_mutex);
	return err;
}

static int gpt_move_workspace(struct gpt_resize *tx, u64 workspace)
{
	u64 lba = gpt_move_log_lba(tx->block_size);
	u64 end = lba + GPT_MOVE_BATCH / tx->block_size;

	if (workspace != lba * tx->block_size ||
	    end >= gpt_resize_array_lba(tx, true) ||
	    tx->start <= end || tx->new_start <= end)
		return -EINVAL;
	tx->log_lba = lba;
	tx->log_end = end;
	return 0;
}

static int gpt_change_geometry(struct gpt_resize *tx, const struct fs_partition_change *req)
{
	struct block_device *whole = tx->whole;
	struct gendisk *disk = whole->bd_disk;
	u64 old_end, new_end, scratch_end;
	bool moving = req->old_start != req->new_start;
	bool resizing = req->old_size != req->new_size;
	bool journal = req->flags & FS_PARTITION_CHANGE_JOURNAL;
	bool overlap;

	tx->block_size = bdev_logical_block_size(whole);
	tx->array_blocks = GPT_RESIZE_ARRAY_SIZE / tx->block_size;
	tx->last = last_lba(disk);
	if (tx->block_size > PAGE_SIZE || tx->block_size > 4096 ||
	    bdev_is_zoned(whole) || disk->flags & GENHD_FL_REMOVABLE)
		return -EOPNOTSUPP;
	if (!req->old_size || !req->new_size ||
	    !IS_ALIGNED(req->old_start | req->new_start | req->old_size |
			req->new_size | req->scratch_start, tx->block_size) ||
	    check_add_overflow(req->old_start, req->old_size, &old_end) ||
	    check_add_overflow(req->new_start, req->new_size, &new_end) ||
	    max(old_end, new_end) > bdev_nr_bytes(whole) ||
	    tx->last <= 2 * tx->array_blocks + 2)
		return -EINVAL;
	overlap = moving && !resizing && req->old_start < new_end &&
		  req->new_start < old_end;
	if (overlap != !!req->scratch_start || (journal && !overlap))
		return -EINVAL;

	tx->start = div_u64(req->old_start, tx->block_size);
	tx->new_start = div_u64(req->new_start, tx->block_size);
	tx->old_end = div_u64(old_end, tx->block_size) - 1;
	tx->new_end = div_u64(new_end, tx->block_size) - 1;
	tx->both_ends = moving && resizing && new_end != old_end;
	tx->cover_start = min(tx->start, tx->new_start);
	tx->cover_end = max(tx->old_end, tx->new_end);
	if (journal)
		return gpt_move_workspace(tx, req->scratch_start);
	if (req->scratch_start) {
		if (check_add_overflow(req->scratch_start, req->old_size, &scratch_end) ||
		    scratch_end > bdev_nr_bytes(whole) ||
		    (req->scratch_start < old_end && req->old_start < scratch_end) ||
		    (req->scratch_start < new_end && req->new_start < scratch_end))
			return -EINVAL;
		tx->scratch_start = div_u64(req->scratch_start, tx->block_size);
		tx->scratch_end = div_u64(scratch_end, tx->block_size) - 1;
	}
	return 0;
}

static void gpt_resize_free(struct gpt_resize *tx)
{
	invalidate_bdev(tx->whole);
	kfree(tx->primary.entries);
	kfree(tx->backup.entries);
	if (tx->page)
		__free_page(tx->page);
}

static int gpt_move_finish(struct gpt_resize *tx, struct gpt_move_log *log)
{
	int err;

	if (log->done != log->blocks) {
		/* Older partition readers must not expose a partially copied FAT. */
		err = gpt_resize_publish(tx, tx->start, tx->old_end, true);
		if (err)
			return err;
	}
	err = gpt_move_copy(tx->whole, tx->log_lba, tx->page, log);
	if (!err)
		err = gpt_resize_commit(tx, tx->new_start, tx->new_end);
	if (!err)
		err = gpt_move_log_write(tx->whole, tx->log_lba, tx->page, NULL);
	if (!err)
		clear_bit(GD_PARTITION_MOVE_PENDING, &tx->whole->bd_disk->state);
	return err;
}

static int gpt_move_begin(struct gpt_resize *tx, struct super_block *sb, u64 new_start,
			  void **cookie, bool *publishing)
{
	struct partition_move_fixup fixups[GPT_MOVE_PATCHES] = {};
	struct gpt_move_log log = {};
	unsigned int i;
	int err;

	err = gpt_resize_io(tx, tx->log_lba, REQ_OP_READ);
	if (err)
		return err;
	if (memchr_inv(page_address(tx->page), 0, tx->block_size))
		return -EBUSY;

	err = sb->s_op->prepare_partition_move(sb, new_start, fixups, cookie);
	if (err)
		return err;

	memcpy(log.magic, GPT_MOVE_MAGIC, sizeof(log.magic));
	log.disk_guid = tx->primary.header.disk_guid;
	log.part_guid = tx->primary.entries[tx->entry].unique_partition_guid;
	tx->move_type = tx->primary.entries[tx->entry].partition_type_guid;
	log.part_type = tx->move_type;
	log.old_start = cpu_to_le64(tx->start);
	log.new_start = cpu_to_le64(tx->new_start);
	log.blocks = cpu_to_le64(tx->old_end - tx->start + 1);
	log.entry = cpu_to_le32(tx->entry);
	for (i = 0; i < GPT_MOVE_PATCHES; i++) {
		log.patch_offset[i] = cpu_to_le64(fixups[i].offset);
		log.patch_value[i] = fixups[i].value;
	}

	*publishing = true;
	set_bit(GD_PARTITION_MOVE_PENDING, &tx->whole->bd_disk->state);
	err = gpt_move_log_write(tx->whole, tx->log_lba, tx->page, &log);
	return err ?: gpt_move_finish(tx, &log);
}

static int gpt_stage_start_change(struct gpt_resize *tx, struct super_block *sb, u64 new_start,
				  bool front, void **cookie, bool *publishing)
{
	struct gpt_resize_copy *active = tx->primary.valid ? &tx->primary : &tx->backup;
	u64 mounted = div_u64((u64)get_start_sect(sb->s_bdev) << SECTOR_SHIFT, tx->block_size);
	u64 scratch = tx->scratch_start * tx->block_size;
	int err;

	if (active->start != mounted)
		return -ESTALE;

	if (front && tx->new_start < tx->start) {
		u64 grow_by = (tx->start - tx->new_start) * tx->block_size;

		if (mounted == tx->new_start)
			return 0;
		err = sb->s_op->stage_partition_front_grow(sb, tx->whole, new_start,
							  grow_by, cookie);
		*publishing = !err;
		return err;
	}

	if (front) {
		bool reuse_only;

		/*
		 * Both starts must resolve to the same filesystem once any
		 * valid GPT copy advertises the new start.
		 */
		reuse_only = gpt_resize_matches(&tx->primary, tx->new_start, tx->new_end, false) ||
			     gpt_resize_matches(&tx->backup, tx->new_start, tx->new_end, false);
		err = sb->s_op->stage_partition_front(sb, new_start, reuse_only, cookie);
		*publishing = !err && mounted != tx->new_start;
		return err;
	}

	err = sb->s_op->validate_partition_move(sb, new_start);
	if (!err && scratch)
		err = sb->s_op->validate_partition_move(sb, scratch);
	if (err)
		return err;

	/*
	 * Make both copies select the mounted filesystem before overwriting
	 * any sectors at the destination. If already at the destination,
	 * just reconcile the GPT copies and keep the mounted data.
	 */
	err = gpt_resize_commit(tx, active->start, active->end);
	if (err || active->start == tx->new_start)
		return err;

	if (tx->log_lba)
		return gpt_move_begin(tx, sb, new_start, cookie, publishing);

	if (!scratch || mounted == tx->scratch_start) {
		err = sb->s_op->stage_partition_move(sb, tx->whole, new_start, cookie);
		*publishing = !err;
		return err;
	}

	err = sb->s_op->stage_partition_move(sb, tx->whole, scratch, cookie);
	if (err)
		return err;

	/*
	 * Keep the original mount quiescent from this point on. Once
	 * both GPTs point at scratch, copying to the destination can
	 * overwrite the original extent.
	 */
	*publishing = true;
	err = gpt_resize_commit(tx, tx->scratch_start, tx->scratch_end);
	if (err)
		return err;
	return sb->s_op->copy_partition_move(sb, tx->whole, scratch, new_start, *cookie);
}

static int gpt_set_live_geometry(struct block_device *part, u64 start, u64 size,
				 bool *changed, bool *rebased)
{
	struct gendisk *disk = part->bd_disk;
	int err = 0;

	mutex_lock(&disk->open_mutex);
	if (!disk_live(disk)) {
		err = -ENXIO;
	} else {
		if (bdev_nr_bytes(part) != size) {
			bdev_set_nr_sectors(part, size >> SECTOR_SHIFT);
			*changed = true;
		}
		if (get_start_sect(part) != start >> SECTOR_SHIFT) {
			WRITE_ONCE(part->bd_start_sect, start >> SECTOR_SHIFT);
			*rebased = true;
			*changed = true;
		}
	}
	mutex_unlock(&disk->open_mutex);
	return err;
}

static int gpt_resize_both_ends(struct gpt_resize *tx, struct super_block *sb,
				const struct fs_partition_change *req, bool *changed,
				void **cover_cookie, void **resize_cookie)
{
	struct gpt_resize_copy *active = tx->primary.valid ? &tx->primary : &tx->backup;
	struct block_device *part = sb->s_bdev;
	u64 cover_start = tx->cover_start * tx->block_size;
	u64 cover_size = (tx->cover_end - tx->cover_start + 1) * tx->block_size;
	enum partition_resize_phase phase;
	bool final_published, publishing = false, rebased = false;
	int err = 0;

	if (active->start * tx->block_size != (u64)get_start_sect(part) << SECTOR_SHIFT ||
	    (active->end - active->start + 1) * tx->block_size != bdev_nr_bytes(part))
		return -ESTALE;

	/* A narrowed copy can only be published after the FAT cutover. */
	final_published = (tx->cover_start != tx->new_start || tx->cover_end != tx->new_end) &&
			  (gpt_resize_matches(&tx->primary, tx->new_start, tx->new_end, false) ||
			   gpt_resize_matches(&tx->backup, tx->new_start, tx->new_end, false));

	down_read(&sb->s_umount);
	if (sb_rdonly(sb) || bdev_read_only(part) || bdev_read_only(tx->whole))
		err = -EROFS;
	else
		err = sync_filesystem(sb);
	if (!err)
		err = blkdev_issue_flush(part);
	if (err || final_published)
		goto resize;

	/* Both tables must cover the FAT staging area before its cutover. */
	if (active->start != tx->cover_start || active->end != tx->cover_end)
		err = sb->s_op->resize_partition_both(sb, req, PARTITION_RESIZE_CHECK, NULL);
	if (!err && active->start != tx->cover_start)
		err = sb->s_op->stage_partition_front_grow(sb, tx->whole, cover_start,
							   req->old_start - cover_start,
							   cover_cookie);
	if (!err) {
		publishing = true;
		err = gpt_resize_commit(tx, tx->cover_start, tx->cover_end);
	}
	up_read(&sb->s_umount);
	if (!err)
		err = gpt_set_live_geometry(part, cover_start, cover_size, changed, &rebased);
	sb->s_op->finish_partition_move(sb, *cover_cookie, rebased, publishing && err);
	if (err)
		return err;

	down_read(&sb->s_umount);
	if (sb_rdonly(sb) || bdev_read_only(part) || bdev_read_only(tx->whole))
		err = -EROFS;
resize:
	rebased = false;
	publishing = false;
	phase = final_published ? PARTITION_RESIZE_VERIFY : PARTITION_RESIZE_APPLY;
	if (!err)
		err = sb->s_op->resize_partition_both(sb, req, phase, resize_cookie);
	if (!err) {
		publishing = true;
		err = gpt_resize_commit(tx, tx->new_start, tx->new_end);
	}
	up_read(&sb->s_umount);
	if (!err)
		err = gpt_set_live_geometry(part, req->new_start, req->new_size, changed, &rebased);
	sb->s_op->finish_partition_move(sb, *resize_cookie, rebased, publishing && err);
	return err;
}

static int bdev_gpt_change_mounted(struct file *file, const struct fs_partition_change *req)
{
	struct super_block *sb = file_inode(file)->i_sb;
	struct block_device *part = sb->s_bdev;
	struct gendisk *disk;
	struct gpt_resize tx = {};
	u64 new_start = req->new_start, new_size = req->new_size;
	void *cookie = NULL;
	void *grow_cookie = NULL;
	unsigned int nofs;
	int err, thaw_err;
	bool moving = req->old_start != new_start;
	bool front = moving && req->old_size != new_size;
	bool front_grow = front && req->old_size < new_size;
	bool growing = !moving && req->old_size < new_size;
	bool changed = false, rebased = false, publishing = false;

	if (!part || !bdev_is_partition(part) || !part->bd_meta_info ||
	    sb->s_op->freeze_super || sb->s_op->thaw_super)
		return -EOPNOTSUPP;
	if (moving && !sb->s_op->finish_partition_move)
		return -EOPNOTSUPP;
	if (moving && !front &&
	    (!sb->s_op->validate_partition_move || !sb->s_op->stage_partition_move))
		return -EOPNOTSUPP;
	if (growing && !sb->s_op->grow_partition)
		return -EOPNOTSUPP;
	if (!moving && !growing && !sb->s_op->shrink_partition)
		return -EOPNOTSUPP;
	disk = part->bd_disk;
	tx.whole = bdev_whole(part);
	tx.partuuid = part->bd_meta_info->uuid;
	tx.entry = bdev_partno(part) - 1;
	if (tx.entry >= GPT_RESIZE_ENTRIES)
		return -EOPNOTSUPP;
	err = gpt_change_geometry(&tx, req);
	if (err)
		return err;
	if (tx.both_ends) {
		if (!sb->s_op->resize_partition_both ||
		    (tx.cover_start != tx.start && !sb->s_op->stage_partition_front_grow))
			return -EOPNOTSUPP;
	} else if (front_grow) {
		if (!sb->s_op->stage_partition_front_grow ||
		    !sb->s_op->complete_partition_front_grow)
			return -EOPNOTSUPP;
	} else if (front && !sb->s_op->stage_partition_front) {
		return -EOPNOTSUPP;
	}
	if (tx.log_lba && !sb->s_op->prepare_partition_move)
		return -EOPNOTSUPP;
	if (tx.scratch_start && !sb->s_op->copy_partition_move)
		return -EOPNOTSUPP;

	err = mnt_get_write_access(file->f_path.mnt);
	if (err)
		return err;
	err = gpt_resize_claim(part, &tx, req);
	if (err)
		goto out_access;
	err = gpt_resize_prepare(&tx);
	if (err)
		goto out_claim;

	nofs = memalloc_nofs_save();
	err = freeze_super(sb, FREEZE_HOLDER_KERNEL | FREEZE_EXCL, &tx);
	if (err)
		goto out_nofs;
	if (tx.both_ends) {
		err = gpt_resize_both_ends(&tx, sb, req, &changed, &cookie, &grow_cookie);
		goto thaw;
	}
	down_read(&sb->s_umount);
	if (sb_rdonly(sb) || bdev_read_only(part) || bdev_read_only(tx.whole)) {
		err = -EROFS;
	} else {
		err = sync_filesystem(sb);
		if (!err)
			err = blkdev_issue_flush(part);
		if (!err) {
			if (moving)
				err = gpt_stage_start_change(&tx, sb, new_start, front,
							     &cookie, &publishing);
			else if (growing)
				err = sb->s_op->grow_partition(sb, new_size, true, &cookie);
			else
				err = sb->s_op->shrink_partition(sb, new_size, &cookie);
		}
		if (!err)
			err = gpt_resize_commit(&tx, tx.new_start, tx.new_end);
	}
	up_read(&sb->s_umount);
	if (!err)
		err = gpt_set_live_geometry(part, new_start, new_size, &changed, &rebased);
	if (moving)
		sb->s_op->finish_partition_move(sb, cookie, rebased, publishing && err);
	if (!err && (growing || front_grow)) {
		/* The live device and both GPT copies now cover the added space. */
		down_read(&sb->s_umount);
		if (sb_rdonly(sb) || bdev_read_only(part) || bdev_read_only(tx.whole))
			err = -EROFS;
		else if (front_grow)
			err = sb->s_op->complete_partition_front_grow(sb, new_size - req->old_size,
								     &grow_cookie);
		else
			err = sb->s_op->grow_partition(sb, new_size, false, &cookie);
		up_read(&sb->s_umount);
	}
thaw:
	thaw_err = thaw_super(sb, FREEZE_HOLDER_KERNEL | FREEZE_EXCL, &tx);
	if (!err)
		err = thaw_err;
	if (sb->s_op->stage_partition_done) {
		sb->s_op->stage_partition_done(sb, cookie);
		if (grow_cookie)
			sb->s_op->stage_partition_done(sb, grow_cookie);
	}
out_nofs:
	memalloc_nofs_restore(nofs);
out_claim:
	gpt_resize_free(&tx);
	mutex_lock(&disk->open_mutex);
	clear_bit(GD_PARTITION_RESIZE, &disk->state);
	mutex_unlock(&disk->open_mutex);
	if (changed)
		kobject_uevent(&part->bd_device.kobj, KOBJ_CHANGE);
out_access:
	mnt_put_write_access(file->f_path.mnt);
	return err;
}

static int bdev_gpt_move_recover(struct file *file, const struct fs_partition_change *req)
{
	struct block_device *whole = file_bdev(file);
	struct gendisk *disk = whole->bd_disk;
	struct gpt_resize tx = { .whole = whole };
	struct gpt_resize_copy *active;
	struct gpt_move_log log;
	struct page *log_page;
	char uuid[PARTITION_META_INFO_UUIDLTH];
	u64 blocks;
	int err;

	if (bdev_is_partition(whole) || !(file->f_mode & FMODE_WRITE) ||
	    !(file_to_blk_mode(file) & BLK_OPEN_EXCL))
		return -EINVAL;
	if (bdev_read_only(whole))
		return -EROFS;
	err = gpt_change_geometry(&tx, req);
	if (err)
		return err;
	blocks = tx.old_end - tx.start + 1;

	mutex_lock(&disk->open_mutex);
	if (!disk_live(disk)) {
		err = -ENXIO;
		goto unlock;
	}
	if (disk_openers(disk) != 1 || test_bit(GD_PARTITION_RESIZE, &disk->state)) {
		err = -EBUSY;
		goto unlock;
	}
	set_bit(GD_PARTITION_RESIZE, &disk->state);
	mutex_unlock(&disk->open_mutex);

	log_page = alloc_page(GFP_KERNEL);
	if (!log_page) {
		err = -ENOMEM;
		goto out;
	}
	tx.page = log_page;
	err = sync_blockdev(whole);
	if (!err)
		err = blkdev_issue_flush(whole);
	if (!err)
		err = gpt_resize_io(&tx, tx.log_lba, REQ_OP_READ);
	if (err)
		goto out;
	memcpy(&log, page_address(log_page), sizeof(log));
	if (memcmp(log.magic, GPT_MOVE_MAGIC, sizeof(log.magic))) {
		err = -ENODATA;
		goto out;
	}
	set_bit(GD_PARTITION_MOVE_PENDING, &disk->state);
	if (!gpt_move_log_valid(&log, tx.block_size) ||
	    !efi_guidcmp(log.part_type, NULL_GUID) ||
	    le32_to_cpu(log.entry) >= GPT_RESIZE_ENTRIES) {
		err = -EUCLEAN;
		goto out;
	}
	if (le64_to_cpu(log.old_start) != tx.start ||
	    le64_to_cpu(log.new_start) != tx.new_start ||
	    le64_to_cpu(log.blocks) != blocks) {
		err = -ESTALE;
		goto out;
	}
	tx.entry = le32_to_cpu(log.entry);
	tx.move_type = log.part_type;
	efi_guid_to_str(&log.part_guid, uuid);
	tx.partuuid = uuid;

	err = gpt_resize_prepare(&tx);
	if (err)
		goto out;
	active = tx.primary.valid ? &tx.primary : &tx.backup;
	if (efi_guidcmp(active->header.disk_guid, log.disk_guid) ||
	    (le64_to_cpu(log.done) != blocks &&
	     ((tx.primary.valid && tx.primary.start != tx.start) ||
	      (tx.backup.valid && tx.backup.start != tx.start)))) {
		err = -EUCLEAN;
		goto out;
	}
	err = gpt_move_finish(&tx, &log);
out:
	gpt_resize_free(&tx);
	mutex_lock(&disk->open_mutex);
	clear_bit(GD_PARTITION_RESIZE, &disk->state);
	if (!err)
		err = bdev_disk_changed(disk, false);
unlock:
	mutex_unlock(&disk->open_mutex);
	return err;
}

int bdev_gpt_change_partition(struct file *file, const struct fs_partition_change *req)
{
	bool recover = req->flags & FS_PARTITION_CHANGE_RECOVER;
	bool block_file = file->f_op == &def_blk_fops;

	if (req->flags & ~(FS_PARTITION_CHANGE_JOURNAL | FS_PARTITION_CHANGE_RECOVER))
		return -EINVAL;
	if (recover != block_file)
		return -EINVAL;
	if (recover) {
		if (!(req->flags & FS_PARTITION_CHANGE_JOURNAL))
			return -EINVAL;
		return bdev_gpt_move_recover(file, req);
	}
	return bdev_gpt_change_mounted(file, req);
}
