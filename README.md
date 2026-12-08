# ProtoArc T1 Plus for macOS

A HIDDriverKit driver for the ProtoArc T1 Plus Bluetooth trackpad. The system extension handles touch input, clicks, and scrolling. A background app delivers smooth and system gestures to macOS. An optional pane in System Settings lets you adjust the trackpad.

## Compatibility

- The tested configuration is a ProtoArc T1 Plus connected over Bluetooth, running firmware V1.25, with VID/PID `04e8:7021` and HID touch report ID 2.
- The trackpad was tested on an Intel Mac running macOS 26.7.3. The app and preference pane target macOS 13 or later.
- The build script targets the architecture of the Mac running it. The preference pane builds for both Intel and Apple silicon.

## Build

You need Xcode with the DriverKit SDK. The build was tested with Xcode 26.5. Run `xcrun --sdk driverkit --show-sdk-path` to check that the SDK is available.

If the checkout is in a synced folder such as iCloud Drive Documents, set a local output directory before running either build script. File Provider can attach Finder metadata that prevents code signing in synced folders.

```sh
export PROTOARC_BUILD_DIR="$HOME/Library/Caches/ProtoArcDriverKit/build"
```

Build the app from the repository root.

```sh
PROTOARC_DRIVER_BUILD=29 ./build.sh 30
```

These are the tested build numbers, app 30 and driver 29. The output is `ProtoArc T1 Plus Driver.app` in `PROTOARC_BUILD_DIR`, which defaults to `.build`. The script signs the app and extension locally using ad hoc signing and verifies the signature. [Communication between a DriverKit extension and its client app](https://developer.apple.com/documentation/driverkit/communicating-between-a-driverkit-extension-and-a-client-app)

When updating, increase the app build number passed to `build.sh`. If the extension has changed, increase `PROTOARC_DRIVER_BUILD` as well. For an app-only update, pass the build number of the extension that is already installed.

Activate this local build on a test Mac with System Integrity Protection (SIP) disabled. You can build it with SIP enabled. [Debugging and testing system extensions](https://developer.apple.com/documentation/driverkit/debugging-and-testing-system-extensions)

## Install and update

1. Pair the T1 Plus in **System Settings → Bluetooth**.
2. Copy `ProtoArc T1 Plus Driver.app` from the build output directory to `/Applications`. To update, quit the old app and replace it with the new build.
3. Open the app and click **Activate** (`Активировать`). If macOS asks for approval, enable ProtoArc in **System Settings → General → Login Items & Extensions → Driver Extensions**. If the app says the operation will finish after a restart, restart your Mac. [Manage macOS extensions](https://support.apple.com/en-gb/guide/mac-help/-mtusr003/mac)
4. If the driver has not attached to the trackpad after activation, disconnect and reconnect the trackpad in Bluetooth settings or turn it off and on with its power switch. Touch the trackpad once to check the connection.
5. To use all gestures, enable ProtoArc T1 Plus Driver in **System Settings → Privacy & Security → Accessibility**. After an ad hoc-signed update, macOS may ask you to add the app to this list again. Restart ProtoArc after granting access if needed. [Accessibility access for apps](https://support.apple.com/en-bn/guide/mac-help/mh43185/mac)

The extension handles pointer movement, clicks, dragging, and basic scrolling. Browser navigation, smooth system swipes, pinching, rotation, Smart Zoom, and Notification Center use the background app with Accessibility access. Closing the window keeps the app running in the background. After you quit the app, basic driver functions and keyboard shortcut fallbacks for system swipes remain available.

To start ProtoArc in the background when you log in, enable **Launch ProtoArc at login** (`Запускать ProtoArc при входе`) in the app or **Open at Login** (`Запускать при входе`) in the ProtoArc pane. If macOS asks you to approve the login item, do so in **System Settings → General → Login Items & Extensions**. [Login items in macOS](https://developer.apple.com/documentation/servicemanagement/smappservice)

## Gestures

| Gesture | Action |
| --- | --- |
| Move one finger | Move the pointer |
| Tap with one, two, or three fingers | Left, right, or middle click, respectively, when Tap to Click is enabled |
| Press near the bottom edge | Left or right click, depending on the side |
| Press with two fingers close together above the button area | Right-click. Maximum finger spacing is adjustable in Gesture Thresholds |
| Press and move one finger, or hold down the left side and move a second finger | Drag items or select text. The mouse button stays down until you release it |
| Tap, then touch again and move | Drag when Tap to Click is enabled. Set the interval in Gesture Thresholds. Set it to 0 to turn off tap-to-drag |
| Move two fingers | Scroll vertically or horizontally with momentum. Touch the trackpad again to stop the momentum |
| Swipe right or left with two fingers in a browser | Go back or forward, respectively, in a supported browser when Swipe Between Pages is enabled |
| Pinch or spread with two fingers | Zoom out or in, respectively, in apps that support this gesture |
| Turn two fingers around each other | Rotate content in apps that support this gesture when Rotation is enabled |
| Double-tap with two fingers | Smart Zoom in apps that support this gesture when Smart Zoom is enabled |
| Swipe left with two fingers from the right edge | Open Notification Center when its gesture is enabled |
| Swipe right with two fingers while Notification Center is open | Close Notification Center |
| Move three fingers with Three-Finger Drag enabled | Drag items without pressing the trackpad |
| Swipe left or right with three or four fingers | Switch desktops |
| Swipe up or down with three or four fingers | Open Mission Control or show the current app’s windows, respectively |
| Pinch or spread your thumb and three fingers | Show Apps or show the desktop, respectively |

Three-finger drag, rotation, Smart Zoom, and Notification Center are off by default. You can enable or reset them in **Gestures** (`Жесты`). Enabling three-finger drag disables three-finger swipes for switching desktops and showing window overviews. Four-finger swipes have a separate setting.

When Smart Zoom is on, a two-finger tap waits for a possible second tap before registering a right click. [macOS trackpad gestures](https://support.apple.com/en-gb/102482) · [Notification Center](https://support.apple.com/ru-ru/guide/mac-help/mchl2fb1258f/27/mac/27)

**Swipe Between Pages** (`Смахивание между страницами`) enables browser history navigation. Safari and Chrome receive smooth horizontal swipes. In Firefox, Edge, and Brave, a short history swipe is recognized by how far your fingers move on the trackpad, regardless of the scroll acceleration curve.

Smooth gestures use undocumented macOS event formats. When a smooth system swipe is unavailable, the driver uses `Control` plus an arrow key. This fallback is also used on macOS 27 and later, where the app disables smooth Dock transitions. The four-finger pinch and spread gestures rely on the Dock event format supported by the tested macOS 26 configuration. [Mission Control shortcuts](https://support.apple.com/guide/mac-help/view-open-windows-spaces-mission-control-mh35798/mac)

## System Settings pane

The preference pane is optional. Build it with `./PreferencePane/build.sh`. The output is `ProtoArc T1 Plus.prefPane` in `PROTOARC_BUILD_DIR`, which defaults to `PreferencePane/.build` for this script. Copy the pane to `~/Library/PreferencePanes`, creating that directory if needed. Reopen System Settings after installation or an update. **ProtoArc T1 Plus** will appear in the sidebar. For access to all settings, build the pane, app, and driver from the same source revision. [Apple Preference Panes](https://developer.apple.com/documentation/preferencepanes)

- Use **Gestures** (`Жесты`) to enable or disable individual gestures.
- Use **Pointer & Scrolling** (`Указатель и прокрутка`) to set speed, direction, acceleration, and momentum. With the default acceleration settings, ProtoArc uses the macOS acceleration curve, and pointer speed follows the system trackpad setting. Changing sensitivity, acceleration, or maximum gain switches the pointer or scrolling to a custom curve. Scroll direction follows macOS by default. Changing it in the pane saves a separate value for ProtoArc. [macOS Trackpad settings](https://support.apple.com/ru-ru/guide/mac-help/mchlp1226/27/mac/27)
- Use **Gesture Thresholds** (`Пороги жестов`) to adjust touch timing and how far your fingers need to move. Changes take effect with the next gesture. **Reset Section** (`Сбросить раздел`) restores the current section’s defaults.

## Diagnostics

ProtoArc restores trackpad mode automatically when the Mac wakes. If the trackpad stops responding, open the **ProtoArc Diagnostics** (`Диагностика ProtoArc`) menu next to the connection status. **Reconnect Trackpad** (`Переподключить трекпад`) reapplies trackpad mode. **Restart ProtoArc** (`Перезапустить ProtoArc`) restarts the background app. **Debug Logging** (`Журнал отладки`) adds entries about touch contacts and gesture recognition. **Show Log** (`Показать журнал`) displays messages from the past 20 minutes.

```sh
systemextensionsctl list | grep -F 'io.local.protoarc.t1plus.driver'
ioreg -r -n ProtoArcDriver -l -w0 | grep -o '"ProtoArcInputState"="[^"]*"'
log show --last 20m --info --debug --style compact \
  --predicate 'subsystem == "io.local.protoarc.t1plus" OR eventMessage BEGINSWITH "ProtoArc T1 Plus:"'
```

The first command shows the extension’s registration status. `awaitingTouch` means the driver is waiting for the first touch, `ready` means it is ready to receive gestures, and `modeError` means it could not enable trackpad mode. If the property is missing, check Bluetooth and reconnect the T1 Plus.

## Test

With the T1 Plus connected, check pointer movement, left and right clicks, scrolling in a long window, and system swipes. To test browser history, follow a link in Safari, then swipe right to go back. If Notification Center is enabled, open it with a swipe from the right edge, close it with a right swipe, and check regular horizontal scrolling. Check that the trackpad works after the Mac wakes from sleep.

The automated tests cover touch processing, gesture recognition, and assembly of fragmented Bluetooth reports. Run them from the repository root.

```sh
set -e
protoarc_testdir=$(mktemp -d "${TMPDIR:-/tmp}/protoarc-tests.XXXXXX")
for test in GestureEngineTests TouchReportAssemblerTests; do
  xcrun clang++ -std=c++17 -Wall -Wextra -Werror -pedantic \
    -fsanitize=address,undefined -O1 -g "Tests/$test.cpp" -o "$protoarc_testdir/$test"
  "$protoarc_testdir/$test"
done
```

## Disable and uninstall

To return the trackpad to its normal mode, click **Deactivate** (`Деактивировать`) in the app and wait for the operation to finish. Restart your Mac if macOS asks you to. If the trackpad disconnected before mouse mode could be restored, turn it off and back on.

To uninstall, turn off the login item, deactivate the driver, and quit the app. Move `ProtoArc T1 Plus Driver.app` from Applications to the Trash. Remove the preference pane at `~/Library/PreferencePanes/ProtoArc T1 Plus.prefPane` separately. [Manage system extensions](https://developer.apple.com/documentation/systemextensions/)
