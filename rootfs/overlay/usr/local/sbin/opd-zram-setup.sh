#!/bin/sh
# Create a zram swap device so memory pressure does not go straight to UFS.
#
# CONFIG_ZRAM=m is enabled in the kernel config but nothing in userspace ever
# created a device or ran swapon, so the tablet had no swap at all (product gap
# §2 P2 / §11).  UFS write amplification and latency make it a poor swap
# backing store; a compressed RAM block device keeps the overflow in DRAM and
# only costs CPU when pages are actually swapped.
#
# Design constraints:
#   * 4 GiB target, capped at 75% of MemTotal.  zram holds compressed pages,
#     so the nominal size is larger than the RAM it costs; 75% keeps the
#     device usable on a smaller-RAM variant without letting swap itself
#     become the memory pressure.
#   * lz4 (fast, low CPU) when the kernel accepts it, otherwise the kernel
#     default compression.
#   * Priority 100: preferred over any future disk swap.
#   * Idempotent and never fatal: a missing module, missing mkswap/swapon or a
#     sysfs write failure is logged and the boot continues.  The unit also
#     prefixes ExecStart with '-', but this script still exits 0 by design.
#
# Rollback: `systemctl mask --now opd-zram.service` (the unit is not required
# by anything), or `swapoff /dev/zram0` for the current boot only.
set -u

DEV=/dev/zram0
SYS=/sys/block/zram0
# 4 GiB, the size the product-gap note asks for.
WANT_KB=$((4 * 1024 * 1024))

log() { logger -t opd-zram "$*" 2>/dev/null || echo "opd-zram: $*"; }

if [ ! -e "$SYS" ]; then
	if ! modprobe zram 2>/dev/null; then
		log "zram module unavailable; continuing without swap"
		exit 0
	fi
fi
if [ ! -e "$SYS" ]; then
	log "zram0 did not appear after modprobe; continuing without swap"
	exit 0
fi

# Already configured by something else (zram-generator, an earlier run, a
# manual setup).  Never resize or reformat a device that may hold live swap.
cur=$(cat "$SYS/disksize" 2>/dev/null || echo 0)
case "$cur" in ''|*[!0-9]*) cur=0 ;; esac
if [ "$cur" != 0 ]; then
	if grep -q "^$DEV " /proc/swaps 2>/dev/null; then
		log "zram0 already active ($cur bytes); nothing to do"
	else
		log "zram0 already has disksize=$cur but is not swap; leaving it alone"
	fi
	exit 0
fi

mem_kb=$(awk '/^MemTotal:/ {print $2}' /proc/meminfo 2>/dev/null)
case "$mem_kb" in ''|*[!0-9]*) mem_kb=0 ;; esac
size_kb=$WANT_KB
if [ "$mem_kb" -gt 0 ]; then
	cap_kb=$((mem_kb / 4 * 3))
	if [ "$cap_kb" -lt "$size_kb" ]; then
		size_kb=$cap_kb
	fi
fi
# Round down to a whole MiB; zram wants a multiple of the page size.
size_kb=$((size_kb / 1024 * 1024))
if [ "$size_kb" -lt 65536 ]; then
	log "only ${size_kb} KiB of RAM budget for zram; skipping"
	exit 0
fi
size_bytes=$((size_kb * 1024))

# lz4 is the upstream-recommended fast backend and is built into this kernel
# (CONFIG_ZRAM_BACKEND_LZ4=y).  A rejected write just means "keep default".
if ! printf 'lz4\n' > "$SYS/comp_algorithm" 2>/dev/null; then
	log "lz4 not accepted by zram0; using the kernel default compression"
fi

if ! printf '%s\n' "$size_bytes" > "$SYS/disksize" 2>/dev/null; then
	log "cannot set zram0 disksize; continuing without swap"
	exit 0
fi
if ! mkswap "$DEV" >/dev/null 2>&1; then
	log "mkswap $DEV failed; resetting the device"
	printf '1\n' > "$SYS/reset" 2>/dev/null || true
	exit 0
fi
if ! swapon -p 100 "$DEV" >/dev/null 2>&1; then
	log "swapon $DEV failed; continuing without swap"
	exit 0
fi

log "zram0 active: $((size_bytes / 1024 / 1024)) MiB, lz4, priority 100"
exit 0
