import AppKit
import CoreGraphics
import Dispatch

/// Sends the paired trackpad's pinch as a native AppKit gesture. Each change
/// is a signed increment in scale, so 0.05 means five percent larger.
/// Keep all calls on a single serial queue.
final class MagnifyEmitter {
    enum Phase: UInt64, CaseIterable {
        case began = 1
        case changed = 2
        case ended = 3
        case cancelled = 4

        fileprivate var quartz: CGScrollPhase {
            switch self {
            case .began: return .began
            case .changed: return .changed
            case .ended: return .ended
            case .cancelled: return .cancelled
            }
        }

        fileprivate var appKit: NSEvent.Phase {
            switch self {
            case .began: return .began
            case .changed: return .changed
            case .ended: return .ended
            case .cancelled: return .cancelled
            }
        }
    }

    private var target: CGPoint?
    private lazy var formatSupported = Self.probeFormat()

    var available: Bool { CGPreflightPostEventAccess() && formatSupported }

    @discardableResult
    func send(_ phase: Phase, magnification: Double) -> Bool {
        switch phase {
        case .began:
            guard available, cancel(), let location = CGEvent(source: nil)?.location,
                  post(phase, magnification: magnification, at: location) else { return false }
            target = location
        case .changed:
            guard let target else { return false }
            return post(phase, magnification: magnification, at: target)
        case .ended, .cancelled:
            guard let target else { return false }
            self.target = nil
            return post(phase, magnification: 0, at: target)
        }
        return true
    }

    @discardableResult
    func cancel() -> Bool {
        target == nil || send(.cancelled, magnification: 0)
    }

    private func post(_ phase: Phase, magnification: Double, at location: CGPoint) -> Bool {
        guard CGPreflightPostEventAccess(),
              let event = Self.makeEvent(phase, magnification: magnification, location: location,
                                         timestamp: DispatchTime.now().uptimeNanoseconds)
        else { return false }
        event.post(tap: .cgSessionEventTap)
        return true
    }

    static func makeEvent(
        _ phase: Phase, magnification: Double, location: CGPoint, timestamp: UInt64
    ) -> CGEvent? {
        guard magnification.isFinite, magnification > -1, magnification <= 1,
              location.x.isFinite, location.y.isFinite, timestamp != 0
        else { return nil }

        return GesturePacket.makeEvent(.magnify(Float(magnification)), phase: phase.quartz,
                                       location: location, timestamp: timestamp)
    }

    // Test the AppKit interpretation before enabling the undocumented packet.
    // Native consumers track the phases on the magnify events themselves.
    private static func probeFormat() -> Bool {
        let timestamp = DispatchTime.now().uptimeNanoseconds
        return Phase.allCases.allSatisfy { phase in
            let delta = phase == .changed ? 0.125 : 0
            guard let packet = makeEvent(phase, magnification: delta, location: .zero, timestamp: timestamp),
                  let decoded = NSEvent(cgEvent: packet), decoded.type == .magnify
            else { return false }
            return decoded.phase == phase.appKit && abs(Double(decoded.magnification) - delta) < 0.00001
        }
    }
}
