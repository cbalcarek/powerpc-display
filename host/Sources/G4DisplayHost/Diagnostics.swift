import AppKit
import CCodec
import Foundation
import ImageIO

/// Troubleshooting without anyone at the keyboard (0.15+).
///
/// * Every log line goes to `logs/mac.log` in the project folder (the one
///   Build Mac App.command records), or ~/Library/Logs/PowerPC Display/ if
///   there isn't one. PowerPC Macs with 0.15+ send their own log lines too:
///   `logs/ppc-<name>.log`.
/// * Writing a test's name into `logs/run-test.txt` runs it and writes
///   `logs/results/<time>-<test>.txt` (and `logs/test-status.txt` while it
///   runs). Only the tests below exist; nothing else can be run this way.
///
///   status            settings, versions, each PowerPC Mac's state
///   scroll [name]     a page of text scrolled at three speeds on that Mac's screen
///   video [name]      a moving picture (like a video) for 20 s
///   decode [name]     the PowerPC Mac decodes and draws test pictures itself
///   picture [name]    what the PowerPC Mac holds vs what this Mac sent, pixel by pixel
///   sound [name]      a tone played through it for 8 s
///   stop              ends a running test
///
/// [name]: part of the PowerPC Mac's name; default the first connected one.
/// All of it is off with the Diagnostics switch (UserDefaults "diagnostics").
final class Diagnostics: @unchecked Sendable {
    static let shared = Diagnostics()
    static let enabledKey = "diagnostics"
    static let tests = ["status", "scroll", "video", "decode", "picture", "sound"]

    /// where logs and results go
    let dir: URL
    private let q = DispatchQueue(label: "ppcdisplay.diagnostics", qos: .utility)
    private let lock = NSLock()
    private var _enabled: Bool
    private var _capture: [String]?                 // lines collected for a running test
    private var _abort = false
    private var files: [String: FileHandle] = [:]  // (q)
    private let stamp: DateFormatter = {          // (q)
        let f = DateFormatter()
        f.locale = Locale(identifier: "en_US_POSIX")
        f.dateFormat = "yyyy-MM-dd HH:mm:ss.SSS"
        return f
    }()

    // main thread
    weak var group: HostGroup?
    private var watcher: Timer?
    private var running = false

    private init() {
        _enabled = UserDefaults.standard.object(forKey: Self.enabledKey) as? Bool ?? true
        if let r = UserDefaults.standard.string(forKey: "releasesDir") {
            dir = URL(fileURLWithPath: r).deletingLastPathComponent().appendingPathComponent("logs", isDirectory: true)
        } else {
            dir = FileManager.default.urls(for: .libraryDirectory, in: .userDomainMask)[0]
                .appendingPathComponent("Logs/PowerPC Display", isDirectory: true)
        }
    }

    var enabled: Bool {
        get { lock.lock(); defer { lock.unlock() }; return _enabled }
        set {
            lock.lock(); _enabled = newValue; lock.unlock()
            UserDefaults.standard.set(newValue, forKey: Self.enabledKey)
        }
    }

    // MARK: - logs (any thread)

    /// a line of this Mac's log (from log())
    func macLog(_ line: String) {
        lock.lock()
        let on = _enabled
        if on { _capture?.append(line) }
        lock.unlock()
        if on { append(line, to: "mac.log") }
    }

    /// new lines from a PowerPC Mac's own log
    func peerLog(_ name: String, _ text: String) {
        let lines = text.split(separator: "\n", omittingEmptySubsequences: true).map(String.init)
        guard !lines.isEmpty else { return }
        lock.lock()
        let on = _enabled
        if on, _capture != nil { _capture! += lines.map { "[\(name)] \($0)" } }
        lock.unlock()
        if on { append(lines.joined(separator: "\n"), to: "ppc-\(Self.slug(name)).log") }
    }

    static func slug(_ name: String) -> String {
        let s = name.lowercased().map { $0.isLetter || $0.isNumber ? String($0) : "-" }.joined()
        let t = s.split(separator: "-").joined(separator: "-")
        return t.isEmpty ? "powerpc-mac" : t
    }

    private func append(_ text: String, to name: String) {
        let when = Date()
        q.async {
            let t = self.stamp.string(from: when)
            let body = text.split(separator: "\n", omittingEmptySubsequences: false)
                .map { "\(t) \($0)" }.joined(separator: "\n") + "\n"
            guard let fh = self.handle(name) else { return }
            _ = fh.seekToEndOfFile()
            fh.write(Data(body.utf8))
            if fh.offsetInFile > 5_000_000 {            // keep it small: the previous one as .old
                fh.closeFile()
                self.files[name] = nil
                let u = self.dir.appendingPathComponent(name), old = self.dir.appendingPathComponent(name + ".old")
                try? FileManager.default.removeItem(at: old)
                try? FileManager.default.moveItem(at: u, to: old)
            }
        }
    }

    private func handle(_ name: String) -> FileHandle? {       // (q)
        if let h = files[name] { return h }
        let u = dir.appendingPathComponent(name)
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        if !FileManager.default.fileExists(atPath: u.path) {
            FileManager.default.createFile(atPath: u.path, contents: nil)
        }
        guard let h = try? FileHandle(forWritingTo: u) else { return nil }
        files[name] = h
        return h
    }

    private func writeFile(_ rel: String, _ text: String) {
        let u = dir.appendingPathComponent(rel)
        try? FileManager.default.createDirectory(at: u.deletingLastPathComponent(), withIntermediateDirectories: true)
        try? Data(text.utf8).write(to: u, options: .atomic)
    }

    // MARK: - the test runner (main thread)

    func start(group: HostGroup) {
        self.group = group
        let v = Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? "?"
        macLog("--- PowerPC Display \(v) started on macOS \(ProcessInfo.processInfo.operatingSystemVersionString); diagnostics in \(dir.path)")
        watcher = Timer.scheduledTimer(withTimeInterval: 2, repeats: true) { [weak self] _ in self?.checkRequest() }
    }

    private func checkRequest() {
        guard enabled else { return }
        let u = dir.appendingPathComponent("run-test.txt")
        guard let data = try? Data(contentsOf: u) else { return }
        try? FileManager.default.removeItem(at: u)
        let words = String(decoding: data, as: UTF8.self)
            .trimmingCharacters(in: .whitespacesAndNewlines).split(separator: " ", maxSplits: 1).map(String.init)
        guard let test = words.first?.lowercased() else { return }
        let target = words.count > 1 ? words[1] : nil
        if test == "stop" {
            lock.lock(); _abort = true; lock.unlock()
            return
        }
        guard !running else {
            writeFile("test-status.txt", "busy: a test is running; \(test) not started\n")
            return
        }
        guard Self.tests.contains(test) else {
            writeFile("test-status.txt", "unknown test “\(test)”. Tests: \(Self.tests.joined(separator: ", ")), stop\n")
            return
        }
        running = true
        lock.lock(); _abort = false; lock.unlock()
        DispatchQueue.global(qos: .userInitiated).async {
            self.run(test, target: target)
            DispatchQueue.main.async { self.running = false }
        }
    }

    // MARK: - running a test (its own thread; UI work hops to main)

    private var aborted: Bool { lock.lock(); defer { lock.unlock() }; return _abort }

    private func beginCapture() { lock.lock(); _capture = []; lock.unlock() }
    private func takeCapture() -> [String] {
        lock.lock(); defer { lock.unlock() }
        let c = _capture ?? []
        _capture = []
        return c
    }
    private func endCapture() { lock.lock(); _capture = nil; lock.unlock() }

    /// sleeps up to `s` seconds; false if the test was stopped meanwhile
    private func wait(_ s: Double, until: (() -> Bool)? = nil) -> Bool {
        let end = Date().addingTimeInterval(s)
        while Date() < end {
            if aborted { return false }
            if let until, until() { return true }
            Thread.sleep(forTimeInterval: 0.1)
        }
        return !aborted
    }

    private func run(_ test: String, target: String?) {
        let started = Date()
        let f = DateFormatter()
        f.locale = Locale(identifier: "en_US_POSIX")
        f.dateFormat = "yyyy-MM-dd_HHmmss"
        let file = "results/\(f.string(from: started))-\(test).txt"
        var out: [String] = []

        let host: Host? = DispatchQueue.main.sync { self.pick(target) }
        if test != "status" && host == nil {
            let msg = target.map { "no connected PowerPC Mac matches “\($0)”" } ?? "no PowerPC Mac is connected"
            writeFile("test-status.txt", "\(test): \(msg)\n")
            writeFile(file, "\(test): \(msg)\n")
            return
        }
        let name = host?.peerName ?? ""
        writeFile("test-status.txt", "running \(test)\(name.isEmpty ? "" : " on “\(name)”") since \(started)\n")
        log("diagnostics: running \(test)\(name.isEmpty ? "" : " on “\(name)”")")

        switch test {
        case "status": out = status()
        case "scroll": out = scrollTest(host!)
        case "video": out = videoTest(host!)
        case "decode": out = decodeTest(host!)
        case "picture": out = pictureTest(host!, file: file)
        case "sound": out = soundTest(host!)
        default: break
        }
        endCapture()
        let secs = Date().timeIntervalSince(started)
        let head = "\(test)\(name.isEmpty ? "" : " on “\(name)”"), \(started), \(String(format: "%.0f", secs)) s\(aborted ? " (STOPPED)" : "")\n"
        writeFile(file, head + "\n" + out.joined(separator: "\n") + "\n")
        writeFile("test-status.txt", "done: \(test) → \(file)\n")
        log("diagnostics: \(test) done → \(file)")
    }

    /// the connected PowerPC Mac whose name contains `target` (main thread)
    private func pick(_ target: String?) -> Host? {
        let connected = group?.hosts.filter { $0.isConnectedNow } ?? []
        guard let target, !target.isEmpty else { return connected.first }
        let t = target.lowercased()
        return connected.first { $0.peerName.lowercased().contains(t) || ($0.macName ?? "").lowercased().contains(t) }
    }

    // MARK: status

    private func status() -> [String] {
        var o: [String] = []
        let info = Bundle.main.infoDictionary
        o.append("PowerPC Display \(info?["CFBundleShortVersionString"] as? String ?? "?") (\(info?["CFBundleVersion"] as? String ?? "?"))")
        o.append("macOS \(ProcessInfo.processInfo.operatingSystemVersionString), \(ProcessInfo.processInfo.processorCount) cores")
        let hosts: [Host] = DispatchQueue.main.sync { self.group?.hosts ?? [] }
        let g: (Bool, Bool, Bool, Bool, Int)? = DispatchQueue.main.sync {
            guard let g = self.group else { return nil }
            return (g.isMirror, g.smoothVideo, g.fastVideo, g.isHeadless, g.fps)
        }
        if let g {
            o.append("settings: mirror \(g.0), smooth video \(g.1), match video to network \(g.2), main display (headless) \(g.3), \(g.4) fps, screen capture allowed \(CGPreflightScreenCaptureAccess()), keyboard/mouse allowed \(Host.canPostEvents)")
        }
        o.append("PowerPC Macs: \(hosts.count)")
        for h in hosts {
            let s: String = h.encQ.sync {
                "  “\(h.peerName.isEmpty ? (h.macName ?? "?") : h.peerName)”: connected \(h.isConnectedNow), app \(h.peerVersion.isEmpty ? "?" : h.peerVersion), \(h.W)x\(h.H) \(h.depth)-bit, \(h.slots) cache tiles, mirror \(h.isMirror), sound \(h.soundOn) (playing \(h.audioOn)), keyboard/mouse \(h.sentInputOn), video level \(h.effectiveVideoLevel), diagnostics \(h.clientDiag ? (h.diagLogsOn ? "on" : "off") : "not supported (PowerPC app older than 0.15)"), frame→screen \(String(format: "%.0f", h.rttAvg)) ms"
            }
            o.append(s)
        }
        o.append("")
        o.append("Last lines of mac.log:")
        o.append(contentsOf: tail("mac.log", 40))
        return o
    }

    private func tail(_ name: String, _ n: Int) -> [String] {
        q.sync { files[name]?.synchronizeFile() }
        guard let d = try? Data(contentsOf: dir.appendingPathComponent(name)) else { return ["(none)"] }
        let lines = String(decoding: d.suffix(20_000), as: UTF8.self).split(separator: "\n").map(String.init)
        return Array(lines.suffix(n))
    }

    // MARK: windows on the PowerPC Mac's screen

    private func screen(of h: Host) -> NSScreen? {    // main
        let did = h.isMirror ? CGMainDisplayID() : (h.virtualDisplayID ?? h.displayID)
        return NSScreen.screens.first {
            ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == did
        }
    }

    private func makeWindow(_ frame: NSRect, view: NSView) -> NSWindow {   // main
        let w = NSWindow(contentRect: frame, styleMask: [.borderless], backing: .buffered, defer: false)
        w.isReleasedWhenClosed = false
        w.level = .floating
        w.contentView = view
        w.title = "PowerPC Display test"
        w.orderFrontRegardless()
        return w
    }

    /// The stats lines captured during one phase, summed up.
    private func summary(_ label: String, _ lines: [String], peer: String) -> [String] {
        func nums(_ l: String, _ key: String) -> Double? {
            guard let r = l.range(of: key) else { return nil }
            let before = l[..<r.lowerBound].split(separator: " ").last ?? ""
            return Double(before.trimmingCharacters(in: CharacterSet(charactersIn: ",(")))
        }
        func after(_ l: String, _ key: String) -> Double? {
            guard let r = l.range(of: key) else { return nil }
            let rest = l[r.upperBound...].trimmingCharacters(in: .whitespaces)
            return Double(rest.split(separator: " ").first ?? "")
        }
        func avg(_ v: [Double]) -> String { v.isEmpty ? "–" : String(format: "%.1f", v.reduce(0, +) / Double(v.count)) }
        let mine = lines.filter { $0.hasPrefix("“\(peer)”:") && $0.contains(" fps ") }
        let theirs = lines.filter { $0.hasPrefix("“\(peer)” says:") }
        let video = Set(mine.compactMap { l -> String? in l.components(separatedBy: "video ").last })
        var o = ["\(label):",
                 "  Mac:     \(avg(mine.compactMap { nums($0, "fps") })) fps, \(avg(mine.compactMap { nums($0, "KB/s") })) KB/s, frame→screen \(avg(mine.compactMap { after($0, "frame→screen") })) ms, waits \(avg(mine.compactMap { after($0, "waits") })), scroll copies \(avg(mine.compactMap { after($0, "scroll copies") })), video \(video.sorted().joined(separator: "/"))",
                 "  PowerPC: \(avg(theirs.compactMap { nums($0, "frames/s") })) frames/s, decode \(avg(theirs.compactMap { after($0, "decode") })) ms, GPU wait \(avg(theirs.compactMap { after($0, "GPU wait") })) ms, upload \(avg(theirs.compactMap { after($0, "upload") })) ms, flush \(avg(theirs.compactMap { after($0, "flush") })) ms"]
        if mine.isEmpty && theirs.isEmpty { o.append("  (no stats arrived: nothing was sent?)") }
        return o
    }

    // MARK: scroll

    private func scrollTest(_ h: Host) -> [String] {
        let peer = h.peerName
        var out: [String] = [], raw: [String] = []
        var win: NSWindow?, timer: Timer?
        let ok: Bool = DispatchQueue.main.sync {
            guard let sc = self.screen(of: h) else { return false }
            let page = TestPage(frame: NSRect(x: 0, y: 0, width: sc.frame.width, height: 40_000))
            let sv = NSScrollView(frame: NSRect(origin: .zero, size: sc.visibleFrame.size))
            sv.documentView = page
            sv.hasVerticalScroller = true
            sv.contentView.scroll(to: NSPoint(x: 0, y: page.frame.height - sv.contentSize.height))   // top
            win = self.makeWindow(sc.visibleFrame, view: sv)
            return true
        }
        guard ok, let w = win else { return ["couldn't find “\(peer)”'s screen"] }
        defer { DispatchQueue.main.sync { timer?.invalidate(); w.orderOut(nil) } }
        guard wait(3) else { return ["stopped"] }

        for (label, step) in [("slow scroll (120 px/s)", 2.0), ("medium scroll (360 px/s)", 6.0), ("fast scroll (960 px/s)", 16.0)] {
            DispatchQueue.main.sync {
                timer?.invalidate()
                guard let sv = w.contentView as? NSScrollView, let doc = sv.documentView else { return }
                timer = Timer.scheduledTimer(withTimeInterval: 1.0 / 60, repeats: true) { _ in
                    var y = sv.contentView.bounds.origin.y - step               // flipped = false: down the page
                    if y < 0 { y = doc.frame.height - sv.contentSize.height }
                    sv.contentView.scroll(to: NSPoint(x: 0, y: y))
                    sv.reflectScrolledClipView(sv.contentView)
                }
            }
            beginCapture()
            guard wait(11) else { break }
            let lines = takeCapture()
            out += summary(label, lines, peer: peer)
            raw += ["", "--- \(label)"] + lines
        }
        return out + ["", "Log lines during the test:"] + raw
    }

    // MARK: video

    private func videoTest(_ h: Host) -> [String] {
        let peer = h.peerName
        var win: NSWindow?, timer: Timer?
        let ok: Bool = DispatchQueue.main.sync {
            guard let sc = self.screen(of: h) else { return false }
            let size = NSSize(width: min(854, sc.visibleFrame.width), height: min(480, sc.visibleFrame.height))
            let r = NSRect(x: sc.visibleFrame.midX - size.width / 2, y: sc.visibleFrame.midY - size.height / 2,
                           width: size.width, height: size.height)
            let v = TestVideo(frame: NSRect(origin: .zero, size: size))
            win = self.makeWindow(r, view: v)
            timer = Timer.scheduledTimer(withTimeInterval: 1.0 / 30, repeats: true) { _ in v.frameNo += 1; v.needsDisplay = true }
            return true
        }
        guard ok, let w = win else { return ["couldn't find “\(peer)”'s screen"] }
        defer { DispatchQueue.main.sync { timer?.invalidate(); w.orderOut(nil) } }
        var out: [String] = [], raw: [String] = []
        for label in ["video, first 10 s", "video, next 10 s"] {
            beginCapture()
            guard wait(10) else { break }
            let lines = takeCapture()
            out += summary(label, lines, peer: peer)
            out += lines.filter { $0.contains("video quality:") }.map { "  " + $0 }
            raw += ["", "--- \(label)"] + lines
        }
        return out + ["", "Log lines during the test:"] + raw
    }

    // MARK: decode (the PowerPC Mac's own benchmark)

    private func decodeTest(_ h: Host) -> [String] {
        guard h.encQ.sync(execute: { h.clientDiag }) else {
            return ["“\(h.peerName)” has a PowerPC app older than 0.15: it can't run the benchmark"]
        }
        beginCapture()
        h.encQ.async { h.requestBench() }
        var lines: [String] = []
        let done = wait(120) {
            self.lock.lock(); defer { self.lock.unlock() }
            return self._capture?.contains { $0.contains("benchmark: done") || $0.contains("benchmark: not enough") } ?? false
        }
        lines = takeCapture()
        var out = lines.filter { $0.contains("benchmark:") }
        if !done { out.append("(no result within 2 minutes)") }
        return out + ["", "Log lines during the test:"] + lines
    }

    // MARK: picture (snapshot vs model)

    private func pictureTest(_ h: Host, file: String) -> [String] {
        guard h.encQ.sync(execute: { h.clientDiag }) else {
            return ["“\(h.peerName)” has a PowerPC app older than 0.15: it can't send a snapshot"]
        }
        let sem = DispatchSemaphore(value: 0)
        var result: SnapshotResult?
        h.encQ.async { h.requestSnapshot(step: 2) { r in result = r; sem.signal() } }
        if sem.wait(timeout: .now() + 30) == .timedOut { return ["no snapshot within 30 s"] }
        guard let r = result else { return ["the snapshot couldn't be requested (disconnected?)"] }
        let base = (file as NSString).deletingPathExtension
        writePNG(r.ppc, r, to: base + "-powerpc.png")
        writePNG(r.mac, r, to: base + "-mac.png")
        let total = r.w * r.h
        var o = ["snapshot: \(r.w)x\(r.h) (every \(r.step)\(r.step == 2 ? "nd" : "th") pixel of \(r.w * r.step)x\(r.h * r.step)), \(r.bpp * 8)-bit",
                 String(format: "pixels that differ: %ld of %ld (%.3f%%)", r.differ, total, 100 * Double(r.differ) / Double(max(total, 1)))]
        if r.differ > 0, let b = r.box {
            o.append("differences inside x \(b.minX * r.step)…\(b.maxX * r.step), y \(b.minY * r.step)…\(b.maxY * r.step) (full-screen pixels)")
            o.append("largest difference in a colour channel: \(r.maxDelta)")
        } else {
            o.append("the PowerPC Mac holds exactly what this Mac sent")
        }
        o.append("images: \((base as NSString).lastPathComponent)-powerpc.png and -mac.png")
        return o
    }

    private func writePNG(_ px: [UInt8], _ r: SnapshotResult, to rel: String) {
        let info: UInt32 = r.bpp == 4
            ? CGImageAlphaInfo.noneSkipFirst.rawValue | CGBitmapInfo.byteOrder32Big.rawValue
            : CGImageAlphaInfo.noneSkipFirst.rawValue | CGBitmapInfo.byteOrder16Big.rawValue
        guard let prov = CGDataProvider(data: Data(px) as CFData),
              let img = CGImage(width: r.w, height: r.h, bitsPerComponent: r.bpp == 4 ? 8 : 5, bitsPerPixel: r.bpp * 8,
                                bytesPerRow: r.w * r.bpp, space: CGColorSpaceCreateDeviceRGB(),
                                bitmapInfo: CGBitmapInfo(rawValue: info), provider: prov, decode: nil,
                                shouldInterpolate: false, intent: .defaultIntent) else { return }
        let u = dir.appendingPathComponent(rel)
        try? FileManager.default.createDirectory(at: u.deletingLastPathComponent(), withIntermediateDirectories: true)
        guard let dst = CGImageDestinationCreateWithURL(u as CFURL, "public.png" as CFString, 1, nil) else { return }
        CGImageDestinationAddImage(dst, img, nil)
        CGImageDestinationFinalize(dst)
    }

    // MARK: sound

    private func soundTest(_ h: Host) -> [String] {
        guard Host.canPlaySound else { return ["sound needs macOS 13 or later on this Mac"] }
        let peer = h.peerName
        let wasOn = h.soundOn
        // sound plays on one PowerPC Mac at a time: put it back where it was afterwards
        let before: Host? = DispatchQueue.main.sync { self.group?.hosts.first { $0.soundOn } }
        if !wasOn { DispatchQueue.main.sync { self.group?.setSound(true, for: h) } }
        defer {
            if !wasOn {
                DispatchQueue.main.sync {
                    if let b = before { self.group?.setSound(true, for: b) } else { self.group?.setSound(false, for: h) }
                }
            }
        }
        guard wait(2) else { return ["stopped"] }
        let tone = Self.toneWAV(seconds: 8)
        var snd: NSSound?
        beginCapture()
        DispatchQueue.main.sync { snd = NSSound(data: tone); snd?.play() }
        _ = wait(11)
        DispatchQueue.main.sync { snd?.stop() }
        let lines = takeCapture()
        var out = ["played a 440 Hz tone for 8 s\(wasOn ? "" : " (sound was switched to “\(peer)” for the test, then back)")"]
        out += lines.filter { $0.contains("sound") || $0.contains("Sound") }
        if !lines.contains(where: { $0.contains("[\(peer)] sound:") }) {
            out.append("(no sound counters from the PowerPC Mac: is its app 0.15+, and did sound reach it?)")
        }
        return out + ["", "Log lines during the test:"] + lines
    }

    static func toneWAV(seconds: Int) -> Data {
        let rate = 48_000, frames = rate * seconds
        var d = Data()
        func u32(_ v: Int) { var x = UInt32(v).littleEndian; d.append(Data(bytes: &x, count: 4)) }
        func u16(_ v: Int) { var x = UInt16(v).littleEndian; d.append(Data(bytes: &x, count: 2)) }
        d.append(Data("RIFF".utf8)); u32(36 + frames * 4); d.append(Data("WAVE".utf8))
        d.append(Data("fmt ".utf8)); u32(16); u16(1); u16(2); u32(rate); u32(rate * 4); u16(4); u16(16)
        d.append(Data("data".utf8)); u32(frames * 4)
        var pcm = [Int16](repeating: 0, count: frames * 2)
        for i in 0..<frames {
            let v = Int16(8000 * sin(2 * Double.pi * 440 * Double(i) / Double(rate)))
            pcm[i * 2] = v.littleEndian; pcm[i * 2 + 1] = v.littleEndian
        }
        pcm.withUnsafeBytes { d.append(contentsOf: $0) }
        return d
    }
}

// MARK: - snapshots

struct SnapshotResult {
    let w: Int, h: Int, step: Int, bpp: Int
    let ppc: [UInt8], mac: [UInt8]
    let differ: Int
    let box: (minX: Int, minY: Int, maxX: Int, maxY: Int)?
    let maxDelta: Int
}

struct SnapshotWaiter {
    let w: Int, h: Int, step: Int, bpp: Int
    let expected: [UInt8]
    let done: (SnapshotResult?) -> Void
}

extension Host {
    /// Ask for (or stop) the PowerPC Mac's log lines as Diagnostics is on or off. encQ.
    func refreshDiag() {
        let want = fd >= 0 && clientDiag && Diagnostics.shared.enabled
        guard want != diagLogsOn else { return }
        diagLogsOn = want
        if !writeAll(fd, message(type: Int(G4_MSG_DIAG), payload: [UInt8(G4_DIAG_LOGS), want ? 1 : 0])) {
            shutdown(fd, SHUT_RDWR)
        }
    }

    /// The PowerPC Mac measures decoding and drawing (several seconds, during
    /// which it doesn't answer). encQ.
    func requestBench() {
        guard fd >= 0, clientDiag else { return }
        quietOKUntil = nowMs() + 90_000
        if !writeAll(fd, message(type: Int(G4_MSG_DIAG), payload: [UInt8(G4_DIAG_BENCH)])) { shutdown(fd, SHUT_RDWR) }
    }

    /// What the PowerPC Mac holds, compared with what we sent: the encoder's
    /// model now matches the screen it will have after the frames already
    /// sent, which come before this request on the connection. encQ.
    func requestSnapshot(step wanted: Int, done: @escaping (SnapshotResult?) -> Void) {
        guard fd >= 0, clientDiag, let e = enc, W > 0, H > 0 else { done(nil); return }
        let bpp = depth == 16 ? 2 : 4
        var step = max(wanted, 1)
        while step < 16 && (W / step) * (H / step) * bpp > 3 << 20 { step *= 2 }    // as the PowerPC app does
        let w = W / step, h = H / step
        var exp = [UInt8](repeating: 0, count: w * h * bpp)
        let model = g4enc_model(e)!
        exp.withUnsafeMutableBufferPointer { d in
            for y in 0..<h {
                let row = model + (y * step) * W * bpp
                for x in 0..<w {
                    for k in 0..<bpp { d[(y * w + x) * bpp + k] = row[x * step * bpp + k] }
                }
            }
        }
        let id = nextSnapshotID
        nextSnapshotID &+= 1
        snapshotWaiters[id] = SnapshotWaiter(w: w, h: h, step: step, bpp: bpp, expected: exp, done: done)
        var p = [UInt8](repeating: 0, count: 6)
        p[0] = UInt8(G4_DIAG_SNAPSHOT); put32(&p, 1, id); p[5] = UInt8(step)
        if !writeAll(fd, message(type: Int(G4_MSG_DIAG), payload: p)) { shutdown(fd, SHUT_RDWR) }
    }

    /// G4_MSG_SNAPSHOT arrived. encQ.
    func snapshotArrived(_ p: [UInt8]) {
        let hdr = Int(G4_SNAPSHOT_HDR)
        let id = be32(p, 0), w = be16(p, 4), h = be16(p, 6), step = Int(p[8]), bpp = Int(p[9])
        guard let waiter = snapshotWaiters.removeValue(forKey: id) else { return }
        guard w == waiter.w, h == waiter.h, step == waiter.step, bpp == waiter.bpp, p.count == hdr + w * h * bpp else {
            log("diagnostics: snapshot \(w)x\(h) step \(step) \(bpp) B/px doesn't match the request (\(waiter.w)x\(waiter.h) step \(waiter.step))")
            waiter.done(nil)
            return
        }
        let ppc = Array(p[hdr...])
        let exp = waiter.expected
        var differ = 0, maxDelta = 0
        var minX = Int.max, minY = Int.max, maxX = -1, maxY = -1
        for y in 0..<h {
            for x in 0..<w {
                let o = (y * w + x) * bpp
                var same = true
                for k in 0..<bpp where ppc[o + k] != exp[o + k] { same = false; break }
                if same { continue }
                differ += 1
                minX = min(minX, x); maxX = max(maxX, x); minY = min(minY, y); maxY = max(maxY, y)
                if bpp == 4 {
                    for k in 1..<4 { maxDelta = max(maxDelta, abs(Int(ppc[o + k]) - Int(exp[o + k]))) }
                } else {
                    let a = Int(ppc[o]) << 8 | Int(ppc[o + 1]), b = Int(exp[o]) << 8 | Int(exp[o + 1])
                    for sh in [10, 5, 0] { maxDelta = max(maxDelta, abs(((a >> sh) & 31) - ((b >> sh) & 31)) * 8) }
                }
            }
        }
        waiter.done(SnapshotResult(w: w, h: h, step: step, bpp: bpp, ppc: ppc, mac: exp, differ: differ,
                                   box: differ > 0 ? (minX, minY, maxX, maxY) : nil, maxDelta: maxDelta))
    }
}

// MARK: - test content

/// A long page of text lines with stripes and colour swatches, like a
/// document or a web page.
final class TestPage: NSView {
    private let font = NSFont.systemFont(ofSize: 13)
    private let words = ["The", "quick", "brown", "fox", "jumps", "over", "the", "lazy", "dog", "while", "PowerPC",
                         "Display", "scrolls", "a", "long", "page", "of", "text", "at", "a", "steady", "speed"]
    override func draw(_ dirty: NSRect) {
        let lineH: CGFloat = 20
        NSColor.white.setFill()
        dirty.fill()
        let first = max(0, Int(dirty.minY / lineH)), last = Int(dirty.maxY / lineH) + 1
        let attrs: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: NSColor.black]
        for i in first...last {
            let y = CGFloat(i) * lineH
            if (i / 10) % 2 == 1 {
                NSColor(calibratedWhite: 0.94, alpha: 1).setFill()
                NSRect(x: 0, y: y, width: bounds.width, height: lineH).fill()
            }
            NSColor(calibratedHue: CGFloat(i % 12) / 12, saturation: 0.6, brightness: 0.9, alpha: 1).setFill()
            NSRect(x: 8, y: y + 4, width: 12, height: 12).fill()
            var s = "Line \(i)  "
            for k in 0..<12 { s += words[(i * 7 + k * 3) % words.count] + " " }
            (s as NSString).draw(at: NSPoint(x: 28, y: y + 2), withAttributes: attrs)
        }
    }
}

/// Changes everywhere, every frame, like a playing video.
final class TestVideo: NSView {
    var frameNo = 0
    private lazy var noise: CGImage? = {
        let w = 1024, h = 640
        var px = [UInt8](repeating: 0, count: w * h * 4)
        var r: UInt32 = 12345
        for y in 0..<h {
            for x in 0..<w {
                r = r &* 1664525 &+ 1013904223
                let n = Int(r >> 27)                                        // 0...31
                let o = (y * w + x) * 4
                px[o] = UInt8((x / 4 + n) & 255); px[o + 1] = UInt8((y / 3 + n) & 255)
                px[o + 2] = UInt8(((x + y) / 6 + n) & 255); px[o + 3] = 255
            }
        }
        guard let prov = CGDataProvider(data: Data(px) as CFData) else { return nil }
        return CGImage(width: w, height: h, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: w * 4,
                       space: CGColorSpaceCreateDeviceRGB(),
                       bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipLast.rawValue),
                       provider: prov, decode: nil, shouldInterpolate: false, intent: .defaultIntent)
    }()
    override func draw(_ dirty: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext, let img = noise else { return }
        let dx = CGFloat((frameNo * 7) % 160), dy = CGFloat((frameNo * 3) % 140)
        ctx.draw(img, in: CGRect(x: -dx, y: -dy, width: CGFloat(img.width), height: CGFloat(img.height)))
        let t = CGFloat(frameNo) / 30
        NSColor(calibratedHue: (t / 4).truncatingRemainder(dividingBy: 1), saturation: 0.8, brightness: 1, alpha: 0.8).setFill()
        NSBezierPath(ovalIn: NSRect(x: bounds.midX + 200 * cos(t) - 60, y: bounds.midY + 120 * sin(t * 1.3) - 60,
                                    width: 120, height: 120)).fill()
    }
}
