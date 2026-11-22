#!/usr/bin/env python3
"""Pack the GPU zap shader (split .mdt + .bNN) into a MARBLZAP blob for the shim.

  tools/zapblob.py FW_DIR/a730_zap OUT.bin [--region 0x8b91a000 --region-size 0x2000 --pas 13]

The shim's shim.zaptest (docs/gpu-plan.md G1) hands it to TrustZone the way
Linux qcom_mdt_pas_init + qcom_mdt_load_no_init do:
  metadata  = ELF header + program headers + hash segment (qcom_mdt_read_metadata)
  mem_setup = (region, ALIGN(max p_paddr+p_memsz, 4K) - min p_paddr) for relocatable images
  segments  = every PT_LOAD that is not the hash segment, copied to
              region + (p_paddr - min p_paddr), memsz beyond filesz zeroed

Layout (little endian):
  0  "MARBLZAP"   8  version 1   12 pas_id   16 region (u64)   24 region_size
  28 mem_size     32 meta_off    36 meta_len 40 nseg           44 crc32 of bytes 64..end
  64 nseg x {dst_off, filesz, memsz, data_off}, then data (meta 4 KiB aligned)
"""
import argparse
import struct
import sys
import zlib

PT_LOAD = 1
MDT_TYPE_MASK, MDT_TYPE_HASH, MDT_RELOCATABLE = 7 << 24, 2 << 24, 1 << 27


def pack(base, region=0x8B91A000, region_size=0x2000, pas=13):
    """MARBLZAP blob bytes and a one-line summary."""
    mdt = open(base + ".mdt", "rb").read()
    if mdt[:4] != b"\x7fELF" or mdt[4] != 1:
        sys.exit("not a 32-bit ELF .mdt")
    phoff, = struct.unpack_from("<I", mdt, 28)
    phentsize, phnum = struct.unpack_from("<HH", mdt, 42)
    phdrs = [struct.unpack_from("<8I", mdt, phoff + i * phentsize) for i in range(phnum)]
    ehdr_size = phoff + phnum * phentsize

    # metadata: headers + hash segment (in the .mdt right after the headers, or in its .bNN)
    hash_i = next(i for i, p in enumerate(phdrs) if p[6] & MDT_TYPE_MASK == MDT_TYPE_HASH)
    hp = phdrs[hash_i]
    if ehdr_size + hp[4] == len(mdt):
        hash_data = mdt[ehdr_size:]
    else:
        hash_data = open(f"{base}.b{hash_i:02d}", "rb").read()[:hp[4]]
    meta = mdt[:ehdr_size] + hash_data

    loads = [(i, p) for i, p in enumerate(phdrs)
             if p[0] == PT_LOAD and p[6] & MDT_TYPE_MASK != MDT_TYPE_HASH and p[5]]
    if not loads:
        sys.exit("no loadable segments")
    reloc = any(p[6] & MDT_RELOCATABLE for _, p in loads)
    lo = min(p[3] for _, p in loads)
    hi = max(p[3] + p[5] for _, p in loads)
    hi = (hi + 0xFFF) & ~0xFFF
    if not reloc:
        sys.exit("image is not relocatable (fixed p_paddr); not handled")
    mem_size = hi - lo
    if mem_size > region_size:
        sys.exit(f"image needs {mem_size:#x} bytes, region has {region_size:#x}")

    segs, datas = [], []
    for i, p in loads:
        fs = p[4]
        data = b""
        if fs:
            if p[1] + fs <= len(mdt):
                data = mdt[p[1]:p[1] + fs]
            else:
                data = open(f"{base}.b{i:02d}", "rb").read()
            if len(data) != fs:
                sys.exit(f"segment {i}: {len(data)} bytes, phdr says {fs}")
        segs.append([p[3] - lo, fs, p[5], 0])
        datas.append(data)

    body_off = 64 + 16 * len(segs)
    meta_off = (body_off + 0xFFF) & ~0xFFF
    blob = bytearray(meta_off) + meta
    for s, d in zip(segs, datas):
        blob += b"\0" * (-len(blob) % 16)
        s[3] = len(blob)
        blob += d
    for n, s in enumerate(segs):
        struct.pack_into("<4I", blob, 64 + 16 * n, *s)
    struct.pack_into("<8sIIQIIIIII", blob, 0, b"MARBLZAP", 1, pas, region, region_size,
                     mem_size, meta_off, len(meta), len(segs), 0)
    struct.pack_into("<I", blob, 44, zlib.crc32(bytes(blob[64:])))
    return bytes(blob), (f"pas {pas}, meta {len(meta)} B, mem_setup {region:#x}+{mem_size:#x}, "
                         + ", ".join(f"seg +{s[0]:#x} {s[1]:#x}/{s[2]:#x}" for s in segs))


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("base", help="path without extension, e.g. build-local/fw/gpu/a730_zap")
    ap.add_argument("out")
    ap.add_argument("--region", type=lambda s: int(s, 0), default=0x8B91A000)
    ap.add_argument("--region-size", type=lambda s: int(s, 0), default=0x2000)
    ap.add_argument("--pas", type=int, default=13)
    a = ap.parse_args()
    blob, info = pack(a.base, a.region, a.region_size, a.pas)
    open(a.out, "wb").write(blob)
    print(f"{a.out}: {info}")


if __name__ == "__main__":
    main()
