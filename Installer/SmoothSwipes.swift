import CoreGraphics
import Foundation
import IOKit
import os

final class SmoothSwipes {
    private static let reconnectSelector: UInt32 = 7
    private static let debugLoggingSelector: UInt32 = 8
    private static let debugLoggingKey = "DebugLogging"

    private enum Poll: UInt32 {
        case legacy = 0
        case travel = 9
        case session = 10

        var fallback: Poll? {
            switch self {
            case .session: return .travel
            case .travel: return .legacy
            case .legacy: return nil
            }
        }
    }

    private enum Phase: UInt64 {
        case empty, began, changed, ended, cancelled
    }

    private struct Gesture {
        let generation: UInt64
        let fullTravel: Double
        var started = false
        var travel: Double = 0
        var timestamp: UInt64 = 0
        var velocity: Double = 0
    }

    private let emitter = DockSwipeEmitter()
    private lazy var pageScroll = PageScrollEmitter(tuning: tuning)
    private let magnify = MagnifyEmitter()
    private let auxiliary = AuxiliaryGestureEmitter()
    private let tuning: TrackpadTuning
    private let logger = Logger(subsystem: "io.local.protoarc.t1plus", category: "SmoothSwipes")
    private let status: (String) -> Void
    private(set) var debugLogging = UserDefaults.standard.bool(forKey: debugLoggingKey)
    private var timer: DispatchSourceTimer?
    private var connection: io_connect_t = 0
    private var polling: Poll = .session
    private var sequence: UInt64 = 0
    private var gesture: Gesture?
    private var nextConnectionCheck: DispatchTime = .now()
    private var nextPermissionCheck: DispatchTime = .now()
    private var permitted = false
    private var loggedFirstGesture = false
    private var loggedPageScroll = false
    private var loggedPinch = false
    private var loggedSystemPinchStart = false
    private var loggedSystemPinchDirections: UInt8 = 0
    private var loggedIncompleteSystemPinch = false
    private var pinchScale: Double?
    private var configuredServiceID: UInt64 = 0
    private var wakeRecoveryGeneration: UInt64 = 0
    private var driverNotifications: IONotificationPortRef?
    private var driverMatches: io_iterator_t = 0

    init(tuning: TrackpadTuning, status: @escaping (String) -> Void) {
        self.tuning = tuning
        self.status = status
    }

    func start() {
        guard timer == nil else { return }
        permitted = CGPreflightPostEventAccess()
        if !permitted {
            status("Разрешите «Универсальный доступ» для ProtoArc T1 Plus Driver в системных настройках.")
        }
        nextPermissionCheck = .now() + .seconds(1)
        nextConnectionCheck = .now()
        let timer = DispatchSource.makeTimerSource(queue: .main)
        timer.schedule(deadline: .now(), repeating: .seconds(1), leeway: .milliseconds(50))
        timer.setEventHandler { [weak self] in self?.tick() }
        self.timer = timer
        timer.resume()
    }

    func stop() {
        wakeRecoveryGeneration &+= 1
        timer?.cancel()
        timer = nil
        closeConnection()
    }

    func syncTuning() {
        if connection != 0 {
            applyTuning(connection, session: permitted)
        } else {
            syncDriverOnly(force: true)
        }
    }

    func reconnectTrackpad() -> String? {
        switch requestReconnect() {
        case KERN_SUCCESS:
            return nil
        case kIOReturnNoDevice, kIOReturnNotAttached:
            return "Трекпад не подключён."
        case kIOReturnUnsupported:
            return "Установленный драйвер не поддерживает переподключение."
        default:
            return "Не удалось переподключить трекпад."
        }
    }

    func didWake() {
        wakeRecoveryGeneration &+= 1
        closeConnection()
        nextConnectionCheck = .now()
        recoverAfterWake(generation: wakeRecoveryGeneration, attempts: 5)
    }

    func setDebugLogging(_ enabled: Bool) -> String? {
        debugLogging = enabled
        UserDefaults.standard.set(enabled, forKey: Self.debugLoggingKey)
        switch withDriverConnection({ applyDebugLogging($0) }) {
        case KERN_SUCCESS, kIOReturnNoDevice, kIOReturnNotAttached:
            return nil
        case kIOReturnUnsupported:
            return enabled ? "Установленный драйвер не поддерживает журнал отладки." : nil
        default:
            return "Не удалось изменить журнал отладки драйвера."
        }
    }

    func observeDriver() {
        guard driverNotifications == nil, let port = IONotificationPortCreate(kIOMainPortDefault) else { return }
        let context = Unmanaged.passUnretained(self).toOpaque()
        IONotificationPortSetDispatchQueue(port, .main)
        let result = IOServiceAddMatchingNotification(port, kIOFirstMatchNotification,
                                                      Self.driverMatching(), { context, matches in
            guard let context else { return }
            let instance = Unmanaged<SmoothSwipes>.fromOpaque(context).takeUnretainedValue()
            instance.driverAppeared(matches)
        }, context, &driverMatches)
        if result == KERN_SUCCESS {
            driverNotifications = port
            driverAppeared(driverMatches)
        } else {
            IONotificationPortDestroy(port)
            syncTuning()
        }
    }

    func stopObservingDriver() {
        if let port = driverNotifications {
            IONotificationPortDestroy(port)
            driverNotifications = nil
        }
        if driverMatches != 0 {
            IOObjectRelease(driverMatches)
            driverMatches = 0
        }
    }

    private func driverAppeared(_ matches: io_iterator_t) {
        var service = IOIteratorNext(matches)
        if service == 0 { return }
        while service != 0 {
            IOObjectRelease(service)
            service = IOIteratorNext(matches)
        }
        syncTuning()
    }

    private func tick() {
        let now = DispatchTime.now()
        if now >= nextPermissionCheck {
            nextPermissionCheck = now + .seconds(1)
            let hasPermission = CGPreflightPostEventAccess()
            if permitted && !hasPermission {
                closeConnection()
                status("Для плавных свайпов требуется «Универсальный доступ».")
            }
            permitted = hasPermission
        }
        if connection == 0 {
            guard now >= nextConnectionCheck else { return }
            nextConnectionCheck = now + .seconds(2)
            if permitted {
                findDriver()
            } else {
                syncDriverOnly(force: false)
            }
        }
        guard connection != 0 else { return }

        for _ in 0..<32 {
            var input = [sequence]
            if polling == .session {
                let notificationCenterVisible = tuning.flag("notificationCenter") && auxiliary.notificationCenterVisible
                input.append(notificationCenterVisible ? 1 : 0)
            }
            let fieldCount = polling == .legacy ? 6 : 8
            var data = [UInt64](repeating: 0, count: fieldCount)
            var count = UInt32(data.count)
            let result = IOConnectCallScalarMethod(connection, polling.rawValue, &input, UInt32(input.count), &data, &count)
            if result == kIOReturnUnsupported, let fallback = polling.fallback {
                polling = fallback
                continue
            }
            guard result == KERN_SUCCESS, count == fieldCount else {
                logger.error("Gesture stream poll failed (result=\(result, privacy: .public), scalars=\(count, privacy: .public)).")
                closeConnection()
                status("Ожидание подключения драйвера ProtoArc.")
                nextConnectionCheck = now + .seconds(2)
                return
            }
            guard data[2] != Phase.empty.rawValue else { return }
            guard data[0] == (sequence &+ 1) else {
                logger.error("Gesture stream lost continuity.")
                closeConnection()
                return
            }
            sequence = data[0]
            if let phase = Phase(rawValue: data[2]) {
                consume(phase, axis: .horizontal, generation: data[1], displacement: Int64(bitPattern: data[3]),
                        timestamp: data[4], commitDirection: data[5])
            } else if (12...15).contains(data[2]), let phase = Phase(rawValue: data[2] - 11) {
                consume(phase, axis: .vertical, generation: data[1], displacement: Int64(bitPattern: data[3]),
                        timestamp: data[4], commitDirection: data[5])
            } else if data[1] == 0, (16...19).contains(data[2]),
                      let phase = MagnifyEmitter.Phase(rawValue: data[2] - 15) {
                consumePinch(phase, ratio: data[3])
            } else if data[1] == 0, (20...23).contains(data[2]),
                      let phase = Phase(rawValue: data[2] - 19) {
                consume(phase, axis: .scale, generation: 0, displacement: Int64(bitPattern: data[3]),
                        timestamp: data[4], commitDirection: data[5])
            } else if data[1] == 0, (24...29).contains(data[2]) {
                sendAuxiliary(kind: data[2] - 23, value: Int64(bitPattern: data[3]))
            } else if data[1] <= 1, data[2] > 4,
                      let phase = PageScrollEmitter.Phase(rawValue: data[2] - 4),
                      let horizontal = Int32(exactly: Int64(bitPattern: data[3])),
                      let vertical = Int32(exactly: Int64(bitPattern: data[5])) {
                let travel = polling != .legacy
                    ? (x: Int32(truncatingIfNeeded: data[6]), y: Int32(truncatingIfNeeded: data[7])) : nil
                if pageScroll.send(phase, horizontal: horizontal, vertical: vertical,
                                   timestamp: data[4], nativeAcceleration: data[1] == 0, physicalTravel: travel),
                   phase == .ended, !loggedPageScroll {
                    logger.info("Posted the first complete ProtoArc page swipe stream.")
                    loggedPageScroll = true
                }
            }
        }
    }

    private func sendAuxiliary(kind: UInt64, value: Int64) {
        let posted = auxiliary.send(kind: kind, value: value)
        guard debugLogging else { return }
        let name: String
        switch kind {
        case 1: name = "Rotation began"
        case 3: name = "Rotation ended"
        case 4: name = "Rotation cancelled"
        case 5: name = "Smart magnification"
        case 6: name = value == 1 ? "Notification Center close" : "Notification Center open"
        default: return
        }
        logger.info("\(name, privacy: .public) gesture handled=\(posted).")
    }

    private static func driverMatching() -> CFDictionary {
        let properties: NSDictionary = [
            "IOUserClass": "ProtoArcDriver",
            "IOUserServerName": "io.local.protoarc.t1plus.driver",
            "VendorID": 1256,
            "ProductID": 28705,
        ]
        return [
            "IOProviderClass": "AppleUserHIDEventService",
            "IOPropertyMatch": properties,
        ] as NSDictionary as CFDictionary
    }

    private func matchingDriver() -> io_service_t {
        var list: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, Self.driverMatching(), &list) == KERN_SUCCESS
        else { return 0 }
        defer { IOObjectRelease(list) }
        return IOIteratorNext(list)
    }

    private func requestReconnect() -> kern_return_t {
        withDriverConnection { handle in
            var input: UInt64 = 0
            let result = IOConnectCallScalarMethod(handle, Self.reconnectSelector, &input, 1, nil, nil)
            if result != KERN_SUCCESS && result != kIOReturnUnsupported && result != kIOReturnNotAttached {
                logger.error("Trackpad reconfiguration request failed: \(result, privacy: .public)")
            }
            return result
        }
    }

    private func recoverAfterWake(generation: UInt64, attempts: Int) {
        guard timer != nil, generation == wakeRecoveryGeneration else { return }
        let result = requestReconnect()
        guard attempts > 1, result != kIOReturnUnsupported else { return }

        // The driver accepts the request before its Bluetooth feature write finishes.
        let accepted = result == KERN_SUCCESS || result == kIOReturnBusy
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(1100)) { [weak self] in
            guard let self, self.wakeRecoveryGeneration == generation else { return }
            if !accepted || self.wakeRecoveryStillNeeded() {
                self.recoverAfterWake(generation: generation, attempts: attempts - 1)
            }
        }
    }

    private func wakeRecoveryStillNeeded() -> Bool {
        let service = matchingDriver()
        guard service != 0 else { return true }
        defer { IOObjectRelease(service) }
        let key = "ProtoArcInputState"
        if let state = IORegistryEntryCreateCFProperty(service, key as CFString, nil, 0)?
            .takeRetainedValue() as? String {
            return state == "modeError" || state == "reinitializing"
        }
        for property in ["HIDEventServiceProperties", "IOUserServiceProperties"] {
            let properties = IORegistryEntryCreateCFProperty(service, property as CFString, nil, 0)?
                .takeRetainedValue() as? [String: Any]
            if let state = properties?[key] as? String {
                return state == "modeError" || state == "reinitializing"
            }
        }
        return false
    }

    private func withDriverConnection(_ operation: (io_connect_t) -> kern_return_t) -> kern_return_t {
        if connection != 0 {
            let result = operation(connection)
            switch result {
            case kIOReturnNoDevice, kIOReturnNotAttached, kIOReturnNotOpen:
                closeConnection()
                nextConnectionCheck = .now()
            default:
                return result
            }
        }
        let service = matchingDriver()
        guard service != 0 else { return kIOReturnNoDevice }
        defer { IOObjectRelease(service) }
        var handle: io_connect_t = 0
        let result = IOServiceOpen(service, mach_task_self_, 0, &handle)
        guard result == KERN_SUCCESS else { return result }
        defer { IOServiceClose(handle) }
        return operation(handle)
    }

    private func syncDriverOnly(force: Bool) {
        let service = matchingDriver()
        guard service != 0 else { return }
        defer { IOObjectRelease(service) }
        var id: UInt64 = 0
        guard IORegistryEntryGetRegistryEntryID(service, &id) == KERN_SUCCESS,
              force || id != configuredServiceID else { return }
        var handle: io_connect_t = 0
        guard IOServiceOpen(service, mach_task_self_, 0, &handle) == KERN_SUCCESS else { return }
        defer { IOServiceClose(handle) }
        if id != configuredServiceID { applyDebugLogging(handle) }
        if applyTuning(handle, session: false) { configuredServiceID = id }
    }

    @discardableResult
    private func applyTuning(_ handle: io_connect_t, session: Bool) -> Bool {
        guard let packet = tuning.driverPacket(sessionGestures: session) else { return false }
        let result = packet.withUnsafeBytes { bytes in
            IOConnectCallStructMethod(handle, 6, bytes.baseAddress, bytes.count, nil, nil)
        }
        if result != KERN_SUCCESS && result != kIOReturnUnsupported {
            logger.error("Trackpad settings update failed: \(result, privacy: .public)")
        }
        if session {
            configureGesture(handle, selector: 2, enabled: tuning.flag("pageSwipes"))
            configureGesture(handle, selector: 3, enabled: true)
            configureGesture(handle, selector: 4, enabled: tuning.flag("pinchToZoom") && magnify.available)
            configureGesture(handle, selector: 5, enabled: tuning.flag("fourFingerPinch"))
        }
        return result == KERN_SUCCESS
    }

    @discardableResult
    private func applyDebugLogging(_ handle: io_connect_t) -> kern_return_t {
        var value: UInt64 = debugLogging ? 1 : 0
        let result = IOConnectCallScalarMethod(handle, Self.debugLoggingSelector, &value, 1, nil, nil)
        if result != KERN_SUCCESS && (result != kIOReturnUnsupported || debugLogging) {
            logger.error("Driver debug logging update failed: \(result, privacy: .public)")
        }
        return result
    }

    private func configureGesture(_ handle: io_connect_t, selector: UInt32, enabled: Bool) {
        var value: UInt64 = enabled ? 1 : 0
        _ = IOConnectCallScalarMethod(handle, selector, &value, 1, nil, nil)
    }

    private func findDriver() {
        let service = matchingDriver()
        guard service != 0 else {
            status("Ожидание подключения драйвера ProtoArc.")
            return
        }
        defer { IOObjectRelease(service) }
        var handle: io_connect_t = 0
        let result = IOServiceOpen(service, mach_task_self_, 0, &handle)
        guard result == KERN_SUCCESS, handle != 0 else {
            logger.error("IOServiceOpen failed: \(result, privacy: .public)")
            status("Связь с драйвером пока недоступна.")
            return
        }
        connection = handle
        polling = .session
        timer?.schedule(deadline: .now() + .milliseconds(8), repeating: .milliseconds(8), leeway: .milliseconds(2))
        sequence = 0
        loggedFirstGesture = false
        loggedPageScroll = false
        loggedPinch = false
        loggedSystemPinchStart = false
        loggedSystemPinchDirections = 0
        loggedIncompleteSystemPinch = false
        applyDebugLogging(handle)
        applyTuning(handle, session: true)
        logger.info("Connected to ProtoArc gesture stream.")
        status("Плавные жесты подключены.")
    }

    private func closeConnection() {
        pageScroll.cancel()
        magnify.cancel()
        auxiliary.cancel()
        pinchScale = nil
        _ = emitter.cancel()
        gesture = nil
        if connection != 0 {
            IOServiceClose(connection)
            connection = 0
            timer?.schedule(deadline: .now() + .seconds(1), repeating: .seconds(1), leeway: .milliseconds(50))
        }
    }

    private func consumePinch(_ phase: MagnifyEmitter.Phase, ratio: UInt64) {
        switch phase {
        case .began:
            _ = magnify.cancel()
            pinchScale = magnify.send(.began, magnification: 0) ? 1 : nil
        case .changed:
            break
        case .ended, .cancelled:
            if pinchScale != nil {
                let posted = magnify.send(phase, magnification: 0)
                if posted && phase == .ended && !loggedPinch {
                    logger.info("Posted the first complete ProtoArc magnify gesture.")
                    loggedPinch = true
                }
            }
            pinchScale = nil
            return
        }
        guard let previous = pinchScale else { return }
        let current = Double(ratio) / Double(1 << 20)
        let delta = current / previous - 1
        guard (0.25...4.0).contains(current), (-0.75...1.0).contains(delta) else {
            _ = magnify.cancel()
            pinchScale = nil
            return
        }
        if delta != 0, !magnify.send(.changed, magnification: delta) {
            _ = magnify.cancel()
            pinchScale = nil
            return
        }
        pinchScale = current
    }

    private func consume(_ phase: Phase, axis: DockSwipeEmitter.Axis, generation: UInt64, displacement: Int64,
                         timestamp: UInt64, commitDirection: UInt64) {
        if phase == .began {
            if gesture?.started == true {
                _ = emitter.cancel()
            }
            let distanceKey: String
            switch axis {
            case .horizontal: distanceKey = "horizontalFullTravel"
            case .vertical: distanceKey = "verticalFullTravel"
            case .scale: distanceKey = "fourFingerPinchTravel"
            }
            gesture = Gesture(generation: generation, fullTravel: max(1, tuning[distanceKey] * 20),
                              started: emitter.begin(axis: axis))
            if axis == .scale && !loggedSystemPinchStart {
                let accepted = gesture?.started == true
                logger.info("Received first four-finger gesture (accepted=\(accepted, privacy: .public)).")
                loggedSystemPinchStart = true
            }
        }
        guard var current = gesture, current.generation == generation else {
            if axis != .scale && phase == .ended && commitDirection != 0 {
                acknowledge(generation, handled: false)
            }
            return
        }
        let progressLimit = axis == .scale ? 2.0 : 1.0
        let travel = min(progressLimit, max(-progressLimit, Double(displacement) / current.fullTravel))
        if timestamp > current.timestamp, current.timestamp != 0 {
            let delta = Double(timestamp - current.timestamp) / 1e9
            if delta > 0.12 {
                current.velocity = 0
            } else if axis != .scale || phase == .changed || travel != current.travel {
                current.velocity = 0.5 * current.velocity + 0.5 * (travel - current.travel) / delta
            }
        }
        if current.started, travel != current.travel {
            if !emitter.change(progress: travel) {
                _ = emitter.cancel()
                current.started = false
            }
        }
        current.travel = travel
        current.timestamp = timestamp
        switch phase {
        case .ended:
            let commit: Bool
            switch axis {
            case .horizontal: commit = (1...2).contains(commitDirection)
            case .vertical: commit = (3...4).contains(commitDirection)
            case .scale: commit = commitDirection == 1
            }
            let now = DispatchTime.now().uptimeNanoseconds
            let recent = now >= timestamp && now - timestamp < 240_000_000
            let handled = current.started && emitter.end(commit: commit && recent, velocity: current.velocity)
            if handled && axis == .scale && commit && recent {
                let bit: UInt8 = current.travel > 0 ? 1 : 2
                if loggedSystemPinchDirections & bit == 0 {
                    if bit == 1 {
                        logger.info("Accepted ProtoArc show-desktop spread.")
                    } else {
                        logger.info("Accepted ProtoArc Apps pinch.")
                    }
                    loggedSystemPinchDirections |= bit
                }
            } else if axis == .scale && current.started && !loggedIncompleteSystemPinch {
                let change = abs(Double(displacement))
                logger.info("Four-finger gesture ended without settling (travel=\(change, privacy: .public), threshold=\(commit, privacy: .public), onTime=\(recent, privacy: .public)).")
                loggedIncompleteSystemPinch = true
            } else if handled && axis != .scale && commit && recent && !loggedFirstGesture {
                logger.info("Posted the first complete ProtoArc swipe.")
                loggedFirstGesture = true
            }
            if axis != .scale && commit {
                acknowledge(generation, handled: handled && recent)
            }
            gesture = nil
        case .cancelled:
            if current.started {
                _ = emitter.cancel()
                if axis == .scale && !loggedIncompleteSystemPinch {
                    logger.info("Four-finger gesture received cancellation before release.")
                    loggedIncompleteSystemPinch = true
                }
            }
            gesture = nil
        case .empty, .began, .changed:
            gesture = current
        }
    }

    private func acknowledge(_ generation: UInt64, handled: Bool) {
        let values = [generation, handled ? 1 : 0]
        let result = IOConnectCallScalarMethod(connection, 1, values, UInt32(values.count), nil, nil)
        if result != KERN_SUCCESS {
            logger.error("Gesture acknowledgement failed: \(result, privacy: .public)")
        }
    }
}
