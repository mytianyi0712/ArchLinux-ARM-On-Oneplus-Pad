# This directory is a deprecated reference copy, not a buildable module.
#
# The live NT36532 driver ships through 03-display.patch as
# drivers/gpu/drm/panel/{opd-touch-p1.c,opd-tddi.c} and is built with the panel
# driver.  This copy is the r215 standalone version, ~532 lines behind the
# merged one; build-modules.sh no longer lists this directory (audit §2.4).
#
# `make M=kernel/drivers/touch modules` must fail loudly instead of resurrecting
# a stale opd-touch-p1.ko that would fight the panel driver for the same SPI
# modalias.  The README explains the history.
$(error kernel/drivers/touch is deprecated; the touch driver is built by 03-display.patch. See kernel/drivers/touch/README.md)