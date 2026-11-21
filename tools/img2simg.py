#!/usr/bin/env python3
"""Raw image -> Android sparse image (for fastboot flash), like AOSP img2simg.

  tools/img2simg.py RAW.img OUT.simg [--block 4096]

Runs of identical 32-bit-pattern blocks (all-zero free space above all)
become FILL chunks, everything else RAW chunks. FILL is written by the
bootloader, so unlike DONT_CARE the partition ends up exactly equal to RAW
(no stale data from what the partition held before).
"""
import argparse
import os
import struct
import sys

MAGIC = 0xED26FF3A
RAW, FILL = 0xCAC1, 0xCAC2


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("raw")
    ap.add_argument("out")
    ap.add_argument("--block", type=int, default=4096)
    a = ap.parse_args()
    bs = a.block
    size = os.path.getsize(a.raw)
    if size % bs:
        sys.exit(f"{a.raw}: size {size} is not a multiple of {bs}")
    total = size // bs

    src = open(a.raw, "rb")
    out = open(a.out, "wb")
    out.write(b"\0" * 28)               # header, written last
    chunks = 0
    raw_blocks = 0
    cur = None                          # ("raw", [bytes...]) or ("fill", pattern, count)

    def flush():
        nonlocal cur, chunks, raw_blocks
        if cur is None:
            return
        if cur[0] == "raw":
            data = b"".join(cur[1])
            out.write(struct.pack("<HHII", RAW, 0, len(data) // bs, 12 + len(data)))
            out.write(data)
            raw_blocks += len(data) // bs
        else:
            out.write(struct.pack("<HHII", FILL, 0, cur[2], 16))
            out.write(cur[1])
        chunks += 1
        cur = None

    step = 256                          # read 1 MiB at a time
    done = 0
    while done < total:
        buf = src.read(min(step, total - done) * bs)
        for i in range(0, len(buf), bs):
            blk = buf[i:i + bs]
            pat = blk[:4]
            if blk == pat * (bs // 4):
                if cur and cur[0] == "fill" and cur[1] == pat:
                    cur = ("fill", pat, cur[2] + 1)
                else:
                    flush()
                    cur = ("fill", pat, 1)
            else:
                if cur and cur[0] == "raw" and len(cur[1]) < 4096:   # cap RAW chunks at 16 MiB
                    cur[1].append(blk)
                else:
                    flush()
                    cur = ("raw", [blk])
        done += len(buf) // bs
        if done % (256 * 1024) == 0:
            sys.stderr.write(f"\r{done * bs >> 30}/{size >> 30} GiB")
    flush()
    out.seek(0)
    out.write(struct.pack("<IHHHHIIII", MAGIC, 1, 0, 28, 12, bs, total, chunks, 0))
    out.close()
    sys.stderr.write("\n")
    print(f"{a.out}: {total} blocks, {chunks} chunks, {raw_blocks * bs >> 20} MiB of data, "
          f"{os.path.getsize(a.out) >> 20} MiB file")


if __name__ == "__main__":
    main()
