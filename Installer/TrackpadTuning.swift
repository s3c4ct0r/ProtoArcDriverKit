import Foundation

/// Saved values and the settings shared by the app and the preference pane.
final class TrackpadTuning {
    private struct Field {
        let key: String
        let section: Int
        let initialValue: Double
        let limits: ClosedRange<Double>
        let toggle: Bool
        let wireIndex: Int?

        func accepts(_ value: Double) -> Bool {
            value.isFinite && limits.contains(value) && (!toggle || value == 0 || value == 1)
        }
    }

    private static let storeKey = "TrackpadTuning"
    private static let wireFieldCount = 43
    private let defaults: UserDefaults
    private let fields: [String: Field]
    private var overrides: [String: Double]

    init(defaults: UserDefaults = .standard, bundle: Bundle = .main) {
        self.defaults = defaults
        let rows: [[String: Any]]
        if let url = bundle.url(forResource: "Settings", withExtension: "plist"),
           let data = try? Data(contentsOf: url),
           let plist = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil),
           let parsed = plist as? [[String: Any]] {
            rows = parsed
        } else {
            rows = []
        }
        let definitions = rows.compactMap { row -> Field? in
            guard let key = row["key"] as? String, let section = row["section"] as? Int,
                  let initialValue = (row["default"] as? NSNumber)?.doubleValue else { return nil }
            let toggle = row["type"] as? String == "toggle"
            let lower = toggle ? 0 : (row["min"] as? NSNumber)?.doubleValue ?? initialValue
            let upper = toggle ? 1 : (row["max"] as? NSNumber)?.doubleValue ?? initialValue
            guard lower.isFinite, upper.isFinite, lower <= upper else { return nil }
            return Field(key: key, section: section, initialValue: initialValue,
                         limits: lower...upper, toggle: toggle, wireIndex: row["wire"] as? Int)
        }
        let fields = Dictionary(definitions.map { ($0.key, $0) }, uniquingKeysWith: { first, _ in first })
        self.fields = fields
        let saved = defaults.dictionary(forKey: Self.storeKey) ?? [:]
        self.overrides = saved.reduce(into: [:]) { result, pair in
            if let value = (pair.value as? NSNumber)?.doubleValue,
               fields[pair.key]?.accepts(value) == true {
                result[pair.key] = value
            }
        }
    }

    private var systemNaturalScrolling: Bool {
        defaults.object(forKey: "com.apple.swipescrolldirection") as? Bool ?? true
    }

    var naturalScrolling: Bool { flag("naturalScrolling") }

    var values: [String: Double] {
        Dictionary(uniqueKeysWithValues: fields.keys.map { ($0, self[$0]) })
    }

    subscript(key: String) -> Double {
        if let value = overrides[key] { return value }
        if key == "naturalScrolling" { return systemNaturalScrolling ? 1 : 0 }
        return fields[key]?.initialValue ?? 0
    }

    func flag(_ key: String) -> Bool { self[key] != 0 }

    @discardableResult
    func set(_ key: String, to value: Double) -> Bool {
        guard fields[key]?.accepts(value) == true else { return false }
        overrides[key] = value
        defaults.set(overrides, forKey: Self.storeKey)
        return true
    }

    @discardableResult
    func reset(section: Int) -> Bool {
        guard (0...2).contains(section) else { return false }
        overrides = overrides.filter { fields[$0.key]?.section != section }
        defaults.set(overrides, forKey: Self.storeKey)
        return true
    }

    /// Version, native scroll sign override, then milli-units in wireIndex order.
    func driverPacket(sessionGestures: Bool) -> Data? {
        let wire = fields.values.compactMap { field in field.wireIndex.map { ($0, field.key) } }
        guard Set(wire.map(\.0)) == Set(0..<Self.wireFieldCount) else { return nil }
        var words: [Int32] = [1, naturalScrolling == systemNaturalScrolling ? 0 : 1]
        for (_, key) in wire.sorted(by: { $0.0 < $1.0 }) {
            let dependent = ["smartZoom", "twoFingerRotate", "notificationCenter"].contains(key)
            let value = dependent && !sessionGestures ? 0 : self[key]
            words.append(Int32((value * 1000).rounded()))
        }
        return words.withUnsafeBytes { Data($0) }
    }
}
