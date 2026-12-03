import Foundation

/// iOS core options. Ported from CoreOptions.java, but every Android-specific choice is decided again
/// for iOS (OpenGL ES stops at 3.0 here, and there is no JIT).
enum CoreOptionsIOS {
    static func has(_ core: String, _ needle: String) -> Bool { core.lowercased().contains(needle) }
    static func isMelonDs(_ c: String) -> Bool { has(c, "melonds") }
    static func is3ds(_ c: String) -> Bool { has(c, "azahar") || has(c, "citra") }
    static func isPs1(_ c: String) -> Bool { has(c, "swanstation") || has(c, "duckstation") }
    static func isSaturn(_ c: String) -> Bool { has(c, "yabause") }
    static func isPsp(_ c: String) -> Bool { has(c, "ppsspp") }

    /// App-level renderer choice saved by the Dart settings ("Software" / "OpenGL ES" / "Vulkan (MoltenVK)").
    static let rendererKey = "xemu_renderer"

    /// True when the user picked Vulkan in Settings > Renderer (PS1 and PSP only; 3DS decides on its own).
    static func userPicksVulkan(_ user: [String: String]) -> Bool {
        (user[rendererKey] ?? "").lowercased().contains("vulkan")
    }

    // MARK: - JIT
    //
    // Two different things are tracked on purpose:
    //   jitProcess  what this PROCESS can do: a debugger is attached AND generated code really ran in the
    //               start-up test (lh_jit_available). On an App Store / normal install this is always false.
    //   jit         what THIS LAUNCH of THIS CORE may do. Everything below that used to read `jit` now follows it.
    // jit = jitProcess && the user asked for it && the crash guard has not tripped for this core and build.

    /// What the process can do (set by the plugin before every start).
    static var jitProcess = false
    /// What this launch of this core may do. Set by the plugin right after jitAllowed(...).
    static var jit = false

    /// Once per app launch, before anything asks lh_jit_available(). Whether this phone lets a debugged process run
    /// generated code depends on the device and the iOS build, not on the app build, so the start-up test is
    /// remembered per iOS build + device model: a rebuild from Xcode no longer repeats the test (and the
    /// deliberate fault that makes lldb stop). To run it again, delete Application Support/jit_probe.txt.
    static func installJitCache() {
        let dir = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        func sysctlString(_ name: String) -> String {
            var size = 0
            guard sysctlbyname(name, nil, &size, nil, 0) == 0, size > 0 else { return "?" }
            var buf = [CChar](repeating: 0, count: size)
            guard sysctlbyname(name, &buf, &size, nil, 0) == 0 else { return "?" }
            return String(cString: buf)
        }
        let stamp = "\(sysctlString("hw.machine"))-\(sysctlString("kern.osversion"))"
        // JIT is switched off in the host (LH_JIT_SUPPORT in LibretroHost.c), so this cache is not used for now.
        lh_jit_set_cache(dir.appendingPathComponent("jit_probe.txt").path, stamp)
    }

    /// Did the user explicitly choose a JIT / recompiler for this core in Settings? PSP and PS1 only run it when
    /// asked (default stays the interpreter, the safe choice); 3DS and the others keep their old rule of "use it
    /// when it can run" and a user "disabled" still wins.
    static func userWantsJit(core: String, user: [String: String]) -> Bool {
        let low = Dictionary(user.map { ($0.key.lowercased(), $0.value.lowercased()) }, uniquingKeysWith: { a, _ in a })
        if isPsp(core) { return low["ppsspp_cpu_core"] == "jit" }
        if isPs1(core) {
            return low["swanstation_cpu_executionmode"] == "recompiler" || low["duckstation_cpu_executionmode"] == "recompiler"
        }
        if is3ds(core) {
            return low["citra_use_cpu_jit"] != "disabled" && low["azahar_use_cpu_jit"] != "disabled"
        }
        return true
    }

    /// What the core is TOLD about JIT (libretro GET_JIT_CAPABLE), and the one place that decides it. The C host
    /// also REFUSES executable-memory requests from the core while this is false (see lh_mprotect there), so a core
    /// that ignores the answer cannot crash on a page iOS will not run.
    static func jitAllowed(core: String, user: [String: String]) -> Bool {
        jitProcess && userWantsJit(core: core, user: user) && !JitGuard.tripped(coreKey: guardKey(core))
    }

    /// One guard slot per core family (the file name of the core can change between builds).
    static func guardKey(_ core: String) -> String {
        if isPsp(core) { return "psp" }
        if isPs1(core) { return "ps1" }
        if is3ds(core) { return "3ds" }
        if isMelonDs(core) { return "nds" }
        return core.lowercased().filter { $0.isLetter || $0.isNumber }
    }

    /// Set by the plugin before every start: "low" / "mid" / "high".
    static var tier = "mid"
    /// True when MoltenVK gave this phone a usable Vulkan device (checked once per 3DS / PS1 / PSP start).
    /// It switches Azahar from its CPU software renderer to the Vulkan one.
    static var vulkanOK = false
    /// True when THIS launch of a PS1 / PSP core draws with Vulkan: the user picked it and the phone can.
    /// Set by the plugin before the options are built; false again on the automatic fallback start.
    static var gpuVulkan = false
    /// Highest internal resolution multiplier worth drawing on this phone with Vulkan.
    static var resCap: Int { tier == "high" ? 3 : (tier == "mid" ? 2 : 1) }

    /// Widest PSP internal resolution worth drawing on this phone.
    static var pspMaxWidth: Int { tier == "high" ? 2880 : (tier == "mid" ? 1440 : 960) }
    static var pspMaxRes: String { tier == "high" ? "2880x1632" : (tier == "mid" ? "1440x816" : "960x544") }
    /// PPSSPP's texture upscaler runs on the CPU, so it competes with the emulation thread.
    static var pspMaxTexScale: Int { tier == "high" ? 3 : 2 }

    static func isRegionKey(_ key: String) -> Bool {
        let k = key.lowercased()
        if k.hasPrefix("blastem_") || k.hasPrefix("gearsystem_") { return false }
        return k.contains("region")
    }

    /// Values that exhaust memory are replaced, empty ones dropped.
    static func sanitize(_ key: String, _ value: String) -> String? {
        let v = value.trimmingCharacters(in: .whitespaces)
        if v.isEmpty { return nil }
        func width(_ s: String) -> Int { Int(s.split(separator: "x").first.map(String.init) ?? "") ?? 0 }
        func leadingInt(_ s: String) -> Int { Int(s.prefix(while: { $0.isNumber })) ?? 0 }
        switch key.lowercased() {
        case "ppsspp_skip_buffer_effects", "ppsspp_auto_frameskip": return "disabled"
        case "ppsspp_texture_anisotropic_filtering": return v.lowercased() == "off" ? "disabled" : v   // old saved spelling
        case "ppsspp_texture_scaling_level": return leadingInt(v) > pspMaxTexScale ? "\(pspMaxTexScale)x" : v
        case "ppsspp_internal_resolution": return width(v) > pspMaxWidth ? pspMaxRes : v
        case "mupen64plus-43screensize": return width(v) > 1920 ? "1920x1440" : v
        case "mupen64plus-169screensize": return width(v) > 1920 ? "1920x1080" : v
        // The Software renderer always draws at 1x. With Vulkan the GPU does the scaling, but every finished
        // frame is still copied to the CPU once, so the scale is capped per device tier (same budget as 3DS).
        case "swanstation_gpu_resolutionscale", "duckstation_gpu_resolutionscale":
            let cap = gpuVulkan ? resCap : 1
            return leadingInt(v) > cap ? (v.contains("x") ? "\(cap)x" : "\(cap)") : v
        // OpenGL ES 3.0 cannot run Azahar's OpenGL renderer, so "OpenGL" and "Auto" both mean Vulkan here
        // (MoltenVK) when it is available. "Software" stays selectable for troubleshooting.
        case "azahar_graphics_api", "citra_graphics_api":
            return vulkanOK && v.lowercased() != "software" ? "Vulkan" : "Software"
        // Without a debugger attached iOS refuses executable memory, so a JIT turned on from Settings
        // would crash or fall back to something slower. Only let it through when it can really run.
        case "citra_use_cpu_jit", "azahar_use_cpu_jit", "citra_use_shader_jit", "azahar_use_shader_jit":
            return jit ? v : "disabled"
        // The software renderer is CPU bound, so any upscaling just makes it slower. With Vulkan the GPU
        // does the scaling, capped per device tier (the finished frame is still copied once per frame).
        // Azahar's list is plain numbers ("1|2|3|..."), not "1x".
        case "citra_resolution_factor", "azahar_resolution_factor":
            return vulkanOK ? "\(max(1, min(leadingInt(v), resCap)))" : "1"
        // Stereoscopic modes draw the picture twice, DSP emulation runs a second emulated CPU: both cost
        // frames the software renderer does not have.
        case "citra_render_3d", "azahar_render_3d": return "off"
        case "citra_audio_emulation", "azahar_audio_emulation": return "hle"
        case "citra_use_fastinterp", "azahar_use_fastinterp": return jit ? v : "enabled"
        default: return v
        }
    }

    /// Speed-first starting values. They go in before the user's own options, so Settings can still change them.
    static func perfDefaults(core: String) -> [(String, String)] {
        var out: [(String, String)] = []
        if has(core, "ppsspp") {
            out.append(("ppsspp_internal_resolution", tier == "low" ? "480x272" : "960x544"))
            out.append(("ppsspp_texture_scaling_level", "disabled"))
            out.append(("ppsspp_texture_anisotropic_filtering", "disabled"))  // the core's list: 16x|disabled|2x|4x|8x
            out.append(("ppsspp_software_skinning", "enabled"))
            out.append(("ppsspp_lazy_texture_caching", "enabled"))
            out.append(("ppsspp_gpu_hardware_transform", "enabled"))
            out.append(("ppsspp_hardware_tessellation", "disabled"))
        }
        if is3ds(core) {
            // Without JIT every emulated ARM11 core is interpreted. Old 3DS emulates 2 cores instead of 4 and
            // uses half the RAM (also fewer jetsam kills on 4 GB phones). Settings can still switch it back,
            // and the few New-3DS-only games need that.
            // NOTE: save states are only valid for the model they were made with. The host tags every
            // state with this choice and refuses a state from the other model.
            if !jit || tier != "high" {
                out.append(("citra_is_new_3ds", "Old 3DS"))
                out.append(("azahar_is_new_3ds", "Old 3DS"))
            }
            // The GPU options are pure overhead for the software renderer, and the point of Vulkan otherwise.
            for p in ["citra", "azahar"] {
                out.append(("\(p)_custom_textures", "disabled"))
                out.append(("\(p)_preload_textures", "disabled"))
                out.append(("\(p)_texture_filter", "none"))
                out.append(("\(p)_use_hw_shader", vulkanOK ? "enabled" : "disabled"))
                out.append(("\(p)_shaders_accurate_mul", "disabled"))
                out.append(("\(p)_use_disk_shader_cache", vulkanOK ? "enabled" : "disabled"))
                if vulkanOK { out.append(("\(p)_async_shader_compilation", "enabled")) }
                // The App Store build never has JIT. The core's own fast interpreter is the biggest
                // single win left: much quicker than the plain interpreter and needs no executable memory.
                if !jit { out.append(("\(p)_use_fastinterp", "enabled")) }
                // HLE audio is far cheaper than emulating the DSP (lle / lle_multithread).
                out.append(("\(p)_audio_emulation", "hle"))
                // Almost no game uses the microphone; the capture path costs a little every frame.
                out.append(("\(p)_input_type", "none"))
                // Stereoscopic 3D renders every frame twice.
                out.append(("\(p)_render_3d", "off"))
                out.append(("\(p)_factor_3d", "0"))
                // Weak phones: emulate a slightly slower 3DS CPU so the real-time frame budget is met.
                if tier == "low" && !jit { out.append(("\(p)_cpu_clock_percentage", "75")) }
            }
        }
        return out
    }

    static func screenLayout(core: String, layout: String?) -> [(String, String)] {
        guard let layout = layout else { return [] }
        var out: [(String, String)] = []
        if isMelonDs(core) {
            let map: [String: (String, String)] = [
                "bottom_top": ("Bottom/Top", "bottom-top"), "left_right": ("Left/Right", "left-right"),
                "right_left": ("Right/Left", "right-left"), "top_only": ("Top Only", "top"),
                "bottom_only": ("Bottom Only", "bottom"), "hybrid_top": ("Hybrid Top", "hybrid-top"),
                "hybrid_bottom": ("Hybrid Bottom", "hybrid-bottom"),
            ]
            let m = map[layout] ?? ("Top/Bottom", "top-bottom")
            out.append(("melonds_screen_layout", m.0))
            out.append(("melonds_number_of_screen_layouts", "1"))
            out.append(("melonds_screen_layout1", m.1))
        } else if is3ds(core) {
            // Values must match the core's own list exactly:
            //   citra_layout_option: default|single_screen|large_screen|side_by_side
            //   citra_swap_screen:   Top|Bottom
            var val = "default", swap = "Top"
            switch layout {
            case "top_only": val = "single_screen"
            case "bottom_only": val = "single_screen"; swap = "Bottom"
            case "hybrid_top": val = "large_screen"
            case "hybrid_bottom": val = "large_screen"; swap = "Bottom"
            case "left_right": val = "side_by_side"
            case "bottom_top": swap = "Bottom"                          // stacked, touch screen on top
            case "right_left": val = "side_by_side"; swap = "Bottom"    // side by side, swapped
            default: break
            }
            // Both spellings: a core only reads the keys it declares, the other pair is ignored.
            for p in ["citra", "azahar"] {
                out.append(("\(p)_layout_option", val))
                out.append(("\(p)_swap_screen", swap))
            }
        }
        return out
    }

    /// Everything forced at launch. Order matters (later wins): user options, forced options, layout.
    static func initial(core: String, layout: String?, user: [String: String], bootBios: Bool) -> [(String, String)] {
        var out: [(String, String)] = []
        out.append(contentsOf: perfDefaults(core: core))     // first, so every user option below wins
        if isMelonDs(core) { out.append(("melonds_touch_mode", "Touch")) }
        if isSaturn(core) { out.append(("yabause_frameskip", "disabled")) }
        for (k, v) in user where !isRegionKey(k) && k != rendererKey {
            if let safe = sanitize(k, v) { out.append((k, safe)) }
        }
        // PS1: the Software renderer by default (needs nothing from the GPU); Vulkan (MoltenVK) when the user
        // picked it and the phone has it. No JIT either way: a CPU mode that needs none.
        if isPs1(core) {
            for p in ["swanstation", "duckstation"] {
                out.append(("\(p)_GPU_Renderer", gpuVulkan ? "Vulkan" : "Software"))
                out.append(("\(p)_Console_Region", "Auto"))
                // Recompiler only when this launch may JIT (user picked it, debugger + start-up test ok, guard not
                // tripped). Fast memory is always off: it works through a fault handler, and a debugger stops on every
                // one of those faults. "LUT" would also work, but "Disabled" is the one that cannot surprise us.
                out.append(("\(p)_CPU_ExecutionMode", jit ? "Recompiler" : "CachedInterpreter"))
                out.append(("\(p)_CPU_FastmemMode", "Disabled"))
            }
        }
        if has(core, "ppsspp") {
            out.append(("ppsspp_backend", gpuVulkan ? "vulkan" : "opengl"))   // OpenGL ES 3 (zero-copy) or MoltenVK
            out.append(("ppsspp_skip_buffer_effects", "disabled"))
            out.append(("ppsspp_auto_frameskip", "disabled"))
            out.append(("ppsspp_cpu_core", jit ? "JIT" : "IR JIT"))
            // Fast memory backs up JIT'd loads with a fault handler; a debugger (the only way to have JIT) stops on
            // every such fault, so it stays off.
            out.append(("ppsspp_fast_memory", "disabled"))
        }
        if is3ds(core) {
            // Vulkan (MoltenVK) when the phone has it, unless the user picked Software. Never JIT without a debugger.
            let wantSoftware = ["azahar_graphics_api", "citra_graphics_api"].contains { (user[$0] ?? "").lowercased() == "software" }
            let useVulkan = vulkanOK && !wantSoftware
            for p in ["azahar", "citra"] {
                out.append(("\(p)_graphics_api", useVulkan ? "Vulkan" : "Software"))
                if !useVulkan { out.append(("\(p)_resolution_factor", "1")) }   // with Vulkan the user's (capped) value stands
                out.append(("\(p)_use_cpu_jit", jit ? "enabled" : "disabled"))
                // The shader JIT needs executable memory too; the shader interpreter is the only fallback.
                out.append(("\(p)_use_shader_jit", jit ? "enabled" : "disabled"))
            }
        }
        out.append(contentsOf: screenLayout(core: core, layout: layout))
        if isMelonDs(core) && bootBios {
            out.append(("melonds_boot_directly", "disabled"))
            out.append(("melonds_use_fw_settings", "enabled"))
        }
        if isPs1(core) && bootBios {
            for p in ["swanstation", "duckstation"] {
                out.append(("\(p)_BIOS_PatchFastBoot", "false"))
            }
        }
        return out
    }
}


// MARK: - JIT crash guard

/// Remembers "the last launch of this core with JIT never got to a stable state" and switches JIT off for that
/// core until the app binary changes (so every new Xcode build gets one fresh try). The marker is a plain file,
/// written BEFORE the core loads and removed after the game ran 20 s or was closed normally, so a crash anywhere
/// in between leaves it behind. This turns "crashes on every launch" into "crashes once, then runs on the
/// interpreter and says why in the log".
enum JitGuard {
    private static var dir: URL {
        let base = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        let d = base.appendingPathComponent("jitguard", isDirectory: true)
        try? FileManager.default.createDirectory(at: d, withIntermediateDirectories: true)
        return d
    }

    /// Changes whenever the app is rebuilt or reinstalled (newest modification time of the executable and, for
    /// Xcode debug builds, the Runner.debug.dylib next to it).
    static var stamp: String {
        var newest: TimeInterval = 0
        func look(_ url: URL?) {
            guard let url = url,
                  let d = (try? url.resourceValues(forKeys: [.contentModificationDateKey]))?.contentModificationDate else { return }
            newest = max(newest, d.timeIntervalSince1970)
        }
        look(Bundle.main.executableURL)
        if let items = try? FileManager.default.contentsOfDirectory(at: Bundle.main.bundleURL, includingPropertiesForKeys: nil) {
            for u in items where u.lastPathComponent.hasSuffix(".debug.dylib") { look(u) }
        }
        return String(Int(newest))
    }

    private static func file(_ key: String, _ ext: String) -> URL { dir.appendingPathComponent("\(key).\(ext)") }
    private static func read(_ url: URL) -> String? { try? String(contentsOf: url, encoding: .utf8) }

    /// Call before deciding. A leftover marker from THIS build means the last JIT launch died: trip the guard.
    static func resolve(coreKey key: String) {
        let attempt = file(key, "attempt")
        guard let was = read(attempt) else { return }
        try? FileManager.default.removeItem(at: attempt)
        if was == stamp {
            try? stamp.write(to: file(key, "trip"), atomically: true, encoding: .utf8)
            fputs("[tonEMU] JIT guard: the last JIT launch of '\(key)' did not finish, JIT stays off for this build\n", stderr)
        }
    }

    static func tripped(coreKey key: String) -> Bool { read(file(key, "trip")) == stamp }

    static func arm(coreKey key: String) {
        try? stamp.write(to: file(key, "attempt"), atomically: true, encoding: .utf8)
    }

    static func confirm(coreKey key: String) { try? FileManager.default.removeItem(at: file(key, "attempt")) }

    /// Forget everything for this core (a Settings "try JIT again" button can call this).
    static func reset(coreKey key: String) {
        try? FileManager.default.removeItem(at: file(key, "attempt"))
        try? FileManager.default.removeItem(at: file(key, "trip"))
    }
}
