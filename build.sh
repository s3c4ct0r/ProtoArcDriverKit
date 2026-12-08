#!/bin/bash
set -euo pipefail

root="$(cd "$(dirname "$0")" && pwd)"
output="${PROTOARC_BUILD_DIR:-$root/.build}"
bundle_id=io.local.protoarc.t1plus
driver_id="$bundle_id.driver"
app_name="ProtoArc T1 Plus Driver.app"
version="${1:-1}"
driver_version="${PROTOARC_DRIVER_BUILD:-$version}"
architecture="$(uname -m)"
driverkit_minimum=21.0
driverkit_sdk="$(xcrun --sdk driverkit --show-sdk-path)"
driverkit_frameworks="$driverkit_sdk/System/DriverKit/System/Library/Frameworks"
macos_sdk="$(xcrun --sdk macosx --show-sdk-path)"

case "$version" in
    ''|0|*[!0-9]*) printf 'Use a positive integer build number.\n' >&2; exit 64 ;;
esac
case "$driver_version" in
    ''|0|*[!0-9]*) printf 'Use a positive integer DriverKit build number.\n' >&2; exit 64 ;;
esac

mkdir -p "$output"
stage="$(mktemp -d "$output/.package.XXXXXX")"
trap 'rm -rf "$stage"' EXIT

app="$stage/$app_name"
driver="$app/Contents/Library/SystemExtensions/$driver_id.dext"
generated="$stage/generated"

mkdir -p "$generated" "$app/Contents/MacOS" "$app/Contents/Resources" "$driver"
cp "$root/Driver/Info.plist" "$driver/Info.plist"
cp "$root/Installer/Info.plist" "$app/Contents/Info.plist"
cp "$root/PreferencePane/Settings.plist" "$app/Contents/Resources/Settings.plist"
/usr/libexec/PlistBuddy -c "Set :CFBundleVersion $driver_version" "$driver/Info.plist"
/usr/libexec/PlistBuddy -c "Set :CFBundleVersion $version" "$app/Contents/Info.plist"

sources=()
for service in ProtoArcDriver ProtoArcGestureKeys ProtoArcSpacesClient; do
    xcrun --sdk driverkit iig \
        --def "$root/Driver/$service.iig" \
        --header "$generated/$service.h" \
        --impl "$generated/$service.iig.cpp" \
        --deployment-target "$driverkit_minimum" -- \
        -isysroot "$driverkit_sdk" -x c++ -std=gnu++17 -D__IIG=1 \
        -F"$driverkit_frameworks"
    sources+=("$root/Driver/$service.cpp" "$generated/$service.iig.cpp")
done

xcrun --sdk driverkit clang++ \
    -target "$architecture-apple-driverkit$driverkit_minimum" \
    -isysroot "$driverkit_sdk" -F"$driverkit_frameworks" \
    -I"$generated" -I"$root/Driver" -std=gnu++17 -O2 -Wall -Wextra \
    -fno-exceptions -fno-rtti \
    "${sources[@]}" \
    -framework HIDDriverKit -framework DriverKit -o "$driver/ProtoArcDriver"

xcrun --sdk macosx swiftc -O -sdk "$macos_sdk" \
    -target "$architecture-apple-macos13.0" \
    "$root/Installer/App.swift" "$root/Installer/SettingsBridge.swift" "$root/Installer/TrackpadTuning.swift" \
    "$root/Installer/SmoothSwipes.swift" "$root/Installer/AuxiliaryGestureEmitter.swift" \
    "$root/Installer/DockSwipeEmitter.swift" "$root/Installer/PageScrollEmitter.swift" \
    "$root/Installer/MagnifyEmitter.swift" -o "$app/Contents/MacOS/ProtoArcInstaller"

codesign --force --sign - --timestamp=none \
    --entitlements "$root/Driver/Driver.entitlements" "$driver"
codesign --force --sign - --timestamp=none \
    --entitlements "$root/Installer/Installer.entitlements" "$app"
codesign --verify --deep --strict "$app"

rm -rf "$output/$app_name"
mv "$app" "$output/$app_name"
printf 'Built %s\n' "$output/$app_name"
