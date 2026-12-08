#include "../Driver/TouchReportAssembler.hpp"
#include "../Driver/GestureEngine.hpp"

#include <array>
#include <cassert>
#include <string.h>

namespace {

using Assembler = protoarc::TouchReportAssembler;
using State = Assembler::State;
using Report = std::array<uint8_t, 20>;

Report report(uint8_t count, uint16_t scan, bool buttonDown = false)
{
    Report result{};
    result[0] = 2;
    result[17] = static_cast<uint8_t>(scan);
    result[18] = static_cast<uint8_t>(scan >> 8);
    result[19] = static_cast<uint8_t>(count | (buttonDown ? 0x80 : 0));
    return result;
}

void setContact(Report& target, size_t slot, const std::array<uint8_t, 4>& contact)
{
    assert(slot < 4);
    memcpy(target.data() + 1 + 4 * slot, contact.data(), contact.size());
}

Assembler::Result accept(Assembler& assembler, const Report& input, uint64_t now, bool includeId = true)
{
    const size_t offset = includeId ? 0 : 1;
    return assembler.accept(input.data() + offset, input.size() - offset, now);
}

void assertNoSample(const Assembler::Result& result, State state, bool interrupted = false)
{
    assert(result.state == state);
    assert(result.bytes == nullptr && result.length == 0);
    assert(result.interrupted == interrupted);
}

void assertParallel(const Assembler::Result& result, const Report& original, bool interrupted = false)
{
    assert(result.state == State::ready);
    assert(result.length == original.size() - 1);
    assert(result.bytes == original.data() + 1);
    assert(result.interrupted == interrupted);
}

void testParallelReportsAndRelease()
{
    Assembler assembler;
    auto four = report(4, 0x1357, true);
    setContact(four, 0, {0x13, 1, 2, 3});
    setContact(four, 1, {0x23, 4, 5, 6});
    setContact(four, 2, {0x33, 7, 8, 9});
    setContact(four, 3, {0x43, 10, 11, 12});
    assertParallel(accept(assembler, four, 1), four);

    const auto release = report(0, 0x1357);
    assertParallel(accept(assembler, release, 2, false), release);

    // Count is authoritative for standalone releases, even when unused slots
    // contain old data or a physical button is still down.
    four[19] = 0x80;
    assertParallel(accept(assembler, four, 3), four);
}

void testHybridFrame()
{
    Assembler assembler;
    auto first = report(5, 0x4321, true);
    setContact(first, 0, {0x13, 1, 2, 3});
    setContact(first, 1, {0x23, 4, 5, 6});
    setContact(first, 2, {0x33, 7, 8, 9});
    setContact(first, 3, {0x43, 10, 11, 12});
    auto continuation = report(0, 0x4321);
    setContact(continuation, 0, {0x51, 13, 14, 15});
    setContact(continuation, 3, {0x63, 16, 17, 18});

    assertNoSample(accept(assembler, first, 1, false), State::pending);
    const auto result = accept(assembler, continuation, 1 + Assembler::continuationTimeoutNs);
    assert(result.state == State::ready && !result.interrupted && result.length == 23);
    assert(memcmp(result.bytes, first.data() + 1, 16) == 0);
    assert(memcmp(result.bytes + 16, continuation.data() + 1, 4) == 0);
    assert(memcmp(result.bytes + 20, first.data() + 17, 3) == 0);
    assert(result.bytes[22] == 0x85);

    const auto release = report(0, 0x4322);
    assertParallel(accept(assembler, release, 2 + Assembler::continuationTimeoutNs), release);
}

void testHybridFrameReachesGestureEngine()
{
    Assembler assembler;
    protoarc::GestureEngine engine;
    auto first = report(5, 0x4321);
    setContact(first, 0, {0x13, 30, 0x10, 4});
    setContact(first, 1, {0x23, 60, 0x10, 4});
    setContact(first, 2, {0x33, 90, 0x10, 4});
    setContact(first, 3, {0x43, 120, 0x10, 4});
    auto continuation = report(0, 0x4321);
    setContact(continuation, 0, {0x53, 150, 0x10, 4});

    assertNoSample(accept(assembler, first, 1), State::pending);
    const auto frame = accept(assembler, continuation, 2);
    protoarc::Output output;
    assert(frame.state == State::ready && engine.update(frame.bytes, frame.length, 2, output));
    assert(output.rawContactCount == 5 && output.activeContactCount == 5);
    assert(output.swipe.phase == protoarc::SwipeGesturePhase::none);
    assert(output.fourFinger.phase == protoarc::SwipeGesturePhase::none);

    const auto release = report(0, 0x4322);
    const auto end = accept(assembler, release, 3);
    assert(end.state == State::ready && engine.update(end.bytes, end.length, 3, output));
    assert(output.activeContactCount == 0 && output.tapButton == 0);
    assert(output.command == protoarc::Command::none);
}

void testMissingOrMismatchedContinuation()
{
    Assembler assembler;
    auto first = report(5, 0xffff);
    setContact(first, 0, {0x13, 1, 2, 3});
    auto wrongScan = report(0, 0);
    setContact(wrongScan, 0, {0x53, 13, 14, 15});

    assertNoSample(accept(assembler, first, 1), State::pending);
    assertNoSample(accept(assembler, wrongScan, 2), State::invalid, true);

    auto late = report(0, 0xffff);
    setContact(late, 0, {0x53, 13, 14, 15});
    assertNoSample(accept(assembler, first, 3), State::pending);
    assertNoSample(accept(assembler, late, 4 + Assembler::continuationTimeoutNs), State::invalid, true);

    assertNoSample(accept(assembler, first, 5), State::pending);
    assertNoSample(accept(assembler, late, 4), State::invalid, true);

    // A real empty release with the same scan value is not a fifth contact.
    const auto empty = report(0, 0xffff);
    assertNoSample(accept(assembler, first, 6), State::pending);
    assertNoSample(accept(assembler, empty, 7), State::invalid, true);
}

void testInterruptionAndReset()
{
    Assembler assembler;
    const auto first = report(5, 0xfffe);
    const auto replacement = report(5, 0xffff);
    const auto parallel = report(2, 0);
    const auto release = report(0, 1);

    assertNoSample(accept(assembler, first, 1), State::pending);
    assertNoSample(accept(assembler, replacement, 2), State::pending, true);
    assertParallel(accept(assembler, parallel, 3), parallel, true);

    assertNoSample(accept(assembler, first, 4), State::pending);
    assembler.reset();
    assertParallel(accept(assembler, release, 5), release);
}

void testMalformedReports()
{
    Assembler assembler;
    const auto first = report(5, 12);
    const auto excessive = report(6, 12);
    auto wrongId = report(0, 12);
    wrongId[0] = 1;

    assertNoSample(accept(assembler, excessive, 1), State::invalid);
    assertNoSample(accept(assembler, wrongId, 2), State::invalid);
    assertNoSample(assembler.accept(nullptr, 20, 3), State::invalid);
    assertNoSample(assembler.accept(first.data(), 8, 4), State::invalid);
    assertNoSample(accept(assembler, first, 5), State::pending);
    assertNoSample(assembler.accept(first.data(), 18, 6), State::invalid, true);
    assertNoSample(accept(assembler, first, 7), State::pending);
    assertNoSample(accept(assembler, excessive, 8), State::invalid, true);
}

} // namespace

int main()
{
    testParallelReportsAndRelease();
    testHybridFrame();
    testHybridFrameReachesGestureEngine();
    testMissingOrMismatchedContinuation();
    testInterruptionAndReset();
    testMalformedReports();
}
