import CoreFoundation
import Foundation

/// A session-local endpoint for the settings pane.
final class SettingsBridge {
    enum Request {
        case status, stopAtLogin, startAtLogin
        case setValue(String, Double)
        case resetSection(Int)
        case reconnect, setDebugLogging(Bool), restart

        init?(identifier: Int32, data: CFData?) {
            switch identifier {
            case 0...4, 7...10:
                guard data == nil || CFDataGetLength(data) == 0 else { return nil }
                switch identifier {
                // Older panes can still ask to change smooth gestures. Reply with the current status.
                case 0, 1, 2: self = .status
                case 3: self = .stopAtLogin
                case 4: self = .startAtLogin
                case 7: self = .reconnect
                case 8, 9: self = .setDebugLogging(identifier == 9)
                case 10: self = .restart
                default: return nil
                }
                return
            case 5, 6:
                break
            default:
                return nil
            }
            guard let data, CFDataGetLength(data) <= 1024,
                  let body = try? JSONSerialization.jsonObject(with: data as Data),
                  let fields = body as? [String: Any] else { return nil }
            switch identifier {
            case 5:
                guard fields.count == 2, let key = fields["key"] as? String,
                      let value = fields["value"] as? NSNumber else { return nil }
                self = .setValue(key, value.doubleValue)
            case 6:
                guard fields.count == 1, let section = fields["section"] as? Int else { return nil }
                self = .resetSection(section)
            default:
                return nil
            }
        }
    }

    struct Status: Encodable {
        // The previous pane requires this field while the pane and app are updated separately.
        let smooth = true
        let login: LoginItem
        let permission: Bool
        let debugLogging: Bool
        let values: [String: Double]
        let error: String?
    }

    enum LoginItem: String, Encodable {
        case enabled, requiresApproval, disabled
    }

    private let handle: (Request) -> Status?
    private var port: CFMessagePort?

    init?(handle: @escaping (Request) -> Status?) {
        self.handle = handle
        let name = "io.local.protoarc.t1plus.settings.\(getuid())" as CFString
        var context = CFMessagePortContext(version: 0, info: Unmanaged.passUnretained(self).toOpaque(),
                                           retain: nil, release: nil, copyDescription: nil)
        var unusedContext: DarwinBoolean = false
        guard let port = CFMessagePortCreateLocal(nil, name, Self.receive, &context, &unusedContext),
              !unusedContext.boolValue else { return nil }
        self.port = port
        CFMessagePortSetDispatchQueue(port, .main)
    }

    func stop() {
        if let port {
            CFMessagePortInvalidate(port)
        }
        port = nil
    }

    deinit { stop() }

    private static let receive: CFMessagePortCallBack = { _, identifier, data, context in
        guard let context, let request = Request(identifier: identifier, data: data) else { return nil }
        let bridge = Unmanaged<SettingsBridge>.fromOpaque(context).takeUnretainedValue()
        guard let response = bridge.handle(request), let encoded = try? JSONEncoder().encode(response) else {
            return nil
        }
        return Unmanaged.passRetained(encoded as CFData)
    }
}
