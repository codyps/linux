.. SPDX-License-Identifier: GPL-2.0

Coordinated GPT partition changes
=================================

Request format
--------------

``FS_IOC_CHANGE_PARTITION`` takes a pointer to ``struct
fs_partition_change`` on a descriptor for the mounted filesystem.
It requires ``CAP_SYS_ADMIN`` and a writable mount. FAT32 VFAT
supports growing, shrinking and moving a mounted GPT partition.

Supply the original start and length in ``old_start`` and
``old_size``. Specify the desired start and length in ``new_start``
and ``new_size``. Starts are byte offsets on the whole disk. All
offsets and lengths must be aligned to the disk's logical sector
size, and both lengths must be nonzero. The geometry selects the
operation:

* A fixed start and a smaller length shrink the partition from the end.
* A fixed start and a larger length grow the partition from the end.
* A smaller length and a fixed end shrink the partition from the front.
  Set ``new_start`` to ``old_start + old_size - new_size``.
* A larger length and a fixed end grow the partition from the front.
  Set ``new_start`` to ``old_start - (new_size - old_size)``.
* Different starts, ends and lengths resize both ends in one request.
* A different start and the same length move the partition.
* Identical geometry verifies or repairs the GPT copies at that geometry.

Set ``scratch_start`` to zero for grows, shrinks, nonoverlapping moves and
identical geometry. An overlapping move requires a workspace at
``scratch_start``. A zero ``flags`` value selects normal mounted
operation, including overlapping moves that use a partition-sized
workspace. ``FS_PARTITION_CHANGE_JOURNAL`` selects the bounded
workspace for an overlapping move. ``FS_PARTITION_CHANGE_RECOVER``
is used with the journal flag for recovery on an exclusive whole
disk descriptor.

The kernel verifies the live partition and on-disk entry, including
the partition UUID. Stale geometry returns ``ESTALE``. The partition
number, type, attributes, name and UUID are preserved.

The disk must have a protective MBR and use the standard GPT header and
128-entry layout, with arrays immediately after the primary header and
before the backup header. The mounted partition must be the only open
block device on that disk. Additional partition or raw disk descriptors,
even read-only ones, cause the request to return ``EBUSY``. The kernel
blocks new block device opens and partition edits during the transaction.
Removable and zoned disks are outside this implementation.
Keep other paths to the same storage quiescent for the duration of the
operation, including a loop device's backing file.

Shrinking from the end
----------------------

The filesystem is frozen while FAT32 relocates allocated tail clusters
and commits the smaller filesystem geometry. After that geometry is
durable, the kernel updates the GPT backup array and header, then the
primary array and header.
Each header is published after the corresponding array is durable.
The kernel then updates the live partition geometry and thaws the
filesystem. The kernel can detect a valid backup GPT behind a protective
MBR if the primary copy was interrupted.

Recovery after shrinking from the end
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

An I/O error can leave a smaller filesystem inside the original live
partition. After power loss either the old or the new partition length
may be discovered. The filesystem fits within both once the GPT update
begins. An interrupted table write can also leave one invalid GPT copy.
Retry with the original request to reconcile both copies. The kernel
preserves the only valid GPT copy while repairing the other one. If FAT32
reported an uncertain filesystem write, unmount and reopen the
partition before retrying so the filesystem can verify its on-disk
geometry and replay any pending cluster move.

Use ``BLKGETSIZE64`` on the partition device to query its current length.
The on-disk FAT boot sector reports the filesystem length after reopening.

Do not allocate the space removed from the partition until the operation
has succeeded. The recovery guarantees assume atomic logical sector
writes and successful flushes that make the preceding writes durable.
The fault selftests use GPT images with a neighboring partition and
check the table copies, the recovered filesystem, the live partition
size, and the neighbor's preserved data.

Growing from the end
--------------------

Keep the partition start fixed and set ``scratch_start`` and ``flags``
to zero. The requested end must lie in usable GPT space clear of
other partitions. FAT32 can enlarge its FAT tables when the requested
size exceeds their capacity, subject to the staging-space requirements
described in :doc:`../filesystems/vfat`.

While the filesystem is frozen, the kernel checks whether FAT32 can
grow, then updates and flushes the backup and primary GPT copies.
Once both copies are durable, the kernel increases the live partition
length and grows the filesystem into the new space.

If GPT publication fails, the filesystem retains its original size.
If FAT32 growth fails after publication, the larger partition stays
in place and can hold either filesystem size. Retry with the original
request to reconcile both GPT copies and finish growing FAT32. Reopen
the volume first if the filesystem boot sector update was uncertain.
If a FAT-table growth record was published, reopening the enlarged
partition writable completes FAT32 recovery before the retry.
The same sector-atomic write and flush assumptions apply to growth.

Growing from the front
----------------------

Set ``flags`` and ``scratch_start`` to zero. The added prefix must be free
of other partitions and inside the usable GPT range. The added length
must be aligned to the FAT32 cluster size.

The kernel writes a ``FATGPG01`` locator at the earlier start and flushes
it before publishing the larger partition in GPT. The locator has the
same fields as ``FATGPT01`` and points forward to the old FAT32 boot sector
through the enlarged partition. While the GPT copies may select either
start, both still open the same filesystem.

After both GPT copies are durable, the kernel rebases the live
partition and grows FAT32 into the prefix. Front growth keeps the
filesystem end fixed as well as the partition end. It uses the
staging space and recovery protocol described in :doc:`../filesystems/vfat`.

An error can leave the larger partition active with its locator still
pointing to the original filesystem. Reopen the partition and repeat the
original request. The kernel preserves changes made through the locator
and finishes any published FAT32 growth record on a writable mount.

Shrinking from the front
------------------------

FAT32 prepares the smaller filesystem at the new start, moving
allocated clusters as needed and writing ordinary boot sectors there.
The amount removed must be a multiple of the FAT cluster size and
large enough for the two metadata regions to be disjoint. The remaining
filesystem must still qualify as FAT32 and have room for the relocated
clusters and directory copies.

FAT32 flushes the smaller layout, then writes and flushes a locator at
the old partition start. With the original GPT geometry, a kernel that
supports this locator can mount the smaller filesystem through it.
With the new GPT geometry, the filesystem is mounted directly. Both
placements use the same filesystem data once GPT publication begins.
The kernel updates GPT backup first, then changes both the start and
length of the live partition. Open files and mappings continue to
refer to the same files.

An I/O error during locator or GPT publication fences the mount when
the result is uncertain. Unmount, rescan, and reopen the partition
before retrying. Pass the same request on retry.
If the smaller filesystem has already been published, the kernel
reuses it and completes the GPT updates. Keep the removed prefix and
the partition layout intact until the operation or its retry succeeds.

Resizing both ends
------------------

Set ``flags`` and ``scratch_start`` to zero. The smallest extent covering
both the old and requested ranges must be inside the usable GPT space
and free of other partitions. The start change must be aligned to the
FAT32 cluster size. FAT32 can use fragmented staging space inside
the requested volume and reserves space for its recovery map as
described in :doc:`../filesystems/vfat`.

While the filesystem is frozen, the kernel first publishes the covering
extent in both GPT copies. If the covering start is earlier than the
original start, the kernel first writes a ``FATGPG01`` locator there that
points to the old FAT32 boot sector. FAT32 then stages the requested
layout and switches to it in a single cutover. Once the layout is
durable, the kernel publishes the requested range in GPT and updates
the live partition. When the covering start precedes the final start,
a ``FATGPT01`` locator lets either GPT geometry open the same files
during publication of the final bounds.

An interruption can leave the original, covering or requested extent
in GPT. The covering extent can contain either the original or
requested filesystem geometry. Unmount, rescan and reopen the
partition writable, then repeat the original request to finish the
resize and reconcile the table copies. A writable mount completes any
pending FAT32 resize record, and a retry reuses the requested layout if
it is already active. Keep the covering range reserved until the
request succeeds. Recovery assumes atomic logical sector writes and
durable flushes, as for the other operations.

Nonoverlapping moves
--------------------

The source and destination must be disjoint, within both GPT usable
ranges, and clear of every other live or on-disk partition.

The FAT32 VFAT backend also requires both offsets to be aligned to the
FAT logical sector size. It updates the hidden-sector field in the
destination boot sectors. The filesystem must start at sector zero of
its partition and use mirrored FATs. The backend copies the reserved
area, FATs and allocated data with the filesystem frozen. The destination
must be available for overwriting. Free space and bad clusters are skipped,
and the old sectors are left in place. Existing file descriptors and
mappings continue to refer to the same files after a successful move.

The destination becomes selectable only after its filesystem is durable.
The kernel updates both GPT copies, then changes the start of the mounted
partition before resuming access. If an I/O error interrupts publication,
the kernel fences the mount. Unmount it and rescan the disk before
reopening the partition. The scan must be able to read the primary GPT
and prefers it when valid. Before exposing an alternate-only GPT it
flushes the disk so a subsequent power loss cannot restore the older
primary table.

Retry with the original request after reopening. If the mounted partition
is at the old start, the kernel first reconciles both GPT copies to that
start, then stages a fresh copy of the mounted filesystem. If the mounted
partition is already at the destination, it repairs the GPT copies without
recopying the filesystem. Wait for a successful move or retry before
reusing either extent. Query the active offset using the partition
device's ``start`` sysfs attribute, which reports units of 512 bytes.

Overlapping moves
-----------------

With zero flags, supply the byte offset of an unpartitioned extent
on the same disk in ``scratch_start``. The scratch extent must fit
``old_size`` bytes, be disjoint from both the source and destination,
and be available for overwriting.

The kernel freezes the filesystem, copies it to scratch and flushes
that copy. It then publishes the scratch offset in both GPTs. Only
after both tables are durable can the final copy overwrite sectors in
the original extent. Once the destination and both GPTs are durable,
the kernel switches the existing partition device directly to the
destination and resumes the filesystem at the same size.

If the operation is interrupted, the partition may reopen at the
original, scratch or final offset. A kernel that encounters an
uncertain GPT publication or an error during the second copy fences
the original mount. Unmount, rescan the disk, and reopen the partition
before retrying. Pass the same original request, including the scratch
offset. The retry uses whichever copy was mounted, so it retains any
writes made after reopening. Keep all three extents reserved until
a successful move or retry. The scratch copy may contain filesystem
data after the move.

Journaled overlapping moves
---------------------------

Set ``FS_PARTITION_CHANGE_JOURNAL`` to use a fixed-size workspace. The partition length stays the same.
Give the byte offset immediately after the primary GPT entry array
in ``scratch_start``. For the supported GPT layout that is
``2 * logical_sector_size + 16384``. Reserve one disk logical block
for the journal and another 128 KiB for redo data. The entire
workspace must be outside every partition and outside the source
and destination. Its first logical block must be zero when starting
a move. The remaining workspace must be available for overwriting.

The kernel freezes FAT32 and persists the intent before hiding the
affected entry in both GPTs. It copies the partition in the direction
that keeps unprocessed data intact, with a durable checkpoint for
each batch. If a batch could overwrite part of its own input, the
kernel persists that batch in the redo area before writing it to
the destination. It adjusts the hidden-sector fields in the FAT boot
sectors, restores the entry at the new offset in both GPTs, and
clears the journal before switching the mounted partition device.
The device and open files remain usable after successful cutover.

After a failure with an active journal, this kernel withholds the
disk's partition mappings. Unmount the fenced filesystem if it is
still mounted, then open the whole disk with ``O_RDWR | O_EXCL``.
Issue ``FS_IOC_CHANGE_PARTITION`` on that descriptor with the original
request, adding ``FS_PARTITION_CHANGE_RECOVER`` alongside
``FS_PARTITION_CHANGE_JOURNAL``. Recovery resumes the copy and rescans
the disk when complete. If recovery
returns ``ENODATA``, rescan and check the partition geometry. This
can occur when an interrupted write left the journal absent or
when cutover and journal clearing already finished.

Keep the workspace and both extents reserved until the ioctl or
recovery succeeds. The recovery protocol assumes atomic disk logical
block writes and flushes that make earlier writes durable. The redo
area can retain filesystem data.
