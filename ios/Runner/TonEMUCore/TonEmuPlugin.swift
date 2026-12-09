//
//  TonEmuPlugin.swift
//  Runner
//
//  Created by Kyle on 12/2/26.
//


import Flutter
import UIKit
import GameController
import AVFoundation

/// The iOS side of channel "com.jedplatforms.jedEmu/core". It answers the same calls the Windows
/// host does (startGame returns a texture id), so the Dart game screen's desktop path just works.
final class TonEmuPlugin: NSObject, FlutterPlugin {
    static func register(with registrar: FlutterPluginRegistrar) {
        CoreOptionsIOS.installJitCache()
        let channel = FlutterMethodChannel(name: "com.jedplatforms.jedEmu/core",
                                           binaryMessenger: registrar.messenger())
        let instance = TonEmuPlugin(channel: channel, textures: registrar.textures())
        registrar.addMethodCallDelegate(instance, channel: channel)
    }

    private struct StartError: Error { let message: String }

    private let channel: FlutterMethodChannel
    private let textures: FlutterTextureRegistry
    private let work = DispatchQueue(label: "tonemu.work")     // slow things: start, stop, states
    private var host: OpaquePointer?
    /// Dart only sees the host once startGame has answered, and stops seeing it the moment stopGame
    /// arrives. Otherwise the previous game's core still looks "ready" while the next one is loading,
    /// and its options get saved under the wrong system.
    private var hostVisible = false
    private var liveHost: OpaquePointer? { hostVisible ? host : nil }
    private var texture: FrameTexture?
    private var audio: AudioOut?
    private var gl: GLBridge?
    private var userPaused = false
    private var gate = false
    private var touchDown = false
    private var savers: [PhotoSaver] = []
    private var observers: [NSObjectProtocol] = []
    private var activity: NSObjectProtocol?

    // Android key codes (what the Dart side sends) -> RETRO_DEVICE_ID_JOYPAD_*
    private static let keyMap: [Int: Int] = [
        19: 4, 20: 5, 21: 6, 22: 7,        // dpad up/down/left/right
        96: 8, 97: 0, 99: 9, 100: 1,       // A, B, X, Y   (swap 96/97 here if A and B feel reversed)
        102: 10, 103: 11, 104: 12, 105: 13, // L1 R1 L2 R2
        106: 14, 107: 15,                   // L3 R3
        108: 3, 109: 2,                     // start, select
    ]

    init(channel: FlutterMethodChannel, textures: FlutterTextureRegistry) {
        self.channel = channel
        self.textures = textures
        super.init()
        setupLifecycle()
        setupGamepads()
        setTimeZone()
    }

    // MARK: - channel

    func handle(_ call: FlutterMethodCall, result: @escaping FlutterResult) {
        let a = call.arguments as? [String: Any] ?? [:]
        func int(_ k: String) -> Int { (a[k] as? NSNumber)?.intValue ?? 0 }
        func dbl(_ k: String) -> Double { (a[k] as? NSNumber)?.doubleValue ?? 0 }
        func bool(_ k: String) -> Bool { (a[k] as? NSNumber)?.boolValue ?? false }

        switch call.method {
        case "resolveCore":
            result(findCore(a["core"] as? String ?? "")?.display)

        case "startGame":
            hostVisible = false
            uiCaptured = false; gate = false            // a menu of the previous game must not block this one's pad
            selectHeld = false; comboUsed = false; preHeld = 0
            work.async {
                do {
                    let id = try self.start(a)
                    DispatchQueue.main.async { self.hostVisible = true; result(id) }
                } catch let e as StartError {
                    DispatchQueue.main.async { result(FlutterError(code: "start", message: e.message, details: nil)) }
                } catch {
                    DispatchQueue.main.async { result(FlutterError(code: "start", message: "\(error)", details: nil)) }
                }
            }

        case "stopGame":
            hostVisible = false
            work.async { self.stop(); DispatchQueue.main.async { result(true) } }

        case "isReady": result(liveHost != nil && lh_ready(liveHost) != 0)
        case "getFrameAspect", "getVideoAspect":
            let r = liveHost != nil ? lh_aspect(liveHost) : 0
            result(r > 0 ? r : nil)

        case "setPaused":
            userPaused = bool("paused")
            applyPause()
            result(nil)
        case "setPauseGate":
            let on = bool("on")
            if on && !gate { releaseAllInput() }          // nothing may stay held while auto-paused
            gate = on
            result(nil)
        case "setUiCaptured":                              // a Flutter menu / dialog is open: the pad drives the UI
            let cap = bool("captured")
            if cap && !uiCaptured { releaseAllInput() }   // its key-ups will not reach the game
            uiCaptured = cap
            result(nil)
        case "setInputConfig":
            swapAB = bool("swapAB"); swapXY = bool("swapXY"); comboHotkeys = bool("comboHotkeys")
            if a["deadzone"] != nil { deadzone = Float(max(0.0, min(0.5, dbl("deadzone")))) }
            result(nil)
        case "setMuted": if let h = host { lh_set_muted(h, bool("muted") ? 1 : 0) }; result(nil)
        case "setFastForward": if let h = host { lh_set_speed(h, Int32(max(1, int("speed")))) }; result(nil)
        case "resetGame": result(host != nil && lh_reset(host) != 0)

        case "saveState", "loadState":
            guard let h = host, let path = a["path"] as? String else { result(false); return }
            let saving = call.method == "saveState"
            // iOS terminates an app that submits OpenGL / Metal work from the background. A GPU core's
            // serialize may touch the GPU, so in the background such a state is refused (Dart saves on
            // `inactive`, while the app is still allowed to use the GPU).
            if saving && UIApplication.shared.applicationState == .background && lh_uses_gpu(h) != 0 {
                fputs("[tonEMU] state not written: GPU core in the background\n", stderr)
                result(false)
                return
            }
            // A save that starts while the app is leaving the screen must be allowed to finish: without a
            // background task iOS may suspend the process halfway through the write.
            var bg = UIBackgroundTaskIdentifier.invalid
            if saving {
                bg = UIApplication.shared.beginBackgroundTask(withName: "tonemu.savestate") {
                    UIApplication.shared.endBackgroundTask(bg)
                    bg = .invalid
                }
            }
            func finish(_ ok: Bool) {
                DispatchQueue.main.async {
                    result(ok)
                    if bg != .invalid { UIApplication.shared.endBackgroundTask(bg); bg = .invalid }
                }
            }
            // `h` was live when the call arrived; if stopGame got to the work queue first it is freed (or a
            // different game's host), so the block only runs when it is still the live one.
            withHostOnWork(h, { live in
                finish(path.withCString { saving ? lh_save_state(live, $0) : lh_load_state(live, $0) } != 0)
            }, gone: { finish(false) })

        case "stateSize":                                   // bytes the core needs for one state, 0 = unknown
            guard let h = liveHost else { result(0); return }
            withHostOnWork(h, { live in
                let n = Int(truncatingIfNeeded: lh_state_size(live))
                DispatchQueue.main.async { result(n) }
            }, gone: { DispatchQueue.main.async { result(0) } })

        case "excludeFromBackup":                           // keeps temporary session files out of iCloud / device backups
            guard let path = a["path"] as? String else { result(false); return }
            var url = URL(fileURLWithPath: path)
            var values = URLResourceValues()
            values.isExcludedFromBackup = true
            result((try? url.setResourceValues(values)) != nil)

        case "takeScreenshot":
            guard let path = a["path"] as? String else { result(false); return }
            let maxW = int("maxWidth")
            work.async {
                let ok = self.screenshot(to: path, maxWidth: maxW)
                DispatchQueue.main.async { result(ok) }
            }
        case "exportToGallery":
            // iOS has no "Pictures/tonEMU" folder with add-only access: the album name is ignored.
            guard let path = a["path"] as? String, let img = UIImage(contentsOfFile: path) else { result(false); return }
            let saver = PhotoSaver()
            savers.append(saver)
            saver.done = { [weak self, weak saver] ok in
                self?.savers.removeAll { $0 === saver }
                result(ok)                                   // the real outcome (Photos permission denied = false)
            }
            UIImageWriteToSavedPhotosAlbum(img, saver, #selector(PhotoSaver.image(_:didFinishSavingWithError:contextInfo:)), nil)

        case "setCheats":
            guard let h = host, let list = a["cheats"] as? [[String: Any]] else { result(false); return }
            withHostOnWork(h, { live in
                lh_cheat_reset(live)
                for c in list {
                    let idx = (c["index"] as? NSNumber)?.uint32Value ?? 0
                    let en = (c["enabled"] as? NSNumber)?.boolValue ?? false
                    if let code = c["code"] as? String { code.withCString { lh_cheat_set(live, idx, en ? 1 : 0, $0) } }
                }
                DispatchQueue.main.async { result(true) }
            }, gone: { DispatchQueue.main.async { result(false) } })
        case "applyCheat":
            if let h = host, let code = a["code"] as? String {
                code.withCString { lh_cheat_set(h, UInt32(int("index")), bool("enabled") ? 1 : 0, $0) }
                result(true)
            } else { result(false) }

        case "setScreenLayout":
            if let h = host {
                for (k, v) in CoreOptionsIOS.screenLayout(core: currentCore, layout: a["layout"] as? String) {
                    lh_set_option(h, k, v)
                }
            }
            result(nil)
        case "getCoreOptions":
            guard let h = liveHost else { result([]); return }
            var out: [[String: String]] = []
            for i in 0..<lh_option_count(h) {
                var k: UnsafePointer<CChar>?, d: UnsafePointer<CChar>?, v: UnsafePointer<CChar>?
                if lh_option_info(h, i, &k, &d, &v) != 0, let k = k, let d = d, let v = v {
                    out.append(["key": String(cString: k), "description": String(cString: d), "value": String(cString: v)])
                }
            }
            result(out)
        case "setCoreOption":
            if let h = host, let k = a["key"] as? String, let v = a["value"] as? String,
               let safe = CoreOptionsIOS.sanitize(k, v) { lh_set_option(h, k, safe) }
            result(nil)
        case "setCoreOptions":
            guard let h = liveHost, lh_ready(h) != 0, let o = a["options"] as? [String: String] else { result(false); return }
            for (k, v) in o { if let safe = CoreOptionsIOS.sanitize(k, v) { lh_set_option(h, k, safe) } }
            result(true)

        // input
        case "sendVirtualInput":
            if let h = host, let id = TonEmuPlugin.keyMap[int("keyCode")] {
                lh_pad_set(h, 0, Int32(int("port")), Int32(id), bool("isDown") ? 1 : 0)
            }
            result(nil)
        case "sendVirtualAnalog":
            if let h = host { lh_axis_set(h, 0, Int32(int("port")), Int32(int("source")), Float(dbl("x")), Float(dbl("y"))) }
            result(nil)
        case "sendTouch":
            if let h = host {
                let action = int("action")
                if action == 0 { touchDown = true }
                if touchDown {
                    lh_pointer(h, action == 2 ? 0 : 1, Float(dbl("x")), Float(dbl("y")))
                    if action == 2 { touchDown = false }
                }
            }
            result(nil)
        case "hasGamepad": result(!GCController.controllers().isEmpty)

        case "openUrl":
            if let s = a["url"] as? String, let u = URL(string: s) {
                DispatchQueue.main.async { UIApplication.shared.open(u, options: [:]) { result($0) } }
            } else { result(false) }
        case "getDeviceInfo": result(deviceInfo())
        case "getPerf":      // runMs = time inside retro_run per frame, fps = frames the core really delivers
            var ms = 0.0, fps = 0.0
            if let h = liveHost { lh_perf(h, &ms, &fps) }
            result(["runMs": ms, "fps": fps])
        case "toggleFullscreen": result(false)

        // things the iOS build does not need or does not do yet: answer quietly
        case "setShader", "refreshVideo": result(nil)
        // Free-form screens: the one texture already holds the whole picture and Dart shows it twice,
        // cropped (same answer as the Windows host). Answering nil here made free-form screens fail.
        case "startMirror":
            if let t = texture, liveHost != nil { result(["id": NSNumber(value: t.textureId)]) } else { result(nil) }
        case "stopMirror": result(true)
        default: result(FlutterMethodNotImplemented)
        }
    }

    // MARK: - game start / stop

    private var currentCore = ""

    private func findCore(_ name: String) -> (display: String, path: String)? {
        guard let dir = Bundle.main.privateFrameworksPath else { return nil }
        var key = name.hasPrefix("lib") ? String(name.dropFirst(3)) : name
        if let r = key.range(of: "_libretro") { key = String(key[..<r.lowerBound]) }
        let cands: [String]
        switch key {
        case "azahar": cands = ["azahar", "citra"]
        case "swanstation": cands = ["swanstation", "duckstation"]
        case "mupen64plus_next_gles3": cands = ["mupen64plus_next_gles3", "mupen64plus_next_gles2", "mupen64plus_next"]
        default: cands = [key]
        }
        let files = (try? FileManager.default.contentsOfDirectory(atPath: dir)) ?? []
        for c in cands {
            for f in files where f.contains("\(c)_libretro") {
                if f.hasSuffix(".framework") {
                    let base = String(f.dropLast(".framework".count))
                    return (f, "\(dir)/\(f)/\(base)")
                }
                if f.hasSuffix(".dylib") { return (f, "\(dir)/\(f)") }
            }
        }
        return nil
    }

    /// "libmgba_libretro_android.so" -> "mgba" (same rule as StatePaths.coreKey / sramFileFor).
    private func coreKey(_ file: String) -> String {
        var s = file
        if s.lowercased().hasPrefix("lib") { s = String(s.dropFirst(3)) }
        if let r = s.range(of: "_libretro", options: .caseInsensitive) { s = String(s[..<r.lowerBound]) }
        return String(s.unicodeScalars.filter {
            ($0.value >= 48 && $0.value <= 57) || ($0.value >= 65 && $0.value <= 90) ||
            ($0.value >= 97 && $0.value <= 122) || $0 == "_" || $0 == "-"
        })
    }

    /// `vulkanAllowed` is false only on the automatic second attempt after a Vulkan start failed.
    private func start(_ a: [String: Any], vulkanAllowed: Bool = true) throws -> Int64 {
        stop()
        guard let coreName = a["core"] as? String, let core = findCore(coreName) else {
            throw StartError(message: "This core is not available on this device.\n(\(a["core"] as? String ?? "?"))")
        }
        let fm = FileManager.default
        let bootBios = (a["bootBios"] as? Bool) ?? false
        let romPath = a["romPath"] as? String
        let root = (a["root"] as? String) ?? NSSearchPathForDirectoriesInDomains(.documentDirectory, .userDomainMask, true)[0] + "/tonEMU"
        let sys = root + "/system", saves = root + "/saves"
        try? fm.createDirectory(atPath: sys, withIntermediateDirectories: true)
        try? fm.createDirectory(atPath: saves, withIntermediateDirectories: true)

        if !bootBios, romPath == nil || !fm.fileExists(atPath: romPath!) {
            throw StartError(message: "Game file not found:\n\(romPath ?? "")")
        }

        var game = romPath
        if bootBios && CoreOptionsIOS.isMelonDs(core.display) {
            for req in ["bios7.bin", "bios9.bin", "firmware.bin"] where !fm.fileExists(atPath: "\(sys)/\(req)") {
                throw StartError(message: "Missing DS BIOS file:\n\(req)\n\nImport bios7.bin, bios9.bin, and firmware.bin in Settings.")
            }
            let dummy = sys + "/boot_bios.nds"
            if (try? fm.attributesOfItem(atPath: dummy)[.size] as? Int) != 512 {
                fm.createFile(atPath: dummy, contents: Data(count: 512))
            }
            game = dummy
        } else if bootBios && CoreOptionsIOS.isPs1(core.display) {
            let names = ["scph5501.bin", "scph1001.bin", "scph7001.bin", "scph7003.bin",
                         "scph5500.bin", "scph5502.bin", "ps-22a.bin", "ps-20a.bin"]
            guard names.contains(where: { fm.fileExists(atPath: "\(sys)/\($0)") }) else {
                throw StartError(message: "Missing PlayStation BIOS.\n\nImport a PS1 BIOS (e.g. scph5501.bin) in Settings.")
            }
            // A silent audio CD makes the BIOS open its own shell, like a real console.
            let bin = sys + "/boot_bios.bin", cue = sys + "/boot_bios.cue"
            fm.createFile(atPath: bin, contents: Data(count: 2352 * 750))
            let cueText = "FILE \"boot_bios.bin\" BINARY\n  TRACK 01 AUDIO\n    INDEX 01 00:00:00\n"
            fm.createFile(atPath: cue, contents: cueText.data(using: .utf8))
            game = cue
        }

        // Nickname + birthday go into the NDS / 3DS system files before the core reads them (same as Android).
        SystemProfileWriter.apply(core: core.display, systemDir: sys, savesDir: saves,
                                  nickname: (a["nickname"] as? String) ?? "tonEMU",
                                  month: (a["birthMonth"] as? NSNumber)?.intValue ?? 1,
                                  day: (a["birthDay"] as? NSNumber)?.intValue ?? 1)

        guard let h = lh_create() else { throw StartError(message: "Out of memory.") }
        var err = [CChar](repeating: 0, count: 256)

        // The picture comes first: GPU cores ask for an OpenGL ES context while the game is loading.
        let tex = FrameTexture()
        tex.registry = textures
        DispatchQueue.main.sync { tex.textureId = textures.register(tex) }
        let bridge = GLBridge(texture: tex)
        func fail(_ m: String) -> StartError {
            JitGuard.confirm(coreKey: CoreOptionsIOS.guardKey(core.display))   // a reported failure is not a crash
            lh_destroy(h)
            DispatchQueue.main.sync { textures.unregisterTexture(tex.textureId) }
            return StartError(message: m)
        }
        var hooks = bridge.hooks()
        lh_set_gl_hooks(h, &hooks)

        // What this phone can do right now (JIT only exists while a debugger is attached). Needed before the
        // Vulkan decision below, because the option set depends on it.
        let user = (a["options"] as? [String: String]) ?? [:]
        CoreOptionsIOS.tier = tierName()
        // Only run the start-up JIT test (a deliberate fault that lldb stops on) when this core's settings want JIT.
        CoreOptionsIOS.jitProcess = CoreOptionsIOS.userWantsJit(core: core.display, user: user) && lh_jit_available() != 0
        // The core asks "can I JIT?" while it loads, so the answer has to be set before lh_load_core.
        let guardKey = CoreOptionsIOS.guardKey(core.display)
        JitGuard.resolve(coreKey: guardKey)
        let jitForCore = CoreOptionsIOS.jitAllowed(core: core.display, user: user)
        CoreOptionsIOS.jit = jitForCore                      // every option rule below follows this launch's answer
        lh_set_jit_allowed(h, jitForCore ? 1 : 0)
        #if DEBUG
        let build = "debug"
        #else
        let build = "release"
        #endif
        fputs("[tonEMU] build=\(build) tier=\(CoreOptionsIOS.tier) jitStatus=\(lh_jit_peek()) jitProcess=\(CoreOptionsIOS.jitProcess) jitForCore=\(jitForCore)\n", stderr)
        if jitForCore { JitGuard.arm(coreKey: guardKey) }     // removed again once the game ran 20 s or was closed

        // Vulkan (MoltenVK). 3DS (Azahar) uses it whenever the phone can make a device; PS1 (SwanStation) and
        // PSP (PPSSPP) only when the user picked it under Settings > Renderer. The hooks must be in place before
        // the game loads, because the core asks for its renderer while loading. A core that gets no hooks is
        // told "Vulkan not supported" and uses its other renderer.
        let is3ds = CoreOptionsIOS.is3ds(core.display)
        let isGpuCore = CoreOptionsIOS.isPs1(core.display) || CoreOptionsIOS.isPsp(core.display)
        CoreOptionsIOS.vulkanOK = vulkanAllowed && (is3ds || isGpuCore) && lhvk_probe() != 0
        CoreOptionsIOS.gpuVulkan = isGpuCore && CoreOptionsIOS.vulkanOK && CoreOptionsIOS.userPicksVulkan(user)
        let usesVulkan = CoreOptionsIOS.vulkanOK && (is3ds || CoreOptionsIOS.gpuVulkan)
        if usesVulkan {
            var vk = lhvk_hooks()
            lh_set_vk_hooks(h, &vk)
        }
        fputs("[tonEMU] vulkan=\(CoreOptionsIOS.vulkanOK) gpuVulkan=\(CoreOptionsIOS.gpuVulkan)\n", stderr)

        /// A failed start with Vulkan in play: clean up and try once more without it (3DS: Software renderer,
        /// PS1: Software, PSP: OpenGL ES), so a phone or core that cannot do Vulkan still runs the game.
        func retryWithoutVulkan(_ message: String) throws -> Int64 {
            let e = fail(message)
            guard usesVulkan && vulkanAllowed else { throw e }
            fputs("[tonEMU] start with Vulkan failed (\(message)); retrying without it\n", stderr)
            return try start(a, vulkanAllowed: false)
        }
        lh_set_frame_cb(h, { ctx, pixels, w, hgt in
            guard let ctx = ctx, let pixels = pixels else { return }
            Unmanaged<FrameTexture>.fromOpaque(ctx).takeUnretainedValue().push(pixels, width: Int(w), height: Int(hgt))
        }, Unmanaged.passUnretained(tex).toOpaque())
        var sink = tex.makeSink()                       // Vulkan frames go straight into the pixel buffer
        lh_set_frame_sink(h, &sink)

        if lh_load_core(h, core.path, &err, 256) == 0 { throw fail("Could not load the core.\n" + String(cString: err)) }
        lh_set_dirs(h, sys, saves)
        lh_set_username(h, (a["nickname"] as? String) ?? "tonEMU")

        let key = coreKey(core.display)
        if !bootBios, let rom = romPath {
            lh_set_sram_path(h, "\(saves)/\((rom as NSString).lastPathComponent).\(key).srm")
        }
        if CoreOptionsIOS.isPs1(core.display) {                                                            // DualShock (SwanStation)
            for p in 0..<2 { lh_set_controller(h, Int32(p), 261) }
        }
        if CoreOptionsIOS.isSaturn(core.display) { for p in 0..<2 { lh_set_controller(h, Int32(p), 1) } } // Saturn pad

        for (k, v) in CoreOptionsIOS.initial(core: core.display, layout: a["layout"] as? String,
                                             user: user, bootBios: bootBios) { lh_set_option(h, k, v) }

        if let region = a["regionOptions"] as? [String: String] {
            for (k, v) in region { if let safe = CoreOptionsIOS.sanitize(k, v) { lh_set_option(h, k, safe) } }
        }

        let ok = (game ?? "").withCString { lh_load_game(h, game == nil ? nil : $0, &err, 256) }
        if ok == 0 { return try retryWithoutVulkan(String(cString: err)) }

        // starts the emulation thread (for GPU cores it first creates the OpenGL ES context or the Vulkan device)
        if lh_start(h, &err, 256) == 0 { return try retryWithoutVulkan(String(cString: err)) }

        // sound
        let out = AudioOut()
        out.start(host: h, mode: AudioOut.SessionMode(name: a["audioSession"] as? String))   // Dart: "playback" (default) | "mix" | "ambient"

        // Published on the main thread only. Every main-thread handler (input, mute, pause, gamepad, lifecycle)
        // reads these there, so none of them can ever see a half-updated or freed host. See stop().
        onMainSync {
            self.userPaused = false; self.touchDown = false
            self.host = h; self.texture = tex; self.audio = out; self.gl = bridge; self.currentCore = core.display
        }
        if jitForCore {
            let gk = guardKey
            DispatchQueue.main.asyncAfter(deadline: .now() + 20) { [weak self] in   // main: `host` is only touched there
                if self?.host == h { JitGuard.confirm(coreKey: gk) }      // still running after 20 s: not a start-up crash
            }
        }
        // Keep the screen on and ask iOS not to throttle us while a game runs.
        activity = ProcessInfo.processInfo.beginActivity(options: [.userInitiated, .latencyCritical], reason: "tonEMU emulation")
        DispatchQueue.main.async { UIApplication.shared.isIdleTimerDisabled = true }
        return tex.textureId
    }

    /// Runs on the work queue only (start / stopGame), never on the main thread.
    private func stop() {
        guard let h = host else { return }
        let t = texture, a = audio, g = gl
        // FIRST take the host away from the main thread. DispatchQueue.main.sync returns only after every
        // main-thread handler that was running has finished, and none that starts later can find a host, so
        // nothing on main can touch `h` once it is freed below. (Blocks queued on `work` re-check the host too.)
        onMainSync { self.host = nil; self.texture = nil; self.audio = nil; self.gl = nil }
        if !currentCore.isEmpty { JitGuard.confirm(coreKey: CoreOptionsIOS.guardKey(currentCore)) }   // closed normally
        if let act = activity { ProcessInfo.processInfo.endActivity(act); activity = nil }
        DispatchQueue.main.async { UIApplication.shared.isIdleTimerDisabled = false }
        a?.stop()
        lh_destroy(h)                    // flushes the battery save, unloads the core
        withExtendedLifetime(g) {}       // the GL bridge lives until here: the run thread used it until lh_destroy returned
        if let t = t {
            DispatchQueue.main.sync { textures.unregisterTexture(t.textureId) }
        }
    }

    /// Main thread: runs `body` right now. Any other thread: waits for the main thread to run it.
    private func onMainSync(_ body: () -> Void) {
        if Thread.isMainThread { body() } else { DispatchQueue.main.sync(execute: body) }
    }

    /// Queues `body` on the work queue for the host `h` that was live when the call arrived. `stop()` runs on the
    /// same queue, so when this block gets its turn `h` is either still the live host or already freed / replaced;
    /// in the second case `body` is skipped and `gone` runs instead. `gone` runs on the work queue.
    private func withHostOnWork(_ h: OpaquePointer, _ body: @escaping (OpaquePointer) -> Void,
                                gone: @escaping () -> Void = {}) {
        work.async { [weak self] in
            if let self = self, let live = self.host, live == h { body(live) } else { gone() }
        }
    }

    private func applyPause() {
        guard let h = host else { return }
        lh_set_paused(h, userPaused ? 1 : 0)
        if userPaused { withHostOnWork(h) { lh_flush_sram($0) } }
    }

    // MARK: - screenshots

    private func screenshot(to path: String, maxWidth: Int) -> Bool {
        guard let h = host else { return false }
        // The picture Flutter shows works for every core; the C host's CPU copy only exists for software frames.
        var cg: CGImage? = texture?.snapshotImage()
        if cg == nil {
            var px: UnsafeMutablePointer<UInt32>?
            var w: Int32 = 0, hgt: Int32 = 0
            if lh_snapshot(h, &px, &w, &hgt) != 0, let pixels = px {
                cg = FrameTexture.makeImage(pixels: UnsafeRawPointer(pixels), width: Int(w), height: Int(hgt), bytesPerRow: Int(w) * 4)
                lh_free(pixels)
            }
        }
        guard let cgImage = cg else {
            fputs("[tonEMU] screenshot: no picture yet (no frame shown, nothing from the C host)\n", stderr)
            return false
        }
        let w = cgImage.width, hgt = cgImage.height
        var image = UIImage(cgImage: cgImage)
        if maxWidth > 0 && w > maxWidth {
            let scale = CGFloat(maxWidth) / CGFloat(w)
            let size = CGSize(width: CGFloat(maxWidth), height: CGFloat(hgt) * scale)
            let fmt = UIGraphicsImageRendererFormat(); fmt.scale = 1
            image = UIGraphicsImageRenderer(size: size, format: fmt).image { _ in image.draw(in: CGRect(origin: .zero, size: size)) }
        }
        let lower = path.lowercased()
        let data = (lower.hasSuffix(".jpg") || lower.hasSuffix(".jpeg")) ? image.jpegData(compressionQuality: 0.85) : image.pngData()
        guard let d = data else { fputs("[tonEMU] screenshot: could not encode the image\n", stderr); return false }
        do { try d.write(to: URL(fileURLWithPath: path), options: .atomic); return true }
        catch { fputs("[tonEMU] screenshot: could not write \(path): \(error)\n", stderr); return false }
    }

    // MARK: - phone info, clock, lifecycle

    private func tierName() -> String {
        let ramMb = Int(ProcessInfo.processInfo.physicalMemory / 1_048_576)
        let cores = ProcessInfo.processInfo.processorCount
        return ramMb < 3000 || cores < 6 ? "low" : (ramMb >= 5500 ? "high" : "mid")
    }

    private func deviceInfo() -> [String: String] {
        var sys = utsname(); uname(&sys)
        let machine = withUnsafePointer(to: &sys.machine) {
            $0.withMemoryRebound(to: CChar.self, capacity: 1) { String(cString: $0) }
        }
        let ramMb = Int(ProcessInfo.processInfo.physicalMemory / 1_048_576)
        let cores = ProcessInfo.processInfo.processorCount
        let tier = tierName()
        let thermal: String
        switch ProcessInfo.processInfo.thermalState {
        case .nominal: thermal = "nominal"
        case .fair: thermal = "fair"
        case .serious: thermal = "serious"
        default: thermal = "critical"
        }
        return ["jit": lh_jit_peek() == 2 ? "true" : "false",
                "jitStatus": "\(lh_jit_peek())",
                "lowPower": ProcessInfo.processInfo.isLowPowerModeEnabled ? "true" : "false",
                "thermal": thermal, "model": "Apple \(machine)", "cpu": "Apple \(machine)", "cores": "\(cores)",
                "gpu": "Apple GPU", "android": "iOS \(UIDevice.current.systemVersion)", "api": "0",
                "abi": "arm64", "is64": "true", "ramMb": "\(ramMb)", "tier": tier,
                "vulkan": lhvk_probe() != 0 ? "true" : "false"]
    }

    /// Cores read the clock through the C library, which needs TZ (same idea as TimeZoneSync.java).
    private func setTimeZone() {
        setenv("TZ", TimeZone.current.identifier, 1)
        tzset()
        observers.append(NotificationCenter.default.addObserver(
            forName: NSNotification.Name.NSSystemTimeZoneDidChange, object: nil, queue: .main) { _ in
            NSTimeZone.resetSystemTimeZone()
            setenv("TZ", TimeZone.current.identifier, 1); tzset()
        })
    }

    private func setupLifecycle() {
        let nc = NotificationCenter.default
        observers.append(nc.addObserver(forName: UIApplication.willResignActiveNotification, object: nil, queue: .main) { [weak self] _ in
            guard let self = self, let h = self.host else { return }
            lh_set_paused(h, 1)
            self.withHostOnWork(h) { lh_flush_sram($0) }
        })
        observers.append(nc.addObserver(forName: UIApplication.didBecomeActiveNotification, object: nil, queue: .main) { [weak self] _ in
            guard let self = self, let h = self.host else { return }
            self.audio?.resume()                       // a call / Siri / the lock screen can leave the engine stopped
            // Dart always pairs setPaused(true) with the gate, so userPaused already covers it; checking the gate too
            // makes sure coming back to the app can never un-pause a game that is waiting for "press A or B".
            lh_set_paused(h, (self.userPaused || self.gate) ? 1 : 0)
        })
        // Headphones unplugged (Android: ACTION_AUDIO_BECOMING_NOISY). Dart opens the menu if "pause on disconnect" is on.
        observers.append(nc.addObserver(forName: AVAudioSession.routeChangeNotification, object: nil, queue: .main) { [weak self] n in
            guard let raw = n.userInfo?[AVAudioSessionRouteChangeReasonKey] as? UInt,
                  AVAudioSession.RouteChangeReason(rawValue: raw) == .oldDeviceUnavailable else { return }
            self?.channel.invokeMethod("hotkey", arguments: "audioNoisy")
        })
        // Battery low (Android: ACTION_BATTERY_LOW, about 15 %). Sent once per discharge.
        UIDevice.current.isBatteryMonitoringEnabled = true
        observers.append(nc.addObserver(forName: UIDevice.batteryLevelDidChangeNotification, object: nil, queue: .main) { [weak self] _ in
            guard let self = self else { return }
            let level = UIDevice.current.batteryLevel
            if level >= 0 && level <= 0.15 && UIDevice.current.batteryState == .unplugged {
                if !self.batteryLowSent { self.batteryLowSent = true; self.channel.invokeMethod("hotkey", arguments: "batteryLow") }
            } else if level > 0.2 || UIDevice.current.batteryState != .unplugged {
                self.batteryLowSent = false
            }
        })
    }

    // MARK: - physical gamepads (GameController framework)
    //
    // Same behaviour as Android (MainActivity.dispatchKeyEvent) and the Windows host: A/B and X/Y swap, a radial
    // dead zone, Select + button hotkeys, "press A or B to continue" while auto-paused, and nav events that let
    // the pad drive the app UI (Flutter on iOS does not do that by itself).

    private var swapAB = false, swapXY = false, comboHotkeys = false
    private var deadzone: Float = 0.12                 // Android's default
    private var uiCaptured = false
    private var batteryLowSent = false
    private var prevRaw: [Int32: UInt32] = [:]
    /// Which game port (0 or 1) each physical pad drives. Assigned the first time a pad connects or is used and kept
    /// until THAT pad disconnects, so player 2 stays player 2 when player 1's pad drops out. A third pad has no port.
    private var padPorts: [ObjectIdentifier: Int32] = [:]
    private var lastMask: [Int32: UInt32] = [:]
    private var selectHeld = false, comboUsed = false
    private var preHeld: UInt32 = 0                     // buttons already down when Select was pressed
    private var navDown = Set<String>()
    private var navNext: [String: Date] = [:]
    private var navPrimed = false
    private var navTimer: Timer?

    private static let bitSelect: UInt32 = 1 << 2, bitStart: UInt32 = 1 << 3
    private static let bitB: UInt32 = 1 << 0, bitA: UInt32 = 1 << 8
    private static let bitY: UInt32 = 1 << 1, bitX: UInt32 = 1 << 9
    private static let bitL: UInt32 = 1 << 10, bitR: UInt32 = 1 << 11
    private static let bitL3: UInt32 = 1 << 14, bitR3: UInt32 = 1 << 15

    private func setupGamepads() {
        let nc = NotificationCenter.default
        observers.append(nc.addObserver(forName: .GCControllerDidConnect, object: nil, queue: .main) { [weak self] n in
            if let c = n.object as? GCController { self?.attach(c) }
            self?.channel.invokeMethod("gamepad", arguments: true)
        })
        observers.append(nc.addObserver(forName: .GCControllerDidDisconnect, object: nil, queue: .main) { [weak self] n in
            guard let self = self else { return }
            // Only the pad that left gives up its port. (Unknown pad object: treat it as all of them, the safe way.)
            let freed: Int32? = (n.object as? GCController).flatMap { self.padPorts.removeValue(forKey: ObjectIdentifier($0)) }
            let ports: [Int32] = freed.map { [$0] } ?? [0, 1]
            if let h = self.host {                       // a vanished pad must not leave a button or stick held
                for p in ports {
                    lh_pad_set_mask(h, 1, p, 0)
                    lh_axis_set(h, 1, p, 1, 0, 0); lh_axis_set(h, 1, p, 2, 0, 0)
                }
            }
            for p in ports { self.prevRaw[p] = nil; self.lastMask[p] = nil }
            if ports.contains(0) { self.selectHeld = false; self.comboUsed = false }   // combos belong to port 0's pad
            self.navPrimed = false; self.navDown.removeAll(); self.stopNavTimer()
            self.channel.invokeMethod("gamepad", arguments: !GCController.controllers().isEmpty)
        })
        GCController.controllers().forEach(attach)
    }

    /// The lowest free game port for this pad (kept while it stays connected), or nil when both ports are taken.
    private func assignPort(_ c: GCController) -> Int32? {
        if let p = padPorts[ObjectIdentifier(c)] { return p }
        let used = Set(padPorts.values)
        guard let p = (Int32(0)..<2).first(where: { !used.contains($0) }) else { return nil }
        padPorts[ObjectIdentifier(c)] = p
        c.playerIndex = p == 0 ? .index1 : .index2        // the pad's own player LED agrees with the port
        return p
    }

    private func attach(_ c: GCController) {
        guard let g = c.extendedGamepad else { return }
        _ = assignPort(c)
        g.valueChangedHandler = { [weak self] pad, _ in
            // A pad that had no port (both taken) gets one the moment a port frees up and it is used.
            guard let self = self, let port = self.padPorts[ObjectIdentifier(c)] ?? self.assignPort(c) else { return }
            self.handlePad(pad, port: port)
        }
        g.buttonHome?.pressedChangedHandler = { [weak self] _, _, pressed in
            guard let self = self, pressed, self.host != nil, !self.uiCaptured else { return }
            self.channel.invokeMethod("hotkey", arguments: "menu")
        }
    }

    /// RetroPad bit n = RETRO_DEVICE_ID_JOYPAD_n. Face buttons are mapped by label, like Android.
    private func rawMask(_ pad: GCExtendedGamepad) -> UInt32 {
        var m: UInt32 = 0
        func bit(_ on: Bool, _ id: UInt32) { if on { m |= 1 << id } }
        bit(pad.buttonB.isPressed, 0); bit(pad.buttonY.isPressed, 1)
        bit(pad.buttonOptions?.isPressed ?? false, 2); bit(pad.buttonMenu.isPressed, 3)
        bit(pad.dpad.up.isPressed, 4); bit(pad.dpad.down.isPressed, 5)
        bit(pad.dpad.left.isPressed, 6); bit(pad.dpad.right.isPressed, 7)
        bit(pad.buttonA.isPressed, 8); bit(pad.buttonX.isPressed, 9)
        bit(pad.leftShoulder.isPressed, 10); bit(pad.rightShoulder.isPressed, 11)
        bit(pad.leftTrigger.isPressed, 12); bit(pad.rightTrigger.isPressed, 13)
        bit(pad.leftThumbstickButton?.isPressed ?? false, 14); bit(pad.rightThumbstickButton?.isPressed ?? false, 15)
        return m
    }

    private func swapBits(_ m: UInt32, _ a: UInt32, _ b: UInt32) -> UInt32 {
        let va = (m >> a) & 1, vb = (m >> b) & 1
        return (m & ~((1 << a) | (1 << b))) | (vb << a) | (va << b)
    }

    /// Radial dead zone with rescaling (same as Android's stick()): no snapping to the nearest axis.
    private func stick(_ x: Float, _ y: Float) -> (Float, Float) {
        let mag = (x * x + y * y).squareRoot()
        if mag <= deadzone || mag == 0 { return (0, 0) }
        let scale = min(1, (mag - deadzone) / (1 - deadzone)) / mag
        return (x * scale, y * scale)
    }

    private func handlePad(_ pad: GCExtendedGamepad, port: Int32) {
        let raw = rawMask(pad)
        let prev = prevRaw[port] ?? 0
        prevRaw[port] = raw
        let edge = raw & ~prev, release = prev & ~raw

        // 1. The pad drives the app UI (library, settings, in-game menu) when no game is running or a menu is open.
        // The app UI follows the lowest port in use, so a lone pad on port 1 can still drive the menus.
        if port == (padPorts.values.min() ?? 0) {
            if (host == nil || uiCaptured) && !gate {
                var now = Set<String>()
                let lx = pad.leftThumbstick.xAxis.value, ly = pad.leftThumbstick.yAxis.value
                if pad.dpad.up.isPressed || ly > 0.5 { now.insert("up") }
                if pad.dpad.down.isPressed || ly < -0.5 { now.insert("down") }
                if pad.dpad.left.isPressed || lx < -0.5 { now.insert("left") }
                if pad.dpad.right.isPressed || lx > 0.5 { now.insert("right") }
                if pad.buttonA.isPressed { now.insert("a") }
                if pad.buttonB.isPressed { now.insert("b") }
                navUpdate(now)
            } else {
                navPrimed = false; navDown.removeAll(); stopNavTimer()
            }
        }

        // 2. The game.
        guard let h = host else { return }
        let blocked = uiCaptured || gate
        // Auto-paused: "press A or B to continue". The buttons themselves never reach the game.
        if gate && !uiCaptured && (edge & (TonEmuPlugin.bitA | TonEmuPlugin.bitB)) != 0 {
            channel.invokeMethod("hotkey", arguments: "resumeGate")
        }
        var m = raw
        if blocked {
            m = 0
            if port == 0 { selectHeld = false; comboUsed = false }
        } else if comboHotkeys && port == 0 {
            m = applyCombo(m, raw: raw, edge: edge, release: release, host: h)    // combos belong to the first pad only
        } else if port == 0 {
            selectHeld = false; comboUsed = false
        }
        if swapAB { m = swapBits(m, 0, 8) }
        if swapXY { m = swapBits(m, 1, 9) }
        lastMask[port] = m
        lh_pad_set_mask(h, 1, port, m)

        let l = blocked ? (Float(0), Float(0)) : stick(pad.leftThumbstick.xAxis.value, -pad.leftThumbstick.yAxis.value)
        let r = blocked ? (Float(0), Float(0)) : stick(pad.rightThumbstick.xAxis.value, -pad.rightThumbstick.yAxis.value)
        lh_axis_set(h, 1, port, 1, l.0, l.1)
        lh_axis_set(h, 1, port, 2, r.0, r.1)
    }

    /// Hold Select + another button = hotkey (table identical to Android's handleCombo). Select alone still
    /// works as a button: it is sent as a short tap when released without a combo.
    private func applyCombo(_ mIn: UInt32, raw: UInt32, edge: UInt32, release: UInt32, host h: OpaquePointer) -> UInt32 {
        var m = mIn
        if edge & TonEmuPlugin.bitSelect != 0 { selectHeld = true; comboUsed = false; preHeld = raw & ~TonEmuPlugin.bitSelect }
        if selectHeld {
            m &= ~TonEmuPlugin.bitSelect
            let table: [(UInt32, String)] = [
                (TonEmuPlugin.bitStart, "menu"), (TonEmuPlugin.bitR, "quickSave"), (TonEmuPlugin.bitL, "quickLoad"),
                (TonEmuPlugin.bitY, "fastForward"), (TonEmuPlugin.bitX, "nextSlot"),
                (TonEmuPlugin.bitR3, "screenshot"), (TonEmuPlugin.bitL3, "mute"),
            ]
            for (bit, name) in table {
                if preHeld & bit != 0 {                  // pressed BEFORE Select: leave it to the game until released
                    if raw & bit == 0 { preHeld &= ~bit }
                    continue
                }
                m &= ~bit                                // the game never sees a hotkey press
                if edge & bit != 0 { comboUsed = true; channel.invokeMethod("hotkey", arguments: name) }
            }
        }
        if release & TonEmuPlugin.bitSelect != 0 {
            selectHeld = false
            if !comboUsed {
                lh_pad_set_mask(h, 1, 0, m | TonEmuPlugin.bitSelect)
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.06) { [weak self] in
                    guard let self = self, self.host == h else { return }
                    lh_pad_set_mask(h, 1, 0, self.lastMask[0] ?? 0)
                }
            }
        }
        return m
    }

    /// Everything the game may think is still held: on-screen buttons, sticks, touch and the physical pads.
    private func releaseAllInput() {
        guard let h = host else { return }
        for p in Int32(0)..<2 {
            lh_pad_set_mask(h, 0, p, 0); lh_pad_set_mask(h, 1, p, 0)
            for src in Int32(0)...2 { lh_axis_set(h, 0, p, src, 0, 0); lh_axis_set(h, 1, p, src, 0, 0) }
            lastMask[p] = 0
        }
        lh_pointer(h, 0, 0, 0)
        touchDown = false
    }

    // MARK: - pad -> app UI (EmulatorBridge.nav: "up" "down" "left" "right" "a" "b")

    private func emitNav(_ name: String) { channel.invokeMethod("nav", arguments: name) }

    private func navUpdate(_ now: Set<String>) {
        if !navPrimed {                      // just switched to UI mode: a button still held (the one that opened the menu) must not fire
            navDown = now; navPrimed = true
            return
        }
        let t = Date()
        for n in ["up", "down", "left", "right", "a", "b"] {
            if !now.contains(n) { navDown.remove(n); continue }
            if !navDown.contains(n) {
                navDown.insert(n)
                navNext[n] = t.addingTimeInterval(0.38)       // same repeat timing as Windows
                emitNav(n)
            }
        }
        if navDown.contains(where: { $0 != "a" && $0 != "b" }) { startNavTimer() } else { stopNavTimer() }
    }

    private func startNavTimer() {
        if navTimer != nil { return }
        navTimer = Timer.scheduledTimer(withTimeInterval: 0.03, repeats: true) { [weak self] _ in
            guard let self = self else { return }
            let t = Date()
            for n in self.navDown where n != "a" && n != "b" {
                if let due = self.navNext[n], t >= due {
                    self.navNext[n] = t.addingTimeInterval(0.09)
                    self.emitNav(n)
                }
            }
        }
    }

    private func stopNavTimer() { navTimer?.invalidate(); navTimer = nil }
}

/// Reports whether Photos really accepted an image (UIImageWriteToSavedPhotosAlbum only tells through a selector).
private final class PhotoSaver: NSObject {
    var done: ((Bool) -> Void)?
    @objc func image(_ image: UIImage, didFinishSavingWithError error: Error?, contextInfo: UnsafeRawPointer) {
        done?(error == nil)
    }
}