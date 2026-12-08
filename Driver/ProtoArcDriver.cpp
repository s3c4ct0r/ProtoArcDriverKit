#include "ProtoArcDriver.h"
#include "GestureEngine.hpp"
#include "ProtoArcGestureKeys.h"
#include "ProtoArcSpacesClient.h"
#include "SpacesGestureStream.hpp"
#include "TouchReportAssembler.hpp"

#include <DriverKit/IOBufferMemoryDescriptor.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IOTimerDispatchSource.h>
#include <DriverKit/OSBoolean.h>
#include <DriverKit/OSData.h>
#include <DriverKit/OSDictionary.h>
#include <DriverKit/OSSharedPtr.h>
#include <DriverKit/OSString.h>
#include <HIDDriverKit/IOHIDEventServiceKeys.h>
#include <algorithm>
#include <new>
#include <os/log.h>
#include <time.h>

namespace {

constexpr uint32_t kMouseReport = 1;
constexpr uint32_t kTouchReport = 2;
constexpr uint32_t kModeReport = 4;
constexpr uint32_t kSelectiveReport = 5;
constexpr uint8_t kMouseMode = 0;
constexpr uint8_t kTouchMode = 3;
constexpr uint8_t kEnableSurfaceAndButton = 3;
constexpr uint8_t kUnknownFeatureValue = 0xff;
constexpr uint32_t kFeatureSize = 2;
constexpr uint64_t kMomentumIntervalNs = 16'666'667;
constexpr uint64_t kMomentumLeewayNs = 1'000'000;
constexpr char kGestureKeysProperty[] = "GestureKeysProperties";
constexpr char kSpacesClientProperty[] = "SpacesClientProperties";
constexpr char kInputStateProperty[] = "ProtoArcInputState";

enum InputState : uint8_t {
    kUnknownInputState,
    kAwaitingTouch,
    kInputReady,
    kInputModeError,
    kReinitializingInput,
};

class TouchReportLog {
public:
    void observe(bool enabled, bool valid, const protoarc::Output& output, uint64_t now)
    {
        if (!enabled) {
            lastLoggedTime_ = 0;
            return;
        }
        const int state = output.rawContactCount | (output.confidentContactCount << 8) |
            (output.activeContactCount << 12) | (output.rawButtonDown << 16) |
            (output.rejectedContact << 17) | (valid << 18) |
            static_cast<int>((output.buttons & 7U) << 19);
        if (lastLoggedTime_ != 0 && (now - lastLoggedTime_ < 250'000'000 ||
            (state == lastLoggedState_ && now - lastLoggedTime_ < 1'000'000'000))) {
            return;
        }
        lastLoggedTime_ = now;
        lastLoggedState_ = state;
        os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: debug touch report raw=%u confident=%u active=%u button=%u outputButtons=%u rejected=%u valid=%u",
               static_cast<unsigned>(output.rawContactCount), static_cast<unsigned>(output.confidentContactCount),
               static_cast<unsigned>(output.activeContactCount), static_cast<unsigned>(output.rawButtonDown),
               static_cast<unsigned>(output.buttons),
               static_cast<unsigned>(output.rejectedContact), static_cast<unsigned>(valid));
    }

    void observePair(bool enabled, const protoarc::GestureEngine& engine)
    {
        if (!enabled || !engine.activeSettings().notificationCenter) {
            lastPair_ = {};
            return;
        }
        const auto pair = engine.pairDebugState();
        if (pair.started != 0 && (pair.started != lastPair_.started || pair.mode != lastPair_.mode ||
                                  pair.notificationOrigin != lastPair_.notificationOrigin)) {
            os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: debug pair mode=%u edge=%u nearMM=%d farMM=%d leftMM=%d bothLeft=%u",
                   static_cast<unsigned>(pair.mode), static_cast<unsigned>(pair.notificationOrigin),
                   static_cast<int>(pair.nearEdgeMM), static_cast<int>(pair.farEdgeMM), static_cast<int>(pair.leftMM),
                   static_cast<unsigned>(pair.notificationMovingLeft));
        }
        lastPair_ = pair;
    }

private:
    uint64_t lastLoggedTime_ = 0;
    int lastLoggedState_ = 0;
    protoarc::PairDebugState lastPair_{};
};

struct FeatureBuffer {
    OSSharedPtr<IOBufferMemoryDescriptor> descriptor;
    uint8_t *bytes = nullptr;

    kern_return_t prepare(uint32_t reportID, uint8_t value)
    {
        IOBufferMemoryDescriptor *buffer = nullptr;
        auto result = IOBufferMemoryDescriptor::Create(
            kIOMemoryDirectionInOut, kFeatureSize, 0, &buffer);
        if (result != kIOReturnSuccess) {
            return result;
        }

        descriptor.reset(buffer, OSNoRetain);
        result = descriptor->SetLength(kFeatureSize);
        if (result != kIOReturnSuccess) {
            return result;
        }

        IOAddressSegment range{};
        result = descriptor->GetAddressRange(&range);
        if (result != kIOReturnSuccess) {
            return result;
        }
        if (range.address == 0 || range.length < kFeatureSize) {
            return kIOReturnUnderrun;
        }

        bytes = reinterpret_cast<uint8_t *>(range.address);
        bytes[0] = static_cast<uint8_t>(reportID);
        bytes[1] = value;
        return kIOReturnSuccess;
    }
};

uint8_t readFeature(IOHIDInterface &interface, uint32_t reportID)
{
    FeatureBuffer report;
    const auto result = report.prepare(reportID, kUnknownFeatureValue);
    if (result != kIOReturnSuccess) {
        return kUnknownFeatureValue;
    }

    const auto read = interface.GetReport(report.descriptor.get(), kIOHIDReportTypeFeature, reportID);
    if (read != kIOReturnSuccess || report.bytes[0] != reportID) {
        return kUnknownFeatureValue;
    }
    return report.bytes[1];
}

kern_return_t writeFeature(IOHIDInterface &interface, uint32_t reportID, uint8_t value)
{
    FeatureBuffer report;
    const auto result = report.prepare(reportID, value);
    if (result != kIOReturnSuccess) {
        return result;
    }
    return interface.SetReport(report.descriptor.get(), kIOHIDReportTypeFeature, reportID);
}

IOFixed toFixed(int32_t value)
{
    // IOFixed is a signed 16.16 value. Multiplication avoids a signed left shift.
    constexpr int32_t kMinimum = -32768;
    constexpr int32_t kMaximum = 32767;
    constexpr int32_t kScale = 65536;
    if (value < kMinimum) {
        value = kMinimum;
    }
    if (value > kMaximum) {
        value = kMaximum;
    }
    return value * kScale;
}

uint64_t toNanoseconds(uint64_t ticks, const mach_timebase_info_data_t &timebase)
{
    // Scale quotient and remainder separately to avoid multiplying an entire uptime by numer.
    return (ticks / timebase.denom) * timebase.numer +
        ((ticks % timebase.denom) * timebase.numer) / timebase.denom;
}

int32_t mouseDelta(uint8_t byte)
{
    return byte < 128 ? byte : static_cast<int32_t>(byte) - 256;
}

} // namespace

struct ProtoArcDriver_IVars {
    // The superclass maintains the open provider session through Stop.
    IOHIDInterface *interface = nullptr;
    protoarc::TouchReportAssembler touchReports;
    protoarc::GestureEngine engine{};
    protoarc::SpacesGestureStream spaces;
    protoarc::DriverSettings pendingSettings{};
    protoarc::DriverSettings settings{};
    uint64_t settingsRevision = 0;
    uint64_t touchDeadline = 0;
    uint64_t timerDeadline = 0;
    mach_timebase_info_data_t timebase{1, 1};
    OSSharedPtr<IOTimerDispatchSource> momentumTimer;
    OSSharedPtr<ProtoArcGestureKeys> gestureKeys;
    TouchReportLog touchReportLog;
    uint32_t buttons = 0;
    uint32_t loggedCommands = 0;
    uint8_t priorMode = kMouseMode;
    uint8_t priorSelective = kUnknownFeatureValue;
    uint8_t inputState = kUnknownInputState;
    bool restoreMode = false;
    bool restoreSelective = false;
    bool active = false;
    bool sawTouchReport = false;
    bool loggedHybridFrame = false;
    bool loggedTwoContacts = false;
    bool loggedRejectedMultipleContacts = false;
    bool loggedAllContactsReleased = false;
    bool hadContacts = false;
    bool rawButtonDown = false;
    bool loggedButtonDown = false;
    bool loggedButtonUp = false;
    bool loggedMouseButtonsInTouchMode = false;
    bool loggedPointer = false;
    bool loggedPointerButtonDown = false;
    bool loggedPointerButtonUp = false;
    bool loggedTap = false;
    bool loggedScroll = false;
    bool loggedMomentum = false;
    bool momentumScrollStarted = false;
    bool loggedPageScroll = false;
    bool loggedPinch = false;
    bool loggedFourFinger = false;
    uint8_t fourFingerAcquisitionLogs = 0;
    uint8_t fourFingerTerminalLogs = 0;
    uint8_t rawFourFingerState = 0;
    bool timerArmed = false;
    bool needKeyRelease = false;
};

bool ProtoArcDriver::init()
{
    if (!super::init()) {
        return false;
    }

    auto *memory = IONew(ProtoArcDriver_IVars, 1);
    ivars = memory ? new (memory) ProtoArcDriver_IVars{} : nullptr;
    return ivars != nullptr;
}

void ProtoArcDriver::free()
{
    if (ivars) {
        ivars->~ProtoArcDriver_IVars();
        IOSafeDeleteNULL(ivars, ProtoArcDriver_IVars, 1);
    }
    super::free();
}

bool ProtoArcDriver::handleStart(IOService *provider)
{
    ivars->interface = OSDynamicCast(IOHIDInterface, provider);
    if (!ivars->interface || !super::handleStart(provider)) {
        return false;
    }
    if (mach_timebase_info(&ivars->timebase) != KERN_SUCCESS || ivars->timebase.denom == 0) {
        return false;
    }

    // Use the Trackpad slider for the touch surface's pointer motion.
    const OSSharedPtr<OSString> accelerationType(
        OSString::withCString(kIOHIDTrackpadAccelerationType), OSNoRetain);
    const OSSharedPtr<OSDictionary> properties(OSDictionary::withCapacity(2), OSNoRetain);
    return properties && accelerationType &&
        properties->setObject(kIOHIDEventDriverHandlesReport, kOSBooleanTrue) &&
        properties->setObject(kIOHIDPointerAccelerationTypeKey, accelerationType.get()) &&
        SetProperties(properties.get()) == kIOReturnSuccess;
}

kern_return_t IMPL(ProtoArcDriver, Start)
{
    const auto started = Start(provider, SUPERDISPATCH);
    if (started != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: Start failed (0x%08x)", started);
        Stop(provider, SUPERDISPATCH);
        return started;
    }

    auto &interface = *ivars->interface;
    const auto timerResult = initializeMomentumTimer();
    if (timerResult != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: could not initialize momentum timer (0x%08x)",
               static_cast<unsigned>(timerResult));
    }
    const auto oldMode = readFeature(interface, kModeReport);
    if (oldMode == kMouseMode || oldMode == kTouchMode) {
        ivars->priorMode = oldMode;
    }

    // Firmware defaults to reporting both controls. Preserve selective reporting when it can be read.
    const auto oldSelective = readFeature(interface, kSelectiveReport);
    if (oldSelective <= kEnableSurfaceAndButton) {
        ivars->priorSelective = oldSelective;
    }
    auto selectiveResult = kIOReturnSuccess;
    if (oldSelective < kEnableSurfaceAndButton) {
        selectiveResult = writeFeature(interface, kSelectiveReport, kEnableSurfaceAndButton);
        ivars->restoreSelective = selectiveResult == kIOReturnSuccess;
    }

    const auto modeResult = writeFeature(interface, kModeReport, kTouchMode);
    os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: feature reads mode=%u selective=%u (255 means unavailable)",
           static_cast<unsigned>(oldMode), static_cast<unsigned>(oldSelective));
    ivars->restoreMode = modeResult == kIOReturnSuccess && ivars->priorMode != kTouchMode;
    ivars->touchReports.reset();
    ivars->active = true;
    ivars->spaces.setAvailable(timerResult == kIOReturnSuccess);
    if (modeResult == kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: requested multitouch mode");
    } else {
        os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: mode report failed (0x%08x)", modeResult);
    }
    const bool configured = modeResult == kIOReturnSuccess && selectiveResult == kIOReturnSuccess;
    publishInputState(configured ? kAwaitingTouch : kInputModeError);

    RegisterService();
    const auto gestureResult = initializeGestureDevice();
    os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: gesture keyboard creation result=0x%08x",
           static_cast<unsigned>(gestureResult));
    return kIOReturnSuccess;
}

kern_return_t IMPL(ProtoArcDriver, Stop)
{
    ivars->active = false;
    const auto timestamp = mach_absolute_time();
    const auto nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const auto eventNs = toNanoseconds(timestamp, ivars->timebase);
    ivars->spaces.routePinch(ivars->engine.cancelPinch(), eventNs, nowNs);
    ivars->spaces.routeFourFinger(ivars->engine.cancelFourFingerGesture(), eventNs, nowNs);
    const auto auxiliary = ivars->engine.cancelAuxiliaryGesture();
    ivars->spaces.routeAuxiliary(static_cast<uint8_t>(auxiliary.kind), auxiliary.value, eventNs, nowNs);
    sendScroll(timestamp, 0, 0, static_cast<uint8_t>(ivars->engine.clearDirectScroll()), true);
    endScrollMomentum(timestamp);
    ivars->spaces.setAvailable(false);
    if (ivars->buttons) {
        dispatchRelativePointerEvent(mach_absolute_time(), 0, 0, 0, 0, false);
        ivars->buttons = 0;
    }
    if (ivars->gestureKeys) {
        ivars->gestureKeys->releaseKeys(mach_absolute_time());
        ivars->gestureKeys->Terminate(0);
        ivars->gestureKeys.reset();
    }
    ivars->engine.reset();

    if (ivars->restoreMode && ivars->interface) {
        const auto result = writeFeature(*ivars->interface, kModeReport, ivars->priorMode);
        os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: restored input mode (0x%08x)", result);
    }
    if (ivars->restoreSelective && ivars->interface) {
        const auto result =
            writeFeature(*ivars->interface, kSelectiveReport, ivars->priorSelective);
        os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: restored selective reporting (0x%08x)", result);
    }
    ivars->interface = nullptr;
    ivars->restoreMode = false;
    ivars->restoreSelective = false;
    ivars->sawTouchReport = false;
    ivars->touchReports.reset();
    ivars->inputState = kUnknownInputState;
    ivars->timerArmed = false;
    if (ivars->momentumTimer) {
        retain();
        provider->retain();
        const auto cancelled = ivars->momentumTimer->Cancel(^{
            const auto stopped = Stop(provider, SUPERDISPATCH);
            if (stopped != kIOReturnSuccess) {
                os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: Stop failed (0x%08x)",
                       static_cast<unsigned>(stopped));
            }
            provider->release();
            release();
        });
        if (cancelled == kIOReturnSuccess) {
            return kIOReturnSuccess;
        }
        provider->release();
        release();
    }
    return Stop(provider, SUPERDISPATCH);
}

kern_return_t IMPL(ProtoArcDriver, NewUserClient)
{
    if (type != 0 || !userClient) {
        return kIOReturnBadArgument;
    }
    *userClient = nullptr;
    IOService* created = nullptr;
    const auto result = Create(this, kSpacesClientProperty, &created);
    if (result != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: Spaces client creation result=0x%08x",
               static_cast<unsigned>(result));
        return result;
    }
    auto* client = OSDynamicCast(ProtoArcSpacesClient, created);
    if (!client) {
        created->Terminate(0);
        created->release();
        return kIOReturnUnsupported;
    }
    *userClient = client;
    return kIOReturnSuccess;
}

kern_return_t ProtoArcDriver::connectSpacesClient(const IOUserClient* client)
{
    const auto result = ivars->spaces.connect(client);
    if (result == kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: Spaces helper connected");
    }
    return result;
}

void ProtoArcDriver::disconnectSpacesClient(const IOUserClient* client)
{
    ivars->spaces.disconnect(client);
}

kern_return_t ProtoArcDriver::pollSpacesGesture(const IOUserClient* client, uint64_t after,
                                               uint64_t* scalars, bool includeScrollTravel,
                                               bool notificationCenterVisible)
{
    return ivars->spaces.poll(client, after, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), scalars,
                             includeScrollTravel, notificationCenterVisible);
}

kern_return_t ProtoArcDriver::acknowledgeSpacesGesture(const IOUserClient* client, uint64_t generation,
                                                      bool handled)
{
    return ivars->spaces.acknowledge(client, generation, handled,
                                     clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
}

kern_return_t ProtoArcDriver::enablePageScroll(const IOUserClient* client, bool enabled)
{
    return ivars->spaces.enableScroll(client, enabled, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
}

kern_return_t ProtoArcDriver::enableVerticalSwipe(const IOUserClient* client, bool enabled)
{
    return ivars->spaces.enableVertical(client, enabled, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
}

kern_return_t ProtoArcDriver::enablePinch(const IOUserClient* client, bool enabled)
{
    return ivars->spaces.enablePinch(client, enabled, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
}

kern_return_t ProtoArcDriver::enableFourFinger(const IOUserClient* client, bool enabled)
{
    return ivars->spaces.enableFourFinger(client, enabled, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
}

kern_return_t ProtoArcDriver::setGestureSettings(const IOUserClient* client, const OSData* data)
{
    protoarc::DriverSettings settings{};
    if (!data || !protoarc::decodeDriverSettings(data->getBytesNoCopy(), data->getLength(), settings)) {
        return kIOReturnBadArgument;
    }
    return ivars->spaces.setSettings(client, settings);
}

kern_return_t ProtoArcDriver::requestInputReinitialization(const IOUserClient* client)
{
    IODispatchQueue* copiedQueue = nullptr;
    const auto copyResult = CopyDispatchQueue(kIOServiceDefaultQueueName, &copiedQueue);
    if (copyResult != kIOReturnSuccess) {
        return copyResult;
    }
    const OSSharedPtr<IODispatchQueue> queue(copiedQueue, OSNoRetain);
    uint64_t request = 0;
    const auto accepted = ivars->spaces.requestReinitialization(
        client, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), request);
    if (accepted != kIOReturnSuccess) {
        return accepted;
    }
    retain();
    queue->DispatchAsync(^{
        // The authorized request belongs to this provider, even if a temporary
        // settings connection closes before the driver queue services it.
        if (ivars->active && ivars->interface && ivars->spaces.reinitializationPending(request)) {
            reinitializeInput();
        }
        ivars->spaces.finishReinitialization(request);
        release();
    });
    return kIOReturnSuccess;
}

kern_return_t ProtoArcDriver::enableDebugReports(const IOUserClient* client, bool enabled)
{
    return ivars->spaces.enableDebugReports(client, enabled);
}

void ProtoArcDriver::publishInputState(uint8_t state)
{
    if (ivars->inputState == state) {
        return;
    }
    const char* name = nullptr;
    switch (state) {
    case kAwaitingTouch: name = "awaitingTouch"; break;
    case kInputReady: name = "ready"; break;
    case kInputModeError: name = "modeError"; break;
    case kReinitializingInput: name = "reinitializing"; break;
    default: return;
    }
    ivars->inputState = state;
    const OSSharedPtr<OSDictionary> properties(OSDictionary::withCapacity(1), OSNoRetain);
    const OSSharedPtr<OSString> value(OSString::withCString(name), OSNoRetain);
    if (!properties || !value || !properties->setObject(kInputStateProperty, value.get())) {
        return;
    }
    const auto result = SetProperties(properties.get(), SUPERDISPATCH);
    if (result != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: could not publish input state (0x%08x)", result);
    }
}

void ProtoArcDriver::reinitializeInput()
{
    publishInputState(kReinitializingInput);
    ivars->spaces.clearPendingShortcuts();
    const auto timestamp = mach_absolute_time();
    const auto nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    cancelActiveInput(timestamp, nowNs);
    endScrollMomentum(timestamp);
    if (ivars->gestureKeys) {
        ivars->needKeyRelease = ivars->gestureKeys->releaseKeys(timestamp) != kIOReturnSuccess;
    }
    ivars->sawTouchReport = false;
    ivars->touchReports.reset();

    auto& interface = *ivars->interface;
    auto selectiveResult = kIOReturnSuccess;
    if (readFeature(interface, kSelectiveReport) < kEnableSurfaceAndButton) {
        selectiveResult = writeFeature(interface, kSelectiveReport, kEnableSurfaceAndButton);
        if (selectiveResult == kIOReturnSuccess && ivars->priorSelective < kEnableSurfaceAndButton) {
            ivars->restoreSelective = true;
        }
    }
    const auto modeResult = writeFeature(interface, kModeReport, kTouchMode);
    if (modeResult == kIOReturnSuccess && ivars->priorMode != kTouchMode) {
        ivars->restoreMode = true;
    }
    const bool configured = modeResult == kIOReturnSuccess && selectiveResult == kIOReturnSuccess;
    publishInputState(configured ? kAwaitingTouch : kInputModeError);
    os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: reapplied multitouch mode result=0x%08x selective=0x%08x",
           modeResult, selectiveResult);
}

kern_return_t ProtoArcDriver::initializeGestureDevice()
{
    IOService *createdService = nullptr;
    const auto result = Create(this, kGestureKeysProperty, &createdService);
    if (result != kIOReturnSuccess) {
        return result;
    }
    const OSSharedPtr<IOService> service(createdService, OSNoRetain);
    auto *keyboard = OSDynamicCast(ProtoArcGestureKeys, service.get());
    if (!keyboard) {
        service->Terminate(0);
        return kIOReturnUnsupported;
    }
    ivars->gestureKeys.reset(keyboard, OSRetain);
    return kIOReturnSuccess;
}

kern_return_t ProtoArcDriver::initializeMomentumTimer()
{
    IODispatchQueue *copiedQueue = nullptr;
    auto result = CopyDispatchQueue(kIOServiceDefaultQueueName, &copiedQueue);
    if (result != kIOReturnSuccess) {
        return result;
    }
    const OSSharedPtr<IODispatchQueue> queue(copiedQueue, OSNoRetain);

    IOTimerDispatchSource *createdTimer = nullptr;
    result = IOTimerDispatchSource::Create(queue.get(), &createdTimer);
    if (result != kIOReturnSuccess) {
        return result;
    }
    const OSSharedPtr<IOTimerDispatchSource> timer(createdTimer, OSNoRetain);

    OSAction *createdAction = nullptr;
    result = CreateActionMomentumTimerOccurred(0, &createdAction);
    if (result == kIOReturnSuccess) {
        const OSSharedPtr<OSAction> action(createdAction, OSNoRetain);
        result = timer->SetHandler(action.get());
        if (result == kIOReturnSuccess) {
            result = timer->SetEnable(true);
        }
    }
    if (result == kIOReturnSuccess) {
        ivars->momentumTimer = timer;
    } else {
        timer->Cancel(nullptr);
    }
    return result;
}

void ProtoArcDriver::scheduleMomentumTick(uint64_t nowNs)
{
    if (!ivars->momentumTimer) {
        return;
    }
    uint64_t deadline = ivars->touchDeadline;
    if (ivars->engine.momentumActive() || ivars->engine.auxiliaryPending() || ivars->spaces.fallbackPending()) {
        const auto nextTick = nowNs + kMomentumIntervalNs;
        deadline = deadline != 0 ? std::min(deadline, nextTick) : nextTick;
    }
    if (!deadline || (ivars->timerArmed && ivars->timerDeadline <= deadline)) {
        return;
    }
    const auto result = ivars->momentumTimer->WakeAtTime(kIOTimerClockUptimeRaw,
                                                       deadline,
                                                       kMomentumLeewayNs);
    ivars->timerArmed = result == kIOReturnSuccess;
    ivars->timerDeadline = ivars->timerArmed ? deadline : 0;
    if (!ivars->timerArmed) {
        os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: could not schedule input timer (0x%08x)",
               static_cast<unsigned>(result));
        const auto timestamp = mach_absolute_time();
        endScrollMomentum(timestamp);
        for (auto command = ivars->spaces.takeFallback(UINT64_MAX); command != protoarc::Command::none;
             command = ivars->spaces.takeFallback(UINT64_MAX)) {
            sendGestureShortcut(timestamp, static_cast<uint8_t>(command));
        }
    }
}

void ProtoArcDriver::cancelActiveInput(uint64_t timestamp, uint64_t nowNs)
{
    ivars->touchDeadline = 0;
    ivars->hadContacts = false;
    ivars->rawButtonDown = false;
    protoarc::Output output{};
    ivars->engine.expire(output);
    const auto eventNs = toNanoseconds(timestamp, ivars->timebase);
    ivars->spaces.route(output.swipe, eventNs, nowNs, false);
    ivars->spaces.routePinch(output.pinch, eventNs, nowNs);
    ivars->spaces.routeFourFinger(output.fourFinger, eventNs, nowNs);
    ivars->spaces.routeAuxiliary(static_cast<uint8_t>(output.auxiliary.kind), output.auxiliary.value, eventNs, nowNs);
    sendScroll(timestamp, 0, 0, static_cast<uint8_t>(output.scrollPhase), output.scrollUsesNativeAcceleration);
    if (ivars->buttons && dispatchRelativePointerEvent(timestamp, 0, 0, 0, 0, false) == kIOReturnSuccess) {
        ivars->buttons = 0;
    }
}

void IMPL(ProtoArcDriver, MomentumTimerOccurred)
{
    (void)action;
    (void)time;
    ivars->timerArmed = false;
    ivars->timerDeadline = 0;
    if (!ivars->active) {
        return;
    }
    const auto timestamp = mach_absolute_time();
    const auto nowNs = toNanoseconds(timestamp, ivars->timebase);
    const auto clockNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (ivars->touchDeadline != 0 && clockNs >= ivars->touchDeadline) {
        cancelActiveInput(timestamp, clockNs);
    }
    protoarc::Output output{};
    const auto session = ivars->spaces.auxiliaryState(clockNs);
    ivars->engine.setAuxiliaryAvailable(session.available);
    ivars->engine.setNotificationCenterVisible(session.notificationCenterVisible);
    ivars->engine.tick(nowNs, output);
    ivars->spaces.routeAuxiliary(static_cast<uint8_t>(output.auxiliary.kind), output.auxiliary.value, nowNs, clockNs);
    sendTap(timestamp, output.tapButton);
    if (output.scrollX || output.scrollY) {
        const auto phase = ivars->momentumScrollStarted
            ? protoarc::ScrollPhase::momentumChanged : protoarc::ScrollPhase::momentumBegan;
        ivars->momentumScrollStarted = true;
        sendScroll(timestamp, output.scrollX, output.scrollY, static_cast<uint8_t>(phase),
                   output.scrollUsesNativeAcceleration);
    }
    if (!ivars->engine.momentumActive()) {
        endScrollMomentum(timestamp);
    }
    const auto fallback = ivars->spaces.takeFallback(clockNs);
    if (fallback != protoarc::Command::none) {
        sendGestureShortcut(timestamp, static_cast<uint8_t>(fallback));
    }
    scheduleMomentumTick(clockNs);
}

void ProtoArcDriver::endScrollMomentum(uint64_t timestamp)
{
    if (ivars->momentumScrollStarted) {
        ivars->momentumScrollStarted = false;
        sendScroll(timestamp, 0, 0, static_cast<uint8_t>(protoarc::ScrollPhase::momentumEnded), true);
    }
}

void ProtoArcDriver::sendScroll(uint64_t timestamp, int32_t horizontal, int32_t vertical,
                               uint8_t phaseValue, bool nativeAcceleration, int32_t travelX, int32_t travelY)
{
    const auto phase = static_cast<protoarc::ScrollPhase>(phaseValue);
    if (phase != protoarc::ScrollPhase::none &&
        ivars->spaces.routeScroll(phase, horizontal, vertical, toNanoseconds(timestamp, ivars->timebase),
                                  clock_gettime_nsec_np(CLOCK_UPTIME_RAW), nativeAcceleration, travelX, travelY)) {
        if (!ivars->loggedPageScroll && phase == protoarc::ScrollPhase::began) {
            ivars->loggedPageScroll = true;
            os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: forwarded horizontal scroll to gesture helper");
        }
        return;
    }

    if (!horizontal && !vertical) {
        return;
    }
    constexpr int64_t fixedPerCount = 65536;
    constexpr int64_t scrollUnits = protoarc::GestureEngine::scrollUnitsPerLine;
    constexpr int64_t rawCounts = protoarc::GestureEngine::rawUnitsPerScrollLine;
    static_assert(fixedPerCount % scrollUnits == 0);
    const auto direction = ivars->settings.reverseScroll ? 1 : -1;
    auto wheelDelta = [direction, nativeAcceleration](int32_t units) {
        const auto lineFixed = static_cast<int64_t>(units) * direction * (fixedPerCount / scrollUnits);
        // The native accelerator reads HID counts. Custom deltas are already wheel lines.
        const auto fixed = nativeAcceleration ? protoarc::GestureEngine::normalizedHIDCounts(lineFixed * rawCounts)
                                              : lineFixed;
        return static_cast<IOFixed>(std::clamp(fixed,
            static_cast<int64_t>(INT32_MIN), static_cast<int64_t>(INT32_MAX)));
    };

    // The DriverKit scroll RPC uses legacy wheel order (vertical, horizontal).
    const auto result = dispatchRelativeScrollWheelEvent(
        timestamp, wheelDelta(vertical), wheelDelta(horizontal), 0, 0, nativeAcceleration);
    const bool inertial = phase == protoarc::ScrollPhase::momentumBegan ||
        phase == protoarc::ScrollPhase::momentumChanged;
    auto &logged = inertial ? ivars->loggedMomentum : ivars->loggedScroll;
    if (!logged) {
        logged = true;
        os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: scroll dispatch vertical=%u horizontal=%u inertia=%u result=0x%08x",
               static_cast<unsigned>(vertical != 0), static_cast<unsigned>(horizontal != 0),
               static_cast<unsigned>(inertial), static_cast<unsigned>(result));
    }
}

void ProtoArcDriver::sendGestureShortcut(uint64_t timestamp, uint8_t command)
{
    auto result = kIOReturnNotReady;
    if (ivars->gestureKeys) {
        if (ivars->needKeyRelease) {
            ivars->needKeyRelease = ivars->gestureKeys->releaseKeys(timestamp) != kIOReturnSuccess;
        }
        if (!ivars->needKeyRelease) {
            result = ivars->gestureKeys->sendGesture(timestamp, command);
            ivars->needKeyRelease = result != kIOReturnSuccess;
        }
    }
    const auto bit = 1U << command;
    if (!(ivars->loggedCommands & bit)) {
        ivars->loggedCommands |= bit;
        os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: gesture shortcut command=%u result=0x%08x",
               static_cast<unsigned>(command), static_cast<unsigned>(result));
    }
}

void ProtoArcDriver::handleReport(uint64_t timestamp,
                                  uint8_t *report,
                                  uint32_t reportLength,
                                  IOHIDReportType type,
                                  uint32_t reportID)
{
    if (!ivars->active || type != kIOHIDReportTypeInput || !report) {
        return;
    }

    protoarc::Output output{};
    protoarc::SpacesRouting spaces{};
    if (reportID == kTouchReport) {
        const auto nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const auto touchFrame = ivars->touchReports.accept(report, reportLength, nowNs);
        if (touchFrame.interrupted) {
            cancelActiveInput(timestamp, nowNs);
        }
        using FrameState = protoarc::TouchReportAssembler::State;
        if (touchFrame.state == FrameState::pending) {
            return;
        }
        const auto eventNs = toNanoseconds(timestamp, ivars->timebase);
        bool debugReports = false;
        if (ivars->spaces.readSettings(ivars->settingsRevision, ivars->pendingSettings, debugReports)) {
            ivars->engine.setSettings(ivars->pendingSettings.gestures);
        }
        if (!ivars->hadContacts && !ivars->rawButtonDown && !ivars->engine.momentumActive()) {
            ivars->settings = ivars->pendingSettings;
        }
        const auto session = ivars->spaces.auxiliaryState(nowNs);
        ivars->engine.setAuxiliaryAvailable(session.available);
        ivars->engine.setNotificationCenterVisible(session.notificationCenterVisible);
        const bool valid = ivars->engine.update(touchFrame.bytes, touchFrame.length, eventNs, output);
        if (valid && output.rawContactCount == 5 && !ivars->loggedHybridFrame) {
            ivars->loggedHybridFrame = true;
            os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: assembled a multitouch frame from Bluetooth reports");
        }
        ivars->touchReportLog.observe(debugReports, valid, output, nowNs);
        ivars->touchReportLog.observePair(debugReports, ivars->engine);
        if (valid) {
            ivars->touchDeadline = (output.activeContactCount || output.rawButtonDown)
                ? nowNs + static_cast<uint64_t>(ivars->engine.activeSettings().liftTimeout * 1'000'000'000) : 0;
        }
        spaces = ivars->spaces.route(output.swipe, eventNs, nowNs, valid && output.activeContactCount != 0);
        ivars->spaces.routeAuxiliary(static_cast<uint8_t>(output.auxiliary.kind), output.auxiliary.value, eventNs, nowNs);
        if (ivars->spaces.routePinch(output.pinch, eventNs, nowNs) &&
            !ivars->loggedPinch && output.pinch.phase == protoarc::PinchPhase::began) {
            ivars->loggedPinch = true;
            os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: forwarded pinch to gesture helper");
        }
        const uint8_t rawFourFingerState = output.rawContactCount != 4 ? 0 :
            (!valid || output.rejectedContact ? 3 : (output.activeContactCount == 4 ? 1 : 2));
        if (rawFourFingerState != 0 && rawFourFingerState != ivars->rawFourFingerState &&
            ivars->fourFingerAcquisitionLogs < 10) {
            ++ivars->fourFingerAcquisitionLogs;
            os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: four-contact report confident=%u rejected=%u valid=%u",
                   static_cast<unsigned>(output.activeContactCount),
                   static_cast<unsigned>(output.rejectedContact), static_cast<unsigned>(valid));
        }
        ivars->rawFourFingerState = rawFourFingerState;
        const bool forwardedFourFinger = ivars->spaces.routeFourFinger(output.fourFinger, eventNs, nowNs);
        const auto fourFingerPhase = output.fourFinger.phase;
        if (forwardedFourFinger && !ivars->loggedFourFinger && fourFingerPhase == protoarc::SwipeGesturePhase::began) {
            ivars->loggedFourFinger = true;
            os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: forwarded four-finger shape gesture to helper");
        }
        if ((fourFingerPhase == protoarc::SwipeGesturePhase::ended ||
             fourFingerPhase == protoarc::SwipeGesturePhase::cancelled) && ivars->fourFingerTerminalLogs < 8) {
            ++ivars->fourFingerTerminalLogs;
            os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: four-finger terminal phase=%u travel=%d commit=%u reason=%u forwarded=%u",
                   static_cast<unsigned>(fourFingerPhase), static_cast<int>(output.fourFinger.displacement),
                   static_cast<unsigned>(output.fourFinger.commit), static_cast<unsigned>(output.fourFinger.reason),
                   static_cast<unsigned>(forwardedFourFinger));
        }
        if (!ivars->engine.momentumActive()) {
            endScrollMomentum(timestamp);
        }
        if (!valid) {
            if (output.buttons != ivars->buttons &&
                dispatchRelativePointerEvent(timestamp, 0, 0, output.buttons, 0, false) == kIOReturnSuccess) {
                ivars->buttons = output.buttons;
            }
            sendScroll(timestamp, 0, 0, static_cast<uint8_t>(output.scrollPhase), true);
            scheduleMomentumTick(nowNs);
            return;
        }
        if (!ivars->sawTouchReport) {
            ivars->sawTouchReport = true;
            os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: received touch report (%u bytes)", reportLength);
        }
        if (output.confidentContactCount != 0) {
            publishInputState(kInputReady);
        }
        if (!ivars->loggedTwoContacts && output.activeContactCount >= 2) {
            ivars->loggedTwoContacts = true;
            os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: decoded two or more active contacts");
        }
        if (!ivars->loggedRejectedMultipleContacts && output.rawContactCount >= 2 &&
            output.activeContactCount < 2 && output.rejectedContact) {
            ivars->loggedRejectedMultipleContacts = true;
            os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: decoded fewer than two active contacts with rejected contact");
        }
        if (ivars->hadContacts && output.activeContactCount == 0 && !ivars->loggedAllContactsReleased) {
            ivars->loggedAllContactsReleased = true;
            os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: decoded all contacts released");
        }
        ivars->hadContacts = output.activeContactCount != 0;
        if (output.rawButtonDown != ivars->rawButtonDown) {
            auto &logged = output.rawButtonDown ? ivars->loggedButtonDown : ivars->loggedButtonUp;
            if (!logged) {
                logged = true;
                os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: decoded physical button down=%u",
                       static_cast<unsigned>(output.rawButtonDown));
            }
            ivars->rawButtonDown = output.rawButtonDown;
        }
    } else if (reportID == kMouseReport) {
        // The firmware's compatible Mouse collection can be active until mode changes.
        if (reportLength == 4 && report[0] == kMouseReport) {
            ++report;
            --reportLength;
        }
        if (reportLength != 3) {
            return;
        }
        output.buttons = report[0] & 3U;
        if (ivars->sawTouchReport) {
            if (output.buttons && !ivars->loggedMouseButtonsInTouchMode) {
                ivars->loggedMouseButtonsInTouchMode = true;
                os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: mouse report carried a button during touch mode");
            }
            return;
        }
        output.deltaX = toFixed(mouseDelta(report[1]));
        output.deltaY = toFixed(mouseDelta(report[2]));
    } else {
        return;
    }

    if (ivars->gestureKeys && ivars->needKeyRelease) {
        ivars->needKeyRelease = ivars->gestureKeys->releaseKeys(timestamp) != kIOReturnSuccess;
    }
    const bool moving = output.deltaX || output.deltaY;
    const bool buttonChanged = output.buttons != ivars->buttons;
    if (moving || buttonChanged) {
        const auto result =
            dispatchRelativePointerEvent(timestamp, output.deltaX, output.deltaY,
                                         output.buttons, 0, moving && output.pointerUsesNativeAcceleration);
        if (moving && !ivars->loggedPointer) {
            ivars->loggedPointer = true;
            os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: pointer dispatch result=0x%08x",
                   static_cast<unsigned>(result));
        }
        if (buttonChanged) {
            auto &logged = output.buttons ? ivars->loggedPointerButtonDown : ivars->loggedPointerButtonUp;
            if (!logged) {
                logged = true;
                os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: button dispatch mask=%u result=0x%08x",
                       output.buttons, static_cast<unsigned>(result));
            }
        }
        if (result == kIOReturnSuccess) {
            ivars->buttons = output.buttons;
        }
    }
    sendTap(timestamp, output.tapButton);
    sendScroll(timestamp, output.scrollX, output.scrollY, static_cast<uint8_t>(output.scrollPhase),
               output.scrollUsesNativeAcceleration, output.scrollTravelX, output.scrollTravelY);
    const bool directionalSwipe = output.command == protoarc::Command::swipeLeft ||
        output.command == protoarc::Command::swipeRight || output.command == protoarc::Command::swipeUp ||
        output.command == protoarc::Command::swipeDown;
    if (output.command != protoarc::Command::none && (!directionalSwipe || !spaces.suppressDirectionalShortcut)) {
        sendGestureShortcut(timestamp, static_cast<uint8_t>(output.command));
    }
    if (spaces.fallback != protoarc::Command::none) {
        sendGestureShortcut(timestamp, static_cast<uint8_t>(spaces.fallback));
    }
    scheduleMomentumTick(clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
}

void ProtoArcDriver::sendTap(uint64_t timestamp, uint32_t button)
{
    if (!button || ivars->buttons) {
        return;
    }
    const auto down = dispatchRelativePointerEvent(timestamp, 0, 0, button, 0, false);
    const auto up = dispatchRelativePointerEvent(timestamp, 0, 0, 0, 0, false);
    if (!ivars->loggedTap) {
        ivars->loggedTap = true;
        os_log(OS_LOG_DEFAULT, "ProtoArc T1 Plus: tap dispatch mask=%u down=0x%08x up=0x%08x",
               button, static_cast<unsigned>(down), static_cast<unsigned>(up));
    }
    if (down == kIOReturnSuccess && up != kIOReturnSuccess) {
        ivars->buttons = button;
    }
}
