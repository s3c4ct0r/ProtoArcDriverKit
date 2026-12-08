#include "ProtoArcSpacesClient.h"

#include "ProtoArcDriver.h"
#include "SpacesGestureStream.hpp"

#include <DriverKit/IOLib.h>
#include <DriverKit/OSSharedPtr.h>
#include <new>

struct ProtoArcSpacesClient_IVars {
    OSSharedPtr<ProtoArcDriver> driver;
};

bool ProtoArcSpacesClient::init()
{
    if (!super::init()) {
        return false;
    }
    auto* memory = IONew(ProtoArcSpacesClient_IVars, 1);
    ivars = memory ? new (memory) ProtoArcSpacesClient_IVars{} : nullptr;
    return ivars != nullptr;
}

void ProtoArcSpacesClient::free()
{
    if (ivars) {
        if (ivars->driver) {
            ivars->driver->disconnectSpacesClient(this);
        }
        ivars->~ProtoArcSpacesClient_IVars();
        IOSafeDeleteNULL(ivars, ProtoArcSpacesClient_IVars, 1);
    }
    super::free();
}

kern_return_t IMPL(ProtoArcSpacesClient, Start)
{
    auto* driver = OSDynamicCast(ProtoArcDriver, provider);
    if (!driver) {
        return kIOReturnUnsupported;
    }
    const auto started = Start(provider, SUPERDISPATCH);
    if (started != kIOReturnSuccess) {
        return started;
    }
    const auto connected = driver->connectSpacesClient(this);
    if (connected != kIOReturnSuccess) {
        Stop(provider, SUPERDISPATCH);
        return connected;
    }
    ivars->driver.reset(driver, OSRetain);
    return kIOReturnSuccess;
}

kern_return_t IMPL(ProtoArcSpacesClient, Stop)
{
    if (ivars->driver) {
        ivars->driver->disconnectSpacesClient(this);
        ivars->driver.reset();
    }
    return Stop(provider, SUPERDISPATCH);
}

kern_return_t ProtoArcSpacesClient::ExternalMethod(uint64_t selector,
                                                   IOUserClientMethodArguments* arguments,
                                                   const IOUserClientMethodDispatch*,
                                                   OSObject*, void*)
{
    if (!ivars->driver) {
        return kIOReturnNotOpen;
    }
    if (!arguments || arguments->completion || arguments->structureInputDescriptor ||
        arguments->structureOutputDescriptor || arguments->structureOutputMaximumSize != 0) {
        return kIOReturnBadArgument;
    }
    if (selector == protoarc::spacesSettingsSelector) {
        if (!arguments->structureInput || arguments->scalarInputCount != 0 ||
            arguments->scalarOutputCount != 0) {
            return kIOReturnBadArgument;
        }
        return ivars->driver->setGestureSettings(this, arguments->structureInput);
    }
    if (arguments->structureInput || !arguments->scalarInput) {
        return kIOReturnBadArgument;
    }
    if (selector == protoarc::spacesReinitializeSelector || selector == protoarc::spacesDebugSelector) {
        if (arguments->scalarInputCount != 1 || arguments->scalarOutputCount != 0) {
            return kIOReturnBadArgument;
        }
        const auto value = arguments->scalarInput[0];
        if (selector == protoarc::spacesReinitializeSelector) {
            return value == 0 ? ivars->driver->requestInputReinitialization(this) : kIOReturnBadArgument;
        }
        return value <= 1 ? ivars->driver->enableDebugReports(this, value != 0) : kIOReturnBadArgument;
    }
    if (selector == protoarc::spacesPollSelector || selector == protoarc::spacesPollWithTravelSelector ||
        selector == protoarc::spacesPollWithSessionStateSelector) {
        const bool includesSessionState = selector == protoarc::spacesPollWithSessionStateSelector;
        const bool includeTravel = selector != protoarc::spacesPollSelector;
        const auto count = includeTravel ? protoarc::spacesTravelFieldCount : protoarc::spacesFieldCount;
        if (arguments->scalarInputCount != (includesSessionState ? 2U : 1U) || !arguments->scalarOutput ||
            arguments->scalarOutputCount != count || (includesSessionState && arguments->scalarInput[1] > 1)) {
            return kIOReturnBadArgument;
        }
        return ivars->driver->pollSpacesGesture(this, arguments->scalarInput[0],
                                               arguments->scalarOutput, includeTravel,
                                               includesSessionState && arguments->scalarInput[1] != 0);
    }
    if (selector == protoarc::spacesAcknowledgeSelector) {
        if (arguments->scalarInputCount != 2 || arguments->scalarOutputCount != 0 ||
            arguments->scalarInput[1] > 1) {
            return kIOReturnBadArgument;
        }
        return ivars->driver->acknowledgeSpacesGesture(
            this, arguments->scalarInput[0], arguments->scalarInput[1] != 0);
    }
    if (selector == protoarc::spacesScrollSelector || selector == protoarc::spacesVerticalSelector ||
        selector == protoarc::spacesPinchSelector || selector == protoarc::spacesFourFingerSelector) {
        if (arguments->scalarInputCount != 1 || arguments->scalarOutputCount != 0 ||
            arguments->scalarInput[0] > 1) {
            return kIOReturnBadArgument;
        }
        const bool enabled = arguments->scalarInput[0] != 0;
        if (selector == protoarc::spacesScrollSelector) {
            return ivars->driver->enablePageScroll(this, enabled);
        }
        if (selector == protoarc::spacesVerticalSelector) {
            return ivars->driver->enableVerticalSwipe(this, enabled);
        }
        if (selector == protoarc::spacesPinchSelector) {
            return ivars->driver->enablePinch(this, enabled);
        }
        return ivars->driver->enableFourFinger(this, enabled);
    }
    return kIOReturnUnsupported;
}
