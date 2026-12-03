// lib/services/ios_core_settings.dart
//
// Everything that is specific to the iOS build lives here, so Android / Windows keep their original
// code paths. This file mirrors CoreOptionsiOS.swift: whatever the native side forces or clamps is
// hidden or limited here, and the defaults shown in Settings are the ones the native side really uses.
//
// It imports nothing from the app (only Flutter's platform flag), so core_settings.dart,
// core_presets.dart and emulator_bridge.dart can all use it without an import cycle.
import 'dart:async';

import 'package:flutter/foundation.dart'
    show defaultTargetPlatform, TargetPlatform;

class IosCoreSettings {
  IosCoreSettings._();

  static bool get isIos => defaultTargetPlatform == TargetPlatform.iOS;

  /// The app-level renderer option (same key / spellings as CoreSettings, which aliases these). The native
  /// side only looks for "vulkan" in the value (CoreOptionsIOS.userPicksVulkan).
  static const rendererKey = 'xemu_renderer';
  static const rendererSoftware = 'Software'; // PS1 default
  static const rendererGles = 'OpenGL ES'; // PSP default
  static const rendererVulkan = 'Vulkan (MoltenVK)';

  // ───────────────────── What this iPhone can do ─────────────────────
  //
  // Filled from getDeviceInfo (keys "tier", "jit", "vulkan"). Until it arrives every limit below is
  // switched OFF instead of guessed: an early guess must never hide a value or, worse, make the
  // settings screen delete an option the user saved (it clears saved values that are blocked).

  static String _tier = 'mid';
  static bool _jit = false;
  static bool _vulkan = false;
  static bool _tierKnown = false;
  static bool _vulkanKnown = false;
  static final Completer<void> _ready = Completer<void>();

  /// "low" / "mid" / "high", the same tier CoreOptionsIOS.tier gets on the native side.
  static String get tier => _tier;

  /// True only while a debugger is attached (iOS refuses executable memory otherwise).
  static bool get jit => _jit;

  /// True when MoltenVK can give this phone a Vulkan device (3DS renderer).
  static bool get vulkan => _vulkan;

  static void applyDeviceInfo(Map<String, String> m) {
    final t = m['tier'];
    if (t == 'low' || t == 'mid' || t == 'high') {
      _tier = t!;
      _tierKnown = true;
    }
    _jit = m['jit'] == 'true';
    if (m.containsKey('vulkan')) {
      _vulkan = m['vulkan'] == 'true';
      _vulkanKnown = true;
    }
    if (!_ready.isCompleted) _ready.complete();
  }

  /// Waits (at most 2 s) for the device info, so the rules below are ready before options are read.
  static Future<void> whenReady() async {
    if (_ready.isCompleted) return;
    try {
      await _ready.future.timeout(const Duration(seconds: 2));
    } catch (_) {}
  }

  // ───────────────────── Limits (same numbers as CoreOptionsIOS.swift) ─────────────────────

  /// Highest 3DS internal resolution multiplier: the GPU does the scaling through Vulkan, capped by
  /// tier. Without Vulkan the software renderer is CPU bound, so it stays at 1.
  static int get resCap =>
      !_vulkan ? 1 : (_tier == 'high' ? 3 : (_tier == 'mid' ? 2 : 1));

  /// Widest PSP internal resolution worth drawing on this phone.
  static int get pspMaxWidth =>
      _tier == 'high' ? 2880 : (_tier == 'mid' ? 1440 : 960);

  /// PPSSPP's texture upscaler runs on the CPU, so it competes with the emulation thread.
  static int get pspMaxTexScale => _tier == 'high' ? 3 : 2;

  /// The 3DS starts as an Old 3DS (2 emulated cores, half the RAM) unless JIT is available on a
  /// high-tier phone. Settings can still switch it. Save states only load on the model they were made
  /// with.
  static bool get startsAsNew3ds => _jit && _tier == 'high';

  // ───────────────────── Helpers ─────────────────────

  static int _leadingInt(String s) {
    final m = RegExp(r'^\d+').firstMatch(s.trim());
    return m == null ? 0 : int.parse(m.group(0)!);
  }

  static int _width(String v) => int.tryParse(v.split('x').first.trim()) ?? 0;

  static bool _is3ds(String k) => k.startsWith('azahar_') || k.startsWith('citra_');

  /// "azahar_use_cpu_jit" -> "use_cpu_jit"
  static String _suffix3ds(String k) => k.substring(k.indexOf('_') + 1);

  static bool _isPs1(String k) =>
      k.startsWith('swanstation_') || k.startsWith('duckstation_');

  static bool _isPs1Core(String core) {
    final c = core.toLowerCase();
    return c.contains('swanstation') || c.contains('duckstation');
  }

  static bool _isPspCore(String core) => core.toLowerCase().contains('ppsspp');

  /// PS1 and PSP can draw with Vulkan (MoltenVK) instead of Software / OpenGL ES. Only offered once the
  /// native side has said this iPhone really has a Vulkan device.
  static bool vulkanRendererChoice(String core) =>
      _vulkanKnown && _vulkan && (_isPs1Core(core) || _isPspCore(core));

  // ───────────────────── Defaults ─────────────────────

  /// Values a core starts with on iOS when the user never touched the option (not stored). They match
  /// what CoreOptionsIOS.perfDefaults applies natively, so Settings shows what really runs.
  static Map<String, String> defaults(String core) {
    final c = core.toLowerCase();
    if (c.contains('azahar') || c.contains('citra')) {
      final model = startsAsNew3ds ? 'New 3DS' : 'Old 3DS';
      return {'citra_is_new_3ds': model, 'azahar_is_new_3ds': model};
    }
    if (c.contains('ppsspp') && _tierKnown) {
      // PSP starts on the IR interpreter; "JIT" only runs when picked here and JIT really can run.
      return {
        'ppsspp_internal_resolution': _tier == 'low' ? '480x272' : '960x544',
        'ppsspp_cpu_core': 'IR JIT',
      };
    }
    return const {};
  }

  // ───────────────────── Hidden options ─────────────────────

  /// Options the native side overwrites on every start, or that the iOS renderers ignore. Changing
  /// them does nothing, so the settings screen hides them. [k] is lower case.
  static bool isIneffective(String k) {
    switch (k) {
      // PSP / PS1: the CPU mode is a real choice while this iPhone can run JIT (debugger attached and the start-up
      // test passed). Otherwise the native side picks the interpreter and the option is hidden. Fast memory is
      // always forced off natively (a debugger stops on its fault handler).
      case 'ppsspp_cpu_core':
      case 'swanstation_cpu_executionmode':
      case 'duckstation_cpu_executionmode':
        return !_jit;
      case 'ppsspp_fast_memory':
        return true;
    }
    // PS1 runs the Software renderer unless Vulkan is picked, and these only exist for the GPU renderer.
    // They are hidden only when this iPhone has no Vulkan at all (not before that is known).
    if (_vulkanKnown && !_vulkan && _isPs1(k) && k.contains('_gpu_')) {
      final s = k.substring(k.indexOf('_gpu_') + 5);
      if (s == 'resolutionscale' || s == 'texturefilter' || s.startsWith('pgxp')) {
        return true;
      }
    }
    if (_is3ds(k)) {
      final s = _suffix3ds(k);
      switch (s) {
        // Real choices while JIT can run; without it the native side forces them off.
        case 'use_cpu_jit':
        case 'use_shader_jit':
          return !_jit;
        // Forced off / HLE: stereoscopic 3D and DSP emulation cost frames the phone cannot spare.
        case 'render_3d':
        case 'factor_3d':
        case 'audio_emulation':
          return true;
        // The fast interpreter is forced on while there is no JIT.
        case 'use_fastinterp':
          return !_jit;
      }
    }
    return false;
  }

  // ───────────────────── Blocked values ─────────────────────

  /// Values this iPhone cannot run well (the native side clamps them again at launch). [k] and [v] are
  /// lower case.
  static bool isBlocked(String k, String v) {
    switch (k) {
      case 'ppsspp_internal_resolution':
        return _tierKnown && _width(v) > pspMaxWidth;
      case 'ppsspp_texture_scaling_level':
        return _tierKnown && _leadingInt(v) > pspMaxTexScale;
      // PS1 with Vulkan: capped like the 3DS (every finished frame is copied to the CPU once). The
      // Software renderer draws at 1x, which is what the native side clamps to.
      case 'swanstation_gpu_resolutionscale':
      case 'duckstation_gpu_resolutionscale':
        return _tierKnown && _vulkanKnown && _leadingInt(v) > resCap;
    }
    if (_is3ds(k)) {
      switch (_suffix3ds(k)) {
        case 'resolution_factor':
          return _tierKnown && _vulkanKnown && _leadingInt(v) > resCap;
        case 'graphics_api':
          // No Vulkan device on this phone: only Software can run.
          return _vulkanKnown && !_vulkan && v == 'vulkan';
      }
    }
    return false;
  }
}

/// The Quick setup table for iOS. Built from the Android table (the phone-class bundles) with only
/// what differs on iOS replaced, so Android's table is never edited.
class IosCorePresets {
  IosCorePresets._();

  static String? _sig;
  static Map<String, Map<String, Map<String, String>>>? _cached;

  static Map<String, Map<String, Map<String, String>>> table(
    Map<String, Map<String, Map<String, String>>> android,
  ) {
    final sig = '${IosCoreSettings.tier}|${IosCoreSettings.jit}|${IosCoreSettings.vulkan}';
    if (_sig == sig && _cached != null) return _cached!;

    final t = <String, Map<String, Map<String, String>>>{...android};

    // PS1: Software is the default. When this iPhone has Vulkan the presets can also pick the Vulkan renderer
    // (resolution, PGXP and filters only do something there); without it there is nothing to switch.
    // PGXP costs CPU time and there is no JIT, so only Quality turns it on.
    if (IosCoreSettings.vulkan) {
      final ps1Cap = IosCoreSettings.resCap;
      String scale(int want) => '${want < ps1Cap ? want : ps1Cap}';
      t['swanstation'] = {
        'perf': {
          IosCoreSettings.rendererKey: IosCoreSettings.rendererSoftware,
          'swanstation_GPU_ResolutionScale': '1',
          'swanstation_GPU_TrueColor': 'false',
          'swanstation_GPU_PGXPEnable': 'false',
          'swanstation_GPU_TextureFilter': 'Nearest',
        },
        'balanced': {
          IosCoreSettings.rendererKey: IosCoreSettings.rendererVulkan,
          'swanstation_GPU_ResolutionScale': scale(2),
          'swanstation_GPU_TrueColor': 'true',
          'swanstation_GPU_PGXPEnable': 'false',
          'swanstation_GPU_TextureFilter': 'Nearest',
        },
        'quality': {
          IosCoreSettings.rendererKey: IosCoreSettings.rendererVulkan,
          'swanstation_GPU_ResolutionScale': scale(3),
          'swanstation_GPU_TrueColor': 'true',
          'swanstation_GPU_PGXPEnable': 'true',
          'swanstation_GPU_TextureFilter': 'JINC2',
        },
      };
    } else {
      t.remove('swanstation');
    }

    // PSP: resolution and texture scaling are limited by tier. Skip-buffer-effects and auto frameskip
    // are forced natively and no longer part of the bundle.
    final maxW = IosCoreSettings.pspMaxWidth;
    final top = maxW >= 1920 ? '1920x1088' : (maxW >= 1440 ? '1440x816' : '960x544');
    t['ppsspp'] = {
      'perf': {
        'ppsspp_internal_resolution': '480x272',
        'ppsspp_lazy_texture_caching': 'enabled',
        'ppsspp_texture_scaling_level': 'disabled',
        'ppsspp_texture_anisotropic_filtering': 'off',
        'ppsspp_texture_filtering': 'Auto',
      },
      'balanced': {
        'ppsspp_internal_resolution': '960x544',
        'ppsspp_lazy_texture_caching': 'enabled',
        'ppsspp_texture_scaling_level': 'disabled',
        'ppsspp_texture_anisotropic_filtering': '4x',
        'ppsspp_texture_filtering': 'Auto',
      },
      'quality': {
        'ppsspp_internal_resolution': top,
        'ppsspp_lazy_texture_caching': 'disabled',
        'ppsspp_texture_scaling_level': '2x',
        'ppsspp_texture_anisotropic_filtering': '8x',
        'ppsspp_texture_filtering': 'Auto max quality',
      },
    };

    // 3DS: Vulkan (MoltenVK) scales on the GPU up to the tier cap; the software renderer stays at 1.
    final cap = IosCoreSettings.resCap;
    String res(int want) => '${want < cap ? want : cap}';
    final filter = IosCoreSettings.vulkan && IosCoreSettings.tier == 'high' ? 'xBRZ' : 'none';
    t['azahar'] = {
      'perf': {
        'citra_resolution_factor': '1',
        'citra_texture_filter': 'none',
        'citra_async_shader_compilation': 'enabled',
      },
      'balanced': {
        'citra_resolution_factor': res(2),
        'citra_texture_filter': 'none',
        'citra_async_shader_compilation': 'enabled',
      },
      'quality': {
        'citra_resolution_factor': res(3),
        'citra_texture_filter': filter,
        'citra_async_shader_compilation': 'enabled',
      },
    };

    // N64: the dynamic recompiler needs JIT, which iOS only allows under a debugger.
    final mupen = android['mupen64plus'];
    if (mupen != null) {
      final cpu = IosCoreSettings.jit ? 'dynamic_recompiler' : 'cached_interpreter';
      t['mupen64plus'] = {
        for (final e in mupen.entries) e.key: {...e.value, 'mupen64plus-cpucore': cpu},
      };
    }

    _sig = sig;
    return _cached = t;
  }

  /// One-line caveat under the quick-setup buttons on iOS, or null.
  static String? note(String coreLibName) {
    final c = coreLibName.toLowerCase();
    if (c.contains('swanstation') || c.contains('duckstation')) {
      return IosCoreSettings.vulkan
          ? 'The PlayStation core runs the Software renderer by default. Pick Vulkan (MoltenVK) under '
                'Renderer to use resolution scale, PGXP and texture filter (resolution is capped at '
                '${IosCoreSettings.resCap}x on this iPhone). Applies on the next game start.'
          : 'Vulkan is not available here, so the PlayStation core runs the Software renderer and '
                'resolution, PGXP and texture filter are not offered.';
    }
    if (c.contains('azahar') || c.contains('citra')) {
      final gpu = IosCoreSettings.vulkan
          ? 'Vulkan (MoltenVK) draws the picture. Resolution is capped at ${IosCoreSettings.resCap}x on this iPhone.'
          : 'Vulkan is not available here, so 3DS runs the Software renderer at 1x.';
      final model = IosCoreSettings.startsAsNew3ds
          ? ''
          : ' Starts as Old 3DS for speed; pick New 3DS in System Model for New-3DS-only games '
                '(save states only load on the model they were made with).';
      return '$gpu$model';
    }
    if (c.contains('ppsspp')) {
      return IosCoreSettings.vulkan
          ? 'Resolution and texture scaling are capped for this iPhone. Renderer can be switched to Vulkan '
                '(MoltenVK); OpenGL ES is the default.'
          : 'Resolution and texture scaling are capped for this iPhone.';
    }
    if (c.contains('mupen64plus') && !IosCoreSettings.jit) {
      return 'Nintendo 64 uses the cached interpreter on iOS because JIT is not available.';
    }
    return null;
  }
}