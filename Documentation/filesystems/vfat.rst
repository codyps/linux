====
VFAT
====

USING VFAT
==========

To use the vfat filesystem, use the filesystem type 'vfat'.  i.e.::

  mount -t vfat /dev/fd0 /mnt


No special partition formatter is required,
'mkdosfs' will work fine if you want to format from within Linux.

VFAT MOUNT OPTIONS
==================

**uid=###**
	Set the owner of all files on this filesystem.
	The default is the uid of current process.

**gid=###**
	Set the group of all files on this filesystem.
	The default is the gid of current process.

**umask=###**
	The permission mask (for files and directories, see *umask(1)*).
	The default is the umask of current process.

**dmask=###**
	The permission mask for the directory.
	The default is the umask of current process.

**fmask=###**
	The permission mask for files.
	The default is the umask of current process.

**allow_utime=###**
	This option controls the permission check of mtime/atime.

		**-20**: If current process is in group of file's group ID,
                you can change timestamp.

		**-2**: Other users can change timestamp.

	The default is set from dmask option. If the directory is
	writable, utime(2) is also allowed. i.e. ~dmask & 022.

	Normally utime(2) checks current process is owner of
	the file, or it has CAP_FOWNER capability. But FAT
	filesystem doesn't have uid/gid on disk, so normal
	check is too inflexible. With this option you can
	relax it.

**codepage=###**
	Sets the codepage number for converting to shortname
	characters on FAT filesystem.
	By default, FAT_DEFAULT_CODEPAGE setting is used.

**iocharset=<name>**
	Character set to use for converting between the
	encoding is used for user visible filename and 16 bit
	Unicode characters. Long filenames are stored on disk
	in Unicode format, but Unix for the most part doesn't
	know how to deal with Unicode.
	By default, FAT_DEFAULT_IOCHARSET setting is used.

	There is also an option of doing UTF-8 translations
	with the utf8 option.

.. note:: ``iocharset=utf8`` is not recommended. If unsure, you should consider
	  the utf8 option instead.

**utf8=<bool>**
	UTF-8 is the filesystem safe version of Unicode that
	is used by the console. It can be enabled or disabled
	for the filesystem with this option.
	If 'uni_xlate' gets set, UTF-8 gets disabled.
	By default, FAT_DEFAULT_UTF8 setting is used.

**uni_xlate=<bool>**
	Translate unhandled Unicode characters to special
	escaped sequences.  This would let you backup and
	restore filenames that are created with any Unicode
	characters.  Until Linux supports Unicode for real,
	this gives you an alternative.  Without this option,
	a '?' is used when no translation is possible.  The
	escape character is ':' because it is otherwise
	illegal on the vfat filesystem.  The escape sequence
	that gets used is ':' and the four digits of hexadecimal
	unicode.

**nonumtail=<bool>**
	When creating 8.3 aliases, normally the alias will
	end in '~1' or tilde followed by some number.  If this
	option is set, then if the filename is
	"longfilename.txt" and "longfile.txt" does not
	currently exist in the directory, longfile.txt will
	be the short alias instead of longfi~1.txt.

**usefree**
	Use the "free clusters" value stored on FSINFO. It will
	be used to determine number of free clusters without
	scanning disk. But it's not used by default, because
	recent Windows don't update it correctly in some
	case. If you are sure the "free clusters" on FSINFO is
	correct, by this option you can avoid scanning disk.

**quiet**
	Stops printing certain warning messages.

**check=s|r|n**
	Case sensitivity checking setting.

	**s**: strict, case sensitive

	**r**: relaxed, case insensitive

	**n**: normal, default setting, currently case insensitive

**nocase**
	This was deprecated for vfat. Use ``shortname=win95`` instead.

**shortname=lower|win95|winnt|mixed**
	Shortname display/create setting.

	**lower**: convert to lowercase for display,
	emulate the Windows 95 rule for create.

	**win95**: emulate the Windows 95 rule for display/create.

	**winnt**: emulate the Windows NT rule for display/create.

	**mixed**: emulate the Windows NT rule for display,
	emulate the Windows 95 rule for create.

	Default setting is `mixed`.

**tz=UTC**
	Interpret timestamps as UTC rather than local time.
	This option disables the conversion of timestamps
	between local time (as used by Windows on FAT) and UTC
	(which Linux uses internally).  This is particularly
	useful when mounting devices (like digital cameras)
	that are set to UTC in order to avoid the pitfalls of
	local time.

**time_offset=minutes**
	Set offset for conversion of timestamps from local time
	used by FAT to UTC. I.e. <minutes> minutes will be subtracted
	from each timestamp to convert it to UTC used internally by
	Linux. This is useful when time zone set in ``sys_tz`` is
	not the time zone used by the filesystem. Note that this
	option still does not provide correct time stamps in all
	cases in presence of DST - time stamps in a different DST
	setting will be off by one hour.

**showexec**
	If set, the execute permission bits of the file will be
	allowed only if the extension part of the name is .EXE,
	.COM, or .BAT. Not set by default.

**debug**
	Can be set, but unused by the current implementation.

**sys_immutable**
	If set, ATTR_SYS attribute on FAT is handled as
	IMMUTABLE flag on Linux. Not set by default.

**flush**
	If set, the filesystem will try to flush to disk more
	early than normal. Not set by default.

**rodir**
	FAT has the ATTR_RO (read-only) attribute. On Windows,
	the ATTR_RO of the directory will just be ignored,
	and is used only by applications as a flag (e.g. it's set
	for the customized folder).

	If you want to use ATTR_RO as read-only flag even for
	the directory, set this option.

**errors=panic|continue|remount-ro**
	specify FAT behavior on critical errors: panic, continue
	without doing anything or remount the partition in
	read-only mode (default behavior).

**discard**
	If set, issues discard/TRIM commands to the block
	device when blocks are freed. This is useful for SSD devices
	and sparse/thinly-provisioned LUNs.

**nfs=stale_rw|nostale_ro**
	Enable this only if you want to export the FAT filesystem
	over NFS.

		**stale_rw**: This option maintains an index (cache) of directory
		*inodes* by *i_logstart* which is used by the nfs-related code to
		improve look-ups. Full file operations (read/write) over NFS is
		supported but with cache eviction at NFS server, this could
		result in ESTALE issues.

		**nostale_ro**: This option bases the *inode* number and filehandle
		on the on-disk location of a file in the MS-DOS directory entry.
		This ensures that ESTALE will not be returned after a file is
		evicted from the inode cache. However, it means that operations
		such as rename, create and unlink could cause filehandles that
		previously pointed at one file to point at a different file,
		potentially causing data corruption. For this reason, this
		option also mounts the filesystem readonly.

	To maintain backward compatibility, ``'-o nfs'`` is also accepted,
	defaulting to "stale_rw".

**dos1xfloppy  <bool>: 0,1,yes,no,true,false**
	If set, use a fallback default BIOS Parameter Block
	configuration, determined by backing device size. These static
	parameters match defaults assumed by DOS 1.x for 160 kiB,
	180 kiB, 320 kiB, and 360 kiB floppies and floppy images.



ONLINE FAT32 VOLUME CHANGES
===========================

``FAT_IOCTL_GET_VOLUME_GEOMETRY`` returns the active geometry in a
``struct fat_volume_geometry``. The ``start`` field is a byte offset from
the beginning of the mounted block device. The ``size`` field is the exact
byte length recorded in the active FAT32 boot sector. This query works on
read-only mounts.

``FAT_IOCTL_CHANGE_VOLUME`` takes a pointer to a ``struct fat_volume_change``
on a file or directory in a writable FAT32 mount and requires
``CAP_SYS_ADMIN``. Pass the expected active start and length in
``old_start`` and ``old_size``, and the requested geometry in ``new_start``
and ``new_size``. Both lengths must be nonzero, and all offsets and lengths
must be aligned to the filesystem's logical sector size.

* A fixed start with a smaller length shrinks the volume from the end.
* A fixed start with a larger length grows the volume from the end.
* A later start with a smaller length and a fixed end shrinks from the front.
* An earlier start with a larger length and a fixed end grows from the front.
* Different starts, ends and lengths resize both ends in one request.
* A different start with the same length moves the volume to a disjoint range.
* Identical geometry is a no-op when it matches the active volume.

Use ``FAT_VOLUME_CHANGE_RELOCATE_TAIL`` to allow evacuation of allocated
clusters during an end shrink. Set ``flags`` to zero for other requests.
Unsupported geometry and flags return ``EINVAL``. The kernel compares the
active geometry while the filesystem is frozen. A valid request can be
retried unchanged after recovery. It succeeds if the requested destination
is already active and returns ``ESTALE`` if neither geometry matches. An
uncertain boot sector update causes the query and retries to return
``EIO`` until the filesystem is reopened.

Shrinking from the end
----------------------

An end shrink must leave at least 65525 data clusters. It preserves the
FAT size, cluster size, data offset, and volume start. End shrinking requires
FAT mirroring.

The filesystem stays mounted, but writes, discard, and allocation changes
are paused while all FAT copies are scanned and the metadata is committed.
With zero flags, reads can continue because retained clusters do not move.
In that mode, each removed cluster must be free in every FAT copy, including
preallocated clusters and clusters held by open-but-unlinked files.
An occupied tail returns ``EBUSY``;
a retained FAT entry pointing into the tail returns ``EUCLEAN``. Invalid
sizes or unsupported boot metadata return ``EINVAL``. Validation failures
do not change the geometry.

For example, with ``fd`` referring to a directory in the mounted volume::

    struct fat_volume_geometry current;
    struct fat_volume_change change;

    if (ioctl(fd, FAT_IOCTL_GET_VOLUME_GEOMETRY, &current) == -1)
            return -1;

    change = (struct fat_volume_change) {
            .old_start = current.start,
            .old_size = current.size,
            .new_start = current.start,
            .new_size = 128ULL * 1024 * 1024,
    };
    if (ioctl(fd, FAT_IOCTL_CHANGE_VOLUME, &change) == -1)
            return -1;

Only after a successful return may userspace shorten the backing partition
or device. This ioctl does not change the partition table or device size.
Primary and configured backup boot sectors are updated, together with the
primary FSInfo and an identifiable backup FSInfo sector. Existing file
handles, names, and block mappings are preserved.

Before changing either boot sector, the driver flushes unknown free-space
counts to FSInfo. It then flushes the backup boot sector and the primary
boot sector in that order, and finally publishes exact free-space counts.
If the operation is interrupted, recovery can therefore recalculate free
space for whichever volume size reached the primary boot sector. Following
a metadata write error, subsequent FSInfo writeback also saves unknown counts
until a complete shrink succeeds or the filesystem is freshly mounted.

FAT does not provide transactional metadata updates. A metadata I/O error
can leave the volume partially shrunk even though the ioctl returns an
error. The mounted allocator conservatively retains the smaller limit.
Do not shorten the backing device after an error; unmount, check the volume,
and remount before retrying. Ordinary FAT power-failure limitations apply.
The fault tests in ``tools/testing/selftests/filesystems/fat/shrink_fault.c``
exercise sector-atomic writes and a device that honors successful flushes;
they do not cover torn sectors or devices that lie about flush completion.

Relocating allocated clusters
----------------------------

With ``FAT_VOLUME_CHANGE_RELOCATE_TAIL``, the driver evacuates allocated tail
clusters into free clusters below the new end. It supports regular files,
directories, the FAT32 root directory, open files, preallocation, and
open-but-unlinked files. Tail relocation requires a VFAT mount without
the ``nfs`` option, matching FAT copies, and zeroed primary FSInfo reserved1
bytes. Nonzero reserved bytes return ``EOPNOTSUPP`` without being overwritten.

The mount and file descriptors stay valid. Reads, mapping faults, and writes
pause for the evacuation and shrink; their pause is not bounded independently
of the amount of data or metadata. Logical offsets, inode numbers, directory
positions, names, file contents, and private mmap changes are preserved. Active swapfiles, pinned
pages, or an inode that cannot be safely locked return ``EBUSY``. Insufficient
space below the target returns ``ENOSPC``. Cross-linked, cyclic, or unowned
allocation chains return ``EUCLEAN`` before relocation starts. Allocated bad
clusters in the removed range are rejected. Preflight indexes use about eight
bytes per cluster plus a bitmap, directory records, and inode references;
allocation failure returns ``ENOMEM``.

For each cluster the driver copies and flushes its data, persists a redo
record, publishes the destination FAT entries and referring metadata, frees
the old cluster, then clears and flushes the record. It updates cached cluster
maps and live directory-entry positions before resuming I/O. The record uses
44 bytes at offset 4 of the primary FSInfo sector; completed moves restore
these reserved bytes to zero. Its fields, relative to the record's beginning,
are:

====== ===== ===============================================
Offset Bytes Field
====== ===== ===============================================
0      8     ``FATMOV01`` magic and format version
8      4     Source cluster
12     4     Destination cluster
16     4     Original next FAT entry
20     4     Predecessor cluster, or zero for a chain head
24     4     Original exclusive maximum cluster number
28     4     Data-region start in filesystem logical sectors
32     4     Sectors per cluster
36     4     Original root cluster
40     4     CRC32 of bytes 0..39, initial value ~0, no final XOR
====== ===== ===============================================

Integer fields and the CRC are little-endian. The CRC uses ``crc32_le()``.
The complete record fits in a single 512-byte atomic sector, including on
volumes with larger logical sectors. The driver replays a valid pending
record before constructing the root inode on a writable mount. A read-only
mount with a pending record fails with ``EROFS``; a writable mount rejects
an invalid record with ``EUCLEAN``. This is a Linux recovery extension while
a move is pending.

An unsuccessful call can leave completed moves in place. It never permits
userspace to shorten the backing device unless the ioctl succeeds. If an
I/O error cannot be recovered immediately, the mounted driver fences file
access until remount rather than expose uncertain mappings. After an error
or power failure during relocation, remount writable with this driver to
replay the record **before running fsck or accessing the volume with another
FAT implementation**. Foreign drivers and repair tools do not understand the
pending record. Normal FAT crash limitations for open-but-unlinked files and
ordinary file writes still apply. Torn sectors and dishonest flush completion
are outside this recovery protocol's guarantees.


Growing from the end
--------------------

Set ``flags`` to zero and keep the start fixed. The device must already
cover the requested end, and the added range must be available to FAT32.
Use ``FS_IOC_CHANGE_PARTITION`` for coordinated growth of the filesystem
and its GPT partition.

Growth within the existing FATs preserves the FAT size, cluster size,
and data offset. Insufficient space in the device returns ``ENOSPC``.
The driver rejects live FAT chains that refer to clusters beyond the
old end.

The driver freezes writes, initializes the newly addressable entries
in every FAT copy, and flushes those entries before publishing the
larger boot sectors. It uses the same backup-first and FSInfo ordering
as an end shrink. The mounted allocator keeps its original limit
until the commit succeeds.

An interrupted grow can leave either length active on the next mount.
After an uncertain boot sector update, reopen the volume and retry the
original request. If the grow reached the primary boot sector, the new
clusters are already initialized and the same request succeeds.

Enlarging the FAT tables
~~~~~~~~~~~~~~~~~~~~~~~~

When the existing FATs cannot address the requested size, the driver
enlarges them at their existing start and moves the data area forward.
The volume start and cluster size stay fixed. The driver keeps file data
at its current sectors where possible, copies data that would be overwritten,
and makes updated copies of directories. Readers and writers pause during
the layout change. Open file and directory descriptors and file mappings
remain usable after cutover.

This path requires a VFAT mount without the ``nfs`` option, mirrored
FATs, and the same cluster relocation prerequisites as tail evacuation.
It needs a contiguous free cluster run for one enlarged FAT and one boot
sector, as well as free space for relocated data and directory copies.
The run can use space inside the old volume or in the added range.
Insufficient staging space returns ``ENOSPC``.

After flushing the new data locations, directory copies and staged FAT,
the driver publishes the ``FATGRW01`` record at the old boot sector.
The record identifies the scratch run and checksums the staged FAT and boot
sector. The driver keeps the record durable while installing all FAT mirrors,
FSInfo and the backup boot sector. It flushes those writes before replacing
the record with the ordinary larger FAT32 boot sector. The scratch clusters
are available for allocation after cutover.

The record contains the eight-byte magic followed by eight little-endian
32-bit fields. They hold the logical sector size in bytes, volume start,
new volume length, scratch start, free-cluster count, boot sector CRC32,
FAT image CRC32, and a CRC32 of the preceding record bytes. Starts and
length are in filesystem logical sectors relative to the mounted device.
The scratch run stores the boot sector followed by the FAT image. CRC32
uses an all-ones seed and no final XOR.

Before the record is published, an interrupted grow leaves the old layout
active. After publication, a writable mount with this driver verifies the
staged metadata and completes installation. A read-only mount with a pending
record returns ``EROFS``. Use this driver to complete recovery before opening
the volume with other FAT implementations or repair tools. The same
atomic-sector and successful-flush assumptions apply.

Resizing both ends
------------------

Set ``flags`` to zero and specify the final start and length. The start can
move by a multiple of the cluster size in either direction and the end
can grow or shrink. The backing device must already contain both ranges.
For a mounted GPT partition, use ``FS_IOC_CHANGE_PARTITION`` to change the
partition along with the filesystem.

The driver freezes the filesystem and stages a single new layout. It
keeps file data at its existing physical location where possible and
copies clusters from removed space or from beneath the new metadata.
It stages updated directories, the reserved region and one FAT image.
It enlarges the FATs if the final size needs more entries. The resulting
volume must still meet the FAT32 cluster-count limits and the relocation
requirements above. Staging needs free clusters for the FAT image and
reserved region, plus space for relocated data and directories. If
there is no contiguous run for the image, the driver uses fragmented
free clusters and reserves one additional cluster per map block. All
staging space lies within the requested data area and avoids live
sectors of the original filesystem. Insufficient space returns ``ENOSPC``.

The driver flushes the staged layout before publishing a ``FATRSZ01`` or
``FATRSG01`` record at sector zero of the mounted block device. These
records use the FAT growth record fields described above. The reserved
region precedes the FAT in scratch and replaces the single boot sector
in the boot checksum.

Fragmented staging uses ``FATRSZ02`` or ``FATRSG02``. The scratch pointer
identifies the first map block. Each map block has a four-byte ``FRM2``
magic, a little-endian 32-bit next-map sector pointer (zero for the last
block), and an array of little-endian 32-bit image cluster sector pointers.
The map blocks and the image clusters each appear in ascending order
within the requested data area, with the complete map before the image.
Each map block occupies the first sector of its cluster. The image is
packed into the listed clusters in order. The record appends a
little-endian 32-bit CRC of all map blocks in chain order at byte 40.
The record checksum covers bytes 0 through 35 followed by this map CRC.
Replay checks the map bounds, ordering and checksum, and the image
checksums, before installing any replacement metadata.

The new FAT mirrors and reserved region are durable before the final
boot sector is published. If the new boot sector is elsewhere, the
driver then replaces the record with a
``FATFRN01`` or ``FATGPT01`` locator to it. Open files, directories
and mappings survive the cutover.

After an interruption the filesystem opens at the original or requested
geometry. A writable mount replays a pending record before allowing file
access. A read-only mount with a pending record returns ``EROFS``.
Keep the backing extent intact and reopen it with this driver before
retrying the original request. Complete recovery before using repair
tools or other FAT implementations. The sector and flush assumptions
for FAT-table growth also apply here.


Regular file defragmentation
----------------------------

On FAT32, ``FS_IOC_FIEMAP`` reports the data clusters of a regular file
through the cluster containing its last byte. Adjacent physical clusters
are returned as one extent. The driver supports ``FIEMAP_FLAG_SYNC`` and
count-only queries. Extent offsets and lengths are in bytes, and physical
offsets are relative to the mounted block device.

``FS_IOC_GETFSMAP`` accepts a file or directory descriptor on the volume.
It reports the space before the data area as ``FMR_OWN_METADATA``, free
cluster runs as ``FMR_OWN_FREE``, and allocated or unusable cluster runs as
``FMR_OWN_UNKNOWN``. Select the range by device and physical offset. The
low key starts at or after its offset, rounded up to a cluster in the data
area. The high key includes the cluster containing its offset. A zero
record count returns the number of records. A call returns up to 256
records. Use ``fsmap_advance()`` to continue until ``FMR_OF_LAST`` or an
empty result. Each query describes allocation at the time of the scan.

``FAT_IOCTL_MOVE_CLUSTERS`` takes a pointer to ``struct fat_move_clusters``
on a writable regular file descriptor and requires ``CAP_SYS_ADMIN``.
``file_cluster`` is a zero-based cluster offset in the file, and
``dest_cluster`` is the destination cluster number in the FAT. To compute
the latter from a free run, subtract the byte offset of the data area,
divide by the cluster size, and add two. The initial metadata record in a
whole-volume GETFSMAP query ends at the data area, and ``statfs().f_bsize``
gives the cluster size. ``count`` must be from 1 to
``FAT_MOVE_MAX_CLUSTERS`` (64) and ``flags`` must be zero.

The source range must lie within the file's size rounded up to a cluster.
The entire contiguous destination run must be free at the start of the
operation. An occupied destination returns ``ENOSPC`` before any cluster
is moved. The driver retains the allocation, mount and recovery checks
described above, including the requirement for a valid FSInfo sector with
zeroed reserved bytes. The batch limit bounds the number of transactions.
Volume validation and flushing still pause I/O and can take time on a
large volume.

The ioctl returns zero after the whole batch is durable. A write error,
signal or power loss can leave a prefix of the range moved. After
recovering any pending record as described above, use FIEMAP to identify
the remaining range and GETFSMAP to select or recheck its destination.


Shrinking from the front
------------------------

A front shrink requires a VFAT mount without the ``nfs`` option. The new
start must be cluster aligned and at least as large as the original reserved
area and FATs combined. The resulting volume must still have a FAT32
cluster count.

The driver first evacuates any clusters occupied by the replacement boot
region and FATs. It then stages the new FATs, copies the directories and
their translated cluster references, and copies file data that lies before
the new data area. File data already in the retained data area keeps its
physical location. Staging requires free clusters in the retained area for
these copies, including copies of directories whose original clusters are
already in that area. Insufficient staging space returns ``ENOSPC``.
Ordinary I/O pauses during staging and cutover. The mount and open file
descriptors remain valid after cutover.

After flushing the replacement layout, the driver publishes a locator at
the old boot sector. The locator fits in one atomic 512-byte sector. It
contains the eight bytes ``FATFRN01``, three little-endian 32-bit values
(new start in filesystem logical sectors, logical sector size in bytes,
and volume ID), then a little-endian CRC32 of those 20 bytes, seeded with
all ones and with no final XOR. The new start contains an ordinary FAT32
boot sector. A mount of the original device follows the locator. A writable
mount flushes the locator before allowing writes to the replacement layout.

On failure or interruption, reopen the original block device using this
driver. If a move record is pending, mount writable so the driver can replay
it. ``FAT_IOCTL_GET_VOLUME_GEOMETRY`` returns the active start and size on the
opened device. A start of zero means that the original geometry is active,
possibly with some clusters evacuated. The same front shrink can be retried
in that case. An error publishing or flushing the locator fences the mounted
filesystem until it can be reopened. The recovery model assumes atomic
512-byte sector persistence and honest successful flushes.

The ioctl changes the filesystem layout within the device. Once the new
offset is confirmed, unmount before moving the partition boundary or
opening a different block device that starts at the new boot sector. The
original prefix contains the locator until it is reclaimed. Point foreign
drivers and FAT repair tools at the rebased device. A further front shrink
requires rebasing first. Repeating a completed request for the same offset
on the original device succeeds.


Growing from the front
----------------------

Set ``flags`` to zero. Choose an earlier start within the mounted block
device and increase the length by exactly the number of bytes added to
the front. The difference between the starts must be cluster aligned.
The added prefix must be available to the filesystem. Use
``FS_IOC_CHANGE_PARTITION`` if the prefix lies outside its GPT partition.

The driver stages the grown layout using the same allocation and
relocation checks as FAT-table growth. Front growth needs a contiguous
free run for one FAT image and a copy of the reserved area, plus free
clusters for data and directory copies. The FAT tables are enlarged when
needed. The driver preserves file contents and keeps existing data at
its physical location wherever the new layout permits.

The ``FATFGW01`` recovery record uses the same field layout as
``FATGRW01``. Its boot checksum covers the entire staged reserved area,
which precedes the FAT image in the free run. When the new start is
nonzero, the driver flushes the recovery record there before changing
the locator at sector zero to select it. When the new start is zero,
the record replaces the locator directly. The driver can then overwrite
the old metadata. If interrupted after this cutover, reopen the device
writable to verify and install the staged layout before using it with
other FAT drivers or repair tools.

Moving a volume without resizing
--------------------------------

A volume move requires a VFAT mount without the ``nfs`` option. The
destination must have room for the complete volume. A valid destination
beyond the end of the device returns ``ENOSPC``.

The caller must arrange for the destination to be unused by other volumes
or devices. The driver freezes I/O while it copies the reserved region,
FATs, and allocated clusters to the same relative positions at the new
start. It preserves cluster numbers, the volume size, and the number of
free clusters. It updates the hidden-sector count in the boot sectors.
The contents of unallocated clusters and sectors marked bad in the FAT
are outside the copy. File descriptors and mappings remain valid after
cutover.

For a nonzero destination the driver flushes the replacement layout and
publishes the same sector-zero locator used by front shrink. A move back
to offset zero instead publishes the ordinary FAT32 boot sector there.
On formats with logical sectors larger than 512 bytes, the bytes after
the first 512 are staged before publication. The replacement FSInfo then
contains ``FATBAS01`` in the last eight bytes of ``reserved1`` (byte
offset 476). This marker tells the driver to flush the sector-zero
selector before allowing writes on a later mount or remount. It occupies
a separate range from the cluster redo record.

Before sector-zero publication the original volume remains the active
copy. If publication fails, reopen the original device and use
``FAT_IOCTL_GET_VOLUME_GEOMETRY`` to determine which layout is active. The
same atomic-sector and flush assumptions as front shrink apply. Unmount
before changing a partition boundary or switching to a differently offset
block device. An inactive copy must not be mounted or repaired in parallel.
Use the block device rebased to the new start with other FAT implementations
and repair tools.


LIMITATION
==========

The fallocated region of file is discarded at umount/evict time
when using fallocate with FALLOC_FL_KEEP_SIZE.
So, User should assume that fallocated region can be discarded at
last close if there is memory pressure resulting in eviction of
the inode from the memory. As a result, for any dependency on
the fallocated region, user should make sure to recheck fallocate
after reopening the file.

TODO
====
Need to get rid of the raw scanning stuff.  Instead, always use
a get next directory entry approach.  The only thing left that uses
raw scanning is the directory renaming code.


POSSIBLE PROBLEMS
=================

- vfat_valid_longname does not properly checked reserved names.
- When a volume name is the same as a directory name in the root
  directory of the filesystem, the directory name sometimes shows
  up as an empty file.
- autoconv option does not work correctly.


TEST SUITE
==========
If you plan to make any modifications to the vfat filesystem, please
get the test suite that comes with the vfat distribution at

`<http://web.archive.org/web/*/http://bmrc.berkeley.edu/people/chaffee/vfat.html>`_

This tests quite a few parts of the vfat filesystem and additional
tests for new features or untested features would be appreciated.

NOTES ON THE STRUCTURE OF THE VFAT FILESYSTEM
=============================================
This documentation was provided by Galen C. Hunt gchunt@cs.rochester.edu and
lightly annotated by Gordon Chaffee.

This document presents a very rough, technical overview of my
knowledge of the extended FAT file system used in Windows NT 3.5 and
Windows 95.  I don't guarantee that any of the following is correct,
but it appears to be so.

The extended FAT file system is almost identical to the FAT
file system used in DOS versions up to and including *6.223410239847*
:-).  The significant change has been the addition of long file names.
These names support up to 255 characters including spaces and lower
case characters as opposed to the traditional 8.3 short names.

Here is the description of the traditional FAT entry in the current
Windows 95 filesystem::

        struct directory { // Short 8.3 names
                unsigned char name[8];          // file name
                unsigned char ext[3];           // file extension
                unsigned char attr;             // attribute byte
		unsigned char lcase;		// Case for base and extension
		unsigned char ctime_ms;		// Creation time, milliseconds
		unsigned char ctime[2];		// Creation time
		unsigned char cdate[2];		// Creation date
		unsigned char adate[2];		// Last access date
		unsigned char reserved[2];	// reserved values (ignored)
                unsigned char time[2];          // time stamp
                unsigned char date[2];          // date stamp
                unsigned char start[2];         // starting cluster number
                unsigned char size[4];          // size of the file
        };


The lcase field specifies if the base and/or the extension of an 8.3
name should be capitalized.  This field does not seem to be used by
Windows 95 but it is used by Windows NT.  The case of filenames is not
completely compatible from Windows NT to Windows 95.  It is not completely
compatible in the reverse direction, however.  Filenames that fit in
the 8.3 namespace and are written on Windows NT to be lowercase will
show up as uppercase on Windows 95.

.. note:: Note that the ``start`` and ``size`` values are actually little
          endian integer values.  The descriptions of the fields in this
          structure are public knowledge and can be found elsewhere.

With the extended FAT system, Microsoft has inserted extra
directory entries for any files with extended names.  (Any name which
legally fits within the old 8.3 encoding scheme does not have extra
entries.)  I call these extra entries slots.  Basically, a slot is a
specially formatted directory entry which holds up to 13 characters of
a file's extended name.  Think of slots as additional labeling for the
directory entry of the file to which they correspond.  Microsoft
prefers to refer to the 8.3 entry for a file as its alias and the
extended slot directory entries as the file name.

The C structure for a slot directory entry follows::

        struct slot { // Up to 13 characters of a long name
                unsigned char id;               // sequence number for slot
                unsigned char name0_4[10];      // first 5 characters in name
                unsigned char attr;             // attribute byte
                unsigned char reserved;         // always 0
                unsigned char alias_checksum;   // checksum for 8.3 alias
                unsigned char name5_10[12];     // 6 more characters in name
                unsigned char start[2];         // starting cluster number
                unsigned char name11_12[4];     // last 2 characters in name
        };


If the layout of the slots looks a little odd, it's only
because of Microsoft's efforts to maintain compatibility with old
software.  The slots must be disguised to prevent old software from
panicking.  To this end, a number of measures are taken:

        1) The attribute byte for a slot directory entry is always set
           to 0x0f.  This corresponds to an old directory entry with
           attributes of "hidden", "system", "read-only", and "volume
           label".  Most old software will ignore any directory
           entries with the "volume label" bit set.  Real volume label
           entries don't have the other three bits set.

        2) The starting cluster is always set to 0, an impossible
           value for a DOS file.

Because the extended FAT system is backward compatible, it is
possible for old software to modify directory entries.  Measures must
be taken to ensure the validity of slots.  An extended FAT system can
verify that a slot does in fact belong to an 8.3 directory entry by
the following:

        1) Positioning.  Slots for a file always immediately proceed
           their corresponding 8.3 directory entry.  In addition, each
           slot has an id which marks its order in the extended file
           name.  Here is a very abbreviated view of an 8.3 directory
           entry and its corresponding long name slots for the file
           "My Big File.Extension which is long"::

                <proceeding files...>
                <slot #3, id = 0x43, characters = "h is long">
                <slot #2, id = 0x02, characters = "xtension whic">
                <slot #1, id = 0x01, characters = "My Big File.E">
                <directory entry, name = "MYBIGFIL.EXT">


           .. note:: Note that the slots are stored from last to first.  Slots
		     are numbered from 1 to N.  The Nth slot is ``or'ed`` with
		     0x40 to mark it as the last one.

        2) Checksum.  Each slot has an alias_checksum value.  The
           checksum is calculated from the 8.3 name using the
           following algorithm::

                for (sum = i = 0; i < 11; i++) {
                        sum = (((sum&1)<<7)|((sum&0xfe)>>1)) + name[i]
                }


	3) If there is free space in the final slot, a Unicode ``NULL (0x0000)``
	   is stored after the final character.  After that, all unused
	   characters in the final slot are set to Unicode 0xFFFF.

Finally, note that the extended name is stored in Unicode.  Each Unicode
character takes either two or four bytes, UTF-16LE encoded.
