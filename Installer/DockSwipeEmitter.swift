import CoreGraphics
import Dispatch
import Foundation

/// Delivers the actual trackpad gesture's progress through the
/// WindowServer's session event stream. Call from one serial context.
final class DockSwipeEmitter {
    enum Axis: Int64 {
        case horizontal = 1
        case vertical = 2
        case scale = 3
    }

    enum Phase: Int64 {
        case began = 1
        case changed = 2
        case ended = 4
        case cancelled = 8
    }

    struct ScaleRelease {
        static let stepCount = 4
        static let stepInterval = DispatchTimeInterval.milliseconds(15)
        static let endInterval = DispatchTimeInterval.milliseconds(8)
        static let timeout = DispatchTimeInterval.milliseconds(150)

        let start: Double
        let target: Double

        init?(progress: Double) {
            let targetMagnitude = 1.25
            guard progress.isFinite, progress != 0, abs(progress) < targetMagnitude else { return nil }
            start = progress
            target = progress > 0 ? targetMagnitude : -targetMagnitude
        }

        func progress(at step: Int) -> Double {
            let fraction = Double(step) / Double(Self.stepCount)
            let eased = fraction * fraction * (3 - 2 * fraction)
            return start + (target - start) * eased
        }
    }

    private enum Field {
        static let hidType = CGEventField(rawValue: 110)!
        static let axisHint = CGEventField(rawValue: 119)!
        static let axis = CGEventField(rawValue: 123)!
        static let progress = CGEventField(rawValue: 124)!
        static let velocityX = CGEventField(rawValue: 129)!
        static let velocityY = CGEventField(rawValue: 130)!
        static let phase = CGEventField(rawValue: 132)!
        static let secondaryPhase = CGEventField(rawValue: 134)!
        static let progressBits = CGEventField(rawValue: 135)!
        static let invertedFromDevice = CGEventField(rawValue: 136)!
        static let secondaryAxisHint = CGEventField(rawValue: 139)!
        static let secondaryAxis = CGEventField(rawValue: 165)!
    }

    private static let dockControl = CGEventType(rawValue: 30)!
    private static let companionGesture = CGEventType(rawValue: 29)!
    private static let dockSwipeHIDType: Int64 = 23
    private static let maxProgress = 1.0
    private static let maxScaleProgress = 2.0

    // The host's unit is one nominal 45 mm swipe. Keep lift velocity in a
    // modest range so the Dock settles the already-visible transition.
    private static let swipeMillimeters = 45.0
    private static let maxLiftSpeed = 8.0

    private let source = CGEventSource(stateID: .combinedSessionState)
    private var axis = Axis.horizontal
    private var lastProgress: Double?
    private var postedBegin = false
    private var scaleReleaseWork: DispatchWorkItem?
    private var scaleReleaseGeneration: UInt64 = 0

    @discardableResult
    func begin(axis: Axis) -> Bool {
        // macOS 27 changed the Dock's gesture format. Let the host use its
        // normal fallback until a new format has been validated.
        if #available(macOS 27.0, *) {
            return false
        }
        guard source != nil, CGPreflightPostEventAccess(), cancel() else {
            return false
        }
        self.axis = axis
        lastProgress = 0
        return true
    }

    @discardableResult
    func change(progress: Double) -> Bool {
        guard scaleReleaseWork == nil, let lastProgress, progress.isFinite else { return false }
        let limit = axis == .scale ? Self.maxScaleProgress : Self.maxProgress
        let bounded = Self.clamp(progress, to: limit)
        if bounded == lastProgress { return true }
        // Start on the first actual motion so the Dock sees the direction
        // in the first phase. Reversals thereafter keep the same session.
        let phase: Phase = postedBegin ? .changed : .began
        guard post(phase, progress: bounded, velocity: 0) else { return false }
        postedBegin = true
        self.lastProgress = bounded
        return true
    }

    @discardableResult
    func end(commit: Bool, velocity: Double = 0) -> Bool {
        guard let lastProgress else { return false }
        guard commit, lastProgress != 0 else { return cancel() }
        guard scaleReleaseWork == nil else { return true }
        if axis == .scale, let release = ScaleRelease(progress: lastProgress) {
            scaleReleaseGeneration &+= 1
            scheduleScaleRelease(release, step: 1, generation: scaleReleaseGeneration,
                                 expires: .now() + ScaleRelease.timeout)
            return true
        }
        self.lastProgress = nil
        postedBegin = false
        let liftScale = axis == .scale ? 1 : Self.swipeMillimeters
        let lift = velocity.isFinite && velocity * lastProgress > 0
            ? Self.clamp(velocity * liftScale, to: Self.maxLiftSpeed)
            : 0
        return post(.ended, progress: lastProgress, velocity: lift)
    }

    @discardableResult
    func cancel() -> Bool {
        if let scaleReleaseWork {
            scaleReleaseWork.cancel()
            self.scaleReleaseWork = nil
            scaleReleaseGeneration &+= 1
        }
        guard let lastProgress else { return true }
        self.lastProgress = nil
        let needsCancellation = postedBegin
        postedBegin = false
        return !needsCancellation || post(.cancelled, progress: lastProgress, velocity: 0)
    }

    // Send at most one frame per interval. A stalled main queue must not
    // replay a gesture after the user has moved on.
    private func scheduleScaleRelease(_ release: ScaleRelease, step: Int, generation: UInt64,
                                      expires: DispatchTime) {
        let interval = step <= ScaleRelease.stepCount ? ScaleRelease.stepInterval : ScaleRelease.endInterval
        let work = DispatchWorkItem { [weak self] in
            guard let self, scaleReleaseGeneration == generation else { return }
            guard DispatchTime.now() < expires else {
                _ = cancel()
                return
            }
            if step > ScaleRelease.stepCount {
                scaleReleaseWork = nil
                if post(.ended, progress: release.target, velocity: 0) {
                    lastProgress = nil
                    postedBegin = false
                } else {
                    _ = cancel()
                }
                return
            }
            let progress = release.progress(at: step)
            guard post(.changed, progress: progress, velocity: 0) else {
                _ = cancel()
                return
            }
            lastProgress = progress
            scheduleScaleRelease(release, step: step + 1, generation: generation, expires: expires)
        }
        scaleReleaseWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + interval, execute: work)
    }

    private static func clamp(_ value: Double, to limit: Double) -> Double {
        min(max(-limit, value), limit)
    }

    private func post(_ phase: Phase, progress: Double, velocity: Double) -> Bool {
        guard axis != .scale || CGPreflightPostEventAccess(), let source,
              let (dock, companion) = Self.makeEventPair(
                source: source, axis: axis, phase: phase, progress: progress, velocity: velocity
              ) else {
            return false
        }
        dock.post(tap: .cgSessionEventTap)
        companion.post(tap: .cgSessionEventTap)
        return true
    }

    /// Encodes the undocumented macOS 26 fields for interactive Dock gestures.
    static func makeEventPair(
        source: CGEventSource, axis: Axis, phase: Phase, progress: Double, velocity: Double
    ) -> (CGEvent, CGEvent)? {
        guard progress.isFinite, velocity.isFinite,
              let dock = CGEvent(source: source),
              let companion = CGEvent(source: source) else {
            return nil
        }

        // Dock progress runs opposite to the trackpad's reported direction.
        // This also maps a physical spread to Show Desktop.
        let offset = progress == 0 ? 0 : -progress
        dock.type = dockControl
        dock.flags = .maskNonCoalesced
        dock.setIntegerValueField(Field.hidType, value: dockSwipeHIDType)
        dock.setIntegerValueField(Field.axis, value: axis.rawValue)
        dock.setIntegerValueField(Field.phase, value: phase.rawValue)
        dock.setDoubleValueField(Field.progress, value: offset)

        // The second representation stores the IEEE 754 Float bits.
        let encodedOffset = Float(offset).bitPattern
        if axis == .scale {
            let hint = Double(Float(bitPattern: UInt32(axis.rawValue)))
            dock.setIntegerValueField(Field.progressBits, value: Int64(encodedOffset))
            dock.setDoubleValueField(Field.axisHint, value: hint)
            dock.setDoubleValueField(Field.secondaryAxisHint, value: hint)
            dock.setIntegerValueField(Field.secondaryAxis, value: axis.rawValue)
            dock.setIntegerValueField(Field.secondaryPhase, value: phase.rawValue)
            dock.setIntegerValueField(Field.invertedFromDevice, value: 1)
            dock.timestamp = DispatchTime.now().uptimeNanoseconds
        } else {
            dock.setIntegerValueField(Field.progressBits, value: Int64(Int32(bitPattern: encodedOffset)))
        }
        if phase == .ended {
            dock.setDoubleValueField(Field.velocityX, value: -velocity)
            if axis != .horizontal {
                dock.setDoubleValueField(Field.velocityY, value: -velocity)
            }
        }

        companion.type = companionGesture
        companion.flags = .maskNonCoalesced
        companion.timestamp = dock.timestamp
        return (dock, companion)
    }
}
