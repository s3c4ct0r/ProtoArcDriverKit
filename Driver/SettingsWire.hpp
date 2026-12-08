#pragma once

#include "GestureSettings.hpp"

#include <array>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace protoarc {

struct DriverSettings {
    GestureSettings gestures{};
    bool reverseScroll = false;
};

// v1 uses 32-bit words. Its header is the version and the native-scroll
// reversal, followed by values in the Settings.plist wire order, in milli-units.
inline bool decodeDriverSettings(const void* bytes, size_t length, DriverSettings& result) noexcept
{
    constexpr size_t headerCount = 2;
    constexpr size_t fieldCount = 43;
    std::array<int32_t, headerCount + fieldCount> words{};
    if (!bytes || length != sizeof(words)) {
        return false;
    }
    memcpy(words.data(), bytes, length);
    if (words[0] != 1 || (words[1] != 0 && words[1] != 1)) {
        return false;
    }

    struct Range { int32_t minimum; int32_t maximum; };
    constexpr std::array<Range, fieldCount> ranges{{
        {0, 1000}, // tapToClick
        {0, 1000}, // threeFingerDrag
        {0, 1000}, // pinchToZoom
        {0, 1000}, // twoFingerRotate
        {0, 1000}, // smartZoom
        {0, 1000}, // notificationCenter
        {0, 1000}, // threeFingerSwipes
        {0, 1000}, // fourFingerSwipes
        {0, 1000}, // fourFingerPinch
        {400, 3000}, // pointerSpeed
        {0, 3000}, // pointerThreshold
        {1000, 15000}, // pointerMinGain
        {0, 400}, // pointerAccel
        {4000, 60000}, // pointerMaxGain
        {400, 3000}, // scrollSpeed
        {1000, 15000}, // scrollMinGain
        {0, 400}, // scrollAccel
        {4000, 60000}, // scrollMaxGain
        {1000, 20000}, // momentumFriction
        {250000, 7000000}, // momentumMaxSpeed
        {80, 600}, // tapMaxTime
        {200, 6000}, // tapMaxTravel
        {0, 700}, // tapDragWindow
        {100, 4000}, // tapDragStart
        {5000, 160000}, // rightClickMaxSpread
        {100, 6000}, // threeFingerDragStart
        {400, 12000}, // pinchStart
        {300, 3000}, // pinchGain
        {2000, 35000}, // rotateStartAngle
        {200, 8000}, // rotateStartTravel
        {100, 700}, // smartZoomInterval
        {1000, 30000}, // smartZoomRadius
        {3000, 40000}, // swipeDistance
        {400, 10000}, // continuousSwipeStart
        {0, 250}, // fourthFingerWait
        {400, 8000}, // fourFingerPinchStart
        {1000, 15000}, // fourFingerCommit
        {3000, 20000}, // notificationEdgeWidth
        {4000, 40000}, // notificationSwipeDistance
        {1000, 20000}, // notificationFingerTravel
        {0, 15000}, // restingEdge
        {1000, 12000}, // restingEdgeRelease
        {150, 1500}, // liftTimeout
    }};
    for (size_t field = 0; field < fieldCount; ++field) {
        const auto value = words[headerCount + field];
        if (value < ranges[field].minimum || value > ranges[field].maximum ||
            (field < 9 && value != 0 && value != 1000)) {
            return false;
        }
    }
    const auto at = [&words](size_t field) { return words[headerCount + field] / 1000.0; };
    auto& settings = result.gestures;
    result.reverseScroll = words[1] != 0;
    settings.tapToClick = at(0) != 0;
    settings.threeFingerDrag = at(1) != 0;
    settings.pinchToZoom = at(2) != 0;
    settings.twoFingerRotate = at(3) != 0;
    settings.smartZoom = at(4) != 0;
    settings.notificationCenter = at(5) != 0;
    settings.threeFingerSwipes = at(6) != 0;
    settings.fourFingerSwipes = at(7) != 0;
    settings.fourFingerPinch = at(8) != 0;
    settings.pointerSpeed = at(9);
    settings.pointerThreshold = at(10);
    settings.pointerMinGain = at(11);
    settings.pointerAccel = at(12);
    settings.pointerMaxGain = at(13);
    settings.scrollSpeed = at(14);
    settings.scrollMinGain = at(15);
    settings.scrollAccel = at(16);
    settings.scrollMaxGain = at(17);
    settings.momentumFriction = at(18);
    settings.momentumMaxSpeed = at(19);
    settings.tapMaxTime = at(20);
    settings.tapMaxTravel = at(21);
    settings.tapDragWindow = at(22);
    settings.tapDragStart = at(23);
    settings.rightClickMaxSpread = at(24);
    settings.threeFingerDragStart = at(25);
    settings.pinchStart = at(26);
    settings.pinchGain = at(27);
    settings.rotateStartAngle = at(28);
    settings.rotateStartTravel = at(29);
    settings.smartZoomInterval = at(30);
    settings.smartZoomRadius = at(31);
    settings.swipeDistance = at(32);
    settings.continuousSwipeStart = at(33);
    settings.fourthFingerWait = at(34);
    settings.fourFingerPinchStart = at(35);
    settings.fourFingerCommit = at(36);
    settings.notificationEdgeWidth = at(37);
    settings.notificationSwipeDistance = at(38);
    settings.notificationFingerTravel = at(39);
    settings.restingEdge = at(40);
    settings.restingEdgeRelease = at(41);
    settings.liftTimeout = at(42);
    settings.tapAndDrag = settings.tapToClick && settings.tapDragWindow > 0;
    settings.threeFingerMiddleClick = settings.tapToClick;
    return true;
}

} // namespace protoarc
