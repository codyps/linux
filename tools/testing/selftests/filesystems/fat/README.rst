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

``shrink_fault`` runs a local NBD server over a socket pair. Each request's
data enters a private RAM cache. Only explicit persistence operations modify
the backing image. The server either writes through or persists dirty sectors
during FLUSH, in forward or reverse order. Each successful FLUSH guarantees
all preceding writes are durable. Disconnecting never flushes the cache.

The tests first trace a successful shrink, then repeat it with:

* EIO on every write and every flush, both before and after persistence;
* power loss after every sector persistence operation and flush boundary,
  including interruption in the middle of a flush.

After an EIO, the tests create and sync another file before disconnecting, to
check that error cleanup thaws writes and later FSInfo writeback stays safe.
After power loss, the server exits immediately without replying or flushing.
The remaining image is mounted through a fresh loop device with ``usefree``.
The tests verify the original data, compare reported free space with a direct
FAT scan, retry the shrink, shorten the image, and require a read-only fsck to
find no structural inconsistencies. Before fsck they acknowledge the simulated
unclean shutdown by clearing only the primary boot sector's dirty mount bit;
allocation and geometry metadata are never repaired by the test.

These are deterministic simulated power failures. The model assumes atomic
512-byte sectors and truthful successful flushes; torn sectors, controller
firmware failures, and actual electrical power interruption are outside it.
Expected block I/O errors and unclean-shutdown warnings appear in kernel logs.

Individual cases can be selected with the kselftest harness, for example::

    ./shrink_fault -r shrink_fault.volatile_cache.write_errors
    ./shrink_fault -r shrink_fault.reverse_flush.power_loss
