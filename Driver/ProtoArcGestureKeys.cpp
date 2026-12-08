#include "ProtoArcGestureKeys.h"

#include "GestureEngine.hpp"
#include "ProtoArcDriver.h"

#include <DriverKit/IOBufferMemoryDescriptor.h>
#include <DriverKit/OSBoolean.h>
#include <DriverKit/OSData.h>
#include <DriverKit/OSDictionary.h>
#include <DriverKit/OSSharedPtr.h>
#include <DriverKit/OSString.h>
#include <HIDDriverKit/IOHIDDeviceKeys.h>
#include <HIDDriverKit/IOHIDUsageTables.h>

namespace {

constexpr uint8_t kControl = 1U << 0;
constexpr uint8_t kRight = 1U << 1;
constexpr uint8_t kLeft = 1U << 2;
constexpr uint8_t kDown = 1U << 3;
constexpr uint8_t kUp = 1U << 4;

// Each supported key occupies one bit in the single-byte input report.
// The descriptor has no character, function-key, or vendor-defined outputs.
constexpr uint8_t kReportDescriptor[] = {
    0x05, kHIDPage_GenericDesktop,
    0x09, kHIDUsage_GD_Keyboard,
    0xa1, 0x01,
    0x05, kHIDPage_KeyboardOrKeypad,
    0x09, kHIDUsage_KeyboardLeftControl,
    0x09, kHIDUsage_KeyboardRightArrow,
    0x09, kHIDUsage_KeyboardLeftArrow,
    0x09, kHIDUsage_KeyboardDownArrow,
    0x09, kHIDUsage_KeyboardUpArrow,
    0x15, 0x00,
    0x25, 0x01,
    0x75, 0x01,
    0x95, 0x05,
    0x81, 0x02,
    0x95, 0x03,
    0x81, 0x03,
    0xc0,
};

struct Chord {
    uint8_t modifier;
    uint8_t key;
};

Chord chordFor(protoarc::Command command)
{
    switch (command) {
    case protoarc::Command::swipeLeft: return {kControl, kRight};
    case protoarc::Command::swipeRight: return {kControl, kLeft};
    case protoarc::Command::swipeUp: return {kControl, kUp};
    case protoarc::Command::swipeDown: return {kControl, kDown};
    case protoarc::Command::none: return {};
    }
    return {};
}

} // namespace

bool ProtoArcGestureKeys::handleStart(IOService *provider)
{
    return OSDynamicCast(ProtoArcDriver, provider) && super::handleStart(provider);
}

OSDictionary *ProtoArcGestureKeys::newDeviceDescription()
{
    OSSharedPtr<OSDictionary> description(OSDictionary::withCapacity(4), OSNoRetain);
    const OSSharedPtr<OSString> product(
        OSString::withCString("ProtoArc T1 Plus Gesture Shortcuts"), OSNoRetain);
    const OSSharedPtr<OSString> transport(OSString::withCString("Virtual"), OSNoRetain);
    if (!description || !product || !transport ||
        !description->setObject(kIOHIDProductKey, product.get()) ||
        !description->setObject(kIOHIDTransportKey, transport.get()) ||
        !description->setObject("RegisterService", kOSBooleanTrue) ||
        !description->setObject("HIDDefaultBehavior", kOSBooleanTrue)) {
        return nullptr;
    }
    return description.detach();
}

OSData *ProtoArcGestureKeys::newReportDescriptor()
{
    return OSData::withBytes(kReportDescriptor, sizeof(kReportDescriptor));
}

kern_return_t ProtoArcGestureKeys::sendReport(uint64_t timestamp, uint8_t buttons)
{
    IOBufferMemoryDescriptor *buffer = nullptr;
    auto result = IOBufferMemoryDescriptor::Create(kIOMemoryDirectionInOut, 1, 0, &buffer);
    if (result != kIOReturnSuccess) {
        return result;
    }
    const OSSharedPtr<IOBufferMemoryDescriptor> report(buffer, OSNoRetain);
    result = report->SetLength(1);
    if (result != kIOReturnSuccess) {
        return result;
    }
    IOAddressSegment bytes{};
    result = report->GetAddressRange(&bytes);
    if (result != kIOReturnSuccess) {
        return result;
    }
    if (bytes.address == 0 || bytes.length < 1) {
        return kIOReturnUnderrun;
    }
    *reinterpret_cast<uint8_t *>(bytes.address) = buttons;
    return handleReport(timestamp, report.get(), 1, kIOHIDReportTypeInput, 0);
}

kern_return_t ProtoArcGestureKeys::releaseKeys(uint64_t timestamp)
{
    return sendReport(timestamp, 0);
}

kern_return_t ProtoArcGestureKeys::sendGesture(uint64_t timestamp, uint8_t command)
{
    const auto chord = chordFor(static_cast<protoarc::Command>(command));
    if (!chord.key) {
        return kIOReturnBadArgument;
    }

    // Keep press/release ordering independent of the HID parser's field traversal.
    const uint8_t reports[] = {
        chord.modifier, static_cast<uint8_t>(chord.modifier | chord.key), chord.modifier,
    };
    auto result = kIOReturnSuccess;
    for (const auto report : reports) {
        result = sendReport(timestamp, report);
        if (result != kIOReturnSuccess) {
            break;
        }
    }
    const auto released = releaseKeys(timestamp);
    return result != kIOReturnSuccess ? result : released;
}
