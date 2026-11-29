#!/usr/bin/env python3
"""The system image (userland/system.apfs) as an Android sparse image for Odin's AP slot: what the
phone's partition (USERDATA on the XCover5) gets written with, from its first block.

usage: mkuserdata.py system.apfs OUT.tar [--name userdata.img]

Odin wants the sparse format for a big partition (the older XCover5 tree's experience: it takes
img2simg's output, and refuses a raw image). Blocks of zeros become FILL chunks, which the phone
writes as zeros: nothing of what was on the partition before is left inside the image's range.
Writing this erases the partition: everything on it is gone.

The image is read a piece at a time and the sparse file is written next to OUT.tar first (a few
GB are not held in memory).
"""
import argparse
import os
import struct
import tarfile
import time
from pathlib import Path

BLK = 4096
MAGIC = 0xed26ff3a
RAW, FILL = 0xcac1, 0xcac2
RUN_MOST = 0x8000                       # blocks a chunk (128 MB)


def write_sparse(src, dst):
    size = os.path.getsize(src)
    blocks = (size + BLK - 1) // BLK
    zero = bytes(BLK)
    chunks = 0
    with open(src, 'rb') as f, open(dst, 'wb') as out:
        out.write(bytes(28))            # the header, written at the end
        run_zero, run = None, []

        def flush():
            nonlocal chunks, run
            if not run:
                return
            if run_zero:
                out.write(struct.pack('<HHII', FILL, 0, len(run), 16) + struct.pack('<I', 0))
            else:
                out.write(struct.pack('<HHII', RAW, 0, len(run), 12 + len(run) * BLK))
                out.write(b''.join(run))
            chunks += 1
            run = []

        for _ in range(blocks):
            b = f.read(BLK)
            b = b + bytes(BLK - len(b))
            is_zero = b == zero
            if run and (is_zero != run_zero or len(run) == RUN_MOST):
                flush()
            run_zero = is_zero
            run.append(b if not is_zero else b'')
        flush()
        out.seek(0)
        out.write(struct.pack('<IHHHHIIII', MAGIC, 1, 0, 28, 12, BLK, blocks, chunks, 0))
    return size, blocks, chunks


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('image', type=Path)
    ap.add_argument('out', type=Path)
    ap.add_argument('--name', default='userdata.img')
    a = ap.parse_args()
    sparse = a.out.with_name(a.out.name + '.sparse')
    size, blocks, chunks = write_sparse(a.image, sparse)
    with tarfile.open(a.out, 'w', format=tarfile.USTAR_FORMAT) as t:
        info = t.gettarinfo(str(sparse), arcname=a.name)
        info.mtime = int(time.time())
        info.mode = 0o644
        info.uid = info.gid = 0
        info.uname = info.gname = ''
        with open(sparse, 'rb') as f:
            t.addfile(info, fileobj=f)
    sparse_size = os.path.getsize(sparse)
    sparse.unlink()
    print(f'{a.out}: {a.name}, {size >> 20} MB image ({blocks} blocks) as {sparse_size >> 20} MB sparse, {chunks} chunks')


if __name__ == '__main__':
    main()
