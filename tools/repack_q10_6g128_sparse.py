#!/usr/bin/env python3
"""Fast, AOSP-compliant 4096-block Android sparse repacker for Q10 16 GiB rootfs.ext4.

Streams 16 MiB chunks over WSL 9p, emits <=64 MiB RAW chunks + 0-FILL chunks,
hardlinks SP_Flash/userdata_q10_6g128_linux_20261206.simg to avoid duplicate 3 GiB disk usage,
strictly verifies the output sparse stream, and updates ROOTFS-SHA256SUMS + active-profile.json.
"""
from __future__ import annotations

from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import time

ROOT = Path('/mnt/d/Bin-Download/KTR2')
TAG = '20261206'
OUT = ROOT / f'linux-port/out/q10-6g128-steam-linux-{TAG}'
RAW = Path(os.environ.get('KTR2_RAW_IMG', str(OUT / 'rootfs.ext4')))
SIMG = OUT / 'userdata-q10-6g128.simg'
SP_SIMG = ROOT / f'SP_Flash/userdata_q10_6g128_linux_{TAG}.simg'

BLK = 4096
ZERO_BLK = b'\x00' * BLK
MAX_RAW_BLOCKS = 16384  # 64 MiB max per RAW chunk (AOSP/SP Flash safe)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open('rb') as f:
        while True:
            b = f.read(16 * 1024 * 1024)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def main() -> None:
    t0 = time.time()
    raw_size = RAW.stat().st_size
    assert raw_size == 17179869184, f'Expected 16 GiB (17179869184), got {raw_size}'
    total_blocks = raw_size // BLK

    tmp_simg = OUT / 'userdata-q10-6g128.simg.tmp'
    if tmp_simg.exists():
        tmp_simg.unlink()

    raw_hasher = hashlib.sha256()
    chunks = 0
    fill_chunks = 0
    raw_chunks = 0

    with RAW.open('rb') as fin, tmp_simg.open('wb') as fout:
        fout.write(b'\x00' * 28)

        fill_run = 0
        raw_buf = bytearray()
        raw_run = 0

        def flush_fill() -> None:
            nonlocal fill_run, chunks, fill_chunks
            if fill_run:
                fout.write(struct.pack('<HHIII', 0xCAC2, 0, fill_run, 16, 0))
                chunks += 1
                fill_chunks += 1
                fill_run = 0

        def flush_raw() -> None:
            nonlocal raw_run, chunks, raw_chunks
            if raw_run:
                fout.write(struct.pack('<HHII', 0xCAC1, 0, raw_run, 12 + raw_run * BLK))
                fout.write(raw_buf)
                raw_buf.clear()
                chunks += 1
                raw_chunks += 1
                raw_run = 0

        read_size = 16 * 1024 * 1024
        while True:
            buf = fin.read(read_size)
            if not buf:
                break
            raw_hasher.update(buf)
            if not any(buf):
                flush_raw()
                fill_run += len(buf) // BLK
                continue
            mv = memoryview(buf)
            for off in range(0, len(buf), BLK):
                blk = mv[off:off + BLK]
                if blk == ZERO_BLK:
                    flush_raw()
                    fill_run += 1
                else:
                    flush_fill()
                    raw_buf.extend(blk)
                    raw_run += 1
                    if raw_run >= MAX_RAW_BLOCKS:
                        flush_raw()

        flush_fill()
        flush_raw()

        fout.seek(0)
        fout.write(struct.pack('<IHHHHIIII', 0xED26FF3A, 1, 0, 28, 12, BLK, total_blocks, chunks, 0))

    if SIMG.exists():
        SIMG.unlink()
    tmp_simg.rename(SIMG)
    if SP_SIMG.exists():
        SP_SIMG.unlink()
    try:
        os.link(SIMG, SP_SIMG)
    except OSError:
        shutil.copy2(SIMG, SP_SIMG)

    simg_hasher = hashlib.sha256()
    with SIMG.open('rb') as sf:
        hdr = sf.read(28)
        simg_hasher.update(hdr)
        magic, maj, min_, hsz, csz, bsz, blks, chks, _crc = struct.unpack('<IHHHHIIII', hdr)
        assert (magic, maj, min_, hsz, csz, bsz, blks, chks) == (
            0xED26FF3A, 1, 0, 28, 12, 4096, total_blocks, chunks
        )
        tot = 0
        for _ in range(chks):
            ch = sf.read(12)
            simg_hasher.update(ch)
            kind, res, cnt, length = struct.unpack('<HHII', ch)
            assert res == 0 and cnt > 0 and kind in (0xCAC1, 0xCAC2)
            rem = length - 12
            while rem:
                d = sf.read(min(rem, 16 * 1024 * 1024))
                assert d
                simg_hasher.update(d)
                rem -= len(d)
            tot += cnt
        assert tot == blks and not sf.read(1)

    raw_sha = raw_hasher.hexdigest()
    simg_sha = simg_hasher.hexdigest()
    simg_bytes = SIMG.stat().st_size
    boot_sha = sha256_file(OUT / 'boot-candidate/boot_a.candidate.img')
    init_sha = sha256_file(OUT / 'boot-candidate/init_boot_a.candidate.img')

    (OUT / 'ROOTFS-SHA256SUMS').write_text(
        f'{boot_sha}  boot-candidate/boot_a.candidate.img\n'
        f'{init_sha}  boot-candidate/init_boot_a.candidate.img\n'
        f'{simg_sha}  userdata-q10-6g128.simg\n'
        f'# expanded 16GiB ext4 sha256: {raw_sha}\n',
        encoding='utf-8',
    )

    ap_path = ROOT / 'SP_Flash/active-profile.json'
    if ap_path.exists():
        ap = json.loads(ap_path.read_text(encoding='utf-8'))
        ap['files']['boot_a']['sha256'] = boot_sha
        ap['files']['init_boot_a']['sha256'] = init_sha
        ap['files']['userdata']['bytes'] = simg_bytes
        ap['files']['userdata']['sha256'] = simg_sha
        ap['repackaged_at'] = datetime.now(timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')
        ap_path.write_text(json.dumps(ap, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')

    print(f'Done in {time.time() - t0:.1f}s: {simg_bytes} bytes ({simg_bytes/1024**3:.3f} GiB), '
          f'chunks={chunks} (raw={raw_chunks}, fill={fill_chunks})')
    print(f'rootfs.ext4 SHA256:   {raw_sha}')
    print(f'userdata.simg SHA256: {simg_sha}')


if __name__ == '__main__':
    main()
