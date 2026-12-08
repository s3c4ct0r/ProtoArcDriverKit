#pragma once

#include <array>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace protoarc {

class TouchReportAssembler {
public:
    enum class State : uint8_t {
        ready,
        pending,
        invalid,
    };

    struct Result {
        State state;
        // Ready bytes borrow the input or assembler storage until the next call.
        const uint8_t* bytes = nullptr;
        size_t length = 0;
        // Any previously incomplete sample was abandoned without a release.
        bool interrupted = false;
    };

    static constexpr uint64_t continuationTimeoutNs = 40'000'000;

    Result accept(const uint8_t* bytes, size_t length, uint64_t nowNs) noexcept
    {
        if (bytes != nullptr && length == parallelLength + 1 && bytes[0] == inputReportId) {
            ++bytes;
            --length;
        }

        const bool hadPending = pending_;
        pending_ = false;
        if (bytes == nullptr || length != parallelLength) {
            return {State::invalid, nullptr, 0, hadPending};
        }

        const auto count = bytes[parallelLength - 1] & contactCountMask;
        if (count == 0 && hadPending) {
            const auto* scan = bytes + parallelContactBytes;
            const auto* firstScan = assembled_.data() + parallelContactBytes + contactBytes;
            const bool inTime = nowNs >= firstReportTime_ && nowNs - firstReportTime_ <= continuationTimeoutNs;
            const bool hasLastContact = (bytes[0] | bytes[1] | bytes[2] | bytes[3]) != 0;
            if (!inTime || memcmp(scan, firstScan, scanBytes) != 0 || !hasLastContact) {
                return {State::invalid, nullptr, 0, true};
            }
            memcpy(assembled_.data() + parallelContactBytes, bytes, contactBytes);
            return {State::ready, assembled_.data(), assembled_.size()};
        }
        if (count <= parallelSlots) {
            return {State::ready, bytes, length, hadPending};
        }
        if (count != maxContacts) {
            return {State::invalid, nullptr, 0, hadPending};
        }

        // The first hybrid report holds four contacts and the frame metadata.
        // Only the first slot of its continuation contributes a fifth contact.
        memcpy(assembled_.data(), bytes, parallelContactBytes);
        memcpy(assembled_.data() + parallelContactBytes + contactBytes,
               bytes + parallelContactBytes, scanBytes + 1);
        firstReportTime_ = nowNs;
        pending_ = true;
        return {State::pending, nullptr, 0, hadPending};
    }

    void reset() noexcept { pending_ = false; }

private:
    static constexpr uint8_t inputReportId = 2;
    static constexpr uint8_t contactCountMask = 0x7f;
    static constexpr int parallelSlots = 4;
    static constexpr int maxContacts = 5;
    static constexpr size_t contactBytes = 4;
    static constexpr size_t scanBytes = 2;
    static constexpr size_t parallelContactBytes = parallelSlots * contactBytes;
    static constexpr size_t parallelLength = parallelContactBytes + scanBytes + 1;

    std::array<uint8_t, maxContacts * contactBytes + scanBytes + 1> assembled_{};
    uint64_t firstReportTime_ = 0;
    bool pending_ = false;
};

} // namespace protoarc
