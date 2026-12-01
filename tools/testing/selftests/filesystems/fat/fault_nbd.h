/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef FAT_FAULT_NBD_H
#define FAT_FAULT_NBD_H

#include <arpa/inet.h>
#include <linux/nbd.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/socket.h>

/* A sector-atomic disk with an optional volatile write cache. */
struct fault_disk {
	atomic_int armed;
	atomic_uint writes;
	atomic_uint flushes;
	atomic_uint persists;
	atomic_uint grow_publish_write;
	atomic_uint grow_publish_persist;
	atomic_uint first_map_write;
	atomic_uint last_map_write;
	atomic_uint first_map_persist;
	atomic_uint last_map_persist;
	atomic_int hit;
	unsigned int fail_write;
	/* If set, match only writes containing this 512-byte sector. */
	unsigned int fail_write_sector;
	unsigned int fail_read_sector;
	unsigned int fail_flush;
	unsigned int cut;
	bool fail_after;
	bool write_through;
	bool reverse;
	bool persistent;
	/* The host page cache survives loss of the simulated device. */
	bool host_cache;
};

static bool fault_growth_record(const char *data)
{
	return !memcmp(data, "FATGRW01", 8) || !memcmp(data, "FATFGW01", 8) ||
	       !memcmp(data, "FATRSZ01", 8) || !memcmp(data, "FATRSG01", 8) ||
	       !memcmp(data, "FATRSZ02", 8) || !memcmp(data, "FATRSG02", 8);
}

static int fault_io(int fd, void *buffer, size_t len, bool send)
{
	char *p = buffer;
	ssize_t ret;

	while (len) {
		ret = send ? write(fd, p, len) : read(fd, p, len);
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret <= 0)
			return -1;
		p += ret;
		len -= ret;
	}
	return 0;
}

/* No socket reply and no cache flush: the kernel observes a dead disk. */
static void fault_checkpoint(struct fault_disk *disk)
{
	if (atomic_load(&disk->armed) &&
	    atomic_fetch_add(&disk->persists, 1) + 1 == disk->cut) {
		atomic_store(&disk->hit, 1);
		_exit(0);
	}
}

static int fault_persist(struct fault_disk *disk, int image, const char *cache,
			 unsigned char *dirty, unsigned int sector)
{
	if (pwrite(image, cache + sector * 512, 512, (off_t)sector * 512) != 512 ||
	    (!disk->host_cache && fsync(image)))
		return -1;
	dirty[sector] = 0;
	if (atomic_load(&disk->armed)) {
		unsigned int index = atomic_load(&disk->persists) + 1;

		if (fault_growth_record(cache + sector * 512))
			atomic_store(&disk->grow_publish_persist, index);
		if (!memcmp(cache + sector * 512, "FRM2", 4)) {
			if (!atomic_load(&disk->first_map_persist))
				atomic_store(&disk->first_map_persist, index);
			atomic_store(&disk->last_map_persist, index);
		}
	}
	fault_checkpoint(disk);
	return 0;
}

static int fault_flush(struct fault_disk *disk, int image, const char *cache,
		       unsigned char *dirty, unsigned int sectors)
{
	unsigned int sector, i;

	for (i = 0; i < sectors; i++) {
		sector = disk->reverse ? sectors - i - 1 : i;
		if (dirty[sector] && fault_persist(disk, image, cache, dirty, sector))
			return -1;
	}
	if (fsync(image))
		return -1;
	fault_checkpoint(disk);
	return 0;
}

/*
 * Requests complete into RAM. FLUSH makes dirty sectors durable, one at a
 * time, so a cut can also interrupt a flush. In write-through mode a write
 * may reach storage before the next barrier. Never flush on disconnect.
 */
static void fault_serve(int sock, int image, size_t size, struct fault_disk *disk)
{
	struct nbd_request req;
	struct nbd_reply reply;
	unsigned int sectors = size / 512;
	unsigned char *dirty = calloc(sectors, 1);
	char *cache = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE, image, 0);
	uint64_t offset;
	uint32_t type, len, index;
	char *payload;
	bool fail;
	int error;

	if (!dirty || cache == MAP_FAILED)
		_exit(1);
	signal(SIGPIPE, SIG_IGN);
	while (!fault_io(sock, &req, sizeof(req), false)) {
		if (ntohl(req.magic) != NBD_REQUEST_MAGIC)
			_exit(1);
		type = ntohl(req.type) & 0xffff;
		offset = be64toh(req.from);
		len = ntohl(req.len);
		if (type == NBD_CMD_DISC)
			_exit(0);
		if (offset > size || len > size - offset ||
		    offset % 512 || len % 512)
			_exit(1);
		error = 0;
		switch (type) {
		case NBD_CMD_READ:
			if (atomic_load(&disk->armed) && disk->fail_read_sector &&
			    offset / 512 <= disk->fail_read_sector &&
			    (offset + len) / 512 > disk->fail_read_sector) {
				atomic_store(&disk->hit, 1);
				error = EIO;
			}
			break;
		case NBD_CMD_WRITE:
			payload = malloc(len);
			if (!payload || fault_io(sock, payload, len, false))
				_exit(1);
			index = atomic_load(&disk->armed) ?
				atomic_fetch_add(&disk->writes, 1) + 1 : 0;
			if (index && len >= 8 && fault_growth_record(payload))
				atomic_store(&disk->grow_publish_write, index);
			if (index && len >= 4 && !memcmp(payload, "FRM2", 4)) {
				if (!atomic_load(&disk->first_map_write))
					atomic_store(&disk->first_map_write, index);
				atomic_store(&disk->last_map_write, index);
			}
			fail = index && disk->fail_write && index >= disk->fail_write &&
				(disk->persistent || !atomic_load(&disk->hit));
			if (disk->fail_write_sector)
				fail &= offset / 512 <= disk->fail_write_sector &&
					(offset + len) / 512 > disk->fail_write_sector;
			if (!fail || disk->fail_after)
				memcpy(cache + offset, payload, len);
			free(payload);
			for (unsigned int s = offset / 512; s < (offset + len) / 512; s++) {
				if (fail && !disk->fail_after)
					continue;
				dirty[s] = 1;
				if ((disk->write_through || fail) &&
				    fault_persist(disk, image, cache, dirty, s))
					_exit(1);
			}
			if (fail) {
				atomic_store(&disk->hit, 1);
				error = EIO;
			}
			break;
		case NBD_CMD_FLUSH:
			index = atomic_load(&disk->armed) ?
				atomic_fetch_add(&disk->flushes, 1) + 1 : 0;
			fail = index && disk->fail_flush && index >= disk->fail_flush &&
				(disk->persistent || !atomic_load(&disk->hit));
			if ((!fail || disk->fail_after) &&
			    fault_flush(disk, image, cache, dirty, sectors))
				_exit(1);
			if (fail) {
				atomic_store(&disk->hit, 1);
				error = EIO;
			}
			break;
		default:
			_exit(1);
		}
		reply.magic = htonl(NBD_REPLY_MAGIC);
		reply.error = htonl(error);
		reply.cookie = req.cookie;
		if (fault_io(sock, &reply, sizeof(reply), true) ||
		    (type == NBD_CMD_READ && !error && fault_io(sock, cache + offset, len, true)))
			_exit(0);
	}
	_exit(0);
}

#endif /* FAT_FAULT_NBD_H */
