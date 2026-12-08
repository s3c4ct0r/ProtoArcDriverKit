#pragma once

#include "GestureEngine.hpp"
#include "SettingsWire.hpp"

#include <DriverKit/IOLib.h>
#include <array>

namespace protoarc {

// Protocol used by the bundled helper's scalar user client methods.
inline constexpr uint32_t spacesPollSelector = 0;
inline constexpr uint32_t spacesAcknowledgeSelector = 1;
inline constexpr uint32_t spacesScrollSelector = 2;
inline constexpr uint32_t spacesVerticalSelector = 3;
inline constexpr uint32_t spacesPinchSelector = 4;
inline constexpr uint32_t spacesFourFingerSelector = 5;
inline constexpr uint32_t spacesSettingsSelector = 6;
inline constexpr uint32_t spacesReinitializeSelector = 7;
inline constexpr uint32_t spacesDebugSelector = 8;
inline constexpr uint32_t spacesPollWithTravelSelector = 9;
inline constexpr uint32_t spacesPollWithSessionStateSelector = 10;
inline constexpr uint32_t spacesFieldCount = 6;
inline constexpr uint32_t spacesTravelFieldCount = 8;

struct SpacesRouting {
    bool suppressDirectionalShortcut = false;
    Command fallback = Command::none;
};

struct AuxiliarySessionState {
    bool available = false;
    bool notificationCenterVisible = false;
};

class SpacesGestureStream {
public:
    // Driver reports and user-client calls have independent dispatch queues.
    SpacesGestureStream() : lock_(IOLockAlloc()) {}
    ~SpacesGestureStream() { if (lock_) IOLockFree(lock_); }
    SpacesGestureStream(const SpacesGestureStream&) = delete;
    SpacesGestureStream& operator=(const SpacesGestureStream&) = delete;

    void setAvailable(bool available)
    {
        Guard guard(lock_);
        available_ = available && lock_;
        if (!available_) {
            owner_ = nullptr;
            capturedOwner_ = nullptr;
            capturedGeneration_ = 0;
            capturedUntilRelease_ = false;
            verticalEnabled_ = false;
            pinchEnabled_ = false;
            pinchActive_ = false;
            fourFingerEnabled_ = false;
            fourFingerActive_ = false;
            scrollForwardingEnabled_ = false;
            scrollStage_ = ScrollPhase::none;
            pending_ = {};
            reinitializationPending_ = 0;
            debugReports_ = false;
            notificationCenterVisible_ = false;
        }
    }

    kern_return_t connect(const void* owner)
    {
        Guard guard(lock_);
        if (!available_) {
            return kIOReturnNotReady;
        }
        if (owner_) {
            return kIOReturnExclusiveAccess;
        }
        owner_ = owner;
        sequence_ = 0;
        readSequence_ = 0;
        lastPoll_ = 0;
        notificationCenterVisible_ = false;
        scrollForwardingEnabled_ = false;
        scrollStage_ = ScrollPhase::none;
        verticalEnabled_ = false;
        pinchEnabled_ = false;
        pinchActive_ = false;
        fourFingerEnabled_ = false;
        fourFingerActive_ = false;
        return kIOReturnSuccess;
    }

    void disconnect(const void* owner)
    {
        Guard guard(lock_);
        if (owner_ != owner) {
            return;
        }
        owner_ = nullptr;
        capturedOwner_ = nullptr;
        notificationCenterVisible_ = false;
        scrollForwardingEnabled_ = false;
        scrollStage_ = ScrollPhase::none;
        verticalEnabled_ = false;
        pinchEnabled_ = false;
        pinchActive_ = false;
        fourFingerEnabled_ = false;
        fourFingerActive_ = false;
        for (auto& pending : pending_) {
            if (pending.command != Command::none) {
                pending.deadline = 0;
            }
        }
    }

    kern_return_t poll(const void* owner, uint64_t after, uint64_t now, uint64_t* scalars,
                       bool includeScrollTravel, bool notificationCenterVisible = false)
    {
        Guard guard(lock_);
        if (owner_ != owner) {
            return kIOReturnNotOpen;
        }
        if (after > sequence_) {
            return kIOReturnBadArgument;
        }
        lastPoll_ = now;
        notificationCenterVisible_ = notificationCenterVisible;
        const auto fieldCount = includeScrollTravel ? spacesTravelFieldCount : spacesFieldCount;
        for (uint32_t index = 0; index < fieldCount; ++index) {
            scalars[index] = 0;
        }
        if (after == sequence_) {
            return kIOReturnSuccess;
        }

        const auto oldest = sequence_ > entries_.size() ? sequence_ - entries_.size() + 1 : 1;
        const auto next = after < oldest ? oldest : after + 1;
        auto entry = entries_[next % entries_.size()];
        if (entry.phase == SwipeGesturePhase::ended && entry.commit != 0 &&
            !pendingEntry(entry.generation, now)) {
            entry.phase = SwipeGesturePhase::cancelled;
            entry.commit = 0;
        }
        if (next > readSequence_) {
            readSequence_ = next;
        }
        scalars[0] = next;
        scalars[1] = entry.generation;
        const bool isScroll = entry.scrollPhase != ScrollPhase::none;
        const bool isPinch = entry.pinchPhase != PinchPhase::none;
        const uint64_t swipeOffset = entry.axis == SwipeAxis::vertical ? 11 : 0;
        if (entry.auxiliary != 0) {
            scalars[2] = 23 + entry.auxiliary;
        } else if (entry.fourFingerPhase != SwipeGesturePhase::none) {
            scalars[2] = 19 + static_cast<uint64_t>(entry.fourFingerPhase);
        } else if (isPinch) {
            scalars[2] = 15 + static_cast<uint64_t>(entry.pinchPhase);
        } else if (isScroll) {
            scalars[2] = 4 + static_cast<uint64_t>(entry.scrollPhase);
        } else {
            scalars[2] = swipeOffset + static_cast<uint64_t>(entry.phase);
        }
        scalars[3] = static_cast<uint64_t>(static_cast<int64_t>(entry.displacement));
        scalars[4] = entry.timestamp;
        scalars[5] = isScroll ? static_cast<uint64_t>(static_cast<int64_t>(entry.vertical)) : entry.commit;
        if (includeScrollTravel && isScroll) {
            scalars[6] = static_cast<uint64_t>(static_cast<int64_t>(entry.scrollTravelX));
            scalars[7] = static_cast<uint64_t>(static_cast<int64_t>(entry.scrollTravelY));
        }
        return kIOReturnSuccess;
    }

    kern_return_t setSettings(const void* owner, const DriverSettings& settings)
    {
        Guard guard(lock_);
        if (owner_ != owner) {
            return kIOReturnNotOpen;
        }
        settings_ = settings;
        ++settingsRevision_;
        return kIOReturnSuccess;
    }

    bool readSettings(uint64_t& revision, DriverSettings& settings, bool& debugReports)
    {
        Guard guard(lock_);
        debugReports = debugReports_;
        if (revision == settingsRevision_) {
            return false;
        }
        revision = settingsRevision_;
        settings = settings_;
        return true;
    }

    kern_return_t requestReinitialization(const void* owner, uint64_t now, uint64_t& request)
    {
        Guard guard(lock_);
        if (!available_ || !owner || owner_ != owner) {
            return kIOReturnNotOpen;
        }
        constexpr uint64_t minimumInterval = 1'000'000'000;
        if (reinitializationPending_ != 0 || now < reinitializationAllowedAfter_) {
            return kIOReturnBusy;
        }
        reinitializationAllowedAfter_ = now + minimumInterval;
        reinitializationPending_ = ++reinitializationSequence_;
        request = reinitializationPending_;
        return kIOReturnSuccess;
    }

    bool reinitializationPending(uint64_t request)
    {
        Guard guard(lock_);
        return available_ && request != 0 && reinitializationPending_ == request;
    }

    void finishReinitialization(uint64_t request)
    {
        Guard guard(lock_);
        if (reinitializationPending_ == request) {
            reinitializationPending_ = 0;
        }
    }

    kern_return_t enableDebugReports(const void* owner, bool enabled)
    {
        Guard guard(lock_);
        if (!available_ || !owner || owner_ != owner) {
            return kIOReturnNotOpen;
        }
        debugReports_ = enabled;
        return kIOReturnSuccess;
    }

    void clearPendingShortcuts()
    {
        Guard guard(lock_);
        pending_ = {};
    }

    void routeAuxiliary(uint8_t kind, int32_t value, uint64_t timestamp, uint64_t now)
    {
        if (kind == 0) {
            return;
        }
        Guard guard(lock_);
        if (helperListening(now)) {
            Entry entry{};
            entry.auxiliary = kind;
            entry.displacement = value;
            entry.timestamp = timestamp;
            write(entry);
        }
    }

    AuxiliarySessionState auxiliaryState(uint64_t now) const
    {
        Guard guard(lock_);
        const bool available = helperListening(now);
        return {available, available && notificationCenterVisible_};
    }

    kern_return_t enableScroll(const void* owner, bool enabled, uint64_t now)
    {
        Guard guard(lock_);
        if (owner_ != owner) {
            return kIOReturnNotOpen;
        }
        if (!enabled) {
            cancelScroll(now);
        }
        scrollForwardingEnabled_ = enabled;
        return kIOReturnSuccess;
    }

    kern_return_t enableVertical(const void* owner, bool enabled, uint64_t now)
    {
        Guard guard(lock_);
        if (owner_ != owner) {
            return kIOReturnNotOpen;
        }
        verticalEnabled_ = enabled;
        if (!enabled) {
            if (capturedOwner_ == owner && capturedAxis_ == SwipeAxis::vertical) {
                writeSwipe(capturedGeneration_,
                           {SwipeGesturePhase::cancelled, 0, Command::none, capturedAxis_}, now, 0);
                capturedOwner_ = nullptr;
            }
            for (auto& pending : pending_) {
                if (pending.command == Command::swipeUp || pending.command == Command::swipeDown) {
                    pending.deadline = 0;
                }
            }
        }
        return kIOReturnSuccess;
    }

    kern_return_t enablePinch(const void* owner, bool enabled, uint64_t now)
    {
        Guard guard(lock_);
        if (owner_ != owner) {
            return kIOReturnNotOpen;
        }
        if (!enabled) {
            cancelPinch(now);
        }
        pinchEnabled_ = enabled;
        return kIOReturnSuccess;
    }

    bool routePinch(const PinchGesture& gesture, uint64_t timestamp, uint64_t now)
    {
        if (gesture.phase == PinchPhase::none) {
            return false;
        }
        Guard guard(lock_);
        if (!pinchEnabled_ || !helperListening(now)) {
            cancelPinch(timestamp);
            return false;
        }
        if (gesture.phase == PinchPhase::began) {
            cancelPinch(timestamp);
            pinchActive_ = true;
        } else if (!pinchActive_) {
            return false;
        }
        writePinch(gesture, timestamp);
        pinchRatio_ = gesture.ratio;
        if (gesture.phase == PinchPhase::ended || gesture.phase == PinchPhase::cancelled) {
            pinchActive_ = false;
        }
        return true;
    }

    kern_return_t enableFourFinger(const void* owner, bool enabled, uint64_t now)
    {
        Guard guard(lock_);
        if (owner_ != owner) {
            return kIOReturnNotOpen;
        }
        if (!enabled) {
            cancelFourFinger(now);
        }
        fourFingerEnabled_ = enabled;
        return kIOReturnSuccess;
    }

    bool routeFourFinger(const FourFingerGesture& gesture, uint64_t timestamp, uint64_t now)
    {
        if (gesture.phase == SwipeGesturePhase::none) {
            return false;
        }
        Guard guard(lock_);
        if (!fourFingerEnabled_ || !helperListening(now)) {
            cancelFourFinger(timestamp);
            return false;
        }
        if (gesture.phase == SwipeGesturePhase::began) {
            cancelFourFinger(timestamp);
            fourFingerActive_ = true;
        } else if (!fourFingerActive_) {
            return false;
        }
        writeFourFinger(gesture, timestamp);
        fourFingerDisplacement_ = gesture.displacement;
        if (gesture.phase == SwipeGesturePhase::ended || gesture.phase == SwipeGesturePhase::cancelled) {
            fourFingerActive_ = false;
        }
        return true;
    }

    bool routeScroll(ScrollPhase phase, int32_t horizontal, int32_t vertical,
                     uint64_t timestamp, uint64_t now, bool nativeAcceleration,
                     int32_t travelX, int32_t travelY)
    {
        if (phase == ScrollPhase::none) {
            return false;
        }
        Guard guard(lock_);
        if (!scrollForwardingEnabled_ || !helperListening(now)) {
            cancelScroll(timestamp);
            return false;
        }

        switch (phase) {
        case ScrollPhase::none:
            return false;
        case ScrollPhase::began:
            cancelScroll(timestamp);
            if (!horizontalDominates(horizontal, vertical)) {
                return false;
            }
            scrollStage_ = ScrollPhase::began;
            break;
        case ScrollPhase::changed:
            if (scrollStage_ != ScrollPhase::began) {
                return false;
            }
            break;
        case ScrollPhase::ended:
        case ScrollPhase::cancelled:
            if (scrollStage_ != ScrollPhase::began) {
                return false;
            }
            scrollStage_ = phase == ScrollPhase::ended ? ScrollPhase::ended : ScrollPhase::none;
            break;
        case ScrollPhase::momentumBegan:
            if (scrollStage_ != ScrollPhase::ended) {
                return false;
            }
            scrollStage_ = ScrollPhase::momentumBegan;
            break;
        case ScrollPhase::momentumChanged:
        case ScrollPhase::momentumEnded:
            if (scrollStage_ != ScrollPhase::momentumBegan) {
                return false;
            }
            if (phase == ScrollPhase::momentumEnded) {
                scrollStage_ = ScrollPhase::none;
            }
            break;
        }
        writeScroll(phase, horizontal, vertical, timestamp, nativeAcceleration, travelX, travelY);
        return true;
    }

    kern_return_t acknowledge(const void* owner, uint64_t generation, bool handled, uint64_t now)
    {
        Guard guard(lock_);
        if (owner_ != owner) {
            return kIOReturnNotOpen;
        }
        auto* pending = pendingEntry(generation, now);
        if (!pending || pending->sequence > readSequence_) {
            return kIOReturnNotReady;
        }
        if (handled) {
            *pending = {};
        } else {
            pending->deadline = 0;
        }
        return kIOReturnSuccess;
    }

    SpacesRouting route(const ContinuousSwipe& gesture, uint64_t timestamp, uint64_t now,
                        bool stillTouching)
    {
        Guard guard(lock_);
        if (gesture.phase == SwipeGesturePhase::began && helperListening(now) &&
            (gesture.axis == SwipeAxis::horizontal || verticalEnabled_)) {
            capturedOwner_ = owner_;
            capturedGeneration_ = ++generation_;
            capturedAxis_ = gesture.axis;
            capturedUntilRelease_ = true;
        }
        const bool captured = capturedGeneration_ != 0;
        const bool suppress = capturedUntilRelease_;
        if (!stillTouching || gesture.replacedByFourFinger) {
            capturedUntilRelease_ = false;
        }
        if (!captured || gesture.phase == SwipeGesturePhase::none) {
            return {suppress, Command::none};
        }

        const bool hasHelper = owner_ && capturedOwner_ == owner_;
        if (gesture.phase == SwipeGesturePhase::began || gesture.phase == SwipeGesturePhase::changed) {
            if (hasHelper) {
                writeSwipe(capturedGeneration_, gesture, timestamp, 0);
            }
            return {true, Command::none};
        }

        const auto generation = capturedGeneration_;
        capturedGeneration_ = 0;
        capturedOwner_ = nullptr;
        const auto command = gesture.releaseCommand;
        if (hasHelper) {
            if (command == Command::none) {
                writeSwipe(generation, gesture, timestamp, 0);
                return {true, Command::none};
            }
            if (helperListening(now)) {
                for (auto& pending : pending_) {
                    if (pending.command == Command::none) {
                        const auto direction = commitDirection(command);
                        writeSwipe(generation, gesture, timestamp, direction);
                        pending = {generation, sequence_, now + acknowledgeTimeoutNs, command};
                        return {true, Command::none};
                    }
                }
            }
            writeSwipe(generation, {SwipeGesturePhase::cancelled, gesture.displacement,
                                    Command::none, gesture.axis}, timestamp, 0);
        }
        return {true, command};
    }

    bool fallbackPending() const
    {
        Guard guard(lock_);
        for (const auto& pending : pending_) {
            if (pending.command != Command::none) {
                return true;
            }
        }
        return false;
    }

    Command takeFallback(uint64_t now)
    {
        Guard guard(lock_);
        for (auto& pending : pending_) {
            if (pending.command != Command::none && now >= pending.deadline) {
                const auto command = pending.command;
                pending = {};
                return command;
            }
        }
        return Command::none;
    }

private:
    static constexpr uint64_t heartbeatTimeoutNs = 200'000'000;
    static constexpr uint64_t acknowledgeTimeoutNs = 300'000'000;

    class Guard {
    public:
        explicit Guard(IOLock* lock) : lock_(lock) { if (lock_) IOLockLock(lock_); }
        ~Guard() { if (lock_) IOLockUnlock(lock_); }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;

    private:
        IOLock* lock_;
    };

    struct Entry {
        uint64_t generation = 0;
        SwipeGesturePhase phase = SwipeGesturePhase::none;
        int32_t displacement = 0;
        uint64_t timestamp = 0;
        uint64_t commit = 0;
        ScrollPhase scrollPhase = ScrollPhase::none;
        int32_t vertical = 0;
        int32_t scrollTravelX = 0;
        int32_t scrollTravelY = 0;
        SwipeAxis axis = SwipeAxis::horizontal;
        PinchPhase pinchPhase = PinchPhase::none;
        SwipeGesturePhase fourFingerPhase = SwipeGesturePhase::none;
        uint8_t auxiliary = 0;
    };

    struct Pending {
        uint64_t generation = 0;
        uint64_t sequence = 0;
        uint64_t deadline = 0;
        Command command = Command::none;
    };

    bool helperListening(uint64_t now) const
    {
        return available_ && owner_ && lastPoll_ != 0 &&
            (now < lastPoll_ || now - lastPoll_ <= heartbeatTimeoutNs);
    }

    Pending* pendingEntry(uint64_t generation, uint64_t now)
    {
        for (auto& pending : pending_) {
            if (pending.command != Command::none && pending.generation == generation &&
                now < pending.deadline) {
                return &pending;
            }
        }
        return nullptr;
    }

    void write(const Entry& entry)
    {
        auto& current = entries_[sequence_ % entries_.size()];
        if (sequence_ > readSequence_) {
            if (entry.phase == SwipeGesturePhase::changed && current.phase == SwipeGesturePhase::changed &&
                current.generation == entry.generation) {
                current = entry;
                return;
            }
            if ((entry.pinchPhase == PinchPhase::changed && current.pinchPhase == PinchPhase::changed) ||
                (entry.auxiliary == 2 && current.auxiliary == 2)) {
                current = entry;
                return;
            }
            if (entry.fourFingerPhase == SwipeGesturePhase::changed &&
                current.fourFingerPhase == SwipeGesturePhase::changed) {
                current = entry;
                return;
            }
            if (entry.scrollPhase == current.scrollPhase &&
                (entry.scrollPhase == ScrollPhase::changed || entry.scrollPhase == ScrollPhase::momentumChanged)) {
                current.displacement = addDeltas(current.displacement, entry.displacement);
                current.vertical = addDeltas(current.vertical, entry.vertical);
                current.scrollTravelX = entry.scrollTravelX;
                current.scrollTravelY = entry.scrollTravelY;
                current.timestamp = entry.timestamp;
                return;
            }
        }
        entries_[++sequence_ % entries_.size()] = entry;
    }

    static int64_t magnitude(int32_t value)
    {
        return value < 0 ? -static_cast<int64_t>(value) : value;
    }

    static bool horizontalDominates(int32_t horizontal, int32_t vertical)
    {
        return horizontal != 0 && 2 * magnitude(horizontal) >= 3 * magnitude(vertical);
    }

    static uint64_t commitDirection(Command command)
    {
        switch (command) {
        case Command::swipeLeft: return 1;
        case Command::swipeRight: return 2;
        case Command::swipeUp: return 3;
        case Command::swipeDown: return 4;
        default: return 0;
        }
    }

    static int32_t addDeltas(int32_t first, int32_t second)
    {
        const auto sum = static_cast<int64_t>(first) + second;
        if (sum > INT32_MAX) {
            return INT32_MAX;
        }
        if (sum < INT32_MIN) {
            return INT32_MIN;
        }
        return static_cast<int32_t>(sum);
    }

    void writeScroll(ScrollPhase phase, int32_t horizontal, int32_t vertical, uint64_t timestamp,
                     bool nativeAcceleration = true, int32_t travelX = 0, int32_t travelY = 0)
    {
        Entry entry{};
        // Scroll records do not use swipe generations. One marks preaccelerated wheel lines.
        entry.generation = nativeAcceleration ? 0 : 1;
        entry.displacement = horizontal;
        entry.timestamp = timestamp;
        entry.scrollPhase = phase;
        entry.vertical = vertical;
        entry.scrollTravelX = travelX;
        entry.scrollTravelY = travelY;
        write(entry);
    }

    void writeSwipe(uint64_t generation, const ContinuousSwipe& gesture, uint64_t timestamp,
                    uint64_t direction)
    {
        Entry entry{};
        entry.generation = generation;
        entry.phase = gesture.phase;
        entry.displacement = gesture.displacement;
        entry.timestamp = timestamp;
        entry.commit = direction;
        entry.axis = gesture.axis;
        write(entry);
    }

    void writePinch(const PinchGesture& gesture, uint64_t timestamp)
    {
        Entry entry{};
        entry.displacement = gesture.ratio;
        entry.timestamp = timestamp;
        entry.pinchPhase = gesture.phase;
        write(entry);
    }

    void cancelPinch(uint64_t timestamp)
    {
        if (pinchActive_) {
            writePinch({PinchPhase::cancelled, pinchRatio_}, timestamp);
            pinchActive_ = false;
        }
    }

    void writeFourFinger(const FourFingerGesture& gesture, uint64_t timestamp)
    {
        Entry entry{};
        entry.displacement = gesture.displacement;
        entry.timestamp = timestamp;
        entry.fourFingerPhase = gesture.phase;
        entry.commit = gesture.commit ? 1 : 0;
        write(entry);
    }

    void cancelFourFinger(uint64_t timestamp)
    {
        if (fourFingerActive_) {
            writeFourFinger({SwipeGesturePhase::cancelled, fourFingerDisplacement_, false}, timestamp);
            fourFingerActive_ = false;
        }
    }

    void cancelScroll(uint64_t timestamp)
    {
        if (scrollStage_ == ScrollPhase::began) {
            writeScroll(ScrollPhase::cancelled, 0, 0, timestamp);
        } else if (scrollStage_ == ScrollPhase::momentumBegan) {
            writeScroll(ScrollPhase::momentumEnded, 0, 0, timestamp);
        }
        scrollStage_ = ScrollPhase::none;
    }

    IOLock* lock_;
    bool available_ = false;
    bool notificationCenterVisible_ = false;
    const void* owner_ = nullptr;
    const void* capturedOwner_ = nullptr;
    uint64_t lastPoll_ = 0;
    uint64_t generation_ = 0;
    uint64_t capturedGeneration_ = 0;
    bool capturedUntilRelease_ = false;
    SwipeAxis capturedAxis_ = SwipeAxis::horizontal;
    bool verticalEnabled_ = false;
    bool pinchEnabled_ = false;
    bool pinchActive_ = false;
    int32_t pinchRatio_ = neutralPinchRatio;
    bool fourFingerEnabled_ = false;
    bool fourFingerActive_ = false;
    int32_t fourFingerDisplacement_ = 0;
    bool scrollForwardingEnabled_ = false;
    ScrollPhase scrollStage_ = ScrollPhase::none;
    uint64_t sequence_ = 0;
    uint64_t readSequence_ = 0;
    uint64_t settingsRevision_ = 0;
    uint64_t reinitializationSequence_ = 0;
    uint64_t reinitializationPending_ = 0;
    uint64_t reinitializationAllowedAfter_ = 0;
    bool debugReports_ = false;
    DriverSettings settings_{};
    std::array<Entry, 32> entries_{};
    std::array<Pending, 4> pending_{};
};

} // namespace protoarc
