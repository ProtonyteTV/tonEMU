// lib/services/device_profile.dart
import 'package:flutter/foundation.dart'
    show defaultTargetPlatform, TargetPlatform;

import 'emulator_bridge.dart';

/// How well a phone should run a system, from the minimum / recommended figures tonEMU publishes.
enum DeviceFit { good, limited, unlikely }

/// Speed class of the phone, used to pick a sensible default preset.
enum DeviceTier { low, mid, high }

/// How strong the graphics chip is (Adreno / Mali / PowerVR on Android, NVIDIA / AMD / Intel on
/// Windows). RAM and core count alone say little about 3D speed: an 8 GB phone with a budget
/// Mali, or a 16 GB laptop with only Intel UHD graphics, must not get the Quality preset.
enum GpuClass { weak, mid, strong }

/// Typed view of what the native side reports about the phone (model, chipset, RAM, 64-bit...).
/// Fields the phone cannot report are simply missing, and every getter has a safe default, so the
/// UI never has to check for null. Mirrors DeviceInfo.java (same keys, same thresholds).
class DeviceProfile {
  const DeviceProfile._(this._m);

  final Map<String, String> _m;

  /// Null when the native side could not provide any information.
  static Future<DeviceProfile?> load() async {
    final m = await EmulatorBridge.getDeviceInfo();
    return m == null ? null : DeviceProfile._(m);
  }

  /// For tests and previews.
  factory DeviceProfile.fromMap(Map<String, String> m) => DeviceProfile._(m);

  String get model => _m['model'] ?? 'Unknown device';
  String get cpu => _m['cpu'] ?? 'Unknown';
  String? get gpu => _m['gpu'];
  String get android => _m['android'] ?? '';
  int get cores => int.tryParse(_m['cores'] ?? '') ?? 0;
  int get maxMhz => int.tryParse(_m['maxMhz'] ?? '') ?? 0;

  /// Total RAM in MB as Android reports it (about 85% of the marketed size); 0 if unknown.
  int get ramMb => int.tryParse(_m['ramMb'] ?? '') ?? 0;

  bool get is64Bit => _m['is64'] == 'true';

  DeviceTier get tier => switch (_m['tier']) {
    'low' => DeviceTier.low,
    'high' => DeviceTier.high,
    _ => DeviceTier.mid,
  };

  bool get isDesktop =>
      defaultTargetPlatform == TargetPlatform.windows ||
      defaultTargetPlatform == TargetPlatform.macOS;

  /// Best-effort class of the GPU from its name; unknown names count as [GpuClass.mid] so a
  /// chip this list has never heard of is neither promoted nor punished.
  GpuClass get gpuClass => isDesktop ? _desktopGpu(gpu) : _mobileGpu(gpu);

  static GpuClass _mobileGpu(String? name) {
    final s = (name ?? '').toLowerCase();
    if (s.isEmpty) return GpuClass.mid;
    // iOS reports "Apple GPU": every iPhone that can run tonEMU is at least as fast as a flagship Adreno.
    if (s.contains('apple')) return GpuClass.strong;
    if (s.contains('immortalis') || s.contains('xclipse')) return GpuClass.strong;
    if (s.contains('powervr')) return GpuClass.weak;
    final adreno = RegExp(r'adreno[^0-9]*(\d{3})').firstMatch(s);
    if (adreno != null) {
      final n = int.parse(adreno.group(1)!);
      if (n >= 640) return GpuClass.strong; // 640 / 650 / 660 / 7xx / 8xx
      if (n >= 618) return GpuClass.mid; // 618 .. 635
      return GpuClass.weak; // 5xx, 610, 612, 613, 616
    }
    final mali = RegExp(r'mali-?g(\d+)').firstMatch(s);
    if (mali != null) {
      final n = int.parse(mali.group(1)!);
      if (n >= 100) {
        // Valhall 2nd gen / 5th gen: G310 < G510 < G610 < G710 / G715 / G720 / G925.
        return n >= 710 ? GpuClass.strong : (n >= 510 ? GpuClass.mid : GpuClass.weak);
      }
      // Bifrost / Valhall 1st gen: G31 / G51 / G52 / G57 are budget parts, G78 is a flagship.
      return n >= 78 ? GpuClass.strong : (n >= 68 ? GpuClass.mid : GpuClass.weak);
    }
    if (s.contains('mali-t') || s.contains('mali-4')) return GpuClass.weak;
    return GpuClass.mid;
  }

  static GpuClass _desktopGpu(String? name) {
    final s = (name ?? '').toLowerCase();
    if (s.isEmpty) return GpuClass.mid;
    // No real driver (remote desktop, VM, "Microsoft Basic Render Driver"): OpenGL is software.
    if (s.contains('basic render') ||
        s.contains('basic display') ||
        s.contains('vmware') ||
        s.contains('virtualbox') ||
        s.contains('parallels') ||
        s.contains('hyper-v')) {
      return GpuClass.weak;
    }
    if (s.contains('nvidia') || s.contains('geforce') || s.contains('quadro')) {
      // MX parts and the old GT 6xx / 7xx / 10xx cards are barely faster than an iGPU.
      if (s.contains(' mx') || RegExp(r'\bgt\s?(6|7|10)\d').hasMatch(s)) {
        return GpuClass.mid;
      }
      return GpuClass.strong;
    }
    if (s.contains('radeon')) {
      if (s.contains(' rx') || s.contains('radeon pro w') || s.contains('vii')) {
        return GpuClass.strong;
      }
      return GpuClass.mid; // "AMD Radeon(TM) Graphics", 680M / 780M and other Ryzen iGPUs
    }
    if (s.contains('intel')) {
      if (s.contains('arc')) return GpuClass.strong;
      if (s.contains('iris xe')) return GpuClass.mid;
      return GpuClass.weak; // UHD / HD Graphics / Iris Plus
    }
    return GpuClass.mid;
  }

  /// Speed class used for the preset suggestion: the RAM / core tier from the native side, capped
  /// by the GPU. A weak GPU means Performance, a mid GPU (phones: Adreno 6xx, PCs: integrated
  /// graphics) means at most Balanced.
  DeviceTier get suggestedTier {
    switch (gpuClass) {
      case GpuClass.weak:
        return DeviceTier.low;
      case GpuClass.mid:
        return tier == DeviceTier.high ? DeviceTier.mid : tier;
      case GpuClass.strong:
        return tier;
    }
  }

  /// The quick-setup preset id ("perf" / "balanced" / "quality", the ids in CorePresets) that
  /// suits this device. Used to put a "Suggested" tag on one of the buttons.
  String get recommendedPreset => switch (suggestedTier) {
    DeviceTier.low => 'perf',
    DeviceTier.mid => 'balanced',
    DeviceTier.high => 'quality',
  };

  /// RAM as a short label such as "5.6 GB", or '' when unknown.
  String get ramLabel =>
      ramMb <= 0 ? '' : '${(ramMb / 1024).toStringAsFixed(1)} GB';

  /// [system] is one of: 8bit16bit (NES, SNES, GB, GBC, GBA, Master System, Game Gear, Genesis),
  /// nds, ps1, n64, saturn, psp, 3ds. Unknown systems and unknown RAM count as good, so the
  /// app never scares anyone without a reason.
  DeviceFit compatibility(String system) {
    final double minGb;
    final double recGb;
    switch (system) {
      case '8bit16bit':
        minGb = 2;
        recGb = 2;
      case 'nds':
      case 'ps1':
        minGb = 3;
        recGb = 4;
      case 'n64':
      case 'saturn':
      case 'psp':
        minGb = 4;
        recGb = 6;
      case '3ds':
        if (!is64Bit) return DeviceFit.unlikely; // the 3DS core is arm64 only
        minGb = 6;
        recGb = 8;
      default:
        return DeviceFit.good;
    }
    if (ramMb <= 0) return DeviceFit.good;
    // Reported RAM is ~85% of the marketed size, so scale the limits the same way.
    if (ramMb >= recGb * 1024 * 0.85) return DeviceFit.good;
    if (ramMb >= minGb * 1024 * 0.85) return DeviceFit.limited;
    return DeviceFit.unlikely;
  }
}