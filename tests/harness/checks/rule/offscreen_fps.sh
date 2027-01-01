#!/usr/bin/env bash
set -euo pipefail
source "$UMBRIEL_HARNESS_LIB"

cat >> "$UMBRIEL_CONFIG" <<'CONFIG'
[animation]
enabled = false
[[window_rule]]
match.title = "^moving$"
offscreen_fps = 5
CONFIG
"$UMBRIEL" msg config-reload > /dev/null
app="$UMBRIEL_RUNTIME_DIR/moving.log"
receiver="$UMBRIEL_RUNTIME_DIR/receiver.log"
ANIMATE=1 LOG_SUSPENDED=1 "$UMBRIEL_UNMAP_CLIENT" moving 240 160 > "$app" 2>&1 &
await_window moving
id=$(window_by_title moving | jq -r .id)
await_lines "$app" 'paint ' 3

switch_to() {
  "$UMBRIEL" msg workspace-switch --index "$1" > /dev/null
  "$UMBRIEL" settle
  window_by_title moving | jq -e ".visible == $2" > /dev/null
}

measure() {
  python3 - "$app" "$receiver" "$@" <<'PY'
import sys
import time
from pathlib import Path

app, receiver, phase, mode = sys.argv[1:]
low = mode == "low"
start = time.monotonic_ns() // 1000
time.sleep(1.0 if low else 0.5)
end = time.monotonic_ns() // 1000

def check(path, event):
    previous = None
    fresh = []
    samples = 0
    last = None
    stream_gap = 0
    for line in Path(path).read_text().splitlines():
        if not line.startswith(event + " "):
            continue
        _, stamp, value = line.split()
        stamp = int(stamp)
        if stamp > end:
            break
        if stamp >= start:
            samples += 1
        if value != previous:
            if stamp >= start:
                fresh.append(stamp)
            if last is not None:
                stream_gap = max(stream_gap, stamp - last)
            last = stamp
        previous = value
    rate = len(fresh) * 1e6 / (end - start)
    gaps = [b - a for a, b in zip([start, *fresh], [*fresh, end])]
    gap = max(gaps) / 1000
    print(f"{phase} {event}: {len(fresh)}/{samples} fresh, {rate:.1f} Hz, max gap {gap:.1f} ms")
    if event == "sample":
        print(f"receiver max gap including switches: {stream_gap / 1000:.1f} ms")
        assert stream_gap < 180000
    if low:
        assert 3.5 <= rate <= 6.5 and gap < 400
    else:
        assert 20 <= rate <= 80 and gap < 180

check(app, "paint")
if mode == "capture":
    check(receiver, "sample")
PY
}

measure visible normal
switch_to 2 false
measure hidden low
"$UMBRIEL" msg overview-open > /dev/null
"$UMBRIEL" settle
measure overview normal
"$UMBRIEL" msg overview-close > /dev/null
"$UMBRIEL" settle
measure after-preview low

switch_to 1 true
mkfifo "$UMBRIEL_RUNTIME_DIR/control"
exec {control}<> "$UMBRIEL_RUNTIME_DIR/control"
CAPTURE_CONTROL=1 CAPTURE_PROBES='32 32' CAPTURE_SAMPLE_60HZ=1 "$UMBRIEL_CAPTURE_CLIENT" --window "$id" \
  <&"$control" > "$receiver" 2>&1 &
await_lines "$receiver" 'sample ' 3
measure before-switch capture
switch_to 2 false
measure away capture
switch_to 1 true
measure back capture
switch_to 2 false
measure away-again capture
echo pause >&"$control"
await_lines "$receiver" capture-paused 1
measure after-capture low
switch_to 1 true
measure returned normal
if grep -qx suspended "$app"; then
  echo "the moving window was suspended with offscreen_fps enabled"
  exit 1
fi
