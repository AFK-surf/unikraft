/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Thin block-device abstraction shared by the Unikraft (ukblkdev) and Linux
 * (O_DIRECT/fsync) storage acceptance runners.
 */

#ifndef L4H_STORAGE_BLK_H
#define L4H_STORAGE_BLK_H

#include <stddef.h>
#include <stdint.h>

#define STORAGE_SECTOR_SIZE     512u
#define STORAGE_BLOCK_SIZE      4096u
#define STORAGE_SECTORS_PER_BLK (STORAGE_BLOCK_SIZE / STORAGE_SECTOR_SIZE)

/* Fixed virtual disk layout (all regions 4 KiB aligned, min disk = 16 MiB). */
#define STORAGE_MIN_DISK_SECTORS 32768u /* 16 MiB */
#define STORAGE_GUARD_LBA        0u     /* LBA 0..7   (4 KiB): guard superblock + manifest */
#define STORAGE_SENTINEL_LBA     8u     /* LBA 8..15  (4 KiB): RO write-rejection sentinel */
#define STORAGE_SG_BASE_LBA      18432u /* 9 MiB..11 MiB (2 MiB): scatter-gather region */
#define STORAGE_SG_BLOCKS        64u    /* 256 KiB active SG verification window */
#define STORAGE_WRAP_BASE_LBA    22528u /* 11 MiB..15 MiB (4 MiB): queue wrap-around region */
#define STORAGE_WRAP_MAX_BLOCKS  512u   /* up to 2 MiB active wrap window */

#define STORAGE_GUARD_MAGIC_STR  "L4H-UK-STORAGE-TEST-V1"
#define STORAGE_GUARD_MAGIC_LEN  24u
#define STORAGE_GUARD_VERSION    1u
#define STORAGE_MANIFEST_MAGIC   "L4H-STORAGE-MAN1"
#define STORAGE_MANIFEST_MLEN    16u

/* Guard superblock stored at byte offset 0 (LBA 0). */
struct __attribute__((packed)) storage_guard_hdr {
	char magic[STORAGE_GUARD_MAGIC_LEN];
	uint32_t version;
	uint32_t flags;
	uint64_t expected_sectors;
	uint64_t disk_id;
	uint32_t header_crc32c;
};

/* Commit manifest stored at byte offset 512 (LBA 1). */
struct __attribute__((packed)) storage_manifest {
	char magic[STORAGE_MANIFEST_MLEN];
	uint64_t disk_id;
	uint64_t run_epoch;
	uint32_t trace_ops_count;
	uint32_t trace_flushes;
	uint32_t db_file_bytes;
	uint32_t wal_file_bytes;
	uint32_t sqlite_crc32c;
	uint32_t sg_crc32c;
	uint32_t wrap_crc32c;
	uint32_t sentinel_crc32c;
	uint32_t manifest_crc32c;
};

struct storage_blk_info {
	const char *backend_name;
	uint64_t sectors;
	uint32_t sector_size;
	uint32_t max_req_bytes;
	uint32_t ioalign;
	uint32_t queue_desc;
	int read_only;
	int supports_flush;
};

struct storage_iov {
	void *base;
	size_t len;
};

struct storage_batch_op {
	int is_write;
	uint64_t lba;
	uint32_t bytes;
	void *buf;
};

struct storage_batch_stats {
	uint32_t completed;
	uint32_t max_inflight;
	uint32_t enospc_retries;
};

struct storage_blk_ops {
	int (*read_sync)(void *ctx, uint64_t lba, void *buf, size_t bytes);
	int (*write_sync)(void *ctx, uint64_t lba, const void *buf, size_t bytes);
	int (*flush_sync)(void *ctx);
	int (*sg_write_sync)(void *ctx, uint64_t lba,
			     const struct storage_iov *iov, size_t iovcnt);
	int (*sg_read_sync)(void *ctx, uint64_t lba,
			    const struct storage_iov *iov, size_t iovcnt);
	int (*batch_io)(void *ctx, const struct storage_batch_op *ops,
			size_t count, uint32_t max_inflight,
			struct storage_batch_stats *stats);
	int (*try_ro_write)(void *ctx, uint64_t lba, const void *buf, size_t bytes);
	int (*try_oob_read)(void *ctx, uint64_t lba, void *buf, size_t bytes);
	uint64_t (*mono_ns)(void *ctx);
	void *(*alloc_aligned)(void *ctx, size_t align, size_t size);
	void (*free_aligned)(void *ctx, void *ptr);
};

uint32_t storage_crc32c(uint32_t init, const void *data, size_t len);
void storage_build_guard_hdr(struct storage_guard_hdr *hdr,
			     uint64_t sectors, uint64_t disk_id);

#endif /* L4H_STORAGE_BLK_H */
