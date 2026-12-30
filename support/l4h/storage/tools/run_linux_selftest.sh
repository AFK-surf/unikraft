#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Run the full paired Linux O_DIRECT/fsync storage acceptance self-test on a
# disposable QEMU raw virtual disk file (fail-closed checks, 2 RW rounds,
# host-side SQLite PRAGMA integrity_check, read-only verification + RO write
# rejection).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
STORAGE_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

make -C "$STORAGE_DIR/linux" all
BIN="$STORAGE_DIR/linux/l4h-storage-linux"

TMPDIR="$(mktemp -d "${STORAGE_TMP_ROOT:-$HOME}/l4h-storage-selftest-XXXXXX")"
trap 'chmod -R u+w "$TMPDIR" 2>/dev/null || true; rm -rf "$TMPDIR"' EXIT

echo "=== 1. Fail-closed test on uninitialized 32 MiB raw file ==="
BAD_DISK="$TMPDIR/uninit.raw"
truncate -s $((32 * 1024 * 1024)) "$BAD_DISK"
HASH_BEFORE="$(sha256sum "$BAD_DISK" | awk '{print $1}')"
if "$BIN" --device "$BAD_DISK" --mode rw; then
	echo "ERROR: uninitialized disk unexpectedly succeeded"
	exit 1
fi
HASH_AFTER="$(sha256sum "$BAD_DISK" | awk '{print $1}')"
if [ "$HASH_BEFORE" != "$HASH_AFTER" ]; then
	echo "ERROR: uninitialized disk was modified"
	exit 1
fi
echo "FAIL_CLOSED_UNINIT: PASS"

echo "=== 2. Initialize 32 MiB QEMU raw disk & run 2 RW rounds ==="
DISK="$TMPDIR/test.raw"
"$BIN" --init-disk --device "$DISK" --disk-size-mb 32
"$BIN" --device "$DISK" --mode rw --epoch 1 --rounds 2 --queue-depth 16

echo "=== 3. Host-side SQLite PRAGMA integrity_check on raw disk ==="
python3 "$STORAGE_DIR/tools/verify_disk_sqlite.py" "$DISK" --expected-epoch 2

echo "=== 4. Read-only verification & RO write rejection ==="
chmod 444 "$DISK"
"$BIN" --device "$DISK" --mode verify-ro --epoch 2 --queue-depth 16

echo "=== 5. Fail-closed verify-ro on writable file ==="
chmod 644 "$DISK"
if "$BIN" --device "$DISK" --mode verify-ro --epoch 2; then
	echo "ERROR: verify-ro unexpectedly succeeded on writable disk"
	exit 1
fi
echo "FAIL_CLOSED_WRITABLE_IN_RO_MODE: PASS"

echo "LINUX_SELFTEST: PASS"
