import AppKit
import ApplicationServices
import Carbon.HIToolbox
import CoreGraphics
import Dispatch

/// Delivers the secondary gestures on the same serial queue as the other emitters.
final class AuxiliaryGestureEmitter {
    private enum RotationPhase: UInt64, CaseIterable {
        case began = 1
        case changed
        case ended
        case cancelled

        var phases: (quartz: CGScrollPhase, appKit: NSEvent.Phase) {
            switch self {
            case .began: return (.began, .began)
            case .changed: return (.changed, .changed)
            case .ended: return (.ended, .ended)
            case .cancelled: return (.cancelled, .cancelled)
            }
        }
    }

    private struct Rotation {
        let location: CGPoint
        var degrees: Double
    }

    private var rotation: Rotation?
    private lazy var rotationFormatSupported = Self.probeRotation()
    private lazy var smartMagnifyFormatSupported = Self.probeSmartMagnify()
    private var notificationCenterVisibleCache = false
    private var notificationCenterCheck: DispatchTime = .now()

    var notificationCenterVisible: Bool {
        let now = DispatchTime.now()
        if now >= notificationCenterCheck {
            notificationCenterVisibleCache = Self.notificationCenterVisibility() ?? false
            notificationCenterCheck = now + .milliseconds(50)
        }
        return notificationCenterVisibleCache
    }

    /// Rotation packets carry cumulative signed millidegrees, counterclockwise positive.
    @discardableResult
    func send(kind: UInt64, value: Int64) -> Bool {
        guard CGPreflightPostEventAccess() else { return false }
        if let phase = RotationPhase(rawValue: kind) {
            return sendRotation(phase, degrees: Double(value) / 1_000)
        }
        switch kind {
        case 5: return showSmartMagnification()
        case 6 where value == 0 || value == 1: return setNotificationCenter(visible: value == 0)
        default: return false
        }
    }

    @discardableResult
    func cancel() -> Bool {
        guard let rotation else { return true }
        self.rotation = nil
        return CGPreflightPostEventAccess() && postRotation(.cancelled, at: rotation.location)
    }

    private func sendRotation(_ phase: RotationPhase, degrees: Double) -> Bool {
        guard rotationFormatSupported else { return false }
        switch phase {
        case .began:
            guard cancel(), let location = CGEvent(source: nil)?.location,
                  postRotation(.began, at: location) else { return false }
            rotation = Rotation(location: location, degrees: 0)
            return degrees == 0 || updateRotation(degrees)
        case .changed:
            return updateRotation(degrees)
        case .ended:
            guard let rotation, updateRotation(degrees) else { return false }
            self.rotation = nil
            return postRotation(.ended, at: rotation.location)
        case .cancelled:
            return cancel()
        }
    }

    private func updateRotation(_ degrees: Double) -> Bool {
        guard var rotation else { return false }
        let delta = degrees - rotation.degrees
        if delta == 0 { return true }
        guard postRotation(.changed, delta: delta, at: rotation.location) else {
            cancel()
            return false
        }
        rotation.degrees = degrees
        self.rotation = rotation
        return true
    }

    private func postRotation(_ phase: RotationPhase, delta: Double = 0, at location: CGPoint) -> Bool {
        guard let event = Self.makeRotation(phase, delta: delta, location: location) else { return false }
        event.post(tap: .cgSessionEventTap)
        return true
    }

    private func showSmartMagnification() -> Bool {
        guard smartMagnifyFormatSupported, let location = CGEvent(source: nil)?.location,
              let event = Self.makeSmartMagnify(location: location) else { return false }
        event.post(tap: .cgSessionEventTap)
        return true
    }

    private func setNotificationCenter(visible: Bool) -> Bool {
        // Fn-N toggles the panel, so verify its live state before sending it.
        guard let current = Self.notificationCenterVisibility(confirmWithAccessibility: true) else { return false }
        notificationCenterVisibleCache = current
        notificationCenterCheck = .now()
        if current == visible { return true }
        guard let (down, up) = Self.makeNotificationShortcut() else { return false }
        down.post(tap: .cghidEventTap)
        up.post(tap: .cghidEventTap)
        return true
    }

    private static func notificationCenterVisibility(confirmWithAccessibility: Bool = false) -> Bool? {
        guard let process = NSRunningApplication.runningApplications(withBundleIdentifier: "com.apple.notificationcenterui")
            .first else { return false }
        let pid = process.processIdentifier
        if confirmWithAccessibility, let visible = accessibilityNotificationCenterVisibility(pid) { return visible }
        guard let windows = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements],
                                                      kCGNullWindowID) as? [[String: Any]] else {
            return confirmWithAccessibility ? nil : accessibilityNotificationCenterVisibility(pid)
        }
        return windows.contains { window in
            guard (window[kCGWindowOwnerPID as String] as? NSNumber)?.int32Value == pid,
                  let layer = (window[kCGWindowLayer as String] as? NSNumber)?.intValue,
                  layer == 21 || layer == 23,
                  let bounds = window[kCGWindowBounds as String] as? [String: CGFloat],
                  let width = bounds["Width"], let height = bounds["Height"] else { return false }
            // The on-screen panel is large. Small notification banners can share its owner.
            return width >= 200 && height >= 300
        }
    }

    private static func accessibilityNotificationCenterVisibility(_ pid: pid_t) -> Bool? {
        guard AXIsProcessTrusted() else { return nil }
        let app = AXUIElementCreateApplication(pid)
        _ = AXUIElementSetMessagingTimeout(app, 0.05)
        var value: CFTypeRef?
        guard AXUIElementCopyAttributeValue(app, kAXWindowsAttribute as CFString, &value) == .success,
              let windows = value as? [AXUIElement] else { return nil }
        var missingSubrole = false
        for window in windows {
            _ = AXUIElementSetMessagingTimeout(window, 0.05)
            var subrole: CFTypeRef?
            if AXUIElementCopyAttributeValue(window, kAXSubroleAttribute as CFString, &subrole) == .success {
                if subrole as? String == kAXSystemDialogSubrole { return true }
            } else {
                missingSubrole = true
            }
        }
        return missingSubrole ? nil : false
    }

    private static func makeRotation(_ phase: RotationPhase, delta: Double, location: CGPoint) -> CGEvent? {
        guard delta.isFinite, abs(delta) <= 360, location.x.isFinite, location.y.isFinite else { return nil }
        return GesturePacket.makeEvent(.rotate(Float(delta)), phase: phase.phases.quartz,
                                       location: location, timestamp: DispatchTime.now().uptimeNanoseconds)
    }

    private static func makeSmartMagnify(location: CGPoint) -> CGEvent? {
        return GesturePacket.makeEvent(.smartMagnify, phase: nil, location: location,
                                       timestamp: DispatchTime.now().uptimeNanoseconds)
    }

    static func makeNotificationShortcut() -> (CGEvent, CGEvent)? {
        // Fn-N is the system shortcut for showing or hiding Notification Center.
        let key = CGKeyCode(kVK_ANSI_N)
        guard let down = CGEvent(keyboardEventSource: nil, virtualKey: key, keyDown: true),
              let up = CGEvent(keyboardEventSource: nil, virtualKey: key, keyDown: false) else { return nil }
        down.flags = .maskSecondaryFn
        up.flags = .maskSecondaryFn
        return (down, up)
    }

    static func probeRotation() -> Bool {
        RotationPhase.allCases.allSatisfy { phase in
            let delta = phase == .changed ? -7.25 : 0
            guard let event = makeRotation(phase, delta: delta, location: .zero),
                  let decoded = NSEvent(cgEvent: event), decoded.type == .rotate else { return false }
            return decoded.phase == phase.phases.appKit && abs(Double(decoded.rotation) - delta) < 0.00001
        }
    }

    static func probeSmartMagnify() -> Bool {
        guard let event = makeSmartMagnify(location: .zero), let decoded = NSEvent(cgEvent: event) else { return false }
        return decoded.type == .smartMagnify
    }
}
