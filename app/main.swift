// NCMConverter — macOS 原生外壳
// 用 WKWebView 承载本地页面，并提供「原生保存桥」：
//   JS 侧把 Blob 分块以 base64 通过 WKScriptMessageHandler 交给原生，
//   原生直接写入 ~/Downloads（重名自动加序号），因此下载不依赖浏览器的
//   <a download> / blob 下载权限，必定落盘。
import Cocoa
import WebKit
import UniformTypeIdentifiers

// MARK: - 保存桥

final class SaveBridge: NSObject, WKScriptMessageHandler {
    weak var webView: WKWebView?
    private var handle: FileHandle?
    private var dest: URL?

    private var baseDir: URL {
        if let override = ProcessInfo.processInfo.environment["NCM_SELFTEST_DIR"], !override.isEmpty {
            return URL(fileURLWithPath: override, isDirectory: true)
        }
        return FileManager.default.urls(for: .downloadsDirectory, in: .userDomainMask).first
            ?? URL(fileURLWithPath: NSHomeDirectory() + "/Downloads", isDirectory: true)
    }

    private func sanitize(_ raw: String) -> String {
        var s = raw.replacingOccurrences(of: "/", with: "_")
                   .replacingOccurrences(of: ":", with: "_")
                   .replacingOccurrences(of: "\0", with: "")
        s = s.trimmingCharacters(in: CharacterSet(charactersIn: " ."))
        if s.isEmpty || s == ".." { s = "output" }
        return String(s.prefix(200))
    }

    /// ~/Downloads/名字.ext，存在则 名字 (2).ext …
    private func uniqueURL(for name: String) -> URL {
        let dir = baseDir
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let safe = sanitize(name)
        let url = dir.appendingPathComponent(safe)
        if !FileManager.default.fileExists(atPath: url.path) { return url }

        let ext = url.pathExtension
        let stem = (safe as NSString).deletingPathExtension
        var n = 2
        while n < 10000 {
            let candidate = ext.isEmpty
                ? dir.appendingPathComponent("\(stem) (\(n))")
                : dir.appendingPathComponent("\(stem) (\(n)).\(ext)")
            if !FileManager.default.fileExists(atPath: candidate.path) { return candidate }
            n += 1
        }
        return dir.appendingPathComponent(UUID().uuidString)
    }

    private func reply(_ payload: [String: Any]) {
        guard let data = try? JSONSerialization.data(withJSONObject: payload),
              let json = String(data: data, encoding: .utf8) else { return }
        let js = "window.__ncmSaveResult && window.__ncmSaveResult(\(json));"
        DispatchQueue.main.async { [weak self] in
            self?.webView?.evaluateJavaScript(js, completionHandler: nil)
        }
    }

    func userContentController(_ controller: WKUserContentController, didReceive message: WKScriptMessage) {
        guard let body = message.body as? [String: Any],
              let op = body["op"] as? String else { return }

        switch op {
        case "begin":
            let name = (body["name"] as? String) ?? "output"
            let url = uniqueURL(for: name)
            if FileManager.default.fileExists(atPath: url.path) {
                try? FileManager.default.removeItem(at: url)
            }
            guard FileManager.default.createFile(atPath: url.path, contents: nil),
                  let fh = try? FileHandle(forWritingTo: url) else {
                reply(["ok": false, "error": "无法创建文件：\(url.path)"])
                return
            }
            handle = fh
            dest = url
            reply(["ok": true, "phase": "begin"])

        case "chunk":
            guard let fh = handle, let b64 = body["data"] as? String,
                  let data = Data(base64Encoded: b64) else { return }
            do { try fh.write(contentsOf: data) }
            catch {
                try? fh.close()
                handle = nil
                reply(["ok": false, "error": "写入失败：\(error.localizedDescription)"])
            }

        case "end":
            guard let fh = handle, let url = dest else {
                reply(["ok": false, "error": "没有进行中的保存"])
                return
            }
            try? fh.synchronize()
            try? fh.close()
            handle = nil
            let attrs = (try? FileManager.default.attributesOfItem(atPath: url.path)) ?? [:]
            let size = (attrs[.size] as? Int) ?? 0
            reply(["ok": true, "phase": "end", "path": url.path, "size": size])

        case "reveal":
            if let p = body["path"] as? String {
                NSWorkspace.shared.activateFileViewerSelecting([URL(fileURLWithPath: p)])
            }

        case "revealDownloads":
            NSWorkspace.shared.open(baseDir)

        default:
            break
        }
    }
}

// MARK: - AppDelegate

final class AppDelegate: NSObject, NSApplicationDelegate, WKUIDelegate {
    var window: NSWindow!
    var webView: WKWebView!
    let bridge = SaveBridge()
    var selftest: (fixture: String, outDir: String, snapshot: String?)?
    var openPanelFired = false

    func applicationDidFinishLaunching(_ note: Notification) {
        buildMenu()

        let config = WKWebViewConfiguration()
        config.userContentController.add(bridge, name: "ncmSave")
        config.preferences.setValue(true, forKey: "developerExtrasEnabled")

        webView = WKWebView(frame: .zero, configuration: config)
        webView.uiDelegate = self
        webView.setValue(false, forKey: "drawsBackground")   // 让页面背景与窗口一致
        webView.allowsMagnification = true
        bridge.webView = webView

        window = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 1040, height: 860),
            styleMask: [.titled, .closable, .miniaturizable, .resizable],
            backing: .buffered, defer: false)
        window.title = "NCM 转换器"
        window.minSize = NSSize(width: 720, height: 560)
        window.contentView = webView
        window.center()
        window.setFrameAutosaveName("NCMMainWindow")
        window.backgroundColor = NSColor(name: nil) { appearance in
            appearance.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua
                ? NSColor(srgbRed: 0.055, green: 0.063, blue: 0.078, alpha: 1)
                : NSColor(srgbRed: 0.969, green: 0.973, blue: 0.984, alpha: 1)
        }

        guard let html = Bundle.main.url(forResource: "index", withExtension: "html") else {
            NSAlert(error: NSError(domain: "NCM", code: 1,
                                   userInfo: [NSLocalizedDescriptionKey: "资源 index.html 缺失"]))
                .runModal()
            NSApp.terminate(nil)
            return
        }
        webView.loadFileURL(html, allowingReadAccessTo: html.deletingLastPathComponent())

        if selftest == nil {
            window.makeKeyAndOrderFront(nil)
            NSApp.activate(ignoringOtherApps: true)
        } else {
            window.orderBack(nil)
            runSelftest()
        }
    }

    /// 自测收尾：验证「点击选择」确实能走到原生面板
    private func verifyPicker(_ json: String) {
        openPanelFired = false
        webView.evaluateJavaScript(
            "document.getElementById('pick') && document.getElementById('pick').click();",
            completionHandler: nil)
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.2) {
            var out = json
            if let data = json.data(using: .utf8),
               var dict = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] {
                dict["openPanel"] = self.openPanelFired
                if let d = try? JSONSerialization.data(withJSONObject: dict),
                   let str = String(data: d, encoding: .utf8) { out = str }
            }
            print(out)
            let converted = out.contains("\"ok\":true")
            exit(converted && self.openPanelFired ? 0 : (converted ? 5 : 3))
        }
    }

    // MARK: - WKUIDelegate：文件选择框
    // WKWebView 不会自己弹 <input type="file"> 的选择框，必须在这里实现，
    // 否则「点击选择」完全没反应，只有拖拽可用。
    func webView(_ webView: WKWebView,
                 runOpenPanelWith parameters: WKOpenPanelParameters,
                 initiatedByFrame frame: WKFrameInfo,
                 completionHandler: @escaping ([URL]?) -> Void) {
        openPanelFired = true

        if selftest != nil {           // 自测：不弹窗，直接取消，只验证回调被调用
            completionHandler(nil)
            return
        }

        let panel = NSOpenPanel()
        panel.message = "选择要转换的 .ncm 文件"
        panel.prompt = "转换"
        panel.canChooseDirectories = false
        panel.canChooseFiles = true
        panel.allowsMultipleSelection = parameters.allowsMultipleSelection
        if let ncm = UTType(filenameExtension: "ncm") {
            panel.allowedContentTypes = [ncm]
        }
        let done: (NSApplication.ModalResponse) -> Void = { response in
            completionHandler(response == .OK ? panel.urls : nil)
        }
        if let w = self.window, w.isVisible {
            panel.beginSheetModal(for: w, completionHandler: done)   // 以 Sheet 形式从标题栏滑下
        } else {
            panel.begin(completionHandler: done)
        }
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        if !flag { window.makeKeyAndOrderFront(nil) }
        return true
    }

    private func buildMenu() {
        let main = NSMenu()

        let appItem = NSMenuItem()
        main.addItem(appItem)
        let appMenu = NSMenu()
        appItem.submenu = appMenu
        appMenu.addItem(withTitle: "关于 NCM 转换器", action: #selector(showAbout), keyEquivalent: "")
            .target = self
        appMenu.addItem(.separator())
        appMenu.addItem(withTitle: "隐藏 NCM 转换器", action: #selector(NSApplication.hide(_:)), keyEquivalent: "h")
        appMenu.addItem(withTitle: "隐藏其他", action: #selector(NSApplication.hideOtherApplications(_:)), keyEquivalent: "h")
            .keyEquivalentModifierMask = [.command, .option]
        appMenu.addItem(.separator())
        appMenu.addItem(withTitle: "退出 NCM 转换器", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")

        let fileItem = NSMenuItem()
        main.addItem(fileItem)
        let fileMenu = NSMenu(title: "文件")
        fileItem.submenu = fileMenu
        let openItem = NSMenuItem(title: "打开 .ncm 文件…", action: #selector(openFiles), keyEquivalent: "o")
        openItem.target = self
        fileMenu.addItem(openItem)

        let editItem = NSMenuItem()
        main.addItem(editItem)
        let edit = NSMenu(title: "编辑")
        editItem.submenu = edit
        edit.addItem(withTitle: "撤销", action: Selector(("undo:")), keyEquivalent: "z")
        edit.addItem(withTitle: "重做", action: Selector(("redo:")), keyEquivalent: "Z")
        edit.addItem(.separator())
        edit.addItem(withTitle: "剪切", action: #selector(NSText.cut(_:)), keyEquivalent: "x")
        edit.addItem(withTitle: "拷贝", action: #selector(NSText.copy(_:)), keyEquivalent: "c")
        edit.addItem(withTitle: "粘贴", action: #selector(NSText.paste(_:)), keyEquivalent: "v")
        edit.addItem(withTitle: "全选", action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")

        let windowItem = NSMenuItem()
        main.addItem(windowItem)
        let win = NSMenu(title: "窗口")
        windowItem.submenu = win
        win.addItem(withTitle: "最小化", action: #selector(NSWindow.miniaturize(_:)), keyEquivalent: "m")
        win.addItem(withTitle: "缩放", action: #selector(NSWindow.zoom(_:)), keyEquivalent: "")

        NSApp.mainMenu = main
    }

    @objc private func openFiles() {
        webView.evaluateJavaScript("document.getElementById('pick') && document.getElementById('pick').click();",
                                   completionHandler: nil)
    }

    @objc private func showAbout() {
        let alert = NSAlert()
        alert.messageText = "NCM 转换器 1.0"
        alert.informativeText = "网易云 NCM 本地解密转换\n纯本地运行 · 不上传文件 · 下载直接写入「下载」文件夹"
        alert.addButton(withTitle: "好")
        alert.runModal()
    }

    // MARK: - 自测

    private func runSelftest() {
        guard let test = selftest else { return }
        guard let data = FileManager.default.contents(atPath: test.fixture) else {
            FileHandle.standardError.write(Data("无法读取夹具\n".utf8))
            exit(2)
        }
        try? FileManager.default.createDirectory(atPath: test.outDir, withIntermediateDirectories: true)
        let b64 = data.base64EncodedString()
        let name = (test.fixture as NSString).lastPathComponent

        var didStart = false
        Timer.scheduledTimer(withTimeInterval: 0.25, repeats: true) { timer in
            if self.webView.isLoading || didStart { return }
            didStart = true
            timer.invalidate()

            if let snap = test.snapshot {
                let cfg = WKSnapshotConfiguration()
                cfg.rect = self.webView.bounds
                self.webView.takeSnapshot(with: cfg) { image, _ in
                    if let image = image, let tiff = image.tiffRepresentation,
                       let rep = NSBitmapImageRep(data: tiff),
                       let png = rep.representation(using: .png, properties: [:]) {
                        try? png.write(to: URL(fileURLWithPath: snap))
                    }
                }
            }

            let js = """
            (async () => {
              const sleep = (ms) => new Promise(r => setTimeout(r, ms));
              const stage = (v) => { window.__stage = v; };
              try {
                stage('decode');
                const bin = atob("\(b64)");
                const u8 = new Uint8Array(bin.length);
                for (let i = 0; i < bin.length; i++) u8[i] = bin.charCodeAt(i);
                const file = new File([u8], "\(name)", { type: "application/octet-stream" });
                stage('add');
                window.__ncmAddFiles([file]);
                let link = null;
                for (let i = 0; i < 400; i++) {
                  link = document.querySelector('.right a, .right button.dl');
                  if (link) break;
                  const err = document.querySelector('.status.err');
                  if (err) { window.__selftestResult = JSON.stringify({ ok:false, error:'convert: '+err.textContent, stage: window.__stage }); return; }
                  await sleep(50);
                }
                stage('output');
                if (!link) { window.__selftestResult = JSON.stringify({ ok:false, error:'no output', stage: window.__stage }); return; }
                link.click();
                for (let i = 0; i < 400; i++) {
                  if (window.__lastSavedPath) break;
                  await sleep(50);
                }
                stage('saved');
                window.__selftestResult = JSON.stringify({
                  ok: !!window.__lastSavedPath,
                  path: window.__lastSavedPath || null,
                  name: window.__lastSavedName || null,
                  rows: document.querySelectorAll('#list li').length,
                  stage: window.__stage
                });
              } catch (e) {
                window.__selftestResult = JSON.stringify({ ok:false, error:String(e), stage: window.__stage });
              }
            })();
            """
            self.webView.evaluateJavaScript(js, completionHandler: nil)

            var ticks = 0
            Timer.scheduledTimer(withTimeInterval: 0.2, repeats: true) { t2 in
                ticks += 1
                self.webView.evaluateJavaScript("window.__selftestResult || null") { value, _ in
                    if let json = value as? String {
                        t2.invalidate()
                        self.verifyPicker(json)
                        return
                    } else if ticks > 250 {
                        t2.invalidate()
                        self.webView.evaluateJavaScript("window.__stage || 'none'") { stage, _ in
                            print("{\"ok\":false,\"error\":\"timeout\",\"stage\":\"\(stage ?? "?")\"}")
                            exit(4)
                        }
                    }
                }
            }
        }
        RunLoop.main.run()
    }
}

// MARK: - 入口

let args = CommandLine.arguments
var delegate = AppDelegate()
if let i = args.firstIndex(of: "--selftest"), i + 2 < args.count {
    let snapshot = args.firstIndex(of: "--snapshot").flatMap { $0 + 1 < args.count ? args[$0 + 1] : nil }
    delegate.selftest = (args[i + 1], args[i + 2], snapshot)
}

let app = NSApplication.shared
app.setActivationPolicy(delegate.selftest == nil ? .regular : .accessory)
app.delegate = delegate
app.run()
