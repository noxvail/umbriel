#!/usr/bin/env bash
set -euo pipefail
source "$UMBRIEL_HARNESS_LIB"

log="$UMBRIEL_RUNTIME_DIR/paints"
ANIMATE=1 LOG_SUSPENDED=1 "$UMBRIEL_UNMAP_CLIENT" paced 240 160 > "$log" 2>&1 &
await_window paced
"$UMBRIEL" msg workspace-switch --index 2 > /dev/null
"$UMBRIEL" settle
await_lines "$log" suspended 1

apply_rule() {
  cat >> "$UMBRIEL_CONFIG" <<CONFIG
[[window_rule]]
match.title = "^paced$"
offscreen_fps = $1
background_render = $2
CONFIG
  "$UMBRIEL" msg config-reload > /dev/null
}

expect_paints() {
  local before count
  before=$(events "$log" 'paint ')
  sleep 0.6 # real time: count callbacks over several periods, including when none should arrive
  count=$(($(events "$log" 'paint ') - before))
  echo "$1 delivered $count callbacks in 600 ms"
  ((count >= $2 && count <= $3))
}

apply_rule 8 true
await_lines "$log" resumed 1
expect_paints background_render 15 50
apply_rule 8 false
expect_paints low 3 6

"$UMBRIEL" msg dpms-off HEADLESS-1 > /dev/null
expect_paints powered-off 0 0
"$UMBRIEL" msg dpms-on HEADLESS-1 > /dev/null
expect_paints powered-on 2 6

mkfifo "$UMBRIEL_RUNTIME_DIR/lock.fifo"
exec {fd}<> "$UMBRIEL_RUNTIME_DIR/lock.fifo"
"$UMBRIEL_LOCK_CLIENT" <&"$fd" > "$UMBRIEL_RUNTIME_DIR/lock.log" 2>&1 &
await_lines "$UMBRIEL_RUNTIME_DIR/lock.log" locked 1
expect_paints locked 0 0
echo unlock >&"$fd"
await_lines "$UMBRIEL_RUNTIME_DIR/lock.log" unlocked 1
expect_paints unlocked 2 6

apply_rule 0 false
await_lines "$log" suspended 2
expect_paints disabled 0 0
