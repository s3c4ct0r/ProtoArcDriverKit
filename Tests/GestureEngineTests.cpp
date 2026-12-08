#include "../Driver/GestureEngine.hpp"

#include <array>
#include <cassert>
#include <initializer_list>

namespace {

struct TestContact {
    uint8_t id;
    uint16_t x;
    uint16_t y;
    bool tip = true;
    bool confident = true;
};

using Report = std::array<uint8_t, 20>;
constexpr auto scrollLine = protoarc::GestureEngine::scrollUnitsPerLine;

Report report(std::initializer_list<TestContact> contacts, bool buttonDown = false)
{
    assert(contacts.size() <= 4);
    Report result{};
    result[0] = 2;
    size_t index = 1;
    for (const auto& contact : contacts) {
        result[index++] = static_cast<uint8_t>((contact.id << 4)
            | (contact.tip ? 2 : 0) | (contact.confident ? 1 : 0));
        result[index++] = static_cast<uint8_t>(contact.x);
        result[index++] = static_cast<uint8_t>((contact.x >> 8) | (contact.y << 4));
        result[index++] = static_cast<uint8_t>(contact.y >> 4);
    }
    result[19] = static_cast<uint8_t>(contacts.size() | (buttonDown ? 0x80 : 0));
    return result;
}

class Fixture {
public:
    protoarc::Output send(const Report& report, bool prefixed = true)
    {
        time_ += 8'000'000;
        const size_t offset = prefixed ? 0 : 1;
        protoarc::Output output;
        assert(engine_.update(report.data() + offset, report.size() - offset, time_, output));
        return output;
    }

    void pause(uint64_t durationNs) { time_ += durationNs; }

    bool momentumActive() const { return engine_.momentumActive(); }
    bool auxiliaryPending() const { return engine_.auxiliaryPending(); }
    protoarc::PairDebugState pairDebugState() const { return engine_.pairDebugState(); }

    void setSettings(const protoarc::GestureSettings& settings) { engine_.setSettings(settings); }
    void setAuxiliaryAvailable(bool available) { engine_.setAuxiliaryAvailable(available); }
    void setNotificationCenterVisible(bool visible) { engine_.setNotificationCenterVisible(visible); }

    protoarc::Output expire()
    {
        protoarc::Output output;
        engine_.expire(output);
        return output;
    }

    protoarc::Output tick()
    {
        time_ += 16'000'000;
        protoarc::Output output;
        engine_.tick(time_, output);
        return output;
    }

private:
    protoarc::GestureEngine engine_;
    uint64_t time_ = 1;
};

constexpr int32_t pointerTravel(int32_t reportUnits)
{
    return static_cast<int32_t>(static_cast<int64_t>(reportUnits) * (100 * 65536) / 127);
}

void testPointerAndPhysicalClick()
{
    Fixture fixture;
    assert(fixture.send(report({{3, 0x456, 0x321}})).deltaX == 0);
    const auto motion = fixture.send(report({{3, 0x47e, 0x30d}}, true), false);
    assert(motion.deltaX == pointerTravel(40));
    assert(motion.deltaY == pointerTravel(-20));
    assert(motion.buttons == protoarc::GestureEngine::leftButton);
    assert(motion.rawButtonDown);
    assert(motion.rawContactCount == 1);
    assert(motion.activeContactCount == 1);
    const auto held = fixture.send(report({{3, 0x488, 0x30d}}, true));
    assert(held.deltaX == pointerTravel(10));
    assert(held.buttons == protoarc::GestureEngine::leftButton);
    const auto release = fixture.send(report({{3, 0x488, 0x30d, false}}));
    assert(release.buttons == 0);
    assert(release.tapButton == 0);
}

void testFractionalPointerTravel()
{
    Fixture fixture;
    constexpr int32_t fixedCount = 1 << 16;
    fixture.send(report({{3, 1100, 1000}}));
    const auto minimum = fixture.send(report({{3, 1101, 999}}));
    assert(minimum.deltaX == -minimum.deltaY);
    assert(minimum.deltaX > 0 && minimum.deltaX < fixedCount);
    const auto oneInch = fixture.send(report({{3, 1609, 491}}));
    assert(oneInch.deltaX == 400 * fixedCount && oneInch.deltaY == -400 * fixedCount);
}

void testTwoFingerScrollAndLift()
{
    Fixture fixture;
    fixture.send(report({{1, 200, 300}}));
    fixture.send(report({{1, 800, 900}, {9, 900, 900}}));
    const auto motion = fixture.send(report({{9, 900, 964}, {1, 800, 964}}));
    assert(motion.scrollY == 2 * scrollLine);
    assert(motion.deltaY == 0);
    const auto partialLift = fixture.send(report({{1, 800, 990}, {9, 900, 964, false}}));
    assert(partialLift.deltaY == 0);
    assert(partialLift.scrollY == 0);
    assert(partialLift.scrollPhase == protoarc::ScrollPhase::ended);
    assert(partialLift.rawContactCount == 2);
    assert(partialLift.activeContactCount == 1);
    assert(!partialLift.rejectedContact);
    assert(fixture.send(report({{1, 800, 1000}})).deltaY == 0);
    assert(fixture.send(report({})).tapButton == 0);
}

void testSlowScrollPreservesSublineMotion()
{
    Fixture fixture;
    fixture.send(report({{1, 700, 500}, {2, 1000, 500}}));
    const auto still = fixture.send(report({{1, 700, 500}, {2, 1000, 500}}));
    assert(still.scrollX == 0 && still.scrollY == 0);

    // Both fingers move half a line, then make subline steps in either direction.
    const auto start = fixture.send(report({{1, 700, 516}, {2, 1000, 516}}));
    assert(start.scrollY == scrollLine / 2);
    const auto forward = fixture.send(report({{1, 699, 517}, {2, 999, 517}}));
    assert(forward.scrollX == -scrollLine / 32);
    assert(forward.scrollY == scrollLine / 32);
    const auto backward = fixture.send(report({{1, 700, 515}, {2, 1000, 515}}));
    assert(backward.scrollX == scrollLine / 32);
    assert(backward.scrollY == -scrollLine / 16);
    assert(fixture.send(report({})).tapButton == 0);
}

void testScrollPhysicalTravelIgnoresAcceleration()
{
    Fixture native;
    Fixture custom;
    protoarc::GestureSettings settings;
    settings.scrollSpeed = 0.4;
    settings.scrollMinGain = 1;
    settings.scrollAccel = 0;
    custom.setSettings(settings);

    const auto anchor = report({{1, 900, 600}, {2, 1300, 900}});
    const auto begin = report({{1, 800, 603}, {2, 1200, 903}});
    native.send(anchor);
    custom.send(anchor);
    const auto nativeBegin = native.send(begin);
    const auto customBegin = custom.send(begin);
    assert(nativeBegin.scrollUsesNativeAcceleration && !customBegin.scrollUsesNativeAcceleration);
    assert(nativeBegin.scrollX != customBegin.scrollX);
    assert(nativeBegin.scrollTravelX == -200 && nativeBegin.scrollTravelY == 6);
    assert(customBegin.scrollTravelX == -200 && customBegin.scrollTravelY == 6);

    assert(custom.send(report({{1, 700, 603}, {2, 1100, 903}})).scrollTravelX == -400);
    assert(custom.send(report({{1, 850, 603}, {2, 1250, 903}})).scrollTravelX == -100);
    const auto subWheelMotion = custom.send(report({{1, 849, 603}, {2, 1249, 903}}));
    assert(subWheelMotion.scrollX == 0 && subWheelMotion.scrollY == 0);
    const auto lift = custom.send(report({}));
    assert(lift.scrollPhase == protoarc::ScrollPhase::ended);
    assert(lift.scrollTravelX == -102 && lift.scrollTravelY == 6);
}

void testPhysicalRightClickZone()
{
    Fixture fixture;
    constexpr auto left = protoarc::GestureEngine::leftButton;
    constexpr auto right = protoarc::GestureEngine::rightButton;
    assert(fixture.send(report({{1, 1599, 1500}}, true)).buttons == left);
    assert(fixture.send(report({})).buttons == 0);
    assert(fixture.send(report({{1, 1600, 1499}}, true)).buttons == left);
    assert(fixture.send(report({})).buttons == 0);
    assert(fixture.send(report({{1, 1600, 1500}}, true)).buttons == right);
    assert(fixture.send(report({{1, 1550, 1460}}, true)).buttons == right);
    assert(fixture.send(report({})).buttons == 0);
    assert(fixture.send(report({{1, 400, 500}, {2, 600, 500}}, true)).buttons == right);
    assert(fixture.send(report({})).buttons == 0);
    assert(fixture.send(report({{1, 1600, 1500}, {2, 600, 500}}, true)).buttons == right);
    assert(fixture.send(report({})).buttons == 0);
    assert(fixture.send(report({}, true)).buttons == left);
}

void testDragWithAnAnchoringThumb()
{
    Fixture fixture;
    constexpr auto left = protoarc::GestureEngine::leftButton;
    fixture.send(report({{1, 500, 1770}}));
    assert(fixture.send(report({{1, 500, 1770}}, true)).buttons == left);

    const auto secondFinger = fixture.send(report({{1, 500, 1770}, {2, 1100, 1000}}, true));
    assert(secondFinger.deltaX == 0 && secondFinger.deltaY == 0);
    assert(secondFinger.buttons == left);
    const auto drag = fixture.send(report({{2, 1125, 990}, {1, 515, 1770}}, true));
    assert(drag.deltaX == pointerTravel(25) && drag.deltaY == pointerTravel(-10));
    assert(drag.buttons == left && drag.scrollX == 0 && drag.scrollY == 0);

    const auto singleMover = fixture.send(report({{2, 1135, 990}}, true));
    assert(singleMover.deltaX == pointerTravel(10) && singleMover.buttons == left);
    fixture.send(report({{2, 1135, 990}, {1, 520, 1770}}, true));
    const auto resumeAnchor = fixture.send(report({{1, 520, 1770}}, true));
    assert(resumeAnchor.deltaX == 0 && resumeAnchor.deltaY == 0 && resumeAnchor.buttons == left);
    assert(fixture.send(report({{1, 530, 1770}}, true)).deltaX == pointerTravel(10));
    const auto release = fixture.send(report({{1, 540, 1770}}));
    assert(release.deltaX == pointerTravel(10) && release.buttons == 0 && release.tapButton == 0);
}

void testDragWithTwoFingersAtPress()
{
    Fixture fixture;
    constexpr auto left = protoarc::GestureEngine::leftButton;
    fixture.send(report({{3, 900, 650}, {4, 800, 1700}}));
    const auto press = fixture.send(report({{3, 920, 680}, {4, 800, 1700}}, true));
    assert(press.deltaX == 0 && press.deltaY == 0 && press.buttons == left);
    const auto drag = fixture.send(report({{4, 830, 1700}, {3, 935, 695}}, true));
    assert(drag.deltaX == pointerTravel(15) && drag.deltaY == pointerTravel(15) && drag.buttons == left);
    const auto release = fixture.send(report({}));
    assert(release.buttons == 0 && release.tapButton == 0);
}

void testPinchAndScrollClassification()
{
    Fixture fixture;
    using protoarc::Command;
    using protoarc::PinchPhase;
    constexpr auto neutral = protoarc::neutralPinchRatio;
    fixture.send(report({{1, 700, 500}, {2, 1000, 500}}));
    const auto spread = fixture.send(report({{1, 655, 500}, {2, 1045, 500}}));
    assert(spread.command == Command::none && spread.pinch.phase == PinchPhase::began);
    assert(spread.pinch.ratio == 390 * neutral / 300);
    assert(spread.scrollX == 0 && spread.scrollY == 0);
    const auto wider = fixture.send(report({{1, 630, 500}, {2, 1070, 500}}));
    assert(wider.command == Command::none && wider.pinch.phase == PinchPhase::changed);
    assert(wider.pinch.ratio == 440 * neutral / 300);
    const auto narrow = fixture.send(report({{1, 710, 500}, {2, 990, 500}}));
    assert(narrow.command == Command::none && narrow.pinch.phase == PinchPhase::changed);
    assert(narrow.pinch.ratio == 280 * neutral / 300);
    const auto lift = fixture.send(report({{1, 710, 500}, {2, 990, 500, false}}));
    assert(lift.tapButton == 0 && lift.pinch.phase == PinchPhase::ended);
    assert(lift.pinch.ratio == narrow.pinch.ratio);
    assert(fixture.send(report({})).pinch.phase == PinchPhase::none);
    assert(!fixture.momentumActive());
    fixture.send(report({{1, 700, 500}, {2, 1000, 500}}));
    const auto pan = fixture.send(report({{1, 732, 510}, {2, 1032, 510}}));
    assert(pan.command == Command::none && pan.pinch.phase == PinchPhase::none);
    assert(pan.scrollX == scrollLine);

    fixture.send(report({}));
    fixture.send(report({{1, 700, 500}, {2, 1000, 500}}));
    assert(fixture.send(report({{1, 650, 500}, {2, 1050, 500}})).pinch.phase == PinchPhase::began);
    const auto palm = fixture.send(report({{1, 650, 500}, {2, 1050, 500, true, false}}));
    assert(palm.command == Command::none && palm.pinch.phase == PinchPhase::cancelled);
}

void testFourFingerShape()
{
    Fixture fixture;
    using protoarc::Command;
    using protoarc::SwipeGesturePhase;
    const auto anchor = report({{1, 700, 500}, {2, 1500, 500}, {3, 700, 1100}, {4, 1500, 1100}});
    const auto spread = report({{4, 1630, 1230}, {3, 570, 1230}, {2, 1630, 370}, {1, 570, 370}});
    const auto close = report({{1, 850, 650}, {2, 1350, 650}, {3, 850, 950}, {4, 1350, 950}});

    fixture.send(anchor);
    const auto opening = fixture.send(spread);
    assert(opening.fourFinger.phase == SwipeGesturePhase::began && opening.fourFinger.displacement > 130);
    assert(opening.swipe.phase == SwipeGesturePhase::none && opening.command == Command::none);
    const auto lift = fixture.send(report({{4, 1630, 1230}, {3, 570, 1230}, {2, 1630, 370}}));
    assert(lift.fourFinger.phase == SwipeGesturePhase::ended && lift.fourFinger.commit);
    assert(fixture.send(report({})).fourFinger.phase == SwipeGesturePhase::none);

    fixture.send(anchor);
    const auto pinching = fixture.send(close);
    assert(pinching.fourFinger.phase == SwipeGesturePhase::began && pinching.fourFinger.displacement < -130);
    const auto neutral = fixture.send(spread);
    assert(neutral.fourFinger.phase == SwipeGesturePhase::changed && neutral.fourFinger.displacement == 0);
    const auto reverted = fixture.send(report({}));
    assert(reverted.fourFinger.phase == SwipeGesturePhase::ended && !reverted.fourFinger.commit);

    fixture.send(anchor);
    const auto translation = fixture.send(
        report({{1, 1000, 500}, {2, 1800, 500}, {3, 1000, 1100}, {4, 1800, 1100}}));
    assert(translation.fourFinger.phase == SwipeGesturePhase::none);
    assert(translation.swipe.phase == SwipeGesturePhase::began && translation.command == Command::swipeRight);
    fixture.send(report({}));

    fixture.send(report({{1, 500, 500}, {2, 900, 500}, {3, 1100, 600}, {4, 1300, 700}}));
    const auto thumb = fixture.send(report({{1, 350, 500}, {2, 900, 500}, {3, 1100, 600}, {4, 1300, 700}}));
    assert(thumb.fourFinger.phase == SwipeGesturePhase::began && thumb.fourFinger.displacement > 0);
    const auto replacement = fixture.send(
        report({{5, 350, 500}, {2, 900, 500}, {3, 1100, 600}, {4, 1300, 700}}));
    assert(replacement.fourFinger.phase == SwipeGesturePhase::cancelled && !replacement.fourFinger.commit);
}

void testAsymmetricFourFingerShape()
{
    Fixture fixture;
    using protoarc::FourFingerEnd;
    using protoarc::SwipeGesturePhase;
    const auto anchor = report({{1, 800, 1000}, {2, 800, 500}, {3, 1250, 900}, {4, 1400, 1350}});
    const auto spread = report({{1, 715, 1000}, {2, 800, 500}, {3, 1250, 900}, {4, 1400, 1350}});
    const auto dropout = report({{4, 1400, 1350}, {2, 800, 500}, {1, 680, 1000, true, false}, {3, 1250, 900}});
    fixture.send(anchor);
    const auto begun = fixture.send(spread);
    assert(begun.fourFinger.phase == SwipeGesturePhase::began && begun.fourFinger.displacement == 27);
    assert(begun.swipe.phase == SwipeGesturePhase::none);
    assert(fixture.send(dropout).fourFinger.phase == SwipeGesturePhase::none);
    const auto restored = fixture.send(
        report({{4, 1398, 1352}, {2, 798, 502}, {1, 695, 1002}, {3, 1248, 902}}));
    assert(restored.fourFinger.phase == SwipeGesturePhase::changed && restored.fourFinger.displacement > 27);
    assert(fixture.send(dropout).fourFinger.phase == SwipeGesturePhase::none);
    const auto lift = fixture.send(
        report({{1, 695, 1002, false}, {2, 798, 502}, {3, 1248, 902}, {4, 1398, 1352}}));
    assert(lift.fourFinger.phase == SwipeGesturePhase::ended && lift.fourFinger.reason == FourFingerEnd::lift);
    fixture.send(report({}));

    fixture.send(anchor);
    assert(fixture.send(spread).fourFinger.phase == SwipeGesturePhase::began);
    assert(fixture.send(dropout).fourFinger.phase == SwipeGesturePhase::none);
    const auto persistent = fixture.send(dropout);
    assert(persistent.fourFinger.phase == SwipeGesturePhase::cancelled);
    assert(persistent.fourFinger.reason == FourFingerEnd::lowConfidence);
    fixture.send(report({}));

    fixture.send(anchor);
    assert(fixture.send(spread).fourFinger.phase == SwipeGesturePhase::began);
    const auto newPalm = fixture.send(
        report({{5, 680, 1000, true, false}, {2, 800, 500}, {3, 1250, 900}, {4, 1400, 1350}}));
    assert(newPalm.fourFinger.phase == SwipeGesturePhase::cancelled);
    assert(newPalm.fourFinger.reason == FourFingerEnd::contactsChanged);
    fixture.send(report({}));

    fixture.send(anchor);
    assert(fixture.send(spread).fourFinger.phase == SwipeGesturePhase::began);
    const auto replacementDuringLift = fixture.send(report({{2, 800, 500}, {5, 800, 850}}));
    assert(replacementDuringLift.fourFinger.phase == SwipeGesturePhase::cancelled);
    assert(replacementDuringLift.fourFinger.reason == FourFingerEnd::contactsChanged);
    fixture.send(report({}));

    // The pair changes have opposing signs despite a large mean residual.
    fixture.send(report({{1, 800, 600}, {2, 1400, 600}, {3, 800, 1200}, {4, 1400, 1200}}));
    const auto shear = fixture.send(
        report({{1, 660, 670}, {2, 1540, 670}, {3, 660, 1130}, {4, 1540, 1130}}));
    assert(shear.fourFinger.phase == SwipeGesturePhase::none && shear.swipe.phase == SwipeGesturePhase::none);
    fixture.send(report({}));

    fixture.send(report({{1, 800, 600}, {2, 1400, 600}, {3, 800, 1200}, {4, 1400, 1200}}));
    const auto coherentSpread = fixture.send(
        report({{1, 740, 540}, {2, 1460, 540}, {3, 740, 1260}, {4, 1460, 1260}}));
    assert(coherentSpread.fourFinger.phase == SwipeGesturePhase::began);
    const auto opposingMotion = fixture.send(
        report({{1, 600, 780}, {2, 1600, 780}, {3, 600, 1020}, {4, 1600, 1020}}));
    const auto rejectedRelease = fixture.send(report({}));
    assert(opposingMotion.fourFinger.displacement > 60);
    assert(rejectedRelease.fourFinger.phase == SwipeGesturePhase::ended);
    assert(rejectedRelease.fourFinger.displacement > 60 && !rejectedRelease.fourFinger.commit);
}

void testSwipeCommands()
{
    Fixture fixture;
    using protoarc::Command;
    fixture.send(report({{1, 800, 700}, {2, 1000, 700}, {3, 1200, 700}}));
    assert(fixture.send(report({{1, 750, 700}, {2, 950, 700}, {3, 1150, 700}})).command == Command::none);
    assert(fixture.send(report({{1, 500, 699}, {2, 700, 699}, {3, 900, 699}})).command == Command::swipeLeft);
    assert(fixture.send(report({{1, 200, 699}, {2, 400, 699}, {3, 600, 699}})).command == Command::none);
    fixture.send(report({}));
    fixture.send(report({{1, 800, 700}, {2, 1000, 700}, {3, 1200, 700}, {4, 1400, 700}}));
    assert(fixture.send(report({{1, 801, 420}, {2, 1001, 420}, {3, 1201, 420}, {4, 1401, 420}})).command
           == Command::swipeUp);
}

void testMomentumStartsDecaysAndCancels()
{
    Fixture fixture;
    fixture.send(report({{1, 700, 500}, {2, 1000, 500}}));
    fixture.send(report({{1, 700, 564}, {2, 1000, 564}}));
    fixture.send(report({{1, 700, 620}, {2, 1000, 620}}));
    assert(!fixture.momentumActive());
    fixture.send(report({}));
    assert(fixture.momentumActive());
    const int32_t first = fixture.tick().scrollY;
    assert(first > 0);
    int32_t total = first;
    bool sawSublineTail = false;
    for (int tick = 0; tick < 70 && fixture.momentumActive(); ++tick) {
        const int32_t motion = fixture.tick().scrollY;
        assert(motion >= 0);
        sawSublineTail = sawSublineTail || (motion > 0 && motion < scrollLine);
        total += motion;
    }
    assert(total > first && total < 40 * scrollLine);
    assert(sawSublineTail);
    assert(!fixture.momentumActive());

    fixture.send(report({{1, 700, 500}, {2, 1000, 500}}));
    fixture.send(report({{1, 700, 564}, {2, 1000, 564}}));
    fixture.send(report({}));
    assert(fixture.momentumActive());
    fixture.send(report({{3, 700, 500}}));
    assert(!fixture.momentumActive());
    assert(fixture.tick().scrollY == 0);
}

void testTaps()
{
    Fixture fixture;
    fixture.send(report({{12, 400, 500}}));
    assert(fixture.send(report({})).tapButton == protoarc::GestureEngine::leftButton);
    fixture.send(report({{12, 400, 500}}));
    fixture.send(report({{4, 600, 500}, {12, 402, 500}}));
    fixture.send(report({{12, 402, 500}, {4, 600, 500, false}}));
    assert(fixture.send(report({})).tapButton == protoarc::GestureEngine::rightButton);

    fixture.send(report({{7, 400, 500}}));
    fixture.pause(300'000'000);
    assert(fixture.send(report({})).tapButton == 0);
    fixture.send(report({{7, 400, 500}}));
    const auto palm = fixture.send(report({{7, 400, 500, true, false}}));
    assert(palm.rawContactCount == 1);
    assert(palm.activeContactCount == 0);
    assert(palm.rejectedContact);
    assert(fixture.send(report({})).tapButton == 0);
    fixture.send(report({{2, 400, 500}, {6, 600, 500}, {8, 800, 500}}));
    assert(fixture.send(report({})).tapButton == 0);
}

void testTuningAppliesOnNewTouch()
{
    Fixture fixture;
    fixture.send(report({{1, 1000, 1000}}));
    protoarc::GestureSettings settings;
    settings.pointerSpeed = 2;
    settings.pointerThreshold = 1;
    settings.pointerMinGain = 10;
    settings.pointerAccel = 0;
    settings.scrollMinGain = 10;
    settings.scrollAccel = 0;
    fixture.setSettings(settings);

    const auto unchanged = fixture.send(report({{1, 1010, 1000}}));
    assert(unchanged.pointerUsesNativeAcceleration && unchanged.deltaX == pointerTravel(10));
    fixture.send(report({}));
    fixture.send(report({{1, 1000, 1000}}));
    assert(fixture.send(report({{1, 1010, 1000}})).deltaX == 0);
    const auto pointer = fixture.send(report({{1, 1030, 1000}}));
    assert(!pointer.pointerUsesNativeAcceleration && pointer.deltaX == 20 * (1 << 16));
    fixture.send(report({}));

    fixture.send(report({{1, 1000, 1000}, {2, 1200, 1000}}));
    const auto firstScroll = fixture.send(report({{1, 1000, 1032}, {2, 1200, 1032}}));
    const auto secondScroll = fixture.send(report({{1, 1000, 1064}, {2, 1200, 1064}}));
    assert(!firstScroll.scrollUsesNativeAcceleration && firstScroll.scrollY == 409);
    assert(secondScroll.scrollY == 410);
    assert(fixture.expire().scrollPhase == protoarc::ScrollPhase::cancelled);
    assert(!fixture.momentumActive());
}

void testConfiguredClickAndDrag()
{
    Fixture fixture;
    protoarc::GestureSettings settings;
    settings.tapToClick = false;
    settings.threeFingerMiddleClick = true;
    settings.threeFingerDrag = true;
    fixture.setSettings(settings);
    fixture.send(report({{1, 1000, 1000}}));
    assert(fixture.send(report({})).tapButton == 0);

    const auto three = report({{1, 800, 700}, {2, 1000, 700}, {3, 1200, 700}});
    fixture.send(three);
    assert(fixture.send(report({})).tapButton == protoarc::GestureEngine::middleButton);
    fixture.send(three);
    const auto drag = fixture.send(report({{3, 1220, 701}, {2, 1020, 701}, {1, 820, 701}}));
    assert(drag.buttons == protoarc::GestureEngine::leftButton && drag.deltaX == pointerTravel(20));
    assert(drag.swipe.phase == protoarc::SwipeGesturePhase::none);
    const auto release = fixture.expire();
    assert(release.buttons == 0 && release.tapButton == 0);

    settings.tapToClick = true;
    settings.tapAndDrag = true;
    settings.rightClickMaxSpread = 5;
    fixture.setSettings(settings);
    fixture.send(report({{1, 1000, 1000}, {2, 1200, 1000}}));
    assert(fixture.send(report({})).tapButton == 0);
    fixture.send(report({{1, 1000, 1000}}));
    assert(fixture.send(report({})).tapButton == protoarc::GestureEngine::leftButton);
    fixture.send(report({{2, 1000, 1000}}));
    assert(fixture.send(report({{2, 1010, 1000}})).buttons == 0);
    assert(fixture.send(report({{2, 1020, 1000}})).buttons == protoarc::GestureEngine::leftButton);
    const auto tapDragRelease = fixture.send(report({}));
    assert(tapDragRelease.buttons == 0 && tapDragRelease.tapButton == 0);
}

void testConfiguredAuxiliaryGestures()
{
    using protoarc::AuxiliaryKind;
    Fixture fixture;
    protoarc::GestureSettings settings;
    settings.twoFingerRotate = true;
    settings.smartZoom = true;
    settings.notificationCenter = true;
    settings.pinchToZoom = false;
    fixture.setSettings(settings);
    fixture.setAuxiliaryAvailable(true);

    const auto pair = report({{1, 1000, 700}, {2, 1200, 700}});
    fixture.send(pair);
    const auto rotate = fixture.send(report({{2, 1190, 665}, {1, 1010, 735}}));
    assert(rotate.auxiliary.kind == AuxiliaryKind::rotateBegan && rotate.auxiliary.value > 20000);
    assert(rotate.pinch.phase == protoarc::PinchPhase::none && rotate.scrollY == 0);
    const auto turn = fixture.send(report({{1, 1020, 760}, {2, 1180, 640}}));
    assert(turn.auxiliary.kind == AuxiliaryKind::rotateChanged && turn.auxiliary.value > rotate.auxiliary.value);
    assert(fixture.send(report({{2, 1180, 640}})).auxiliary.kind == AuxiliaryKind::none);
    const auto end = fixture.send(report({}));
    assert(end.auxiliary.kind == AuxiliaryKind::rotateEnded && end.auxiliary.value == turn.auxiliary.value);
    assert(end.tapButton == 0);

    fixture.send(pair);
    assert(fixture.send(report({{1, 960, 700}, {2, 1240, 700}})).pinch.phase == protoarc::PinchPhase::none);
    fixture.send(report({}));
    fixture.send(pair);
    assert(fixture.send(report({})).tapButton == 0 && fixture.auxiliaryPending());
    fixture.send(pair);
    assert(fixture.send(report({})).auxiliary.kind == AuxiliaryKind::smartZoom && !fixture.auxiliaryPending());
    fixture.send(pair);
    assert(fixture.send(report({})).tapButton == 0);
    fixture.pause(300'000'000);
    assert(fixture.tick().tapButton == protoarc::GestureEngine::rightButton && !fixture.auxiliaryPending());

    fixture.send(report({{1, 3150, 700}, {2, 3100, 1000}}));
    const auto reserved = fixture.send(report({{1, 3050, 700}, {2, 3000, 1000}}));
    assert(reserved.auxiliary.kind == AuxiliaryKind::none && reserved.scrollX == 0);
    const auto edgeSwipe = fixture.send(report({{1, 2900, 700}, {2, 2850, 1000}}));
    assert(edgeSwipe.auxiliary.kind == AuxiliaryKind::notificationCenter && edgeSwipe.scrollX == 0);
    assert(fixture.send(report({})).tapButton == 0);
}

void testRotationAroundOneFinger()
{
    using protoarc::AuxiliaryKind;
    using protoarc::ScrollPhase;
    protoarc::GestureSettings settings;
    settings.twoFingerRotate = true;
    const auto anchor = report({{1, 1000, 1000}, {2, 1400, 1000}});
    const auto slightTurn = report({{1, 1000, 1000}, {2, 1398, 964}});
    for (const uint64_t interval : {8'000'000, 12'000'000, 16'000'000}) {
        Fixture fixture;
        fixture.setAuxiliaryAvailable(true);
        fixture.setSettings(settings);
        fixture.send(anchor);
        fixture.pause(interval - 8'000'000);
        const auto candidate = fixture.send(slightTurn);
        assert(candidate.scrollPhase == ScrollPhase::none && candidate.auxiliary.kind == AuxiliaryKind::none);
        fixture.pause(interval - 8'000'000);
        const auto turn = fixture.send(report({{2, 1397, 952}, {1, 1000, 1000}}));
        assert(turn.auxiliary.kind == AuxiliaryKind::rotateBegan && turn.auxiliary.value > 6000);
        assert(turn.scrollPhase == ScrollPhase::none);
    }

    Fixture fixture;
    fixture.setAuxiliaryAvailable(true);
    fixture.setSettings(settings);
    fixture.send(anchor);
    const auto scroll = fixture.send(report({{1, 1000, 964}, {2, 1400, 964}}));
    assert(scroll.scrollPhase == ScrollPhase::began && scroll.auxiliary.kind == AuxiliaryKind::none);
    fixture.send(report({}));

    fixture.send(anchor);
    assert(fixture.send(slightTurn).scrollPhase == ScrollPhase::none);
    const auto catchUp = fixture.send(report({{1, 1000, 958}, {2, 1400, 956}}));
    assert(catchUp.scrollPhase == ScrollPhase::began && catchUp.scrollY == -(42 + 44) * 4);
    fixture.send(report({}));

    fixture.send(anchor);
    assert(fixture.send(slightTurn).scrollPhase == ScrollPhase::none);
    fixture.pause(24'000'000);
    const auto timedOut = fixture.send(slightTurn);
    assert(timedOut.scrollPhase == ScrollPhase::began && timedOut.scrollY == -36 * 4);
    fixture.send(report({}));

    settings.rotateStartAngle = 15;
    settings.rotateStartTravel = 2;
    fixture.setSettings(settings);
    fixture.send(anchor);
    assert(fixture.send(slightTurn).scrollPhase == ScrollPhase::none);
    assert(fixture.send(report({{1, 1000, 1000}, {2, 1397, 952}})).auxiliary.kind == AuxiliaryKind::none);
    fixture.pause(16'000'000);
    assert(fixture.send(report({{1, 1000, 1000}, {2, 1397, 952}})).scrollPhase == ScrollPhase::began);
    fixture.send(report({}));

    settings.twoFingerRotate = false;
    fixture.setSettings(settings);
    fixture.send(anchor);
    assert(fixture.send(slightTurn).scrollPhase == ScrollPhase::began);
    fixture.send(report({}));

    settings.twoFingerRotate = true;
    fixture.setSettings(settings);
    fixture.send(anchor);
    assert(fixture.send(report({{1, 1000, 1000}, {2, 1460, 1000}})).pinch.phase == protoarc::PinchPhase::began);
    fixture.send(report({}));
    fixture.send(anchor);
    assert(fixture.send(report({})).tapButton == protoarc::GestureEngine::rightButton);
}

void testRotationSurvivesBriefContactLoss()
{
    using protoarc::AuxiliaryKind;
    const auto anchor = report({{1, 1000, 1000}, {2, 1400, 1000}});
    const auto began = report({{1, 1000, 1000}, {2, 1398, 960}});
    const auto oneContact = report({{1, 1000, 1000}});
    const auto lostConfidence = report({{1, 1000, 1000}, {2, 1392, 920, true, false}});
    Fixture fixture;
    protoarc::GestureSettings settings;
    settings.twoFingerRotate = true;
    settings.rotateStartAngle = 4;
    settings.rotateStartTravel = 0.6;
    fixture.setSettings(settings);
    fixture.setAuxiliaryAvailable(true);
    const auto startRotation = [&] {
        fixture.send(anchor);
        fixture.send(report({{1, 1000, 1000}, {2, 1399, 980}}));
        return fixture.send(began);
    };

    const auto onset = startRotation();
    assert(onset.auxiliary.kind == AuxiliaryKind::rotateBegan);
    assert(fixture.send(oneContact).auxiliary.kind == AuxiliaryKind::none && fixture.auxiliaryPending());
    const auto resumed = fixture.send(report({{2, 1392, 920}, {1, 1000, 1000}}));
    assert(resumed.auxiliary.kind == AuxiliaryKind::rotateChanged && resumed.auxiliary.value > onset.auxiliary.value);
    const auto temporary = fixture.send(lostConfidence);
    assert(temporary.rejectedContact && temporary.auxiliary.kind == AuxiliaryKind::none && fixture.auxiliaryPending());
    const auto continued = fixture.send(report({{1, 1000, 1000}, {2, 1382, 884}}));
    assert(continued.auxiliary.kind == AuxiliaryKind::rotateChanged && continued.auxiliary.value > resumed.auxiliary.value);
    assert(!fixture.auxiliaryPending());

    const auto oneLiftedTip = fixture.send(report({{1, 1000, 1000}, {2, 1382, 884, false}}));
    assert(oneLiftedTip.auxiliary.kind == AuxiliaryKind::none && fixture.auxiliaryPending());
    const auto fullLift = fixture.send(report({}));
    assert(fullLift.auxiliary.kind == AuxiliaryKind::rotateEnded && fullLift.auxiliary.value == continued.auxiliary.value);
    assert(!fixture.auxiliaryPending() && fixture.tick().auxiliary.kind == AuxiliaryKind::none);

    assert(startRotation().auxiliary.kind == AuxiliaryKind::rotateBegan);
    fixture.send(oneContact);
    assert(fixture.tick().auxiliary.kind == AuxiliaryKind::none);
    assert(fixture.tick().auxiliary.kind == AuxiliaryKind::rotateEnded && !fixture.auxiliaryPending());
    assert(fixture.send(report({{1, 1000, 1000}, {2, 1392, 920}})).auxiliary.kind == AuxiliaryKind::none);
    fixture.send(report({}));

    assert(startRotation().auxiliary.kind == AuxiliaryKind::rotateBegan);
    fixture.send(oneContact);
    const auto replacement = fixture.send(report({{1, 1000, 1000}, {3, 1392, 920}}));
    assert(replacement.auxiliary.kind == AuxiliaryKind::rotateCancelled && !fixture.auxiliaryPending());
    fixture.send(report({}));

    assert(startRotation().auxiliary.kind == AuxiliaryKind::rotateBegan);
    fixture.send(oneContact);
    const auto suddenJump = fixture.send(report({{1, 1000, 1000}, {2, 1392, 720}}));
    assert(suddenJump.auxiliary.kind == AuxiliaryKind::rotateCancelled && !fixture.auxiliaryPending());
    fixture.send(report({}));

    assert(startRotation().auxiliary.kind == AuxiliaryKind::rotateBegan);
    fixture.send(oneContact);
    const auto press = fixture.send(report({{1, 1000, 1000}}, true));
    assert(press.auxiliary.kind == AuxiliaryKind::rotateCancelled && press.buttons == protoarc::GestureEngine::leftButton);
}

void testNotificationWithInsetFinger()
{
    using protoarc::AuxiliaryKind;
    using protoarc::ScrollPhase;
    Fixture fixture;
    fixture.setAuxiliaryAvailable(true);
    protoarc::GestureSettings settings;
    settings.notificationCenter = true;
    fixture.setSettings(settings);
    const auto nearEdge = report({{1, 3050, 700}, {2, 2980, 1100}});
    const auto swipe = report({{1, 2800, 700}, {2, 2730, 1100}});
    fixture.send(nearEdge);
    const auto preview = fixture.send(report({{1, 2990, 700}, {2, 2920, 1100}}));
    assert(preview.scrollPhase == ScrollPhase::none && preview.auxiliary.kind == AuxiliaryKind::none);
    const auto notification = fixture.send(swipe);
    assert(notification.auxiliary.kind == AuxiliaryKind::notificationCenter && notification.scrollX == 0);
    assert(fixture.send(report({})).tapButton == 0);

    fixture.send(nearEdge);
    const auto diagonal = fixture.send(report({{1, 3002, 736}, {2, 2932, 1136}}));
    assert(diagonal.auxiliary.kind == AuxiliaryKind::none && diagonal.scrollPhase == ScrollPhase::began);
    fixture.send(report({}));

    fixture.send(report({{1, 3030, 700}, {2, 2980, 1100}}));
    assert(fixture.send(swipe).scrollPhase == ScrollPhase::began);
    fixture.send(report({}));
    fixture.send(report({{1, 3050, 700}, {2, 2940, 1100}}));
    assert(fixture.send(swipe).scrollPhase == ScrollPhase::began);
    fixture.send(report({}));

    settings.notificationEdgeWidth = 4;
    settings.notificationFingerTravel = 10;
    fixture.setSettings(settings);
    fixture.send(nearEdge);
    assert(fixture.send(swipe).scrollPhase == ScrollPhase::began);
    fixture.send(report({}));
    fixture.send(report({{1, 3130, 700}, {2, 3090, 1100}}));
    const auto shortFinger = fixture.send(report({{1, 2810, 700}, {2, 2930, 1100}}));
    assert(shortFinger.auxiliary.kind == AuxiliaryKind::none && shortFinger.scrollPhase == ScrollPhase::none);
    assert(fixture.send(report({{1, 2810, 700}, {2, 2880, 1100}})).auxiliary.kind ==
           AuxiliaryKind::notificationCenter);
    fixture.send(report({}));

    settings.notificationCenter = false;
    settings.notificationEdgeWidth = 8;
    fixture.setSettings(settings);
    fixture.send(nearEdge);
    assert(fixture.send(swipe).scrollPhase == ScrollPhase::began);
}

void testMovingNotificationSwipeSurvivesBriefContactLoss()
{
    using protoarc::AuxiliaryKind;
    Fixture fixture;
    protoarc::GestureSettings settings;
    settings.notificationCenter = true;
    settings.notificationEdgeWidth = 20;
    settings.notificationSwipeDistance = 8;
    settings.notificationFingerTravel = 3;
    fixture.setSettings(settings);
    fixture.setAuxiliaryAvailable(true);
    const auto anchor = report({{1, 3100, 700}, {2, 3070, 1100}});
    fixture.send(anchor);
    assert(fixture.send(report({{1, 3100, 700}})).auxiliary.kind == AuxiliaryKind::none);
    assert(!fixture.auxiliaryPending());
    fixture.send(report({}));

    const auto moving = report({{1, 3070, 700}, {2, 3040, 1100}});
    const auto temporary = report({{1, 3050, 700}, {2, 3020, 1100, true, false}});
    const auto complete = report({{1, 2930, 700}, {2, 2900, 1100}});
    fixture.send(anchor);
    fixture.send(moving);
    assert(fixture.send(temporary).auxiliary.kind == AuxiliaryKind::none && fixture.auxiliaryPending());
    assert(fixture.send(complete).auxiliary.kind == AuxiliaryKind::notificationCenter && !fixture.auxiliaryPending());
    fixture.send(report({}));

    fixture.send(anchor);
    fixture.send(moving);
    fixture.send(temporary);
    const auto lifted = fixture.send(report({}));
    assert(lifted.auxiliary.kind == AuxiliaryKind::none && lifted.tapButton == 0 && !fixture.auxiliaryPending());

    fixture.send(anchor);
    fixture.send(moving);
    fixture.send(temporary);
    fixture.pause(24'000'000);
    assert(fixture.send(complete).auxiliary.kind == AuxiliaryKind::none && !fixture.auxiliaryPending());
    fixture.send(report({}));

    fixture.send(anchor);
    const auto vertical = fixture.send(report({{1, 3100, 740}, {2, 3070, 1140}}));
    assert(vertical.scrollPhase == protoarc::ScrollPhase::began);
    const auto verticalLift = fixture.send(report({{1, 3100, 740}}));
    assert(verticalLift.scrollPhase == protoarc::ScrollPhase::ended && !fixture.auxiliaryPending());
    fixture.send(report({}));

    fixture.send(anchor);
    fixture.send(report({{1, 3070, 720}, {2, 3040, 1120}}));
    assert(fixture.send(report({{1, 3050, 730}})).auxiliary.kind == AuxiliaryKind::none);
    assert(!fixture.auxiliaryPending());
    assert(fixture.send(complete).auxiliary.kind == AuxiliaryKind::none);
}

void testCoherentNotificationSwipeTakesPriorityAtEdge()
{
    using protoarc::AuxiliaryKind;
    using protoarc::PinchPhase;
    using protoarc::ScrollPhase;
    Fixture fixture;
    protoarc::GestureSettings settings;
    settings.twoFingerRotate = true;
    settings.rotateStartAngle = 4;
    settings.rotateStartTravel = 0.6;
    settings.notificationCenter = true;
    settings.notificationEdgeWidth = 20;
    settings.notificationSwipeDistance = 6;
    settings.notificationFingerTravel = 2;
    fixture.setSettings(settings);
    fixture.setAuxiliaryAvailable(true);

    // Both fingers move left, one initially faster. The change in
    // separation would otherwise start a pinch.
    const auto horizontalPair = report({{1, 2950, 900}, {2, 3130, 900}});
    fixture.send(horizontalPair);
    fixture.send(report({{1, 2930, 900}, {2, 3122, 900}}));
    fixture.send(report({{1, 2910, 900}, {2, 3121, 900}}));
    fixture.send(report({{1, 2890, 900}, {2, 3120, 900}}));
    const auto stagger = fixture.send(report({{1, 2870, 900}, {2, 3120, 900}}));
    assert(stagger.pinch.phase == PinchPhase::none && stagger.scrollPhase == ScrollPhase::none);
    fixture.send(report({{1, 2850, 900}, {2, 3090, 900}}));
    fixture.send(report({{1, 2830, 900}, {2, 3050, 900}}));
    assert(fixture.send(report({{1, 2820, 900}, {2, 3000, 900}})).auxiliary.kind ==
           AuxiliaryKind::notificationCenter);
    fixture.send(report({}));

    // With vertically spaced fingers their unequal horizontal motion can
    // otherwise resemble rotation while the second finger catches up.
    const auto verticalPair = report({{1, 3070, 700}, {2, 3070, 1100}});
    fixture.send(verticalPair);
    for (const uint16_t x : std::array<uint16_t, 5>{3045, 3020, 2995, 2970, 2950}) {
        const auto step = fixture.send(report({{1, x, 700}, {2, 3062, 1100}}));
        assert(step.auxiliary.kind == AuxiliaryKind::none && step.scrollPhase == ScrollPhase::none);
    }
    fixture.send(report({{1, 2945, 700}, {2, 3034, 1100}}));
    fixture.send(report({{1, 2938, 700}, {2, 3006, 1100}}));
    assert(fixture.send(report({{1, 2914, 700}, {2, 2982, 1100}})).auxiliary.kind ==
           AuxiliaryKind::notificationCenter);
    fixture.send(report({}));

    fixture.send(verticalPair);
    fixture.send(report({{1, 3045, 700}, {2, 3070, 1100}}));
    const auto leftwardPivot = report({{1, 3025, 700}, {2, 3070, 1100}});
    assert(fixture.send(leftwardPivot).auxiliary.kind == AuxiliaryKind::none);
    fixture.pause(32'000'000);
    assert(fixture.send(leftwardPivot).auxiliary.kind == AuxiliaryKind::rotateBegan);
    fixture.send(report({}));

    fixture.send(horizontalPair);
    assert(fixture.send(report({{1, 2950, 900}, {2, 3130, 850}})).auxiliary.kind ==
           AuxiliaryKind::rotateBegan);
    fixture.send(report({}));

    fixture.send(horizontalPair);
    assert(fixture.send(report({{1, 2925, 826}, {2, 3105, 974}})).auxiliary.kind ==
           AuxiliaryKind::rotateBegan);
    fixture.send(report({}));

    fixture.send(horizontalPair);
    assert(fixture.send(report({{1, 2890, 900}, {2, 3190, 900}})).pinch.phase == PinchPhase::began);
    fixture.send(report({}));

    fixture.send(horizontalPair);
    assert(fixture.send(report({{1, 2950, 950}, {2, 3130, 950}})).scrollPhase == ScrollPhase::began);
}

void testEdgeOnsetWaitsForLaggingFingerBeforePinch()
{
    using protoarc::AuxiliaryKind;
    using protoarc::PinchPhase;
    using protoarc::ScrollPhase;
    Fixture fixture;
    protoarc::GestureSettings settings;
    settings.twoFingerRotate = true;
    settings.rotateStartAngle = 4;
    settings.rotateStartTravel = 0.6;
    settings.notificationCenter = true;
    settings.notificationEdgeWidth = 20;
    settings.notificationSwipeDistance = 6;
    settings.notificationFingerTravel = 2;
    fixture.setSettings(settings);
    fixture.setAuxiliaryAvailable(true);

    fixture.send(report({{1, 3130, 900}}));
    const auto anchor = report({{1, 3130, 900}, {2, 2950, 900}});
    fixture.send(anchor);
    fixture.pause(180'000'000);
    fixture.send(anchor);
    for (const uint16_t x : std::array<uint16_t, 4>{2930, 2910, 2890, 2870}) {
        const auto leading = fixture.send(report({{1, 3130, 900}, {2, x, 900}}));
        assert(leading.pinch.phase == PinchPhase::none && leading.auxiliary.kind == AuxiliaryKind::none &&
               leading.scrollPhase == ScrollPhase::none);
    }
    fixture.send(report({{1, 3114, 904}, {2, 2850, 902}}));
    fixture.send(report({{1, 3074, 904}, {2, 2820, 902}}));
    assert(fixture.send(report({{1, 3020, 904}, {2, 2795, 902}})).auxiliary.kind ==
           AuxiliaryKind::notificationCenter);
    fixture.send(report({}));

    // If the second finger stays still, the pending pinch may start on expiry.
    fixture.send(anchor);
    const auto unilateral = report({{1, 3130, 900}, {2, 2890, 900}});
    assert(fixture.send(unilateral).pinch.phase == PinchPhase::none);
    fixture.pause(32'000'000);
    assert(fixture.send(unilateral).pinch.phase == PinchPhase::began);
    fixture.send(report({}));

    fixture.send(anchor);
    assert(fixture.send(report({{1, 3190, 900}, {2, 2890, 900}})).pinch.phase == PinchPhase::began);
    fixture.send(report({}));

    fixture.send(report({{1, 2100, 900}, {2, 1920, 900}}));
    assert(fixture.send(report({{1, 2100, 900}, {2, 1860, 900}})).pinch.phase == PinchPhase::began);
}

void testEdgeOnsetToleratesBriefVerticalDrift()
{
    using protoarc::AuxiliaryKind;
    using protoarc::PinchPhase;
    using protoarc::ScrollPhase;
    Fixture fixture;
    protoarc::GestureSettings settings;
    settings.twoFingerRotate = true;
    settings.notificationCenter = true;
    settings.notificationEdgeWidth = 20;
    settings.notificationSwipeDistance = 6;
    settings.notificationFingerTravel = 2;
    fixture.setSettings(settings);
    fixture.setAuxiliaryAvailable(true);

    const auto anchor = report({{1, 2950, 900}, {2, 3130, 900}});
    fixture.send(anchor);
    const auto drift = fixture.send(report({{1, 2939, 935}, {2, 3130, 900}}));
    assert(drift.scrollPhase == ScrollPhase::none && drift.auxiliary.kind == AuxiliaryKind::none);
    const auto settling = fixture.send(report({{1, 2924, 928}, {2, 3118, 903}}));
    assert(settling.pinch.phase == PinchPhase::none && settling.auxiliary.kind == AuxiliaryKind::none);
    fixture.send(report({{1, 2880, 920}, {2, 3080, 913}}));
    fixture.send(report({{1, 2840, 917}, {2, 3040, 915}}));
    assert(fixture.send(report({{1, 2800, 913}, {2, 2990, 911}})).auxiliary.kind ==
           AuxiliaryKind::notificationCenter);
    fixture.send(report({}));

    fixture.send(anchor);
    const auto vertical = fixture.send(report({{1, 2949, 940}, {2, 3129, 936}}));
    assert(vertical.scrollPhase == ScrollPhase::began && vertical.auxiliary.kind == AuxiliaryKind::none);
    fixture.send(report({}));

    fixture.send(anchor);
    assert(fixture.send(report({{1, 2990, 900}, {2, 3170, 900}})).scrollPhase == ScrollPhase::began);
}

void testLiteralRimWaitsForNearFingerToCatchUp()
{
    using protoarc::AuxiliaryKind;
    using protoarc::PinchPhase;
    using protoarc::ScrollPhase;
    Fixture fixture;
    protoarc::GestureSettings settings;
    settings.twoFingerRotate = true;
    settings.rotateStartAngle = 4;
    settings.rotateStartTravel = 0.6;
    settings.notificationCenter = true;
    settings.notificationEdgeWidth = 20;
    settings.notificationSwipeDistance = 6;
    settings.notificationFingerTravel = 2;
    fixture.setSettings(settings);
    fixture.setAuxiliaryAvailable(true);

    for (const uint16_t inner : std::array<uint16_t, 2>{2800, 2740}) {
        fixture.send(report({{1, 3200, 900}, {2, inner, 906}}));
        for (int step = 1; step <= 25; ++step) {
            const auto travel = step < 9 ? step * 8 : 72;
            const auto x = static_cast<uint16_t>(inner - travel);
            const auto lead = fixture.send(report({{2, x, 912}, {1, 3200, 901}}));
            assert(lead.pinch.phase == PinchPhase::none && lead.scrollPhase == ScrollPhase::none &&
                   lead.auxiliary.kind == AuxiliaryKind::none);
        }
        const auto catchUp = fixture.send(report({{1, 3185, 901}, {2, static_cast<uint16_t>(inner - 95), 912}}));
        assert(catchUp.scrollPhase == ScrollPhase::none && catchUp.auxiliary.kind == AuxiliaryKind::none);
        fixture.send(report({{1, 3150, 903}, {2, static_cast<uint16_t>(inner - 125), 913}}));
        const auto commit = fixture.send(report({{1, 3110, 904}, {2, static_cast<uint16_t>(inner - 160), 914}}));
        assert(commit.auxiliary.kind == AuxiliaryKind::notificationCenter && commit.pinch.phase == PinchPhase::none);
        fixture.send(report({}));
    }

    const auto anchor = report({{1, 3200, 900}, {2, 2800, 900}});
    const auto onlyInner = report({{1, 3200, 900}, {2, 2740, 900}});
    fixture.send(anchor);
    assert(fixture.send(onlyInner).auxiliary.kind == AuxiliaryKind::none);
    fixture.pause(232'000'000);
    const auto timedOut = fixture.send(onlyInner);
    assert(timedOut.pinch.phase == PinchPhase::began && timedOut.auxiliary.kind == AuxiliaryKind::none);
    fixture.send(report({}));

    fixture.send(anchor);
    assert(fixture.send(report({{1, 3200, 900}, {2, 2860, 900}})).pinch.phase == PinchPhase::began);
    fixture.send(report({}));

    fixture.send(anchor);
    assert(fixture.send(report({{1, 3200, 900}, {2, 2800, 820}})).auxiliary.kind == AuxiliaryKind::rotateBegan);
}

void testLiteralRimAllowsBroaderSideBySidePlacement()
{
    using protoarc::AuxiliaryKind;
    using protoarc::ScrollPhase;
    Fixture fixture;
    protoarc::GestureSettings settings;
    settings.notificationCenter = true;
    settings.notificationEdgeWidth = 20;
    settings.notificationSwipeDistance = 6;
    settings.notificationFingerTravel = 2;
    fixture.setSettings(settings);
    fixture.setAuxiliaryAvailable(true);

    fixture.send(report({{1, 3200, 900}, {2, 2640, 900}}));
    const auto pair = fixture.pairDebugState();
    assert(pair.nearEdgeMM == 0 && pair.farEdgeMM == 28 && pair.notificationOrigin == 3);
    const auto moving = fixture.send(report({{1, 3160, 900}, {2, 2600, 900}}));
    assert(moving.scrollPhase == ScrollPhase::none && moving.auxiliary.kind == AuxiliaryKind::none);
    fixture.send(report({{1, 3120, 900}, {2, 2560, 900}}));
    assert(fixture.send(report({{1, 3080, 900}, {2, 2520, 900}})).auxiliary.kind == AuxiliaryKind::notificationCenter);
    fixture.send(report({}));

    // Both must still move left at the rim, with horizontal dominance.
    fixture.send(report({{1, 3200, 900}, {2, 2640, 900}}));
    assert(fixture.send(report({{1, 3200, 900}, {2, 2500, 900}})).auxiliary.kind == AuxiliaryKind::none);
    fixture.send(report({}));

    fixture.send(report({{1, 3200, 900}, {2, 2640, 900}}));
    const auto diagonal = fixture.send(report({{1, 3160, 945}, {2, 2600, 945}}));
    assert(diagonal.scrollPhase == ScrollPhase::began && diagonal.auxiliary.kind == AuxiliaryKind::none);
    fixture.send(report({}));

    fixture.send(report({{1, 3200, 900}, {2, 2580, 900}}));
    assert(fixture.send(report({{1, 3160, 900}, {2, 2540, 900}})).scrollPhase == ScrollPhase::began);
    fixture.send(report({}));

    fixture.send(report({{1, 3100, 900}, {2, 2640, 900}}));
    assert(fixture.send(report({{1, 3060, 900}, {2, 2600, 900}})).scrollPhase == ScrollPhase::began);
}

void testNotificationDismissalOnlyWhileVisible()
{
    using protoarc::AuxiliaryKind;
    using protoarc::ScrollPhase;
    Fixture fixture;
    protoarc::GestureSettings settings;
    settings.notificationCenter = true;
    settings.notificationSwipeDistance = 6;
    settings.notificationFingerTravel = 2;
    fixture.setSettings(settings);
    fixture.setAuxiliaryAvailable(true);

    const auto middle = report({{1, 1000, 900}, {2, 1200, 900}});
    const auto smallRight = report({{1, 1035, 900}, {2, 1235, 900}});
    const auto right = report({{1, 1130, 900}, {2, 1330, 900}});
    fixture.send(middle);
    const auto hiddenScroll = fixture.send(right);
    assert(hiddenScroll.scrollPhase == ScrollPhase::began && hiddenScroll.auxiliary.kind == AuxiliaryKind::none);
    fixture.send(report({}));

    fixture.setNotificationCenterVisible(true);
    fixture.send(middle);
    assert(fixture.pairDebugState().notificationOrigin == 4);
    const auto preview = fixture.send(smallRight);
    assert(preview.scrollPhase == ScrollPhase::none && preview.auxiliary.kind == AuxiliaryKind::none);
    const auto dismiss = fixture.send(right);
    assert(dismiss.auxiliary.kind == AuxiliaryKind::notificationCenter && dismiss.auxiliary.value == 1);
    assert(dismiss.scrollPhase == ScrollPhase::none);
    assert(fixture.send(report({{1, 1130, 900}})).auxiliary.kind == AuxiliaryKind::none);
    fixture.send(right);
    const auto continued = fixture.send(report({{1, 1280, 900}, {2, 1480, 900}}));
    assert(continued.auxiliary.kind == AuxiliaryKind::none && continued.scrollPhase == ScrollPhase::none);
    fixture.send(report({}));

    fixture.setNotificationCenterVisible(false);
    fixture.send(report({{1, 3150, 900}, {2, 3120, 900}}));
    const auto open = fixture.send(report({{1, 3020, 900}, {2, 2990, 900}}));
    assert(open.auxiliary.kind == AuxiliaryKind::notificationCenter && open.auxiliary.value == 0);
    fixture.send(report({}));

    fixture.setNotificationCenterVisible(true);
    settings.notificationCenter = false;
    fixture.setSettings(settings);
    fixture.send(middle);
    assert(fixture.send(right).scrollPhase == ScrollPhase::began);
}

void testNotificationDismissalKeepsTouchStateAndOtherGestures()
{
    using protoarc::AuxiliaryKind;
    using protoarc::PinchPhase;
    using protoarc::ScrollPhase;
    Fixture fixture;
    protoarc::GestureSettings settings;
    settings.notificationCenter = true;
    settings.twoFingerRotate = true;
    settings.notificationSwipeDistance = 6;
    settings.notificationFingerTravel = 2;
    fixture.setSettings(settings);
    fixture.setAuxiliaryAvailable(true);
    const auto pair = report({{1, 1000, 900}, {2, 1200, 900}});
    const auto right = report({{1, 1130, 900}, {2, 1330, 900}});

    // A state change while the first finger is already down cannot arm dismissal.
    fixture.send(report({{1, 1000, 900}}));
    fixture.setNotificationCenterVisible(true);
    fixture.send(pair);
    assert(fixture.send(right).scrollPhase == ScrollPhase::began);
    fixture.send(report({}));

    fixture.send(pair);
    assert(fixture.send(report({{1, 1035, 900}, {2, 1235, 900}})).scrollPhase == ScrollPhase::none);
    fixture.setNotificationCenterVisible(false);
    fixture.setNotificationCenterVisible(true);
    const auto abandoned = fixture.send(right);
    assert(abandoned.scrollPhase == ScrollPhase::began && abandoned.auxiliary.kind == AuxiliaryKind::none);
    fixture.send(report({}));

    fixture.send(pair);
    assert(fixture.send(report({{1, 870, 900}, {2, 1070, 900}})).scrollPhase == ScrollPhase::began);
    fixture.send(report({}));

    fixture.send(pair);
    const auto diagonal = fixture.send(report({{1, 1090, 980}, {2, 1290, 980}}));
    assert(diagonal.scrollPhase == ScrollPhase::began && diagonal.auxiliary.kind == AuxiliaryKind::none);
    fixture.send(report({}));

    fixture.send(pair);
    const auto pinch = fixture.send(report({{1, 960, 900}, {2, 1240, 900}}));
    assert(pinch.pinch.phase == PinchPhase::began);
    fixture.send(report({}));

    fixture.send(pair);
    const auto turn = fixture.send(report({{1, 1005, 940}, {2, 1195, 860}}));
    assert(turn.auxiliary.kind == AuxiliaryKind::rotateBegan);
    fixture.send(report({}));

    fixture.setAuxiliaryAvailable(false);
    fixture.send(pair);
    assert(fixture.send(right).scrollPhase == ScrollPhase::began);
}

void testUnavailableAuxiliaryGesturesDoNotConsumeInput()
{
    using protoarc::AuxiliaryKind;
    Fixture fixture;
    protoarc::GestureSettings settings;
    settings.twoFingerRotate = true;
    settings.smartZoom = true;
    settings.notificationCenter = true;
    fixture.setSettings(settings);

    const auto pair = report({{1, 1000, 700}, {2, 1200, 700}});
    fixture.send(pair);
    assert(fixture.send(report({})).tapButton == protoarc::GestureEngine::rightButton);
    assert(!fixture.auxiliaryPending());

    fixture.send(pair);
    const auto movement = fixture.send(report({{1, 1040, 755}, {2, 1220, 685}}));
    assert(movement.auxiliary.kind == AuxiliaryKind::none && movement.scrollX != 0);
    fixture.send(report({}));

    fixture.send(report({{1, 3150, 700}, {2, 3100, 1000}}));
    const auto edge = fixture.send(report({{1, 2900, 700}, {2, 2850, 1000}}));
    assert(edge.auxiliary.kind == AuxiliaryKind::none && edge.scrollX != 0);
    fixture.send(report({}));

    fixture.setAuxiliaryAvailable(true);
    fixture.send(pair);
    assert(fixture.send(report({})).tapButton == 0 && fixture.auxiliaryPending());
    fixture.setAuxiliaryAvailable(false);
    assert(fixture.tick().tapButton == protoarc::GestureEngine::rightButton && !fixture.auxiliaryPending());

    fixture.setAuxiliaryAvailable(true);
    fixture.send(pair);
    const auto rotate = fixture.send(report({{1, 1010, 735}, {2, 1190, 665}}));
    assert(rotate.auxiliary.kind == AuxiliaryKind::rotateBegan);
    fixture.setAuxiliaryAvailable(false);
    const auto cancel = fixture.send(report({{1, 1020, 760}, {2, 1180, 640}}));
    assert(cancel.auxiliary.kind == AuxiliaryKind::rotateCancelled);
    fixture.setAuxiliaryAvailable(true);
    const auto resume = fixture.send(report({{1, 1030, 770}, {2, 1170, 630}}));
    assert(resume.auxiliary.kind == AuxiliaryKind::none);
    fixture.send(report({}));
}

void testDirectionalSwipePreventsMiddleTap()
{
    using protoarc::Command;
    using protoarc::SwipeGesturePhase;
    Fixture fixture;
    protoarc::GestureSettings settings;
    settings.threeFingerMiddleClick = true;
    fixture.setSettings(settings);

    const auto three = report({{1, 800, 700}, {2, 1000, 700}, {3, 1200, 700}});
    fixture.send(three);
    assert(fixture.send(report({})).tapButton == protoarc::GestureEngine::middleButton);
    fixture.send(three);
    const auto shortSwipe = fixture.send(report({{1, 833, 700}, {2, 1033, 700}, {3, 1233, 700}}));
    assert(shortSwipe.swipe.phase == SwipeGesturePhase::began);
    const auto cancelledCommit = fixture.send(report({}));
    assert(cancelledCommit.swipe.releaseCommand == Command::none && cancelledCommit.tapButton == 0);

    settings.swipeDistance = 3;
    settings.tapMaxTravel = 6;
    settings.continuousSwipeStart = 5;
    fixture.setSettings(settings);
    fixture.send(three);
    const auto discrete = fixture.send(report({{1, 880, 700}, {2, 1080, 700}, {3, 1280, 700}}));
    assert(discrete.swipe.phase == SwipeGesturePhase::none && discrete.command == Command::swipeRight);
    const auto afterDiscrete = fixture.send(report({{1, 920, 700}, {2, 1120, 700}, {3, 1320, 700}}));
    assert(afterDiscrete.swipe.phase == SwipeGesturePhase::none && afterDiscrete.command == Command::none);
    assert(fixture.send(report({})).tapButton == 0);
}

void testSwipeArbitrationWhenFourthFingerArrives()
{
    using protoarc::Command;
    using protoarc::SwipeGesturePhase;
    Fixture fixture;
    const auto three = report({{1, 800, 700}, {2, 1000, 700}, {3, 1200, 700}});
    fixture.send(three);
    assert(fixture.send(report({{1, 840, 700}, {2, 1040, 700}, {3, 1240, 700}})).swipe.phase ==
           SwipeGesturePhase::began);
    const auto replaced = fixture.send(report({{1, 840, 700}, {2, 1040, 700}, {3, 1240, 700}, {4, 1440, 700}}));
    assert(replaced.swipe.phase == SwipeGesturePhase::cancelled && replaced.swipe.replacedByFourFinger);
    const auto four = fixture.send(report({{1, 1110, 700}, {2, 1310, 700}, {3, 1510, 700}, {4, 1710, 700}}));
    assert(four.swipe.phase == SwipeGesturePhase::began && four.command == Command::swipeRight);
    assert(fixture.send(report({})).swipe.releaseCommand == Command::swipeRight);

    fixture.send(report({{1, 660, 500}, {2, 1460, 500}, {3, 660, 1100}}));
    const auto shapePreview = fixture.send(report({{1, 700, 500}, {2, 1500, 500}, {3, 700, 1100}}));
    assert(shapePreview.swipe.phase == SwipeGesturePhase::began);
    const auto shapeTakeover = fixture.send(report({{1, 700, 500}, {2, 1500, 500}, {3, 700, 1100}, {4, 1500, 1100}}));
    assert(shapeTakeover.swipe.replacedByFourFinger);
    const auto spread = fixture.send(report({{4, 1630, 1230}, {3, 570, 1230}, {2, 1630, 370}, {1, 570, 370}}));
    assert(spread.fourFinger.phase == SwipeGesturePhase::began && spread.swipe.phase == SwipeGesturePhase::none);
    assert(fixture.send(report({})).fourFinger.commit);

    fixture.send(three);
    assert(fixture.send(report({{1, 1070, 700}, {2, 1270, 700}, {3, 1470, 700}})).command == Command::swipeRight);
    const auto extraFinger = fixture.send(report({{1, 1070, 700}, {2, 1270, 700}, {3, 1470, 700}, {4, 1600, 700}}));
    assert(extraFinger.swipe.phase == SwipeGesturePhase::none);
    const auto reversed = fixture.send(report({{1, 820, 700}, {2, 1020, 700}, {3, 1220, 700}, {4, 1600, 700}}));
    assert(reversed.swipe.phase == SwipeGesturePhase::changed && reversed.swipe.displacement == 20);
    const auto finish = fixture.send(report({{1, 820, 700}, {2, 1020, 700}, {4, 1600, 700}}));
    assert(finish.swipe.phase == SwipeGesturePhase::ended && finish.swipe.releaseCommand == Command::none);
    fixture.send(report({}));
}

void testFourthFingerWaitAndRestingEdge()
{
    Fixture fixture;
    protoarc::GestureSettings settings;
    settings.fourthFingerWait = .1;
    settings.restingEdge = 8;
    fixture.setSettings(settings);
    fixture.send(report({{1, 800, 700}, {2, 1000, 700}, {3, 1200, 700}}));
    const auto waiting = fixture.send(report({{1, 750, 700}, {2, 950, 700}, {3, 1150, 700}}));
    assert(waiting.swipe.phase == protoarc::SwipeGesturePhase::none);
    fixture.send(report({{1, 750, 700}, {2, 950, 700}, {3, 1150, 700}, {4, 1350, 700}}));
    const auto four = fixture.send(report({{1, 700, 700}, {2, 900, 700}, {3, 1100, 700}, {4, 1300, 700}}));
    assert(four.swipe.phase == protoarc::SwipeGesturePhase::began);
    assert(fixture.expire().swipe.phase == protoarc::SwipeGesturePhase::cancelled);

    const auto resting = fixture.send(report({{1, 1500, 1960}}));
    assert(resting.rawContactCount == 1 && resting.confidentContactCount == 1 && resting.activeContactCount == 0);
    fixture.send(report({{1, 1500, 1940}, {2, 900, 900}}));
    assert(fixture.send(report({{1, 1520, 1920}, {2, 930, 900}})).deltaX == pointerTravel(30));
    assert(fixture.send(report({{1, 1520, 1860}, {2, 930, 900}})).activeContactCount == 2);
}

void testRejectsWrongReport()
{
    protoarc::GestureEngine engine;
    protoarc::Output output;
    auto invalid = report({});
    invalid[0] = 1;
    assert(!engine.update(invalid.data(), invalid.size(), 0, output));
    invalid[0] = 2;
    invalid[19] = 5;
    assert(!engine.update(invalid.data(), invalid.size(), 0, output));
    assert(output.rawContactCount == 5);
    assert(!engine.update(nullptr, 19, 0, output));
}

} // namespace

int main()
{
    testPointerAndPhysicalClick();
    testFractionalPointerTravel();
    testTwoFingerScrollAndLift();
    testSlowScrollPreservesSublineMotion();
    testScrollPhysicalTravelIgnoresAcceleration();
    testPhysicalRightClickZone();
    testDragWithAnAnchoringThumb();
    testDragWithTwoFingersAtPress();
    testPinchAndScrollClassification();
    testFourFingerShape();
    testAsymmetricFourFingerShape();
    testSwipeCommands();
    testMomentumStartsDecaysAndCancels();
    testTaps();
    testTuningAppliesOnNewTouch();
    testConfiguredClickAndDrag();
    testConfiguredAuxiliaryGestures();
    testRotationAroundOneFinger();
    testRotationSurvivesBriefContactLoss();
    testNotificationWithInsetFinger();
    testMovingNotificationSwipeSurvivesBriefContactLoss();
    testCoherentNotificationSwipeTakesPriorityAtEdge();
    testEdgeOnsetWaitsForLaggingFingerBeforePinch();
    testEdgeOnsetToleratesBriefVerticalDrift();
    testLiteralRimWaitsForNearFingerToCatchUp();
    testLiteralRimAllowsBroaderSideBySidePlacement();
    testNotificationDismissalOnlyWhileVisible();
    testNotificationDismissalKeepsTouchStateAndOtherGestures();
    testUnavailableAuxiliaryGesturesDoNotConsumeInput();
    testDirectionalSwipePreventsMiddleTap();
    testSwipeArbitrationWhenFourthFingerArrives();
    testFourthFingerWaitAndRestingEdge();
    testRejectsWrongReport();
}
