#pragma once

namespace protoarc {

struct GestureSettings {
    bool tapToClick = true;
    bool tapAndDrag = false;
    bool threeFingerMiddleClick = false;
    bool threeFingerDrag = false;
    bool pinchToZoom = true;
    bool twoFingerRotate = false;
    bool smartZoom = false;
    bool notificationCenter = false;
    bool threeFingerSwipes = true;
    bool fourFingerSwipes = true;
    bool fourFingerPinch = true;

    double pointerSpeed = 1;
    double pointerThreshold = 0;
    double pointerMinGain = 3.63;
    double pointerAccel = 0.10;
    double pointerMaxGain = 30;
    double scrollSpeed = 1;
    double scrollMinGain = 3.5;
    double scrollAccel = 0.05;
    double scrollMaxGain = 22;
    double momentumFriction = 8;
    double momentumMaxSpeed = 1000;

    double tapMaxTime = 0.22;
    double tapMaxTravel = 1.9;
    double tapDragWindow = 0.3;
    double tapDragStart = 0.6;
    double rightClickMaxSpread = 160;
    double pinchStart = 2.4;
    double pinchGain = 1;
    double rotateStartAngle = 6;
    double rotateStartTravel = 1;
    double smartZoomInterval = 0.3;
    double smartZoomRadius = 8;
    double swipeDistance = 13;
    double continuousSwipeStart = 1.6;
    double fourthFingerWait = 0;
    double threeFingerDragStart = 0.6;
    double fourFingerPinchStart = 1.3;
    double fourFingerCommit = 3;
    double notificationEdgeWidth = 8;
    double notificationSwipeDistance = 12;
    double notificationFingerTravel = 5;
    double restingEdge = 0;
    double restingEdgeRelease = 4;
    double liftTimeout = 0.5;

    bool usesNativePointerAcceleration() const noexcept
    {
        const GestureSettings defaults{};
        return pointerMinGain == defaults.pointerMinGain &&
            pointerAccel == defaults.pointerAccel && pointerMaxGain == defaults.pointerMaxGain;
    }

    bool usesNativeScrollAcceleration() const noexcept
    {
        const GestureSettings defaults{};
        return scrollMinGain == defaults.scrollMinGain &&
            scrollAccel == defaults.scrollAccel && scrollMaxGain == defaults.scrollMaxGain;
    }
};

} // namespace protoarc
