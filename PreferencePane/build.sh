#!/bin/bash
set -euo pipefail

root="$(cd "$(dirname "$0")" && pwd)"
output="${PROTOARC_BUILD_DIR:-$root/.build}"
name="ProtoArc T1 Plus.prefPane"
identity="${PROTOARC_PANE_SIGN_IDENTITY--}"
sdk="$(xcrun --sdk macosx --show-sdk-path)"

mkdir -p "$output"
stage="$(mktemp -d "$output/.package.XXXXXX")"
trap 'rm -rf "$stage"' EXIT

pane="$stage/$name"
mkdir -p "$pane/Contents/MacOS" "$pane/Contents/Resources" "$stage/ProtoArc.iconset"
cp "$root/Info.plist" "$pane/Contents/Info.plist"
cp "$root/Settings.plist" "$pane/Contents/Resources/Settings.plist"
plutil -lint "$pane/Contents/Info.plist" "$pane/Contents/Resources/Settings.plist" >/dev/null

for arch in x86_64 arm64; do
    xcrun --sdk macosx clang -target "$arch-apple-macos13.0" -isysroot "$sdk" \
        -fobjc-arc -Wall -Wextra -Werror -bundle "$root/ProtoArcPreferencePane.m" \
        -framework AppKit -framework CoreGraphics -framework PreferencePanes -framework IOKit \
        -o "$stage/ProtoArcPreferencePane.$arch"
done
xcrun lipo -create "$stage/ProtoArcPreferencePane.x86_64" "$stage/ProtoArcPreferencePane.arm64" \
    -output "$pane/Contents/MacOS/ProtoArcPreferencePane"

xcrun --sdk macosx swift "$root/PaneIcon.swift" "$stage/ProtoArc.png"
for size in 16 32 128 256 512; do
    sips -z "$size" "$size" "$stage/ProtoArc.png" \
        --out "$stage/ProtoArc.iconset/icon_${size}x${size}.png" >/dev/null
    sips -z "$((size * 2))" "$((size * 2))" "$stage/ProtoArc.png" \
        --out "$stage/ProtoArc.iconset/icon_${size}x${size}@2x.png" >/dev/null
done
iconutil -c icns "$stage/ProtoArc.iconset" -o "$pane/Contents/Resources/ProtoArc.icns"

if [[ -n "$identity" ]]; then
    if [[ "$identity" == "-" ]]; then
        codesign --force --sign - --timestamp=none "$pane"
    else
        codesign --force --options runtime --sign "$identity" --timestamp "$pane"
    fi
    codesign --verify --deep --strict "$pane"
fi

rm -rf "$output/$name"
mv "$pane" "$output/$name"
printf 'Built %s\n' "$output/$name"
