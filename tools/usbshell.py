#!/usr/bin/env python3
"""Interactive console for marble's XNU over USB (patches 1006 + 1008).

XNU in log mode (sweetusb=3) streams the console on bulk IN 0x81 and takes
console input on bulk OUT 0x01 (/dev/console, with the tty's echo and line
editing). This puts the local terminal in raw mode, sends every key to the
phone and prints everything the phone sends, so a shell on /dev/console
(userland/msh, PID 1) works like a serial terminal. All received text is
also appended to the log file.

  tools/usbshell.py [--out build-local/logs/shell-<time>.log] [--wait-secs N]
  tools/usbshell.py --run "CMD" [--run "CMD" ...] [--quiet-secs 2]

Ctrl-] quits. Over the shim (no OUT endpoint) it only prints. --run: send each
command (plus Enter) in turn, wait until the output has been quiet for
--quiet-secs, then exit: for scripted checks without a terminal.
"""
import argparse
import datetime
import os
import select
import sys
import termios
import threading
import time
import tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import usb.core  # noqa: E402
import usb.util  # noqa: E402
from usblog import EP_IN, find  # noqa: E402

EP_OUT = 0x01
QUIT = 0x1d  # Ctrl-]


class Link:
    def __init__(self, dev, log):
        self.dev, self.log = dev, log
        self.alive = True
        self.last_rx = time.time()
        intf = dev.get_active_configuration()[(0, 0)]
        self.can_send = any(e.bEndpointAddress == EP_OUT for e in intf)

    def reader(self):
        while self.alive:
            try:
                data = bytes(self.dev.read(EP_IN, 16384, timeout=500))
            except usb.core.USBTimeoutError:
                continue
            except usb.core.USBError as e:
                sys.stderr.write(f"\r\n[usbshell] device gone: {e}\r\n")
                self.alive = False
                return
            if data:
                self.last_rx = time.time()
                os.write(1, data)
                self.log.write(data)
                self.log.flush()

    def send(self, data):
        if not self.can_send:
            return
        try:
            self.dev.write(EP_OUT, data, timeout=2000)
        except usb.core.USBError as e:
            sys.stderr.write(f"\r\n[usbshell] send failed: {e}\r\n")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
    ap.add_argument("--out", default=os.path.join(root, "build-local", "logs", f"shell-{stamp}.log"))
    ap.add_argument("--wait-secs", type=float, default=0, help="give up if no device appears (0 = forever)")
    ap.add_argument("--run", action="append", help="send this command and wait for the output (repeatable)")
    ap.add_argument("--quiet-secs", type=float, default=2)
    a = ap.parse_args()

    sys.stderr.write("[usbshell] waiting for the marble USB console...\n")
    start = time.time()
    while True:
        dev = find()
        if dev is not None:
            break
        if a.wait_secs and time.time() - start > a.wait_secs:
            sys.exit("[usbshell] no device")
        time.sleep(0.2)
    try:
        dev.set_configuration(1)
    except usb.core.USBError:
        pass
    usb.util.claim_interface(dev, 0)
    os.makedirs(os.path.dirname(a.out), exist_ok=True)
    log = open(a.out, "ab")
    link = Link(dev, log)
    product = usb.util.get_string(dev, dev.iProduct)
    sys.stderr.write(f"[usbshell] connected: '{product}', input {'on' if link.can_send else 'OFF (no OUT endpoint)'}"
                     f", log -> {a.out}\n")
    threading.Thread(target=link.reader, daemon=True).start()

    if a.run:
        time.sleep(a.quiet_secs)  # let the backlog drain first
        for cmd in a.run:
            link.send(cmd.encode() + b"\r")
            time.sleep(0.3)
            while link.alive and time.time() - link.last_rx < a.quiet_secs:
                time.sleep(0.1)
        link.alive = False
        time.sleep(0.6)  # let the reader see it before the device is released
        sys.stdout.write("\n")
        return

    sys.stderr.write("[usbshell] Ctrl-] quits\n")
    fd = sys.stdin.fileno()
    saved = termios.tcgetattr(fd)
    try:
        tty.setraw(fd)
        while link.alive:
            r, _, _ = select.select([fd], [], [], 0.2)
            if not r:
                continue
            data = os.read(fd, 1024)
            if QUIT in data:
                break
            link.send(data)
    finally:
        termios.tcsetattr(fd, termios.TCSADRAIN, saved)
        link.alive = False
        sys.stderr.write("\n[usbshell] bye\n")
        try:
            usb.util.release_interface(dev, 0)
        except usb.core.USBError:
            pass


if __name__ == "__main__":
    main()
