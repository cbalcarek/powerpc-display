import AppKit
import CCodec
import CDiscovery
import CoreMedia
import CoreVideo
import CVirtualDisplay
import Foundation
import ScreenCaptureKit

/// Owns one connection to the PowerPC Mac at a time.
///
/// Files:
///   Host.swift          state, settings, connect → pair → stream lifecycle
///   HostDiscovery.swift finding the PowerPC Mac (remembered address, Bonjour)
///   Pairing.swift       HELLO, pairing and the per-connection proof
///   HostCapture.swift   virtual display, ScreenCaptureKit, frames → encoder
///   HostSender.swift    encode/flow control, pings, ACKs, cursor messages, stats
///
/// Threading (who owns what):
///   connection thread  – the connect loop: discovery, handshake, display
///                        setup, then blocks reading ACK/PONG until disconnect.
///                        Owns the "per-connection" and "discovery" state.
///   encQ               – everything that touches the encoder or writes to the
///                        socket: frames from ScreenCaptureKit arrive on it,
///                        cursor messages and pings are queued onto it.
///   main               – UI callbacks, the virtual display object, cursor tracking.
///   `lock`             – only the settings the UI changes.
final class Host: NSObject, SCStreamOutput, SCStreamDelegate, @unchecked Sendable {
    struct Config {
        var g4Address: String? = nil      // nil = find the PowerPC Mac with Bonjour
        var g4Name: String? = nil         // Bonjour: only this computer name
        var port: UInt16 = UInt16(G4_PORT)
        var fixedDisplayID: CGDirectDisplayID? = nil   // use an existing display (e.g. BetterDisplay)
        var fps: Int = 60
        var maxInFlight: UInt32 = 2
        var inFlightFixed = false              // --inflight given: no adaptive pacing
        var verbose = false
        var mirror = false                     // show the main display instead of a new one
        var smoothVideo = true                 // video regions as 4:2:2 (half the data, softer)
        var fastVideo = true                   // adapt video quality to what the network carries
    }

    enum Status: Equatable {
        case searching(String?)                 // address being tried, or nil = Bonjour
        case pairing(name: String, code: UInt32, waitingForOtherMac: Bool = false)
        case connected(name: String, width: Int, height: Int, depth: Int)
        case paused
        case needsScreenRecording
        case failed(String)
        case cantReach(String)                  // found it, but something in the way
    }

    struct Stats {
        var fps = 0.0, kbps = 0.0, latencyMs = 0.0, compression = 0.0
        var at = 0.0                            // nowMs() when measured
        var videoQuality: String?               // while video plays: "sharp", "smooth" or "half"

    }

    let cfg: Config
    let encQ = DispatchQueue(label: "ppcdisplay.encode", qos: .userInteractive)
    let cursor = CursorTracker()

    /// Called on the main thread.
    var onStatus: ((Status) -> Void)?
    var onStats: ((Stats) -> Void)?
    /// the PowerPC Mac's own numbers (decode, GPU wait, upload), every 5 s (main thread)
    var onPeerStats: ((String) -> Void)?
    /// a virtual display was just created (main thread)
    var onDisplayCreated: ((CGDirectDisplayID) -> Void)?

    // --- settings shared with the UI (guarded by lock) ---
    let lock = NSLock()
    var _enabled = true
    var _fps: Int
    var _mirror: Bool
    var _smoothVideo: Bool
    var _fastVideo: Bool
    var _asleep = false                        // this Mac (or its screens) went to sleep
    var _stopped = false                       // forgotten: this Host is finished
    var _releaseWhileAsleep = false            // lid closed: remove the virtual display too
    var _peerSleeping = false                  // ...and we told the PowerPC Mac to sleep too
    var _headless = false                      // this Mac has no monitor: keep our display, no mirroring
    var _useInput = true                       // take the PowerPC Mac's keyboard and mouse
    var _sound = false                         // play this Mac's sound on the PowerPC Mac
    var _stream: SCStream?
    var _scConfig: SCStreamConfiguration?
    let wake = DispatchSemaphore(value: 0)
    var lastStatus: Status?                     // post() may be called from any thread
    let statusLock = NSLock()

    // --- state owned by encQ ---
    var fd: Int32 = -1
    var enc: OpaquePointer?
    var clientYUV = false                      // the connected client can decode 4:2:2 rects
    var clientHalfVideo = false                // ...and half-resolution ones (0.11+)
    var clientSleeps = false                   // ...and sleeps when told to (0.11+)
    var peerVersion = ""                       // its app version (0.11+ tell us)
    var offered: TigerUpdate.Package?          // the update we offered it
    var sentBrightness = -1                    // brightness last sent (-1: none this connection)
    var refreshScheduled = false
    var sentID: UInt32 = 0
    var ackedID: UInt32 = 0
    var pending = false
    var sendTimes: [UInt32: Double] = [:]
    var hintScale: CGFloat = 1
    var hintOffX: CGFloat = 0, hintOffY: CGFloat = 0   // letterbox offsets (mirror mode)
    var lastHeard = 0.0                        // last ACK/PONG from the PowerPC Mac
    var lastInput = 0.0                        // last mouse move / click / scroll here
    var rttAvg = 0.0                           // smoothed frame -> screen time (ms)
    var paced = false                          // adaptive pacing: 1 frame in flight
    var pingTimer: DispatchSourceTimer?
    var pingSeq: UInt32 = 0
    var needFullIngest = true                  // next frame: convert the whole screen
    var lastFullIngest = 0.0
    var rectIngest = false                     // dirty-rect ingestion allowed (extend mode)
    var clientInput = false                    // the client can send its keyboard and mouse (0.13+)
    var clientAudio = false                    // ...and play sound (0.13+)
    var sentInputOn = false                    // we asked it for its keyboard and mouse
    var audioOn = false                        // capturing sound for it
    var audioTap: AnyObject?                   // SystemAudioTap while capturing that way (encQ)
    var clientDiag = false                     // ...and answers diagnostics requests (0.15+)
    var diagLogsOn = false                     // it sends us its log lines (Diagnostics)
    var quietOKUntil = 0.0                     // it's running a benchmark: no answers expected till then
    var snapshotWaiters: [UInt32: SnapshotWaiter] = [:]
    var nextSnapshotID: UInt32 = 1
    // --- sound being packed (audioQ) ---
    var adpcm = [g4_adpcm_state](repeating: g4_adpcm_state(pred: 0, index: 0), count: 2)
    var audioPending: [Int16] = []             // interleaved stereo, waiting for a whole packet
    var audioSeq: UInt32 = 0

    // --- keyboard and mouse from the PowerPC Mac (connection thread) ---
    var inputKey: [UInt8]?                     // from pairing, this connection only
    var lastInputSeq: UInt32 = 0
    var loggedFirstClick = false
    var inputMap = (display: CGDirectDisplayID(0), scale: CGFloat(1), offX: CGFloat(0), offY: CGFloat(0))
    let injector = InputInjector()
    let audioQ = DispatchQueue(label: "ppcdisplay.audio", qos: .userInteractive)

    // --- per-connection (connection thread) ---
    var W = 0, H = 0, depth = 32, slots = 0, widthMM = 0
    var peerName = ""
    var vdisplayName = ""
    var vdisplay: G4VirtualDisplay?
    var displayID: CGDirectDisplayID = 0

    // --- discovery (connection thread) ---
    var lastDiscoveryNote = ""
    /// where the PowerPC Mac was last reached (also across launches): tried
    /// first, before asking Bonjour
    var lastEndpoint: (host: String, port: UInt16, name: String)?
    /// a newer address from discovery (Mac OS 9 receivers), taken up by the
    /// connection thread (under lock)
    var _pendingEndpoint: (host: String, port: UInt16, name: String)?
    /// after a bad handshake there (e.g. UTM's port forward with nothing
    /// behind it), leave the remembered address alone for a while
    var endpointSkipUntil: Double = 0
    /// PowerPC Macs the user said no to (until the app is reopened)
    var declinedPairing = Set<String>()

    // --- stats (encQ) ---
    var statT0 = nowMs()
    var statFrames = 0, statBytes = 0, statRaw = 0, statBlocked = 0, statCopies = 0, statHits = 0
    var statYuv = 0, statRefresh = 0, statPal = 0, statVideo = 0
    // adaptive video quality (encQ): 0 lossless, 1 4:2:2, 2 4:2:2 at half resolution
    var videoLevel = 1
    var linkRate = 0.0                          // bytes/s the link carried while full (0 = unknown)
    var calmMs = 0.0                            // video playing without the link being full
    var upWaitMs = 4000.0                       // how long to wait before trying better quality
    var lastUpAt = 0.0
    var statRtt = 0.0, statRttN = 0

    init(config: Config) {
        cfg = config
        _fps = config.fps
        _mirror = config.mirror
        _smoothVideo = config.smoothVideo
        _fastVideo = config.fastVideo
        super.init()
        loadRememberedEndpoint()
    }

    func start() {
        let t = Thread { [weak self] in self?.connectLoop() }
        t.qualityOfService = .userInitiated
        t.start()
    }

    // MARK: - settings (any thread)

    var isEnabled: Bool { lock.lock(); defer { lock.unlock() }; return _enabled }
    var isStopped: Bool { lock.lock(); defer { lock.unlock() }; return _stopped }
    /// Connected right now (any thread).
    var isConnectedNow: Bool {
        statusLock.lock(); defer { statusLock.unlock() }
        if case .connected = lastStatus { return true }
        return false
    }
    /// Its virtual display (main thread).
    var virtualDisplayID: CGDirectDisplayID? { vdisplay?.displayID }

    /// The PowerPC Mac this Host serves (nil: whichever is found).
    var macName: String? { cfg.g4Name }

    /// Stop for good (the PowerPC Mac was forgotten): drop the connection
    /// and remove its display.
    func stop() {
        lock.lock(); _stopped = true; lock.unlock()
        dropConnection()
        wake.signal()
    }
    var fps: Int { lock.lock(); defer { lock.unlock() }; return _fps }
    /// mirroring is off while headless (there's no other screen to mirror)
    var isMirror: Bool { lock.lock(); defer { lock.unlock() }; return _mirror && !_headless }
    /// Extend or Mirror as chosen (even while headless)
    var mirrorChosen: Bool { lock.lock(); defer { lock.unlock() }; return _mirror }
    var smoothVideo: Bool { lock.lock(); defer { lock.unlock() }; return _smoothVideo }
    var fastVideo: Bool { lock.lock(); defer { lock.unlock() }; return _fastVideo }

    /// Pause/resume. Pausing drops the connection and removes the virtual display.
    func setEnabled(_ on: Bool) {
        lock.lock(); _enabled = on; lock.unlock()
        if on {
            wake.signal()
        } else {
            dropConnection()
        }
    }

    /// Send video regions as 4:2:2 YCbCr: half the data for video, slightly
    /// softer colour there. Applies immediately; text and still areas stay exact.
    func setSmoothVideo(_ on: Bool) {
        lock.lock(); _smoothVideo = on; lock.unlock()
        encQ.async {
            guard self.enc != nil else { return }
            self.applyVideoLevel()
            self.pending = true      // re-encode so video tiles become exact if turned off
            self.trySend()
        }
    }

    /// With Smoother Video: adjust the quality of video to what the network
    /// carries (see adaptVideo). Off: always 4:2:2 at full resolution.
    func setFastVideo(_ on: Bool) {
        lock.lock(); _fastVideo = on; lock.unlock()
        encQ.async {
            guard self.enc != nil else { return }
            if !on { self.videoLevel = 1 }
            self.applyVideoLevel()
        }
    }

    /// Switch between extending (a new virtual display) and mirroring the main
    /// display. Applied by dropping the connection; it reconnects at once.
    func setMirror(_ on: Bool) {
        lock.lock(); let changed = _mirror != on; _mirror = on; lock.unlock()
        guard changed else { return }
        dropConnection()
    }

    func setFPS(_ value: Int) {
        lock.lock()
        _fps = max(1, min(120, value))
        let s = _stream, conf = _scConfig, f = _fps
        lock.unlock()
        guard let s, let conf else { return }
        conf.minimumFrameInterval = CMTime(value: 1, timescale: CMTimeScale(f))
        Task { try? await s.updateConfiguration(conf) }
    }

    /// Forget every paired PowerPC Mac (they'll ask to pair again).
    func forgetPairings() {
        PairingStore.forgetAll()
        dropConnection()
    }

    func dropConnection() {
        encQ.async { if self.fd >= 0 { shutdown(self.fd, SHUT_RDWR) } }
    }

    func post(_ s: Status) {
        statusLock.lock()
        let changed = s != lastStatus
        lastStatus = s
        statusLock.unlock()
        guard changed else { return }
        DispatchQueue.main.async { self.onStatus?(s) }
    }

    // MARK: - connection lifecycle (connection thread)

    private func connectLoop() {
        var announced = false
        while true {
            if isStopped {
                releaseDisplay()
                return
            }
            if !isEnabled {
                post(.paused)
                releaseDisplay()
                while !isEnabled && !isStopped { _ = wake.wait(timeout: .now() + 1) }
                announced = false
            }
            if isAsleep {
                // keep the virtual display (and the windows on it) while
                // asleep, except with the lid closed (see macWillSleep)
                while isAsleep && !isStopped {
                    lock.lock(); let release = _releaseWhileAsleep; lock.unlock()
                    if release, vdisplay != nil {
                        log("lid closed: removing the PowerPC Mac's display so this Mac can sleep")
                        releaseDisplay()
                    }
                    _ = wake.wait(timeout: .now() + 1)
                }
                announced = false
                continue
            }
            prepareHeadlessDisplay()
            guard let conn = connectToG4(announced: &announced) else {
                sleep(cfg.g4Address == nil ? 1 : 2)
                continue
            }
            let (sock, name) = conn
            peerName = name
            if !isEnabled || isAsleep || isStopped { close(sock); continue }
            announced = false

            guard let hello = readHello(sock) else {
                log("bad hello"); endpointSkipUntil = nowMs() + 30_000; close(sock); sleep(1); continue
            }
            guard hello.supportsAuth else {
                log("\(name) runs an older PowerPC Display without pairing")
                post(.failed("Update PowerPC Display on “\(name)”: this version only connects to paired Macs."))
                close(sock); sleep(5); continue
            }
            inputKey = nil
            guard authenticate(sock, hello: hello, name: name) else {
                close(sock); sleep(2); continue
            }

            (W, H, depth, slots, widthMM) = (hello.width, hello.height, hello.depth, hello.slots, hello.widthMM)
            log("\(name) connected: \(W)x\(H), \(depth)-bit, \(slots) cache tiles\(widthMM > 0 ? ", \(widthMM) mm wide" : "")")
            rememberGeometry()

            let mirroring = isMirror
            if mirroring {
                releaseDisplay()                  // no extra display while mirroring
                displayID = CGMainDisplayID()
                log("mirroring the main display (\(displayID)) at \(W)x\(H)")
            }
            guard mirroring || setUpDisplay() else {
                log("could not create/find the display")
                post(.failed("Couldn't create the virtual display"))
                close(sock); sleep(3); continue
            }
            let yuv = hello.depth == 32 && hello.supportsYUV
            let half = yuv && hello.supportsHalfVideo
            if hello.mac.count == 6 { rememberMAC(hello.mac) }
            encQ.sync {
                clientSleeps = hello.mac.count == 6
                clientInput = hello.supportsInput
                clientAudio = hello.supportsAudio
                clientDiag = hello.supportsDiag
                diagLogsOn = false
                quietOKUntil = 0
                snapshotWaiters = [:]
                beginStreaming(sock, yuv: yuv, halfVideo: half, mirroring: mirroring)
                if let e = enc { g4enc_set_palette(e, hello.supportsPalette ? 1 : 0) }
            }

            let started = runAsync { try await self.startCapture() }
            if !started {
                if CGPreflightScreenCaptureAccess() {
                    log("screen capture failed")
                    post(.failed("Screen capture failed"))
                } else {
                    log("screen capture needs Screen Recording permission — waiting (no more reconnects)")
                    post(.needsScreenRecording)
                }
                teardown(sock)
                // don't keep reconnecting (each attempt would blank the
                // PowerPC Mac's screen); wait until permission is granted
                while !CGPreflightScreenCaptureAccess() && isEnabled { sleep(2) }
                sleep(1)
                continue
            }
            post(.connected(name: name, width: W, height: H, depth: depth))
            let did = displayID, sc = hintScale, ox = hintOffX, oy = hintOffY
            inputMap = (did, sc, ox, oy)
            lastInputSeq = 0
            loggedFirstClick = false
            encQ.async { self.refreshInputOn(); self.refreshDiag() }
            DispatchQueue.main.async {
                self.cursor.start(host: self, displayID: did, scale: sc, offsetX: ox, offsetY: oy)
            }

            readerLoop(sock)      // blocks until the PowerPC Mac goes away (or we pause)
            teardown(sock)
            log("\(name) disconnected")
            sleep(1)
        }
    }

    private func teardown(_ sock: Int32) {
        DispatchQueue.main.sync { self.cursor.stop() }
        lock.lock()
        let s = _stream
        _stream = nil; _scConfig = nil
        lock.unlock()
        if let s {
            _ = runAsync { try await s.stopCapture() }
        }
        encQ.sync { endStreaming(sock) }
    }

    /// Runs async work from the connection thread (not a Swift concurrency
    /// thread, so blocking here can't starve the cooperative pool) and waits.
    /// Returns false on error.
    func runAsync(_ body: @escaping @Sendable () async throws -> Void) -> Bool {
        let sem = DispatchSemaphore(value: 0)
        let ok = UnsafeMutablePointer<Bool>.allocate(capacity: 1)
        defer { ok.deallocate() }
        ok.pointee = true
        Task.detached {
            do { try await body() } catch {
                log("error: \(error.localizedDescription)")
                ok.pointee = false
            }
            sem.signal()
        }
        sem.wait()
        return ok.pointee
    }
}
