#!/bin/sh
# USB gadget serial channel (/dev/ttyGS0).
#
# Two modes, chosen once per boot:
#
#   rescue  an interactive root shell, only when the boot asked for it:
#             * kernel cmdline carries opd-rescue=1, or
#             * /run/opd-rescue exists (the initramfs creates it when the
#               root filesystem needed the rescue path to come up)
#   normal  a write-only log feed.  Kernel messages are copied to
#           /dev/ttyGS0; nothing is ever read from it, so plugging the tablet
#           into an arbitrary host (or a "smart" charger) cannot produce a
#           shell.
#
# The previous version started `sh -i` as soon as the UDC was configured,
# which made every USB host a passwordless root console that the
# serial-getty@ttyGS0 mask in opd-rootfix.sh could not close.
#
# agetty/systemd cannot be relied on for either mode (the device unit races
# the gadget), so the UDC state is watched here.

RESCUE=0
for a in $(cat /proc/cmdline 2>/dev/null); do
  case "$a" in
    opd-rescue=1|opd.rescue=1) RESCUE=1 ;;
  esac
done
[ -e /run/opd-rescue ] && RESCUE=1

tty_configured() {
  U=$(ls /sys/class/udc 2>/dev/null | head -n1)
  [ -n "$U" ] || return 1
  ST=$(cat /sys/class/udc/$U/state 2>/dev/null)
  # Some gadget drivers report an empty state while attached.
  [ -n "$ST" ] || ST=configured
  [ "$ST" = configured ] || return 1
  [ -c /dev/ttyGS0 ] || return 1
  return 0
}

# One line per call, bounded: writing to ttyGS0 blocks forever while no host
# is attached, so never write without a deadline.
feed_line() {
  printf '%s\n' "$1" | timeout 2 cat > /dev/ttyGS0 2>/dev/null || true
}

log_feed() {
  # /dev/kmsg yields one record per read; head exits after the first, so this
  # never holds the fd open across a detach.
  if [ -r /dev/kmsg ]; then
    while :; do
      if tty_configured; then
        line=$(timeout 1 head -n 1 /dev/kmsg 2>/dev/null) || line=
        [ -n "$line" ] && feed_line "$line"
      else
        sleep 2
      fi
    done
  fi
  # No kmsg (older kernel/config): stay idle, still never open for reading.
  while :; do sleep 30; done
}

rescue_shell() {
  feed_line "opd: RESCUE SHELL on ttyGS0 (opd-rescue=1) - this is a root console"
  while :; do
    if tty_configured; then
      setsid /bin/sh -i < /dev/ttyGS0 > /dev/ttyGS0 2>&1 &
      child=$!
      # An interactive sh ignores SIGTERM, so systemd-shutdown would wait its
      # full 90 s for it.  Watch for a scheduled shutdown and SIGKILL the shell.
      while kill -0 "$child" 2>/dev/null; do
        if [ -e /run/systemd/shutdown/scheduled ]; then
          kill -9 "$child" 2>/dev/null
          exit 0
        fi
        sleep 1
      done
    fi
    sleep 3
  done
}

if [ "$RESCUE" = 1 ]; then
  rescue_shell
else
  log_feed
fi
