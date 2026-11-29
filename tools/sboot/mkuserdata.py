#!/usr/bin/env python3
"""The system image (userland/system.apfs) as an Android sparse image for Odin's AP slot: what the
phone's partition (USERDATA on the XCover5) gets written with, from its first block.

usage: mkuserdata.py system.apfs OUT.tar [--name userdata.img]

Odin wants the sparse format for a big partition (the older XCover5 tree's experience: it takes
img2simg's output, and refuses a raw image). Blocks of zeros become FILL chunks, which the phone
writes as zeros: nothing of what was on the partition before is left inside the image's range.
Writing this erases the partition: everything on it is gone.
"""
import argparse
import io
import struct
import tarfile
import time
from pathlib import Path

BLK = 4096
MAGIC = 0xed26ff3a
RAW, FILL = 0xcac1, 0xcac2


def sparse(data):
    blocks = (len(data) + BLK - 1) // BLK
    data = data + bytes(blocks * BLK - len(data))
    zero = bytes(BLK)
    chunks = []
    i = 0
    while i < blocks:
        is_zero = data[i * BLK:(i + 1) * BLK] == zero
        j = i + 1
        while j < blocks and (data[j * BLK:(j + 1) * BLK] == zero) == is_zero and j - i < 0x20000:
            j += 1
        if is_zero:
            chunks.append(struct.pack('<HHII', FILL, 0, j - i, 12 + 4) + struct.pack('<I', 0))
        else:
            chunks.append(struct.pack('<HHII', RAW, 0, j - i, 12 + (j - i) * BLK) + data[i * BLK:j * BLK])
        i = j
    header = struct.pack('<IHHHHIIII', MAGIC, 1, 0, 28, 12, BLK, blocks, len(chunks), 0)
    return header + b''.join(chunks)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('image', type=Path)
    ap.add_argument('out', type=Path)
    ap.add_argument('--name', default='userdata.img')
    a = ap.parse_args()
    raw = a.image.read_bytes()
    img = sparse(raw)
    with tarfile.open(a.out, 'w', format=tarfile.USTAR_FORMAT) as t:
        info = tarfile.TarInfo(a.name)
        info.size = len(img)
        info.mtime = int(time.time())
        info.mode = 0o644
        t.addfile(info, fileobj=io.BytesIO(img))
    print(f'{a.out}: {a.name}, {len(raw) >> 20} MB image as {len(img) >> 20} MB sparse')


if __name__ == '__main__':
    main()
