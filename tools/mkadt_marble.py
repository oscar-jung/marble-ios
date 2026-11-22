#!/usr/bin/env python3
"""Build the Apple Device Tree for the SWEET kernel running on marble (POCO F5).

ios-sweet's mkadt.py (third_party/ios-sweet/tools, MIT) builds the minimal ADT
the SWEET kernel reads; every MMIO address comes from module constants. This
sets those constants to marble's values (docs/hardware-inventory.md, measured
on the phone in M0-M5a), builds the tree, then adjusts it:

  - /arm-io/gic: redistributor-stride 0x40000 (Gunyah's virtual GICv3, M3;
    read by xnu/marble-patches/1002)
  - / compatible: adds xiaomi,marble and qcom,sm7475 ('xiaomi,sweet' stays:
    SweetPlatformExpert matches it)
  - /cpus: kryo compatible kept for SweetCPU matching; reg = MPIDR Aff1
    (0x000-0x700, as on marble)
  - /sweet-ufs removed unless --ufs: with it, XNU's sweet_ufs driver (plus
    xnu/marble-patches/1005, the SSU wake) serves a GPT partition as the
    root disk (rd=ufsroot0 ufsroot=<name>); the UFS host is at the same
    0x1d84000 as on sweet

  - /arm-io/marble-gpu only with --gpu-fw DIR: the Adreno firmware the
    kernel's GPU bring-up (xnu/marble-patches/1011, boot-arg marblegpu=1)
    reads: "zap" (MARBLZAP blob, tools/zapblob.py), "sqe" (a730_sqe.fw),
    "gmu" (gmu_gen70000.bin). The files come from the phone's vendor image
    and are not redistributable: only local boot images carry them

  - /product: copied from the real D22AP device tree (ios-sweet mkadt.py's
    d22ap_product), read from build-local/ipsw/dt/d22ap.adt (an Apple
    artifact, extracted from the IPSW: DeviceTree.d22ap.im4p, never in git).
    libMobileGestalt takes the artwork / graphics traits from it; without it
    UIKit's asset lookups fail and SpringBoard aborts
    (BoundingPathBitmap-1125x2436-375x812-3.00x). Missing file: a minimal
    hand-written node with the iPhone X values instead
  - /marble-files only with --install DIR: every directory and file under
    DIR, installed at the same path on the root volume by the kernel right
    after the root mounts (xnu/marble-patches: bsd/dev/marble_files.c, needs
    rootrw=1). Properties: count, p<i> path, m<i> mode (S_IFDIR for
    directories), d<i> bytes. Parents come before children

  mkadt_marble.py OUT.adt [--qemu] [--ufs] [--gpu-fw DIR] [--gpu-replay FILE] [--install DIR] [--dump]

--qemu: QEMU virt instead of the phone (GIC 0x08000000/0x080a0000 with the
GICv3 default stride, CNTFRQ 62.5 MHz, one CPU, RAM at 0x100000000), for a
marble-flavoured kernel (framebuffer 0xb8000000) under shim/'s qemu-xnu with
QEMU_FB_BASE=0xb8000000 and -m 8G.
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "third_party", "ios-sweet", "tools"))
sys.path.insert(0, HERE)
import adt  # noqa: E402
import mkadt  # noqa: E402

# ---- marble (POCO F5, SM7475) ----
PHYS_BASE = 0x840000000      # /memory bank 3, no reserved-memory inside (M1)
MEM_SIZE = 0x140000000       # 5 GiB; RAM probe 63/63 over all of it (M5a)
GICD, GICD_SIZE = 0x17100000, 0x10000
GICR, GICR_SIZE = 0x17180000, 8 * 0x40000
GICR_STRIDE = 0x40000        # 4 frames per redistributor (M3)
FB, FB_SIZE = 0xB8000000, 0x2B00000   # cont_splash_region (M0)
TIMEBASE = 19200000
VTIMER_INTID = 27            # PPI 11 (M3: 30 IRQs / 300 ms at 100 Hz)

# ---- QEMU virt, for the same kernel ----
QEMU_PHYS_BASE = 0x100000000
QEMU_MEM_SIZE = 0x100000000


def u64(*v):
    return struct.pack("<%dQ" % len(v), *v)


def cstr(s):
    return s.encode() + b"\0"


def set_prop(node, name, value):
    for i, (n, flags, _) in enumerate(node.props):
        if n == name:
            node.props[i] = (n, flags, value)
            return
    node.props.append((name, 0, value))


def child(node, name):
    for c in node.children:
        if c.name == name:
            return c
    raise KeyError(name)


def install_node(top):
    entries = []
    for d, dirs, files in os.walk(top):
        dirs.sort()
        rel = "/" + os.path.relpath(d, top) if d != top else None
        if rel:
            entries.append((rel, 0o40755, b""))
        for f in sorted(files):
            full = os.path.join(d, f)
            mode = 0o100755 if os.access(full, os.X_OK) else 0o100644
            entries.append(("/" + os.path.relpath(full, top), mode, open(full, "rb").read()))
    props = [("count", struct.pack("<I", len(entries)))]
    for i, (path, mode, data) in enumerate(entries):
        props += [(f"p{i}", cstr(path)), (f"m{i}", struct.pack("<I", mode)), (f"d{i}", data)]
    return mkadt.node("marble-files", props), entries


D22AP_LOCAL = os.path.join(HERE, "..", "build-local", "ipsw", "dt", "d22ap.adt")
_d22ap_product = mkadt.d22ap_product
mkadt.d22ap_product = lambda path=None: _d22ap_product(D22AP_LOCAL if os.path.exists(D22AP_LOCAL) else
                                                      (path or mkadt.D22AP_ADT))


def build(qemu=False, ufs=False, gpu_fw=None, install=None, gpu_replay=None):
    mkadt.PHYS_BASE, mkadt.MEM_SIZE = (QEMU_PHYS_BASE, QEMU_MEM_SIZE) if qemu else (PHYS_BASE, MEM_SIZE)
    mkadt.GICD, mkadt.GICD_SIZE = GICD, GICD_SIZE
    mkadt.GICR, mkadt.GICR_SIZE = GICR, GICR_SIZE
    mkadt.FB, mkadt.FB_SIZE = FB, FB_SIZE
    mkadt.TIMEBASE = TIMEBASE
    mkadt.VTIMER_INTID = VTIMER_INTID
    root = mkadt.build(qemu=qemu)

    set_prop(root, "compatible", cstr("D22AP") + cstr("iPhone10,3") + cstr("xiaomi,sweet") +
             cstr("xiaomi,marble") + cstr("qcom,sm7475") + cstr("AppleARM"))
    gic = child(child(root, "arm-io"), "gic")
    if not qemu:
        set_prop(gic, "redistributor-stride", u64(GICR_STRIDE))
    if not ufs:
        root.children = [c for c in root.children if c.name != "sweet-ufs"]
    if not any(c.name == "product" for c in root.children):
        # fallback when build-local/ipsw/dt/d22ap.adt is missing
        root.children.append(mkadt.node("product", [
            ("product-name", cstr("iPhone X")),
            ("product-description", cstr("iPhone X")),
            ("artwork-device-idiom", cstr("iphone")),
            ("artwork-device-subtype", struct.pack("<I", 2436)),
            ("artwork-scale-factor", struct.pack("<I", 3)),
            ("artwork-display-gamut", cstr("P3")),
            ("artwork-dynamic-displaymode", struct.pack("<I", 0)),
            ("graphics-featureset-class", cstr("APPLE4")),
            ("graphics-featureset-fallbacks", cstr("APPLE3:APPLE2:APPLE1:GLES2,0")),
            ("home-button-type", struct.pack("<I", 2)),
        ]))
    # Display gamut sRGB, not D22's P3: with a Metal device CoreAnimation then
    # renders BGRA8 like the panel (and the framebuffer's CPU copy), not the
    # extended-range 'b3a8'/'w30r' formats the Adreno has no equivalent of.
    set_prop(child(root, "product"), "artwork-display-gamut", cstr("sRGB"))
    if gpu_fw:
        import zapblob
        zap, _ = zapblob.pack(os.path.join(gpu_fw, "a730_zap"))
        child(root, "arm-io").children.append(mkadt.node("marble-gpu", [
            ("compatible", cstr("qcom,adreno-725")),
            ("zap", zap),
            ("sqe", open(os.path.join(gpu_fw, "a730_sqe.fw"), "rb").read()),
            ("gmu", open(os.path.join(gpu_fw, "gmu_gen70000.bin"), "rb").read())]
            + ([("replay", open(gpu_replay, "rb").read())] if gpu_replay else [])))
    if install:
        node, entries = install_node(install)
        root.children.append(node)
        for path, mode, data in entries:
            print(f"install {mode:o} {len(data):7} {path}", file=sys.stderr)
    return root


def main() -> None:
    if len(sys.argv) < 2 or sys.argv[1].startswith("-"):
        sys.exit(__doc__)
    gpu_fw = sys.argv[sys.argv.index("--gpu-fw") + 1] if "--gpu-fw" in sys.argv else None
    install = sys.argv[sys.argv.index("--install") + 1] if "--install" in sys.argv else None
    gpu_replay = sys.argv[sys.argv.index("--gpu-replay") + 1] if "--gpu-replay" in sys.argv else None
    root = build(qemu="--qemu" in sys.argv, ufs="--ufs" in sys.argv, gpu_fw=gpu_fw, install=install,
                 gpu_replay=gpu_replay)
    blob = adt.serialize(root)
    open(sys.argv[1], "wb").write(blob)
    if "--dump" in sys.argv:
        adt.dump(adt.parse(blob)[0])
    print(f"{sys.argv[1]}: {len(blob)} bytes", file=sys.stderr)


if __name__ == "__main__":
    main()
