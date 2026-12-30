#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Capture a real, auditable SQLite 3 OLTP + WAL + checkpoint I/O trace and
generate support/l4h/storage/common/trace_sqlite.h for deterministic replay on
both Unikraft (ukblkdev) and Linux (O_DIRECT/fsync).
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import struct
import subprocess
import sys
import tempfile

SECTOR_SIZE = 512
BLOCK_SIZE = 4096
SECTORS_PER_BLOCK = BLOCK_SIZE // SECTOR_SIZE

SQLITE_DB_BASE_LBA = 2048    # 1 MiB
SQLITE_WAL_BASE_LBA = 10240  # 5 MiB

REC_READ = 1
REC_WRITE = 2
REC_FLUSH = 3
REC_TRUNC = 4

FILE_DB = 1
FILE_WAL = 2

OP_READ = 0
OP_WRITE = 1
OP_FLUSH = 2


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


def crc32c(data: bytes, init: int = 0) -> int:
    c = init ^ 0xFFFFFFFF
    tbl = _CRC32C_TBL
    for b in data:
        c = tbl[(c ^ b) & 0xFF] ^ (c >> 8)
    return c ^ 0xFFFFFFFF


def rle_encode_zeros(data: bytes) -> bytes:
    """Simple zero-run RLE: sequence of (u16 zero_skip, u16 lit_len, lit_bytes...),
    terminated by (0, 0). Zero external dependencies, ~15 lines in C to decode.
    """
    out = bytearray()
    n = len(data)
    i = 0
    while i < n:
        z = 0
        while i + z < n and data[i + z] == 0 and z < 0xFFFF:
            z += 1
        i += z
        if i >= n:
            if z > 0:
                out += struct.pack("<HH", z, 0)
            break
        start = i
        while i < n and (i - start) < 0xFFFF:
            # Break literal run on >= 8 consecutive zeros
            if i + 8 <= n and data[i:i + 8] == b"\x00" * 8:
                break
            i += 1
        lit = data[start:i]
        out += struct.pack("<HH", z, len(lit))
        out += lit
    out += struct.pack("<HH", 0, 0)
    return bytes(out)


def rle_decode_zeros(blob: bytes, offset: int, out_len: int) -> bytes:
    out = bytearray(out_len)
    pos = 0
    idx = offset
    while True:
        z, l = struct.unpack_from("<HH", blob, idx)
        idx += 4
        if z == 0 and l == 0:
            break
        pos += z
        if l > 0:
            out[pos:pos + l] = blob[idx:idx + l]
            idx += l
            pos += l
    if pos > out_len:
        raise ValueError(f"RLE decoded {pos} > {out_len}")
    return bytes(out)


def run_sqlite_workload(db_path: Path) -> dict:
    """Execute a real, deterministic OLTP SQLite 3 workload with WAL + checkpoints."""
    conn = sqlite3.connect(str(db_path), isolation_level=None)
    cur = conn.cursor()
    cur.execute("PRAGMA page_size = 4096;")
    cur.execute("PRAGMA journal_mode = WAL;")
    cur.execute("PRAGMA synchronous = FULL;")
    cur.execute("PRAGMA wal_autocheckpoint = 0;")
    cur.execute("PRAGMA cache_size = 8;")

    cur.execute("BEGIN IMMEDIATE;")
    cur.execute(
        "CREATE TABLE accounts ("
        "id INTEGER PRIMARY KEY, "
        "owner TEXT NOT NULL, "
        "balance_cents INTEGER NOT NULL, "
        "updated_seq INTEGER NOT NULL)"
    )
    cur.execute(
        "CREATE TABLE ledger ("
        "tx_id INTEGER PRIMARY KEY AUTOINCREMENT, "
        "from_acct INTEGER NOT NULL, "
        "to_acct INTEGER NOT NULL, "
        "amount_cents INTEGER NOT NULL, "
        "memo TEXT NOT NULL)"
    )
    cur.execute("CREATE INDEX idx_ledger_from ON ledger(from_acct);")
    cur.execute("CREATE INDEX idx_ledger_to ON ledger(to_acct);")
    for i in range(1, 33):
        cur.execute(
            "INSERT INTO accounts(id, owner, balance_cents, updated_seq) VALUES (?, ?, ?, 0)",
            (i, f"acct-{i:03d}", 100000),
        )
    cur.execute("COMMIT;")

    # Round 1: 12 ACID transfer transactions in WAL mode (each commits with fsync)
    seq = 1
    for t in range(12):
        src = (t % 32) + 1
        dst = ((t * 7 + 5) % 32) + 1
        if dst == src:
            dst = (dst % 32) + 1
        amt = 1000 + (t * 137)
        cur.execute("BEGIN IMMEDIATE;")
        cur.execute(
            "UPDATE accounts SET balance_cents = balance_cents - ?, updated_seq = ? WHERE id = ?",
            (amt, seq, src),
        )
        cur.execute(
            "UPDATE accounts SET balance_cents = balance_cents + ?, updated_seq = ? WHERE id = ?",
            (amt, seq, dst),
        )
        cur.execute(
            "INSERT INTO ledger(from_acct, to_acct, amount_cents, memo) VALUES (?, ?, ?, ?)",
            (src, dst, amt, f"transfer-r1-{t:02d}-" + ("x" * (48 + (t % 4) * 32))),
        )
        cur.execute("COMMIT;")
        seq += 1

    # Explicit checkpoint #1 (FULL): flushes WAL frames into main DB pages + fsync
    ckpt1 = cur.execute("PRAGMA wal_checkpoint(FULL);").fetchall()

    # Round 2: 8 more ACID transactions with larger memos to trigger B-tree growth
    for t in range(8):
        src = ((t * 3 + 11) % 32) + 1
        dst = ((t * 5 + 2) % 32) + 1
        if dst == src:
            dst = (dst % 32) + 1
        amt = 2500 + (t * 211)
        cur.execute("BEGIN IMMEDIATE;")
        cur.execute(
            "UPDATE accounts SET balance_cents = balance_cents - ?, updated_seq = ? WHERE id = ?",
            (amt, seq, src),
        )
        cur.execute(
            "UPDATE accounts SET balance_cents = balance_cents + ?, updated_seq = ? WHERE id = ?",
            (amt, seq, dst),
        )
        cur.execute(
            "INSERT INTO ledger(from_acct, to_acct, amount_cents, memo) VALUES (?, ?, ?, ?)",
            (src, dst, amt, f"transfer-r2-{t:02d}-" + ("y" * (120 + (t % 3) * 64))),
        )
        cur.execute("COMMIT;")
        seq += 1

    # Explicit checkpoint #2 (TRUNCATE): checkpoints all WAL frames into app.db
    ckpt2 = cur.execute("PRAGMA wal_checkpoint(TRUNCATE);").fetchall()

    # Integrity & invariant reads
    ic = cur.execute("PRAGMA integrity_check;").fetchall()
    acct_cnt, acct_sum = cur.execute("SELECT COUNT(*), SUM(balance_cents) FROM accounts;").fetchone()
    led_cnt, led_sum = cur.execute("SELECT COUNT(*), SUM(amount_cents) FROM ledger;").fetchone()
    conn.close()

    if ic != [("ok",)]:
        raise RuntimeError(f"SQLite integrity_check failed: {ic}")
    if acct_cnt != 32 or acct_sum != 3200000:
        raise RuntimeError(f"Account invariant broken: cnt={acct_cnt}, sum={acct_sum}")
    return {
        "sqlite_version": sqlite3.sqlite_version,
        "ckpt1": ckpt1,
        "ckpt2": ckpt2,
        "acct_cnt": acct_cnt,
        "acct_sum": acct_sum,
        "led_cnt": led_cnt,
        "led_sum": led_sum,
    }


def translate_raw_trace(raw_path: Path):
    """Translate raw syscall records into 4 KiB-aligned block operations."""
    raw = raw_path.read_bytes()
    pos = 0
    hdr_fmt = "<BBHIQ"
    hdr_sz = struct.calcsize(hdr_fmt)

    # Maintain exact byte images of app.db and app.db-wal as syscalls replay.
    images = {FILE_DB: bytearray(), FILE_WAL: bytearray()}
    ops = []
    rle_blob = bytearray()
    raw_counts = {"read": 0, "write": 0, "flush": 0, "trunc": 0}

    def base_lba_for(fid: int) -> int:
        return SQLITE_DB_BASE_LBA if fid == FILE_DB else SQLITE_WAL_BASE_LBA

    def ensure_len(buf: bytearray, target: int):
        if len(buf) < target:
            buf.extend(b"\x00" * (target - len(buf)))

    def aligned_slice(buf: bytearray, off: int, length: int):
        blk_start = (off // BLOCK_SIZE) * BLOCK_SIZE
        blk_end = ((off + length + BLOCK_SIZE - 1) // BLOCK_SIZE) * BLOCK_SIZE
        if blk_end == blk_start:
            blk_end = blk_start + BLOCK_SIZE
        out = bytearray(blk_end - blk_start)
        avail = min(len(buf), blk_end)
        if avail > blk_start:
            out[:avail - blk_start] = buf[blk_start:avail]
        return blk_start, blk_end, bytes(out)

    while pos < len(raw):
        op, fid, _res, length, offset = struct.unpack_from(hdr_fmt, raw, pos)
        pos += hdr_sz
        if op == REC_WRITE:
            data = raw[pos:pos + length]
            pos += length
            raw_counts["write"] += 1
            img = images[fid]
            ensure_len(img, offset + length)
            img[offset:offset + length] = data
            blk_start, blk_end, blk_bytes = aligned_slice(img, offset, length)
            lba = base_lba_for(fid) + (blk_start // SECTOR_SIZE)
            sectors = (blk_end - blk_start) // SECTOR_SIZE
            blob_off = len(rle_blob)
            enc = rle_encode_zeros(blk_bytes)
            rle_blob += enc
            # Sanity-check RLE roundtrip
            if rle_decode_zeros(rle_blob, blob_off, len(blk_bytes)) != blk_bytes:
                raise RuntimeError("RLE roundtrip mismatch")
            ops.append({
                "op": OP_WRITE,
                "file_id": fid,
                "lba": lba,
                "sectors": sectors,
                "blob_off": blob_off,
                "crc32c": crc32c(blk_bytes),
            })
        elif op == REC_READ:
            raw_counts["read"] += 1
            img = images[fid]
            if len(img) == 0 or offset >= len(img):
                continue
            eff_len = min(length, len(img) - offset)
            if eff_len == 0:
                continue
            blk_start, blk_end, blk_bytes = aligned_slice(img, offset, eff_len)
            lba = base_lba_for(fid) + (blk_start // SECTOR_SIZE)
            sectors = (blk_end - blk_start) // SECTOR_SIZE
            ops.append({
                "op": OP_READ,
                "file_id": fid,
                "lba": lba,
                "sectors": sectors,
                "blob_off": 0,
                "crc32c": crc32c(blk_bytes),
            })
        elif op == REC_FLUSH:
            raw_counts["flush"] += 1
            ops.append({
                "op": OP_FLUSH,
                "file_id": fid,
                "lba": 0,
                "sectors": 0,
                "blob_off": 0,
                "crc32c": 0,
            })
        elif op == REC_TRUNC:
            raw_counts["trunc"] += 1
            img = images[fid]
            if offset < len(img):
                del img[offset:]
            else:
                ensure_len(img, offset)
        else:
            raise RuntimeError(f"Unknown trace record op={op}")

    return ops, bytes(rle_blob), images, raw_counts


def emit_header(out_path: Path, ops, rle_blob: bytes, images, meta: dict, raw_counts: dict):
    db_bytes = bytes(images[FILE_DB])
    wal_bytes = bytes(images[FILE_WAL])
    db_blocks = ((len(db_bytes) + BLOCK_SIZE - 1) // BLOCK_SIZE) * BLOCK_SIZE
    wal_blocks = ((len(wal_bytes) + BLOCK_SIZE - 1) // BLOCK_SIZE) * BLOCK_SIZE
    db_padded = db_bytes + b"\x00" * (db_blocks - len(db_bytes))
    wal_padded = wal_bytes + b"\x00" * (wal_blocks - len(wal_bytes))

    db_crc = crc32c(db_padded)
    wal_crc = crc32c(wal_padded) if wal_blocks > 0 else 0
    combined_crc = crc32c(wal_padded, db_crc) if wal_blocks > 0 else db_crc

    n_reads = sum(1 for o in ops if o["op"] == OP_READ)
    n_writes = sum(1 for o in ops if o["op"] == OP_WRITE)
    n_flushes = sum(1 for o in ops if o["op"] == OP_FLUSH)

    lines = []
    lines.append("/* SPDX-License-Identifier: BSD-3-Clause */")
    lines.append("/*")
    lines.append(" * AUTO-GENERATED by support/l4h/storage/tools/capture_sqlite_trace.py")
    lines.append(f" * Source workload: real SQLite {meta['sqlite_version']} OLTP + WAL + checkpoints")
    lines.append(
        f" * Captured syscalls: writes={raw_counts['write']} reads={raw_counts['read']} "
        f"flushes={raw_counts['flush']} truncs={raw_counts['trunc']}"
    )
    lines.append(
        f" * Block ops (4096B aligned): total={len(ops)} writes={n_writes} "
        f"reads={n_reads} flushes={n_flushes}"
    )
    lines.append(
        f" * SQLite invariants: accounts={meta['acct_cnt']} sum={meta['acct_sum']} "
        f"ledger={meta['led_cnt']} sum={meta['led_sum']}"
    )
    lines.append(
        f" * Final DB SHA-256: {hashlib.sha256(db_bytes).hexdigest()}"
    )
    lines.append(" */")
    lines.append("#ifndef L4H_STORAGE_TRACE_SQLITE_H")
    lines.append("#define L4H_STORAGE_TRACE_SQLITE_H")
    lines.append("")
    lines.append("#include <stdint.h>")
    lines.append("")
    lines.append("#define SQLITE_TRACE_OP_READ   0u")
    lines.append("#define SQLITE_TRACE_OP_WRITE  1u")
    lines.append("#define SQLITE_TRACE_OP_FLUSH  2u")
    lines.append("")
    lines.append(f"#define SQLITE_DB_BASE_LBA      {SQLITE_DB_BASE_LBA}u")
    lines.append(f"#define SQLITE_WAL_BASE_LBA     {SQLITE_WAL_BASE_LBA}u")
    lines.append(f"#define SQLITE_DB_FINAL_BYTES   {len(db_bytes)}u")
    lines.append(f"#define SQLITE_DB_FINAL_SECTORS {db_blocks // SECTOR_SIZE}u")
    lines.append(f"#define SQLITE_WAL_FINAL_BYTES  {len(wal_bytes)}u")
    lines.append(f"#define SQLITE_WAL_FINAL_SECTORS {wal_blocks // SECTOR_SIZE}u")
    lines.append(f"#define SQLITE_DB_FINAL_CRC32C  0x{db_crc:08x}u")
    lines.append(f"#define SQLITE_WAL_FINAL_CRC32C 0x{wal_crc:08x}u")
    lines.append(f"#define SQLITE_FINAL_CRC32C     0x{combined_crc:08x}u")
    lines.append(f"#define SQLITE_EXPECTED_ACCTS   {meta['acct_cnt']}u")
    lines.append(f"#define SQLITE_EXPECTED_BAL_SUM {meta['acct_sum']}u")
    lines.append(f"#define SQLITE_EXPECTED_LEDGER  {meta['led_cnt']}u")
    lines.append(f"#define SQLITE_EXPECTED_AMT_SUM {meta['led_sum']}u")
    lines.append(f"#define SQLITE_TRACE_OP_COUNT   {len(ops)}u")
    lines.append(f"#define SQLITE_TRACE_BLOB_SIZE  {len(rle_blob)}u")
    lines.append("")
    lines.append("struct sqlite_trace_op {")
    lines.append("\tuint8_t op;")
    lines.append("\tuint8_t file_id;")
    lines.append("\tuint16_t sectors;")
    lines.append("\tuint32_t lba;")
    lines.append("\tuint32_t blob_off;")
    lines.append("\tuint32_t crc32c;")
    lines.append("};")
    lines.append("")
    lines.append("static const struct sqlite_trace_op g_sqlite_trace_ops[SQLITE_TRACE_OP_COUNT] = {")
    for o in ops:
        lines.append(
            f"\t{{ {o['op']}u, {o['file_id']}u, {o['sectors']}u, "
            f"{o['lba']}u, {o['blob_off']}u, 0x{o['crc32c']:08x}u }},"
        )
    lines.append("};")
    lines.append("")
    lines.append("static const uint8_t g_sqlite_trace_blob[SQLITE_TRACE_BLOB_SIZE] = {")
    for i in range(0, len(rle_blob), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in rle_blob[i:i + 16])
        lines.append(f"\t{chunk},")
    lines.append("};")
    lines.append("")
    lines.append("#endif /* L4H_STORAGE_TRACE_SQLITE_H */")
    lines.append("")

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(lines), encoding="utf-8")

    summary = {
        "sqlite_version": meta["sqlite_version"],
        "captured_syscalls": raw_counts,
        "block_ops": {"total": len(ops), "writes": n_writes, "reads": n_reads, "flushes": n_flushes},
        "rle_blob_bytes": len(rle_blob),
        "db_final_bytes": len(db_bytes),
        "wal_final_bytes": len(wal_bytes),
        "db_final_sha256": hashlib.sha256(db_bytes).hexdigest(),
        "db_final_crc32c": f"0x{db_crc:08x}",
        "wal_final_crc32c": f"0x{wal_crc:08x}",
        "combined_crc32c": f"0x{combined_crc:08x}",
        "invariants": {
            "accounts_count": meta["acct_cnt"],
            "accounts_balance_sum": meta["acct_sum"],
            "ledger_count": meta["led_cnt"],
            "ledger_amount_sum": meta["led_sum"],
        },
    }
    summary_path = out_path.with_suffix(".summary.json")
    summary_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    return summary


def main():
    parser = argparse.ArgumentParser(description="Capture real SQLite 3 storage I/O trace")
    parser.add_argument(
        "--out",
        type=Path,
        default=Path(__file__).resolve().parents[1] / "build" / "generated" / "trace_sqlite.h",
    )
    parser.add_argument("--worker", type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args()

    if args.worker is not None:
        meta = run_sqlite_workload(args.worker)
        print(
            f"WORKER_OK sqlite={meta['sqlite_version']} acct_cnt={meta['acct_cnt']} "
            f"acct_sum={meta['acct_sum']} led_cnt={meta['led_cnt']} led_sum={meta['led_sum']}"
        )
        return

    tools_dir = Path(__file__).resolve().parent
    hook_src = tools_dir / "io_trace_hook.c"

    with tempfile.TemporaryDirectory(prefix="l4h-sqlite-capture-") as tmp:
        tmp_path = Path(tmp)
        hook_so = tmp_path / "libio_trace_hook.so"
        db_dir = tmp_path / "db"
        db_dir.mkdir()
        db_path = db_dir / "app.db"
        raw_log = tmp_path / "io_trace.bin"

        subprocess.run(
            ["gcc", "-shared", "-fPIC", "-O2", "-Wall", "-Wextra",
             "-o", str(hook_so), str(hook_src), "-ldl"],
            check=True,
        )

        env = dict(os.environ)
        env["LD_PRELOAD"] = str(hook_so)
        env["SQLITE_TRACE_DIR"] = str(db_dir)
        env["SQLITE_TRACE_LOG"] = str(raw_log)

        res = subprocess.run(
            [sys.executable, str(Path(__file__).resolve()), "--worker", str(db_path)],
            env=env,
            capture_output=True,
            text=True,
            check=True,
        )
        print(res.stdout.strip())

        ops, rle_blob, images, raw_counts = translate_raw_trace(raw_log)

        # Cross-check reconstructed app.db matches the actual SQLite file on disk byte-for-byte
        real_db = db_path.read_bytes()
        if bytes(images[FILE_DB]) != real_db:
            raise RuntimeError(
                f"Reconstructed app.db mismatch: traced={len(images[FILE_DB])} vs real={len(real_db)}"
            )

        # Re-open reconstructed DB with sqlite3 to verify integrity independently
        verify_db = tmp_path / "verify.db"
        verify_db.write_bytes(bytes(images[FILE_DB]))
        conn = sqlite3.connect(str(verify_db))
        ic = conn.execute("PRAGMA integrity_check;").fetchall()
        acct_cnt, acct_sum = conn.execute("SELECT COUNT(*), SUM(balance_cents) FROM accounts;").fetchone()
        led_cnt, led_sum = conn.execute("SELECT COUNT(*), SUM(amount_cents) FROM ledger;").fetchone()
        conn.close()
        if ic != [("ok",)]:
            raise RuntimeError(f"Reconstructed DB integrity_check failed: {ic}")

        meta = {
            "sqlite_version": sqlite3.sqlite_version,
            "acct_cnt": acct_cnt,
            "acct_sum": acct_sum,
            "led_cnt": led_cnt,
            "led_sum": led_sum,
        }
        summary = emit_header(args.out, ops, rle_blob, images, meta, raw_counts)
        print(
            f"CAPTURED: ops={len(ops)} rle_bytes={len(rle_blob)} "
            f"db_bytes={len(real_db)} db_sha256={summary['db_final_sha256']} "
            f"crc32c={summary['combined_crc32c']} header={args.out}"
        )


if __name__ == "__main__":
    main()
