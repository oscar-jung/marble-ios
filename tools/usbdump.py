#!/usr/bin/env python3
"""Receive partition dumps from the marble shim (cmdline shim.usb=1 shim.dump=NAME).

The shim prints "MARBLE-DUMP-BEGIN <name> <bytes>\\n" on its USB log channel,
then sends exactly <bytes> raw bytes, then "MARBLE-DUMP-END ...". This saves
each raw part, the text around it to OUT.log, and prints the SHA-256.

  tools/usbdump.py OUT [--wait-secs 120]               one dump -> OUT
  tools/usbdump.py DIR --count 2 [--wait-secs 120]     N dumps -> DIR/<name>.bin
                                                       (shim.dump=gpt sends 2)
"""
import argparse
import hashlib
import os
import sys
import time

sys.path.insert(0, __file__.rsplit("/", 1)[0])
import usb.core  # noqa: E402
import usb.util  # noqa: E402
from usblog import EP_IN, find  # noqa: E402

BEGIN = b"MARBLE-DUMP-BEGIN "
END = b"MARBLE-DUMP-END"


def read(dev, n, timeout):
    return bytes(dev.read(EP_IN, n, timeout=timeout))


def receive(dev, log, pending, out_for):
    """Receive one dump. pending: bytes already read. Returns leftover bytes."""
    text = bytearray(pending)
    while True:
        i = text.find(BEGIN)
        if i >= 0 and text.find(b"\n", i) >= 0:
            break
        try:
            text += read(dev, 16384, 60000)
        except usb.core.USBTimeoutError:
            sys.exit("[usbdump] no BEGIN line within 60 s")
    j = text.find(b"\n", i)
    name, size = text[i + len(BEGIN):j].decode().split()
    size = int(size)
    log.write(text[:j + 1])
    sys.stdout.write(text[:j + 1].decode("utf-8", "replace"))
    rest = bytes(text[j + 1:])
    out = out_for(name)

    h = hashlib.sha256()
    got = 0
    t0 = time.time()
    with open(out, "wb") as f:
        if rest:
            part = rest[:size]
            f.write(part)
            h.update(part)
            got = len(part)
            rest = rest[len(part):]
        last = 0
        while got < size:
            want = min(1 << 20, size - got)
            try:
                chunk = read(dev, want, 15000)
            except usb.core.USBTimeoutError:
                sys.exit(f"[usbdump] stalled at {got} of {size} bytes")
            if len(chunk) > size - got:   # the END text came in the same transfer
                rest = chunk[size - got:]
                chunk = chunk[:size - got]
            f.write(chunk)
            h.update(chunk)
            got += len(chunk)
            if got - last >= 64 << 20 or got == size:
                rate = got / (time.time() - t0 + 1e-9) / 1e6
                sys.stderr.write(f"\r[usbdump] {name}: {got >> 20}/{size >> 20} MiB, {rate:.1f} MB/s")
                last = got
    sys.stderr.write("\n")

    # trailing text up to and including the END line
    tail = bytearray(rest)
    try:
        while True:
            k = tail.find(END)
            if k >= 0 and tail.find(b"\n", k) >= 0:
                break
            tail += read(dev, 16384, 10000)
    except usb.core.USBTimeoutError:
        k = -1
    cut = tail.find(b"\n", k) + 1 if k >= 0 else len(tail)
    log.write(tail[:cut])
    sys.stdout.write(tail[:cut].decode("utf-8", "replace"))
    print(f"{out}: {got} bytes, sha256 {h.hexdigest()}")
    open(out + ".sha256", "w").write(f"{h.hexdigest()}  {os.path.basename(out)}\n")
    return bytes(tail[cut:])


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("out")
    ap.add_argument("--count", type=int, default=1)
    ap.add_argument("--wait-secs", type=float, default=120)
    a = ap.parse_args()

    if a.count > 1:
        os.makedirs(a.out, exist_ok=True)
        log_path = os.path.join(a.out, "dump.log")

        def out_for(name):
            return os.path.join(a.out, name + ".bin")
    else:
        log_path = a.out + ".log"

        def out_for(name):
            return a.out

    start = time.time()
    dev = None
    while dev is None:
        dev = find()
        if dev is None:
            if time.time() - start > a.wait_secs:
                sys.exit("[usbdump] no device")
            time.sleep(0.2)
    try:
        dev.set_configuration(1)
    except usb.core.USBError:
        pass
    usb.util.claim_interface(dev, 0)
    sys.stderr.write("[usbdump] connected\n")

    with open(log_path, "wb") as log:
        pending = b""
        for _ in range(a.count):
            pending = receive(dev, log, pending, out_for)
    usb.util.release_interface(dev, 0)


if __name__ == "__main__":
    main()
