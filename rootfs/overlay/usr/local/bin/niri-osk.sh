#!/bin/sh
# OPD2407: on-screen keyboard toggle (wvkbd mobile layout) for niri-tablet.
#   niri-osk.sh          toggle visibility (SIGUSR2 show / SIGUSR1 hide)
#   niri-osk.sh resize   restart at geometry matching current orientation
#   niri-osk.sh daemon   start hidden; auto-shows on text-field focus (session start)
#   niri-osk.sh show     force visible (starting the daemon if needed)
#   niri-osk.sh hide     hide but keep the process for instant show
# Display is DSI-1 (OPD2407 internal panel). Floating geometry tuned 2026-12-15.
# Touch layout: 4-row landscape / 5-row portrait mobile keys, taller rows and
# narrower body than the desktop layout. Orientation selects width ratio;
# -H is portrait height, -L is landscape height.
BIN="${NIRI_OSK_BIN:-wvkbd-mobintl}"
OUTPUT="${NIRI_OSK_OUTPUT:-DSI-1}"
H_LANDSCAPE="${NIRI_OSK_H_LANDSCAPE:-380}"
H_PORTRAIT="${NIRI_OSK_H_PORTRAIT:-560}"
R_LANDSCAPE="${NIRI_OSK_R_LANDSCAPE:-0.60}"
R_PORTRAIT="${NIRI_OSK_R_PORTRAIT:-0.86}"
LOG="${XDG_RUNTIME_DIR:-/tmp}/opd-wvkbd.log"

# Resolve the running niri instance IPC socket (newest first).
SOCKET=$(ls -t "${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"/niri.wayland-*.sock 2>/dev/null | head -1)
[ -n "$SOCKET" ] && export NIRI_SOCKET="$SOCKET"

orientation() {
    niri msg -j outputs 2>/dev/null | python3 -c \
        "import json,sys; o=json.load(sys.stdin).get(\"$OUTPUT\") or {}; print(o.get(\"logical\",{}).get(\"transform\",\"Normal\"))" 2>/dev/null
}

ratio_for_orientation() {
    case "$(orientation)" in
        90 | 270 | CounterClockwise | Clockwise) echo "$R_PORTRAIT" ;;
        *) echo "$R_LANDSCAPE" ;;
    esac
}

visible() {
    niri msg layers 2>/dev/null | grep -q 'Namespace: "wvkbd"'
}

start_kbd() {
    R=$(ratio_for_orientation)
    "$BIN" --auto --hidden \
        -H "$H_PORTRAIT" -L "$H_LANDSCAPE" \
        --dock right --ratio "$R" \
        --float-margin 16 --float-margin-y 16 \
        --drag-handle 36 --drag-min-margin 8 \
        --non-exclusive --wayland-layer overlay \
        --corner-radius 24 --alpha 238 \
        --fn "Sans 16" \
        --bg 1b1b26 --fg 2d2d44 --fg-sp 3b3b58 \
        --press 7aa2f7 --press-sp 5c7cfa \
        --text e0e0f0 --text-sp c8c8e8 \
        --swipe 9ece6a --swipe-sp 73daca \
        >>"$LOG" 2>&1 &
    sleep 0.3
}

show_kbd() {
    if pgrep -x "$BIN" >/dev/null; then
        pkill -USR2 -x "$BIN" 2>/dev/null || true
    else
        start_kbd
        pkill -USR2 -x "$BIN" 2>/dev/null || true
    fi
}

hide_kbd() {
    pkill -USR1 -x "$BIN" 2>/dev/null || true
}

case "${1:-toggle}" in
    toggle)
        if visible; then
            hide_kbd
        else
            show_kbd
        fi
        ;;
    show)
        show_kbd
        ;;
    hide)
        hide_kbd
        ;;
    daemon|start)
        pgrep -x "$BIN" >/dev/null || start_kbd
        ;;
    resize)
        if pgrep -x "$BIN" >/dev/null; then
            was_visible=0
            visible && was_visible=1
            pkill -x "$BIN" 2>/dev/null || true
            sleep 0.3
            start_kbd
            [ "$was_visible" = 1 ] && pkill -USR2 -x "$BIN" 2>/dev/null || true
        fi
        ;;
esac
