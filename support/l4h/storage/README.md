# l4h PV Storage Acceptance Suite

Standalone, same-source storage acceptance workload for validating Unikraft
`ukboot -> ukblkdev -> virtio-blk` on l4h PV alongside a paired Linux
`O_DIRECT`/`fsync` runner.

## Layout

- `common/storage_blk.h`, `common/storage_core.h`, `common/storage_core.c`:
  Shared deterministic test engine used by both Unikraft and Linux:
  - **Phase 0 (Fail-closed disk guard)**: Verifies the LBA 0 superblock magic
    (`L4H-UK-STORAGE-TEST-V1`), version, exact disk sector count, and CRC32C.
    Refuses to write to any uninitialized or wrong-sized device.
  - **Phase 1 (Real SQLite 3 OLTP + WAL + checkpoint replay)**: Replays the
    captured 267-op (226 writes, 13 reads, 28 flushes) block I/O sequence from
    a real SQLite 3 WAL-mode transactional workload with `PRAGMA synchronous=FULL`
    and explicit `wal_checkpoint(FULL)` / `wal_checkpoint(TRUNCATE)` barriers.
    Verifies every inline read CRC32C and the final DB image CRC32C.
  - **Phase 2 (Scatter-gather / multi-segment I/O)**: Exercises 8/16/32/64 KiB
    multi-segment transfers (`pwritev`/`preadv` across 16 disjoint 4 KiB buffers
    on Linux; page-offset multi-page buffers across 4 KiB boundaries on
    `ukblkdev`), followed by flush and poisoned read-back verification.
  - **Phase 3 (Queue wrap-around)**: Submits `>= 3 * queue_desc` (384 on
    128-entry rings) 4 KiB pipelined writes, flushes, poisons the buffer, and
    reads all blocks back across the ring (>= 6x ring wraps total).
  - **Phase 4 (Silent-error prevention & commit manifest)**: Pre-poisons every
    read buffer (`0xA5`/`0x5A`), verifies out-of-bounds reads fail, writes the
    RO sentinel (LBA 8..15) and commit manifest (LBA 1), flushes, and verifies.
  - **Phase 5 (`--mode verify-ro`)**: After clean VM shutdown and re-attachment
    of the same raw disk read-only, verifies device RO mode, verifies RO write
    rejection and unchanged sentinel bytes, and verifies every persisted byte
    across SQLite DB, scatter-gather, and queue-wrap regions.
- `build/generated/trace_sqlite.h` (gitignored, generated once at build time by
  `tools/capture_sqlite_trace.py` and shared by both the Unikraft and Linux
  builds, alongside `build/generated/trace_sqlite.summary.json`).
- `app/`: Standalone Unikraft `ukboot -> ukblkdev` application (`defconfig.l4h`
  for `CONFIG_PLAT_L4H=y` + `CONFIG_LIBVIRTIO_L4H=y` + `CONFIG_LIBVIRTIO_BLK=y`;
  `defconfig.kvm` for standalone KVM compile verification).
- `linux/`: Same-source Linux `O_DIRECT`/`fsync` runner (`l4h-storage-linux`)
  and `--init-disk` QEMU raw virtual disk initializer.
- `tools/capture_sqlite_trace.py` & `tools/io_trace_hook.c`: Auditable SQLite 3
  trace capture pipeline.
- `tools/verify_disk_sqlite.py`: Host-side verifier that checks LBA 0/1 CRCs and
  extracts the replayed SQLite database from LBA 2048 (1 MiB) to run
  `sqlite3 PRAGMA integrity_check` and SQL balance/row-count assertions.

## Building

### Linux paired runner
```bash
make -C support/l4h/storage/linux
```

### Unikraft l4h PV image (stacked on `l4h/pv-virtio`)
```bash
make -C support/l4h/storage/app \
  UK_DEFCONFIG=$(pwd)/support/l4h/storage/app/defconfig.l4h \
  L4H_ROOT=/path/to/l4h \
  defconfig
make -C support/l4h/storage/app \
  L4H_ROOT=/path/to/l4h \
  -j$(nproc)
# Output ELF: support/l4h/storage/app/build/l4h-storage-test_l4h-x86_64
```

## KVM / l4h Integration Flow

1. Create a disposable 32 MiB QEMU raw virtual disk with guard superblock:
   ```bash
   ./support/l4h/storage/linux/l4h-storage-linux \
     --init-disk --device /tmp/test-disk.raw --disk-size-mb 32
   ```
2. Boot VM #1 (Unikraft PV or Linux PV) with `/tmp/test-disk.raw` attached RW:
   - Unikraft cmdline: `--mode rw --epoch 1 --rounds 1 --queue-depth 16`
   - Linux guest cmdline: `l4h-storage-linux --device /dev/vda --mode rw --epoch 1 --rounds 1`
   - Check stdout for `STORAGE_ROUND: {...}` and `STORAGE_TEST: PASS mode=rw`.
3. Cleanly shut down VM #1 and verify the raw disk on host with SQLite:
   ```bash
   python3 support/l4h/storage/tools/verify_disk_sqlite.py /tmp/test-disk.raw --expected-epoch 1
   ```
4. Boot VM #2 with the same `/tmp/test-disk.raw` attached **read-only**:
   - Unikraft cmdline: `--mode verify-ro --epoch 1 --queue-depth 16`
   - Linux guest cmdline: `l4h-storage-linux --device /dev/vda --mode verify-ro --epoch 1`
   - Check stdout for `STORAGE_ROUND: {... "ro_write_rejected":true ...}` and
     `STORAGE_TEST: PASS mode=verify-ro`.

## Re-capturing the SQLite Trace

Both `linux/Makefile` and `app/Makefile.uk` invoke the generator automatically
when `build/generated/trace_sqlite.h` is absent. To regenerate explicitly:

```bash
python3 support/l4h/storage/tools/capture_sqlite_trace.py \
  --out support/l4h/storage/build/generated/trace_sqlite.h
```
