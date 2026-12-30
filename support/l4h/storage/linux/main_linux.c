/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Same-source Linux O_DIRECT/fsync storage acceptance runner and raw test-disk
 * initializer. Shares common/storage_core.c and common/trace_sqlite.h with the
 * Unikraft ukboot -> ukblkdev application.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "../common/storage_blk.h"
#include "../common/storage_core.h"

#define DEFAULT_DISK_SIZE_MB 32u
#define DEFAULT_DISK_ID      0x4C344853544F5231ULL /* "L4HSTOR1" */

struct linux_blk_ctx {
	int fd;
	const char *path;
	int is_blk;
	int read_only;
	uint64_t size_bytes;
};

static uint64_t linux_mono_ns(void *vctx)
{
	struct timespec ts;

	(void)vctx;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void *linux_alloc_aligned(void *vctx, size_t align, size_t size)
{
	void *ptr = NULL;

	(void)vctx;
	if (align < STORAGE_BLOCK_SIZE)
		align = STORAGE_BLOCK_SIZE;
	if (posix_memalign(&ptr, align, size) != 0)
		return NULL;
	return ptr;
}

static void linux_free_aligned(void *vctx, void *ptr)
{
	(void)vctx;
	free(ptr);
}

static int linux_read_sync(void *vctx, uint64_t lba, void *buf, size_t bytes)
{
	struct linux_blk_ctx *ctx = (struct linux_blk_ctx *)vctx;
	uint8_t *p = (uint8_t *)buf;
	off_t off = (off_t)(lba * STORAGE_SECTOR_SIZE);
	size_t done = 0;

	while (done < bytes) {
		ssize_t n = pread(ctx->fd, p + done, bytes - done, off + (off_t)done);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (n == 0)
			return -EIO;
		done += (size_t)n;
	}
	return 0;
}

static int linux_write_sync(void *vctx, uint64_t lba, const void *buf, size_t bytes)
{
	struct linux_blk_ctx *ctx = (struct linux_blk_ctx *)vctx;
	const uint8_t *p = (const uint8_t *)buf;
	off_t off = (off_t)(lba * STORAGE_SECTOR_SIZE);
	size_t done = 0;

	while (done < bytes) {
		ssize_t n = pwrite(ctx->fd, p + done, bytes - done, off + (off_t)done);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (n == 0)
			return -EIO;
		done += (size_t)n;
	}
	return 0;
}

static int linux_flush_sync(void *vctx)
{
	struct linux_blk_ctx *ctx = (struct linux_blk_ctx *)vctx;

	if (fsync(ctx->fd) != 0)
		return -errno;
	return 0;
}

static int linux_sg_rw(struct linux_blk_ctx *ctx, int is_write, uint64_t lba,
		       const struct storage_iov *iov, size_t iovcnt)
{
	struct iovec vec[32];
	size_t i, total = 0, done = 0;
	off_t off = (off_t)(lba * STORAGE_SECTOR_SIZE);

	if (iovcnt == 0 || iovcnt > 32u)
		return -EINVAL;
	for (i = 0; i < iovcnt; i++) {
		vec[i].iov_base = iov[i].base;
		vec[i].iov_len = iov[i].len;
		total += iov[i].len;
	}

	while (done < total) {
		struct iovec cur[32];
		size_t skip = done;
		size_t c = 0;
		ssize_t n;

		for (i = 0; i < iovcnt; i++) {
			if (skip >= vec[i].iov_len) {
				skip -= vec[i].iov_len;
				continue;
			}
			cur[c].iov_base = (uint8_t *)vec[i].iov_base + skip;
			cur[c].iov_len = vec[i].iov_len - skip;
			skip = 0;
			c++;
		}
		n = is_write
			? pwritev(ctx->fd, cur, (int)c, off + (off_t)done)
			: preadv(ctx->fd, cur, (int)c, off + (off_t)done);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (n == 0)
			return -EIO;
		done += (size_t)n;
	}
	return 0;
}

static int linux_sg_write_sync(void *vctx, uint64_t lba,
			       const struct storage_iov *iov, size_t iovcnt)
{
	return linux_sg_rw((struct linux_blk_ctx *)vctx, 1, lba, iov, iovcnt);
}

static int linux_sg_read_sync(void *vctx, uint64_t lba,
			      const struct storage_iov *iov, size_t iovcnt)
{
	return linux_sg_rw((struct linux_blk_ctx *)vctx, 0, lba, iov, iovcnt);
}

static int linux_batch_io(void *vctx, const struct storage_batch_op *ops,
			  size_t count, uint32_t max_inflight,
			  struct storage_batch_stats *stats)
{
	size_t i;

	(void)max_inflight;
	stats->completed = 0;
	stats->max_inflight = 1;
	stats->enospc_retries = 0;

	for (i = 0; i < count; i++) {
		int rc = ops[i].is_write
			? linux_write_sync(vctx, ops[i].lba, ops[i].buf, ops[i].bytes)
			: linux_read_sync(vctx, ops[i].lba, ops[i].buf, ops[i].bytes);
		if (rc < 0)
			return rc;
		stats->completed++;
	}
	return 0;
}

static int linux_try_ro_write(void *vctx, uint64_t lba, const void *buf, size_t bytes)
{
	struct linux_blk_ctx *ctx = (struct linux_blk_ctx *)vctx;
	int rw_fd;
	ssize_t n;

	/* 1. Opening O_RDWR must fail on a read-only device/file. */
	rw_fd = open(ctx->path, O_RDWR | O_DIRECT);
	if (rw_fd >= 0) {
		close(rw_fd);
		return 0;
	}
	if (errno != EROFS && errno != EACCES && errno != EPERM) {
		/* Still verify pwrite fails on our RO fd. */
	}

	/* 2. pwrite on O_RDONLY fd must fail. */
	n = pwrite(ctx->fd, buf, bytes, (off_t)(lba * STORAGE_SECTOR_SIZE));
	if (n >= 0)
		return 0;
	return -errno;
}

static int linux_try_oob_read(void *vctx, uint64_t lba, void *buf, size_t bytes)
{
	struct linux_blk_ctx *ctx = (struct linux_blk_ctx *)vctx;
	ssize_t n = pread(ctx->fd, buf, bytes, (off_t)(lba * STORAGE_SECTOR_SIZE));

	if (n == (ssize_t)bytes)
		return 0;
	return (n < 0) ? -errno : -EINVAL;
}

static const struct storage_blk_ops g_linux_ops = {
	.read_sync = linux_read_sync,
	.write_sync = linux_write_sync,
	.flush_sync = linux_flush_sync,
	.sg_write_sync = linux_sg_write_sync,
	.sg_read_sync = linux_sg_read_sync,
	.batch_io = linux_batch_io,
	.try_ro_write = linux_try_ro_write,
	.try_oob_read = linux_try_oob_read,
	.mono_ns = linux_mono_ns,
	.alloc_aligned = linux_alloc_aligned,
	.free_aligned = linux_free_aligned,
};

static int is_device_mounted(const char *path)
{
	char real_target[4096];
	FILE *fp;
	char line[1024];
	int mounted = 0;

	if (!realpath(path, real_target))
		snprintf(real_target, sizeof(real_target), "%s", path);

	fp = fopen("/proc/mounts", "r");
	if (!fp)
		return 0;
	while (fgets(line, sizeof(line), fp)) {
		char dev[512];
		if (sscanf(line, "%511s", dev) == 1) {
			if (strcmp(dev, path) == 0 || strcmp(dev, real_target) == 0) {
				mounted = 1;
				break;
			}
		}
	}
	fclose(fp);
	return mounted;
}

static int init_raw_disk(const char *path, uint64_t size_mb, uint64_t disk_id,
			 int force_blk)
{
	struct stat st;
	int fd = -1;
	int is_blk = 0;
	uint64_t total_bytes = size_mb * 1024ULL * 1024ULL;
	uint64_t sectors;
	uint8_t *blk0 = NULL;
	struct storage_guard_hdr hdr;
	ssize_t n;

	if (size_mb < 16u) {
		fprintf(stderr, "STORAGE_DISK_INIT: FAIL reason=size_mb_lt_16\n");
		return 1;
	}

	if (stat(path, &st) == 0) {
		if (S_ISBLK(st.st_mode)) {
			if (!force_blk) {
				fprintf(stderr,
					"STORAGE_DISK_INIT: FAIL reason=refuse_block_device_without_force path=%s\n",
					path);
				return 1;
			}
			if (is_device_mounted(path)) {
				fprintf(stderr,
					"STORAGE_DISK_INIT: FAIL reason=refuse_mounted_device path=%s\n",
					path);
				return 1;
			}
			is_blk = 1;
		} else if (!S_ISREG(st.st_mode)) {
			fprintf(stderr,
				"STORAGE_DISK_INIT: FAIL reason=unsupported_file_type path=%s\n",
				path);
			return 1;
		}
	}

	if (is_blk)
		fd = open(path, O_RDWR | O_DIRECT);
	else
		fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_DIRECT, 0644);
	if (fd < 0) {
		fprintf(stderr, "STORAGE_DISK_INIT: FAIL reason=open_failed path=%s errno=%d\n",
			path, errno);
		return 1;
	}

	if (is_blk) {
		if (ioctl(fd, BLKGETSIZE64, &total_bytes) != 0) {
			fprintf(stderr, "STORAGE_DISK_INIT: FAIL reason=blkgetsize_failed errno=%d\n",
				errno);
			close(fd);
			return 1;
		}
	} else {
		if (ftruncate(fd, (off_t)total_bytes) != 0) {
			fprintf(stderr, "STORAGE_DISK_INIT: FAIL reason=ftruncate_failed errno=%d\n",
				errno);
			close(fd);
			return 1;
		}
	}

	sectors = total_bytes / STORAGE_SECTOR_SIZE;
	if (sectors < STORAGE_MIN_DISK_SECTORS || (total_bytes % STORAGE_BLOCK_SIZE) != 0) {
		fprintf(stderr, "STORAGE_DISK_INIT: FAIL reason=invalid_disk_size bytes=%" PRIu64 "\n",
			total_bytes);
		close(fd);
		return 1;
	}

	if (posix_memalign((void **)&blk0, STORAGE_BLOCK_SIZE, STORAGE_BLOCK_SIZE) != 0) {
		fprintf(stderr, "STORAGE_DISK_INIT: FAIL reason=alloc_failed\n");
		close(fd);
		return 1;
	}
	memset(blk0, 0, STORAGE_BLOCK_SIZE);
	storage_build_guard_hdr(&hdr, sectors, disk_id);
	memcpy(blk0, &hdr, sizeof(hdr));

	n = pwrite(fd, blk0, STORAGE_BLOCK_SIZE, 0);
	free(blk0);
	if (n != (ssize_t)STORAGE_BLOCK_SIZE) {
		fprintf(stderr, "STORAGE_DISK_INIT: FAIL reason=pwrite_failed n=%zd errno=%d\n",
			n, errno);
		close(fd);
		return 1;
	}
	if (fsync(fd) != 0) {
		fprintf(stderr, "STORAGE_DISK_INIT: FAIL reason=fsync_failed errno=%d\n", errno);
		close(fd);
		return 1;
	}
	close(fd);

	printf("STORAGE_DISK_INIT: OK path=%s bytes=%" PRIu64 " sectors=%" PRIu64 " disk_id=0x%016" PRIx64 "\n",
	       path, total_bytes, sectors, disk_id);
	return 0;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage:\n"
		"  %s --init-disk --device PATH [--disk-size-mb N] [--disk-id HEX] [--force-init-blk]\n"
		"  %s --device PATH [--mode rw|verify-ro] [--epoch N] [--rounds N] [--queue-depth N]\n",
		prog, prog);
}

int main(int argc, char *argv[])
{
	const char *dev_path = NULL;
	int do_init = 0;
	int force_blk = 0;
	uint64_t disk_size_mb = DEFAULT_DISK_SIZE_MB;
	uint64_t disk_id = DEFAULT_DISK_ID;
	struct storage_run_cfg cfg = {
		.mode = STORAGE_MODE_RW,
		.start_epoch = 1u,
		.rounds = 1u,
		.queue_depth = 16u,
	};
	struct linux_blk_ctx ctx;
	struct storage_blk_info info;
	struct stat st;
	int open_flags;
	int i, rc;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
			dev_path = argv[++i];
		} else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
			const char *m = argv[++i];
			if (strcmp(m, "rw") == 0)
				cfg.mode = STORAGE_MODE_RW;
			else if (strcmp(m, "verify-ro") == 0)
				cfg.mode = STORAGE_MODE_VERIFY_RO;
			else {
				fprintf(stderr, "Unknown --mode: %s\n", m);
				return 1;
			}
		} else if (strcmp(argv[i], "--epoch") == 0 && i + 1 < argc) {
			cfg.start_epoch = strtoull(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--rounds") == 0 && i + 1 < argc) {
			cfg.rounds = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--queue-depth") == 0 && i + 1 < argc) {
			cfg.queue_depth = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--init-disk") == 0) {
			do_init = 1;
		} else if (strcmp(argv[i], "--force-init-blk") == 0) {
			force_blk = 1;
		} else if (strcmp(argv[i], "--disk-size-mb") == 0 && i + 1 < argc) {
			disk_size_mb = strtoull(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--disk-id") == 0 && i + 1 < argc) {
			disk_id = strtoull(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			fprintf(stderr, "Unknown argument: %s\n", argv[i]);
			usage(argv[0]);
			return 1;
		}
	}

	if (!dev_path) {
		fprintf(stderr, "STORAGE_TEST: FAIL reason=missing_device_arg\n");
		usage(argv[0]);
		return 1;
	}

	if (do_init)
		return init_raw_disk(dev_path, disk_size_mb, disk_id, force_blk);

	if (cfg.rounds == 0)
		cfg.rounds = 1u;

	if (stat(dev_path, &st) != 0) {
		printf("STORAGE_TEST: FAIL reason=stat_failed path=%s errno=%d\n", dev_path, errno);
		return 1;
	}
	if (!S_ISREG(st.st_mode) && !S_ISBLK(st.st_mode)) {
		printf("STORAGE_TEST: FAIL reason=unsupported_target_type path=%s\n", dev_path);
		return 1;
	}
	if (S_ISBLK(st.st_mode) && is_device_mounted(dev_path)) {
		printf("STORAGE_TEST: FAIL reason=refuse_mounted_block_device path=%s\n", dev_path);
		return 1;
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.path = dev_path;
	ctx.is_blk = S_ISBLK(st.st_mode) ? 1 : 0;

	open_flags = (cfg.mode == STORAGE_MODE_VERIFY_RO ? O_RDONLY : O_RDWR) | O_DIRECT;
	ctx.fd = open(dev_path, open_flags);
	if (ctx.fd < 0) {
		printf("STORAGE_TEST: FAIL reason=open_failed path=%s errno=%d\n", dev_path, errno);
		return 1;
	}

	if (ctx.is_blk) {
		int blk_ro = 0;
		if (ioctl(ctx.fd, BLKGETSIZE64, &ctx.size_bytes) != 0) {
			printf("STORAGE_TEST: FAIL reason=blkgetsize_failed errno=%d\n", errno);
			close(ctx.fd);
			return 1;
		}
		if (ioctl(ctx.fd, BLKROGET, &blk_ro) == 0 && blk_ro != 0)
			ctx.read_only = 1;
	} else {
		ctx.size_bytes = (uint64_t)st.st_size;
		if (cfg.mode == STORAGE_MODE_VERIFY_RO) {
			int probe_rw = open(dev_path, O_RDWR | O_DIRECT);
			if (probe_rw >= 0) {
				close(probe_rw);
				ctx.read_only = 0;
			} else if (errno == EACCES || errno == EROFS || errno == EPERM) {
				ctx.read_only = 1;
			}
		}
	}

	memset(&info, 0, sizeof(info));
	info.backend_name = "linux";
	info.sectors = ctx.size_bytes / STORAGE_SECTOR_SIZE;
	info.sector_size = STORAGE_SECTOR_SIZE;
	info.max_req_bytes = 64u * 1024u;
	info.ioalign = STORAGE_BLOCK_SIZE;
	info.queue_desc = 128u;
	info.read_only = ctx.read_only;
	info.supports_flush = 1;

	rc = storage_run_acceptance(&g_linux_ops, &ctx, &info, &cfg);
	close(ctx.fd);
	return (rc == 0) ? 0 : 1;
}
