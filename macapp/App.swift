// GVCap: lossless VHS capture for the I-O DATA GV-USB2 on macOS.
// SwiftUI front end over the C++ capture engine (engine.h).
import SwiftUI
import AppKit

// MARK: - Performance measurement (to diagnose UI stalls)

final class Perf {
    static let shared = Perf()
    private let lock = NSLock()
    private var mainMax = 0.0, main50 = 0, main100 = 0, pings = 0
    private var tickMax = 0.0, tickSum = 0.0, ticks = 0
    private var pvFrames = 0, pvMaxGap = 0.0, pvLast = 0.0, pvWorkMax = 0.0, pvWorkSum = 0.0
    private var last = Date()
    private var file: FileHandle?
    var lines: [String] = []

    func start() {
        let dir = Bundle.main.bundleURL.deletingLastPathComponent().appendingPathComponent("_dev")
        if FileManager.default.fileExists(atPath: dir.path) {
            let p = dir.appendingPathComponent("perf.log").path
            let prev = dir.appendingPathComponent("perf.prev.log").path      // keep the previous session
            try? FileManager.default.removeItem(atPath: prev)
            try? FileManager.default.moveItem(atPath: p, toPath: prev)
            FileManager.default.createFile(atPath: p, contents: nil)
            file = FileHandle(forWritingAtPath: p)
        }
        // watchdog: how long the main thread takes to service a request (= how long the UI is blocked)
        Thread.detachNewThread {
            while true {
                let sent = CACurrentMediaTime()
                let sem = DispatchSemaphore(value: 0)
                DispatchQueue.main.async { self.mainLatency(CACurrentMediaTime() - sent); sem.signal() }
                _ = sem.wait(timeout: .now() + 2)
                Thread.sleep(forTimeInterval: 0.02)
            }
        }
    }
    private func mainLatency(_ d: Double) {
        lock.lock(); pings += 1; mainMax = max(mainMax, d); if d > 0.05 { main50 += 1 }; if d > 0.1 { main100 += 1 }; lock.unlock()
    }
    var enabled: Bool { file != nil }
    func note(_ t: String) { lines.append(t); file?.write((ISO8601DateFormatter().string(from: Date()) + "  " + t + "\n").data(using: .utf8)!) }
    func tick(_ d: Double) { lock.lock(); tickMax = max(tickMax, d); tickSum += d; ticks += 1; lock.unlock(); flushIfDue() }
    func previewFrame(work: Double) {
        let t = CACurrentMediaTime()
        lock.lock(); pvFrames += 1; if pvLast > 0 { pvMaxGap = max(pvMaxGap, t - pvLast) }; pvLast = t; pvWorkMax = max(pvWorkMax, work); pvWorkSum += work; lock.unlock()
    }
    private func flushIfDue() {
        let now = Date(), dt = now.timeIntervalSince(last)
        guard dt >= 2 else { return }
        lock.lock()
        let line = String(format: "%@  preview %.1f fps (max gap %.0f ms, avg work %.1f ms, max %.1f ms) | main thread: max delay %.0f ms, >50 ms %d times, >100 ms %d of %d | tick avg %.1f ms, max %.1f ms",
                          ISO8601DateFormatter().string(from: now), Double(pvFrames) / dt, pvMaxGap * 1000, pvFrames > 0 ? pvWorkSum / Double(pvFrames) * 1000 : 0, pvWorkMax * 1000,
                          mainMax * 1000, main50, main100, pings, ticks > 0 ? tickSum / Double(ticks) * 1000 : 0, tickMax * 1000)
        mainMax = 0; main50 = 0; main100 = 0; pings = 0; tickMax = 0; tickSum = 0; ticks = 0; pvFrames = 0; pvMaxGap = 0; pvWorkMax = 0; pvWorkSum = 0
        last = now
        lock.unlock()
        lines.append(line)
        file?.write((line + "\n").data(using: .utf8)!)
    }
}

// MARK: - Live data
// Everything that changes several times per second lives in a separate object. Only the views that show it
// (counters, histogram, meters) redraw; the window, the preview and the controls do not.

final class LiveStats: ObservableObject {
    var stats = VhsStats()
    var hist = [UInt32](repeating: 0, count: 256)
    var meterL = -96.0, meterR = -96.0, holdL = -96.0, holdR = -96.0
    var freeBytes: Int64 = -1
    var mbps = 0.0
}

// MARK: - Model

final class EngineModel: ObservableObject {
    static let shared: EngineModel = { migrateSettings(); return EngineModel() }()

    /// The app was called VHSRec before 0.3 (bundle id local.vhsrec.app): carry its settings over once.
    private static func migrateSettings() {
        let d = UserDefaults.standard
        guard !d.bool(forKey: "migratedFromVHSRec") else { return }
        if let old = d.persistentDomain(forName: "local.vhsrec.app") {
            for (k, v) in old where d.object(forKey: k) == nil { d.set(v, forKey: k) }
        }
        d.set(true, forKey: "migratedFromVHSRec")
    }
    let engine = vhs_create()
    private let work = DispatchQueue(label: "gvcap.engine")       // anything that may block (USB, closing the file)
    private let picQueue = DispatchQueue(label: "gvcap.picture")   // proc amp writes: never wait behind file open/close
    private let diskQueue = DispatchQueue(label: "gvcap.disk", qos: .utility)
    private var timer: Timer?
    private var activity: NSObjectProtocol?
    private let picLock = NSLock()
    private var pendingPicture: [Int32: Int32] = [:]                // last requested value per register
    private var pictureQueued = false
    var demo = false
    var folderOverride: String?          // automated tests only: never saved to preferences

    let live = LiveStats()
    private(set) var stats = VhsStats()                             // copy for the logic; redraws nothing
    @Published private(set) var isOpen = false
    @Published private(set) var isRecording = false
    @Published private(set) var videoHeight = 480
    @Published var connecting = false
    @Published var busy = false                                     // starting or finishing a recording
    @Published var errorText: String?
    var deviceInUse: Bool { errorText?.contains("in use by another app") == true }
    @Published var lastSummary = ""
    @Published var analysis: CaptureAnalysis?        // analysis of the last recording
    @Published var showAnalysis = false
    @Published var lastFile = ""
    private var lastBytes: UInt64 = 0
    private var lastBytesTime = Date()

    @Published var input: Int = UserDefaults.standard.object(forKey: "input") as? Int ?? 0 {       // 0 = S-Video, 1 = composite
        didSet { UserDefaults.standard.set(input, forKey: "input"); if oldValue != input { connect() } }
    }
    /// File name for the next recording (no extension). Empty = VHS_date_time_raw.
    @Published var fileName: String = UserDefaults.standard.string(forKey: "fileName") ?? "" {
        didSet { UserDefaults.standard.set(fileName, forKey: "fileName") }
    }
    var cleanFileName: String {
        var t = fileName.trimmingCharacters(in: .whitespacesAndNewlines)
        for ch in ["/", ":", "\\"] { t = t.replacingOccurrences(of: ch, with: "-") }
        if t.lowercased().hasSuffix(".avi") { t = String(t.dropLast(4)) }
        while t.hasPrefix(".") { t.removeFirst() }
        return String(t.prefix(200))
    }
    @Published var folder: String = UserDefaults.standard.string(forKey: "folder") ?? (NSHomeDirectory() + "/Movies/GVCap") {
        didSet { UserDefaults.standard.set(folder, forKey: "folder") }
    }
    @Published var monitor: Bool = UserDefaults.standard.object(forKey: "monitor") as? Bool ?? true {
        didSet { UserDefaults.standard.set(monitor, forKey: "monitor"); applyMonitor() }
    }
    @Published var volume: Double = UserDefaults.standard.object(forKey: "volume") as? Double ?? 0.8 {
        didSet { UserDefaults.standard.set(volume, forKey: "volume"); applyMonitor() }
    }
    // Video standard. Default: NTSC-J (NTSC-M without 7.5 IRE setup), which gave correct black levels on these tapes
    // (with NTSC-M setup removal the black level drops by about 17 codes).
    @Published var standard: Int = UserDefaults.standard.object(forKey: "standard") as? Int ?? Int(VHS_STD_NTSC_J) {
        didSet { UserDefaults.standard.set(standard, forKey: "standard"); if oldValue != standard { applyStandard() } }
    }
    @Published var detecting = false
    @Published var infoText: String?
    // Timer: stops the recording automatically at the chosen duration.
    @Published var timerOn: Bool = UserDefaults.standard.object(forKey: "timerOn") as? Bool ?? false {
        didSet { UserDefaults.standard.set(timerOn, forKey: "timerOn") }
    }
    @Published var timerMinutes: Int = UserDefaults.standard.object(forKey: "timerMinutes") as? Int ?? 120 {
        didSet { let c = min(max(timerMinutes, 1), 24 * 60); if c != timerMinutes { timerMinutes = c } else { UserDefaults.standard.set(timerMinutes, forKey: "timerMinutes") } }
    }
    var timerTestSeconds: Double?                                   // automated tests only
    var timerLimitSeconds: Double { timerTestSeconds ?? (timerOn ? Double(timerMinutes) * 60 : 0) }
    @Published var deinterlace: Bool = UserDefaults.standard.object(forKey: "deinterlace") as? Bool ?? true {
        didSet { UserDefaults.standard.set(deinterlace, forKey: "deinterlace") }
    }
    // The proc amp sliders use the same 0-255 scale as the Windows driver (measured with vhsrec-diag and the
    // equivalent sweep on the Mac). Windows defaults: 128, 105, 128, 128, 16.
    static let windowsDefaults: [Double] = [128, 105, 128, 128, 16]
    @Published var brightness = UserDefaults.standard.object(forKey: "picw.brightness") as? Double ?? 128
    @Published var contrast = UserDefaults.standard.object(forKey: "picw.contrast") as? Double ?? 105
    @Published var saturation = UserDefaults.standard.object(forKey: "picw.saturation") as? Double ?? 128
    @Published var hue = UserDefaults.standard.object(forKey: "picw.hue") as? Double ?? 128
    @Published var sharpness = UserDefaults.standard.object(forKey: "picw.sharpness") as? Double ?? 16

    /// Windows value -> TW9910 register. Brightness and hue: −128; sharpness: steps of 16 (16 chip levels);
    /// contrast: the Windows driver applies 2.2 % more gain than the same number on the chip.
    static func toChip(_ which: Int32, _ w: Double) -> Int32 {
        let v = Int(w.rounded())
        switch which {
        case 0, 3: return Int32(max(0, min(255, v)) - 128)
        case 1: return Int32(min(255, max(0, Int((Double(v) * 1.022).rounded()))))
        case 4: return Int32(max(0, min(255, v)) >> 4)
        default: return Int32(max(0, min(255, v)))
        }
    }


    func start() {
        timer = Timer.scheduledTimer(withTimeInterval: 0.1, repeats: true) { [weak self] _ in
            let t0 = CACurrentMediaTime(); self?.tick(); Perf.shared.tick(CACurrentMediaTime() - t0)
        }
        Perf.shared.start()
        startDiagnostics()
        connect()
    }

    func connect(usbReset: Bool = false, quiet: Bool = false) {
        guard !connecting, !isRecording else { return }
        connecting = true
        if !quiet { errorText = nil }
        let svideo: Int32 = input == 0 ? 1 : 0
        let std = Int32(standard)
        let isDemo: Int32 = demo ? 1 : 0
        work.async {
            var cfg = VhsConfig(svideo: svideo, standard: std, demo: isDemo, resample: 1, usbReset: usbReset ? 1 : 0)
            let ok = vhs_open(self.engine, &cfg)
            let err = String(cString: vhs_last_error(self.engine))
            DispatchQueue.main.async { Perf.shared.note("connect\(usbReset ? " with USB reset" : ""): standard \(standardName(Int(std))) -> \(ok != 0 ? "ok" : "error: " + err)") }
            var s = VhsStats()
            vhs_get_stats(self.engine, &s)
            DispatchQueue.main.async {
                self.connecting = false
                if ok != 0 { self.errorText = nil } else if !quiet { self.errorText = err }
                if ok != 0 {
                    // Saved settings, on the Windows scale. First run: the values used on Windows
                    // (brightness 160, contrast 94 in NTSC-M); without setup the same result needs brightness 142.
                    let d = UserDefaults.standard
                    if d.object(forKey: "picw.brightness") != nil {
                        self.brightness = d.double(forKey: "picw.brightness"); self.contrast = d.double(forKey: "picw.contrast")
                        self.saturation = d.double(forKey: "picw.saturation"); self.hue = d.double(forKey: "picw.hue"); self.sharpness = d.double(forKey: "picw.sharpness")
                    } else {
                        let pedestal = self.standard == Int(VHS_STD_NTSC_M) || self.standard == Int(VHS_STD_PAL_M)
                        self.brightness = pedestal ? 160 : 142; self.contrast = 94; self.saturation = 128; self.hue = 128; self.sharpness = 16
                    }
                    _ = s
                    self.pushAllPicture()
                    self.applyMonitor()
                }
            }
        }
    }

    // Changes the standard. Same line count: applied live; otherwise (525 <-> 625) the device is reopened.
    func applyStandard() {
        guard !isRecording else { return }
        let std = Int32(standard)
        work.async {
            let live = vhs_set_standard(self.engine, std)
            DispatchQueue.main.async {
                Perf.shared.note("standard change: \(standardName(Int(std))) -> \(live != 0 ? "live" : "reconnect")")
                if live == 0 { self.connect() }
            }
        }
    }

    // Decoder auto-detection. NTSC-M and NTSC-J cannot be told apart from the signal (only the black level differs),
    // so if NTSC is detected and one of the two is already selected, the selection is kept.
    func detectStandard() {
        guard isOpen, !isRecording, !detecting else { return }
        detecting = true; infoText = nil
        work.async {
            let r = Int(vhs_detect_standard(self.engine))
            DispatchQueue.main.async {
                self.detecting = false
                if r < 0 { self.errorText = "Could not detect the standard. Is the tape playing?"; return }
                var pick = r
                if r == Int(VHS_STD_NTSC_M) && self.standard == Int(VHS_STD_NTSC_J) { pick = self.standard }
                self.infoText = "Detected: \(standardName(pick))"
                DispatchQueue.main.asyncAfter(deadline: .now() + 4) { if self.infoText?.hasPrefix("Detected") == true { self.infoText = nil } }
                if pick != self.standard { self.standard = pick }
            }
        }
    }

    // Diagnostics every second in _dev/perf.log (only when the app runs from the development folder).
    private var diagTimer: DispatchSourceTimer?
    func startDiagnostics() {
        guard Perf.shared.enabled, diagTimer == nil else { return }
        let t = DispatchSource.makeTimerSource(queue: DispatchQueue(label: "gvcap.diag"))
        t.schedule(deadline: .now() + 1, repeating: 1.0)
        t.setEventHandler { [weak self] in
            guard let self = self else { return }
            var b = [CChar](repeating: 0, count: 600)
            vhs_debug_line(self.engine, &b, Int32(b.count))
            let line = String(cString: b)
            DispatchQueue.main.async { Perf.shared.note(line) }
        }
        t.resume(); diagTimer = t
    }

    /// Resets the capture device over USB (same as unplugging and replugging it) and reopens it.
    func resetDevice() { guard !isRecording, !demo else { return }; connect(usbReset: true) }

    func applyMonitor() {
        let on: Int32 = monitor ? 1 : 0
        let v = Float(volume)
        work.async { vhs_set_monitor(self.engine, on, v) }
    }

    // A slider produces dozens of values per second. Only the latest value of each register is written and
    // writes never pile up: if the chip is still busy, the older value is replaced.
    func setPicture(_ which: Int32, _ value: Double, key: String, persist: Bool = true) {
        if persist { UserDefaults.standard.set(value, forKey: "picw." + key) }
        picLock.lock()
        pendingPicture[which] = EngineModel.toChip(which, value)
        let schedule = !pictureQueued
        pictureQueued = true
        picLock.unlock()
        guard schedule else { return }
        picQueue.async {
            while true {
                self.picLock.lock()
                let batch = self.pendingPicture
                self.pendingPicture.removeAll()
                if batch.isEmpty { self.pictureQueued = false; self.picLock.unlock(); return }
                self.picLock.unlock()
                for (k, v) in batch { vhs_set_picture(self.engine, k, v) }
            }
        }
    }

    /// Saves the current frame as a PNG in the output folder, at its native resolution (720 × 480 or 576),
    /// deinterlaced if the preview is.
    func takeScreenshot() {
        guard isOpen else { return }
        let dir = folderOverride ?? folder
        let h = videoHeight, w = 720, deint: Int32 = deinterlace ? 1 : 0
        let base = cleanFileName.isEmpty ? "VHS" : cleanFileName
        work.async {
            var buf = [UInt8](repeating: 0, count: w * h * 4)
            let s = buf.withUnsafeMutableBufferPointer { vhs_copy_preview(self.engine, $0.baseAddress, Int32($0.count), deint, 0) }
            var msg: String
            if s == 0 { msg = "No frame to save." }
            else {
                let df = DateFormatter(); df.dateFormat = "yyyy-MM-dd_HH-mm-ss"
                let url = URL(fileURLWithPath: dir).appendingPathComponent("\(base)_\(df.string(from: Date())).png")
                try? FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
                let info = CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue)
                if let p = CGDataProvider(data: Data(buf) as CFData),
                   let img = CGImage(width: w, height: h, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: w * 4, space: CGColorSpaceCreateDeviceRGB(),
                                     bitmapInfo: info, provider: p, decode: nil, shouldInterpolate: false, intent: .defaultIntent),
                   let png = NSBitmapImageRep(cgImage: img).representation(using: .png, properties: [:]),
                   (try? png.write(to: url)) != nil {
                    msg = "Frame saved: \(url.lastPathComponent)"
                } else { msg = "Could not save the frame to \(dir)." }
            }
            DispatchQueue.main.async {
                self.infoText = msg
                DispatchQueue.main.asyncAfter(deadline: .now() + 3) { if self.infoText == msg { self.infoText = nil } }
            }
        }
    }

    func pushAllPicture() {
        setPicture(0, brightness, key: "brightness"); setPicture(1, contrast, key: "contrast"); setPicture(2, saturation, key: "saturation")
        setPicture(3, hue, key: "hue"); setPicture(4, sharpness, key: "sharpness")
    }

    /// Reads the analysis of the recording that just ended and, if asked, opens the analysis sheet.
    func loadAnalysis(show: Bool) {
        work.async {
            var a = VhsAnalysis()
            let ok = vhs_get_analysis(self.engine, &a) != 0
            let ca = ok ? CaptureAnalysis(a, engine: self.engine) : nil
            DispatchQueue.main.async { if let ca = ca { self.analysis = ca; if show { self.showAnalysis = true } } }
        }
    }

    /// Applies recommended levels (Windows scale) to the proc amp and saves them.
    var brightnessInt: Int { Int(brightness.rounded()) }
    var contrastInt: Int { Int(contrast.rounded()) }

    func applyLevels(brightness b: Int, contrast c: Int) {
        brightness = Double(b); contrast = Double(c)
        setPicture(0, brightness, key: "brightness"); setPicture(1, contrast, key: "contrast")
    }

    func resetPicture() {
        let d = EngineModel.windowsDefaults
        brightness = d[0]; contrast = d[1]; saturation = d[2]; hue = d[3]; sharpness = d[4]
        pushAllPicture()
    }

    func toggleRecording() {
        guard isOpen, !busy else { return }
        if !isRecording && timerLimitSeconds > 0 && live.freeBytes > 0 {
            // HuffYUV takes about 8 MB/s; 9 is used for some headroom.
            let need = Int64(timerLimitSeconds * 9 * 1_048_576)
            if live.freeBytes < need {
                let a = NSAlert()
                a.messageText = "The disk may run out of space"
                a.informativeText = "\(durationText(timerLimitSeconds)) needs about \(gigabytes(Double(need))) and \(gigabytes(Double(live.freeBytes))) are free. If the disk fills up, the recording stops by itself and everything captured up to that point is saved intact."
                a.addButton(withTitle: "Record Anyway"); a.addButton(withTitle: "Cancel")
                if a.runModal() != .alertFirstButtonReturn { return }
            }
        }
        busy = true
        if isRecording {
            work.async {
                vhs_stop_recording(self.engine)
                let summary = String(cString: vhs_last_summary(self.engine))
                DispatchQueue.main.async {
                    self.busy = false
                    self.lastSummary = summary
                    if let a = self.activity { ProcessInfo.processInfo.endActivity(a); self.activity = nil }
                    self.loadAnalysis(show: true)
                }
            }
        } else {
            let dir = folderOverride ?? folder
            let base = cleanFileName
            work.async {
                let ok = vhs_start_recording(self.engine, dir, base)
                let err = String(cString: vhs_last_error(self.engine))
                let file = String(cString: vhs_last_file(self.engine))
                DispatchQueue.main.async {
                    self.busy = false
                    if ok != 0 {
                        self.lastFile = file; self.lastSummary = ""; self.lastBytes = 0; self.live.mbps = 0; self.lastBytesTime = Date()
                        // keep the Mac awake while recording
                        self.activity = ProcessInfo.processInfo.beginActivity(options: [.idleSystemSleepDisabled, .idleDisplaySleepDisabled, .userInitiated], reason: "Video capture in progress")
                    } else { self.errorText = err }
                }
            }
        }
    }

    func stopAndClose() {                                           // when quitting
        work.sync { vhs_close(self.engine) }
    }

    private var tickCount = 0
    private var diskBusy = false
    private var lossHandling = false
    private var presenceCheck = false
    private var stallHandling = false
    private var stallTimes: [Date] = []

    // No video has arrived for 2 s. If the device is gone (unplugged while no transfer was in flight, so USB
    // never reported it), treat it as a disconnection. Otherwise restart the stream in place; if that keeps
    // failing, reopen the device (only when not recording).
    private func handleStall(recording: Bool) {
        stallHandling = true
        stallTimes = stallTimes.filter { Date().timeIntervalSince($0) < 30 } + [Date()]
        let repeated = stallTimes.count >= 3
        work.async {
            let present = vhs_device_present() != 0
            let ok = present ? vhs_restart_stream(self.engine) != 0 : false
            DispatchQueue.main.async {
                Perf.shared.note("video stream stalled\(recording ? " while recording" : ""): device \(present ? "present" : "gone") -> \(present ? (ok ? "stream restarted" : "restart failed") : "treated as disconnected")")
                self.stallHandling = false
                if !present { self.handleDeviceLoss(wasRecording: recording); return }
                if (!ok || repeated) && !recording {
                    self.stallTimes = []
                    self.work.async { vhs_close(self.engine); DispatchQueue.main.async { self.connect(usbReset: true) } }
                }
            }
        }
    }
    private var lastAutoConnect = Date.distantPast

    // The device was unplugged: stop the recording (the file and its report are finalised), close the device and
    // show the "not connected" state. The app then keeps trying to reopen it every 3 s.
    private func handleDeviceLoss(wasRecording: Bool) {
        lossHandling = true
        Perf.shared.note("device lost (unplugged)\(wasRecording ? " while recording" : "")")
        work.async {
            vhs_close(self.engine)
            let summary = String(cString: vhs_last_summary(self.engine))
            DispatchQueue.main.async {
                self.lossHandling = false
                if wasRecording {
                    self.lastSummary = summary
                    if let a = self.activity { ProcessInfo.processInfo.endActivity(a); self.activity = nil }
                    self.errorText = "The GV-USB2 was disconnected. The recording was stopped and the file was saved."
                    self.loadAnalysis(show: true)
                } else { self.errorText = "The GV-USB2 was disconnected." }
            }
        }
    }
    private func tick() {
        var s = VhsStats()
        vhs_get_stats(engine, &s)
        stats = s
        if s.deviceLost != 0 && !lossHandling { handleDeviceLoss(wasRecording: s.recording != 0) }
        if s.stalled != 0 && s.deviceLost == 0 && !lossHandling && !stallHandling { handleStall(recording: s.recording != 0) }
        // Not connected: every 3 s, check quietly (USB enumeration only, no UI change) whether the device is back,
        // and connect only when it is.
        if s.open == 0 && !demo && !connecting && !lossHandling && !busy && !presenceCheck && tickCount % 30 == 15 {
            presenceCheck = true
            diskQueue.async {
                let here = vhs_device_present() != 0
                DispatchQueue.main.async {
                    self.presenceCheck = false
                    // plugged in but could not be opened (e.g. another app has it): try again only every 15 s
                    if here && !self.isOpen && Date().timeIntervalSince(self.lastAutoConnect) > 15 { self.lastAutoConnect = Date(); self.connect() }
                }
            }
        }
        if isOpen != (s.open != 0) { isOpen = s.open != 0 }                // published only when it changes
        if isRecording != (s.recording != 0) { isRecording = s.recording != 0 }
        if s.height > 0 && videoHeight != Int(s.height) { videoHeight = Int(s.height) }
        let L = live
        L.stats = s
        L.hist.withUnsafeMutableBufferPointer { vhs_get_histogram(engine, $0.baseAddress) }
        // meters: instant attack, smooth release; the peak holds and falls slowly
        L.meterL = max(s.peakL, L.meterL - 2.5); L.meterR = max(s.peakR, L.meterR - 2.5)
        L.holdL = max(s.peakL, L.holdL - 0.4); L.holdR = max(s.peakR, L.holdR - 0.4)
        tickCount += 1
        // timer: checked every tick (10 times per second)
        if s.recording != 0 && !busy && timerLimitSeconds > 0 && s.seconds >= timerLimitSeconds {
            infoText = "Recording stopped by the timer at \(durationText(timerLimitSeconds))."
            toggleRecording()
        }
        if tickCount % 10 == 0 && s.recording != 0 {
            let dt = Date().timeIntervalSince(lastBytesTime)
            if dt > 0.5 && s.fileBytes >= lastBytes {
                let inst = Double(s.fileBytes - lastBytes) / 1_048_576.0 / dt
                L.mbps = L.mbps == 0 ? inst : L.mbps * 0.8 + inst * 0.2
            }
            lastBytes = s.fileBytes; lastBytesTime = Date()
            if s.recFailed != 0 && !busy { errorText = "Recording stopped: disk write error."; toggleRecording() }
            if L.freeBytes >= 0 && L.freeBytes < 500_000_000 && !busy { errorText = "Recording stopped: the disk is almost full."; toggleRecording() }
        }
        // free space: every 5 s, off the main thread (querying the disk can be slow)
        if (tickCount % 50 == 1) && !diskBusy {
            diskBusy = true
            let dir = folderOverride ?? folder
            diskQueue.async {
                var free: Int64 = -1
                for p in [dir, NSHomeDirectory()] {
                    if let v = try? URL(fileURLWithPath: p).resourceValues(forKeys: [.volumeAvailableCapacityKey]), let c = v.volumeAvailableCapacity { free = Int64(c); break }
                }
                DispatchQueue.main.async { self.live.freeBytes = free; self.diskBusy = false }
            }
        }
        L.objectWillChange.send()                                         // a single notification per tick
    }
}

// MARK: - Preview (layer-backed NSView; the engine delivers BGRA)

final class PreviewNSView: NSView {
    // The frame is copied and converted on its own thread; the main thread only receives the finished image,
    // so the preview never stalls when the UI is busy, and the UI never stalls when video arrives.
    private let queue = DispatchQueue(label: "gvcap.preview", qos: .userInteractive)
    private var source: DispatchSourceTimer?
    private let state = NSLock()
    private var _engine: OpaquePointer?
    private var _deinterlace = true
    private var _videoHeight = 480
    var engine: OpaquePointer? { get { state.lock(); defer { state.unlock() }; return _engine } set { state.lock(); _engine = newValue; state.unlock() } }
    var deinterlace: Bool { get { state.lock(); defer { state.unlock() }; return _deinterlace } set { state.lock(); _deinterlace = newValue; state.unlock() } }
    var videoHeight: Int { get { state.lock(); defer { state.unlock() }; return _videoHeight } set { state.lock(); _videoHeight = newValue; state.unlock() } }
    private var buf = [UInt8](repeating: 0, count: 720 * 576 * 4)
    private var serial: UInt64 = 0
    private var hasImage = false
    private let space = CGColorSpaceCreateDeviceRGB()

    override init(frame: NSRect) {
        super.init(frame: frame)
        wantsLayer = true
        layer?.backgroundColor = NSColor.black.cgColor
        layer?.contentsGravity = .resize
        layer?.magnificationFilter = .linear
        layer?.minificationFilter = .linear
        let t = DispatchSource.makeTimerSource(queue: queue)
        t.schedule(deadline: .now(), repeating: .milliseconds(5), leeway: .milliseconds(1))   // picks up a new frame within 5 ms
        t.setEventHandler { [weak self] in self?.poll() }
        t.resume()
        source = t
    }
    required init?(coder: NSCoder) { fatalError() }
    deinit { source?.cancel() }

    private func poll() {
        guard let e = engine else { return }
        let w = 720, h = videoHeight, mode: Int32 = deinterlace ? 1 : 0
        let t0 = CACurrentMediaTime()
        let last = serial
        let s = buf.withUnsafeMutableBufferPointer { vhs_copy_preview(e, $0.baseAddress, Int32($0.count), mode, last) }
        if s == 0 {
            if hasImage { hasImage = false; serial = 0; DispatchQueue.main.async { self.layer?.contents = nil } }
            return
        }
        if s == serial { return }
        serial = s
        let data = Data(bytes: buf, count: w * h * 4)
        guard let provider = CGDataProvider(data: data as CFData) else { return }
        let info = CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue)
        guard let img = CGImage(width: w, height: h, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: w * 4, space: space, bitmapInfo: info,
                                provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent) else { return }
        hasImage = true
        let work = CACurrentMediaTime() - t0
        DispatchQueue.main.async {
            CATransaction.begin(); CATransaction.setDisableActions(true)
            self.layer?.contents = img
            CATransaction.commit()
            Perf.shared.previewFrame(work: work)
        }
    }
}

struct PreviewView: NSViewRepresentable {
    let engine: OpaquePointer?
    var deinterlace: Bool
    var videoHeight: Int
    func makeNSView(context: Context) -> PreviewNSView { let v = PreviewNSView(frame: .zero); v.engine = engine; return v }
    func updateNSView(_ v: PreviewNSView, context: Context) {
        if v.deinterlace != deinterlace { v.deinterlace = deinterlace }
        let h = videoHeight > 0 ? videoHeight : 480
        if v.videoHeight != h { v.videoHeight = h }
    }
}

struct SidebarMaterial: NSViewRepresentable {
    func makeNSView(context: Context) -> NSVisualEffectView { let v = NSVisualEffectView(); v.material = .sidebar; v.blendingMode = .behindWindow; v.state = .followsWindowActiveState; return v }
    func updateNSView(_ v: NSVisualEffectView, context: Context) {}
}

// MARK: - Formatting helpers

func timecode(_ seconds: Double) -> String {
    let t = Int(seconds)
    return String(format: "%02d:%02d:%02d", t / 3600, (t / 60) % 60, t % 60)
}
func standardName(_ s: Int) -> String { String(cString: vhs_standard_name(Int32(s))) }
func durationText(_ seconds: Double) -> String {
    let m = Int(seconds.rounded()) / 60, sec = Int(seconds.rounded()) % 60
    if sec != 0 && m == 0 { return "\(sec) s" }
    return m >= 60 ? (m % 60 == 0 ? "\(m / 60) h" : "\(m / 60) h \(m % 60) min") : "\(m) min"
}
func gigabytes(_ bytes: Double) -> String {
    bytes >= 1_073_741_824 ? String(format: "%.2f GB", bytes / 1_073_741_824) : String(format: "%.0f MB", bytes / 1_048_576)
}

// MARK: - Inspector parts

struct Panel<Content: View>: View {
    let title: String
    let symbol: String
    @ViewBuilder var content: Content
    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            Label(title, systemImage: symbol).font(.caption.weight(.semibold)).foregroundStyle(.secondary).textCase(.uppercase)
            content
        }
        .padding(14)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(RoundedRectangle(cornerRadius: 10, style: .continuous).fill(Color.primary.opacity(0.045)))
    }
}

struct Counter: View {
    let label: String
    let value: UInt64
    var bad: Color = .orange
    var body: some View {
        VStack(alignment: .leading, spacing: 2) {
            Text("\(value)").font(.system(size: 20, weight: .semibold, design: .rounded)).monospacedDigit().foregroundStyle(value == 0 ? Color.green : bad)
            Text(label).font(.caption2).foregroundStyle(.secondary)
        }.frame(maxWidth: .infinity, alignment: .leading)
    }
}

struct Row: View {
    let label: String
    let value: String
    var color: Color = .primary
    var body: some View {
        HStack { Text(label).foregroundStyle(.secondary); Spacer(); Text(value).monospacedDigit().foregroundStyle(color) }.font(.callout)
    }
}

struct HistogramView: View {
    let hist: [UInt32]
    var body: some View {
        Canvas { ctx, size in
            let w = size.width, h = size.height
            // areas outside the nominal range (below 16 and above 235)
            ctx.fill(Path(CGRect(x: 0, y: 0, width: w * 16 / 256, height: h)), with: .color(.red.opacity(0.14)))
            ctx.fill(Path(CGRect(x: w * 236 / 256, y: 0, width: w * 20 / 256, height: h)), with: .color(.red.opacity(0.14)))
            var mx: UInt32 = 1
            for i in 2..<254 where hist[i] > mx { mx = hist[i] }
            let lm = log1p(Double(mx))
            let bw = w / 256
            for i in 0..<256 where hist[i] > 0 {
                let f = min(1.0, log1p(Double(hist[i])) / lm)
                let r = CGRect(x: CGFloat(i) * bw, y: h * (1 - f), width: max(bw, 1), height: h * f)
                ctx.fill(Path(r), with: .color(i < 16 || i > 235 ? .red : .primary.opacity(0.75)))
            }
        }
        .frame(height: 64)
        .background(RoundedRectangle(cornerRadius: 6, style: .continuous).fill(Color.black.opacity(0.25)))
        .clipShape(RoundedRectangle(cornerRadius: 6, style: .continuous))
    }
}

struct LevelLine: View {
    let title: String
    let clipLabel: String
    let clip: Double
    let outLabel: String
    let out: Double
    var body: some View {
        let c: Color = clip > 0.5 ? .red : clip > 0.05 ? .orange : .green
        HStack(spacing: 6) {
            Circle().fill(c).frame(width: 8, height: 8)
            Text(title).foregroundStyle(.secondary)
            Spacer()
            Text("\(clipLabel) \(String(format: "%.2f", clip)) %").monospacedDigit().foregroundStyle(clip > 0.05 ? c : .primary)
            Text("\(outLabel) \(String(format: "%.1f", out)) %").monospacedDigit().foregroundStyle(.secondary)
        }.font(.callout)
    }
}

struct MeterBar: View {
    let label: String
    let db: Double
    let hold: Double
    var body: some View {
        HStack(spacing: 8) {
            Text(label).font(.caption.weight(.semibold)).foregroundStyle(.secondary).frame(width: 10)
            GeometryReader { g in
                let f = CGFloat(max(0, min(1, (db + 60) / 60)))
                let hf = CGFloat(max(0, min(1, (hold + 60) / 60)))
                ZStack(alignment: .leading) {
                    Capsule().fill(Color.black.opacity(0.25))
                    Capsule().fill(LinearGradient(colors: [.green, .green, .yellow, .red], startPoint: .leading, endPoint: .trailing))
                        .mask(alignment: .leading) { Rectangle().frame(width: g.size.width * f) }
                    Rectangle().fill(hold > -1 ? Color.red : Color.primary.opacity(0.8)).frame(width: 2).offset(x: max(0, g.size.width * hf - 2))
                }
            }.frame(height: 8)
            Text(hold <= -95 ? "–" : String(format: "%.0f dB", hold)).font(.caption).monospacedDigit().foregroundStyle(hold > -1 ? Color.red : Color.secondary).frame(width: 48, alignment: .trailing)
        }
    }
}

struct PictureSlider: View {
    let title: String
    @Binding var value: Double
    let range: ClosedRange<Double>
    var standard: Double? = nil                    // Windows default: double-click the number to restore it
    let onChange: (Double) -> Void
    var body: some View {
        VStack(spacing: 2) {
            HStack {
                Text(title); Spacer()
                Text("\(Int(value.rounded()))").monospacedDigit().foregroundStyle(.secondary)
                    .help(standard.map { "Windows default: \(Int($0)). Double-click to restore it." } ?? "")
                    .onTapGesture(count: 2) { if let d = standard { value = d; onChange(d) } }
            }.font(.callout)
            Slider(value: Binding(get: { value }, set: { value = $0.rounded(); onChange(value) }), in: range).controlSize(.small)
        }
    }
}

// MARK: - Views that show live data

struct SignalBadge: View {
    @ObservedObject var live: LiveStats
    let connecting: Bool
    let detecting: Bool
    var recording = false
    var inUse = false
    var onReset: () -> Void = {}
    var body: some View {
        let s = live.stats
        let selected = Int(s.standard)
        let wants625 = vhs_standard_lines(Int32(selected)) == 625
        let ok = s.open != 0 && s.demo == 0 && s.signalKnown != 0 && s.signalPresent != 0
        // The decoder reports whether the incoming signal is 50 or 60 Hz and whether it carries color; that is used
        // to warn when the selected standard does not match the tape.
        let wrongRate = ok && (s.is50Hz != 0) != wants625
        let noColor = ok && !wrongRate && s.noColor != 0
        // The device sometimes gets stuck sending the same field ID for every field even though the decoder sees
        // interlaced video (seen after some standard changes). Video keeps flowing because fields are inferred, but at
        // 625 lines the field order may end up swapped. A non-interlaced source (the VCR's blue screen) also gives a
        // constant ID; the decoder's own FIELD bit tells the two apart, and that case is not flagged.
        let stuck = ok && !wrongRate && s.parityStuck != 0 && s.fieldToggles == 1   // the decoder sees interlaced fields but the ID is stuck
        let text: String = {
            if connecting { return "Connecting…" }
            if detecting { return "Detecting standard…" }
            if s.open == 0 { return inUse ? "GV-USB2 in use" : "GV-USB2 not connected" }
            if s.demo != 0 { return "Demo mode · \(standardName(selected))" }
            let dev = "GV-USB2 · "
            if s.signalKnown == 0 { return dev + "reading signal…" }
            if s.signalPresent == 0 { return dev + "no video signal" }
            if wrongRate { return dev + "signal is \(s.is50Hz != 0 ? "625 lines (50 Hz)" : "525 lines (60 Hz)")" }
            if noColor { return dev + "\(standardName(selected)) · no color" }
            if stuck { return dev + "\(standardName(selected)) · no field ID" }
            return dev + ((s.hLock != 0 && s.vLock != 0) ? "\(standardName(selected)) · locked" : "\(standardName(selected)) · not locked")
        }()
        let color: Color = {
            if s.open == 0 || connecting || detecting { return .secondary }
            if s.demo != 0 { return .blue }
            if s.signalKnown == 0 { return .secondary }
            if wrongRate || noColor || stuck { return .orange }
            return (s.signalPresent != 0 && s.hLock != 0 && s.vLock != 0) ? .green : .orange
        }()
        HStack(spacing: 6) {
            Circle().fill(color).frame(width: 8, height: 8)
            Text(text).font(.callout).foregroundStyle(.secondary).fixedSize()
            if stuck && !recording && !connecting {
                Button("Reset GV-USB2", action: onReset).controlSize(.small)
                    .help("Resets the GV-USB2 over USB, the same as unplugging and replugging it.")
            }
        }
        .padding(.horizontal, 10)
        .help(wrongRate ? "The tape is not \(standardName(selected)). Choose a \(s.is50Hz != 0 ? "625" : "525")-line standard, or use Auto-Detect in the standard menu."
              : stuck ? "The device is not flagging which field is which. Frames are still assembled, but on 625-line tapes the field order may be swapped. Reset the device; if that does not help, unplug it and plug it back in."
              : noColor ? "The decoder finds no color burst. If the tape is in color, the selected color system is probably wrong: use Auto-Detect." : "")
    }
}

struct StandardMenu: View {
    @EnvironmentObject var m: EngineModel
    var body: some View {
        Menu {
            Section("525 lines · 29.97 fps") {
                ForEach([VHS_STD_NTSC_M, VHS_STD_NTSC_J, VHS_STD_NTSC_443, VHS_STD_PAL_M, VHS_STD_PAL_60].map { Int($0) }, id: \.self) { item($0) }
            }
            Section("625 lines · 25 fps") {
                ForEach([VHS_STD_PAL_BDGHI, VHS_STD_PAL_N, VHS_STD_SECAM].map { Int($0) }, id: \.self) { item($0) }
            }
            Divider()
            Button("Auto-Detect") { m.detectStandard() }.disabled(!m.isOpen || m.detecting)
        } label: {
            Text(standardName(m.standard))
        }
        .fixedSize()
        .disabled(m.isRecording || m.connecting)
        .help("Video standard of the tape")
    }
    func item(_ v: Int) -> some View {
        Button { m.standard = v } label: {
            if v == m.standard { Label(standardName(v), systemImage: "checkmark") } else { Text(standardName(v)) }
        }
    }
}

struct RecordingBadge: View {
    @ObservedObject var live: LiveStats
    let limit: Double                     // seconds; 0 = no timer
    var body: some View {
        HStack(spacing: 7) {
            Circle().fill(Color.red).frame(width: 9, height: 9)
            Text(timecode(live.stats.seconds)).font(.system(size: 15, weight: .semibold, design: .rounded)).monospacedDigit().foregroundStyle(.white)
            if limit > 0 {
                Text("/ \(timecode(limit))").font(.system(size: 15, weight: .medium, design: .rounded)).monospacedDigit().foregroundStyle(.white.opacity(0.6))
            }
        }
        .padding(.horizontal, 12).padding(.vertical, 7)
        .background(Capsule().fill(Color.black.opacity(0.6)))
    }
}

struct TimerPanel: View {
    @EnvironmentObject var m: EngineModel
    @ObservedObject var live: LiveStats
    var body: some View {
        Panel(title: "Timer", symbol: "timer") {
            Toggle("Stop automatically", isOn: $m.timerOn).toggleStyle(.switch).controlSize(.small).font(.callout)
            if m.timerOn {
                HStack(spacing: 6) {
                    Text("Duration").foregroundStyle(.secondary)
                    Spacer()
                    TextField("h", value: Binding(get: { m.timerMinutes / 60 }, set: { m.timerMinutes = max(0, $0) * 60 + m.timerMinutes % 60 }), format: .number)
                        .frame(width: 34).multilineTextAlignment(.trailing).textFieldStyle(.roundedBorder)
                    Text("h").foregroundStyle(.secondary)
                    TextField("min", value: Binding(get: { m.timerMinutes % 60 }, set: { m.timerMinutes = (m.timerMinutes / 60) * 60 + min(max(0, $0), 59) }), format: .number)
                        .frame(width: 34).multilineTextAlignment(.trailing).textFieldStyle(.roundedBorder)
                    Text("min").foregroundStyle(.secondary)
                    Stepper("", value: $m.timerMinutes, in: 1...(24 * 60), step: 5).labelsHidden()
                }.font(.callout)
                if m.isRecording {
                    HStack {
                        Spacer()
                        let left = max(0, Double(m.timerMinutes) * 60 - live.stats.seconds)
                        Text("\(timecode(left)) remaining").font(.callout).monospacedDigit().foregroundStyle(.secondary)
                    }
                }
            }
        }
    }
}

struct CapturePanel: View {
    @ObservedObject var live: LiveStats
    let recording: Bool
    var body: some View {
        let s = live.stats
        let show = recording || s.frames > 0
        Panel(title: "Capture", symbol: "record.circle") {
            Text(recording ? timecode(s.seconds) : "00:00:00")
                .font(.system(size: 34, weight: .medium, design: .rounded)).monospacedDigit()
                .foregroundStyle(recording ? Color.primary : Color.secondary)
            HStack(spacing: 4) {
                Counter(label: "Inserted", value: show ? s.inserted : 0)
                Counter(label: "Dropped", value: show ? s.dropped : 0, bad: .red)
                Counter(label: "Damaged", value: show ? s.damaged : 0, bad: .red)
                Counter(label: "Duplicated", value: show ? s.repeated : 0)
            }
            Divider()
            Row(label: "File", value: recording ? "\(gigabytes(Double(s.fileBytes))) · \(String(format: "%.1f", live.mbps)) MB/s" : "—")
            Row(label: "A/V sync", value: recording ? String(format: "%+.1f ppm · %+.1f ms", s.syncPpm, s.syncErrMs) : "—", color: abs(s.syncErrMs) > 40 && recording ? .orange : .primary)
            Row(label: "Codec", value: recording ? String(format: "HuffYUV · %.1f ms · %.0f %%", s.encMs, s.compression) : "HuffYUV 4:2:2")
            Row(label: "Free space", value: live.freeBytes < 0 ? "—" : (recording && live.mbps > 0.5 ? "\(gigabytes(Double(live.freeBytes))) · \(timecode(Double(live.freeBytes) / (live.mbps * 1_048_576)))" : gigabytes(Double(live.freeBytes))),
                color: live.freeBytes >= 0 && live.freeBytes < 5_000_000_000 ? .red : .primary)
        }
    }
}

struct LevelsPanel: View {
    @ObservedObject var live: LiveStats
    var body: some View {
        let s = live.stats
        Panel(title: "Levels", symbol: "chart.bar.fill") {
            HistogramView(hist: live.hist)
            LevelLine(title: "Blacks", clipLabel: "clipped", clip: s.lvFloor, outLabel: "<16", out: s.lvLow)
            LevelLine(title: "Whites", clipLabel: "clipped", clip: s.lvCeil, outLabel: ">235", out: s.lvHigh)
        }
    }
}

struct MetersView: View {
    @ObservedObject var live: LiveStats
    var body: some View {
        VStack(spacing: 10) {
            MeterBar(label: "L", db: live.meterL, hold: live.holdL)
            MeterBar(label: "R", db: live.meterR, hold: live.holdR)
            if live.stats.audioClip > 0 { Row(label: "Clipped samples", value: "\(live.stats.audioClip)", color: .red) }
        }
    }
}

struct USBPanel: View {
    @ObservedObject var live: LiveStats
    var body: some View {
        let s = live.stats
        if s.usbErrors > 0 || s.seqGaps > 0 {
            Panel(title: "USB", symbol: "exclamationmark.triangle") {
                Row(label: "Packet errors", value: "\(s.usbErrors)", color: .orange)
                Row(label: "Sequence gaps", value: "\(s.seqGaps)", color: .orange)
            }
        }
    }
}

// MARK: - Main window

struct ContentView: View {
    @EnvironmentObject var m: EngineModel

    var body: some View {
        HStack(spacing: 0) {
            preview
            Divider()
            inspector.frame(width: 312)
        }
        .frame(minWidth: 1040, minHeight: 640)
        .sheet(isPresented: $m.showAnalysis) { if let a = m.analysis { AnalysisView(a: a).environmentObject(m) } }
        .toolbar {
            ToolbarItem(placement: .navigation) { SignalBadge(live: m.live, connecting: m.connecting, detecting: m.detecting, recording: m.isRecording, inUse: m.deviceInUse, onReset: { m.resetDevice() }) }
            ToolbarItem(placement: .principal) {
                HStack(spacing: 10) {
                StandardMenu()
                Picker("Input", selection: $m.input) { Text("S-Video").tag(0); Text("Composite").tag(1) }
                    .pickerStyle(.segmented).frame(width: 190).disabled(m.isRecording || m.connecting)
                    .help("Video input of the GV-USB2")
                }
            }
            ToolbarItem(placement: .primaryAction) {
                Button(action: { m.takeScreenshot() }) { Label("Snapshot", systemImage: "camera") }
                    .disabled(!m.isOpen)
                    .help("Save the current frame as a PNG in the output folder (⇧⌘S)")
            }
            ToolbarItem(placement: .primaryAction) {
                Button(action: { m.toggleRecording() }) {
                    Label(m.isRecording ? "Stop" : "Record", systemImage: m.isRecording ? "stop.fill" : "record.circle")
                        .labelStyle(.titleAndIcon).frame(minWidth: 84)
                }
                .buttonStyle(.borderedProminent).tint(m.isRecording ? Color.gray : Color.red)
                .disabled(!m.isOpen || m.busy)
                .help(m.isRecording ? "Stop recording (⌘R)" : "Start recording (⌘R)")
            }
        }
        .navigationTitle("GVCap")
    }

    // --- preview ---
    var preview: some View {
        ZStack {
            Color.black
            PreviewView(engine: m.engine, deinterlace: m.deinterlace, videoHeight: m.videoHeight)
                .aspectRatio(4.0 / 3.0, contentMode: .fit)
                .clipShape(RoundedRectangle(cornerRadius: 6, style: .continuous))
                .padding(18)
                .opacity(m.isOpen ? 1 : 0)
            if !m.isOpen {
                VStack(spacing: 12) {
                    Image(systemName: m.connecting ? "cable.connector" : "cable.connector.slash").font(.system(size: 44, weight: .light)).foregroundStyle(.secondary)
                    Text(m.connecting ? "Connecting to the GV-USB2…" : (m.deviceInUse ? "GV-USB2 in use" : "GV-USB2 not connected")).font(.title3.weight(.medium)).foregroundStyle(.white)
                    if let e = m.errorText, !m.connecting, !e.contains("not found") { Text(e).font(.callout).foregroundStyle(.secondary).multilineTextAlignment(.center).frame(maxWidth: 420) }
                    if !m.connecting {
                        if m.errorText == nil || m.errorText?.contains("not found") == true {
                            Text("Plug the I-O DATA GV-USB2 into a USB port. GVCap connects to it automatically.").font(.callout).foregroundStyle(.secondary).multilineTextAlignment(.center).frame(maxWidth: 420)
                        }
                        Button("Retry") { m.connect() }.controlSize(.large)
                    }
                }.padding(40)
            }
            if m.isRecording {
                VStack { HStack { RecordingBadge(live: m.live, limit: m.timerLimitSeconds); Spacer() }; Spacer() }.padding(30)
            }
            if m.isOpen, m.errorText == nil, let t = m.infoText {
                VStack { Spacer(); Text(t).font(.callout).padding(.horizontal, 14).padding(.vertical, 8).background(Capsule().fill(Color.black.opacity(0.7))).foregroundStyle(.white).onTapGesture { m.infoText = nil } }.padding(28)
            }
            if m.isOpen, let e = m.errorText {
                VStack { Spacer(); Text(e).font(.callout).padding(.horizontal, 14).padding(.vertical, 8).background(Capsule().fill(Color.red.opacity(0.85))).foregroundStyle(.white).onTapGesture { m.errorText = nil } }.padding(28)
            }
        }
    }

    // --- inspector ---
    var inspector: some View {
        ScrollView {
            VStack(spacing: 10) {
                CapturePanel(live: m.live, recording: m.isRecording)
                TimerPanel(live: m.live)
                LevelsPanel(live: m.live)
                Panel(title: "Proc Amp", symbol: "slider.horizontal.3") {
                    PictureSlider(title: "Brightness", value: $m.brightness, range: 0...255, standard: 128) { m.setPicture(0, $0, key: "brightness") }
                    PictureSlider(title: "Contrast", value: $m.contrast, range: 0...255, standard: 105) { m.setPicture(1, $0, key: "contrast") }
                    PictureSlider(title: "Saturation", value: $m.saturation, range: 0...255, standard: 128) { m.setPicture(2, $0, key: "saturation") }
                    PictureSlider(title: "Hue", value: $m.hue, range: 0...255, standard: 128) { m.setPicture(3, $0, key: "hue") }
                    PictureSlider(title: "Sharpness", value: $m.sharpness, range: 0...255, standard: 16) { m.setPicture(4, $0, key: "sharpness") }
                    HStack {
                        Toggle("Deinterlace preview", isOn: $m.deinterlace).toggleStyle(.checkbox).font(.callout)
                        Spacer()
                        Button("Reset") { m.resetPicture() }.controlSize(.small)
                    }
                }
                Panel(title: "Audio", symbol: "waveform") {
                    MetersView(live: m.live)
                    HStack(spacing: 8) {
                        Toggle("Monitor", isOn: $m.monitor).toggleStyle(.switch).controlSize(.small).font(.callout)
                        Image(systemName: "speaker.fill").font(.caption).foregroundStyle(.secondary)
                        Slider(value: $m.volume, in: 0...1).controlSize(.small).disabled(!m.monitor)
                    }
                }
                Panel(title: "Output", symbol: "folder") {
                    Text(m.folder.replacingOccurrences(of: NSHomeDirectory(), with: "~")).font(.callout).lineLimit(2).truncationMode(.middle).textSelection(.enabled)
                    HStack(spacing: 4) {
                        TextField("VHS_date_time_raw", text: $m.fileName).textFieldStyle(.roundedBorder).disabled(m.isRecording)
                            .help("Name of the next file. Empty: VHS_date_time_raw.avi. If it already exists, (2), (3)… is appended.")
                        Text(".avi").foregroundStyle(.secondary)
                    }.font(.callout)
                    HStack {
                        Button("Change…") { chooseFolder() }.disabled(m.isRecording)
                        Button("Show in Finder") { revealFolder() }
                    }.controlSize(.small)
                    if !m.lastSummary.isEmpty {
                        Divider()
                        Text("Last capture").font(.caption.weight(.semibold)).foregroundStyle(.secondary)
                        Text(m.lastSummary).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true).textSelection(.enabled)
                        if m.analysis != nil { Button("Show Analysis…") { m.showAnalysis = true }.controlSize(.small) }
                    }
                }
                USBPanel(live: m.live)
            }.padding(12)
        }
        .background(SidebarMaterial())
    }

    func chooseFolder() {
        let p = NSOpenPanel()
        p.canChooseDirectories = true; p.canChooseFiles = false; p.canCreateDirectories = true; p.allowsMultipleSelection = false
        p.prompt = "Choose"; p.message = "Folder for captures"
        p.directoryURL = URL(fileURLWithPath: m.folder)
        if p.runModal() == .OK, let u = p.url { m.folder = u.path }
    }
    func revealFolder() {
        try? FileManager.default.createDirectory(atPath: m.folder, withIntermediateDirectories: true)
        if !m.lastFile.isEmpty && FileManager.default.fileExists(atPath: m.lastFile) { NSWorkspace.shared.activateFileViewerSelecting([URL(fileURLWithPath: m.lastFile)]) }
        else { NSWorkspace.shared.open(URL(fileURLWithPath: m.folder)) }
    }
}

// MARK: - Application

final class AppDelegate: NSObject, NSApplicationDelegate {
    func applicationDidFinishLaunching(_ n: Notification) {
        let args = CommandLine.arguments
        let model = EngineModel.shared
        // Automated tests with the real device: if _dev/use-device exists, --demo is ignored.
        let useDevice = FileManager.default.fileExists(atPath: Bundle.main.bundleURL.deletingLastPathComponent().appendingPathComponent("_dev/use-device").path)
        model.demo = args.contains("--demo") && !useDevice
        let devDir = Bundle.main.bundleURL.deletingLastPathComponent().appendingPathComponent("_dev")
        let hook = { (name: String) in FileManager.default.fileExists(atPath: devDir.appendingPathComponent(name).path) }
        NSApp.setActivationPolicy(.regular)
        NSApp.activate(ignoringOtherApps: true)
        // Development use: demo mode plays _dev/demo.uyvy (+ demo.pcm) instead of the test pattern.
        if model.demo && hook("demo.uyvy") {
            setenv("GVCAP_DEMO_FRAMES", devDir.appendingPathComponent("demo.uyvy").path, 1)
            if hook("demo.pcm") { setenv("GVCAP_DEMO_AUDIO", devDir.appendingPathComponent("demo.pcm").path, 1) }
        }
        model.start()
        // Development use: --snapshot FILE.png [--record] saves an image of the window and quits.
        if let i = args.firstIndex(of: "--snapshot"), i + 1 < args.count {
            let path = args[i + 1]
            model.folderOverride = NSTemporaryDirectory() + "gvcap-demo"
            if hook("rec-here") { model.folderOverride = devDir.appendingPathComponent("rec").path }   // the test leaves its recording in _dev/rec
            if hook("timer-test") { model.timerTestSeconds = 5 }
            if hook("clear-name") { model.fileName = "" }
            if args.contains("--record") { DispatchQueue.main.asyncAfter(deadline: .now() + 2.5) { model.toggleRecording() } }
            let anaTest = hook("analysis-test")                          // stop at 10 s (or the seconds in the file): the analysis sheet opens
            let anaStop = anaTest ? (Double((try? String(contentsOf: devDir.appendingPathComponent("analysis-test"), encoding: .utf8))?
                .trimmingCharacters(in: .whitespacesAndNewlines) ?? "") ?? 10) : 10
            if anaTest { DispatchQueue.main.asyncAfter(deadline: .now() + anaStop) { if model.isRecording { model.toggleRecording() } } }
            // From 6 to 9 s brightness moves as if someone dragged the slider (nothing saved), then returns.
            if !anaTest { DispatchQueue.main.asyncAfter(deadline: .now() + 6.0) {
                let original = model.brightness
                var k = 0
                Timer.scheduledTimer(withTimeInterval: 1.0 / 30.0, repeats: true) { t in
                    k += 1
                    if k > 90 { t.invalidate(); model.setPicture(0, original, key: "brightness", persist: false); return }
                    model.setPicture(0, original + 20 * sin(Double(k) / 8), key: "brightness", persist: false)
                }
            } }
            DispatchQueue.main.asyncAfter(deadline: .now() + max(14.0, anaStop + 4)) {
                func log(_ t: String) { FileHandle.standardError.write((t + "\n").data(using: .utf8)!) }
                log("windows: \(NSApp.windows.count) visible: \(NSApp.windows.filter { $0.isVisible }.count)")
                log("timerOn=\(model.timerOn) minutes=\(model.timerMinutes) limit=\(model.timerLimitSeconds)")
                log("recording: \(model.isRecording) · last summary: \(model.lastSummary) · notice: \(model.infoText ?? "-")")
                func savePNG(_ cg: CGImage, _ p: String) {
                    let rep = NSBitmapImageRep(cgImage: cg)
                    if let png = rep.representation(using: .png, properties: [:]) {
                        do { try png.write(to: URL(fileURLWithPath: p)); log("png \(cg.width)x\(cg.height) at \(p)") } catch { log("write error: \(error)") }
                    }
                }
                // The window itself, as shown on screen. CGWindowListCreateImage is gone from the new SDK but still
                // exists in the system, so it is looked up at run time. An app may capture its own windows.
                typealias CaptureFn = @convention(c) (CGRect, UInt32, UInt32, UInt32) -> Unmanaged<CGImage>?
                if let w = NSApp.windows.first(where: { $0.isVisible && $0.contentView != nil }),
                   let sym = dlsym(UnsafeMutableRawPointer(bitPattern: -2), "CGWindowListCreateImage") {
                    let fn = unsafeBitCast(sym, to: CaptureFn.self)
                    let target = w.attachedSheet ?? w
                    if let img = fn(CGRect.null, 8, UInt32(target.windowNumber), 9)?.takeRetainedValue() { savePNG(img, path) }
                    else { log("CGWindowListCreateImage returned nil") }
                } else { log("no window or no CGWindowListCreateImage") }
                model.stopAndClose()
                exit(0)
            }
        }
    }
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        let m = EngineModel.shared
        if m.isRecording {
            let a = NSAlert()
            a.messageText = "A recording is in progress"
            a.informativeText = "If you quit now, the recording stops and the file is closed properly."
            a.addButton(withTitle: "Stop and Quit"); a.addButton(withTitle: "Keep Recording")
            if a.runModal() != .alertFirstButtonReturn { return .terminateCancel }
        }
        m.stopAndClose()
        return .terminateNow
    }
}

@main
struct GVCapApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) var delegate
    @StateObject private var model = EngineModel.shared
    init() {
        // Command-line arguments are not documents to open (if they were, SwiftUI would not create the window).
        UserDefaults.standard.set("NO", forKey: "NSTreatUnknownArgumentsAsOpen")
    }
    var body: some Scene {
        WindowGroup {
            ContentView().environmentObject(model)
        }
        .windowToolbarStyle(.unified)
        .defaultSize(width: 1200, height: 740)
        .commands {
            CommandGroup(replacing: .newItem) {}
            CommandGroup(replacing: .appInfo) {
                Button("About GVCap") {
                    let credits = NSMutableAttributedString(string: "Lossless VHS capture for the I-O DATA GV-USB2 on macOS.\n\n",
                                                            attributes: [.font: NSFont.systemFont(ofSize: 11), .foregroundColor: NSColor.labelColor])
                    credits.append(NSAttributedString(string: "Not affiliated with I-O DATA. GV-USB2 is a trademark of I-O DATA DEVICE, INC.",
                                                      attributes: [.font: NSFont.systemFont(ofSize: 10), .foregroundColor: NSColor.secondaryLabelColor]))
                    let p = NSMutableParagraphStyle(); p.alignment = .center
                    credits.addAttribute(.paragraphStyle, value: p, range: NSRange(location: 0, length: credits.length))
                    NSApp.orderFrontStandardAboutPanel(options: [.applicationName: "GVCap", .credits: credits])
                }
            }
            CommandMenu("Capture") {
                Button(model.isRecording ? "Stop Recording" : "Record") { model.toggleRecording() }.keyboardShortcut("r", modifiers: .command)
                Button("Save Frame Snapshot") { model.takeScreenshot() }.keyboardShortcut("s", modifiers: [.command, .shift])
                Button("Reset GV-USB2") { model.resetDevice() }.disabled(model.isRecording)
                Button("Reconnect GV-USB2") { model.connect() }.disabled(model.isRecording)
                Divider()
                Button("Show Captures in Finder") { NSWorkspace.shared.open(URL(fileURLWithPath: model.folder)) }
                Button("Last Capture Analysis…") { model.showAnalysis = true }.keyboardShortcut("i", modifiers: .command).disabled(model.analysis == nil)
            }
        }
    }
}


// MARK: - Capture analysis

struct CropInfo: Equatable {
    let l, r, t, b: Int
    var none: Bool { l == 0 && r == 0 && t == 0 && b == 0 }
    func differs(_ o: CropInfo) -> Bool { max(abs(l - o.l), abs(r - o.r), abs(t - o.t), abs(b - o.b)) >= 4 }
}
struct AnaPartInfo: Identifiable {
    let id: Int; let t0, t1: Double; let black, white, blackClip, whiteClip, recB, recC, altB, altC: Int; let change: Bool
    let thumb: CGImage?; let crop: CropInfo?
}
struct AnaStretchInfo: Identifiable {
    let id: Int; let t0, t1: Double; let kind, damaged, inserted, realigns: Int; let thumb: CGImage?
}

struct CaptureAnalysis {
    let file: String; let duration: Double; let standard: Int
    let frames, inserted, dropped, damaged, duplicated: Int; let realigns, restarts: Int; let failed: Bool
    let resampled: Bool; let syncPpm, syncResidualMs, peakDb: Double; let clippedSamples: Int; let mono, bw: Bool
    let curB, curC: Int
    let width, height: Int; let crop: CropInfo?; let cropFromScreen: Bool; let still: CGImage?
    let parts: [AnaPartInfo]; let stretches: [AnaStretchInfo]; let moreStretches: Int
    let edgeBlank: Bool; let pictureStart, pictureEnd: Double

    init(_ a0: VhsAnalysis, engine: OpaquePointer?) {
        var a = a0
        file = withUnsafeBytes(of: &a.file) { String(cString: $0.bindMemory(to: CChar.self).baseAddress!) }
        duration = a.duration; standard = Int(a.standard)
        frames = Int(a.frames); inserted = Int(a.inserted); dropped = Int(a.dropped); damaged = Int(a.damaged); duplicated = Int(a.duplicated)
        realigns = Int(a.realigns); restarts = Int(a.restarts); failed = a.failed != 0
        resampled = a.resampled != 0; syncPpm = a.syncPpm; syncResidualMs = a.syncResidualMs; peakDb = a.peakDb
        clippedSamples = Int(a.clippedSamples); mono = a.mono != 0; bw = a.bw != 0
        curB = Int(a.curBrightness); curC = Int(a.curContrast)
        width = Int(a.width); height = Int(a.height); cropFromScreen = a.cropFromScreen != 0
        crop = a.cropValid != 0 ? CropInfo(l: Int(a.cropL), r: Int(a.cropR), t: Int(a.cropT), b: Int(a.cropB)) : nil
        func image(_ w: Int, _ h: Int, _ fill: (UnsafeMutablePointer<UInt8>?, Int32) -> Int32) -> CGImage? {
            var buf = [UInt8](repeating: 0, count: w * h * 4)
            let n = buf.withUnsafeMutableBufferPointer { fill($0.baseAddress, Int32($0.count)) }
            guard n > 0, let p = CGDataProvider(data: Data(buf) as CFData) else { return nil }
            let info = CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue)
            return CGImage(width: w, height: h, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: w * 4, space: CGColorSpaceCreateDeviceRGB(),
                           bitmapInfo: info, provider: p, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
        }
        func thumb(_ t: Double) -> CGImage? { image(120, 90) { vhs_analysis_thumbnail(engine, t, $0, $1) } }
        still = image(360, 270) { vhs_analysis_still(engine, $0, $1) }
        let np = Int(a.nParts), ns = Int(a.nStretches)
        let ps: [VhsAnaPart] = withUnsafeBytes(of: &a.parts) { Array($0.bindMemory(to: VhsAnaPart.self).prefix(np)) }
        let ss: [VhsAnaStretch] = withUnsafeBytes(of: &a.stretches) { Array($0.bindMemory(to: VhsAnaStretch.self).prefix(ns)) }
        parts = ps.enumerated().map { i, p in
            AnaPartInfo(id: i, t0: p.t0, t1: p.t1, black: Int(p.blackOut), white: Int(p.whiteOut), blackClip: Int(p.blackClip), whiteClip: Int(p.whiteClip),
                        recB: Int(p.recBrightness), recC: Int(p.recContrast), altB: Int(p.altBrightness), altC: Int(p.altContrast), change: p.change != 0,
                        thumb: thumb(p.t0 + min(120, (p.t1 - p.t0) / 2)),
                        crop: p.cropValid != 0 ? CropInfo(l: Int(p.cropL), r: Int(p.cropR), t: Int(p.cropT), b: Int(p.cropB)) : nil)
        }
        stretches = ss.enumerated().map { i, x in
            AnaStretchInfo(id: i, t0: x.t0, t1: x.t1, kind: Int(x.kind), damaged: Int(x.damaged), inserted: Int(x.inserted), realigns: Int(x.realigns),
                           thumb: thumb((x.t0 + x.t1) / 2))
        }
        moreStretches = Int(a.moreStretches)
        edgeBlank = a.edgeBlank != 0; pictureStart = a.pictureStart; pictureEnd = a.pictureEnd
    }
}

private func hms(_ s: Double) -> String {
    let t = Int(s.rounded()); return t >= 3600 ? String(format: "%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60) : String(format: "%d:%02d", t / 60, t % 60)
}

struct AnalysisView: View {
    let a: CaptureAnalysis
    @EnvironmentObject var m: EngineModel
    @Environment(\.dismiss) private var dismiss
    @State private var applied: String?

    var clean: Bool { a.inserted == 0 && a.dropped == 0 && a.damaged == 0 && a.realigns == 0 && a.restarts == 0 && !a.failed }

    var body: some View {
        VStack(spacing: 0) {
            header.padding(20)
            Divider()
            ScrollView {
                VStack(alignment: .leading, spacing: 22) {
                    framesSection
                    audioSection
                    levelsSection
                    bordersSection
                }.padding(20)
            }
            Divider()
            HStack {
                Button { playVideo() } label: { Label("Play Video", systemImage: "play.fill") }
                Button("Show Report") { NSWorkspace.shared.open(URL(fileURLWithPath: String(a.file.dropLast(4)) + ".txt")) }
                Button("Show in Finder") { NSWorkspace.shared.activateFileViewerSelecting([URL(fileURLWithPath: a.file)]) }
                Spacer()
                if let t = applied { Text(t).font(.callout).foregroundStyle(.secondary) }
                Button("Done") { dismiss() }.keyboardShortcut(.defaultAction)
            }.padding(16)
        }
        .frame(width: 700, height: 820)
    }

    /// Opens the capture in a player that decodes HuffYUV (QuickTime cannot): IINA, VLC or mpv, else the default app.
    func playVideo() {
        let url = URL(fileURLWithPath: a.file), ws = NSWorkspace.shared
        for id in ["com.colliderli.iina", "org.videolan.vlc", "io.mpv"] {
            if let app = ws.urlForApplication(withBundleIdentifier: id) {
                ws.open([url], withApplicationAt: app, configuration: NSWorkspace.OpenConfiguration()); return
            }
        }
        if let app = ws.urlForApplication(toOpen: url), !app.lastPathComponent.hasPrefix("QuickTime") {
            ws.open(url); return
        }
        let alert = NSAlert()
        alert.messageText = "No player for this video"
        alert.informativeText = "QuickTime Player cannot play HuffYUV AVI files. Install IINA (iina.io) or VLC (videolan.org) and try again."
        alert.runModal()
    }

    var header: some View {
        HStack(alignment: .top, spacing: 14) {
            Image(systemName: clean ? "checkmark.seal.fill" : "exclamationmark.triangle.fill")
                .font(.system(size: 30)).foregroundStyle(clean ? .green : .orange)
            VStack(alignment: .leading, spacing: 4) {
                Text("Capture Analysis").font(.title2.weight(.semibold))
                Text("\((a.file as NSString).lastPathComponent) · \(hms(a.duration)) · \(standardName(a.standard))")
                    .font(.callout).foregroundStyle(.secondary).lineLimit(1).truncationMode(.middle)
                Text(verdict).font(.callout)
            }
            Spacer()
        }
    }

    var verdict: String {
        if a.failed { return "The recording stopped because of an error; everything up to that point is saved." }
        if clean { return "Clean capture: every frame was recorded and the audio stayed in sync." }
        let n = a.stretches.filter { $0.kind <= 1 }.count
        return n > 0 ? "The tape lost sync in \(n) place\(n == 1 ? "" : "s"); the timeline and audio were kept intact." : "Minor issues; see below."
    }

    // ---- frames ----
    var framesSection: some View {
        VStack(alignment: .leading, spacing: 10) {
            sectionTitle("Frames", "film")
            HStack(spacing: 0) {
                stat("Inserted", a.inserted, "null frames that fill gaps in the signal")
                stat("Dropped", a.dropped, "frames the Mac could not keep")
                stat("Damaged", a.damaged, "frames built from an incomplete signal")
                stat("Duplicated", a.duplicated, "identical to the previous frame")
            }
            if a.edgeBlank {
                note("film", .secondary, "Tape picture from \(hms(a.pictureStart)) to \(hms(a.pictureEnd)). Before and after, no picture from the tape (the VCR's screen): trim it when editing.")
            }
            if a.stretches.isEmpty {
                note("checkmark.circle", .green, "No stretches without picture or with signal problems.")
            } else {
                ForEach(a.stretches) { s in
                    HStack(spacing: 12) {
                        thumbView(s.thumb).frame(width: 80, height: 60)
                        VStack(alignment: .leading, spacing: 2) {
                            Text("\(hms(s.t0)) – \(hms(s.t1))").font(.callout.monospacedDigit().weight(.medium))
                            Text(stretchKind(s.kind)).font(.callout)
                            let d = [s.inserted > 0 ? "\(s.inserted) inserted" : nil, s.damaged > 0 ? "\(s.damaged) damaged" : nil,
                                     s.realigns > 0 ? "audio re-aligned \(s.realigns)×" : nil].compactMap { $0 }
                            if !d.isEmpty { Text(d.joined(separator: " · ")).font(.caption).foregroundStyle(.secondary) }
                        }
                        Spacer()
                    }
                }
                if a.moreStretches > 0 { Text("\(a.moreStretches) more in the report.").font(.caption).foregroundStyle(.secondary) }
                if a.stretches.contains(where: { $0.kind == 0 }) {
                    Text("Inserted and damaged frames in these stretches come from the tape itself (lost or unstable sync); a VCR with a line TBC can reduce them.")
                        .font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
                } else {
                    Text("Stretches of the recording without picture from the tape, for example the start or end of the recordings on it. Useful to know where to cut.")
                        .font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
                }
            }
            if a.restarts > 0 { note("arrow.clockwise", .orange, "The USB video stream stopped and was restarted \(a.restarts)×; the gap was filled to keep the timeline.") }
        }
    }

    func stretchKind(_ k: Int) -> String {
        switch k {
        case 1: return "No picture: snow or no signal (blank tape)"
        case 2: return "VCR screen: no picture from the tape here (blue or grey screen)"
        case 3: return "Black screen"
        default: return "Unstable signal"
        }
    }

    // ---- audio ----
    var audioSection: some View {
        VStack(alignment: .leading, spacing: 8) {
            sectionTitle("Audio", "waveform")
            if a.resampled {
                if abs(a.syncResidualMs) < 40 && a.realigns == 0 {
                    let ppm = Int((-a.syncPpm).rounded())
                    note("checkmark.circle", .green, String(format: "In sync to %.0f ms at the end. ", abs(a.syncResidualMs)) +
                         (ppm == 0 ? "The VCR runs at the nominal speed." : "The VCR runs \(ppm > 0 ? "+" : "")\(ppm) ppm off the nominal speed; the audio followed it."))
                } else if a.realigns > 0 {
                    note("exclamationmark.circle", .orange, "Re-aligned to the video \(a.realigns)× where the tape lost sync; \(String(format: "%.0f", abs(a.syncResidualMs))) ms apart at the end.")
                } else {
                    note("exclamationmark.circle", .orange, String(format: "%.0f ms apart at the end.", abs(a.syncResidualMs)))
                }
            } else {
                note("info.circle", .secondary, String(format: "Not resampled; drift at the end %+.0f ms.", a.syncResidualMs))
            }
            if a.clippedSamples > 0 {
                note("exclamationmark.circle", .orange, "Clipped: \(a.clippedSamples) samples hit full scale. The GV-USB2 has no input gain; lower the VCR's audio output if it has one.")
            } else if a.peakDb < -30 {
                note("info.circle", .secondary, String(format: "Very quiet (peak %.1f dBFS). Nothing is lost; raise the level when editing.", a.peakDb))
            } else {
                note("checkmark.circle", .green, String(format: "Level: peak %.1f dBFS, no clipping.", a.peakDb))
            }
            if a.mono { note("info.circle", .secondary, "Both channels are identical (mono recording, typical of VHS linear audio).") }
        }
    }

    // ---- levels ----
    var levelsSection: some View {
        VStack(alignment: .leading, spacing: 10) {
            sectionTitle("Levels", "chart.bar.fill")
            if a.parts.isEmpty {
                note("info.circle", .secondary, "Not enough picture to measure levels.")
            } else {
                if a.parts.count > 1 {
                    Text("This tape has \(a.parts.count) parts with clearly different levels. For the best result, capture each part with its own settings.")
                        .font(.callout).fixedSize(horizontal: false, vertical: true)
                }
                ForEach(a.parts) { p in partCard(p) }
                Text("Settings are on the Windows driver's scale, for \(standardName(a.standard)). Captured with brightness \(a.curB), contrast \(a.curC).")
                    .font(.caption).foregroundStyle(.secondary)
            }
            if a.bw { note("info.circle", .secondary, "No colour anywhere on the tape (black and white recording).") }
        }
    }

    func partCard(_ p: AnaPartInfo) -> some View {
        HStack(alignment: .top, spacing: 12) {
            thumbView(p.thumb).frame(width: 120, height: 90)
            VStack(alignment: .leading, spacing: 6) {
                Text(a.parts.count > 1 ? "Part \(p.id + 1) · \(hms(p.t0)) – \(hms(p.t1))" : "Whole tape").font(.callout.weight(.medium))
                LevelRange(black: p.black, white: p.white).frame(height: 14)
                Text(levelNotes(p)).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
                if p.change {
                    HStack {
                        Text("Brightness \(p.recB)\(p.recB != a.curB ? " (\(signed(p.recB - a.curB)))" : "") · Contrast \(p.recC)\(p.recC != a.curC ? " (\(signed(p.recC - a.curC)))" : "")")
                            .font(.callout.weight(.semibold))
                        Spacer()
                        applyButton(p.recB, p.recC)
                    }
                } else {
                    HStack {
                        Label("Settings are right", systemImage: "checkmark.circle.fill").foregroundStyle(.green).font(.callout)
                        Spacer()
                        if a.parts.count > 1 && (p.recB != m.brightnessInt || p.recC != m.contrastInt) { applyButton(p.recB, p.recC) }
                    }
                }
                if p.altB >= 0 {
                    HStack {
                        Text("To keep small highlights too: brightness \(p.altB), contrast \(p.altC)").font(.caption)
                        Spacer()
                        applyButton(p.altB, p.altC).controlSize(.small)
                    }
                }
            }
        }
        .padding(12)
        .background(RoundedRectangle(cornerRadius: 10).fill(Color(nsColor: .controlBackgroundColor)))
        .overlay(RoundedRectangle(cornerRadius: 10).strokeBorder(Color.primary.opacity(0.08)))
    }

    func levelNotes(_ p: AnaPartInfo) -> String {
        var t: [String] = []
        t.append("Darkest scenes at \(p.black), brightest at \(p.white) (nominal 16–235).")
        if p.blackClip == 2 { t.append("Shadows are crushed in dark scenes.") }
        else if p.black > 34 { t.append("Blacks sit high (greyish).") }
        if p.whiteClip == 2 { t.append("Highlights are clipped in large areas.") }
        else if p.whiteClip == 1 { t.append("Only small highlights (lights, reflections) clip.") }
        return t.joined(separator: " ")
    }

    func applyButton(_ b: Int, _ c: Int) -> some View {
        let same = m.brightnessInt == b && m.contrastInt == c
        return Button(same ? "Applied" : "Apply") {
            m.applyLevels(brightness: b, contrast: c); applied = "Applied: brightness \(b), contrast \(c)"
        }.disabled(same || m.isRecording)
    }

    func signed(_ v: Int) -> String { v > 0 ? "+\(v)" : "\(v)" }

    // ---- borders ----
    func cropText(_ k: CropInfo) -> String { "Left \(k.l) · Right \(k.r) · Top \(k.t) · Bottom \(k.b)" }

    var bordersSection: some View {
        VStack(alignment: .leading, spacing: 10) {
            sectionTitle("Borders", "crop")
            if let k = a.crop {
                HStack(alignment: .top, spacing: 16) {
                    CropPreview(image: a.still, crop: k, width: a.width, height: a.height).frame(width: 240, height: 180)
                    VStack(alignment: .leading, spacing: 6) {
                        if k.none {
                            note("checkmark.circle", .green, "No black borders or noise lines at the edges; nothing to crop.")
                        } else {
                            Text("Pixels to crop").font(.caption).foregroundStyle(.secondary)
                            Grid(alignment: .leading, horizontalSpacing: 14, verticalSpacing: 4) {
                                GridRow { Text("Left"); Text("\(k.l)").monospacedDigit().fontWeight(.semibold) }
                                GridRow { Text("Right"); Text("\(k.r)").monospacedDigit().fontWeight(.semibold) }
                                GridRow { Text("Top"); Text("\(k.t)").monospacedDigit().fontWeight(.semibold) }
                                GridRow { Text("Bottom"); Text("\(k.b)").monospacedDigit().fontWeight(.semibold) }
                            }.font(.callout)
                        }
                        if a.cropFromScreen {
                            Text("Measured on the VCR's own screen (no tape picture in this recording). Head-switching noise at the bottom only appears when a tape plays, so a few more bottom lines may need cropping.")
                                .font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
                        }
                    }
                }
                let partCrops = a.parts.compactMap { p in p.crop.map { (p, $0) } }
                if a.parts.count > 1 && partCrops.contains(where: { $0.1.differs(k) }) {
                    Text("The borders change between parts; the values above cover the whole tape. Per part:").font(.caption).foregroundStyle(.secondary)
                    ForEach(partCrops, id: \.0.id) { p, c in
                        Text("Part \(p.id + 1) · \(hms(p.t0)) – \(hms(p.t1)): \(cropText(c))").font(.caption.monospacedDigit())
                    }
                }
            } else {
                note("info.circle", .secondary, "Not enough moving picture to detect the borders (a still image or test pattern cannot show them).")
            }
        }
    }

    // ---- helpers ----
    func sectionTitle(_ t: String, _ sym: String) -> some View {
        Label(t, systemImage: sym).font(.headline)
    }
    func stat(_ label: String, _ v: Int, _ help: String) -> some View {
        VStack(spacing: 2) {
            Text("\(v)").font(.title2.monospacedDigit().weight(.semibold)).foregroundStyle(v == 0 ? Color.primary : (label == "Dropped" ? .red : .orange))
            Text(label).font(.caption).foregroundStyle(.secondary)
        }.frame(maxWidth: .infinity).help(help)
    }
    func note(_ sym: String, _ color: Color, _ text: String) -> some View {
        HStack(alignment: .firstTextBaseline, spacing: 8) {
            Image(systemName: sym).foregroundStyle(color)
            Text(text).font(.callout).fixedSize(horizontal: false, vertical: true)
        }
    }
    func thumbView(_ img: CGImage?) -> some View {
        Group {
            if let img = img { Image(decorative: img, scale: 1).resizable().aspectRatio(4.0 / 3.0, contentMode: .fit) }
            else { Rectangle().fill(Color.black.opacity(0.6)) }
        }.clipShape(RoundedRectangle(cornerRadius: 4))
    }
}

/// A 0–255 bar with the nominal 16–235 range and the measured black and white marked.
struct LevelRange: View {
    let black: Int, white: Int
    var body: some View {
        GeometryReader { g in
            let x = { (v: Int) -> CGFloat in g.size.width * CGFloat(v) / 255 }
            ZStack(alignment: .leading) {
                RoundedRectangle(cornerRadius: 3).fill(Color.secondary.opacity(0.15))
                Rectangle().fill(Color.green.opacity(0.18)).frame(width: x(235) - x(16)).offset(x: x(16))
                Rectangle().fill(LinearGradient(colors: [Color(white: 0.15), Color(white: 0.9)], startPoint: .leading, endPoint: .trailing))
                    .frame(width: max(2, x(white) - x(black)), height: 6).offset(x: x(black))
                Rectangle().fill(black <= 2 ? Color.orange : Color.primary.opacity(0.7)).frame(width: 2).offset(x: x(black))
                Rectangle().fill(white >= 250 ? Color.orange : Color.primary.opacity(0.7)).frame(width: 2).offset(x: x(white) - 2)
            }
        }
    }
}

/// The picture with the area to crop shaded and the kept area outlined.
struct CropPreview: View {
    let image: CGImage?; let crop: CropInfo; let width: Int; let height: Int
    var body: some View {
        GeometryReader { g in
            let sx = g.size.width / CGFloat(width), sy = g.size.height / CGFloat(height)
            let keep = CGRect(x: CGFloat(crop.l) * sx, y: CGFloat(crop.t) * sy,
                              width: CGFloat(width - crop.l - crop.r) * sx, height: CGFloat(height - crop.t - crop.b) * sy)
            ZStack(alignment: .topLeading) {
                if let img = image { Image(decorative: img, scale: 1).resizable() } else { Rectangle().fill(Color.black.opacity(0.6)) }
                Path { p in p.addRect(CGRect(origin: .zero, size: g.size)); p.addRect(keep) }
                    .fill(Color.black.opacity(0.55), style: FillStyle(eoFill: true))
                Path { p in p.addRect(keep) }.stroke(Color.yellow, style: StrokeStyle(lineWidth: 1.5, dash: [5, 3]))
            }
        }.clipShape(RoundedRectangle(cornerRadius: 4))
    }
}
