/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Minimal LD_PRELOAD I/O interposer for capturing real SQLite 3 storage
 * operations (pwrite/pread/write/read/fsync/fdatasync/ftruncate) into a
 * binary trace file for deterministic block-level replay.
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define MAX_TRACKED_FDS 1024

#define REC_READ  1
#define REC_WRITE 2
#define REC_FLUSH 3
#define REC_TRUNC 4

#define FILE_DB  1
#define FILE_WAL 2

struct __attribute__((packed)) trace_rec_hdr {
	uint8_t op;
	uint8_t file_id;
	uint16_t reserved;
	uint32_t len;
	uint64_t offset;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_fd_map[MAX_TRACKED_FDS];
static int g_log_fd = -1;
static int g_inited = 0;
static const char *g_trace_dir = NULL;

static int (*real_open)(const char *, int, ...) = NULL;
static int (*real_open64)(const char *, int, ...) = NULL;
static int (*real_openat)(int, const char *, int, ...) = NULL;
static int (*real_openat64)(int, const char *, int, ...) = NULL;
static int (*real_close)(int) = NULL;
static ssize_t (*real_pread)(int, void *, size_t, off_t) = NULL;
static ssize_t (*real_pread64)(int, void *, size_t, off64_t) = NULL;
static ssize_t (*real_pwrite)(int, const void *, size_t, off_t) = NULL;
static ssize_t (*real_pwrite64)(int, const void *, size_t, off64_t) = NULL;
static ssize_t (*real_read)(int, void *, size_t) = NULL;
static ssize_t (*real_write)(int, const void *, size_t) = NULL;
static int (*real_fsync)(int) = NULL;
static int (*real_fdatasync)(int) = NULL;
static int (*real_ftruncate)(int, off_t) = NULL;
static int (*real_ftruncate64)(int, off64_t) = NULL;

static void resolve_syms(void)
{
	if (g_inited)
		return;
	real_open = dlsym(RTLD_NEXT, "open");
	real_open64 = dlsym(RTLD_NEXT, "open64");
	real_openat = dlsym(RTLD_NEXT, "openat");
	real_openat64 = dlsym(RTLD_NEXT, "openat64");
	real_close = dlsym(RTLD_NEXT, "close");
	real_pread = dlsym(RTLD_NEXT, "pread");
	real_pread64 = dlsym(RTLD_NEXT, "pread64");
	real_pwrite = dlsym(RTLD_NEXT, "pwrite");
	real_pwrite64 = dlsym(RTLD_NEXT, "pwrite64");
	real_read = dlsym(RTLD_NEXT, "read");
	real_write = dlsym(RTLD_NEXT, "write");
	real_fsync = dlsym(RTLD_NEXT, "fsync");
	real_fdatasync = dlsym(RTLD_NEXT, "fdatasync");
	real_ftruncate = dlsym(RTLD_NEXT, "ftruncate");
	real_ftruncate64 = dlsym(RTLD_NEXT, "ftruncate64");

	g_trace_dir = getenv("SQLITE_TRACE_DIR");
	const char *log_path = getenv("SQLITE_TRACE_LOG");
	if (log_path && log_path[0] && real_open) {
		g_log_fd = real_open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	}
	g_inited = 1;
}

static void write_all_raw(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	while (len > 0) {
		ssize_t n = real_write(fd, p, len);
		if (n <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			break;
		}
		p += (size_t)n;
		len -= (size_t)n;
	}
}

static void log_record(uint8_t op, uint8_t file_id, uint64_t offset,
		       const void *data, uint32_t len)
{
	struct trace_rec_hdr hdr;

	if (g_log_fd < 0 || file_id == 0)
		return;

	hdr.op = op;
	hdr.file_id = file_id;
	hdr.reserved = 0;
	hdr.len = len;
	hdr.offset = offset;

	pthread_mutex_lock(&g_lock);
	write_all_raw(g_log_fd, &hdr, sizeof(hdr));
	if (op == REC_WRITE && data && len > 0)
		write_all_raw(g_log_fd, data, len);
	pthread_mutex_unlock(&g_lock);
}

static uint8_t classify_path(const char *path)
{
	size_t dir_len;
	const char *base;

	if (!path || !g_trace_dir || !g_trace_dir[0])
		return 0;

	dir_len = strlen(g_trace_dir);
	if (strncmp(path, g_trace_dir, dir_len) != 0)
		return 0;

	base = path + dir_len;
	if (*base == '/')
		base++;

	if (strcmp(base, "app.db") == 0)
		return FILE_DB;
	if (strcmp(base, "app.db-wal") == 0)
		return FILE_WAL;
	return 0;
}

static void track_fd(int fd, const char *path)
{
	uint8_t fid;

	if (fd < 0 || fd >= MAX_TRACKED_FDS)
		return;
	fid = classify_path(path);
	pthread_mutex_lock(&g_lock);
	g_fd_map[fd] = fid;
	pthread_mutex_unlock(&g_lock);
}

static uint8_t get_fd_id(int fd)
{
	if (fd < 0 || fd >= MAX_TRACKED_FDS)
		return 0;
	return g_fd_map[fd];
}

int open(const char *pathname, int flags, ...)
{
	mode_t mode = 0;
	int fd;

	resolve_syms();
	if (flags & (O_CREAT | O_TMPFILE)) {
		va_list ap;
		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
		fd = real_open(pathname, flags, mode);
	} else {
		fd = real_open(pathname, flags);
	}
	if (fd >= 0)
		track_fd(fd, pathname);
	return fd;
}

int open64(const char *pathname, int flags, ...)
{
	mode_t mode = 0;
	int fd;

	resolve_syms();
	if (flags & (O_CREAT | O_TMPFILE)) {
		va_list ap;
		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
		fd = real_open64(pathname, flags, mode);
	} else {
		fd = real_open64(pathname, flags);
	}
	if (fd >= 0)
		track_fd(fd, pathname);
	return fd;
}

int openat(int dirfd, const char *pathname, int flags, ...)
{
	mode_t mode = 0;
	int fd;

	resolve_syms();
	if (flags & (O_CREAT | O_TMPFILE)) {
		va_list ap;
		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
		fd = real_openat(dirfd, pathname, flags, mode);
	} else {
		fd = real_openat(dirfd, pathname, flags);
	}
	if (fd >= 0)
		track_fd(fd, pathname);
	return fd;
}

int openat64(int dirfd, const char *pathname, int flags, ...)
{
	mode_t mode = 0;
	int fd;

	resolve_syms();
	if (flags & (O_CREAT | O_TMPFILE)) {
		va_list ap;
		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
		fd = real_openat64(dirfd, pathname, flags, mode);
	} else {
		fd = real_openat64(dirfd, pathname, flags);
	}
	if (fd >= 0)
		track_fd(fd, pathname);
	return fd;
}

int close(int fd)
{
	resolve_syms();
	if (fd >= 0 && fd < MAX_TRACKED_FDS) {
		pthread_mutex_lock(&g_lock);
		g_fd_map[fd] = 0;
		pthread_mutex_unlock(&g_lock);
	}
	return real_close(fd);
}

ssize_t pread(int fd, void *buf, size_t count, off_t offset)
{
	ssize_t n;
	uint8_t fid;

	resolve_syms();
	n = real_pread(fd, buf, count, offset);
	fid = get_fd_id(fd);
	if (n > 0 && fid)
		log_record(REC_READ, fid, (uint64_t)offset, NULL, (uint32_t)n);
	return n;
}

ssize_t pread64(int fd, void *buf, size_t count, off64_t offset)
{
	ssize_t n;
	uint8_t fid;

	resolve_syms();
	n = real_pread64(fd, buf, count, offset);
	fid = get_fd_id(fd);
	if (n > 0 && fid)
		log_record(REC_READ, fid, (uint64_t)offset, NULL, (uint32_t)n);
	return n;
}

ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset)
{
	ssize_t n;
	uint8_t fid;

	resolve_syms();
	n = real_pwrite(fd, buf, count, offset);
	fid = get_fd_id(fd);
	if (n > 0 && fid)
		log_record(REC_WRITE, fid, (uint64_t)offset, buf, (uint32_t)n);
	return n;
}

ssize_t pwrite64(int fd, const void *buf, size_t count, off64_t offset)
{
	ssize_t n;
	uint8_t fid;

	resolve_syms();
	n = real_pwrite64(fd, buf, count, offset);
	fid = get_fd_id(fd);
	if (n > 0 && fid)
		log_record(REC_WRITE, fid, (uint64_t)offset, buf, (uint32_t)n);
	return n;
}

ssize_t read(int fd, void *buf, size_t count)
{
	uint8_t fid;
	off_t off = 0;
	ssize_t n;

	resolve_syms();
	fid = get_fd_id(fd);
	if (fid)
		off = lseek(fd, 0, SEEK_CUR);
	n = real_read(fd, buf, count);
	if (n > 0 && fid && off >= 0)
		log_record(REC_READ, fid, (uint64_t)off, NULL, (uint32_t)n);
	return n;
}

ssize_t write(int fd, const void *buf, size_t count)
{
	uint8_t fid;
	off_t off = 0;
	ssize_t n;

	resolve_syms();
	fid = get_fd_id(fd);
	if (fid)
		off = lseek(fd, 0, SEEK_CUR);
	n = real_write(fd, buf, count);
	if (n > 0 && fid && off >= 0)
		log_record(REC_WRITE, fid, (uint64_t)off, buf, (uint32_t)n);
	return n;
}

int fsync(int fd)
{
	uint8_t fid;
	int rc;

	resolve_syms();
	rc = real_fsync(fd);
	fid = get_fd_id(fd);
	if (rc == 0 && fid)
		log_record(REC_FLUSH, fid, 0, NULL, 0);
	return rc;
}

int fdatasync(int fd)
{
	uint8_t fid;
	int rc;

	resolve_syms();
	rc = real_fdatasync(fd);
	fid = get_fd_id(fd);
	if (rc == 0 && fid)
		log_record(REC_FLUSH, fid, 0, NULL, 0);
	return rc;
}

int ftruncate(int fd, off_t length)
{
	uint8_t fid;
	int rc;

	resolve_syms();
	rc = real_ftruncate(fd, length);
	fid = get_fd_id(fd);
	if (rc == 0 && fid)
		log_record(REC_TRUNC, fid, (uint64_t)length, NULL, 0);
	return rc;
}

int ftruncate64(int fd, off64_t length)
{
	uint8_t fid;
	int rc;

	resolve_syms();
	rc = real_ftruncate64(fd, length);
	fid = get_fd_id(fd);
	if (rc == 0 && fid)
		log_record(REC_TRUNC, fid, (uint64_t)length, NULL, 0);
	return rc;
}
