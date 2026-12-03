// lib/services/keyboard_bindings.dart
import 'dart:convert';

import 'package:flutter/foundation.dart';
import 'package:flutter/services.dart';
import 'package:shared_preferences/shared_preferences.dart';

import '../models/console_system.dart';
import 'emulator_bridge.dart';

/// True on the desktop platforms that get keyboard + mouse play: Windows and macOS.
/// (The macOS native side is not written yet; everything here is plain Dart, so it works as soon
/// as that plugin answers the same method channel.)
bool get isDesktopPlatform =>
    !kIsWeb &&
    (defaultTargetPlatform == TargetPlatform.windows ||
        defaultTargetPlatform == TargetPlatform.macOS);

/// True where the native plugin runs the core itself and paints into a Flutter `Texture`
/// (Windows, macOS and iOS). Android is the only platform that uses the platform-view path.
/// Unlike [isDesktopPlatform] this is NOT about keyboard/mouse: iOS keeps its on-screen buttons.
bool get usesNativeTexture =>
    !kIsWeb &&
    (isDesktopPlatform || defaultTargetPlatform == TargetPlatform.iOS);

/// App-wide desktop hotkeys that must work on every screen, not only inside a game
/// (before, F11 / Alt+Enter did nothing on the home page, so fullscreen could not be left there).
class DesktopHotkeys {
  DesktopHotkeys._();
  static bool _installed = false;

  static void install() {
    if (_installed || !isDesktopPlatform) return;
    _installed = true;
    HardwareKeyboard.instance.addHandler(_onKey);
  }

  static bool _onKey(KeyEvent event) {
    if (event is! KeyDownEvent) return false;
    final k = event.logicalKey;
    final alt = HardwareKeyboard.instance.isAltPressed;
    if (k == LogicalKeyboardKey.f11 ||
        (alt &&
            (k == LogicalKeyboardKey.enter ||
                k == LogicalKeyboardKey.numpadEnter))) {
      EmulatorBridge.toggleFullscreen();
      return true;
    }
    return false;
  }
}

/// Everything a key can be bound to: RetroPad buttons, the two analog sticks (as eight keys),
/// then in-game hotkeys.
enum KeyAction {
  up,
  down,
  left,
  right,
  a,
  b,
  x,
  y,
  l1,
  r1,
  l2,
  r2,
  l3,
  r3,
  start,
  select,
  lsUp,
  lsDown,
  lsLeft,
  lsRight,
  rsUp,
  rsDown,
  rsLeft,
  rsRight,
  menu,
  quickSave,
  quickLoad,
  fastForward,
  nextSlot,
  screenshot,
  mute,
}

/// Sections of the "all consoles" key-binding screen.
enum KeyGroup { dpad, face, shoulders, sticks, system, hotkeys }

extension KeyGroupX on KeyGroup {
  String get title => switch (this) {
    KeyGroup.dpad => 'D-pad',
    KeyGroup.face => 'Face buttons',
    KeyGroup.shoulders => 'Shoulders & triggers',
    KeyGroup.sticks => 'Analog sticks',
    KeyGroup.system => 'Start & Select',
    KeyGroup.hotkeys => 'Hotkeys',
  };

  List<KeyAction> get actions => [
    for (final a in KeyAction.values)
      if (a.group == this) a,
  ];
}

extension KeyActionX on KeyAction {
  String get label => switch (this) {
    KeyAction.up => 'Up',
    KeyAction.down => 'Down',
    KeyAction.left => 'Left',
    KeyAction.right => 'Right',
    KeyAction.a => 'A',
    KeyAction.b => 'B',
    KeyAction.x => 'X',
    KeyAction.y => 'Y',
    KeyAction.l1 => 'L1 / L',
    KeyAction.r1 => 'R1 / R',
    KeyAction.l2 => 'L2',
    KeyAction.r2 => 'R2',
    KeyAction.l3 => 'L3 (left stick click)',
    KeyAction.r3 => 'R3 (right stick click)',
    KeyAction.start => 'Start',
    KeyAction.select => 'Select',
    KeyAction.lsUp => 'Left stick up',
    KeyAction.lsDown => 'Left stick down',
    KeyAction.lsLeft => 'Left stick left',
    KeyAction.lsRight => 'Left stick right',
    KeyAction.rsUp => 'Right stick up',
    KeyAction.rsDown => 'Right stick down',
    KeyAction.rsLeft => 'Right stick left',
    KeyAction.rsRight => 'Right stick right',
    KeyAction.menu => 'Open menu',
    KeyAction.quickSave => 'Quick save',
    KeyAction.quickLoad => 'Quick load',
    KeyAction.fastForward => 'Fast-forward',
    KeyAction.nextSlot => 'Next save slot',
    KeyAction.screenshot => 'Screenshot',
    KeyAction.mute => 'Mute',
  };

  KeyGroup get group => switch (this) {
    KeyAction.up ||
    KeyAction.down ||
    KeyAction.left ||
    KeyAction.right => KeyGroup.dpad,
    KeyAction.a || KeyAction.b || KeyAction.x || KeyAction.y => KeyGroup.face,
    KeyAction.l1 ||
    KeyAction.r1 ||
    KeyAction.l2 ||
    KeyAction.r2 ||
    KeyAction.l3 ||
    KeyAction.r3 => KeyGroup.shoulders,
    KeyAction.lsUp ||
    KeyAction.lsDown ||
    KeyAction.lsLeft ||
    KeyAction.lsRight ||
    KeyAction.rsUp ||
    KeyAction.rsDown ||
    KeyAction.rsLeft ||
    KeyAction.rsRight => KeyGroup.sticks,
    KeyAction.start || KeyAction.select => KeyGroup.system,
    _ => KeyGroup.hotkeys,
  };

  /// Android keycode the native side already understands (same ones the on-screen buttons
  /// send), or null for hotkeys and stick keys.
  int? get padCode => switch (this) {
    KeyAction.up => EmulatorBridge.keyUp,
    KeyAction.down => EmulatorBridge.keyDown,
    KeyAction.left => EmulatorBridge.keyLeft,
    KeyAction.right => EmulatorBridge.keyRight,
    KeyAction.a => EmulatorBridge.keyA,
    KeyAction.b => EmulatorBridge.keyB,
    KeyAction.x => EmulatorBridge.keyX,
    KeyAction.y => EmulatorBridge.keyY,
    KeyAction.l1 => EmulatorBridge.keyL1,
    KeyAction.r1 => EmulatorBridge.keyR1,
    KeyAction.l2 => EmulatorBridge.keyL2,
    KeyAction.r2 => EmulatorBridge.keyR2,
    KeyAction.l3 => EmulatorBridge.keyL3,
    KeyAction.r3 => EmulatorBridge.keyR3,
    KeyAction.start => EmulatorBridge.keyStart,
    KeyAction.select => EmulatorBridge.keySelect,
    _ => null,
  };

  /// Name understood by GameScreen's hotkey handler, or null for pad buttons.
  String? get hotkeyName => switch (this) {
    KeyAction.menu => 'menu',
    KeyAction.quickSave => 'quickSave',
    KeyAction.quickLoad => 'quickLoad',
    KeyAction.fastForward => 'fastForward',
    KeyAction.nextSlot => 'nextSlot',
    KeyAction.screenshot => 'screenshot',
    KeyAction.mute => 'mute',
    _ => null,
  };

  /// [EmulatorBridge.analogLeft] / [EmulatorBridge.analogRight] for stick keys, else null.
  int? get stickSource => switch (this) {
    KeyAction.lsUp ||
    KeyAction.lsDown ||
    KeyAction.lsLeft ||
    KeyAction.lsRight => EmulatorBridge.analogLeft,
    KeyAction.rsUp ||
    KeyAction.rsDown ||
    KeyAction.rsLeft ||
    KeyAction.rsRight => EmulatorBridge.analogRight,
    _ => null,
  };

  bool get isStick => stickSource != null;

  /// Which way a stick key pushes: x -1 = left, +1 = right; y -1 = up, +1 = down.
  (int, int)? get stickDir => switch (this) {
    KeyAction.lsUp || KeyAction.rsUp => (0, -1),
    KeyAction.lsDown || KeyAction.rsDown => (0, 1),
    KeyAction.lsLeft || KeyAction.rsLeft => (-1, 0),
    KeyAction.lsRight || KeyAction.rsRight => (1, 0),
    _ => null,
  };
}

// ───────────────────────── per-console key layouts ─────────────────────────

/// One bindable row: the name that console gives the button, and what it drives.
class KeyEntry {
  final String title;
  final KeyAction action;
  const KeyEntry(this.title, this.action);
}

class KeySection {
  final String title;
  final List<KeyEntry> entries;
  final String? footer;
  const KeySection(this.title, this.entries, {this.footer});

  bool get isHotkeys =>
      entries.isNotEmpty && entries.first.action.group == KeyGroup.hotkeys;
}

/// The buttons ONE console really has, in the names that console uses. A NES game never lists
/// L2 / R3, a Saturn game shows A B C X Y Z L R, an N64 game shows its C buttons, a PSP game
/// has a single stick, and so on. `forSystem(null)` is the full list (the "all consoles" screen).
class KeyLayout {
  final List<KeySection> sections;
  final Set<KeyAction> actions;

  KeyLayout._(this.sections)
    : actions = {
        for (final s in sections)
          for (final e in s.entries) e.action,
      };

  Iterable<KeyEntry> get entries => sections.expand((s) => s.entries);
  bool has(KeyAction a) => actions.contains(a);

  String? titleOf(KeyAction a) {
    for (final e in entries) {
      if (e.action == a) return e.title;
    }
    return null;
  }

  static final Map<ConsoleType?, KeyLayout> _cache = {};
  static KeyLayout forSystem(ConsoleType? t) =>
      _cache.putIfAbsent(t, () => _build(t));

  static const KeySection _dpad = KeySection('D-pad', [
    KeyEntry('Up', KeyAction.up),
    KeyEntry('Down', KeyAction.down),
    KeyEntry('Left', KeyAction.left),
    KeyEntry('Right', KeyAction.right),
  ]);

  static const KeySection _hotkeys = KeySection('Hotkeys', [
    KeyEntry('Open menu', KeyAction.menu),
    KeyEntry('Quick save', KeyAction.quickSave),
    KeyEntry('Quick load', KeyAction.quickLoad),
    KeyEntry('Fast-forward', KeyAction.fastForward),
    KeyEntry('Next save slot', KeyAction.nextSlot),
    KeyEntry('Screenshot', KeyAction.screenshot),
    KeyEntry('Mute', KeyAction.mute),
  ]);

  static const String _diagonal = 'Hold two keys for a diagonal.';

  static KeySection _sec(
    String title,
    List<(String, KeyAction)> l, {
    String? footer,
  }) => KeySection(title, [
    for (final (n, a) in l) KeyEntry(n, a),
  ], footer: footer);

  static KeySection _stick(
    String title,
    bool right, [
    List<String> names = const ['Up', 'Down', 'Left', 'Right'],
  ]) => _sec(title, [
    (names[0], right ? KeyAction.rsUp : KeyAction.lsUp),
    (names[1], right ? KeyAction.rsDown : KeyAction.lsDown),
    (names[2], right ? KeyAction.rsLeft : KeyAction.lsLeft),
    (names[3], right ? KeyAction.rsRight : KeyAction.lsRight),
  ], footer: _diagonal);

  static final KeySection _startSelect = _sec('Start & Select', [
    ('Select', KeyAction.select),
    ('Start', KeyAction.start),
  ]);

  static KeyLayout _build(ConsoleType? t) {
    if (t == null) {
      KeySection group(KeyGroup g) => KeySection(g.title, [
        for (final a in g.actions) KeyEntry(a.label, a),
      ], footer: g == KeyGroup.sticks ? _diagonal : null);
      return KeyLayout._([
        group(KeyGroup.dpad),
        group(KeyGroup.face),
        group(KeyGroup.shoulders),
        group(KeyGroup.sticks),
        group(KeyGroup.system),
        group(KeyGroup.hotkeys),
      ]);
    }

    const ab = [('A', KeyAction.a), ('B', KeyAction.b)];
    const abxy = [
      ('A', KeyAction.a),
      ('B', KeyAction.b),
      ('X', KeyAction.x),
      ('Y', KeyAction.y),
    ];
    const lr = [('L', KeyAction.l1), ('R', KeyAction.r1)];
    const psFace = [
      ('Cross', KeyAction.b),
      ('Circle', KeyAction.a),
      ('Square', KeyAction.y),
      ('Triangle', KeyAction.x),
    ];

    final List<KeySection> body;
    switch (t) {
      case ConsoleType.nes:
      case ConsoleType.gb:
      case ConsoleType.gbc:
        body = [_dpad, _sec('Buttons', ab), _startSelect];
      case ConsoleType.gba:
        body = [
          _dpad,
          _sec('Buttons', ab),
          _sec('Shoulders', lr),
          _startSelect,
        ];
      case ConsoleType.snes:
        body = [
          _dpad,
          _sec('Buttons', abxy),
          _sec('Shoulders', lr),
          _startSelect,
        ];
      case ConsoleType.nds:
        body = [
          _dpad,
          _sec('Buttons', abxy),
          _sec('Shoulders', lr),
          _startSelect,
        ];
      case ConsoleType.ps1:
        body = [
          _dpad,
          _sec('Buttons', psFace),
          _sec('Shoulders & triggers', [
            ('L1', KeyAction.l1),
            ('R1', KeyAction.r1),
            ('L2', KeyAction.l2),
            ('R2', KeyAction.r2),
            ('L3 (press left stick)', KeyAction.l3),
            ('R3 (press right stick)', KeyAction.r3),
          ]),
          _stick('Left stick', false),
          _stick('Right stick (DualShock)', true),
          _startSelect,
        ];
      case ConsoleType.psp:
        body = [
          _dpad,
          _sec('Buttons', psFace),
          _sec('Shoulders', lr),
          _stick('Analog stick', false),
          _startSelect,
        ];
      case ConsoleType.n3ds:
        body = [
          _dpad,
          _sec('Buttons', abxy),
          _sec('Shoulders', [
            ('L', KeyAction.l1),
            ('R', KeyAction.r1),
            ('ZL (New 3DS)', KeyAction.l2),
            ('ZR (New 3DS)', KeyAction.r2),
          ]),
          _stick('Circle Pad', false),
          _stick('C-Stick (New 3DS)', true),
          _startSelect,
        ];
      case ConsoleType.n64:
        // N64 A = RetroPad B, N64 B = RetroPad Y, Z = L2; C buttons are the right stick.
        body = [
          _dpad,
          _sec('Buttons', [
            ('A', KeyAction.b),
            ('B', KeyAction.y),
            ('Z', KeyAction.l2),
            ('L', KeyAction.l1),
            ('R', KeyAction.r1),
          ]),
          _stick('Control stick', false),
          _stick('C buttons', true, const [
            'C-Up',
            'C-Down',
            'C-Left',
            'C-Right',
          ]),
          _sec('Start', [('Start', KeyAction.start)]),
        ];
      case ConsoleType.sms:
        body = [
          _dpad,
          _sec('Buttons', [('1', KeyAction.b), ('2', KeyAction.a)]),
          _sec('Pause', [('Pause', KeyAction.start)]),
        ];
      case ConsoleType.gg:
        body = [
          _dpad,
          _sec('Buttons', [('1', KeyAction.b), ('2', KeyAction.a)]),
          _sec('Start', [('Start', KeyAction.start)]),
        ];
      case ConsoleType.genesis:
        // BlastEm: A B C = RetroPad Y B A, X Y Z = L X R, Mode = Select.
        body = [
          _dpad,
          _sec('Buttons', [
            ('A', KeyAction.y),
            ('B', KeyAction.b),
            ('C', KeyAction.a),
            ('X', KeyAction.l1),
            ('Y', KeyAction.x),
            ('Z', KeyAction.r1),
          ]),
          _sec('Start & Mode', [
            ('Mode', KeyAction.select),
            ('Start', KeyAction.start),
          ]),
        ];
      case ConsoleType.saturn:
        // Yabause: A = B, B = A, C = R1, X = Y, Y = X, Z = L1, L = L2, R = R2.
        body = [
          _dpad,
          _sec('Buttons', [
            ('A', KeyAction.b),
            ('B', KeyAction.a),
            ('C', KeyAction.r1),
            ('X', KeyAction.y),
            ('Y', KeyAction.x),
            ('Z', KeyAction.l1),
          ]),
          _sec('Triggers', [('L', KeyAction.l2), ('R', KeyAction.r2)]),
          _sec('Start', [('Start', KeyAction.start)]),
        ];
      case ConsoleType.pokemini:
        body = [
          _dpad,
          _sec('Buttons', [
            ('A', KeyAction.a),
            ('B', KeyAction.b),
            ('C', KeyAction.r1),
            ('Shake', KeyAction.l1),
          ]),
          _sec('Power', [('Power', KeyAction.select)]),
        ];
      case ConsoleType.wonderswan:
        body = [
          _dpad,
          _sec('Buttons', ab),
          _sec('Start & Rotate', [
            ('Rotate screen', KeyAction.select),
            ('Start', KeyAction.start),
          ]),
        ];
    }
    return KeyLayout._([...body, _hotkeys]);
  }
}

// ───────────────────────── the key map ─────────────────────────

/// The player's key map (Windows / macOS only). One key does one thing: giving a key to a new
/// action takes it away from the old one.
///
/// Keys are kept per console. Layers, lowest first:
///   built-in defaults of that console  <  the "all consoles" edits  <  edits made for that console.
/// Only differences are stored, so a future change of the defaults still reaches everyone who
/// never touched that key. [useSystem] picks the console in play (or null = the "all consoles"
/// screen); only the buttons that console really has (see [KeyLayout]) are listened to.
class KeyboardBindings extends ChangeNotifier {
  KeyboardBindings._() {
    _rebuild();
  }
  static final KeyboardBindings instance = KeyboardBindings._();

  /// Whether this platform has keyboard mapping at all. The settings row and the in-game key
  /// handler are only created when this is true.
  static bool get supported => isDesktopPlatform;

  static const String _prefsKeyV1 = 'kb_bindings_v1'; // old: one global map
  static const String _prefsKey = 'kb_bindings_v2'; // {"all": {...}, "n64": {...}}
  static const String _allId = 'all';

  /// RetroArch-style layout, so it feels familiar. The analog sticks sit on I J K L (left) and
  /// T F G H (right).
  static final Map<KeyAction, LogicalKeyboardKey> defaults = {
    KeyAction.up: LogicalKeyboardKey.arrowUp,
    KeyAction.down: LogicalKeyboardKey.arrowDown,
    KeyAction.left: LogicalKeyboardKey.arrowLeft,
    KeyAction.right: LogicalKeyboardKey.arrowRight,
    KeyAction.a: LogicalKeyboardKey.keyX,
    KeyAction.b: LogicalKeyboardKey.keyZ,
    KeyAction.x: LogicalKeyboardKey.keyS,
    KeyAction.y: LogicalKeyboardKey.keyA,
    KeyAction.l1: LogicalKeyboardKey.keyQ,
    KeyAction.r1: LogicalKeyboardKey.keyW,
    KeyAction.l2: LogicalKeyboardKey.keyE,
    KeyAction.r2: LogicalKeyboardKey.keyR,
    KeyAction.l3: LogicalKeyboardKey.keyC,
    KeyAction.r3: LogicalKeyboardKey.keyV,
    KeyAction.start: LogicalKeyboardKey.enter,
    KeyAction.select: LogicalKeyboardKey.shiftRight,
    KeyAction.lsUp: LogicalKeyboardKey.keyI,
    KeyAction.lsDown: LogicalKeyboardKey.keyK,
    KeyAction.lsLeft: LogicalKeyboardKey.keyJ,
    KeyAction.lsRight: LogicalKeyboardKey.keyL,
    KeyAction.rsUp: LogicalKeyboardKey.keyT,
    KeyAction.rsDown: LogicalKeyboardKey.keyG,
    KeyAction.rsLeft: LogicalKeyboardKey.keyF,
    KeyAction.rsRight: LogicalKeyboardKey.keyH,
    KeyAction.menu: LogicalKeyboardKey.escape,
    KeyAction.quickSave: LogicalKeyboardKey.f5,
    KeyAction.quickLoad: LogicalKeyboardKey.f9,
    KeyAction.fastForward: LogicalKeyboardKey.space,
    KeyAction.nextSlot: LogicalKeyboardKey.f6,
    KeyAction.screenshot: LogicalKeyboardKey.f12,
    KeyAction.mute: LogicalKeyboardKey.keyM,
  };

  /// Built-in defaults of one console. The N64 is played with its stick, so there the arrow keys
  /// drive the control stick and the D-pad moves to I J K L.
  static Map<KeyAction, LogicalKeyboardKey> defaultsFor(ConsoleType? t) {
    if (t != ConsoleType.n64) return defaults;
    return {
      ...defaults,
      KeyAction.up: LogicalKeyboardKey.keyI,
      KeyAction.down: LogicalKeyboardKey.keyK,
      KeyAction.left: LogicalKeyboardKey.keyJ,
      KeyAction.right: LogicalKeyboardKey.keyL,
      KeyAction.lsUp: LogicalKeyboardKey.arrowUp,
      KeyAction.lsDown: LogicalKeyboardKey.arrowDown,
      KeyAction.lsLeft: LogicalKeyboardKey.arrowLeft,
      KeyAction.lsRight: LogicalKeyboardKey.arrowRight,
    };
  }

  // profile id ('all' or ConsoleType.name) -> action name -> keyId (-1 = deliberately unbound).
  final Map<String, Map<String, int>> _overrides = {};

  ConsoleType? _system;
  KeyLayout _layout = KeyLayout.forSystem(null);
  final Map<KeyAction, int?> _keys = {}; // effective key of every action, active console
  final Map<int, KeyAction> _byKey = {}; // only actions this console has
  bool _loaded = false;
  bool get loaded => _loaded;

  /// The console the map is for (null = "all consoles").
  ConsoleType? get system => _system;

  /// Buttons that console has (what the settings and the in-game menu list).
  KeyLayout get layout => _layout;

  String get _profileId => _system?.name ?? _allId;

  /// Switches the map to [t] (null = "all consoles"). Only the buttons of that console react.
  void useSystem(ConsoleType? t, {bool notify = true}) {
    if (t == _system) return;
    _system = t;
    _rebuild();
    if (notify) notifyListeners();
  }

  /// What every action is bound to for [sys] BEFORE that console's own edits.
  Map<KeyAction, int?> _below(ConsoleType? sys) {
    final base = defaultsFor(sys);
    final out = <KeyAction, int?>{};
    for (final a in KeyAction.values) {
      int? id = base[a]?.keyId;
      if (sys != null) {
        final o = _overrides[_allId]?[a.name];
        if (o != null) id = o < 0 ? null : o;
      }
      out[a] = id;
    }
    return out;
  }

  void _rebuild() {
    _layout = KeyLayout.forSystem(_system);
    _keys
      ..clear()
      ..addAll(_below(_system));
    final mine = _overrides[_profileId];
    if (mine != null) {
      for (final a in KeyAction.values) {
        final o = mine[a.name];
        if (o != null) _keys[a] = o < 0 ? null : o;
      }
    }
    // One key, one button: if layers left a key on two of this console's buttons, the first
    // one in the list keeps it.
    _byKey.clear();
    for (final e in _layout.entries) {
      final id = _keys[e.action];
      if (id == null) continue;
      if (_byKey.containsKey(id)) {
        _keys[e.action] = null;
      } else {
        _byKey[id] = e.action;
      }
    }
  }

  /// Drops edits that equal the layer below, so nothing useless is stored.
  void _prune() {
    final mine = _overrides[_profileId];
    if (mine == null) return;
    final below = _below(_system);
    mine.removeWhere((name, v) {
      final a = KeyAction.values.where((x) => x.name == name);
      if (a.isEmpty) return true;
      return (v < 0 ? null : v) == below[a.first];
    });
    if (mine.isEmpty) _overrides.remove(_profileId);
  }

  Map<String, int> _mine() => _overrides.putIfAbsent(_profileId, () => {});

  /// Reads the saved map. Safe to call again; unknown or damaged data falls back to defaults.
  Future<void> load() async {
    _overrides.clear();
    try {
      final p = await SharedPreferences.getInstance();
      final raw = p.getString(_prefsKey);
      if (raw != null && raw.isNotEmpty) {
        final data = jsonDecode(raw);
        if (data is Map) {
          data.forEach((id, m) {
            if (id is String && m is Map) {
              final out = <String, int>{};
              m.forEach((k, v) {
                if (k is String && v is int) out[k] = v;
              });
              if (out.isNotEmpty) _overrides[id] = out;
            }
          });
        }
      } else {
        // Older versions saved one global map: it becomes the "all consoles" layer.
        final old = p.getString(_prefsKeyV1);
        if (old != null && old.isNotEmpty) {
          final data = jsonDecode(old);
          if (data is Map) {
            final out = <String, int>{};
            data.forEach((k, v) {
              if (k is String && v is int) out[k] = v;
            });
            if (out.isNotEmpty) _overrides[_allId] = out;
          }
        }
      }
    } catch (_) {
      _overrides.clear();
    }
    _rebuild();
    _loaded = true;
    notifyListeners();
  }

  Future<void> _save() async {
    try {
      final p = await SharedPreferences.getInstance();
      final out = <String, Map<String, int>>{
        for (final e in _overrides.entries)
          if (e.value.isNotEmpty) e.key: e.value,
      };
      if (out.isEmpty) {
        await p.remove(_prefsKey);
      } else {
        await p.setString(_prefsKey, jsonEncode(out));
      }
      await p.remove(_prefsKeyV1); // migrated into v2 on the first save
    } catch (_) {
      // Not being able to save must never break playing.
    }
  }

  /// What is bound to [key] for the console in play, or null.
  KeyAction? actionFor(LogicalKeyboardKey key) => _byKey[key.keyId];

  /// Text for the key bound to [a] ("Not set" when empty).
  String labelOf(KeyAction a) {
    final id = _keys[a];
    return id == null ? 'Not set' : describe(LogicalKeyboardKey(id));
  }

  /// True while [a] still has the key it would get without the player's edits.
  bool isDefault(KeyAction a) => _overrides[_profileId]?.containsKey(a.name) != true;

  /// True when the player changed anything for the console in play.
  bool get hasEdits => (_overrides[_profileId]?.isNotEmpty ?? false);

  /// Binds [key] to [a]. If another button of this console had that key it loses it, and is
  /// returned so the screen can tell the player.
  Future<KeyAction?> assign(KeyAction a, LogicalKeyboardKey key) async {
    final id = key.keyId;
    final previous = _byKey[id];
    final stolenFrom = (previous != null && previous != a) ? previous : null;
    final mine = _mine();
    if (stolenFrom != null) mine[stolenFrom.name] = -1;
    mine[a.name] = id;
    _prune();
    _rebuild();
    notifyListeners();
    await _save();
    return stolenFrom;
  }

  Future<void> clear(KeyAction a) async {
    _mine()[a.name] = -1;
    _prune();
    _rebuild();
    notifyListeners();
    await _save();
  }

  /// Puts every key of the console in play (or of "all consoles") back to its default.
  Future<void> resetAll() async {
    _overrides.remove(_profileId);
    _rebuild();
    notifyListeners();
    await _save();
  }

  /// Readable name for a key: "Arrow Up", "Enter", "F5", "Space", "A"...
  static String describe(LogicalKeyboardKey k) {
    if (k == LogicalKeyboardKey.space) return 'Space';
    final label = k.keyLabel.trim();
    if (label.isEmpty) return 'Key ${k.keyId.toRadixString(16).toUpperCase()}';
    return label.length == 1 ? label.toUpperCase() : label;
  }
}