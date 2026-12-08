import AppKit
import CoreGraphics
import Dispatch
import Foundation
import IOKit

/// Delivers scroll input produced by the paired trackpad. Keep calls on one
/// serial queue. Each amount is signed Q8 lines, positive for finger right/down.
final class PageScrollEmitter {
    typealias PhysicalTravel = (x: Int32, y: Int32)

    enum Phase: UInt64 {
        case began = 1
        case changed = 2
        case ended = 3
        case cancelled = 4
        case momentumBegan = 5
        case momentumChanged = 6
        case momentumEnded = 7
    }

    private enum Stream {
        case idle, pendingTouch, touch, momentum
    }

    struct ScrollProfile {
        struct Curve {
            let index: Double
            let linear: Double
            let quadratic: Double
            let cubic: Double
            let quartic: Double
            let linearStart: Double
            let rootStart: Double

            init(settings: [String: NSNumber]) {
                func fixed(_ key: String) -> Double { (settings[key]?.doubleValue ?? 0) / 65536 }
                index = fixed("HIDAccelIndex")
                linear = fixed("HIDAccelGainLinear")
                quadratic = fixed("HIDAccelGainParabolic")
                cubic = fixed("HIDAccelGainCubic")
                quartic = fixed("HIDAccelGainQuartic")
                linearStart = fixed("HIDAccelTangentSpeedLinear")
                rootStart = fixed("HIDAccelTangentSpeedParabolicRoot")
            }

            init(interpolating lower: Curve, with upper: Curve, at index: Double) {
                let fraction = upper.index > lower.index ? (index - lower.index) / (upper.index - lower.index) : 0
                func interpolate(_ a: Double, _ b: Double) -> Double { a + fraction * (b - a) }
                self.index = index
                linear = interpolate(lower.linear, upper.linear)
                quadratic = interpolate(lower.quadratic, upper.quadratic)
                cubic = interpolate(lower.cubic, upper.cubic)
                quartic = interpolate(lower.quartic, upper.quartic)
                linearStart = interpolate(lower.linearStart, upper.linearStart)
                rootStart = interpolate(lower.rootStart, upper.rootStart)
            }

            func output(_ speed: Double) -> Double {
                let linearBoundary = linearStart > 0 ? linearStart : .infinity
                let rootBoundary = rootStart > 0 ? rootStart : .infinity
                let firstBoundary = min(linearBoundary, rootBoundary)
                if speed <= firstBoundary { return polynomial(speed) }
                let slope = derivative(firstBoundary)
                let value = polynomial(firstBoundary)
                let rootValue = value + (rootBoundary - firstBoundary) * slope
                if speed <= rootBoundary { return value + (speed - firstBoundary) * slope }
                return sqrt(max(0, rootValue * (rootValue + 2 * slope * (speed - rootBoundary))))
            }

            private func polynomial(_ speed: Double) -> Double {
                let q = quadratic * speed
                let c = cubic * speed
                let t = quartic * speed
                return linear * speed + q * q + c * c * c + t * t * t * t
            }

            private func derivative(_ speed: Double) -> Double {
                let q = quadratic * speed
                let c = cubic * speed
                let t = quartic * speed
                return linear + 2 * quadratic * q + 3 * cubic * c * c + 4 * quartic * t * t * t
            }
        }

        // The PTP surface reports 20 units/mm. The stream encodes 32 of
        // those units per line, with 256 parts per line.
        private static let surfaceUnitsPerInch = 20.0 * 25.4
        private static let streamUnitsPerSurfaceUnit = 256.0 / 32.0
        private static let referenceReportRate = 67.0
        private static let cursorPointsPerInch = 96.0
        private static let linearPointsPerStreamUnit = cursorPointsPerInch
            / (surfaceUnitsPerInch * streamUnitsPerSurfaceUnit)

        private let curve: Curve
        private let reportRate: Double

        init?(settings: [[String: NSNumber]], index: Double, reportRate: Double = 67) {
            guard index.isFinite, index >= 0, (1...240).contains(reportRate) else { return nil }
            let curves = settings.prefix(64).map(Curve.init(settings:)).filter { $0.linear > 0 }
                .sorted { $0.index < $1.index }
            guard let first = curves.first, let last = curves.last else { return nil }
            let lower = curves.last(where: { $0.index <= index }) ?? first
            let upper = curves.first(where: { $0.index >= index }) ?? last
            curve = Curve(interpolating: lower, with: upper, at: index)
            self.reportRate = reportRate
        }

        func pointsPerUnit(travel: Double, milliseconds: Double) -> Double {
            // Apple measures mean scroll travel over recent samples and
            // shapes it with a report-time-dependent velocity adjustment.
            let rateScale = reportRate / Self.referenceReportRate
            let time = min(max(milliseconds * rateScale, 1), 150)
            let timeFactor = (2 * time * time - 955 * time + 98369) / 65536
            let speed = max(1e-6, travel * timeFactor * rateScale * reportRate
                / (Self.surfaceUnitsPerInch * Self.streamUnitsPerSurfaceUnit))
            let gain = curve.output(speed) / speed
            return Self.linearPointsPerStreamUnit * rateScale * gain
        }
    }

    private struct ScrollSettings {
        let enabled: Bool
        let momentum: Bool
        let profile: ScrollProfile?

        static func read() -> ScrollSettings {
            let parameters = properties("IOHIDSystem", key: "HIDParameters") as? [String: Any] ?? [:]
            let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("ProtoArcDriver"))
            let live = serviceProperties(service, key: "HIDEventServiceProperties") as? [String: Any]
            let builtIn = "AppleMultitouchTrackpadHIDEventDriver"
            let curves = properties(builtIn, key: "HIDScrollAccelCurves") as? [[String: NSNumber]] ?? []
            let reportRate = (properties(builtIn, key: "HIDScrollReportRate") as? NSNumber)?.doubleValue ?? 0
            let preferred = UserDefaults(suiteName: "com.apple.AppleMultitouchTrackpad")
            let slider = (live?["HIDTrackpadScrollAcceleration"] as? NSNumber)?.doubleValue
                ?? (parameters["HIDScrollAcceleration"] as? NSNumber)?.doubleValue ?? 20480
            return ScrollSettings(
                enabled: (parameters["TrackpadScroll"] as? NSNumber)?.boolValue
                    ?? (preferred?.object(forKey: "TrackpadScroll") as? Bool ?? true),
                momentum: (parameters["TrackpadMomentumScroll"] as? NSNumber)?.boolValue
                    ?? (preferred?.object(forKey: "TrackpadMomentumScroll") as? Bool ?? true),
                profile: ScrollProfile(settings: curves, index: slider / 65536,
                                       reportRate: reportRate > 0 ? reportRate / 65536 : 67)
            )
        }

        private static func properties(_ serviceClass: String, key: String) -> Any? {
            let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(serviceClass))
            return serviceProperties(service, key: key)
        }

        private static func serviceProperties(_ service: io_service_t, key: String) -> Any? {
            guard service != 0 else { return nil }
            defer { IOObjectRelease(service) }
            return IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0)?
                .takeRetainedValue()
        }
    }

    struct Axis {
        private static let momentumRateScale = 60.0 / 67.0

        private struct Sample {
            let travel: Double
            let milliseconds: Double
        }

        private var samples: [Sample] = []
        private var previousTime: UInt64 = 0
        private var positive = false
        private var carry = 0.0
        private var gain = 10.0 / 256

        mutating func movement(
            _ q8Lines: Int32, natural: Bool, profile: ScrollProfile? = nil,
            timestamp: UInt64 = 0, momentum: Bool = false
        ) -> Movement {
            let raw = Double(q8Lines)
            if let profile, q8Lines != 0 {
                // Native scrolling scales the acceleration sample by the
                // momentum dispatch rate, then removes that scale from the
                // output. Only the velocity estimate uses the multiplier.
                let sample = momentum ? raw * Self.momentumRateScale : raw
                updateGain(for: sample, timestamp: timestamp, profile: profile)
            }
            let scaledPoints = (natural ? raw : -raw) * gain
            // Quartz's pixel initializer uses 10 points per wheel line.
            // AppKit consumers read whole points even for precise events.
            let accumulated = scaledPoints + carry
            let whole = accumulated.rounded(.towardZero)
            carry = accumulated - whole
            let points = Int32(min(max(whole, Double(Int32.min)), Double(Int32.max)))
            return Movement(points: points, lines: scaledPoints / 10, rawLines: -raw / 256)
        }

        private mutating func updateGain(for raw: Double, timestamp: UInt64, profile: ScrollProfile) {
            let nextPositive = raw > 0
            let elapsed = previousTime != 0 && timestamp > previousTime
                ? Double(timestamp - previousTime) / 1e6 : 500
            if nextPositive != positive || elapsed >= 500 {
                samples.removeAll(keepingCapacity: true)
            }
            previousTime = timestamp
            positive = nextPositive
            if samples.count == 8 { samples.removeFirst() }
            samples.append(Sample(travel: abs(raw), milliseconds: elapsed))

            var travel = 0.0
            var milliseconds = 0.0
            var count = 0.0
            for sample in samples.reversed() {
                travel += sample.travel
                milliseconds += min(sample.milliseconds, 150)
                count += 1
                if milliseconds >= 500 || sample.milliseconds > 150 { break }
            }
            let nextGain = profile.pointsPerUnit(travel: travel / count, milliseconds: milliseconds / count)
            if nextGain.isFinite && nextGain > 0 { gain = nextGain }
        }
    }

    struct Movement {
        var points: Int32 = 0
        var lines: Double = 0
        var rawLines: Double = 0
    }

    private static let momentumContinuation = CGMomentumScrollPhase(rawValue: 2)!

    private let source = CGEventSource(stateID: .combinedSessionState)
    private let tuning: TrackpadTuning?
    private var stream = Stream.idle
    private var allowsMomentum = false
    private var horizontalAxis = Axis()
    private var verticalAxis = Axis()
    private var natural = true
    private var activeProfile: ScrollProfile?
    private var settings = ScrollSettings(enabled: true, momentum: true, profile: nil)
    private var nextSettingsCheck = DispatchTime(uptimeNanoseconds: 0)
    private var quickSwipe: QuickSwipe?

    init(tuning: TrackpadTuning? = nil) {
        self.tuning = tuning
    }

    private struct QuickSwipe {
        let process: pid_t
        let began: UInt64
        let distance: Double
        let duration: UInt64
        var x = 0.0
        var y = 0.0

        init?(tuning: TrackpadTuning?, timestamp: UInt64, hasPhysicalTravel: Bool) {
            guard let tuning, let app = NSWorkspace.shared.frontmostApplication,
                  let bundle = app.bundleIdentifier,
                  ["org.mozilla.firefox", "com.microsoft.edgemac", "com.brave.Browser"].contains(bundle) else {
                return nil
            }
            process = app.processIdentifier
            began = timestamp
            // Physical travel sums two fingers at 20 counts/mm each. Legacy wheel
            // deltas average the fingers and use 256 units per 32 sensor counts.
            let unitsPerMillimeter = hasPhysicalTravel ? 40 : 160 * tuning["scrollSpeed"]
            distance = tuning["browserQuickDistance"] * unitsPerMillimeter
            duration = UInt64(tuning["browserQuickDuration"] * 1_000_000_000)
        }

        mutating func record(horizontal: Int32, vertical: Int32, travel: PhysicalTravel?) {
            if let travel {
                x = Double(travel.x)
                y = Double(travel.y)
            } else {
                x += Double(horizontal)
                y += Double(vertical)
            }
        }

        func navigate(source: CGEventSource, at timestamp: UInt64) -> Bool {
            guard timestamp >= began, timestamp - began <= duration, abs(x) >= distance,
                  abs(x) >= 2 * abs(y), NSWorkspace.shared.frontmostApplication?.processIdentifier == process else {
                return false
            }
            let key: CGKeyCode = x > 0 ? 33 : 30  // Command-[ or Command-]
            guard let down = CGEvent(keyboardEventSource: source, virtualKey: key, keyDown: true),
                  let up = CGEvent(keyboardEventSource: source, virtualKey: key, keyDown: false) else { return false }
            down.flags = .maskCommand
            up.flags = .maskCommand
            down.postToPid(process)
            up.postToPid(process)
            return true
        }
    }

    @discardableResult
    func send(_ phase: Phase, horizontal: Int32, vertical: Int32,
              timestamp: UInt64 = DispatchTime.now().uptimeNanoseconds, nativeAcceleration: Bool = true,
              physicalTravel: PhysicalTravel? = nil) -> Bool {
        guard let source else { return false }

        switch phase {
        case .began:
            guard CGPreflightPostEventAccess(), cancel() else { return false }
            let now = DispatchTime.now()
            if now >= nextSettingsCheck {
                settings = ScrollSettings.read()
                nextSettingsCheck = now + .seconds(1)
            }
            guard settings.enabled else { return false }
            natural = tuning?.naturalScrolling
                ?? (UserDefaults.standard.object(forKey: "com.apple.swipescrolldirection") as? Bool ?? true)
            activeProfile = nativeAcceleration ? settings.profile : nil
            let hasPhysicalTravel = physicalTravel != nil
            quickSwipe = hasPhysicalTravel || nativeAcceleration
                ? QuickSwipe(tuning: tuning, timestamp: timestamp, hasPhysicalTravel: hasPhysicalTravel) : nil
            horizontalAxis = Axis()
            verticalAxis = Axis()
            stream = .pendingTouch
            return postTouchMovement(source: source, horizontal: horizontal, vertical: vertical,
                                     timestamp: timestamp, travel: physicalTravel)
        case .changed:
            guard stream == .pendingTouch || stream == .touch else { return false }
            return postTouchMovement(source: source, horizontal: horizontal, vertical: vertical,
                                     timestamp: timestamp, travel: physicalTravel)
        case .ended, .cancelled:
            guard stream == .pendingTouch || stream == .touch else { return false }
            let started = stream == .touch
            stream = .idle
            if let physicalTravel {
                quickSwipe?.record(horizontal: 0, vertical: 0, travel: physicalTravel)
            }
            if let quickSwipe {
                self.quickSwipe = nil
                let navigated = phase == .ended && quickSwipe.navigate(source: source, at: timestamp)
                allowsMomentum = started && phase == .ended && settings.momentum && !navigated
                return started || navigated
            }
            allowsMomentum = started && phase == .ended && settings.momentum
            guard started else { return false }
            return postTerminal(source: source, touch: phase == .ended ? .ended : .cancelled,
                                momentum: .none, timestamp: timestamp)
        case .momentumBegan:
            guard stream == .idle, allowsMomentum, CGPreflightPostEventAccess(),
                  postMomentumMovement(source: source, phase: .begin,
                                       horizontal: horizontal, vertical: vertical, timestamp: timestamp)
            else { return false }
            allowsMomentum = false
            stream = .momentum
        case .momentumChanged:
            guard stream == .momentum else { return false }
            return postMomentumMovement(source: source, phase: Self.momentumContinuation,
                                        horizontal: horizontal, vertical: vertical, timestamp: timestamp)
        case .momentumEnded:
            guard stream == .momentum else { return false }
            stream = .idle
            return postTerminal(source: source, touch: nil, momentum: .end, timestamp: timestamp)
        }
        return true
    }

    /// End pending UI feedback on disconnect, reports out of order, or shutdown.
    @discardableResult
    func cancel() -> Bool {
        switch stream {
        case .touch:
            return send(.cancelled, horizontal: 0, vertical: 0)
        case .momentum:
            return send(.momentumEnded, horizontal: 0, vertical: 0)
        case .idle, .pendingTouch:
            stream = .idle
            allowsMomentum = false
            quickSwipe = nil
            return true
        }
    }

    private func postTouchMovement(source: CGEventSource, horizontal: Int32, vertical: Int32,
                                   timestamp: UInt64, travel: PhysicalTravel?) -> Bool {
        let x = horizontalAxis.movement(horizontal, natural: natural, profile: activeProfile, timestamp: timestamp)
        let y = verticalAxis.movement(vertical, natural: natural, profile: activeProfile, timestamp: timestamp)
        quickSwipe?.record(horizontal: horizontal, vertical: vertical, travel: travel)
        // History navigation uses the direction in the first precise wheel event.
        guard x.points != 0 || y.points != 0 else { return true }
        let phase: CGScrollPhase? = quickSwipe == nil ? (stream == .pendingTouch ? .began : .changed) : nil
        guard let wheel = Self.makeEvent(source: source, touch: phase, momentum: .none,
                                         x: x, y: y, timestamp: timestamp)
        else { return false }
        post(wheel, touch: phase)
        stream = .touch
        return true
    }

    private func postMomentumMovement(
        source: CGEventSource, phase: CGMomentumScrollPhase,
        horizontal: Int32, vertical: Int32, timestamp: UInt64
    ) -> Bool {
        let x = horizontalAxis.movement(horizontal, natural: natural, profile: activeProfile,
                                        timestamp: timestamp, momentum: true)
        let y = verticalAxis.movement(vertical, natural: natural, profile: activeProfile,
                                      timestamp: timestamp, momentum: true)
        guard let event = Self.makeEvent(source: source, touch: nil, momentum: phase, x: x, y: y, timestamp: timestamp)
        else { return false }
        event.post(tap: .cgSessionEventTap)
        return true
    }

    private func postTerminal(
        source: CGEventSource, touch: CGScrollPhase?, momentum: CGMomentumScrollPhase, timestamp: UInt64
    ) -> Bool {
        guard let event = Self.makeEvent(source: source, touch: touch, momentum: momentum, timestamp: timestamp)
        else { return false }
        post(event, touch: touch)
        return true
    }

    private func post(_ wheel: CGEvent, touch: CGScrollPhase?) {
        let companion = touch.flatMap { Self.makePanCompanion(wheel: wheel, phase: $0) }
        wheel.post(tap: .cgSessionEventTap)
        companion?.post(tap: .cgSessionEventTap)
    }

    /// Build a normal Quartz pixel-scroll event without posting it.
    static func makeEvent(
        source: CGEventSource, touch: CGScrollPhase?, momentum: CGMomentumScrollPhase,
        x: Movement = Movement(), y: Movement = Movement(), timestamp: UInt64 = DispatchTime.now().uptimeNanoseconds
    ) -> CGEvent? {
        guard let event = CGEvent(scrollWheelEvent2Source: source, units: .pixel, wheelCount: 2,
                                  wheel1: y.points, wheel2: x.points, wheel3: 0) else {
            return nil
        }
        event.timestamp = timestamp == 0 ? DispatchTime.now().uptimeNanoseconds : timestamp
        event.setIntegerValueField(.scrollWheelEventIsContinuous, value: 1)
        event.setIntegerValueField(.scrollWheelEventScrollPhase, value: Int64(touch?.rawValue ?? 0))
        event.setIntegerValueField(.scrollWheelEventMomentumPhase, value: Int64(momentum.rawValue))
        event.setIntegerValueField(.scrollWheelEventPointDeltaAxis1, value: Int64(y.points))
        event.setIntegerValueField(.scrollWheelEventPointDeltaAxis2, value: Int64(x.points))
        event.setIntegerValueField(.scrollWheelEventFixedPtDeltaAxis1, value: fixedLines(y.lines))
        event.setIntegerValueField(.scrollWheelEventFixedPtDeltaAxis2, value: fixedLines(x.lines))

        // Keep the published raw and accelerated scalars consistent. AppKit's
        // directionInvertedFromDevice property has no public setter.
        event.setDoubleValueField(.scrollWheelEventRawDeltaAxis1, value: y.rawLines)
        event.setDoubleValueField(.scrollWheelEventRawDeltaAxis2, value: x.rawLines)
        event.setDoubleValueField(.scrollWheelEventAcceleratedDeltaAxis1, value: y.lines)
        event.setDoubleValueField(.scrollWheelEventAcceleratedDeltaAxis2, value: x.lines)
        return event
    }

    private static func fixedLines(_ lines: Double) -> Int64 {
        Int64(min(max(lines * 65536, Double(Int32.min)), Double(Int32.max)))
    }

    static func makePanCompanion(wheel: CGEvent, phase: CGScrollPhase) -> CGEvent? {
        let x = wheel.getIntegerValueField(.scrollWheelEventPointDeltaAxis2)
        let y = wheel.getIntegerValueField(.scrollWheelEventPointDeltaAxis1)
        guard (-2400...2400).contains(x), (-2400...2400).contains(y),
              let companion = GesturePacket.makeEvent(
                .pan, phase: phase, location: wheel.location, timestamp: wheel.timestamp
              ), let panX = CGEventField(rawValue: 116), let panY = CGEventField(rawValue: 119)
        else { return nil }

        // Pan coordinates use five units for every three wheel points.
        companion.setDoubleValueField(panX, value: Double(x) * 5 / 3)
        companion.setDoubleValueField(panY, value: Double(y) * 5 / 3)
        return companion
    }
}

/// Builds the undocumented Quartz packet that AppKit expects for gesture events.
/// The gesture fields follow an empty digitizer queue.
enum GesturePacket {
    enum Kind {
        case pan
        case magnify(Float)
        case rotate(Float)
        case smartMagnify

        var subtype: UInt32 {
            switch self {
            case .pan: return 6
            case .magnify: return 8
            case .rotate: return 5
            case .smartMagnify: return 22
            }
        }

        var amountField: (UInt8, Float)? {
            switch self {
            case .magnify(let value): return (0x71, value)
            case .rotate(let value): return (0x72, value)
            case .pan, .smartMagnify: return nil
            }
        }
    }

    static func makeEvent(
        _ kind: Kind, phase: CGScrollPhase?, location: CGPoint, timestamp: UInt64
    ) -> CGEvent? {
        switch kind {
        case .smartMagnify:
            guard phase == nil else { return nil }
        case .pan, .magnify, .rotate:
            guard phase == .began || phase == .changed || phase == .ended || phase == .cancelled
            else { return nil }
        }
        guard let base = CGEvent(source: nil), let gestureType = CGEventType(rawValue: 29)
        else { return nil }

        base.type = gestureType
        base.flags = .maskNonCoalesced
        base.timestamp = timestamp
        base.location = location
        guard let raw = base.data else { return nil }

        // The serialized event places the HID queue before the gesture fields.
        // Verify the expected zero-valued tail before replacing it.
        let tail = [UInt8(0x6E), 0x6F, 0x70, 0x84, 0x85]
        var defaults = Data()
        for field in tail {
            appendGestureField(field, value: 0, to: &defaults)
        }
        var packet = raw as Data
        guard packet.count >= defaults.count, packet.suffix(defaults.count) == defaults else { return nil }
        packet.removeLast(defaults.count)

        let queue = emptyDigitizerQueue(timestamp: timestamp)
        appendBytes(UInt16(queue.count).bigEndian, to: &packet)
        packet.append(contentsOf: [0x10, 0x6D]) // byte array, flattened IOHID queue
        packet.append(queue)
        for field in tail {
            let value: UInt32
            switch field {
            case 0x6E: value = kind.subtype
            case 0x84: value = phase?.rawValue ?? 0
            default: value = 0
            }
            appendGestureField(field, value: value, to: &packet)
        }
        if let (field, amount) = kind.amountField {
            appendGestureField(field, value: amount.bitPattern, type: 0xC0, to: &packet)
        }
        for field: UInt8 in [0x8B, 0x8C] {
            appendGestureField(field, value: 0, type: 0xC0, to: &packet)
        }

        return CGEvent(withDataAllocator: nil, data: packet as CFData)
    }

    private static func emptyDigitizerQueue(timestamp: UInt64) -> Data {
        let collection: UInt32 = 1 << 1
        let digitizerSize: UInt32 = 96
        let senderTokenSize: UInt32 = 72
        let tokenLength: UInt32 = 40
        var queue = Data()

        // Queue header, followed by its empty hand collection and sender token.
        appendBytes(timestamp.littleEndian, to: &queue)
        appendBytes(UInt64(0), to: &queue)
        appendBytes(collection.littleEndian, to: &queue)
        appendBytes(UInt32(2).littleEndian, to: &queue)

        appendBytes(digitizerSize.littleEndian, to: &queue)
        appendBytes(UInt32(11).littleEndian, to: &queue) // Digitizer record.
        appendBytes(timestamp.littleEndian, to: &queue)
        appendBytes(collection.littleEndian, to: &queue)
        queue.append(Data(count: 16)) // Position and transducer index.
        appendBytes(UInt32(3).littleEndian, to: &queue) // Hand transducer.
        queue.append(Data(count: Int(digitizerSize) - 40))

        appendBytes(senderTokenSize.littleEndian, to: &queue)
        appendBytes(UInt32(1).littleEndian, to: &queue) // Vendor-defined record.
        queue.append(Data(count: 12)) // Timestamp and options.
        appendBytes(UInt16(0xFF00).littleEndian, to: &queue)
        appendBytes(UInt16(0x1777).littleEndian, to: &queue)
        appendBytes(UInt32(1).littleEndian, to: &queue)
        appendBytes(tokenLength.littleEndian, to: &queue)
        queue.append(Data(count: Int(tokenLength)))
        return queue
    }

    private static func appendGestureField(
        _ field: UInt8, value: UInt32, type: UInt8 = 0x40, to packet: inout Data
    ) {
        packet.append(contentsOf: [0, 1, type, field])
        appendBytes(value.bigEndian, to: &packet)
    }

    private static func appendBytes<T: FixedWidthInteger>(_ value: T, to packet: inout Data) {
        withUnsafeBytes(of: value) { packet.append(contentsOf: $0) }
    }
}
