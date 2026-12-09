// lib/services/changelog.dart
import 'package:flutter/foundation.dart'
    show defaultTargetPlatform, TargetPlatform;

/// Which builds an entry is shown on.
enum ChangelogPlatform { android, windows, ios, all }

/// One release in the "What's new" list.
class ChangelogEntry {
  final String version;
  final String title;
  final List<String> items;

  /// Android, Windows and iOS ship separately, so each has its own history: an entry marked
  /// [ChangelogPlatform.windows] is never shown on Android or iOS and vice versa.
  final ChangelogPlatform platform;
  const ChangelogEntry(
    this.version,
    this.title,
    this.items, {
    this.platform = ChangelogPlatform.all,
  });

  bool get isForThisPlatform => switch (platform) {
    ChangelogPlatform.all => true,
    ChangelogPlatform.windows => defaultTargetPlatform == TargetPlatform.windows,
    ChangelogPlatform.android => defaultTargetPlatform == TargetPlatform.android,
    ChangelogPlatform.ios => defaultTargetPlatform == TargetPlatform.iOS,
  };
}

/// NEWEST FIRST. When you ship an update:
///  1. bump kAppVersion in about_screen.dart,
///  2. add a [ChangelogEntry] with the same version at the TOP of this list.
/// Players then see "What's new" once on the next launch. Tag an entry with `platform:` when it
/// only applies to one build (Windows and iOS each have their own "Initial release").
const List<ChangelogEntry> kChangelog = [
  // ───────────── iOS ─────────────
  ChangelogEntry('27.2', 'Fast forward, sound and renderer fixes', [
    'Fast forward now works properly with the Vulkan renderer (Nintendo 3DS, and PlayStation / PSP when set to Vulkan). The picture no longer freezes or stutters while it is on.',
    'Fast forward now keeps its sound. The audio plays faster, with a higher pitch, in time with the game, and returns to normal when you let go.',
    'Continue where you left off now works after you change the renderer (Software, OpenGL ES or Vulkan), and after a game falls back to a safer renderer because one could not start. Auto-saves and save states no longer get refused when only the renderer changed.',
    'Saves made by the previous version still load with the renderer they were made with.',
    'The fast-forward button now shows the current speed (2x, 3x, 4x), gives a light tap of haptic feedback when you use it, and remembers the speed you picked in the Playback menu for the rest of the game.',
  ], platform: ChangelogPlatform.ios),
  ChangelogEntry('27.2', 'Icon fix and fast-forward improvements', [
    'Fixed the app icon showing as a white icon instead of the real tonEMU icon.',
    'The fast-forward button now shows the current speed (2x, 3x, 4x), gives a light tap of haptic feedback when you use it, and remembers the speed you picked in the Playback menu for the rest of the game.',
  ], platform: ChangelogPlatform.android),
  ChangelogEntry('27.2', 'Vulkan, fixes and quality of life', [
    'Vulkan is now available for PlayStation, PSP and Nintendo 3DS (Settings \u2192 Renderer, then restart the game). If Vulkan cannot start on your PC, the game starts on OpenGL instead.',
    'The game now shows which renderer it really started with (Vulkan with your graphics card name, OpenGL or Software) when it starts.',
    'The screen no longer turns off or starts the screen saver while you play with a gamepad.',
    'Fast forward now keeps its sound. The audio plays faster, with a higher pitch, in time with the game, and returns to normal when you let go.',
    'Continue where you left off now works: the save state size was never reported, so resuming from the auto-save waited and never resumed, and jedTimeMachine never took a snapshot.',
    'Fixed wrong colours in some games that started right after another game.',
    'If a core crashes or shuts itself down, the game now closes cleanly instead of freezing on the last picture.',
    'Fixed a small leak when saving screenshots.',
    'The fast-forward button now shows the current speed (2x, 3x, 4x) and remembers the speed you picked in the Playback menu for the rest of the game.',
  ], platform: ChangelogPlatform.windows),
  ChangelogEntry('27.1', 'Initial release', [
    'Welcome to tonEMU for iPhone and iPad: a multi-system emulator with one game library, one set of controls and one save system.',
    '16 systems, each on its own libretro core: NES, Super Nintendo, Nintendo 64, Game Boy, Game Boy Color, Game Boy Advance, Nintendo DS, Nintendo 3DS, PlayStation, PSP, Master System, Game Gear, Genesis / Mega Drive, Saturn (experimental), Pokémon Mini and WonderSwan / Color.',
    'Play with the on-screen touch controls (edit mode, adjustable opacity and haptics) or with a Bluetooth gamepad such as Xbox, PlayStation or MFi controllers, up to two players, with optional combo hotkeys. The Home / Guide button opens the menu, and each controller keeps its player number if another one disconnects.',
    'Graphics: Nintendo 3DS runs on Vulkan (through MoltenVK) when your device supports it. PlayStation and PSP can use Vulkan too (Settings → Renderer), and the other cores draw with OpenGL ES. If a renderer cannot start, tonEMU retries the game with a safer one.',
    'JIT support is coming soon. Until then tonEMU uses safe interpreters, so Nintendo 3DS, PSP and PlayStation run slower than they will with JIT.',
    'Game Mode on iOS 18 and later gives full-screen games higher priority and steadier frame pacing.',
    'Sound follows your headphones and Bluetooth devices and comes back after calls, Siri and alarms.',
    'jedTimeMachine: snapshots every 15, 30 or 60 seconds while you play. Open the in-game menu and jump back to any recent moment.',
    'Game library with search, favorites, grid or list view, four sort modes, a Continue Playing card, Favorites / Most Played / New Additions shelves and automatic box art.',
    'Add games from the Files app or whole folders, or send them from your computer over Wi-Fi (local network only). Duplicates are skipped and nothing is ever overwritten.',
    'jedManager: see every game\'s saves, states and play time, and back up and restore saves.',
    'Save states: 60 slots with thumbnails, auto-save, undo for an accidental load, and battery saves written safely with a rolling backup copy.',
    'Cheats: a per-game cheat manager with a built-in cheat browser for every system.',
    'Per-core settings with one-tap Performance, Balanced and Quality presets.',
    'The Settings and Core Settings screens have been revamped with a clearer layout, reducing confusion and making options easier to find.',
    'DS and 3DS: premade and free-form dual-screen layouts, saved separately for portrait and landscape. Your nickname and birthday from Settings fill in the in-game profile.',
    'Screenshots can be saved straight to Photos.',
    'Adding or removing a favorite now shows a short message, and Re-download Box Art confirms that it started.',
    'Auto-pause when you leave the app or when a controller or headphones drop out. The screen stays on while you play.',
    'Optional break reminder after 30 minutes, 1 hour or 1.5 hours of play. Off by default.',
    'Games, saves, states and screenshots live in the tonEMU folder, which you can open in the Files app.',
    'Light, Dark or system themes in two styles: Classic and Dot.',
    'BIOS & System Files screen showing what each system needs. PS1 needs a BIOS file that you provide.',
    'No accounts, ads or analytics. The app goes online only for box art, cheat files and Wi-Fi transfer.',
    'Known limitations: JIT support is coming soon, so Nintendo 3DS, PSP and PlayStation are slower for now. Saturn is experimental, Sega CD isn\'t supported yet, and there is no camera or microphone input on DS / 3DS yet.',
    'tonEMU does not include any games, BIOS files or firmware. You must provide your own, dumped from hardware you own.',
  ], platform: ChangelogPlatform.ios),
  // ───────────── Windows ─────────────
  ChangelogEntry('27.1', 'Initial release', [
    'Welcome to tonEMU for Windows 10 and 11 (64-bit): a multi-system emulator with one game library, one set of controls and one save system.',
    '16 systems, each on its own libretro core: NES, Super Nintendo, Nintendo 64, Game Boy, Game Boy Color, Game Boy Advance, Nintendo DS, Nintendo 3DS, PlayStation, PSP, Master System, Game Gear, Genesis / Mega Drive, Saturn (experimental), Pokémon Mini and WonderSwan / Color. Cores are *_libretro.dll files in the cores folder next to the app.',
    'Play with the keyboard (remap every key in Settings) or with Xbox-style XInput controllers, up to four players. On DS and 3DS games the left mouse button works as the touch screen.',
    'Cores that render with OpenGL (Nintendo 64, PSP, Nintendo 3DS, PlayStation) draw on your graphics card. PPSSPP can also use its software renderer.',
    'Sound plays through your default audio device and follows it when you plug in or switch headphones.',
    'jedTimeMachine: snapshots every 15, 30 or 60 seconds while you play. Open the in-game menu and jump back to any recent moment.',
    'Game library with search, favorites, grid or list view, four sort modes, a Continue Playing card, Favorites / Most Played / New Additions shelves and automatic box art.',
    'Add games from files or whole folders, or send them from another device over Wi-Fi (local network only). Duplicates are skipped and nothing is ever overwritten.',
    'jedManager: see every game\'s saves, states and play time, and back up and restore saves.',
    'Save states: 60 slots with thumbnails, auto-save, undo for an accidental load, and battery saves written safely with a rolling backup copy.',
    'Cheats: a per-game cheat manager with a built-in cheat browser for every system.',
    'Per-core settings with one-tap Performance, Balanced and Quality presets, tuned for PCs.',
    'Optional break reminder after 30 minutes, 1 hour or 1.5 hours of play. Off by default.',
    'Games, saves, states and screenshots live in Documents\\tonEMU, which you can open in File Explorer.',
    'If an emulator core crashes, tonEMU stops the game safely instead of closing the whole app.',
    'The Settings and Core Settings screens have been revamped with a clearer layout, reducing confusion and making options easier to find.',
    'Light, Dark or system themes in two styles: Classic and Dot.',
    'BIOS & System Files screen showing what each system needs. PS1 needs a BIOS file that you provide.',
    'No accounts, ads or analytics. The app goes online only for box art, cheat files and Wi-Fi transfer.',
    'Fixed several bugs to make tonEMU more stable and reliable.',
    'Adding or removing a favorite now shows a short message, and Re-download Box Art confirms that it started.',
    'Known limitations: cores that need a Vulkan or Direct3D renderer are not supported yet, the app does not install updates itself, and Sega CD isn\'t supported yet. Saturn is experimental.',
    'tonEMU does not include any games, BIOS files or firmware. You must provide your own, dumped from hardware you own.',
  ], platform: ChangelogPlatform.windows),
  // ───────────── Android ─────────────
  ChangelogEntry('27.1', 'tonEMU is now on Windows and iOS too', [
    'tonEMU now also runs on Windows 10 and 11 (64-bit) and on iPhone and iPad. Nothing changes for you on Android; your library, saves and settings stay exactly as they are.',
    'The Settings and Core Settings screens have been revamped with a clearer layout, reducing confusion and making options easier to find.',
    'Fixed several bugs to make tonEMU more stable and reliable.',
    'Fixed the "Later" button on the update popup.',
    'Adding or removing a favorite now shows a short message, and Re-download Box Art confirms that it started.',
    'Fixed importing an older tonEMU folder replacing your current play times; they are now only replaced when you choose to overwrite, and the old copy is kept as a .bak.',
    'Files copied into the tonEMU folder from a PC or another app now show their real size in the Files app right away.',
    'Fixed the dual-screen mirror staying active after a game closed, which used battery for nothing.',
    'Importing PPSSPP.zip now stops safely on a damaged or oversized file or when storage is nearly full, instead of filling it up.',
    'Importing an older folder can no longer be started twice at the same time.',
  ], platform: ChangelogPlatform.android),
  ChangelogEntry('27.0', 'Initial release', [
    '16 systems in one app: NES, Super Nintendo, Nintendo 64, Game Boy, Game Boy Color, Game Boy Advance, Nintendo DS, Nintendo 3DS, PlayStation, PSP, Master System, Game Gear, Genesis / Mega Drive, Saturn (experimental), Pokémon Mini and WonderSwan / Color.',
    'jedTimeMachine: snapshots every 15, 30 or 60 seconds while you play. Open the in-game menu and jump back to any recent moment.',
    'Game library with search, favorites, grid or list view, four sort modes, a Continue Playing card, Favorites / Most Played / New Additions shelves and automatic box art.',
    'Add games from files or whole folders, or send them from your PC over Wi-Fi. Duplicates are skipped and nothing is ever overwritten.',
    'jedManager: see every game\'s saves, states and play time, back up and restore saves, and bring in the folder of an older tonEMU version.',
    'Save states: 60 slots with thumbnails, auto-save, undo for an accidental load, and battery saves written safely with a rolling backup copy.',
    'Cheats: a per-game cheat manager with a built-in cheat browser for every system.',
    'Per-core settings with one-tap Performance, Balanced and Quality presets.',
    'Touch controls with an edit mode, adjustable opacity and haptics, and a layout built for each console.',
    'Bluetooth and USB gamepads for up to four players, with optional combo hotkeys.',
    'PlayStation DualShock: PS1 games get an analog controller with two sticks, and tapping a stick presses L3 / R3.',
    'Auto-pause when a controller or headphones drop out, or when you leave the app.',
    'Fold and flip phone support across the whole app: half-open a Z Flip or Z Fold and tonEMU moves away from the crease. In games the picture stays above the hinge in tabletop posture. Turn it off in Settings → General → Display → Appearance → Fold & flip layout.',
    'DS and 3DS: premade and free-form dual-screen layouts, saved separately for portrait and landscape.',
    'Optional break reminder after 30 minutes, 1 hour or 1.5 hours of play. Off by default.',
    'The pause menu shows how long you have been playing this session.',
    'No storage permission needed: tonEMU keeps its files in its own folder, which you can browse from the tonEMU location in your Files app.',
    'No accounts, ads or analytics. The app goes online only for box art, cheat files and Wi-Fi transfer (local network only).',
    'Light, Dark or system themes in two styles: Classic and Dot.',
    'BIOS & System Files screen showing what each system needs. PS1 needs a BIOS file that you provide.',
    'First-run setup, an update checker with in-app download and install, and this What\'s new sheet after every update (Settings → Updates).',
    'Known limitations: Android 8.0+, arm64 and OpenGL ES 3.0 required. 3DS needs a flagship phone with 6 GB of RAM or more. Saturn is experimental, Sega CD isn\'t supported yet, and there is no camera or microphone input on DS / 3DS yet.',
    'tonEMU does not include any games, BIOS files or firmware. You must provide your own, dumped from hardware you own.',
  ], platform: ChangelogPlatform.android),
  // ChangelogEntry('26.0', 'Older release', ['...']),
];

/// The entries that belong to the platform this build runs on, newest first.
List<ChangelogEntry> visibleChangelog() =>
    kChangelog.where((e) => e.isForThisPlatform).toList();

/// Compares dotted versions numerically ("27.10" > "27.9"). Returns <0, 0, >0.
int compareVersions(String a, String b) {
  final pa = a.split('.').map((e) => int.tryParse(e) ?? 0).toList();
  final pb = b.split('.').map((e) => int.tryParse(e) ?? 0).toList();
  final n = pa.length > pb.length ? pa.length : pb.length;
  for (var i = 0; i < n; i++) {
    final x = i < pa.length ? pa[i] : 0;
    final y = i < pb.length ? pb[i] : 0;
    if (x != y) return x.compareTo(y);
  }
  return 0;
}

/// Entries newer than [lastSeen] and not newer than [current]; at most [max]. With no
/// [lastSeen] only the current release is returned.
List<ChangelogEntry> changelogSince(
  String? lastSeen,
  String current, {
  int max = 3,
}) {
  final out = <ChangelogEntry>[];
  for (final e in visibleChangelog()) {
    if (compareVersions(e.version, current) > 0) continue;
    if (lastSeen != null && compareVersions(e.version, lastSeen) <= 0) continue;
    out.add(e);
    if (lastSeen == null || out.length >= max) break;
  }
  return out;
}