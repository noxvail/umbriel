#!/usr/bin/env bash
set -euo pipefail
source "$UMBRIEL_HARNESS_LIB"

printf '\n[animation]\nenabled = false\n' >> "$UMBRIEL_CONFIG"
"$UMBRIEL" msg config-reload
log="$UMBRIEL_RUNTIME_DIR/fullscreen-click.log"
"$UMBRIEL_SEAT_LOG_CLIENT" fullscreen-click > "$log" 2>&1 &
await_window fullscreen-click
"$UMBRIEL" msg window-toggle-fullscreen
pointer_hold 1280 720 move 640 360 -- click 272 pause 50 click 272 pause 50 click 272 pause 50 mark clicked hold
"$UMBRIEL" settle
window_by_title fullscreen-click | jq -e '.active and .fullscreen'
"$UMBRIEL" diag start -j | jq -e '.active'
pointer_step clicked
await_events "$log" 'pointer-button code=272 state=released' 3
"$UMBRIEL" diag stop -j | jq -e '.output.commits == 0'
pointer_release
