#pragma once

#include "GestureSettings.hpp"

#include <array>
#include <math.h>
#include <stddef.h>
#include <stdint.h>

namespace protoarc {

enum class Command : uint8_t {
    none,
    swipeLeft,
    swipeRight,
    swipeUp,
    swipeDown,
};

enum class SwipeGesturePhase : uint8_t {
    none,
    began,
    changed,
    ended,
    cancelled,
};

enum class ScrollPhase : uint8_t {
    none,
    began,
    changed,
    ended,
    cancelled,
    momentumBegan,
    momentumChanged,
    momentumEnded,
};

enum class SwipeAxis : uint8_t {
    horizontal,
    vertical,
};

enum class PinchPhase : uint8_t {
    none,
    began,
    changed,
    ended,
    cancelled,
};

inline constexpr int32_t neutralPinchRatio = 1 << 20;

struct PinchGesture {
    PinchPhase phase = PinchPhase::none;
    int32_t ratio = neutralPinchRatio;
};

struct ContinuousSwipe {
    SwipeGesturePhase phase = SwipeGesturePhase::none;
    int32_t displacement = 0;
    Command releaseCommand = Command::none;
    SwipeAxis axis = SwipeAxis::horizontal;
    bool replacedByFourFinger = false;
};

enum class FourFingerEnd : uint8_t {
    none,
    lift,
    lowConfidence,
    contactsChanged,
    button,
    malformedReport,
    stopped,
};

struct FourFingerGesture {
    SwipeGesturePhase phase = SwipeGesturePhase::none;
    int32_t displacement = 0;
    bool commit = false;
    FourFingerEnd reason = FourFingerEnd::none;
};

enum class AuxiliaryKind : uint8_t {
    none,
    rotateBegan,
    rotateChanged,
    rotateEnded,
    rotateCancelled,
    smartZoom,
    notificationCenter,
};

struct AuxiliaryGesture {
    AuxiliaryKind kind = AuxiliaryKind::none;
    int32_t value = 0; // Cumulative signed millidegrees for rotation. Positive is counterclockwise.
};

struct PairDebugState {
    uint64_t started = 0;
    uint8_t mode = 0;
    uint8_t notificationOrigin = 0;
    int16_t nearEdgeMM = 0;
    int16_t farEdgeMM = 0;
    int16_t leftMM = 0;
    bool notificationMovingLeft = false;
};

struct Output {
    int32_t deltaX = 0; // Signed 16.16 HID counts with native acceleration, points otherwise.
    int32_t deltaY = 0; // Signed 16.16 HID counts with native acceleration, points otherwise.
    int32_t scrollX = 0; // Signed scroll units, 256 per line.
    int32_t scrollY = 0; // Signed scroll units, 256 per line.
    int32_t scrollTravelX = 0; // Sum of both fingers' displacement in sensor counts.
    int32_t scrollTravelY = 0;
    ScrollPhase scrollPhase = ScrollPhase::none;
    bool pointerUsesNativeAcceleration = true;
    bool scrollUsesNativeAcceleration = true;
    uint32_t buttons = 0;
    uint32_t tapButton = 0;
    uint8_t rawContactCount = 0;
    uint8_t confidentContactCount = 0;
    uint8_t activeContactCount = 0;
    bool rawButtonDown = false;
    bool rejectedContact = false;
    Command command = Command::none;
    ContinuousSwipe swipe{};
    PinchGesture pinch{};
    FourFingerGesture fourFinger{};
    AuxiliaryGesture auxiliary{};
};

class GestureEngine {
public:
    static constexpr uint8_t inputReportID = 2;
    static constexpr uint32_t leftButton = 1;
    static constexpr uint32_t rightButton = 2;
    static constexpr uint32_t middleButton = 4;
    static constexpr int32_t scrollUnitsPerLine = 256;
    static constexpr int32_t rawUnitsPerScrollLine = 32;

    static constexpr int64_t normalizedHIDCounts(int64_t deviceCounts) noexcept
    {
        // The T1 Plus reports 20 counts/mm. The reference HID profile uses 400 counts/inch.
        return deviceCounts * 400 / 508;
    }

    void setSettings(const GestureSettings& settings) noexcept { pendingSettings_ = settings; }
    void setAuxiliaryAvailable(bool available) noexcept { auxiliaryAvailable_ = available; }
    void setNotificationCenterVisible(bool visible) noexcept
    {
        if (notificationCenterVisible_ != visible && rawTouchActive_) {
            panelVisibilityChanged_ = true;
            if (twoFinger_.notificationOrigin != NotificationOrigin::none) {
                twoFinger_.notificationOrigin = NotificationOrigin::none;
                twoFinger_.notificationMovingInDirection = false;
                if (twoFinger_.mode == TwoFingerMode::pending) {
                    twoFinger_.pairGapDeadline = 0;
                }
            }
        }
        notificationCenterVisible_ = visible;
    }
    const GestureSettings& activeSettings() const noexcept { return activeSettings_; }
    bool auxiliaryPending() const noexcept { return smartTap_.pending || twoFinger_.pairGapDeadline != 0; }

    PairDebugState pairDebugState() const noexcept
    {
        if (!twoFinger_.anchored) {
            return {};
        }
        const auto& original = twoFinger_.origin.contacts;
        const int32_t first = maxX - original[0].x;
        const int32_t second = maxX - original[1].x;
        const auto roundedMM = [](int32_t units) {
            constexpr auto unitsPerMM = static_cast<int32_t>(deviceUnitsPerMM);
            return static_cast<int16_t>((units + (units < 0 ? -unitsPerMM : unitsPerMM) / 2) / unitsPerMM);
        };
        const auto* currentFirst = findContact(previous_, original[0].id);
        const auto* currentSecond = findContact(previous_, original[1].id);
        const int32_t left = currentFirst && currentSecond
            ? (original[0].x + original[1].x - currentFirst->x - currentSecond->x) / 2 : 0;
        return {twoFinger_.started, static_cast<uint8_t>(twoFinger_.mode),
                static_cast<uint8_t>(twoFinger_.notificationOrigin),
                roundedMM(first < second ? first : second), roundedMM(first < second ? second : first),
                roundedMM(left), twoFinger_.notificationMovingInDirection &&
                    twoFinger_.notificationOrigin != NotificationOrigin::dismissal};
    }

    // The caller supplies only input reports with inputReportID. An optional
    // leading report ID byte is validated separately from the contact payload.
    bool update(const uint8_t* bytes, size_t length, uint64_t timestampNs, Output& output) noexcept
    {
        output = {};
        Frame frame;
        const bool valid = decode(bytes, length, frame);
        output.rawContactCount = frame.reportedCount;
        output.rawButtonDown = frame.buttonDown;
        output.rejectedContact = frame.rejectedContact;
        if (!valid) {
            endDirectScroll(output, ScrollPhase::cancelled);
            endPinch(output, PinchPhase::cancelled);
            endRotation(output, AuxiliaryKind::rotateCancelled);
            twoFinger_ = {};
            softwareDrag_ = {};
            canTap_ = false;
            tapDragArmed_ = false;
            output.buttons = buttons_;
            endContinuousSwipe(output, FourFingerEnd::malformedReport);
            return false;
        }

        output.confidentContactCount = static_cast<uint8_t>(frame.count);
        if (previous_.count == 0 && buttons_ == 0 && !rawTouchActive_ &&
            (frame.count != 0 || frame.buttonDown)) {
            activeSettings_ = pendingSettings_;
            panelVisibleAtTouchStart_ = notificationCenterVisible_;
            panelVisibilityChanged_ = false;
            notificationActionSent_ = false;
        }
        rawTouchActive_ = frame.tipIds != 0 || frame.buttonDown;
        const uint16_t tipIds = frame.tipIds;
        filterRestingContacts(frame);
        previousTipIds_ = tipIds;
        output.activeContactCount = static_cast<uint8_t>(frame.count);
        disableUnavailableAuxiliary(output);
        flushDeferredSmartTap(timestampNs, output);
        output.pointerUsesNativeAcceleration = activeSettings_.usesNativePointerAcceleration();
        output.scrollUsesNativeAcceleration = activeSettings_.usesNativeScrollAcceleration();
        if (waitForPairRecovery(frame, timestampNs, output)) {
            // Keep the last complete pair as the motion reference during the gap.
            return true;
        }
        if (frame.count == 3 && previous_.count != 3) {
            threeContactSince_ = timestampNs;
        }
        updatePairLifecycle(frame, output);
        trackContinuousSwipe(frame, timestampNs, output);
        if (!frame.buttonDown) {
            if (buttons_ != 0 && frame.count == 1) {
                peakContactCount_ = 1;
            }
            buttons_ = 0;
            drag_ = {};
        } else if (buttons_ == 0) {
            buttons_ = physicalButton(frame);
            startDrag(frame);
        }
        output.buttons = buttons_;

        if (frame.count != 0 || frame.buttonDown || frame.rejectedContact) {
            momentum_ = {};
        }
        if (frame.count == 0) {
            if (canTap_ && !frame.rejectedContact && buttons_ == 0
                && withinTime(touchStart_, timestampNs, activeSettings_.tapMaxTime)) {
                finishTap(timestampNs, output);
            }
            if (previous_.count != 0 && !frame.buttonDown && !frame.rejectedContact) {
                beginMomentum(timestampNs);
            }
            endTouch();
        } else {
            if (previous_.count == 0) {
                touchStart_ = timestampNs;
                canTap_ = true;
                softwareDrag_ = {};
                if (frame.count == 1 && activeSettings_.tapToClick && activeSettings_.tapAndDrag &&
                    tapDragArmed_ && withinTime(lastLeftTap_, timestampNs, activeSettings_.tapDragWindow)) {
                    softwareDrag_.origin = frame;
                }
                tapDragArmed_ = false;
            }
            if (frame.count > peakContactCount_) {
                peakContactCount_ = frame.count;
            }
            const size_t maxTapContacts = activeSettings_.threeFingerMiddleClick ? 3 : 2;
            if (buttons_ != 0 || frame.rejectedContact || peakContactCount_ > maxTapContacts) {
                canTap_ = false;
            }
            if (canTap_) {
                trackTap(frame);
            }
            trackMotion(frame, timestampNs, output);
        }
        previous_ = frame;
        previousTime_ = timestampNs;
        return true;
    }

    bool momentumActive() const noexcept { return momentum_.active; }

    bool tick(uint64_t timestampNs, Output& output) noexcept
    {
        output = {};
        expirePairGap(timestampNs, output);
        flushDeferredSmartTap(timestampNs, output);
        const bool auxiliaryOutput = output.tapButton != 0 || output.auxiliary.kind != AuxiliaryKind::none;
        if (!momentum_.active || timestampNs <= momentum_.lastTick) {
            return auxiliaryOutput;
        }
        const uint64_t interval = timestampNs - momentum_.lastTick;
        if (interval > maxMomentumTickNs || timestampNs - momentum_.started > maxMomentumNs) {
            momentum_ = {};
            return auxiliaryOutput;
        }
        const double seconds = static_cast<double>(interval) / nanosecondsPerSecond;
        const double attenuation = 1.0 / (1.0 + activeSettings_.momentumFriction * seconds);
        output.scrollUsesNativeAcceleration = activeSettings_.usesNativeScrollAcceleration();
        output.scrollX = momentumStep(momentum_.x, seconds, attenuation);
        output.scrollY = momentumStep(momentum_.y, seconds, attenuation);
        momentum_.lastTick = timestampNs;
        if (magnitude(momentum_.x.velocity) < minMomentumSpeed
            && magnitude(momentum_.y.velocity) < minMomentumSpeed) {
            momentum_ = {};
        }
        return output.scrollX != 0 || output.scrollY != 0 || auxiliaryOutput;
    }

    void reset() noexcept
    {
        const auto settings = pendingSettings_;
        const bool auxiliaryAvailable = auxiliaryAvailable_;
        const bool notificationCenterVisible = notificationCenterVisible_;
        *this = {};
        pendingSettings_ = settings;
        activeSettings_ = settings;
        auxiliaryAvailable_ = auxiliaryAvailable;
        notificationCenterVisible_ = notificationCenterVisible;
    }

    ScrollPhase clearDirectScroll() noexcept
    {
        Output output{};
        endDirectScroll(output, ScrollPhase::cancelled);
        return output.scrollPhase;
    }

    PinchGesture cancelPinch() noexcept
    {
        Output output{};
        endPinch(output, PinchPhase::cancelled);
        return output.pinch;
    }

    FourFingerGesture cancelFourFingerGesture() noexcept
    {
        Output output{};
        endFourFingerGesture(output, FourFingerEnd::stopped);
        return output.fourFinger;
    }

    AuxiliaryGesture cancelAuxiliaryGesture() noexcept
    {
        Output output{};
        endRotation(output, AuxiliaryKind::rotateCancelled);
        if (output.auxiliary.kind != AuxiliaryKind::none) {
            twoFinger_.mode = TwoFingerMode::consumed;
        }
        smartTap_ = {};
        return output.auxiliary;
    }

    void expire(Output& output) noexcept
    {
        output = {};
        output.pointerUsesNativeAcceleration = activeSettings_.usesNativePointerAcceleration();
        output.scrollUsesNativeAcceleration = activeSettings_.usesNativeScrollAcceleration();
        endDirectScroll(output, ScrollPhase::cancelled);
        endPinch(output, PinchPhase::cancelled);
        endRotation(output, AuxiliaryKind::rotateCancelled);
        endContinuousSwipe(output, FourFingerEnd::stopped);
        const auto active = activeSettings_;
        reset();
        activeSettings_ = active;
    }

private:
    static constexpr size_t contactSlots = 4;
    static constexpr size_t maxFrameContacts = 5;
    static constexpr uint8_t noContact = 0xff;
    static constexpr size_t contactBytes = 4;
    static constexpr size_t payloadBytes = 19;
    static constexpr size_t assembledPayloadBytes = 23;
    static constexpr int32_t maxX = 3200;
    static constexpr int32_t maxY = 2000;
    static constexpr int32_t maxFrameTravel = 640;
    static constexpr int32_t twoFingerScrollStart = 16;
    static constexpr uint64_t pairGapToleranceNs = 24'000'000;
    static constexpr int32_t minPinchSeparation = 16;
    static constexpr int32_t pairShapeEvidence = 12;
    static constexpr uint8_t minAgreeingPairs = 3;
    static constexpr int32_t strongPairShapeEvidence = 32;
    static constexpr uint64_t swipeDurationNs = 550'000'000;
    static constexpr uint64_t lastScrollForMomentumNs = 75'000'000;
    static constexpr uint64_t maxMomentumTickNs = 85'000'000;
    static constexpr uint64_t maxMomentumNs = 950'000'000;
    static constexpr double nanosecondsPerSecond = 1'000'000'000.0;
    static constexpr double minMomentumSpeed = 4.0;
    static constexpr double deviceUnitsPerMM = 20;
    static constexpr double referenceMomentumPointsPerLine = 6.25;
    static constexpr double pointsPerScrollLine = 10;
    static constexpr double degreesPerRadian = 57.29577951308232;

    struct Contact {
        uint8_t id = 0;
        int32_t x = 0;
        int32_t y = 0;
    };

    struct Frame {
        std::array<Contact, maxFrameContacts> contacts{};
        size_t count = 0;
        uint8_t reportedCount = 0;
        bool buttonDown = false;
        bool rejectedContact = false;
        uint16_t tipIds = 0;
        bool invalidContactData = false;
    };

    struct Motion {
        int32_t x = 0;
        int32_t y = 0;
    };

    struct ShapeMotion {
        int32_t displacement = 0;
        bool coherent = false;
    };

    struct Drag {
        uint8_t anchor = noContact;
        uint8_t mover = noContact;
    };

    struct SoftwareDrag {
        Frame origin{};
        bool active = false;
    };

    struct SmartTap {
        Motion position{};
        uint64_t time = 0;
        double interval = 0;
        bool pending = false;
        bool sendSecondary = false;
    };

    enum class TwoFingerMode {
        pending,
        scrolling,
        pinching,
        rotating,
        consumed,
    };

    enum class NotificationOrigin {
        none,
        edge,
        inset,
        rim,
        dismissal,
    };

    enum class NotificationMatch {
        none,
        pending,
        reserved,
    };

    enum class RotationMatch {
        none,
        possiblePivot,
        rotating,
    };

    struct TwoFingerGesture {
        bool anchored = false;
        TwoFingerMode mode = TwoFingerMode::pending;
        Frame origin{};
        int32_t pinchAnchor = 0;
        uint64_t started = 0;
        uint64_t lastScrollMotion = 0;
        uint64_t pivotWaitStarted = 0;
        uint64_t pairGapDeadline = 0;
        uint64_t notificationOnsetStarted = 0;
        Motion scrollTravel{};
        double velocityX = 0;
        double velocityY = 0;
        double scrollRemainderX = 0;
        double scrollRemainderY = 0;
        double rotation = 0;
        double previousAngle = 0;
        bool auxiliaryAvailable = false;
        NotificationOrigin notificationOrigin = NotificationOrigin::none;
        bool notificationAtRim = false;
        bool notificationMovingInDirection = false;
    };

    struct MomentumAxis {
        double velocity = 0;
        double remainder = 0;
    };

    struct Momentum {
        bool active = false;
        uint64_t started = 0;
        uint64_t lastTick = 0;
        MomentumAxis x{};
        MomentumAxis y{};
    };

    static bool decode(const uint8_t* bytes, size_t length, Frame& frame) noexcept
    {
        if (bytes == nullptr) {
            return false;
        }
        if (length == payloadBytes + 1 && bytes[0] == inputReportID) {
            ++bytes;
            --length;
        }
        const size_t slots = length == payloadBytes ? contactSlots :
            length == assembledPayloadBytes ? maxFrameContacts : 0;
        if (slots == 0) {
            return false;
        }

        // A parallel report has four slots. An assembled frame can have five.
        const uint8_t status = bytes[length - 1];
        frame.reportedCount = status & 0x7f;
        frame.buttonDown = (status & 0x80) != 0;
        if (frame.reportedCount > slots) {
            return false;
        }
        uint16_t ids = 0;
        for (size_t slot = 0; slot < frame.reportedCount; ++slot) {
            const auto* data = bytes + slot * contactBytes;
            const uint8_t flags = data[0];
            if ((flags & 0x02) == 0) {
                continue;
            }
            const auto id = static_cast<uint8_t>(flags >> 4);
            const auto idBit = static_cast<uint16_t>(1u << id);
            const int32_t x = data[1] | ((data[2] & 0x0f) << 8);
            const int32_t y = (data[2] >> 4) | (data[3] << 4);
            frame.invalidContactData = frame.invalidContactData ||
                x > maxX || y > maxY || (frame.tipIds & idBit) != 0;
            frame.tipIds |= idBit;
            if ((flags & 0x01) == 0 || x > maxX || y > maxY || (ids & idBit) != 0) {
                frame.rejectedContact = true;
                continue;
            }
            ids |= idBit;
            frame.contacts[frame.count++] = {id, x, y};
        }
        return true;
    }

    static int32_t magnitude(int32_t value) noexcept { return value < 0 ? -value : value; }
    static double magnitude(double value) noexcept { return value < 0 ? -value : value; }

    static int32_t rawDistance(double millimeters) noexcept
    {
        return static_cast<int32_t>(millimeters * deviceUnitsPerMM + 0.5);
    }

    static bool withinTime(uint64_t start, uint64_t end, double seconds) noexcept
    {
        return end >= start && static_cast<double>(end - start) <= seconds * nanosecondsPerSecond;
    }

    static int32_t largestAxis(Motion motion) noexcept
    {
        const int32_t x = magnitude(motion.x);
        const int32_t y = magnitude(motion.y);
        return x > y ? x : y;
    }

    static const Contact* bottomContact(const Frame& frame) noexcept
    {
        const Contact* bottom = nullptr;
        for (size_t slot = 0; slot < frame.count; ++slot) {
            const auto& contact = frame.contacts[slot];
            if (bottom == nullptr || contact.y > bottom->y) {
                bottom = &contact;
            }
        }
        return bottom;
    }

    bool rightSpreadAllowed(const Contact& first, const Contact& second) const noexcept
    {
        // The default preserves secondary clicks across the entire pad.
        return activeSettings_.rightClickMaxSpread == GestureSettings{}.rightClickMaxSpread ||
            separation(first, second) <= rawDistance(activeSettings_.rightClickMaxSpread);
    }

    uint32_t physicalButton(const Frame& frame) const noexcept
    {
        // PTP's default clickpad zone is the right half of the bottom quarter.
        const auto* bottom = bottomContact(frame);
        if (frame.count <= 2 && bottom != nullptr && bottom->y >= 3 * maxY / 4) {
            return bottom->x >= maxX / 2 ? rightButton : leftButton;
        }
        return frame.count == 2 && rightSpreadAllowed(frame.contacts[0], frame.contacts[1])
            ? rightButton : leftButton;
    }

    void trackTap(const Frame& frame) noexcept
    {
        for (size_t slot = 0; slot < frame.count; ++slot) {
            const Contact contact = frame.contacts[slot];
            size_t origin = 0;
            while (origin < tapOriginCount_ && tapOrigins_[origin].id != contact.id) {
                ++origin;
            }
            if (origin == tapOriginCount_) {
                if (tapOriginCount_ == tapOrigins_.size()) {
                    canTap_ = false;
                    return;
                }
                tapOrigins_[tapOriginCount_++] = contact;
            }
            const Contact start = tapOrigins_[origin];
            if (magnitude(contact.x - start.x) + magnitude(contact.y - start.y) >
                rawDistance(activeSettings_.tapMaxTravel)) {
                canTap_ = false;
                return;
            }
        }
    }

    void finishTap(uint64_t timestampNs, Output& output) noexcept
    {
        if (peakContactCount_ == 3 && activeSettings_.threeFingerMiddleClick) {
            output.tapButton = middleButton;
        } else if (peakContactCount_ == 1 && activeSettings_.tapToClick) {
            output.tapButton = leftButton;
            tapDragArmed_ = true;
            lastLeftTap_ = timestampNs;
        } else if (peakContactCount_ == 2 && tapOriginCount_ == 2 &&
            rightSpreadAllowed(tapOrigins_[0], tapOrigins_[1])) {
            if (activeSettings_.smartZoom && auxiliaryAvailable_) {
                const Motion position{(tapOrigins_[0].x + tapOrigins_[1].x) / 2,
                                      (tapOrigins_[0].y + tapOrigins_[1].y) / 2};
                const Contact current{0, position.x, position.y};
                const Contact prior{0, smartTap_.position.x, smartTap_.position.y};
                if (smartTap_.pending && withinTime(smartTap_.time, timestampNs, smartTap_.interval) &&
                    separation(current, prior) <= rawDistance(activeSettings_.smartZoomRadius)) {
                    smartTap_ = {};
                    output.auxiliary = {AuxiliaryKind::smartZoom, 0};
                    return;
                }
                if (smartTap_.pending && smartTap_.sendSecondary) {
                    output.tapButton = rightButton;
                }
                smartTap_ = {position, timestampNs, activeSettings_.smartZoomInterval,
                             true, activeSettings_.tapToClick};
            } else if (activeSettings_.tapToClick) {
                output.tapButton = rightButton;
            }
        }
    }

    void flushDeferredSmartTap(uint64_t timestampNs, Output& output) noexcept
    {
        if (!smartTap_.pending || (auxiliaryAvailable_ &&
            withinTime(smartTap_.time, timestampNs, smartTap_.interval))) {
            return;
        }
        if (smartTap_.sendSecondary && buttons_ == 0 && !softwareDrag_.active) {
            output.tapButton = rightButton;
        }
        smartTap_ = {};
    }

    void disableUnavailableAuxiliary(Output& output) noexcept
    {
        if (auxiliaryAvailable_) {
            return;
        }
        twoFinger_.auxiliaryAvailable = false;
        twoFinger_.notificationOrigin = NotificationOrigin::none;
        twoFinger_.notificationMovingInDirection = false;
        twoFinger_.pairGapDeadline = 0;
        if (rotationActive_) {
            endRotation(output, AuxiliaryKind::rotateCancelled);
            twoFinger_.mode = TwoFingerMode::consumed;
        }
    }

    void filterRestingContacts(Frame& frame) noexcept
    {
        if (activeSettings_.restingEdge <= 0 || frame.buttonDown) {
            restingIds_ = 0;
            return;
        }
        restingIds_ &= frame.tipIds;
        const int32_t edge = maxY - rawDistance(activeSettings_.restingEdge);
        const int32_t release = rawDistance(activeSettings_.restingEdgeRelease);
        size_t active = 0;
        uint16_t activeIds = 0;
        for (size_t slot = 0; slot < frame.count; ++slot) {
            const auto contact = frame.contacts[slot];
            const auto bit = static_cast<uint16_t>(1u << contact.id);
            if ((restingIds_ & bit) != 0) {
                if (restingOrigins_[contact.id] - contact.y < release) {
                    continue;
                }
                restingIds_ &= static_cast<uint16_t>(~bit);
            } else if ((previousTipIds_ & bit) == 0 && contact.y >= edge) {
                restingOrigins_[contact.id] = contact.y;
                restingIds_ |= bit;
                continue;
            }
            frame.contacts[active++] = contact;
            activeIds |= bit;
        }
        frame.count = active;
        frame.tipIds &= static_cast<uint16_t>(~restingIds_);
        if (!frame.invalidContactData) {
            frame.rejectedContact = (frame.tipIds & ~activeIds) != 0;
        }
    }

    static const Contact* findContact(const Frame& frame, uint8_t id) noexcept
    {
        for (size_t slot = 0; slot < frame.count; ++slot) {
            if (frame.contacts[slot].id == id) {
                return &frame.contacts[slot];
            }
        }
        return nullptr;
    }

    static bool motionBetween(const Frame& start, const Frame& frame, Motion& delta) noexcept
    {
        if (frame.count != start.count) {
            return false;
        }
        for (size_t slot = 0; slot < frame.count; ++slot) {
            const Contact current = frame.contacts[slot];
            const Contact* prior = findContact(start, current.id);
            if (prior == nullptr) {
                return false;
            }
            delta.x += current.x - prior->x;
            delta.y += current.y - prior->y;
        }
        return true;
    }

    void startDrag(const Frame& frame) noexcept
    {
        drag_ = {};
        if (const auto* bottom = bottomContact(frame)) {
            drag_.anchor = bottom->id;
        }
        if (frame.count == 1 && previous_.count == 1
            && previous_.contacts[0].id == drag_.anchor) {
            // Preserve a pointer movement already in progress when that finger clicks.
            drag_.mover = drag_.anchor;
        }
    }

    void trackDrag(const Frame& frame, uint64_t timestampNs, Output& output) noexcept
    {
        const Contact* mover = findContact(frame, drag_.mover);
        if (mover == nullptr || (frame.count > 1 && mover->id == drag_.anchor)) {
            mover = &frame.contacts[0];
            if (frame.count > 1 && mover->id == drag_.anchor) {
                mover = &frame.contacts[1];
            }
        }

        const Contact* prior = mover->id == drag_.mover
            ? findContact(previous_, mover->id) : nullptr;
        drag_.mover = mover->id;
        if (prior == nullptr) {
            return;
        }
        const Motion delta{mover->x - prior->x, mover->y - prior->y};
        if (largestAxis(delta) > maxFrameTravel) {
            return;
        }
        emitPointer(delta, timestampNs, output);
    }

    bool trackSoftwareDrag(const Frame& frame, uint64_t timestampNs, Output& output) noexcept
    {
        const bool three = frame.count == 3 && peakContactCount_ == 3 && activeSettings_.threeFingerDrag;
        const bool single = frame.count == 1 && softwareDrag_.origin.count == 1;
        if (frame.rejectedContact || !(three || single)) {
            softwareDrag_ = {};
            return false;
        }
        Motion delta{};
        Motion total{};
        if (!motionBetween(softwareDrag_.origin, frame, total) ||
            (previous_.count != 0 && (!motionBetween(previous_, frame, delta) ||
                largestAxis(delta) > maxFrameTravel))) {
            softwareDrag_ = {three ? frame : Frame{}, false};
            return three;
        }
        const auto count = static_cast<int32_t>(frame.count);
        const int32_t threshold = rawDistance(three ? activeSettings_.threeFingerDragStart :
                                               activeSettings_.tapDragStart);
        if (!softwareDrag_.active) {
            if (largestAxis(total) < threshold * count) {
                // A second one-finger touch can still be a double click.
                return true;
            }
            if (largestAxis(total) == 0) {
                return true;
            }
            softwareDrag_.active = true;
            canTap_ = false;
        }
        output.buttons |= leftButton;
        emitPointer({delta.x / count, delta.y / count}, timestampNs, output);
        return true;
    }

    void trackMotion(const Frame& frame, uint64_t timestampNs, Output& output) noexcept
    {
        if (buttons_ != 0 || frame.count > 2 || frame.rejectedContact) {
            twoFinger_ = {};
        }
        if (buttons_ != 0) {
            swipeOrigin_ = {};
            softwareDrag_ = {};
            trackDrag(frame, timestampNs, output);
            return;
        }
        if (trackSoftwareDrag(frame, timestampNs, output)) {
            swipeOrigin_ = {};
            return;
        }
        if (frame.count >= 3 && !frame.rejectedContact) {
            if (fourFingerDirection_ == 0 && swipesEnabled(frame.count)) {
                trackSwipe(frame, timestampNs, output);
            }
            return;
        }
        // A press, palm, or changing finger count ends the swipe candidate.
        swipeOrigin_ = {};
        const bool pair = frame.count == 2 && peakContactCount_ == 2 && !frame.rejectedContact;
        const bool point = frame.count == 1 && peakContactCount_ == 1;
        Motion delta{};
        if (!(point || pair) || !motionBetween(previous_, frame, delta)) {
            pointerTravel_ = {};
            pointerStarted_ = false;
            if (frame.count == previous_.count && (point || pair)) {
                canTap_ = false;
            }
            if (pair) {
                anchorPair(frame, timestampNs);
            }
            return;
        }
        if (largestAxis(delta) > maxFrameTravel) {
            if (pair) {
                anchorPair(frame, timestampNs);
            }
            return;
        }
        if (point) {
            if (!pointerStarted_) {
                pointerTravel_.x += delta.x;
                pointerTravel_.y += delta.y;
                pointerStarted_ = largestAxis(pointerTravel_) >= rawDistance(activeSettings_.pointerThreshold);
            }
            if (pointerStarted_) {
                emitPointer(delta, timestampNs, output);
            }
            return;
        }
        trackPair(frame, delta, timestampNs, output);
    }

    static double gainFor(Motion motion, double interval, double minimum, double acceleration,
                          double maximum) noexcept
    {
        const double speed = hypot(static_cast<double>(motion.x), static_cast<double>(motion.y)) / interval;
        const double gain = minimum + speed * acceleration;
        return gain < maximum ? gain : maximum;
    }

    static double sampleSeconds(uint64_t start, uint64_t end) noexcept
    {
        constexpr double nominal = 1.0 / 120.0;
        if (end <= start) {
            return nominal;
        }
        const double interval = static_cast<double>(end - start) / nanosecondsPerSecond;
        return interval < nominal / 4 ? nominal / 4 : interval;
    }

    static int32_t boundedInteger(double value) noexcept
    {
        if (value >= INT32_MAX) {
            return INT32_MAX;
        }
        if (value <= INT32_MIN) {
            return INT32_MIN;
        }
        return static_cast<int32_t>(value);
    }

    void emitPointer(Motion delta, uint64_t timestampNs, Output& output) const noexcept
    {
        // The touch descriptor reports 20 units/mm (508 per inch) on both axes.
        // Normalize to the event service's default 400 counts per inch before
        // macOS applies its pointer acceleration curve.
        constexpr int64_t fixedPerCount = 1 << 16;
        const auto& settings = activeSettings_;
        if (output.pointerUsesNativeAcceleration) {
            output.deltaX = boundedInteger(normalizedHIDCounts(delta.x * fixedPerCount) * settings.pointerSpeed);
            output.deltaY = boundedInteger(normalizedHIDCounts(delta.y * fixedPerCount) * settings.pointerSpeed);
            return;
        }
        const double gain = gainFor(delta, sampleSeconds(previousTime_, timestampNs) * deviceUnitsPerMM,
                                    settings.pointerMinGain, settings.pointerAccel, settings.pointerMaxGain);
        const double scale = gain * settings.pointerSpeed * fixedPerCount / deviceUnitsPerMM;
        output.deltaX = boundedInteger(delta.x * scale);
        output.deltaY = boundedInteger(delta.y * scale);
    }

    static Motion pairPosition(const Frame& frame) noexcept
    {
        return {frame.contacts[0].x + frame.contacts[1].x,
                frame.contacts[0].y + frame.contacts[1].y};
    }

    static int32_t separation(const Contact& first, const Contact& second) noexcept
    {
        const int32_t x = first.x - second.x;
        const int32_t y = first.y - second.y;
        const int32_t squared = x * x + y * y;
        // All coordinates are bounded, so integer square roots fit in 12 bits.
        int32_t root = 0;
        for (int32_t bit = 2048; bit != 0; bit /= 2) {
            const int32_t trial = root + bit;
            if (trial * trial <= squared) {
                root = trial;
            }
        }
        return root;
    }

    static int32_t separation(const Frame& frame) noexcept
    {
        return separation(frame.contacts[0], frame.contacts[1]);
    }

    static ShapeMotion shapeMotion(const Frame& start, const Frame& frame) noexcept
    {
        std::array<const Contact*, contactSlots> original{};
        for (size_t slot = 0; slot < frame.count; ++slot) {
            original[slot] = findContact(start, frame.contacts[slot].id);
            if (!original[slot]) {
                return {};
            }
        }

        int32_t total = 0;
        int32_t absoluteTotal = 0;
        uint8_t spreadingPairs = 0;
        uint8_t pinchingPairs = 0;
        uint8_t strongSpreadingPairs = 0;
        uint8_t strongPinchingPairs = 0;
        for (size_t first = 0; first < frame.count; ++first) {
            for (size_t second = first + 1; second < frame.count; ++second) {
                const int32_t change = separation(frame.contacts[first], frame.contacts[second]) -
                    separation(*original[first], *original[second]);
                total += change;
                absoluteTotal += magnitude(change);
                spreadingPairs += static_cast<uint8_t>(change >= pairShapeEvidence);
                pinchingPairs += static_cast<uint8_t>(change <= -pairShapeEvidence);
                strongSpreadingPairs += static_cast<uint8_t>(change >= strongPairShapeEvidence);
                strongPinchingPairs += static_cast<uint8_t>(change <= -strongPairShapeEvidence);
            }
        }
        const auto agreeing = total >= 0 ? spreadingPairs : pinchingPairs;
        const auto opposing = total >= 0 ? pinchingPairs : spreadingPairs;
        const auto strong = total >= 0 ? strongSpreadingPairs : strongPinchingPairs;
        const bool sameDirection = 3 * magnitude(total) >= 2 * absoluteTotal;
        // A thumb can move tangentially to one finger and still change its
        // distance from the other two. Require strong, unopposed evidence.
        const bool asymmetric = strong >= 2 && opposing == 0;
        constexpr int32_t pairs = 6;
        return {total / pairs, sameDirection && (agreeing >= minAgreeingPairs || asymmetric)};
    }

    void anchorPair(const Frame& frame, uint64_t timestampNs) noexcept
    {
        twoFinger_ = {};
        twoFinger_.anchored = true;
        twoFinger_.started = timestampNs;
        twoFinger_.origin = frame;
        twoFinger_.pinchAnchor = separation(frame);
        twoFinger_.auxiliaryAvailable = auxiliaryAvailable_;
        if (notificationActionSent_) {
            twoFinger_.mode = TwoFingerMode::consumed;
            return;
        }
        if (twoFinger_.auxiliaryAvailable && activeSettings_.notificationCenter &&
            !panelVisibilityChanged_) {
            if (panelVisibleAtTouchStart_) {
                twoFinger_.notificationOrigin = NotificationOrigin::dismissal;
                return;
            }
            const int32_t width = rawDistance(activeSettings_.notificationEdgeWidth);
            const int32_t edge = maxX - width;
            const int32_t first = frame.contacts[0].x;
            const int32_t second = frame.contacts[1].x;
            const int32_t outer = first > second ? first : second;
            const int32_t inner = first > second ? second : first;
            const int32_t maxInset = rawDistance(4);
            const int32_t inset = width / 2 < maxInset ? width / 2 : maxInset;
            const int32_t maxRimInset = rawDistance(12);
            const int32_t rimInset = width / 2 < maxRimInset ? width / 2 : maxRimInset;
            twoFinger_.notificationAtRim = outer >= edge && outer >= maxX - rawDistance(2);
            if (inner >= edge) {
                twoFinger_.notificationOrigin = NotificationOrigin::edge;
            } else if (outer >= edge && inner >= edge - inset) {
                twoFinger_.notificationOrigin = NotificationOrigin::inset;
            } else if (twoFinger_.notificationAtRim && inner >= edge - rimInset) {
                twoFinger_.notificationOrigin = NotificationOrigin::rim;
            }
        }
    }

    double pairAngle(const Frame& frame) const noexcept
    {
        const auto& original = twoFinger_.origin.contacts;
        const auto* first = findContact(frame, original[0].id);
        const auto* second = findContact(frame, original[1].id);
        if (!first || !second) {
            return twoFinger_.previousAngle;
        }
        const int32_t x = original[1].x - original[0].x;
        const int32_t y = original[1].y - original[0].y;
        const int32_t currentX = second->x - first->x;
        const int32_t currentY = second->y - first->y;
        return atan2(static_cast<double>(y * currentX - x * currentY),
                     static_cast<double>(x * currentX + y * currentY)) * degreesPerRadian;
    }

    bool hasFixedRotationPivot(const Frame& frame) const noexcept
    {
        const auto& original = twoFinger_.origin.contacts;
        const auto* first = findContact(frame, original[0].id);
        const auto* second = findContact(frame, original[1].id);
        if (!first || !second) {
            return false;
        }
        const int32_t firstTravel = largestAxis({first->x - original[0].x, first->y - original[0].y});
        const int32_t secondTravel = largestAxis({second->x - original[1].x, second->y - original[1].y});
        const int32_t anchored = firstTravel < secondTravel ? firstTravel : secondTravel;
        const int32_t moving = firstTravel + secondTravel - anchored;
        return anchored <= rawDistance(0.4) && 4 * anchored <= moving;
    }

    RotationMatch trackPairRotation(const Frame& frame, int32_t translation, int32_t separationChange,
                                    uint64_t timestampNs, Output& output) noexcept
    {
        if (!twoFinger_.auxiliaryAvailable || !activeSettings_.twoFingerRotate ||
            twoFinger_.pinchAnchor < minPinchSeparation) {
            return RotationMatch::none;
        }
        const double angle = pairAngle(frame);
        const double angleMagnitude = magnitude(angle);
        const double arc = angleMagnitude * twoFinger_.pinchAnchor / (2 * degreesPerRadian);
        const int32_t startTravel = rawDistance(activeSettings_.rotateStartTravel);
        const bool enoughRotation = angleMagnitude >= activeSettings_.rotateStartAngle && arc >= startTravel;
        const bool centeredRotation = arc > 1.15 * translation && arc > 0.75 * magnitude(separationChange);
        constexpr uint64_t pivotWaitNs = 32'000'000;
        const auto pivotStart = twoFinger_.pivotWaitStarted;
        const bool withinPivotWait = pivotStart == 0 ||
            (timestampNs >= pivotStart && timestampNs - pivotStart < pivotWaitNs);
        const bool pivotCandidate = withinPivotWait && twoFinger_.pinchAnchor >= rawDistance(5) &&
            arc >= rawDistance(0.2) && arc > 0.85 * translation && 0.45 * arc >= magnitude(separationChange) &&
            hasFixedRotationPivot(frame);
        bool pivotConfirmed = false;
        if (pivotCandidate && enoughRotation && !centeredRotation) {
            const double lastAngle = pairAngle(previous_);
            const bool consistent = angle * lastAngle > 0 && magnitude(lastAngle) >= 0.35 &&
                angleMagnitude + 0.15 >= magnitude(lastAngle);
            const bool clearOnset = angleMagnitude >= 1.5 * activeSettings_.rotateStartAngle &&
                arc >= 1.25 * startTravel;
            pivotConfirmed = consistent || clearOnset;
        }
        if (enoughRotation && (centeredRotation || pivotConfirmed)) {
            twoFinger_.mode = TwoFingerMode::rotating;
            canTap_ = false;
            emitRotation(angle, output);
            return RotationMatch::rotating;
        }
        return pivotCandidate ? RotationMatch::possiblePivot : RotationMatch::none;
    }

    void emitRotation(double angle, Output& output) noexcept
    {
        double delta = angle - twoFinger_.previousAngle;
        if (delta > 180) {
            delta -= 360;
        } else if (delta < -180) {
            delta += 360;
        }
        twoFinger_.rotation += delta;
        twoFinger_.previousAngle = angle;
        const int32_t value = boundedInteger(twoFinger_.rotation * 1000);
        if (!rotationActive_ || value != rotationMillidegrees_) {
            output.auxiliary = {rotationActive_ ? AuxiliaryKind::rotateChanged : AuxiliaryKind::rotateBegan,
                                value};
        }
        rotationActive_ = true;
        rotationMillidegrees_ = value;
    }

    bool settlingNotificationOnset(Motion first, Motion second, Motion total, uint64_t timestampNs) noexcept
    {
        const int32_t onsetTravel = rawDistance(0.6);
        if (twoFinger_.notificationOnsetStarted == 0 &&
            (largestAxis(first) >= onsetTravel || largestAxis(second) >= onsetTravel)) {
            twoFinger_.notificationOnsetStarted = timestampNs;
        }
        constexpr uint64_t onsetWindowNs = 40'000'000;
        constexpr uint64_t rimWindowNs = 240'000'000;
        const auto started = twoFinger_.notificationOnsetStarted;
        const auto limit = twoFinger_.notificationAtRim ? rimWindowNs : onsetWindowNs;
        if (started == 0 || timestampNs < started || timestampNs - started >= limit) {
            return false;
        }

        const int32_t left = -total.x;
        const int32_t vertical = magnitude(total.y);
        const int32_t outwardSlop = rawDistance(0.4);
        if (left < outwardSlop || first.x > outwardSlop || second.x > outwardSlop) {
            return false;
        }
        if (magnitude(first.y) >= onsetTravel && magnitude(second.y) >= onsetTravel) {
            const bool inset = twoFinger_.notificationOrigin != NotificationOrigin::edge;
            if ((first.y < 0) != (second.y < 0) || vertical > left || (inset && 2 * vertical > left)) {
                return false;
            }
        }
        if (timestampNs - started < onsetWindowNs) {
            return left >= vertical ||
                (vertical <= rawDistance(2.4) && vertical <= left + rawDistance(1.2));
        }

        // A fingertip placed on the physical rim can stay at the X limit
        // while the inset finger has already started a leftward swipe.
        const auto& original = twoFinger_.origin.contacts;
        const bool firstIsOuter = original[0].x >= original[1].x;
        const Motion outer = firstIsOuter ? first : second;
        const Motion inner = firstIsOuter ? second : first;
        const int32_t innerLeft = -inner.x;
        return innerLeft >= outwardSlop && innerLeft <= rawDistance(10) &&
            -outer.x < onsetTravel && magnitude(outer.y) <= rawDistance(0.8) &&
            magnitude(inner.y) <= innerLeft / 2 + onsetTravel;
    }

    NotificationMatch trackNotification(const Frame& frame, Motion travel, uint64_t timestampNs,
                                         Output& output) noexcept
    {
        twoFinger_.notificationMovingInDirection = false;
        if (twoFinger_.notificationOrigin == NotificationOrigin::none) {
            return NotificationMatch::none;
        }
        const bool closing = twoFinger_.notificationOrigin == NotificationOrigin::dismissal;
        const int32_t direction = closing ? -1 : 1;
        const auto& original = twoFinger_.origin.contacts;
        const auto* first = findContact(frame, original[0].id);
        const auto* second = findContact(frame, original[1].id);
        if (!first || !second) {
            return NotificationMatch::none;
        }
        const Motion firstTravel{direction * (first->x - original[0].x), first->y - original[0].y};
        const Motion secondTravel{direction * (second->x - original[1].x), second->y - original[1].y};
        travel.x *= direction;
        const bool settling = settlingNotificationOnset(firstTravel, secondTravel, travel, timestampNs);
        const bool inset = twoFinger_.notificationOrigin != NotificationOrigin::edge;
        const bool requiresCoherence = closing || twoFinger_.notificationOrigin == NotificationOrigin::rim;
        const int32_t left = -travel.x;
        const int32_t vertical = magnitude(travel.y);
        const bool rejectedDirection = travel.x >= 2 * twoFingerScrollStart ||
            (vertical >= 2 * twoFingerScrollStart && vertical > left) ||
            (inset && left >= 2 * twoFingerScrollStart && 2 * vertical > left);
        const int32_t firstLeft = -firstTravel.x;
        const int32_t secondLeft = -secondTravel.x;
        const bool rejectedInset = inset && left >= 4 * twoFingerScrollStart &&
            (firstLeft <= 0 || secondLeft <= 0);
        if (rejectedDirection || rejectedInset) {
            if (settling) {
                return NotificationMatch::reserved;
            }
            twoFinger_.notificationOrigin = NotificationOrigin::none;
            return NotificationMatch::none;
        }
        if (left <= 0 || left < vertical) {
            return settling ? NotificationMatch::reserved : NotificationMatch::none;
        }
        const int32_t initialFingerTravel = rawDistance(0.4);
        twoFinger_.notificationMovingInDirection = left >= 2 * twoFingerScrollStart && left >= 2 * vertical &&
            firstLeft >= initialFingerTravel && secondLeft >= initialFingerTravel &&
            firstLeft >= magnitude(firstTravel.y) && secondLeft >= magnitude(secondTravel.y);
        const int32_t fingerDistance = rawDistance(activeSettings_.notificationFingerTravel);
        if (left >= 2 * rawDistance(activeSettings_.notificationSwipeDistance) &&
            firstLeft >= fingerDistance && secondLeft >= fingerDistance &&
            (!requiresCoherence || twoFinger_.notificationMovingInDirection)) {
            twoFinger_.mode = TwoFingerMode::consumed;
            canTap_ = false;
            notificationActionSent_ = true;
            output.auxiliary = {AuxiliaryKind::notificationCenter, closing ? 1 : 0};
            return NotificationMatch::reserved;
        }
        return settling || twoFinger_.notificationMovingInDirection
            ? NotificationMatch::reserved : NotificationMatch::pending;
    }

    void trackPair(const Frame& frame, Motion delta, uint64_t timestampNs, Output& output) noexcept
    {
        if (!twoFinger_.anchored) {
            anchorPair(frame, timestampNs);
            return;
        }
        if (twoFinger_.mode == TwoFingerMode::scrolling) {
            emitScroll(delta, previousTime_, timestampNs, output);
            return;
        }
        if (twoFinger_.mode == TwoFingerMode::consumed) {
            return;
        }
        if (twoFinger_.mode == TwoFingerMode::rotating) {
            emitRotation(pairAngle(frame), output);
            return;
        }

        const int32_t distance = separation(frame);
        const int32_t change = distance - twoFinger_.pinchAnchor;
        if (twoFinger_.mode == TwoFingerMode::pending) {
            const Motion position = pairPosition(frame);
            const Motion start = pairPosition(twoFinger_.origin);
            const Motion travel{position.x - start.x, position.y - start.y};
            const int32_t translation = largestAxis(travel) / 2;
            // A pinch changes separation more than it moves the center.
            const bool spreading = 2 * magnitude(change) >= 3 * translation;
            const auto edgeSwipe = trackNotification(frame, travel, timestampNs, output);
            // Wait briefly when inward motion may still become an edge swipe.
            if (edgeSwipe == NotificationMatch::reserved) {
                return;
            }
            const auto rotation = trackPairRotation(frame, translation, change, timestampNs, output);
            if (rotation == RotationMatch::rotating) {
                return;
            }
            if (activeSettings_.pinchToZoom && spreading &&
                magnitude(change) >= rawDistance(activeSettings_.pinchStart)) {
                twoFinger_.mode = TwoFingerMode::pinching;
                canTap_ = false;
            } else if (edgeSwipe == NotificationMatch::pending) {
                return;
            } else if (!spreading && translation >= twoFingerScrollStart) {
                if (rotation == RotationMatch::possiblePivot) {
                    // Give a tangential move around a steady finger a few
                    // samples before locking into ordinary scrolling.
                    if (twoFinger_.pivotWaitStarted == 0) {
                        twoFinger_.pivotWaitStarted = timestampNs;
                    }
                    return;
                }
                twoFinger_.mode = TwoFingerMode::scrolling;
                emitScroll(travel, twoFinger_.started, timestampNs, output);
                return;
            } else {
                return;
            }
        }

        const int32_t baseline = twoFinger_.pinchAnchor < minPinchSeparation
            ? minPinchSeparation : twoFinger_.pinchAnchor;
        constexpr int32_t minRatio = neutralPinchRatio / 4;
        constexpr int32_t maxRatio = neutralPinchRatio * 4;
        const double scale = neutralPinchRatio +
            static_cast<double>(distance - baseline) * neutralPinchRatio / baseline * activeSettings_.pinchGain;
        const auto ratio = static_cast<int32_t>(scale < minRatio ? minRatio :
            (scale > maxRatio ? maxRatio : scale));
        if (!pinchActive_ || ratio != pinchRatio_) {
            output.pinch = {pinchActive_ ? PinchPhase::changed : PinchPhase::began, ratio};
        }
        pinchRatio_ = ratio;
        pinchActive_ = true;
    }

    void emitScroll(Motion motion, uint64_t from, uint64_t timestampNs, Output& output) noexcept
    {
        // A two-finger motion is the mean of the displacements.
        constexpr int32_t divisor = 2 * rawUnitsPerScrollLine;
        static_assert(scrollUnitsPerLine % divisor == 0);
        constexpr int32_t scaleToScrollUnits = scrollUnitsPerLine / divisor;
        const auto& settings = activeSettings_;
        double scale = scaleToScrollUnits * settings.scrollSpeed;
        if (!output.scrollUsesNativeAcceleration) {
            const double countsPerMM = 2 * deviceUnitsPerMM;
            const double gain = gainFor(motion, sampleSeconds(from, timestampNs) * countsPerMM,
                                        settings.scrollMinGain, settings.scrollAccel, settings.scrollMaxGain);
            scale = gain * settings.scrollSpeed * scrollUnitsPerLine / (countsPerMM * pointsPerScrollLine);
        }
        twoFinger_.scrollTravel.x += motion.x;
        twoFinger_.scrollTravel.y += motion.y;
        twoFinger_.scrollRemainderX += motion.x * scale;
        twoFinger_.scrollRemainderY += motion.y * scale;
        output.scrollX = boundedInteger(twoFinger_.scrollRemainderX);
        output.scrollY = boundedInteger(twoFinger_.scrollRemainderY);
        twoFinger_.scrollRemainderX -= output.scrollX;
        twoFinger_.scrollRemainderY -= output.scrollY;
        if (output.scrollX != 0 || output.scrollY != 0) {
            canTap_ = false;
            output.scrollTravelX = twoFinger_.scrollTravel.x;
            output.scrollTravelY = twoFinger_.scrollTravel.y;
            output.scrollPhase = directScrollActive_ ? ScrollPhase::changed : ScrollPhase::began;
            directScrollActive_ = true;
        }
        if (timestampNs > from && timestampNs - from <= lastScrollForMomentumNs) {
            const double velocityScale = scale * nanosecondsPerSecond /
                (static_cast<double>(timestampNs - from) * scrollUnitsPerLine);
            twoFinger_.velocityX = smoothVelocity(twoFinger_.velocityX, velocityScale * motion.x);
            twoFinger_.velocityY = smoothVelocity(twoFinger_.velocityY, velocityScale * motion.y);
            if (motion.x != 0 || motion.y != 0) {
                twoFinger_.lastScrollMotion = timestampNs;
            }
        }
    }

    void expirePairGap(uint64_t timestampNs, Output& output) noexcept
    {
        if (twoFinger_.pairGapDeadline == 0 ||
            (auxiliaryAvailable_ && timestampNs < twoFinger_.pairGapDeadline)) {
            return;
        }
        endRotation(output, auxiliaryAvailable_ ? AuxiliaryKind::rotateEnded : AuxiliaryKind::rotateCancelled);
        twoFinger_ = {};
    }

    bool waitForPairRecovery(const Frame& frame, uint64_t timestampNs, Output& output) noexcept
    {
        expirePairGap(timestampNs, output);
        const bool protectingNotification = twoFinger_.mode == TwoFingerMode::pending &&
            twoFinger_.notificationOrigin != NotificationOrigin::none && twoFinger_.notificationMovingInDirection;
        if (!(rotationActive_ || protectingNotification) || previous_.count != 2 ||
            frame.buttonDown || frame.invalidContactData) {
            twoFinger_.pairGapDeadline = 0;
            return false;
        }
        const bool knownTips = (frame.tipIds & ~previous_.tipIds) == 0;
        if (frame.count == 1 && frame.reportedCount <= 2 && knownTips &&
            contactStayedNearPrevious(frame.contacts[0])) {
            if (twoFinger_.pairGapDeadline == 0) {
                twoFinger_.pairGapDeadline = timestampNs + pairGapToleranceNs;
            }
            canTap_ = false;
            return true;
        }
        if (twoFinger_.pairGapDeadline != 0) {
            twoFinger_.pairGapDeadline = 0;
            const bool lifted = frame.count == 0 && !frame.rejectedContact;
            if (!lifted && !recoveredPair(frame)) {
                endRotation(output, AuxiliaryKind::rotateCancelled);
                twoFinger_ = {};
            }
        }
        return false;
    }

    bool contactStayedNearPrevious(const Contact& contact) const noexcept
    {
        const auto* previous = findContact(previous_, contact.id);
        return previous && largestAxis({contact.x - previous->x, contact.y - previous->y}) <= rawDistance(8);
    }

    bool recoveredPair(const Frame& frame) const noexcept
    {
        if (frame.count != 2 || frame.rejectedContact) {
            return false;
        }
        for (size_t slot = 0; slot < frame.count; ++slot) {
            if (!contactStayedNearPrevious(frame.contacts[slot])) {
                return false;
            }
        }
        return true;
    }

    void updatePairLifecycle(const Frame& frame, Output& output) noexcept
    {
        if (!directScrollActive_ && !pinchActive_ && !rotationActive_) {
            return;
        }
        if (frame.buttonDown || frame.rejectedContact) {
            endDirectScroll(output, ScrollPhase::cancelled);
            endPinch(output, PinchPhase::cancelled);
            endRotation(output, AuxiliaryKind::rotateCancelled);
            return;
        }
        Motion delta{};
        if (motionBetween(previous_, frame, delta) && largestAxis(delta) <= maxFrameTravel) {
            return;
        }
        const bool lifted = frame.count == 0 ||
            (frame.count == 1 && findContact(previous_, frame.contacts[0].id) != nullptr);
        endDirectScroll(output, lifted ? ScrollPhase::ended : ScrollPhase::cancelled);
        endPinch(output, lifted ? PinchPhase::ended : PinchPhase::cancelled);
        endRotation(output, lifted ? AuxiliaryKind::rotateEnded : AuxiliaryKind::rotateCancelled);
    }

    void endDirectScroll(Output& output, ScrollPhase phase) noexcept
    {
        if (directScrollActive_) {
            directScrollActive_ = false;
            output.scrollTravelX = twoFinger_.scrollTravel.x;
            output.scrollTravelY = twoFinger_.scrollTravel.y;
            output.scrollPhase = phase;
        }
    }

    void endPinch(Output& output, PinchPhase phase) noexcept
    {
        if (pinchActive_) {
            output.pinch = {phase, pinchRatio_};
            pinchActive_ = false;
        }
    }

    void endRotation(Output& output, AuxiliaryKind kind) noexcept
    {
        if (rotationActive_) {
            output.auxiliary = {kind, rotationMillidegrees_};
            rotationActive_ = false;
        }
    }

    bool swipesEnabled(size_t count) const noexcept
    {
        return count == 3 ? activeSettings_.threeFingerSwipes && !activeSettings_.threeFingerDrag
                          : activeSettings_.fourFingerSwipes;
    }

    bool waitingForFourthContact(size_t count, uint64_t timestampNs) const noexcept
    {
        return count == 3 && activeSettings_.fourthFingerWait > 0 &&
            withinTime(threeContactSince_, timestampNs, activeSettings_.fourthFingerWait);
    }

    void trackSwipe(const Frame& frame, uint64_t timestampNs, Output& output) noexcept
    {
        if (swipeSent_) {
            return;
        }
        Motion total{};
        if (!motionBetween(swipeOrigin_, frame, total)) {
            swipeOrigin_ = frame;
            swipeStart_ = timestampNs;
            return;
        }
        if (waitingForFourthContact(frame.count, timestampNs)) {
            return;
        }
        if (timestampNs < swipeStart_ || timestampNs - swipeStart_ > swipeDurationNs) {
            return;
        }
        const bool horizontal = magnitude(total.x) > magnitude(total.y);
        const int32_t mainAxis = horizontal ? total.x : total.y;
        const int32_t crossAxis = horizontal ? total.y : total.x;
        const int32_t swipeTravel = rawDistance(activeSettings_.swipeDistance);
        if (magnitude(mainAxis) < swipeTravel * static_cast<int32_t>(frame.count)
            || 2 * magnitude(mainAxis) < 3 * magnitude(crossAxis)) {
            return;
        }
        const int32_t direction = mainAxis > 0 ? 1 : -1;
        for (size_t slot = 0; slot < frame.count; ++slot) {
            const Contact contact = frame.contacts[slot];
            const Contact* start = findContact(swipeOrigin_, contact.id);
            if (start == nullptr) {
                return;
            }
            const int32_t travel = horizontal ? contact.x - start->x : contact.y - start->y;
            if (travel * direction < swipeTravel / 3) {
                return;
            }
        }
        if (horizontal) {
            output.command = direction > 0 ? Command::swipeRight : Command::swipeLeft;
        } else {
            output.command = direction > 0 ? Command::swipeDown : Command::swipeUp;
        }
        canTap_ = false;
        swipeSent_ = true;
    }

    bool adoptFourthSwipeContact(Frame& frame, Output& output) noexcept
    {
        if (continuousSwipeActive_ && continuousSwipeOrigin_.count == 3 &&
            frame.count == contactSlots && !retainingThreeFingerSwipe_) {
            bool originalContactsPresent = true;
            for (size_t slot = 0; slot < continuousSwipeOrigin_.count; ++slot) {
                originalContactsPresent = originalContactsPresent &&
                    findContact(frame, continuousSwipeOrigin_.contacts[slot].id) != nullptr;
            }
            if (originalContactsPresent) {
                const bool canPromote = continuousSwipeCommit_ == Command::none && !swipeSent_ &&
                    (activeSettings_.fourFingerSwipes || activeSettings_.fourFingerPinch);
                if (canPromote) {
                    endContinuousSwipe(output, FourFingerEnd::contactsChanged, true);
                    continuousSwipeOrigin_ = frame;
                    return true;
                }
                // A swipe that has reached its commit threshold keeps its
                // original contacts and can still be reversed before release.
                retainingThreeFingerSwipe_ = true;
            }
        }
        if (retainingThreeFingerSwipe_) {
            size_t originalCount = 0;
            for (size_t slot = 0; slot < frame.count; ++slot) {
                if (findContact(continuousSwipeOrigin_, frame.contacts[slot].id)) {
                    frame.contacts[originalCount++] = frame.contacts[slot];
                }
            }
            frame.count = originalCount;
        }
        return false;
    }

    void trackContinuousSwipe(Frame frame, uint64_t timestampNs, Output& output) noexcept
    {
        if (frame.buttonDown) {
            endContinuousSwipe(output, FourFingerEnd::button);
            return;
        }
        if (frame.rejectedContact) {
            // Confidence can drop for one still-down finger even though the
            // four contact identities have not changed. Do not advance it.
            if (fourFingerActive_ && !fourFingerDeferredConfidence_ &&
                frame.reportedCount == contactSlots && frame.count == contactSlots - 1 &&
                !frame.invalidContactData && frame.tipIds == continuousSwipeOrigin_.tipIds) {
                fourFingerDeferredConfidence_ = true;
                return;
            }
            const auto reason = frame.invalidContactData ||
                (fourFingerActive_ && (frame.tipIds & ~continuousSwipeOrigin_.tipIds) != 0)
                ? FourFingerEnd::contactsChanged : FourFingerEnd::lowConfidence;
            endContinuousSwipe(output, reason);
            return;
        }
        if (adoptFourthSwipeContact(frame, output)) {
            return;
        }
        if (frame.count < 3) {
            const bool replaced = fourFingerActive_ &&
                (frame.tipIds & ~continuousSwipeOrigin_.tipIds) != 0;
            endContinuousSwipe(output, replaced ? FourFingerEnd::contactsChanged : FourFingerEnd::lift);
            return;
        }
        if (continuousSwipeFinished_ || (!continuousSwipeActive_ && swipeSent_)) {
            return;
        }

        Motion total{};
        if (!motionBetween(continuousSwipeOrigin_, frame, total)) {
            if (continuousSwipeActive_ || fourFingerActive_) {
                bool wasLift = frame.count < continuousSwipeOrigin_.count;
                for (size_t slot = 0; wasLift && slot < frame.count; ++slot) {
                    wasLift = findContact(continuousSwipeOrigin_, frame.contacts[slot].id) != nullptr;
                }
                endContinuousSwipe(output, wasLift ? FourFingerEnd::lift : FourFingerEnd::contactsChanged);
            } else {
                continuousSwipeOrigin_ = frame;
            }
            return;
        }
        if (frame.count == contactSlots && !continuousSwipeActive_ && activeSettings_.fourFingerPinch) {
            fourFingerDeferredConfidence_ = false;
            const auto shape = shapeMotion(continuousSwipeOrigin_, frame);
            const auto centroidTravel = largestAxis(total) / static_cast<int32_t>(contactSlots);
            if (trackFourFingerGesture(shape, centroidTravel, output)) {
                return;
            }
            if (shape.coherent &&
                magnitude(shape.displacement) >= pairShapeEvidence &&
                5 * centroidTravel < 6 * magnitude(shape.displacement)) {
                return;
            }
        }
        if (!continuousSwipeActive_ && (!swipesEnabled(frame.count) ||
            waitingForFourthContact(frame.count, timestampNs))) {
            return;
        }
        const auto axis = continuousSwipeActive_ ? continuousSwipeAxis_ :
            (magnitude(total.x) >= magnitude(total.y) ? SwipeAxis::horizontal : SwipeAxis::vertical);
        const auto displacement = (axis == SwipeAxis::horizontal ? total.x : total.y) /
            static_cast<int32_t>(frame.count);
        const auto cross = (axis == SwipeAxis::horizontal ? total.y : total.x) /
            static_cast<int32_t>(frame.count);
        if (!continuousSwipeActive_) {
            const int32_t continuousSwipeStart = rawDistance(activeSettings_.continuousSwipeStart);
            if (magnitude(displacement) < continuousSwipeStart ||
                displacement == 0 ||
                2 * magnitude(displacement) < 3 * magnitude(cross)) {
                return;
            }
            const auto direction = displacement > 0 ? 1 : -1;
            for (size_t slot = 0; slot < frame.count; ++slot) {
                const auto& contact = frame.contacts[slot];
                const auto* origin = findContact(continuousSwipeOrigin_, contact.id);
                if (!origin) {
                    return;
                }
                const auto travel = axis == SwipeAxis::horizontal
                    ? contact.x - origin->x : contact.y - origin->y;
                if (travel * direction < continuousSwipeStart / 3) {
                    return;
                }
            }
            continuousSwipeActive_ = true;
            canTap_ = false;
            continuousSwipeAxis_ = axis;
            output.swipe = {SwipeGesturePhase::began, displacement, Command::none, axis};
        } else if (displacement != continuousSwipeDisplacement_) {
            output.swipe = {SwipeGesturePhase::changed, displacement, Command::none, axis};
        }
        continuousSwipeDisplacement_ = displacement;
        continuousSwipeCommit_ = Command::none;
        if (displacement != 0 && magnitude(displacement) >= rawDistance(activeSettings_.swipeDistance) &&
            2 * magnitude(displacement) >= 3 * magnitude(cross)) {
            continuousSwipeCommit_ = axis == SwipeAxis::horizontal
                ? (displacement > 0 ? Command::swipeRight : Command::swipeLeft)
                : (displacement > 0 ? Command::swipeDown : Command::swipeUp);
        }
    }

    void endContinuousSwipe(Output& output, FourFingerEnd reason, bool replacedByFourFinger = false) noexcept
    {
        endFourFingerGesture(output, reason);
        if (continuousSwipeActive_) {
            const bool allowCommit = reason == FourFingerEnd::lift;
            output.swipe = {allowCommit ? SwipeGesturePhase::ended : SwipeGesturePhase::cancelled,
                                 continuousSwipeDisplacement_,
                                 allowCommit ? continuousSwipeCommit_ : Command::none,
                                 continuousSwipeAxis_, replacedByFourFinger};
            continuousSwipeFinished_ = !replacedByFourFinger;
        }
        continuousSwipeOrigin_ = {};
        continuousSwipeActive_ = false;
        retainingThreeFingerSwipe_ = false;
        continuousSwipeDisplacement_ = 0;
        continuousSwipeCommit_ = Command::none;
    }

    bool trackFourFingerGesture(ShapeMotion motion, int32_t centroidTravel, Output& output) noexcept
    {
        if (!fourFingerActive_) {
            if (motion.displacement == 0 ||
                magnitude(motion.displacement) < rawDistance(activeSettings_.fourFingerPinchStart) ||
                !motion.coherent || 5 * magnitude(motion.displacement) < 6 * centroidTravel) {
                return false;
            }
            fourFingerActive_ = true;
            fourFingerDirection_ = motion.displacement > 0 ? 1 : -1;
            output.fourFinger = {SwipeGesturePhase::began, motion.displacement, false};
        }

        const bool sameDirection = motion.displacement * fourFingerDirection_ > 0;
        const int32_t displacement = sameDirection ? motion.displacement : 0;
        fourFingerWouldCommit_ = sameDirection &&
            magnitude(displacement) >= rawDistance(activeSettings_.fourFingerCommit) && motion.coherent;
        if (output.fourFinger.phase != SwipeGesturePhase::began && displacement != fourFingerDisplacement_) {
            output.fourFinger = {SwipeGesturePhase::changed, displacement, false};
        }
        fourFingerDisplacement_ = displacement;
        return true;
    }

    void endFourFingerGesture(Output& output, FourFingerEnd reason) noexcept
    {
        if (fourFingerActive_) {
            const bool allowCommit = reason == FourFingerEnd::lift;
            output.fourFinger = {allowCommit ? SwipeGesturePhase::ended : SwipeGesturePhase::cancelled,
                                 fourFingerDisplacement_, allowCommit && fourFingerWouldCommit_, reason};
            fourFingerActive_ = false;
            fourFingerDeferredConfidence_ = false;
            continuousSwipeFinished_ = true;
        }
    }

    double smoothVelocity(double previous, double measured) const noexcept
    {
        const double maxMomentumSpeed = activeSettings_.momentumMaxSpeed /
            (activeSettings_.usesNativeScrollAcceleration() ? referenceMomentumPointsPerLine : pointsPerScrollLine);
        if (measured > maxMomentumSpeed) {
            measured = maxMomentumSpeed;
        }
        if (measured < -maxMomentumSpeed) {
            measured = -maxMomentumSpeed;
        }
        return 0.55 * previous + 0.45 * measured;
    }

    void beginMomentum(uint64_t timestampNs) noexcept
    {
        if (twoFinger_.mode != TwoFingerMode::scrolling || twoFinger_.lastScrollMotion == 0
            || timestampNs < twoFinger_.lastScrollMotion
            || timestampNs - twoFinger_.lastScrollMotion > lastScrollForMomentumNs) {
            return;
        }
        if (magnitude(twoFinger_.velocityX) < minMomentumSpeed
            && magnitude(twoFinger_.velocityY) < minMomentumSpeed) {
            return;
        }
        momentum_ = {true, timestampNs, timestampNs,
                     {twoFinger_.velocityX, 0}, {twoFinger_.velocityY, 0}};
    }

    static int32_t momentumStep(MomentumAxis& axis, double seconds, double attenuation) noexcept
    {
        axis.remainder += axis.velocity * seconds * scrollUnitsPerLine;
        const auto movement = static_cast<int32_t>(axis.remainder);
        axis.remainder -= movement;
        axis.velocity *= attenuation;
        return movement;
    }

    void endTouch() noexcept
    {
        tapOriginCount_ = 0;
        peakContactCount_ = 0;
        canTap_ = false;
        twoFinger_ = {};
        softwareDrag_ = {};
        pointerTravel_ = {};
        pointerStarted_ = false;
        swipeOrigin_ = {};
        swipeSent_ = false;
        continuousSwipeFinished_ = false;
        fourFingerDirection_ = 0;
    }

    Frame previous_{};
    uint64_t previousTime_ = 0;
    std::array<Contact, 3> tapOrigins_{};
    size_t tapOriginCount_ = 0;
    size_t peakContactCount_ = 0;
    uint64_t touchStart_ = 0;
    uint64_t threeContactSince_ = 0;
    uint64_t lastLeftTap_ = 0;
    bool tapDragArmed_ = false;
    bool canTap_ = false;
    bool rawTouchActive_ = false;
    uint16_t previousTipIds_ = 0;
    uint16_t restingIds_ = 0;
    std::array<int32_t, 16> restingOrigins_{};
    uint32_t buttons_ = 0;
    Drag drag_{};
    SoftwareDrag softwareDrag_{};
    SmartTap smartTap_{};
    Motion pointerTravel_{};
    bool pointerStarted_ = false;
    TwoFingerGesture twoFinger_{};
    Momentum momentum_{};
    bool directScrollActive_ = false;
    bool pinchActive_ = false;
    int32_t pinchRatio_ = neutralPinchRatio;
    bool rotationActive_ = false;
    int32_t rotationMillidegrees_ = 0;
    Frame swipeOrigin_{};
    uint64_t swipeStart_ = 0;
    bool swipeSent_ = false;
    Frame continuousSwipeOrigin_{};
    int32_t continuousSwipeDisplacement_ = 0;
    Command continuousSwipeCommit_ = Command::none;
    SwipeAxis continuousSwipeAxis_ = SwipeAxis::horizontal;
    bool continuousSwipeActive_ = false;
    bool continuousSwipeFinished_ = false;
    bool retainingThreeFingerSwipe_ = false;
    int32_t fourFingerDirection_ = 0;
    int32_t fourFingerDisplacement_ = 0;
    bool fourFingerActive_ = false;
    bool fourFingerDeferredConfidence_ = false;
    bool fourFingerWouldCommit_ = false;
    bool auxiliaryAvailable_ = false;
    bool notificationCenterVisible_ = false;
    bool panelVisibleAtTouchStart_ = false;
    bool panelVisibilityChanged_ = false;
    bool notificationActionSent_ = false;
    GestureSettings activeSettings_{};
    GestureSettings pendingSettings_{};
};

} // namespace protoarc
