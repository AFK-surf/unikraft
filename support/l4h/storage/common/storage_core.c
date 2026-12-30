/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Shared storage acceptance core for Unikraft (ukblkdev) and Linux (O_DIRECT/fsync).
 *
 * Exercises:
 *   0. Fail-closed test-disk guard superblock verification (LBA 0)
 *   1. Real captured SQLite 3 OLTP + WAL + checkpoint I/O trace replay with flush barriers
 *   2. Multi-segment / scatter-gather I/O + flush + poisoned read-back verification
 *   3. Queue wrap-around (>= 3x ring descriptors) with pipelined inflight I/O + flush + verify
 *   4. Out-of-bounds rejection check + commit manifest write + final flush
 *   5. Post-reboot read-only verification + read-only write rejection + full byte verification
 */

#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "storage_blk.h"
#include "storage_core.h"
#include "trace_sqlite.h"

#define POISON_BYTE_A 0xA5
#define POISON_BYTE_B 0x5A

#define TAG_SG       0x53473100u /* "SG1" */
#define TAG_WRAP     0x57525000u /* "WRP" */
#define TAG_SENTINEL 0x53454E54u /* "SENT" */

#define SG_MAX_IOVS  16u
#define TRACE_BUF_SZ (64u * 1024u)

static uint32_t g_crc32c_tbl[256];
static int g_crc32c_ready = 0;

static void crc32c_init_table(void)
{
	uint32_t i, j, c;

	if (g_crc32c_ready)
		return;
	for (i = 0; i < 256u; i++) {
		c = i;
		for (j = 0; j < 8u; j++)
			c = (c & 1u) ? ((c >> 1) ^ 0x82F63B78u) : (c >> 1);
		g_crc32c_tbl[i] = c;
	}
	g_crc32c_ready = 1;
}

uint32_t storage_crc32c(uint32_t init, const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t c;
	size_t i;

	crc32c_init_table();
	c = init ^ 0xFFFFFFFFu;
	for (i = 0; i < len; i++)
		c = g_crc32c_tbl[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
	return c ^ 0xFFFFFFFFu;
}

void storage_build_guard_hdr(struct storage_guard_hdr *hdr,
			     uint64_t sectors, uint64_t disk_id)
{
	memset(hdr, 0, sizeof(*hdr));
	memcpy(hdr->magic, STORAGE_GUARD_MAGIC_STR, strlen(STORAGE_GUARD_MAGIC_STR));
	hdr->version = STORAGE_GUARD_VERSION;
	hdr->flags = 0;
	hdr->expected_sectors = sectors;
	hdr->disk_id = disk_id;
	hdr->header_crc32c = storage_crc32c(0, hdr, offsetof(struct storage_guard_hdr, header_crc32c));
}

static void fill_block_pattern(void *buf, size_t len, uint64_t lba,
			       uint64_t epoch, uint32_t tag)
{
	uint64_t *w = (uint64_t *)buf;
	size_t words = len / sizeof(uint64_t);
	size_t i;
	uint64_t x = (lba * 0x9E3779B97F4A7C15ULL) ^
		     (epoch * 0xBF58476D1CE4E5B9ULL) ^
		     ((uint64_t)tag << 32);

	for (i = 0; i < words; i++) {
		x += 0x9E3779B97F4A7C15ULL;
		uint64_t z = x;
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
		w[i] = z ^ (z >> 31);
	}
}

static int verify_block_pattern(const void *buf, size_t len, uint64_t lba,
				uint64_t epoch, uint32_t tag,
				size_t *first_mismatch)
{
	const uint64_t *w = (const uint64_t *)buf;
	size_t words = len / sizeof(uint64_t);
	size_t i;
	uint64_t x = (lba * 0x9E3779B97F4A7C15ULL) ^
		     (epoch * 0xBF58476D1CE4E5B9ULL) ^
		     ((uint64_t)tag << 32);

	for (i = 0; i < words; i++) {
		x += 0x9E3779B97F4A7C15ULL;
		uint64_t z = x;
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
		uint64_t expected = z ^ (z >> 31);
		if (w[i] != expected) {
			if (first_mismatch)
				*first_mismatch = i * sizeof(uint64_t);
			return -1;
		}
	}
	return 0;
}

static int decode_rle_zeros(const uint8_t *blob, size_t blob_size,
			    uint32_t offset, uint8_t *out, size_t out_len)
{
	size_t pos = 0;
	size_t idx = offset;

	memset(out, 0, out_len);
	while (1) {
		uint16_t z, l;
		if (idx + 4u > blob_size)
			return -1;
		z = (uint16_t)blob[idx] | ((uint16_t)blob[idx + 1u] << 8);
		l = (uint16_t)blob[idx + 2u] | ((uint16_t)blob[idx + 3u] << 8);
		idx += 4u;
		if (z == 0 && l == 0)
			break;
		if (pos + z > out_len)
			return -1;
		pos += z;
		if (l > 0) {
			if (idx + l > blob_size || pos + l > out_len)
				return -1;
			memcpy(out + pos, blob + idx, l);
			idx += l;
			pos += l;
		}
	}
	return 0;
}

static int read_and_verify_guard(const struct storage_blk_ops *ops, void *ctx,
				 const struct storage_blk_info *info,
				 uint8_t *blk0, struct storage_guard_hdr *hdr_out)
{
	struct storage_guard_hdr hdr;
	char expected_magic[STORAGE_GUARD_MAGIC_LEN];
	uint32_t calc_crc;
	int rc;

	if (info->sectors < STORAGE_MIN_DISK_SECTORS) {
		printf("STORAGE_TEST: FAIL reason=disk_too_small sectors=%" PRIu64 " min=%u\n",
		       info->sectors, STORAGE_MIN_DISK_SECTORS);
		return -1;
	}
	if (info->sector_size != 512u && info->sector_size != 4096u) {
		printf("STORAGE_TEST: FAIL reason=unsupported_sector_size sector_size=%u\n",
		       info->sector_size);
		return -1;
	}

	memset(blk0, POISON_BYTE_A, STORAGE_BLOCK_SIZE);
	rc = ops->read_sync(ctx, STORAGE_GUARD_LBA, blk0, STORAGE_BLOCK_SIZE);
	if (rc < 0) {
		printf("STORAGE_TEST: FAIL reason=guard_read_failed rc=%d\n", rc);
		return -1;
	}

	memcpy(&hdr, blk0, sizeof(hdr));
	memset(expected_magic, 0, sizeof(expected_magic));
	memcpy(expected_magic, STORAGE_GUARD_MAGIC_STR, strlen(STORAGE_GUARD_MAGIC_STR));
	if (memcmp(hdr.magic, expected_magic, STORAGE_GUARD_MAGIC_LEN) != 0) {
		printf("STORAGE_TEST: FAIL reason=guard_magic_mismatch\n");
		return -1;
	}
	if (hdr.version != STORAGE_GUARD_VERSION) {
		printf("STORAGE_TEST: FAIL reason=guard_version_mismatch ver=%u\n", hdr.version);
		return -1;
	}
	calc_crc = storage_crc32c(0, &hdr, offsetof(struct storage_guard_hdr, header_crc32c));
	if (hdr.header_crc32c != calc_crc) {
		printf("STORAGE_TEST: FAIL reason=guard_crc_mismatch got=0x%08x calc=0x%08x\n",
		       hdr.header_crc32c, calc_crc);
		return -1;
	}
	if (hdr.expected_sectors != info->sectors) {
		printf("STORAGE_TEST: FAIL reason=guard_sectors_mismatch hdr=%" PRIu64 " dev=%" PRIu64 "\n",
		       hdr.expected_sectors, info->sectors);
		return -1;
	}

	*hdr_out = hdr;
	return 0;
}

static uint32_t choose_wrap_blocks(const struct storage_blk_info *info)
{
	uint32_t target = info->queue_desc * 3u;

	if (target < 384u)
		target = 384u;
	if (target > STORAGE_WRAP_MAX_BLOCKS)
		target = STORAGE_WRAP_MAX_BLOCKS;
	return target;
}

static int verify_sqlite_final(const struct storage_blk_ops *ops, void *ctx,
			       uint8_t *io_buf, uint32_t *crc_out,
			       uint64_t *bytes_read_io)
{
	uint32_t crc = 0;
	uint32_t rem_sectors = SQLITE_DB_FINAL_SECTORS;
	uint64_t lba = SQLITE_DB_BASE_LBA;

	while (rem_sectors > 0) {
		uint32_t chunk_sec = rem_sectors > STORAGE_SECTORS_PER_BLK
					? STORAGE_SECTORS_PER_BLK
					: rem_sectors;
		size_t chunk_bytes = (size_t)chunk_sec * STORAGE_SECTOR_SIZE;
		int rc;

		memset(io_buf, POISON_BYTE_B, chunk_bytes);
		rc = ops->read_sync(ctx, lba, io_buf, chunk_bytes);
		if (rc < 0) {
			printf("STORAGE_TEST: FAIL reason=sqlite_final_read_failed lba=%" PRIu64 " rc=%d\n",
			       lba, rc);
			return -1;
		}
		crc = storage_crc32c(crc, io_buf, chunk_bytes);
		*bytes_read_io += chunk_bytes;
		lba += chunk_sec;
		rem_sectors -= chunk_sec;
	}

	if (crc != SQLITE_DB_FINAL_CRC32C) {
		printf("STORAGE_TEST: FAIL reason=sqlite_db_crc_mismatch got=0x%08x expected=0x%08x\n",
		       crc, SQLITE_DB_FINAL_CRC32C);
		return -1;
	}

	if (SQLITE_WAL_FINAL_SECTORS > 0) {
		rem_sectors = SQLITE_WAL_FINAL_SECTORS;
		lba = SQLITE_WAL_BASE_LBA;
		while (rem_sectors > 0) {
			uint32_t chunk_sec = rem_sectors > STORAGE_SECTORS_PER_BLK
						? STORAGE_SECTORS_PER_BLK
						: rem_sectors;
			size_t chunk_bytes = (size_t)chunk_sec * STORAGE_SECTOR_SIZE;
			int rc;

			memset(io_buf, POISON_BYTE_B, chunk_bytes);
			rc = ops->read_sync(ctx, lba, io_buf, chunk_bytes);
			if (rc < 0) {
				printf("STORAGE_TEST: FAIL reason=sqlite_wal_read_failed lba=%" PRIu64 " rc=%d\n",
				       lba, rc);
				return -1;
			}
			crc = storage_crc32c(crc, io_buf, chunk_bytes);
			*bytes_read_io += chunk_bytes;
			lba += chunk_sec;
			rem_sectors -= chunk_sec;
		}
	}

	if (crc != SQLITE_FINAL_CRC32C) {
		printf("STORAGE_TEST: FAIL reason=sqlite_combined_crc_mismatch got=0x%08x expected=0x%08x\n",
		       crc, SQLITE_FINAL_CRC32C);
		return -1;
	}
	*crc_out = crc;
	return 0;
}

static int run_sg_phase(const struct storage_blk_ops *ops, void *ctx,
			const struct storage_blk_info *info,
			uint64_t epoch, int write_mode,
			uint32_t *sg_ops_out, uint32_t *sg_crc_out,
			uint64_t *bytes_written, uint64_t *bytes_read,
			uint32_t *flushes)
{
	static const uint32_t chunk_sizes[4] = { 2u, 4u, 8u, 16u };
	uint8_t *sg_bufs[SG_MAX_IOVS];
	struct storage_iov iovs[SG_MAX_IOVS];
	uint32_t max_blks_per_req;
	uint32_t i, blk_idx, step = 0;
	uint32_t sg_ops = 0;
	uint32_t crc = 0;
	int rc = 0;

	memset(sg_bufs, 0, sizeof(sg_bufs));
	max_blks_per_req = info->max_req_bytes / STORAGE_BLOCK_SIZE;
	if (max_blks_per_req < 1u)
		max_blks_per_req = 1u;
	if (max_blks_per_req > SG_MAX_IOVS)
		max_blks_per_req = SG_MAX_IOVS;

	for (i = 0; i < SG_MAX_IOVS; i++) {
		sg_bufs[i] = (uint8_t *)ops->alloc_aligned(ctx, STORAGE_BLOCK_SIZE, STORAGE_BLOCK_SIZE);
		if (!sg_bufs[i]) {
			printf("STORAGE_TEST: FAIL reason=sg_alloc_failed idx=%u\n", i);
			rc = -1;
			goto out;
		}
	}

	if (write_mode) {
		blk_idx = 0;
		step = 0;
		while (blk_idx < STORAGE_SG_BLOCKS) {
			uint32_t nblks = chunk_sizes[step % 4u];
			uint64_t base_lba = STORAGE_SG_BASE_LBA +
					    (uint64_t)blk_idx * STORAGE_SECTORS_PER_BLK;

			if (nblks > max_blks_per_req)
				nblks = max_blks_per_req;
			if (blk_idx + nblks > STORAGE_SG_BLOCKS)
				nblks = STORAGE_SG_BLOCKS - blk_idx;

			for (i = 0; i < nblks; i++) {
				uint64_t seg_lba = base_lba + (uint64_t)i * STORAGE_SECTORS_PER_BLK;
				fill_block_pattern(sg_bufs[i], STORAGE_BLOCK_SIZE,
						   seg_lba, epoch, TAG_SG);
				iovs[i].base = sg_bufs[i];
				iovs[i].len = STORAGE_BLOCK_SIZE;
			}
			rc = ops->sg_write_sync(ctx, base_lba, iovs, nblks);
			if (rc < 0) {
				printf("STORAGE_TEST: FAIL reason=sg_write_failed lba=%" PRIu64 " nblks=%u rc=%d\n",
				       base_lba, nblks, rc);
				goto out;
			}
			*bytes_written += (uint64_t)nblks * STORAGE_BLOCK_SIZE;
			sg_ops++;
			blk_idx += nblks;
			step++;
		}

		rc = ops->flush_sync(ctx);
		if (rc < 0) {
			printf("STORAGE_TEST: FAIL reason=sg_flush_failed rc=%d\n", rc);
			goto out;
		}
		(*flushes)++;
	}

	/* Read back using scattered buffers, poisoned before every read */
	blk_idx = 0;
	step = 0;
	while (blk_idx < STORAGE_SG_BLOCKS) {
		uint32_t nblks = chunk_sizes[step % 4u];
		uint64_t base_lba = STORAGE_SG_BASE_LBA +
				    (uint64_t)blk_idx * STORAGE_SECTORS_PER_BLK;

		if (nblks > max_blks_per_req)
			nblks = max_blks_per_req;
		if (blk_idx + nblks > STORAGE_SG_BLOCKS)
			nblks = STORAGE_SG_BLOCKS - blk_idx;

		for (i = 0; i < nblks; i++) {
			memset(sg_bufs[i], POISON_BYTE_A, STORAGE_BLOCK_SIZE);
			iovs[i].base = sg_bufs[i];
			iovs[i].len = STORAGE_BLOCK_SIZE;
		}
		rc = ops->sg_read_sync(ctx, base_lba, iovs, nblks);
		if (rc < 0) {
			printf("STORAGE_TEST: FAIL reason=sg_read_failed lba=%" PRIu64 " nblks=%u rc=%d\n",
			       base_lba, nblks, rc);
			goto out;
		}
		*bytes_read += (uint64_t)nblks * STORAGE_BLOCK_SIZE;
		sg_ops++;

		for (i = 0; i < nblks; i++) {
			uint64_t seg_lba = base_lba + (uint64_t)i * STORAGE_SECTORS_PER_BLK;
			size_t mm = 0;
			if (verify_block_pattern(sg_bufs[i], STORAGE_BLOCK_SIZE,
						 seg_lba, epoch, TAG_SG, &mm) != 0) {
				printf("STORAGE_TEST: FAIL reason=sg_verify_mismatch lba=%" PRIu64 " byte=%zu\n",
				       seg_lba, mm);
				rc = -1;
				goto out;
			}
			crc = storage_crc32c(crc, sg_bufs[i], STORAGE_BLOCK_SIZE);
		}
		blk_idx += nblks;
		step++;
	}

	*sg_ops_out = sg_ops;
	*sg_crc_out = crc;
	rc = 0;

out:
	for (i = 0; i < SG_MAX_IOVS; i++) {
		if (sg_bufs[i])
			ops->free_aligned(ctx, sg_bufs[i]);
	}
	return rc;
}

static int run_wrap_phase(const struct storage_blk_ops *ops, void *ctx,
			  const struct storage_blk_info *info,
			  uint64_t epoch, uint32_t queue_depth, int write_mode,
			  uint32_t *wrap_ops_out, uint32_t *wrap_crc_out,
			  struct storage_batch_stats *bstats_out,
			  uint64_t *bytes_written, uint64_t *bytes_read,
			  uint32_t *flushes)
{
	uint32_t nblks = choose_wrap_blocks(info);
	size_t total_bytes = (size_t)nblks * STORAGE_BLOCK_SIZE;
	uint8_t *pool = NULL;
	struct storage_batch_op *bops = NULL;
	struct storage_batch_stats wstats = { 0, 0, 0 };
	struct storage_batch_stats rstats = { 0, 0, 0 };
	uint32_t i, crc = 0;
	int rc = 0;

	pool = (uint8_t *)ops->alloc_aligned(ctx, STORAGE_BLOCK_SIZE, total_bytes);
	bops = (struct storage_batch_op *)ops->alloc_aligned(ctx, 64u,
							     nblks * sizeof(*bops));
	if (!pool || !bops) {
		printf("STORAGE_TEST: FAIL reason=wrap_alloc_failed bytes=%zu\n", total_bytes);
		rc = -1;
		goto out;
	}

	if (write_mode) {
		for (i = 0; i < nblks; i++) {
			uint64_t lba = STORAGE_WRAP_BASE_LBA +
				       (uint64_t)i * STORAGE_SECTORS_PER_BLK;
			uint8_t *p = pool + (size_t)i * STORAGE_BLOCK_SIZE;
			fill_block_pattern(p, STORAGE_BLOCK_SIZE, lba, epoch, TAG_WRAP);
			bops[i].is_write = 1;
			bops[i].lba = lba;
			bops[i].bytes = STORAGE_BLOCK_SIZE;
			bops[i].buf = p;
		}
		rc = ops->batch_io(ctx, bops, nblks, queue_depth, &wstats);
		if (rc < 0 || wstats.completed != nblks) {
			printf("STORAGE_TEST: FAIL reason=wrap_write_failed rc=%d completed=%u/%u\n",
			       rc, wstats.completed, nblks);
			rc = -1;
			goto out;
		}
		*bytes_written += total_bytes;

		rc = ops->flush_sync(ctx);
		if (rc < 0) {
			printf("STORAGE_TEST: FAIL reason=wrap_flush_failed rc=%d\n", rc);
			goto out;
		}
		(*flushes)++;
	}

	/* Poison entire pool before pipelined read-back across the ring */
	memset(pool, POISON_BYTE_B, total_bytes);
	for (i = 0; i < nblks; i++) {
		uint64_t lba = STORAGE_WRAP_BASE_LBA +
			       (uint64_t)i * STORAGE_SECTORS_PER_BLK;
		bops[i].is_write = 0;
		bops[i].lba = lba;
		bops[i].bytes = STORAGE_BLOCK_SIZE;
		bops[i].buf = pool + (size_t)i * STORAGE_BLOCK_SIZE;
	}
	rc = ops->batch_io(ctx, bops, nblks, queue_depth, &rstats);
	if (rc < 0 || rstats.completed != nblks) {
		printf("STORAGE_TEST: FAIL reason=wrap_read_failed rc=%d completed=%u/%u\n",
		       rc, rstats.completed, nblks);
		rc = -1;
		goto out;
	}
	*bytes_read += total_bytes;

	for (i = 0; i < nblks; i++) {
		uint64_t lba = STORAGE_WRAP_BASE_LBA +
			       (uint64_t)i * STORAGE_SECTORS_PER_BLK;
		uint8_t *p = pool + (size_t)i * STORAGE_BLOCK_SIZE;
		size_t mm = 0;
		if (verify_block_pattern(p, STORAGE_BLOCK_SIZE, lba, epoch, TAG_WRAP, &mm) != 0) {
			printf("STORAGE_TEST: FAIL reason=wrap_verify_mismatch lba=%" PRIu64 " byte=%zu\n",
			       lba, mm);
			rc = -1;
			goto out;
		}
		crc = storage_crc32c(crc, p, STORAGE_BLOCK_SIZE);
	}

	*wrap_ops_out = write_mode ? (nblks * 2u) : nblks;
	*wrap_crc_out = crc;
	bstats_out->completed = wstats.completed + rstats.completed;
	bstats_out->max_inflight = wstats.max_inflight > rstats.max_inflight
					? wstats.max_inflight
					: rstats.max_inflight;
	bstats_out->enospc_retries = wstats.enospc_retries + rstats.enospc_retries;
	rc = 0;

out:
	if (bops)
		ops->free_aligned(ctx, bops);
	if (pool)
		ops->free_aligned(ctx, pool);
	return rc;
}

static int run_one_rw_round(const struct storage_blk_ops *ops, void *ctx,
			    const struct storage_blk_info *info,
			    const struct storage_guard_hdr *guard,
			    uint8_t *blk0, uint8_t *io_buf,
			    uint32_t round_idx, uint64_t epoch,
			    uint32_t queue_depth)
{
	uint64_t t_start, t0, t1;
	uint64_t sqlite_ns = 0, sg_ns = 0, wrap_ns = 0, verify_ns = 0, elapsed_ns = 0;
	uint64_t bytes_written = 0, bytes_read = 0;
	uint32_t flushes = 0;
	uint32_t sqlite_writes = 0, sqlite_reads = 0, sqlite_flushes = 0;
	uint32_t sqlite_crc = 0, sg_ops = 0, sg_crc = 0, wrap_ops = 0, wrap_crc = 0;
	uint32_t sentinel_crc = 0;
	struct storage_batch_stats bstats = { 0, 0, 0 };
	struct storage_manifest man;
	uint32_t i;
	int rc;

	t_start = ops->mono_ns(ctx);

	/* Phase 1: Real SQLite 3 OLTP + WAL + checkpoint trace replay */
	t0 = ops->mono_ns(ctx);
	for (i = 0; i < SQLITE_TRACE_OP_COUNT; i++) {
		const struct sqlite_trace_op *op = &g_sqlite_trace_ops[i];
		size_t op_bytes = (size_t)op->sectors * STORAGE_SECTOR_SIZE;

		if (op->op == SQLITE_TRACE_OP_WRITE) {
			if (op_bytes == 0 || op_bytes > TRACE_BUF_SZ) {
				printf("STORAGE_TEST: FAIL reason=trace_op_too_large idx=%u bytes=%zu\n",
				       i, op_bytes);
				return -1;
			}
			rc = decode_rle_zeros(g_sqlite_trace_blob, SQLITE_TRACE_BLOB_SIZE,
					      op->blob_off, io_buf, op_bytes);
			if (rc < 0) {
				printf("STORAGE_TEST: FAIL reason=trace_rle_decode_failed idx=%u\n", i);
				return -1;
			}
			if (storage_crc32c(0, io_buf, op_bytes) != op->crc32c) {
				printf("STORAGE_TEST: FAIL reason=trace_decode_crc_mismatch idx=%u\n", i);
				return -1;
			}
			rc = ops->write_sync(ctx, op->lba, io_buf, op_bytes);
			if (rc < 0) {
				printf("STORAGE_TEST: FAIL reason=trace_write_failed idx=%u lba=%u rc=%d\n",
				       i, op->lba, rc);
				return -1;
			}
			bytes_written += op_bytes;
			sqlite_writes++;
		} else if (op->op == SQLITE_TRACE_OP_READ) {
			uint32_t got_crc;
			if (op_bytes == 0 || op_bytes > TRACE_BUF_SZ) {
				printf("STORAGE_TEST: FAIL reason=trace_read_too_large idx=%u\n", i);
				return -1;
			}
			memset(io_buf, POISON_BYTE_A, op_bytes);
			rc = ops->read_sync(ctx, op->lba, io_buf, op_bytes);
			if (rc < 0) {
				printf("STORAGE_TEST: FAIL reason=trace_read_failed idx=%u lba=%u rc=%d\n",
				       i, op->lba, rc);
				return -1;
			}
			got_crc = storage_crc32c(0, io_buf, op_bytes);
			if (got_crc != op->crc32c) {
				printf("STORAGE_TEST: FAIL reason=trace_read_crc_mismatch idx=%u lba=%u got=0x%08x exp=0x%08x\n",
				       i, op->lba, got_crc, op->crc32c);
				return -1;
			}
			bytes_read += op_bytes;
			sqlite_reads++;
		} else if (op->op == SQLITE_TRACE_OP_FLUSH) {
			rc = ops->flush_sync(ctx);
			if (rc < 0) {
				printf("STORAGE_TEST: FAIL reason=trace_flush_failed idx=%u rc=%d\n",
				       i, rc);
				return -1;
			}
			flushes++;
			sqlite_flushes++;
		}
	}
	t1 = ops->mono_ns(ctx);
	sqlite_ns = t1 - t0;

	/* Verify final SQLite DB image on disk */
	t0 = ops->mono_ns(ctx);
	rc = verify_sqlite_final(ops, ctx, io_buf, &sqlite_crc, &bytes_read);
	if (rc < 0)
		return -1;
	t1 = ops->mono_ns(ctx);
	verify_ns += (t1 - t0);

	/* Phase 2: Scatter-gather multi-segment I/O */
	t0 = ops->mono_ns(ctx);
	rc = run_sg_phase(ops, ctx, info, epoch, 1, &sg_ops, &sg_crc,
			  &bytes_written, &bytes_read, &flushes);
	if (rc < 0)
		return -1;
	t1 = ops->mono_ns(ctx);
	sg_ns = t1 - t0;

	/* Phase 3: Queue wrap-around & pipelined inflight I/O */
	t0 = ops->mono_ns(ctx);
	rc = run_wrap_phase(ops, ctx, info, epoch, queue_depth, 1,
			    &wrap_ops, &wrap_crc, &bstats,
			    &bytes_written, &bytes_read, &flushes);
	if (rc < 0)
		return -1;
	t1 = ops->mono_ns(ctx);
	wrap_ns = t1 - t0;

	/* Phase 4: RO sentinel write, OOB rejection check, commit manifest + final flush */
	t0 = ops->mono_ns(ctx);
	fill_block_pattern(io_buf, STORAGE_BLOCK_SIZE, STORAGE_SENTINEL_LBA, epoch, TAG_SENTINEL);
	sentinel_crc = storage_crc32c(0, io_buf, STORAGE_BLOCK_SIZE);
	rc = ops->write_sync(ctx, STORAGE_SENTINEL_LBA, io_buf, STORAGE_BLOCK_SIZE);
	if (rc < 0) {
		printf("STORAGE_TEST: FAIL reason=sentinel_write_failed rc=%d\n", rc);
		return -1;
	}
	bytes_written += STORAGE_BLOCK_SIZE;

	/* Verify out-of-bounds read is rejected (prevent silent error) */
	memset(io_buf, POISON_BYTE_A, STORAGE_BLOCK_SIZE);
	rc = ops->try_oob_read(ctx, info->sectors, io_buf, STORAGE_BLOCK_SIZE);
	if (rc == 0) {
		printf("STORAGE_TEST: FAIL reason=oob_read_not_rejected lba=%" PRIu64 "\n",
		       info->sectors);
		return -1;
	}

	/* Write commit manifest into LBA 1 (bytes 512..1023 of block 0) while keeping LBA 0 intact */
	memset(&man, 0, sizeof(man));
	memcpy(man.magic, STORAGE_MANIFEST_MAGIC, STORAGE_MANIFEST_MLEN);
	man.disk_id = guard->disk_id;
	man.run_epoch = epoch;
	man.trace_ops_count = SQLITE_TRACE_OP_COUNT;
	man.trace_flushes = sqlite_flushes;
	man.db_file_bytes = SQLITE_DB_FINAL_BYTES;
	man.wal_file_bytes = SQLITE_WAL_FINAL_BYTES;
	man.sqlite_crc32c = sqlite_crc;
	man.sg_crc32c = sg_crc;
	man.wrap_crc32c = wrap_crc;
	man.sentinel_crc32c = sentinel_crc;
	man.manifest_crc32c = storage_crc32c(0, &man, offsetof(struct storage_manifest, manifest_crc32c));

	memcpy(blk0 + STORAGE_SECTOR_SIZE, &man, sizeof(man));
	rc = ops->write_sync(ctx, STORAGE_GUARD_LBA, blk0, STORAGE_BLOCK_SIZE);
	if (rc < 0) {
		printf("STORAGE_TEST: FAIL reason=manifest_write_failed rc=%d\n", rc);
		return -1;
	}
	bytes_written += STORAGE_BLOCK_SIZE;

	rc = ops->flush_sync(ctx);
	if (rc < 0) {
		printf("STORAGE_TEST: FAIL reason=final_flush_failed rc=%d\n", rc);
		return -1;
	}
	flushes++;

	/* Read back block 0 into poisoned buffer and verify manifest persisted */
	memset(io_buf, POISON_BYTE_B, STORAGE_BLOCK_SIZE);
	rc = ops->read_sync(ctx, STORAGE_GUARD_LBA, io_buf, STORAGE_BLOCK_SIZE);
	if (rc < 0 || memcmp(io_buf, blk0, STORAGE_BLOCK_SIZE) != 0) {
		printf("STORAGE_TEST: FAIL reason=manifest_readback_mismatch rc=%d\n", rc);
		return -1;
	}
	bytes_read += STORAGE_BLOCK_SIZE;
	t1 = ops->mono_ns(ctx);
	verify_ns += (t1 - t0);

	elapsed_ns = t1 - t_start;
	printf("STORAGE_ROUND: {\"backend\":\"%s\",\"mode\":\"rw\",\"round\":%u,"
	       "\"epoch\":%" PRIu64 ",\"queue_desc\":%u,\"sqlite_ops\":%u,"
	       "\"sqlite_writes\":%u,\"sqlite_reads\":%u,\"sqlite_flushes\":%u,"
	       "\"sg_ops\":%u,\"wrap_ops\":%u,\"wrap_max_inflight\":%u,"
	       "\"wrap_enospc\":%u,\"bytes_written\":%" PRIu64 ","
	       "\"bytes_read\":%" PRIu64 ",\"flushes\":%u,"
	       "\"elapsed_ns\":%" PRIu64 ",\"sqlite_ns\":%" PRIu64 ","
	       "\"sg_ns\":%" PRIu64 ",\"wrap_ns\":%" PRIu64 ","
	       "\"verify_ns\":%" PRIu64 ",\"sqlite_crc\":\"0x%08x\","
	       "\"sg_crc\":\"0x%08x\",\"wrap_crc\":\"0x%08x\"}\n",
	       info->backend_name, round_idx, epoch, info->queue_desc,
	       SQLITE_TRACE_OP_COUNT, sqlite_writes, sqlite_reads, sqlite_flushes,
	       sg_ops, wrap_ops, bstats.max_inflight, bstats.enospc_retries,
	       bytes_written, bytes_read, flushes, elapsed_ns, sqlite_ns,
	       sg_ns, wrap_ns, verify_ns, sqlite_crc, sg_crc, wrap_crc);
	return 0;
}

static int run_verify_ro(const struct storage_blk_ops *ops, void *ctx,
			 const struct storage_blk_info *info,
			 const struct storage_guard_hdr *guard,
			 const uint8_t *blk0, uint8_t *io_buf,
			 uint64_t expected_epoch, uint32_t queue_depth)
{
	uint64_t t_start, t0, t1;
	uint64_t sg_ns = 0, wrap_ns = 0, verify_ns = 0, elapsed_ns = 0;
	uint64_t bytes_read = 0, bytes_written = 0;
	uint32_t flushes = 0;
	uint32_t sqlite_crc = 0, sg_ops = 0, sg_crc = 0, wrap_ops = 0, wrap_crc = 0;
	struct storage_batch_stats bstats = { 0, 0, 0 };
	struct storage_manifest man;
	uint32_t calc_crc, sent_crc;
	uint8_t *inv_buf = NULL;
	size_t i, mm = 0;
	int rc;

	t_start = ops->mono_ns(ctx);

	if (!info->read_only) {
		printf("STORAGE_TEST: FAIL reason=expected_readonly_device\n");
		return -1;
	}

	memcpy(&man, blk0 + STORAGE_SECTOR_SIZE, sizeof(man));
	if (memcmp(man.magic, STORAGE_MANIFEST_MAGIC, STORAGE_MANIFEST_MLEN) != 0) {
		printf("STORAGE_TEST: FAIL reason=manifest_magic_mismatch\n");
		return -1;
	}
	calc_crc = storage_crc32c(0, &man, offsetof(struct storage_manifest, manifest_crc32c));
	if (man.manifest_crc32c != calc_crc) {
		printf("STORAGE_TEST: FAIL reason=manifest_crc_mismatch got=0x%08x calc=0x%08x\n",
		       man.manifest_crc32c, calc_crc);
		return -1;
	}
	if (man.disk_id != guard->disk_id) {
		printf("STORAGE_TEST: FAIL reason=manifest_disk_id_mismatch\n");
		return -1;
	}
	if (expected_epoch != 0 && man.run_epoch != expected_epoch) {
		printf("STORAGE_TEST: FAIL reason=manifest_epoch_mismatch got=%" PRIu64 " exp=%" PRIu64 "\n",
		       man.run_epoch, expected_epoch);
		return -1;
	}

	/* 1. Verify sentinel, attempt RO write (MUST fail), re-read sentinel unchanged */
	t0 = ops->mono_ns(ctx);
	memset(io_buf, POISON_BYTE_A, STORAGE_BLOCK_SIZE);
	rc = ops->read_sync(ctx, STORAGE_SENTINEL_LBA, io_buf, STORAGE_BLOCK_SIZE);
	if (rc < 0) {
		printf("STORAGE_TEST: FAIL reason=ro_sentinel_read_failed rc=%d\n", rc);
		return -1;
	}
	bytes_read += STORAGE_BLOCK_SIZE;
	sent_crc = storage_crc32c(0, io_buf, STORAGE_BLOCK_SIZE);
	if (sent_crc != man.sentinel_crc32c ||
	    verify_block_pattern(io_buf, STORAGE_BLOCK_SIZE, STORAGE_SENTINEL_LBA,
				 man.run_epoch, TAG_SENTINEL, &mm) != 0) {
		printf("STORAGE_TEST: FAIL reason=ro_sentinel_initial_mismatch crc=0x%08x exp=0x%08x\n",
		       sent_crc, man.sentinel_crc32c);
		return -1;
	}

	inv_buf = (uint8_t *)ops->alloc_aligned(ctx, STORAGE_BLOCK_SIZE, STORAGE_BLOCK_SIZE);
	if (!inv_buf) {
		printf("STORAGE_TEST: FAIL reason=ro_inv_alloc_failed\n");
		return -1;
	}
	for (i = 0; i < STORAGE_BLOCK_SIZE; i++)
		inv_buf[i] = (uint8_t)(~io_buf[i]);

	rc = ops->try_ro_write(ctx, STORAGE_SENTINEL_LBA, inv_buf, STORAGE_BLOCK_SIZE);
	ops->free_aligned(ctx, inv_buf);
	if (rc == 0) {
		printf("STORAGE_TEST: FAIL reason=ro_write_not_rejected\n");
		return -1;
	}

	/* Re-read sentinel into poisoned buffer to prove rejected write left disk untouched */
	memset(io_buf, POISON_BYTE_B, STORAGE_BLOCK_SIZE);
	rc = ops->read_sync(ctx, STORAGE_SENTINEL_LBA, io_buf, STORAGE_BLOCK_SIZE);
	if (rc < 0) {
		printf("STORAGE_TEST: FAIL reason=ro_sentinel_reread_failed rc=%d\n", rc);
		return -1;
	}
	bytes_read += STORAGE_BLOCK_SIZE;
	if (storage_crc32c(0, io_buf, STORAGE_BLOCK_SIZE) != man.sentinel_crc32c) {
		printf("STORAGE_TEST: FAIL reason=ro_sentinel_mutated_after_rejected_write\n");
		return -1;
	}

	/* 2. Verify SQLite final DB (+ WAL) persisted across VM shutdown/reboot */
	rc = verify_sqlite_final(ops, ctx, io_buf, &sqlite_crc, &bytes_read);
	if (rc < 0)
		return -1;
	if (sqlite_crc != man.sqlite_crc32c) {
		printf("STORAGE_TEST: FAIL reason=ro_sqlite_manifest_mismatch\n");
		return -1;
	}

	/* Verify OOB read still fails in RO mode */
	memset(io_buf, POISON_BYTE_A, STORAGE_BLOCK_SIZE);
	rc = ops->try_oob_read(ctx, info->sectors, io_buf, STORAGE_BLOCK_SIZE);
	if (rc == 0) {
		printf("STORAGE_TEST: FAIL reason=ro_oob_read_not_rejected\n");
		return -1;
	}
	t1 = ops->mono_ns(ctx);
	verify_ns = t1 - t0;

	/* 3. Verify SG region persisted byte-for-byte */
	t0 = ops->mono_ns(ctx);
	rc = run_sg_phase(ops, ctx, info, man.run_epoch, 0, &sg_ops, &sg_crc,
			  &bytes_written, &bytes_read, &flushes);
	if (rc < 0)
		return -1;
	if (sg_crc != man.sg_crc32c) {
		printf("STORAGE_TEST: FAIL reason=ro_sg_crc_mismatch got=0x%08x exp=0x%08x\n",
		       sg_crc, man.sg_crc32c);
		return -1;
	}
	t1 = ops->mono_ns(ctx);
	sg_ns = t1 - t0;

	/* 4. Verify queue-wrap region persisted byte-for-byte */
	t0 = ops->mono_ns(ctx);
	rc = run_wrap_phase(ops, ctx, info, man.run_epoch, queue_depth, 0,
			    &wrap_ops, &wrap_crc, &bstats,
			    &bytes_written, &bytes_read, &flushes);
	if (rc < 0)
		return -1;
	if (wrap_crc != man.wrap_crc32c) {
		printf("STORAGE_TEST: FAIL reason=ro_wrap_crc_mismatch got=0x%08x exp=0x%08x\n",
		       wrap_crc, man.wrap_crc32c);
		return -1;
	}
	t1 = ops->mono_ns(ctx);
	wrap_ns = t1 - t0;

	elapsed_ns = t1 - t_start;
	printf("STORAGE_ROUND: {\"backend\":\"%s\",\"mode\":\"verify-ro\",\"round\":1,"
	       "\"epoch\":%" PRIu64 ",\"queue_desc\":%u,\"ro_write_rejected\":true,"
	       "\"sg_ops\":%u,\"wrap_ops\":%u,\"wrap_max_inflight\":%u,"
	       "\"wrap_enospc\":%u,\"bytes_written\":0,\"bytes_read\":%" PRIu64 ","
	       "\"flushes\":0,\"elapsed_ns\":%" PRIu64 ",\"sg_ns\":%" PRIu64 ","
	       "\"wrap_ns\":%" PRIu64 ",\"verify_ns\":%" PRIu64 ","
	       "\"sqlite_crc\":\"0x%08x\",\"sg_crc\":\"0x%08x\",\"wrap_crc\":\"0x%08x\"}\n",
	       info->backend_name, man.run_epoch, info->queue_desc,
	       sg_ops, wrap_ops, bstats.max_inflight, bstats.enospc_retries,
	       bytes_read, elapsed_ns, sg_ns, wrap_ns, verify_ns,
	       sqlite_crc, sg_crc, wrap_crc);
	return 0;
}

int storage_run_acceptance(const struct storage_blk_ops *ops,
			   void *ctx,
			   const struct storage_blk_info *info,
			   const struct storage_run_cfg *cfg)
{
	struct storage_guard_hdr guard;
	uint8_t *blk0 = NULL;
	uint8_t *io_buf = NULL;
	uint32_t r;
	int rc = -1;

	blk0 = (uint8_t *)ops->alloc_aligned(ctx, STORAGE_BLOCK_SIZE, STORAGE_BLOCK_SIZE);
	io_buf = (uint8_t *)ops->alloc_aligned(ctx, STORAGE_BLOCK_SIZE, TRACE_BUF_SZ);
	if (!blk0 || !io_buf) {
		printf("STORAGE_TEST: FAIL reason=core_alloc_failed\n");
		goto out;
	}

	if (read_and_verify_guard(ops, ctx, info, blk0, &guard) < 0)
		goto out;

	if (cfg->mode == STORAGE_MODE_RW) {
		if (info->read_only) {
			printf("STORAGE_TEST: FAIL reason=device_is_readonly_in_rw_mode\n");
			goto out;
		}
		if (!info->supports_flush) {
			printf("STORAGE_TEST: FAIL reason=device_missing_flush_support\n");
			goto out;
		}
		for (r = 0; r < cfg->rounds; r++) {
			rc = run_one_rw_round(ops, ctx, info, &guard, blk0, io_buf,
					      r + 1u, cfg->start_epoch + r,
					      cfg->queue_depth);
			if (rc < 0)
				goto out;
		}
		printf("STORAGE_TEST: PASS mode=rw backend=%s rounds=%u last_epoch=%" PRIu64 "\n",
		       info->backend_name, cfg->rounds, cfg->start_epoch + cfg->rounds - 1u);
		rc = 0;
	} else {
		rc = run_verify_ro(ops, ctx, info, &guard, blk0, io_buf,
				   cfg->start_epoch, cfg->queue_depth);
		if (rc == 0) {
			printf("STORAGE_TEST: PASS mode=verify-ro backend=%s\n",
			       info->backend_name);
		}
	}

out:
	if (io_buf)
		ops->free_aligned(ctx, io_buf);
	if (blk0)
		ops->free_aligned(ctx, blk0);
	return rc;
}
