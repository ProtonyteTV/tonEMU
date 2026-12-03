// lib/screens/keyboard_settings_screen.dart
import 'package:cupertino_ui/cupertino_ui.dart';
import 'package:flutter/foundation.dart' show Listenable;
import 'package:flutter/services.dart';
import 'package:material_ui/material_ui.dart';

import '../models/console_system.dart';
import '../services/keyboard_bindings.dart';
import '../services/theme_service.dart';
import '../widgets/settings_kit.dart';

/// What the "press a key" dialog answers: a key, or "clear this binding".
class KeyCapture {
  final LogicalKeyboardKey? key;
  final bool clear;
  const KeyCapture.key(LogicalKeyboardKey this.key) : clear = false;
  const KeyCapture.clear() : key = null, clear = true;
}

/// "Press a key for [title]" dialog. Esc cancels (returns null); Clear leaves the button unbound.
/// Used by this screen and by the in-game menu, so keys can be changed while playing.
Future<KeyCapture?> showKeyCapture(
  BuildContext context, {
  required String title,
}) => showCupertinoDialog<KeyCapture>(
  context: context,
  builder: (_) => _KeyCaptureDialog(title: title),
);

/// Lets the player pick a key for every button of a console and for the in-game hotkeys.
/// Only reachable on Windows / macOS (see [KeyboardBindings.supported]).
///
/// [system] picks the console (null = "all consoles", the defaults every console starts from).
/// [lockSystem] hides the console picker; the in-game menu sets it so the list is the game's.
class KeyboardSettingsScreen extends StatefulWidget {
  final ConsoleType? system;
  final bool lockSystem;
  const KeyboardSettingsScreen({
    super.key,
    this.system,
    this.lockSystem = false,
  });

  @override
  State<KeyboardSettingsScreen> createState() => _KeyboardSettingsScreenState();
}

class _SystemPick {
  final ConsoleType? type;
  const _SystemPick(this.type);
}

class _KeyboardSettingsScreenState extends State<KeyboardSettingsScreen> {
  final KeyboardBindings _kb = KeyboardBindings.instance;

  @override
  void initState() {
    super.initState();
    _kb.useSystem(widget.system, notify: false);
    _kb.load();
  }

  ConsoleSystem? _systemInfo(ConsoleType? t) {
    if (t == null) return null;
    for (final s in ConsoleSystem.allSystems) {
      if (s.type == t) return s;
    }
    return null;
  }

  String get _systemName => _systemInfo(_kb.system)?.name ?? 'All consoles';

  Future<void> _pickSystem() async {
    final pick = await showModalBottomSheet<_SystemPick>(
      context: context,
      isScrollControlled: true,
      builder: (ctx) => SafeArea(
        child: ListView(
          shrinkWrap: true,
          children: [
            ListTile(
              title: const Text('All consoles (starting point for every console)'),
              trailing: _kb.system == null ? const Icon(Icons.check) : null,
              onTap: () => Navigator.pop(ctx, const _SystemPick(null)),
            ),
            for (final s in ConsoleSystem.allSystems)
              ListTile(
                title: Text(s.name),
                trailing: _kb.system == s.type ? const Icon(Icons.check) : null,
                onTap: () => Navigator.pop(ctx, _SystemPick(s.type)),
              ),
          ],
        ),
      ),
    );
    if (pick == null || !mounted) return;
    _kb.useSystem(pick.type);
  }

  Future<void> _rebind(KeyEntry entry) async {
    final result = await showKeyCapture(context, title: entry.title);
    if (result == null || !mounted) return;
    if (result.clear) {
      await _kb.clear(entry.action);
      return;
    }
    final key = result.key;
    if (key == null) return;
    final stolen = await _kb.assign(entry.action, key);
    if (stolen != null && mounted) {
      ScaffoldMessenger.of(context)
        ..hideCurrentSnackBar()
        ..showSnackBar(
          SnackBar(
            content: Text(
              '${KeyboardBindings.describe(key)} moved from '
              '${_kb.layout.titleOf(stolen) ?? stolen.label} to ${entry.title}',
            ),
          ),
        );
    }
  }

  Future<void> _confirmReset() async {
    final ok = await showCupertinoDialog<bool>(
      context: context,
      builder: (ctx) => CupertinoAlertDialog(
        title: const Text('Reset keyboard controls?'),
        content: Text(
          _kb.system == null
              ? 'Every key of "All consoles" goes back to its default.'
              : 'Every key of $_systemName goes back to its default.',
        ),
        actions: [
          CupertinoDialogAction(
            onPressed: () => Navigator.pop(ctx, false),
            child: const Text('Cancel'),
          ),
          CupertinoDialogAction(
            isDestructiveAction: true,
            onPressed: () => Navigator.pop(ctx, true),
            child: const Text('Reset'),
          ),
        ],
      ),
    );
    if (ok == true) await _kb.resetAll();
  }

  @override
  Widget build(BuildContext context) {
    final c = XEmuColors.of(context);
    return c.dotted(
      Scaffold(
        backgroundColor: c.pageBg,
        appBar: AppBar(
          backgroundColor: c.pageBg,
          centerTitle: true,
          title: ListenableBuilder(
            listenable: _kb,
            builder: (_, __) => Text(
              _kb.system == null ? 'Keyboard Controls' : '$_systemName keys',
              style: const TextStyle(fontWeight: FontWeight.w700, fontSize: 17),
            ),
          ),
        ),
        body: ListenableBuilder(
          listenable: Listenable.merge([ThemeService.instance, _kb]),
          builder: (context, _) {
            final info = _systemInfo(_kb.system);
            final sections = _kb.layout.sections;
            return SafeArea(
              top: false,
              child: Center(
                child: ConstrainedBox(
                  constraints: const BoxConstraints(maxWidth: 680),
                  child: ListView(
                    padding: const EdgeInsets.fromLTRB(16, 0, 16, 40),
                    children: [
                      if (!widget.lockSystem)
                        SettingsGroup(
                          dividerIndent: 16,
                          footer: _kb.system == null
                              ? 'Keys set here are the starting point for every console. '
                                    'Pick a console to see only its buttons and give it its own keys.'
                              : 'Only the buttons this console really has are listed. '
                                    'Keys changed here affect ${info?.shortName ?? 'this console'} only.',
                          children: [
                            SettingsRow(
                              title: 'Console',
                              value: _systemName,
                              onTap: _pickSystem,
                            ),
                          ],
                        ),
                      for (var i = 0; i < sections.length; i++)
                        SettingsGroup(
                          title: sections[i].title,
                          dividerIndent: 16,
                          footer: i == 0
                              ? 'Click a row, then press the key you want. '
                                    'A key does one thing only: giving it to a new button '
                                    'takes it from the old one. Esc cancels.'
                              : sections[i].footer,
                          children: [
                            for (final e in sections[i].entries)
                              SettingsRow(
                                title: e.title,
                                value: _kb.labelOf(e.action),
                                subtitle: _kb.isDefault(e.action)
                                    ? null
                                    : 'Changed',
                                onTap: () => _rebind(e),
                              ),
                          ],
                        ),
                      if (info == null || info.isDualScreen)
                        SettingsGroup(
                          title: 'Mouse',
                          dividerIndent: 16,
                          children: const [
                            SettingsRow(
                              title: 'Left click = touch screen',
                              subtitle:
                                  'On DS and 3DS games, click or drag on the bottom screen '
                                  'like a finger or stylus.',
                              chevron: false,
                            ),
                          ],
                        ),
                      SettingsGroup(
                        dividerIndent: 16,
                        children: [
                          SettingsRow(
                            title: _kb.system == null
                                ? 'Reset keys to defaults'
                                : 'Reset ${info?.shortName ?? ''} keys to defaults',
                            danger: true,
                            chevron: false,
                            onTap: _confirmReset,
                          ),
                        ],
                      ),
                    ],
                  ),
                ),
              ),
            );
          },
        ),
      ),
    );
  }
}

/// "Press a key..." dialog. Esc cancels; the Clear button leaves the button unbound.
class _KeyCaptureDialog extends StatefulWidget {
  final String title;
  const _KeyCaptureDialog({required this.title});

  @override
  State<_KeyCaptureDialog> createState() => _KeyCaptureDialogState();
}

class _KeyCaptureDialogState extends State<_KeyCaptureDialog> {
  bool _done =
      false; // one answer only, even if two key events arrive back to back

  void _finish(KeyCapture? result) {
    if (_done) return;
    _done = true;
    Navigator.pop(context, result);
  }

  KeyEventResult _onKey(FocusNode node, KeyEvent event) {
    if (event is! KeyDownEvent) return KeyEventResult.handled;
    if (event.logicalKey == LogicalKeyboardKey.escape) {
      _finish(null);
    } else {
      _finish(KeyCapture.key(event.logicalKey));
    }
    return KeyEventResult.handled;
  }

  @override
  Widget build(BuildContext context) {
    return CupertinoAlertDialog(
      title: Text('Press a key for ${widget.title}'),
      content: Focus(
        autofocus: true,
        onKeyEvent: _onKey,
        child: const Padding(
          padding: EdgeInsets.only(top: 10),
          child: Text('Esc cancels'),
        ),
      ),
      actions: [
        CupertinoDialogAction(
          onPressed: () => _finish(null),
          child: const Text('Cancel'),
        ),
        CupertinoDialogAction(
          isDestructiveAction: true,
          onPressed: () => _finish(const KeyCapture.clear()),
          child: const Text('Clear'),
        ),
      ],
    );
  }
}