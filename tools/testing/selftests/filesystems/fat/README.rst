.. SPDX-License-Identifier: GPL-2.0-only

FAT shrink tests
================

Build the kernel with the options in ``config`` and install its UAPI headers,
then build this directory with ``make``. Run ``shrink`` and ``shrink_fault``
as root on that kernel. Both need dosfstools and an unused loop device;
``shrink_fault`` also needs an unused NBD device. Load the loop, NBD, and VFAT
modules first if they are not built in. No existing export is disconnected.

``shrink`` checks the ioctl's successful and rejected operations, concurrent
writes, preallocation, unlinked files, and remounting a shortened image.
The growth test expands a mounted volume within its existing FATs and
verifies that a live file can use a newly addressable cluster.
It also checks relocation through live descriptors, mmap, moved directories
and directory continuation clusters, the root directory, and raw-device cache
aliases. It covers shared and private mmap, direct and partial reads, legacy
directory-listing ioctls, concurrent reads/listings into FAT-backed mmap buffers,
and insufficient evacuation space.

``shrink_fault`` runs a local NBD server over a socket pair. Each request's
data enters a private RAM cache. Only explicit persistence operations modify
the backing image. The server either writes through or persists dirty sectors
during FLUSH, in forward or reverse order. Each successful FLUSH guarantees
all preceding writes are durable. Disconnecting never flushes the cache.

The tests first trace a successful shrink, then repeat it with:

* EIO on every write and every flush, both before and after persistence;
* power loss after every sector persistence operation and flush boundary,
  including interruption in the middle of a flush.

Relocation variants place a file head, two consecutive chain clusters, a
directory containing a nested directory, or the root in the tail. They run
the same fault matrix during cluster copying, redo publication, pointer
updates, freeing the source, clearing redo, and committing the smaller size.
File, directory, and root cases additionally test immediate power loss after
a returned EIO and errors that persist through the driver's retry attempt.

After an EIO, the tests create and sync another file before disconnecting, to
check that error cleanup thaws writes and later FSInfo writeback stays safe.
After power loss, the server exits immediately without replying or flushing.
The remaining image is mounted through a fresh loop device with ``usefree``.
If redo remains pending, the test first requires a read-only mount to fail
with ``EROFS``, then mounts writable to perform recovery before inspecting
allocation or running fsck. Persistent I/O errors need not leave the original
mount writable; its replacement must recover without exposing stale mappings.
The tests verify the original data, compare reported free space with a direct
FAT scan, retry the shrink, shorten the image, and require a read-only fsck to
find no structural inconsistencies. Before fsck they acknowledge the simulated
unclean shutdown by clearing only the primary boot sector's dirty mount bit;
allocation and geometry metadata are never repaired by the test.

The functional defrag tests use FIEMAP and GETFSMAP to select and verify
destinations for the move ioctl. They check pagination, count-only queries,
invalid and occupied destinations, a live mmap, and a full 64-cluster batch
with 4096-byte logical sectors.

The NBD defrag variants move two file clusters, either at the head or in
the interior of the chain. They cover volatile caches in both flush orders
and write-through storage. After each fault the test reopens the volume,
checks every byte and the recovered extent locations, retries the remaining
suffix, verifies the volume size, and runs a read-only fsck.

Front shrink tests cover live mappings and directory lookups after cutover,
mounting through the old start, and mounting the newly offset slice as
ordinary FAT32. The NBD variants test both overlapping allocated clusters
and a free staging area. They inject errors at each flush and sample writes
and persistence points in the staged FAT copies and around locator
publication. The simulated durable image uses the host page cache for these
larger tests. This cache survives failure of the NBD server. Recovery checks
the expected active start and all test data, retries from the original
geometry when needed, and runs read-only fsck on the rebased slice. A
same-device remount test checks that a locator visible after a failed flush
becomes durable before the volume can resume writes.

Whole-volume move tests check stable capacity, free cluster counts, live
descriptors, mmap, and file extent offsets across a round trip. They also
test rebasing, disjoint-range checks, and 4096-byte logical sectors. The
NBD tests move to a nonzero offset or back to zero with an existing
locator. They inject write and flush errors and simulate power cuts, verify
the selected layout and file contents on remount, and run read-only fsck
on the standalone destination. The same-device test also injects another
flush error during the read-only to writable remount at zero.

These are deterministic simulated power failures. The model assumes atomic
512-byte sectors and truthful successful flushes; torn sectors, controller
firmware failures, and actual electrical power interruption are outside it.
Expected block I/O errors and unclean-shutdown warnings appear in kernel logs.

Individual cases can be selected with the kselftest harness, for example::

    ./shrink_fault -r shrink_fault.volatile_cache.write_errors
    ./shrink_fault -r shrink_fault.reverse_flush.power_loss
    ./shrink_fault -r shrink_fault.move_directory.power_loss
    ./shrink_fault -r shrink_fault.move_root.persistent_errors

The GPT variants use a partition-scanning loop device layered over the
faulting NBD disk. They move a file cluster into the tail before the
coordinated shrink, inject errors throughout the filesystem and GPT writes,
and rescan the remaining disk through a fresh loop device. The checks
cover the primary and backup GPT CRCs, live partition size, file contents,
a clean ``fsck.fat -n``, and the unchanged neighboring partition.

Growth variants initialize nonzero entries beyond the old FAT32 limit.
After each injected error or power cut, they verify that every recovered
filesystem fits on its device, that the exposed FAT entries are initialized
in both copies, and that the original request can finish or be repeated.
GPT growth tests also check both partition tables and the live partition size.

The FAT-table growth variants select a new size beyond the original FAT
capacity. Fault tests sample the staging and installation writes, exercise
the writes and persistence points around selector publication and final
cutover, and inject errors at every flush. A replay test interrupts the
initial installation and the first recovery attempt on the same device.
The tests verify recovered file contents, geometry and free-space counts,
and use read-only fsck after retry. GPT variants also verify that both
partition tables were expanded before a FAT growth record can be active.

Front-growth variants keep the right boundary fixed. They exercise a
nonzero FAT32 start within a device and a GPT partition that expands
backward into a free prefix. Fault tests cover the locator, GPT copies,
the FAT32 recovery record and final boot publication. A recovered
volume is written before repeating the request to check that the
retry preserves those writes.
