#!/usr/bin/env python3
"""Apply ios-sweet's bring-up root changes to marble's iOS root, without root.

  tools/iosroot_tweaks.py IOS_ROOT.dmg

Attaches the raw HFS+ image from tools/mkiosroot_mac.py read-write, then
  - moves msh from /usr/appleinternal/sbin/launchd.development to
    .../launchd.msh: boot-arg launchdsuffix=msh starts it, without the
    boot-arg the kernel runs Apple's /sbin/launchd
  - runs third_party/ios-sweet/tools/sweet_root_tweaks.py (launchd.plist
    _PanicOnCrash off and CommCenter removed, containers, Setup skipped,
    migration done, audio/MediaToolbox crash workarounds, SpringBoard
    watchdogs off). Its chown/chmod calls cannot take effect here (every
    file belongs to the builder), so they are recorded: changed files keep
    the IPSW owner from the manifest, new files get the owner the script
    asked for
  - appends those entries to /marble/manifest.tsv (later lines win), for
    msh's `apply`
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "third_party", "ios-sweet", "tools"))
import sweet_root_tweaks as tw  # noqa: E402


def main() -> None:
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    img = os.path.abspath(sys.argv[1])
    mnt = os.path.join(os.path.dirname(img), "mnt-root")
    os.makedirs(mnt, exist_ok=True)
    subprocess.run(["hdiutil", "attach", "-nobrowse", "-owners", "on", "-mountpoint", mnt, img],
                   check=True, stdout=subprocess.DEVNULL)
    try:
        man_path = mnt + "/marble/manifest.tsv"
        own = {}
        for ln in open(man_path):
            u, g, m, t, p = ln.rstrip("\n").split("\t")
            own[p] = (int(u), int(g), int(m, 8), t)
        extra = {}

        def rel(path):
            path = os.path.abspath(path)
            assert path.startswith(mnt + "/"), path
            return path[len(mnt):]

        def rec(path, uid=None, gid=None, mode=None):
            r = rel(path)
            u, g, m, t = extra.get(r, own.get(r, (None, None, None, None)))
            if r in own:                 # an IPSW file: keep its owner, take the new mode
                u, g = own[r][0], own[r][1]
            else:
                u = uid if uid is not None else (u if u is not None else 0)
                g = gid if gid is not None else (g if g is not None else 0)
            if mode is not None:
                m = mode
            if m is None:
                m = 0o755 if os.path.isdir(path) else 0o644
            t = "d" if os.path.isdir(path) else "l" if os.path.islink(path) else "f"
            extra[r] = (u, g, m, t)

        real_chmod = os.chmod
        tw.os.chown = lambda p, u, g: rec(p, uid=u, gid=g)
        tw.os.chmod = lambda p, m: (real_chmod(p, m), rec(p, mode=m))

        # msh: launchd.development -> launchd.msh
        old, new = "/usr/appleinternal/sbin/launchd.development", "/usr/appleinternal/sbin/launchd.msh"
        if os.path.exists(mnt + old):
            os.rename(mnt + old, mnt + new)
            extra[new] = (0, 0, 0o755, "f")
            print("msh ->", new)

        # VirtualAudio.plugin moves: carry its manifest entries along
        src = "/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin"
        dst = "/Library/Audio/Plug-Ins/HAL.disabled/VirtualAudio.plugin"
        moving = os.path.exists(mnt + src)
        tw.main.__globals__["sys"].argv = ["sweet_root_tweaks.py", mnt]
        tw.main()
        if moving:
            extra["/Library/Audio/Plug-Ins/HAL.disabled"] = (0, 0, 0o755, "d")
            for p, v in own.items():
                if p == src or p.startswith(src + "/"):
                    extra[dst + p[len(src):]] = v
        # directories the script created along the way (makedirs): root 755 unless recorded
        for r in list(extra):
            q = os.path.dirname(r)
            while q not in ("", "/") and q not in own and q not in extra:
                extra[q] = (0, 0, 0o755, "d")
                q = os.path.dirname(q)
        with open(man_path, "a") as f:
            for p in sorted(extra, key=lambda p: (p.count("/"), p)):
                u, g, m, t = extra[p]
                f.write(f"{u}\t{g}\t{m:o}\t{t}\t{p}\n")
        print(f"manifest: {len(extra)} entries appended")
        for p in sorted(extra)[:40]:
            print("  ", extra[p][0], extra[p][1], oct(extra[p][2]), extra[p][3], p)
    finally:
        subprocess.run(["hdiutil", "detach", mnt, "-quiet"], check=True)


if __name__ == "__main__":
    main()
