#!/bin/sh
# Keep an interactive root shell on the USB gadget serial port. agetty/systemd
# cannot be relied on here (the device unit races the gadget), so watch the UDC
# state ourselves and only start a shell while a host is attached.
while :; do
  U=$(ls /sys/class/udc 2>/dev/null | head -n1)
  ST=""
  [ -n "$U" ] && ST=$(cat /sys/class/udc/$U/state 2>/dev/null)
  [ -n "$U" ] && [ -z "$ST" ] && ST=configured
  if [ "$ST" = configured ] && [ -c /dev/ttyGS0 ]; then
    setsid /bin/sh -i < /dev/ttyGS0 > /dev/ttyGS0 2>&1
  fi
  sleep 3
done
