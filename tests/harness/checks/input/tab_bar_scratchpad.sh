#!/usr/bin/env bash
# A scratchpad bar takes clicks and wheel input over another bar or a window. Its modal backdrop hides the
# scratchpad without selecting an exposed tab underneath.
set -euo pipefail
source "$UMBRIEL_HARNESS_LIB"

readonly BTN_LEFT=272

cat >> "$UMBRIEL_CONFIG" <<'EOF'

[animation]
enabled = false

[animation.scratchpad]
dim = 0.0

[input.focus]
follows_mouse = "off"

[layout.scrolling]
default_extent_fraction = 1.0

[layout.tabs]
default_display = "tabbed"

[appearance.title_bar]
height = 28

[[scratchpad]]
name = "launchers"
layout.mode = "scrolling"
layout.scrolling.default_extent_fraction = 0.5
layout.tabs.default_display = "tabbed"

[[window_rule]]
match.title = "^cover$"
default_floating = true
default_pinned = true
default_floating_size_px = { width = 400, height = 200 }
default_position = { x = 600, y = 36, anchor = "top_left" }
title_bar = "forced"

[[window_rule]]
match.title = "^behind-"
default_scrolling_column = "behind"

[[window_rule]]
match.title = "^pad-"
default_scratchpad = "launchers"
default_scrolling_column = "launchers"
EOF
"$UMBRIEL" msg config-reload > /dev/null

for title in behind-a behind-b pad-a pad-b; do
  RESIZE_FILL_COLOR=0xFF5577AA "$UMBRIEL_UNMAP_CLIENT" "$title" 400 300 > "$UMBRIEL_RUNTIME_DIR/$title.log" 2>&1 &
  await_window "$title"
done

expect_tab() {
  "$UMBRIEL" settle
  if ! window_by_title "$1" | jq -e '.visible and .active and .tabbed and (.tab_hidden | not)' > /dev/null; then
    echo "expected $1 to be the focused tab: $("$UMBRIEL" windows --json)"
    exit 1
  fi
}

pointer() {
  "$UMBRIEL_POINTER_CLIENT" 1280 720 move "$@"
}

switch_tabs() {
  local x gap y
  "$UMBRIEL" msg scratchpad-toggle launchers > /dev/null
  "$UMBRIEL" msg column-focus-tab 1 > /dev/null
  expect_tab pad-a
  read -r x gap y < <(window_by_title pad-a | jq -r '
    "\(.x + (.w * 3 / 4 | floor)) \(.x + (.w / 2 | floor)) \(.y - 2 - 8 - 12)"
  ')
  pointer "$x" "$y" click "$BTN_LEFT"
  expect_tab pad-b
  pointer "$gap" "$y" notch -1
  expect_tab pad-a
}

switch_tabs
pointer 20 20 notch -1
expect_tab pad-a
pointer 20 20 click "$BTN_LEFT"
expect_tab behind-b
window_by_title pad-a | jq -e '.visible | not' > /dev/null

"$UMBRIEL" msg window-toggle-fullscreen > /dev/null
"$UMBRIEL" settle
window_by_title behind-b | jq -e '.active and .fullscreen' > /dev/null
switch_tabs
window_by_title behind-b | jq -e '.fullscreen and (.active | not)' > /dev/null
pointer 20 20 click "$BTN_LEFT"
"$UMBRIEL" settle
window_by_title behind-b | jq -e '.active and .fullscreen' > /dev/null
"$UMBRIEL" msg window-toggle-fullscreen > /dev/null
expect_tab behind-b

"$UMBRIEL" msg column-toggle-tabbed > /dev/null
"$UMBRIEL" config set scratchpad \
  '[{ name = "launchers", modal = false, layout.mode = "scrolling", layout.tabs.default_display = "tabbed" }]' > /dev/null
switch_tabs

pointer 20 20 click "$BTN_LEFT"
"$UMBRIEL" settle
"$UMBRIEL" msg column-toggle-tabbed > /dev/null
expect_tab behind-a
pointer 1100 20 click "$BTN_LEFT"
expect_tab behind-b
window_by_title pad-a | jq -e '.visible' > /dev/null

XDG_DECORATION=server "$UMBRIEL_FRACTIONAL_CLIENT" cover 400 200 > "$UMBRIEL_RUNTIME_DIR/cover.log" 2>&1 &
await_window cover
"$UMBRIEL" settle
window_by_title cover | jq -e '.pinned and .active and .x < 790 and .x + .w > 790 and .y == 36' > /dev/null
pointer 790 20 notch 1
"$UMBRIEL" settle
if ! window_by_title pad-a | jq -e '.visible and (.tab_hidden | not)' > /dev/null; then
  echo "wheel through a pinned title bar switched the tab underneath: $("$UMBRIEL" windows --json)"
  exit 1
fi
