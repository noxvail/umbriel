#!/usr/bin/env bash
set -euo pipefail
target=${1:?provide a path for the feedback client outside the checkout}
src=$(dirname "$(realpath "$0")")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for proto in xdg-shell presentation-time; do
    xml="$(pkg-config --variable=pkgdatadir wayland-protocols)/stable/$proto/$proto.xml"
    wayland-scanner client-header "$xml" "$tmp/$proto-client-protocol.h"
    wayland-scanner private-code "$xml" "$tmp/$proto.c"
done
cc -std=gnu23 -Wall -Wextra -Werror -I"$tmp" "$src/feedback.c" "$tmp"/{xdg-shell,presentation-time}.c \
    $(pkg-config --cflags --libs wayland-client) -o "$target"
