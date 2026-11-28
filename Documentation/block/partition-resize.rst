.. SPDX-License-Identifier: GPL-2.0

Coordinated GPT partition changes
=================================

Request format
--------------

``FS_IOC_CHANGE_PARTITION`` takes a pointer to ``struct
fs_partition_change`` on a descriptor for the mounted filesystem.
It requires ``CAP_SYS_ADMIN`` and a writable mount. FAT32 VFAT
supports shrinking a mounted GPT partition from the end.

Supply the original start and length in ``old_start`` and
``old_size``. Specify the desired start and length in ``new_start``
and ``new_size``. Starts are byte offsets on the whole disk. All
offsets and lengths must be aligned to the disk's logical sector
size, and both lengths must be nonzero. The geometry selects the
operation:

* A fixed start and a smaller length shrink the partition from the end.
* Identical geometry verifies or repairs the GPT copies at that geometry.

Keep the start fixed. Set ``scratch_start`` and ``flags`` to zero.

The kernel verifies the live partition and on-disk entry, including
the partition UUID. Stale geometry returns ``ESTALE``. Growth is
unsupported. The partition number, type, attributes, name and UUID
are preserved.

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
