#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Host-side verifier for the raw QEMU virtual disk after Unikraft or Linux
storage acceptance replay.

Verifies:
  1. LBA 0 test-disk guard superblock magic & CRC32C
  2. LBA 1 commit manifest magic, CRC32C, and disk_id match
  3. Extracts the replayed SQLite main database from LBA 2048 (1 MiB) and runs
     sqlite3 PRAGMA integrity_check + SQL table/balance invariant assertions.
"""

import argparse
import json
from pathlib import Path
import sqlite3
import struct
import sys
import tempfile

SECTOR_SIZE = 512
GUARD_MAGIC = b"L4H-UK-STORAGE-TEST-V1\x00\x00"
MANIFEST_MAGIC = b"L4H-STORAGE-MAN1"
SQLITE_DB_OFFSET = 2048 * SECTOR_SIZE  # 1 MiB


def crc32c_table():
    poly = 0x82F63B78
    tbl = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = (c >> 1) ^ poly if (c & 1) else (c >> 1)
        tbl.append(c)
    return tbl


_CRC32C_TBL = crc32c_table()


def crc32c(data: bytes) -> int:
    c = 0xFFFFFFFF
    tbl = _CRC32C_TBL
    for b in data:
        c = tbl[(c ^ b) & 0xFF] ^ (c >> 8)
    return c ^ 0xFFFFFFFF


def main():
    parser = argparse.ArgumentParser(description="Verify replayed SQLite DB on raw virtual disk")
    parser.add_argument("disk", type=Path, help="Path to QEMU raw virtual disk file")
    parser.add_argument("--expected-epoch", type=int, default=None)
    args = parser.parse_args()

    if not args.disk.is_file():
        raise SystemExit(f"FAIL: {args.disk} is not a regular file")

    disk_size = args.disk.stat().st_size
    with args.disk.open("rb") as f:
        lba0 = f.read(SECTOR_SIZE)
        lba1 = f.read(SECTOR_SIZE)

        # Parse guard superblock: 24s I I Q Q I
        g_magic, g_ver, g_flags, g_sectors, g_disk_id, g_crc = struct.unpack_from("<24sIIQQI", lba0, 0)
        if g_magic != GUARD_MAGIC:
            raise SystemExit(f"FAIL: LBA 0 guard magic mismatch: {g_magic!r}")
        if g_ver != 1:
            raise SystemExit(f"FAIL: LBA 0 guard version mismatch: {g_ver}")
        calc_g_crc = crc32c(lba0[:48])
        if g_crc != calc_g_crc:
            raise SystemExit(f"FAIL: LBA 0 guard CRC32C mismatch: got=0x{g_crc:08x} calc=0x{calc_g_crc:08x}")
        if g_sectors * SECTOR_SIZE != disk_size:
            raise SystemExit(f"FAIL: disk size mismatch: hdr={g_sectors * SECTOR_SIZE} actual={disk_size}")

        # Parse manifest: 16s Q Q I I I I I I I I I
        (
            m_magic, m_disk_id, m_epoch, m_ops, m_flushes,
            m_db_bytes, m_wal_bytes, m_sqlite_crc, m_sg_crc,
            m_wrap_crc, m_sentinel_crc, m_crc
        ) = struct.unpack_from("<16sQQIIIIIIIII", lba1, 0)
        if m_magic != MANIFEST_MAGIC:
            raise SystemExit(f"FAIL: LBA 1 manifest magic mismatch: {m_magic!r}")
        calc_m_crc = crc32c(lba1[:64])
        if m_crc != calc_m_crc:
            raise SystemExit(f"FAIL: LBA 1 manifest CRC32C mismatch: got=0x{m_crc:08x} calc=0x{calc_m_crc:08x}")
        if m_disk_id != g_disk_id:
            raise SystemExit(f"FAIL: manifest disk_id mismatch: 0x{m_disk_id:x} vs 0x{g_disk_id:x}")
        if args.expected_epoch is not None and m_epoch != args.expected_epoch:
            raise SystemExit(f"FAIL: manifest epoch mismatch: got={m_epoch} expected={args.expected_epoch}")
        if m_db_bytes == 0 or SQLITE_DB_OFFSET + m_db_bytes > disk_size:
            raise SystemExit(f"FAIL: invalid db_bytes={m_db_bytes}")

        f.seek(SQLITE_DB_OFFSET)
        db_bytes = f.read(m_db_bytes)

    with tempfile.TemporaryDirectory(prefix="l4h-verify-sqlite-") as tmp:
        db_file = Path(tmp) / "replayed.db"
        db_file.write_bytes(db_bytes)
        conn = sqlite3.connect(f"file:{db_file}?mode=ro", uri=True)
        ic = conn.execute("PRAGMA integrity_check;").fetchall()
        acct_cnt, acct_sum = conn.execute("SELECT COUNT(*), SUM(balance_cents) FROM accounts;").fetchone()
        led_cnt, led_sum = conn.execute("SELECT COUNT(*), SUM(amount_cents) FROM ledger;").fetchone()
        conn.close()

    if ic != [("ok",)]:
        raise SystemExit(f"FAIL: replayed SQLite PRAGMA integrity_check failed: {ic}")
    if acct_cnt != 32 or acct_sum != 3200000 or led_cnt != 20:
        raise SystemExit(
            f"FAIL: SQLite invariant mismatch: acct_cnt={acct_cnt} acct_sum={acct_sum} led_cnt={led_cnt}"
        )

    print(json.dumps({
        "pass": True,
        "disk": str(args.disk),
        "disk_id": f"0x{g_disk_id:016x}",
        "epoch": m_epoch,
        "trace_ops": m_ops,
        "trace_flushes": m_flushes,
        "db_bytes": m_db_bytes,
        "sqlite_integrity": "ok",
        "accounts_count": acct_cnt,
        "accounts_balance_sum": acct_sum,
        "ledger_count": led_cnt,
        "ledger_amount_sum": led_sum,
        "sqlite_crc32c": f"0x{m_sqlite_crc:08x}",
        "sg_crc32c": f"0x{m_sg_crc:08x}",
        "wrap_crc32c": f"0x{m_wrap_crc:08x}",
    }))


if __name__ == "__main__":
    main()
