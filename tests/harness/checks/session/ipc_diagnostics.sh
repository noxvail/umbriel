#!/usr/bin/env bash
set -euo pipefail
source "$UMBRIEL_HARNESS_LIB"

diag() { "$UMBRIEL" diag "$@" --json; }

diag status | jq -e '. == {active:false}'
if diag start unknown || diag start || diag status extra || diag stop extra; then
  exit 1
fi

fifo="$UMBRIEL_RUNTIME_DIR/diag.fifo"
log="$UMBRIEL_RUNTIME_DIR/diag.log"
mkfifo "$fifo"
REPAINT_ON_STDIN=1 "$UMBRIEL_UNMAP_CLIENT" diag-game 400 300 < "$fifo" > "$log" 2>&1 &
exec 3> "$fifo"
await_window diag-game
"$UMBRIEL" settle
id=$(window_by_title diag-game | jq -er '.id')

diag start | jq -e --arg id "$id" '.active and .window.id == $id and .window.buffers.events == 0'
if diag start "$id"; then
  exit 1
fi
printf R >&3
await_events "$log" repainted 1
"$UMBRIEL" settle
printf G >&3
await_events "$log" repainted 2
"$UMBRIEL" settle
diag status | jq -e '
  .active and .window.buffers.events == 2 and .window.buffers.samples == 1
  and .window.buffers.interval_ms.p99 > 0 and .output.commits >= 2
  and .output.scanout_commits <= .output.commits
'
"$UMBRIEL" diag status | grep -F 'Window buffers'
report=$(diag stop)
jq -e '.active == false and .stop_reason == "requested"' <<< "$report"
printf B >&3
await_events "$log" repainted 3
[[ $(diag status) == "$report" ]]

diag start "$id" | jq -e '.active and .window.buffers.events == 0'
"$UMBRIEL" msg window-close "$id"
await_window_closed diag-game
diag status | jq -e '.active == false and .stop_reason == "unmapped"'
if diag start "$id"; then
  exit 1
fi

child_log="$UMBRIEL_RUNTIME_DIR/diag-child.log"
child_fifo="$UMBRIEL_RUNTIME_DIR/diag-child.fifo"
mkfifo "$child_fifo"
CHILD_ON_STDIN=1 "$UMBRIEL_SUBSURFACE_CLIENT" diag-child 400 300 < "$child_fifo" > "$child_log" 2>&1 &
exec 4> "$child_fifo"
await_window diag-child
"$UMBRIEL" settle
id=$(window_by_title diag-child | jq -er '.id')
buffers=$("$UMBRIEL" color -j | jq -ce --arg id "$id" '.surfaces[] | select(.id == $id) | .buffers')
root_id=$(jq -er '.[] | select(.role == "root") | .surface_id' <<< "$buffers")
child_id=$(jq -er '.[] | select(.role == "subsurface") | .surface_id' <<< "$buffers")
if diag start "" "$child_id" || diag start "$id" "$root_id" || diag start "$id" invalid; then
  exit 1
fi

diag start "$id" "$child_id" | jq -e --argjson child "$child_id" '
  .active and .window.subsurfaces[0].surface_id == $child
  and .window.subsurfaces[0].width > 0 and .window.subsurfaces[0].height > 0
'
printf s >&4
await_events "$child_log" child-shown 1
printf s >&4
await_events "$child_log" child-shown 2
diag status | jq -e '
  .window.buffers.events == 0 and .window.subsurfaces[0].buffers.events == 2
  and .window.subsurfaces[0].buffers.interval_ms.p99 > 0
'
"$UMBRIEL" diag status | grep -F "Subsurface $child_id"
printf d >&4
await_events "$child_log" child-detached 1
report=$(diag status)
jq -e '.active == false and .window.subsurfaces[0].buffers.events == 2' <<< "$report"
if diag start "$id" "$child_id"; then
  exit 1
fi
printf s >&4
await_events "$child_log" child-shown 3
[[ $(diag status) == "$report" ]]

output=$(diag start "$id" "$child_id" | jq -er 'select(.active) | .output.name')
"$UMBRIEL" output-destroy "$output" > /dev/null
report=$(diag status)
jq -e '.active == false and .stop_reason == "output_removed"' <<< "$report"
"$UMBRIEL" output-create "$output" > /dev/null
[[ $(diag status) == "$report" ]]
