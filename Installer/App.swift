import AppKit
import Carbon
import CoreGraphics
import ServiceManagement
import SystemExtensions

private enum DriverAction: String {
    case activate = "--activate"
    case deactivate = "--deactivate"

    static let identifier = "io.local.protoarc.t1plus.driver"

    func makeRequest() -> OSSystemExtensionRequest {
        switch self {
        case .activate:
            return .activationRequest(forExtensionWithIdentifier: Self.identifier, queue: .main)
        case .deactivate:
            return .deactivationRequest(forExtensionWithIdentifier: Self.identifier, queue: .main)
        }
    }
}

private final class Installer: NSObject, NSApplicationDelegate, NSWindowDelegate, OSSystemExtensionRequestDelegate {
    private let window = NSWindow(
        contentRect: NSRect(x: 0, y: 0, width: 520, height: 290),
        styleMask: [.titled, .closable],
        backing: .buffered,
        defer: false
    )
    private let status = NSTextField(wrappingLabelWithString: "Подключите ProtoArc T1 Plus и активируйте драйвер.")
    private let gestureStatus = NSTextField(wrappingLabelWithString: "Подключение к драйверу ProtoArc.")
    private let activateButton = NSButton()
    private let deactivateButton = NSButton()
    private let loginButton = NSButton(checkboxWithTitle: "Запускать ProtoArc при входе", target: nil, action: nil)
    private let loginStatus = NSTextField(wrappingLabelWithString: "")
    private let loginService = SMAppService.mainApp
    private let tuning = TrackpadTuning()
    private lazy var swipes = SmoothSwipes(tuning: tuning) { [weak self] message in
        self?.gestureStatus.stringValue = message
    }
    private var action: DriverAction?
    private var settingsBridge: SettingsBridge?
    private var restartProcess: Process?

    func applicationDidFinishLaunching(_ notification: Notification) {
        let launchEvent = NSAppleEventManager.shared().currentAppleEvent
        let launchedAtLogin = launchEvent?.eventID == kAEOpenApplication &&
            launchEvent?.paramDescriptor(forKeyword: keyAEPropData)?.enumCodeValue == keyAELaunchedAsLogInItem
        let arguments = CommandLine.arguments.dropFirst()
        let backgroundSwipes = launchedAtLogin || arguments.contains("--background-swipes")
        let background = backgroundSwipes || arguments.contains("--preferences-service")

        window.title = "Драйвер ProtoArc T1 Plus"
        window.isReleasedWhenClosed = false
        window.delegate = self
        window.center()
        status.font = .systemFont(ofSize: 14)
        status.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)

        activateButton.title = "Активировать"
        activateButton.bezelStyle = .rounded
        activateButton.target = self
        activateButton.action = #selector(activate)
        deactivateButton.title = "Деактивировать"
        deactivateButton.bezelStyle = .rounded
        deactivateButton.target = self
        deactivateButton.action = #selector(deactivate)
        loginButton.target = self
        loginButton.action = #selector(toggleLoginItem)
        loginStatus.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        gestureStatus.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)

        let buttons = NSStackView(views: [activateButton, deactivateButton])
        buttons.spacing = 12
        let content = NSView()
        let stack = NSStackView(views: [status, buttons, gestureStatus, loginButton, loginStatus])
        stack.orientation = .vertical
        stack.alignment = .leading
        stack.spacing = 12
        stack.translatesAutoresizingMaskIntoConstraints = false
        content.addSubview(stack)
        NSLayoutConstraint.activate([
            stack.topAnchor.constraint(equalTo: content.topAnchor, constant: 24),
            stack.bottomAnchor.constraint(equalTo: content.bottomAnchor, constant: -24),
            stack.leadingAnchor.constraint(equalTo: content.leadingAnchor, constant: 24),
            stack.trailingAnchor.constraint(equalTo: content.trailingAnchor, constant: -24),
            status.widthAnchor.constraint(equalTo: stack.widthAnchor),
            gestureStatus.widthAnchor.constraint(equalTo: stack.widthAnchor),
            loginStatus.widthAnchor.constraint(equalTo: stack.widthAnchor)
        ])
        window.contentView = content

        let requested = arguments.compactMap(DriverAction.init(rawValue:)).first
        swipes.start()
        swipes.observeDriver()
        NSWorkspace.shared.notificationCenter.addObserver(self, selector: #selector(workspaceDidWake),
                                                          name: NSWorkspace.didWakeNotification, object: nil)
        if !background {
            showWindow(requestPermission: requested != .deactivate)
            if requested != .deactivate && arguments.contains("--enable-login-item") {
                trySetLoginItem(enabled: true)
            }
        }
        if let requested {
            submit(requested)
        }
        settingsBridge = SettingsBridge { [weak self] request in self?.handleSetting(request) }
    }

    func applicationDidBecomeActive(_ notification: Notification) {
        updateLoginStatus()
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        false
    }

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        if !flag {
            showWindow()
        }
        return true
    }

    func windowWillClose(_ notification: Notification) {
        NSApp.setActivationPolicy(.accessory)
    }

    func applicationWillTerminate(_ notification: Notification) {
        NSWorkspace.shared.notificationCenter.removeObserver(self, name: NSWorkspace.didWakeNotification, object: nil)
        settingsBridge?.stop()
        swipes.stopObservingDriver()
        swipes.stop()
    }

    private func showWindow(requestPermission: Bool = true) {
        updateLoginStatus()
        NSApp.setActivationPolicy(.regular)
        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        if requestPermission && !CGPreflightPostEventAccess() {
            _ = CGRequestPostEventAccess()
        }
    }

    @objc private func activate() { submit(.activate) }
    @objc private func deactivate() { submit(.deactivate) }

    @objc private func workspaceDidWake(_ notification: Notification) {
        DispatchQueue.main.async { [weak self] in self?.swipes.didWake() }
    }

    @objc private func toggleLoginItem() {
        trySetLoginItem(enabled: loginButton.state == .on)
    }

    @discardableResult
    private func trySetLoginItem(enabled: Bool) -> String? {
        do {
            let current = loginService.status
            let registered = current == .enabled || current == .requiresApproval
            if enabled && !registered {
                try loginService.register()
            } else if !enabled && registered {
                try loginService.unregister()
            }
            updateLoginStatus()
            return nil
        } catch {
            updateLoginStatus()
            let message = "Не удалось изменить автозапуск. \(error.localizedDescription)"
            loginStatus.stringValue = message
            return message
        }
    }

    private func handleSetting(_ request: SettingsBridge.Request) -> SettingsBridge.Status {
        var error: String?
        switch request {
        case .status: break
        case .stopAtLogin: error = trySetLoginItem(enabled: false)
        case .startAtLogin: error = trySetLoginItem(enabled: true)
        case .setValue(let key, let value):
            if tuning.set(key, to: value) {
                swipes.syncTuning()
            } else {
                error = "Значение настройки вне допустимого диапазона."
            }
        case .resetSection(let section):
            if tuning.reset(section: section) {
                swipes.syncTuning()
            }
        case .reconnect:
            error = swipes.reconnectTrackpad()
        case .setDebugLogging(let enabled):
            error = swipes.setDebugLogging(enabled)
        case .restart:
            error = restartBackgroundApp()
        }

        let login: SettingsBridge.LoginItem
        switch loginService.status {
        case .enabled: login = .enabled
        case .requiresApproval: login = .requiresApproval
        default: login = .disabled
        }
        return SettingsBridge.Status(login: login, permission: CGPreflightPostEventAccess(),
                                     debugLogging: swipes.debugLogging, values: tuning.values, error: error)
    }

    private func restartBackgroundApp() -> String? {
        guard restartProcess == nil else { return nil }
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/bin/sh")
        process.arguments = ["-c", """
            attempts=0
            while kill -0 "$1" 2>/dev/null; do
                [ "$attempts" -lt 100 ] || exit 1
                /bin/sleep 0.1
                attempts=$((attempts + 1))
            done
            exec /usr/bin/open -n -g -a "$2" --args --background-swipes
            """, "protoarc-restart", String(getpid()), Bundle.main.bundlePath]
        do {
            try process.run()
        } catch {
            return "Не удалось перезапустить приложение ProtoArc. \(error.localizedDescription)"
        }
        restartProcess = process
        DispatchQueue.main.async { NSApp.terminate(nil) }
        return nil
    }

    private func updateLoginStatus() {
        switch loginService.status {
        case .enabled:
            loginButton.state = .on
            loginStatus.stringValue = ""
        case .requiresApproval:
            loginButton.state = .on
            loginStatus.stringValue = "Разрешите ProtoArc в разделе «Основные → Объекты входа и расширения»."
        default:
            loginButton.state = .off
            loginStatus.stringValue = ""
        }
    }

    private func submit(_ requested: DriverAction) {
        guard action == nil else { return }
        action = requested
        activateButton.isEnabled = false
        deactivateButton.isEnabled = false
        updateStatus(requested == .activate ? "Запрошена активация драйвера." : "Запрошена деактивация драйвера.")
        let request = requested.makeRequest()
        request.delegate = self
        OSSystemExtensionManager.shared.submitRequest(request)
    }

    func requestNeedsUserApproval(_ request: OSSystemExtensionRequest) {
        updateStatus("Разрешите расширение ProtoArc T1 Plus в системном диалоге или в разделе «Основные → Объекты входа и расширения → Расширения драйверов». Оставьте это окно открытым до завершения.")
    }

    func request(
        _ request: OSSystemExtensionRequest,
        actionForReplacingExtension existing: OSSystemExtensionProperties,
        withExtension replacement: OSSystemExtensionProperties
    ) -> OSSystemExtensionRequest.ReplacementAction {
        .replace
    }

    func request(_ request: OSSystemExtensionRequest, didFinishWithResult result: OSSystemExtensionRequest.Result) {
        switch result {
        case .completed:
            finish(action == .activate ? "Расширение активировано." : "Расширение деактивировано.")
        case .willCompleteAfterReboot:
            finish("macOS завершит операцию после перезагрузки.")
        @unknown default:
            finish("macOS вернула неизвестный результат \(result.rawValue).")
        }
    }

    func request(_ request: OSSystemExtensionRequest, didFailWithError error: any Error) {
        let failure = error as NSError
        finish("\(failure.localizedDescription) (\(failure.domain), \(failure.code)).")
    }

    private func finish(_ message: String) {
        action = nil
        activateButton.isEnabled = true
        deactivateButton.isEnabled = true
        updateStatus(message)
    }

    private func updateStatus(_ message: String) {
        status.stringValue = message
        FileHandle.standardOutput.write(Data("[ProtoArcDriverKit] \(message)\n".utf8))
    }
}

@main
private struct ProtoArcInstaller {
    static func main() {
        let application = NSApplication.shared
        let installer = Installer()
        let menu = NSMenu()
        let appMenuItem = NSMenuItem()
        let appMenu = NSMenu()
        appMenu.addItem(withTitle: "Завершить", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        appMenuItem.submenu = appMenu
        menu.addItem(appMenuItem)
        application.mainMenu = menu
        application.setActivationPolicy(.accessory)
        application.delegate = installer
        withExtendedLifetime(installer) {
            application.run()
        }
    }
}
