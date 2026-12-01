#!/usr/bin/env python3
"""Developer console relay that follows whichever /dev/ttyACM* the gadget got.

This is a *host-side* bring-up tool, not a device component: it must be run by
the same (unprivileged) user that owns the USB ACM node, never installed setuid
and never left running on a shared machine.

Security notes (audit §3.3):
  * The drop directory is a private per-user directory (0700).  Nobody else can
    drop bytes into it, so the raw write to the UART console -- which a serial
    getty interprets as shell input -- is only reachable by its owner.  The old
    code used a fixed world-writable /tmp/opd-ctrl that any local user (or any
    process that could make the USB host enumerate) could write to.
  * The control file is opened with O_NOFOLLOW|O_NONBLOCK and must be a regular
    file owned by us.  A FIFO or a symlink planted in the directory can neither
    block the relay forever nor redirect the unlink onto a victim file.
  * The log path is no longer a hard-coded developer checkout: it honours
    $OPDTERM_LOG or falls back to $XDG_STATE_HOME/opdterm2/serial.log.

Device-node index changes whenever the USB link re-enumerates, so this attaches
to the first existing ttyACM*, keeps it open, logs everything, and relays
commands dropped into the (private) control directory.
"""
import glob
import os
import select
import stat
import sys
import termios
import time

MAX_CTRL_BYTES = 4096


def _state_dir() -> str:
    base = os.environ.get("XDG_STATE_HOME") or os.path.join(
        os.path.expanduser("~"), ".local", "state"
    )
    return os.path.join(base, "opdterm2")


def _default_log() -> str:
    override = os.environ.get("OPDTERM_LOG")
    if override:
        return override
    return os.path.join(_state_dir(), "serial.log")


def _default_ctrl() -> str:
    # The control endpoint lives inside the same private directory as the log,
    # so both are protected by its 0700 mode.
    return os.environ.get("OPDTERM_CTRL") or os.path.join(_state_dir(), "ctrl")


LOG = _default_log()
CTRL = _default_ctrl()


def _secure_dir(path: str) -> str:
    """Create *path* as a private directory and return it.

    If the path already exists it must be a real directory (not a symlink) and
    is tightened to 0700 owned by the current user.  Refusing anything else
    keeps an attacker from pre-planting a world-writable control point.
    """
    os.makedirs(path, mode=0o700, exist_ok=True)
    st = os.lstat(path)
    if not stat.S_ISDIR(st.st_mode):
        raise SystemExit(f"refusing: {path} is not a real directory")
    if st.st_uid != os.getuid():
        raise SystemExit(f"refusing: {path} is not owned by the current user")
    os.chmod(path, 0o700)
    return path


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


def read_ctrl(path: str) -> str:
    """Read and consume the control file safely.

    O_NOFOLLOW rejects a symlink, O_NONBLOCK means a FIFO can never block the
    relay, and the regular-file + owner + size checks bound what may be
    executed.  Anything unexpected is unlinked (only ever this exact path,
    which is a regular file) and treated as empty.
    """
    try:
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    except FileNotFoundError:
        return ""
    except OSError:
        # A symlink (ELOOP), a FIFO/dir/socket opened non-blocking, or a
        # permission problem.  Never follow it; drop the suspicious entry so it
        # cannot wedge the control channel, then ignore.
        try:
            st = os.lstat(path)
            if stat.S_ISLNK(st.st_mode) or not stat.S_ISDIR(st.st_mode):
                os.unlink(path)
        except OSError:
            pass
        return ""
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode) or st.st_uid != os.getuid():
            try:
                if not stat.S_ISDIR(st.st_mode):
                    os.unlink(path)
            except OSError:
                pass
            return ""
        if st.st_size > MAX_CTRL_BYTES:
            return ""
        data = os.read(fd, MAX_CTRL_BYTES)
    except OSError:
        return ""
    finally:
        os.close(fd)
    try:
        os.unlink(path)
    except OSError:
        pass
    return data.decode("utf-8", "replace").strip()


def main():
    ctrl_dir = os.path.dirname(CTRL) or "."
    secured = _secure_dir(ctrl_dir)
    # Defensive: keep the control point inside the secured directory.
    if os.path.normpath(ctrl_dir) != os.path.normpath(secured):
        raise SystemExit("refusing: control file outside its private directory")
    log_dir = os.path.dirname(LOG)
    if log_dir:
        os.makedirs(log_dir, exist_ok=True)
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
        cmd = read_ctrl(CTRL)
        if cmd:
            try:
                os.write(fd, cmd.encode() + b"\r")
            except OSError:
                pass


if __name__ == "__main__":
    main()
