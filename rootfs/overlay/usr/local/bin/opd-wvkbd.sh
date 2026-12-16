#!/bin/sh
# OPD2407: floating on-screen keyboard (wvkbd mobile layout) for tablet use.
# Auto-shows on text field focus, hides itself otherwise; floats inset from
# the bottom-right corner with a narrower body and taller touch rows.
exec /usr/local/bin/wvkbd-mobintl \
	--auto --hidden \
	-H 560 -L 380 \
	--dock right --ratio 0.60 \
	--float-margin 16 --float-margin-y 16 \
	--drag-handle 36 --drag-min-margin 8 \
	--non-exclusive --wayland-layer overlay \
	--corner-radius 24 \
	--alpha 238 \
	--fn "Sans 16" \
	--bg 1b1b26 --fg 2d2d44 --fg-sp 3b3b58 \
	--press 7aa2f7 --press-sp 5c7cfa \
	--text e0e0f0 --text-sp c8c8e8 \
	--swipe 9ece6a --swipe-sp 73daca
