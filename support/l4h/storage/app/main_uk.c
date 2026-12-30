/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Standalone Unikraft ukboot -> ukblkdev storage acceptance application.
 * Shares common/storage_core.c and common/trace_sqlite.h with the Linux
 * O_DIRECT/fsync paired runner.
 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <uk/alloc.h>
#include <uk/blkdev.h>
#include <uk/blkreq.h>
#include <uk/plat/time.h>

#include "../common/storage_blk.h"
#include "../common/storage_core.h"

#define UK_STORAGE_MAX_INFLIGHT 64u
#define UK_STORAGE_TIMEOUT_NS   (30ULL * 1000000000ULL)

struct uk_blk_ctx {
	struct uk_blkdev *dev;
	struct uk_alloc *alloc;
	uint16_t queue_id;
	uint16_t nb_desc;
	uint32_t ssize;
	uint32_t max_req_bytes;
	uint32_t ioalign;
	int use_intr;
};

static inline void cpu_relax(void)
{
#if defined(__x86_64__) || defined(__i386__)
	__asm__ __volatile__("pause" ::: "memory");
#else
	__asm__ __volatile__("" ::: "memory");
#endif
}

static void uk_blk_intr_cb(struct uk_blkdev *dev, uint16_t queue_id, void *argp)
{
	(void)argp;
	uk_blkdev_queue_finish_reqs(dev, queue_id);
}

static uint64_t uk_mono_ns(void *vctx)
{
	(void)vctx;
	return (uint64_t)ukplat_monotonic_clock();
}

static void *uk_alloc_aligned_cb(void *vctx, size_t align, size_t size)
{
	struct uk_blk_ctx *ctx = (struct uk_blk_ctx *)vctx;

	if (align < STORAGE_BLOCK_SIZE)
		align = STORAGE_BLOCK_SIZE;
	return uk_memalign(ctx->alloc, align, size);
}

static void uk_free_aligned_cb(void *vctx, void *ptr)
{
	struct uk_blk_ctx *ctx = (struct uk_blk_ctx *)vctx;

	uk_free(ctx->alloc, ptr);
}

static int uk_submit_and_wait_one(struct uk_blk_ctx *ctx, enum uk_blkreq_op op,
				  uint64_t start_sector, uint64_t nb_sectors,
				  void *buf)
{
	struct uk_blkreq req;
	uint64_t deadline;
	int rc;

	uk_blkreq_init(&req, op, (__sector)start_sector, (__sector)nb_sectors,
		       buf, NULL, NULL);

	deadline = uk_mono_ns(ctx) + UK_STORAGE_TIMEOUT_NS;
	for (;;) {
		rc = uk_blkdev_queue_submit_one(ctx->dev, ctx->queue_id, &req);
		if (uk_blkdev_status_successful(rc))
			break;
		if (rc == -ENOSPC || uk_blkdev_status_notready(rc)) {
			if (!ctx->use_intr)
				uk_blkdev_queue_finish_reqs(ctx->dev, ctx->queue_id);
			if (uk_mono_ns(ctx) >= deadline)
				return -ETIMEDOUT;
			cpu_relax();
			continue;
		}
		return (rc < 0) ? rc : -EIO;
	}

	while (!uk_blkreq_is_done(&req)) {
		if (!ctx->use_intr) {
			rc = uk_blkdev_queue_finish_reqs(ctx->dev, ctx->queue_id);
			if (rc < 0)
				return rc;
		}
		if (uk_mono_ns(ctx) >= deadline)
			return -ETIMEDOUT;
		cpu_relax();
	}

	return req.result;
}

static int uk_rw_sync(struct uk_blk_ctx *ctx, enum uk_blkreq_op op,
		      uint64_t lba_512, void *buf, size_t bytes)
{
	uint8_t *p = (uint8_t *)buf;
	size_t rem = bytes;
	uint64_t byte_off = lba_512 * STORAGE_SECTOR_SIZE;
	uint32_t step_max = ctx->max_req_bytes;

	if (step_max < ctx->ssize)
		step_max = ctx->ssize;

	while (rem > 0) {
		size_t chunk = rem > step_max ? step_max : rem;
		uint64_t start_sec = byte_off / ctx->ssize;
		uint64_t nb_sec = chunk / ctx->ssize;
		int rc;

		if ((byte_off % ctx->ssize) != 0 || (chunk % ctx->ssize) != 0)
			return -EINVAL;
		rc = uk_submit_and_wait_one(ctx, op, start_sec, nb_sec, p);
		if (rc < 0)
			return rc;
		p += chunk;
		byte_off += chunk;
		rem -= chunk;
	}
	return 0;
}

static int uk_read_sync(void *vctx, uint64_t lba, void *buf, size_t bytes)
{
	return uk_rw_sync((struct uk_blk_ctx *)vctx, UK_BLKREQ_READ, lba, buf, bytes);
}

static int uk_write_sync(void *vctx, uint64_t lba, const void *buf, size_t bytes)
{
	return uk_rw_sync((struct uk_blk_ctx *)vctx, UK_BLKREQ_WRITE,
			  lba, (void *)(uintptr_t)buf, bytes);
}

static int uk_flush_sync(void *vctx)
{
	struct uk_blk_ctx *ctx = (struct uk_blk_ctx *)vctx;

	return uk_submit_and_wait_one(ctx, UK_BLKREQ_FFLUSH, 0, 0, NULL);
}

/*
 * Exercise multi-page scatter-gather in ukblkdev/virtio-blk:
 * Deliberately offset the multi-page buffer across 4 KiB page boundaries
 * (when device ioalign permits) so uk_sglist_append traverses N+1 physical
 * pages for an N-page request.
 */
static int uk_sg_rw(struct uk_blk_ctx *ctx, int is_write, uint64_t lba,
		    const struct storage_iov *iov, size_t iovcnt)
{
	size_t i, total = 0, page_off = 0, pos = 0;
	uint8_t *raw;
	uint8_t *buf;
	int rc;

	for (i = 0; i < iovcnt; i++)
		total += iov[i].len;
	if (total == 0)
		return -EINVAL;

	if (ctx->ioalign <= STORAGE_SECTOR_SIZE)
		page_off = STORAGE_SECTOR_SIZE;
	else if (ctx->ioalign < STORAGE_BLOCK_SIZE)
		page_off = ctx->ioalign;
	else
		page_off = 0;

	raw = (uint8_t *)uk_memalign(ctx->alloc, STORAGE_BLOCK_SIZE,
				     total + STORAGE_BLOCK_SIZE);
	if (!raw)
		return -ENOMEM;
	buf = raw + page_off;

	if (is_write) {
		for (i = 0; i < iovcnt; i++) {
			memcpy(buf + pos, iov[i].base, iov[i].len);
			pos += iov[i].len;
		}
		rc = uk_rw_sync(ctx, UK_BLKREQ_WRITE, lba, buf, total);
	} else {
		memset(buf, 0xA5, total);
		rc = uk_rw_sync(ctx, UK_BLKREQ_READ, lba, buf, total);
		if (rc == 0) {
			for (i = 0; i < iovcnt; i++) {
				memcpy(iov[i].base, buf + pos, iov[i].len);
				pos += iov[i].len;
			}
		}
	}

	uk_free(ctx->alloc, raw);
	return rc;
}

static int uk_sg_write_sync(void *vctx, uint64_t lba,
			    const struct storage_iov *iov, size_t iovcnt)
{
	return uk_sg_rw((struct uk_blk_ctx *)vctx, 1, lba, iov, iovcnt);
}

static int uk_sg_read_sync(void *vctx, uint64_t lba,
			   const struct storage_iov *iov, size_t iovcnt)
{
	return uk_sg_rw((struct uk_blk_ctx *)vctx, 0, lba, iov, iovcnt);
}

static int uk_batch_io(void *vctx, const struct storage_batch_op *ops,
		       size_t count, uint32_t max_inflight,
		       struct storage_batch_stats *stats)
{
	struct uk_blk_ctx *ctx = (struct uk_blk_ctx *)vctx;
	struct uk_blkreq slots[UK_STORAGE_MAX_INFLIGHT];
	uint8_t active[UK_STORAGE_MAX_INFLIGHT];
	uint32_t depth;
	uint32_t inflight = 0;
	size_t next = 0;
	int first_err = 0;
	uint64_t deadline;

	memset(active, 0, sizeof(active));
	stats->completed = 0;
	stats->max_inflight = 0;
	stats->enospc_retries = 0;

	/* Each virtio-blk request uses at least 3 descriptors (hdr + data + status). */
	depth = (ctx->nb_desc >= 6u) ? (uint32_t)(ctx->nb_desc / 3u - 1u) : 1u;
	if (max_inflight > 0 && depth > max_inflight)
		depth = max_inflight;
	if (depth > UK_STORAGE_MAX_INFLIGHT)
		depth = UK_STORAGE_MAX_INFLIGHT;
	if (depth < 1u)
		depth = 1u;

	deadline = uk_mono_ns(ctx) + UK_STORAGE_TIMEOUT_NS;

	while (stats->completed < count) {
		/* Submit up to `depth` concurrent requests to wrap the virtqueue ring. */
		while (first_err == 0 && next < count && inflight < depth) {
			uint32_t s = 0;
			uint64_t byte_off = ops[next].lba * STORAGE_SECTOR_SIZE;
			uint64_t start_sec = byte_off / ctx->ssize;
			uint64_t nb_sec = ops[next].bytes / ctx->ssize;
			int rc;

			while (s < depth && active[s])
				s++;
			if (s >= depth)
				break;

			uk_blkreq_init(&slots[s],
				       ops[next].is_write ? UK_BLKREQ_WRITE : UK_BLKREQ_READ,
				       (__sector)start_sec, (__sector)nb_sec,
				       ops[next].buf, NULL, NULL);

			rc = uk_blkdev_queue_submit_one(ctx->dev, ctx->queue_id, &slots[s]);
			if (uk_blkdev_status_successful(rc)) {
				active[s] = 1;
				inflight++;
				if (inflight > stats->max_inflight)
					stats->max_inflight = inflight;
				next++;
				if (!uk_blkdev_status_more(rc))
					break;
			} else if (rc == -ENOSPC || uk_blkdev_status_notready(rc)) {
				stats->enospc_retries++;
				break;
			} else {
				first_err = (rc < 0) ? rc : -EIO;
				break;
			}
		}

		/* Reap completed requests. */
		if (!ctx->use_intr) {
			int rc = uk_blkdev_queue_finish_reqs(ctx->dev, ctx->queue_id);
			if (rc < 0 && first_err == 0)
				first_err = rc;
		}

		uint32_t reaped = 0;
		for (uint32_t s = 0; s < depth; s++) {
			if (active[s] && uk_blkreq_is_done(&slots[s])) {
				if (slots[s].result < 0 && first_err == 0)
					first_err = slots[s].result;
				active[s] = 0;
				inflight--;
				stats->completed++;
				reaped++;
			}
		}

		if (first_err != 0 && inflight == 0)
			return first_err;

		if (reaped == 0) {
			if (uk_mono_ns(ctx) >= deadline)
				return -ETIMEDOUT;
			cpu_relax();
		}
	}

	return first_err;
}

static int uk_try_ro_write(void *vctx, uint64_t lba, const void *buf, size_t bytes)
{
	struct uk_blk_ctx *ctx = (struct uk_blk_ctx *)vctx;
	uint64_t start_sec = (lba * STORAGE_SECTOR_SIZE) / ctx->ssize;
	uint64_t nb_sec = bytes / ctx->ssize;

	return uk_submit_and_wait_one(ctx, UK_BLKREQ_WRITE, start_sec, nb_sec,
				      (void *)(uintptr_t)buf);
}

static int uk_try_oob_read(void *vctx, uint64_t lba, void *buf, size_t bytes)
{
	struct uk_blk_ctx *ctx = (struct uk_blk_ctx *)vctx;
	uint64_t start_sec = (lba * STORAGE_SECTOR_SIZE) / ctx->ssize;
	uint64_t nb_sec = bytes / ctx->ssize;

	return uk_submit_and_wait_one(ctx, UK_BLKREQ_READ, start_sec, nb_sec, buf);
}

static const struct storage_blk_ops g_uk_ops = {
	.read_sync = uk_read_sync,
	.write_sync = uk_write_sync,
	.flush_sync = uk_flush_sync,
	.sg_write_sync = uk_sg_write_sync,
	.sg_read_sync = uk_sg_read_sync,
	.batch_io = uk_batch_io,
	.try_ro_write = uk_try_ro_write,
	.try_oob_read = uk_try_oob_read,
	.mono_ns = uk_mono_ns,
	.alloc_aligned = uk_alloc_aligned_cb,
	.free_aligned = uk_free_aligned_cb,
};

int main(int argc, char *argv[])
{
	unsigned int dev_id = 0;
	int use_intr = 0;
	struct storage_run_cfg cfg = {
		.mode = STORAGE_MODE_RW,
		.start_epoch = 1u,
		.rounds = 1u,
		.queue_depth = 16u,
	};
	struct uk_blkdev *dev;
	struct uk_blkdev_info dev_info;
	struct uk_blkdev_conf dev_conf;
	struct uk_blkdev_queue_info qinfo;
	struct uk_blkdev_queue_conf qconf;
	struct uk_blk_ctx ctx;
	struct storage_blk_info info;
	uint16_t nb_desc;
	int i, rc;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
			const char *m = argv[++i];
			if (strcmp(m, "rw") == 0)
				cfg.mode = STORAGE_MODE_RW;
			else if (strcmp(m, "verify-ro") == 0)
				cfg.mode = STORAGE_MODE_VERIFY_RO;
			else {
				printf("STORAGE_TEST: FAIL reason=unknown_mode arg=%s\n", m);
				return 1;
			}
		} else if (strcmp(argv[i], "--epoch") == 0 && i + 1 < argc) {
			cfg.start_epoch = strtoull(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--rounds") == 0 && i + 1 < argc) {
			cfg.rounds = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--queue-depth") == 0 && i + 1 < argc) {
			cfg.queue_depth = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--dev") == 0 && i + 1 < argc) {
			dev_id = (unsigned int)strtoul(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--intr") == 0) {
			use_intr = 1;
		}
	}

	if (cfg.rounds == 0)
		cfg.rounds = 1u;

	if (uk_blkdev_count() == 0) {
		printf("STORAGE_TEST: FAIL reason=no_ukblkdev_found\n");
		return 1;
	}

	dev = uk_blkdev_get(dev_id);
	if (!dev) {
		printf("STORAGE_TEST: FAIL reason=ukblkdev_get_failed id=%u count=%u\n",
		       dev_id, uk_blkdev_count());
		return 1;
	}

	rc = uk_blkdev_get_info(dev, &dev_info);
	if (rc < 0) {
		printf("STORAGE_TEST: FAIL reason=blkdev_get_info_failed rc=%d\n", rc);
		return 1;
	}

	memset(&dev_conf, 0, sizeof(dev_conf));
	dev_conf.nb_queues = 1;
	rc = uk_blkdev_configure(dev, &dev_conf);
	if (rc < 0) {
		printf("STORAGE_TEST: FAIL reason=blkdev_configure_failed rc=%d\n", rc);
		return 1;
	}

	rc = uk_blkdev_queue_get_info(dev, 0, &qinfo);
	if (rc < 0) {
		printf("STORAGE_TEST: FAIL reason=queue_get_info_failed rc=%d\n", rc);
		uk_blkdev_unconfigure(dev);
		return 1;
	}
	nb_desc = qinfo.nb_max ? qinfo.nb_max : 128u;

	memset(&qconf, 0, sizeof(qconf));
	qconf.a = uk_alloc_get_default();
	if (use_intr) {
		qconf.callback = uk_blk_intr_cb;
		qconf.callback_cookie = NULL;
	}

	rc = uk_blkdev_queue_configure(dev, 0, nb_desc, &qconf);
	if (rc < 0) {
		printf("STORAGE_TEST: FAIL reason=queue_configure_failed nb_desc=%u rc=%d\n",
		       nb_desc, rc);
		uk_blkdev_unconfigure(dev);
		return 1;
	}

	rc = uk_blkdev_start(dev);
	if (rc < 0) {
		printf("STORAGE_TEST: FAIL reason=blkdev_start_failed rc=%d\n", rc);
		uk_blkdev_queue_unconfigure(dev, 0);
		uk_blkdev_unconfigure(dev);
		return 1;
	}

	if (use_intr) {
		rc = uk_blkdev_queue_intr_enable(dev, 0);
		if (rc < 0) {
			printf("STORAGE_TEST: FAIL reason=queue_intr_enable_failed rc=%d\n", rc);
			uk_blkdev_stop(dev);
			uk_blkdev_queue_unconfigure(dev, 0);
			uk_blkdev_unconfigure(dev);
			return 1;
		}
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.dev = dev;
	ctx.alloc = uk_alloc_get_default();
	ctx.queue_id = 0;
	ctx.nb_desc = nb_desc;
	ctx.ssize = (uint32_t)uk_blkdev_ssize(dev);
	ctx.ioalign = (uint32_t)uk_blkdev_ioalign(dev);
	ctx.use_intr = use_intr;
	{
		uint64_t max_b = (uint64_t)uk_blkdev_max_sec_per_req(dev) * ctx.ssize;
		if (max_b == 0 || max_b > 64u * 1024u)
			max_b = 64u * 1024u;
		ctx.max_req_bytes = (uint32_t)max_b;
	}

	memset(&info, 0, sizeof(info));
	info.backend_name = "ukblkdev";
	info.sectors = ((uint64_t)uk_blkdev_sectors(dev) * ctx.ssize) / STORAGE_SECTOR_SIZE;
	info.sector_size = ctx.ssize;
	info.max_req_bytes = ctx.max_req_bytes;
	info.ioalign = ctx.ioalign;
	info.queue_desc = nb_desc;
	info.read_only = (uk_blkdev_mode(dev) == O_RDONLY) ? 1 : 0;
	info.supports_flush = 1;

	rc = storage_run_acceptance(&g_uk_ops, &ctx, &info, &cfg);

	if (use_intr)
		uk_blkdev_queue_intr_disable(dev, 0);
	uk_blkdev_stop(dev);
	uk_blkdev_queue_unconfigure(dev, 0);
	uk_blkdev_unconfigure(dev);

	return (rc == 0) ? 0 : 1;
}
