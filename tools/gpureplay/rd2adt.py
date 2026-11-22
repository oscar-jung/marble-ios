#!/usr/bin/env python3
"""Pack a freedreno .rd capture (FD_RD_DUMP=full) for the kernel replay.

  rd2adt.py IN.rd OUT.bin RT_IOVA RT_SIZE [IOVA:SIZE ...]

Extra IOVA:SIZE regions (version 2) are also checked and summarised by the
kernel after the replay (e.g. a texture the draw samples).

Output ("MRPL", little endian):
  u32 magic 'MRPL', u32 version 1
  u64 iova_lo, u64 iova_hi       span of every buffer (mapped linearly)
  u64 rt_iova, u32 rt_size       buffer the kernel checks after the replay
  u32 ncmd, u32 npage
  version 2 only: u32 nextra, nextra x { u64 iova, u32 size }
  ncmd  x { u64 iova, u32 dwords }   top-level cmdstreams, in order
  npage x { u64 iova, 4096 bytes }   non-zero pages of the buffers
Zero pages are left out (the kernel's memory starts zeroed).
"""
import gzip
import struct
import sys

RD_GPUADDR, RD_CMDSTREAM_ADDR, RD_BUFFER_CONTENTS = 3, 6, 12


def main():
    src, out, rt, rt_size = sys.argv[1], sys.argv[2], int(sys.argv[3], 0), int(sys.argv[4], 0)
    extra = [tuple(int(x, 0) for x in a.split(':')) for a in sys.argv[5:]]
    d = gzip.open(src).read() if open(src, 'rb').read(2) == b'\x1f\x8b' else open(src, 'rb').read()
    i, cur, bufs, cmds = 0, None, [], []
    while i < len(d):
        t, sz = struct.unpack_from('<II', d, i)
        p = d[i + 8:i + 8 + sz]
        i += 8 + sz
        if t == RD_GPUADDR:
            lo, size, hi = struct.unpack_from('<III', p)
            cur = (hi << 32 | lo, size)
        elif t == RD_BUFFER_CONTENTS:
            bufs.append((cur[0], p))
        elif t == RD_CMDSTREAM_ADDR:
            lo, dw, hi = struct.unpack_from('<III', p)
            cmds.append((hi << 32 | lo, dw))
    lo = min(a for a, _ in bufs) & ~0xfff
    hi = (max(a + len(b) for a, b in bufs) + 0xfff) & ~0xfff
    pages = []
    for a, b in bufs:
        for o in range(0, len(b), 4096):
            pg = b[o:o + 4096].ljust(4096, b'\0')
            if any(pg):
                pages.append((a + o, pg))
    blob = struct.pack('<4sIQQQIII', b'MRPL', 2 if extra else 1, lo, hi, rt, rt_size, len(cmds), len(pages))
    if extra:
        blob += struct.pack('<I', len(extra)) + b''.join(struct.pack('<QI', a, n) for a, n in extra)
    blob += b''.join(struct.pack('<QI', a, n) for a, n in cmds)
    blob += b''.join(struct.pack('<Q', a) + pg for a, pg in pages)
    open(out, 'wb').write(blob)
    print(f'{out}: span {lo:#x}-{hi:#x} ({(hi - lo) >> 10} KiB), {len(cmds)} cmdstreams, '
          f'{len(pages)} pages, {len(blob)} bytes', file=sys.stderr)


if __name__ == '__main__':
    main()
