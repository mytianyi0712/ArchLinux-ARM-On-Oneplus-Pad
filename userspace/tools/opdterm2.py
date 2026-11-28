#!/usr/bin/env python3
"""Persistent console relay that follows whichever /dev/ttyACM* the gadget got.

Device node index changes whenever the USB link re-enumerates, so this attaches
to the first existing ttyACM*, keeps it open, logs everything, and relays
commands dropped into /tmp/opd-ctrl.
"""
import glob
import os
import select
import termios
import time

LOG = "/home/mytianyi/Projects/efi/work/serial-r23f.log"
CTRL = "/tmp/opd-ctrl"
last_log = ""


def find_dev():
    for pat in ("/dev/ttyACM0", "/dev/ttyACM1", "/dev/ttyACM2", "/dev/ttyACM3"):
        if os.path.exists(pat):
            return pat
    return None


def open_dev(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    a = termios.tcgetattr(fd)
    a[3] &= ~(termios.ECHO | termios.ECHONL | termios.ICANON | termios.ISIG | termios.IEXTEN)
    a[0] &= ~(termios.ICRNL | termios.IXON | termios.IXOFF)
    a[1] &= ~termios.OPOST
    termios.tcsetattr(fd, termios.TCSANOW, a)
    termios.tcflush(fd, termios.TCIFLUSH)
    return fd


def main():
    global last_log
    log = open(LOG, "ab", buffering=0)
    fd = None
    path = None
    while True:
        if fd is None:
            path = find_dev()
            if not path:
                time.sleep(1)
                continue
            try:
                fd = open_dev(path)
                log.write(f"\n=== host attach {path} {time.strftime('%H:%M:%S')}\n".encode())
            except OSError:
                fd = None
                time.sleep(1)
                continue
        try:
            if not os.path.exists(path):
                raise OSError("node gone")
            r, _, _ = select.select([fd], [], [], 0.2)
            if r:
                data = os.read(fd, 65536)
                if data:
                    log.write(data)
        except OSError:
            try:
                os.close(fd)
            except OSError:
                pass
            fd = None
            log.write(f"\n=== host detach {time.strftime('%H:%M:%S')}\n".encode())
            time.sleep(1)
            continue
        if os.path.exists(CTRL):
            try:
                with open(CTRL) as f:
                    cmd = f.read()
                os.remove(CTRL)
            except OSError:
                cmd = ""
            if cmd:
                try:
                    os.write(fd, cmd.encode() + b"\r")
                except OSError:
                    pass


if __name__ == "__main__":
    main()
