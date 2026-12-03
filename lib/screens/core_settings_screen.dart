// lib/screens/core_settings_screen.dart
import 'dart:async';

import 'package:cupertino_ui/cupertino_ui.dart';
import 'package:material_ui/material_ui.dart';

import '../services/core_catalog.dart';
import '../services/core_hints.dart';
import '../services/core_presets.dart';
import '../services/core_settings.dart';
import '../services/device_profile.dart';
import '../services/emulator_bridge.dart';
import '../services/theme_service.dart';

/// "ppsspp_lazy_texture_caching" -> "Lazy texture caching". Cores that ship readable labels are
/// left alone; only raw option keys used as labels get cleaned up.
String _prettyLabel(String label) {
  var t = label.trim();
  if (t.isEmpty || t.contains(' ') || !(t.contains('_') || t.contains('-'))) {
    return t;
  }
  final parts = t.split(RegExp(r'[_\-]')).where((e) => e.isNotEmpty).toList();
  if (parts.length > 2) parts.removeAt(0); // drop the core prefix (ppsspp_, melonds_, ...)
  t = parts.join(' ');
  return t.isEmpty ? label : t[0].toUpperCase() + t.substring(1);
}

/// "enabled" -> "Enabled", "high_quality" -> "High quality". Only the text shown on screen; the value that
/// is saved and sent to the core is never changed. Anything with capitals or digits is left alone.
String _prettyValue(String v) {
  if (v.isEmpty || !RegExp(r'^[a-z_]+$').hasMatch(v)) return v;
  final t = v.replaceAll('_', ' ');
  return t[0].toUpperCase() + t.substring(1);
}

/// Options with exactly two values that mean on / off are shown as a switch, not a picker.
({String on, String off})? _asToggle(CoreOption o) {
  if (o.values.length != 2) return null;
  const onWords = {'enabled', 'on', 'true', 'yes'};
  const offWords = {'disabled', 'off', 'false', 'no'};
  String? on, off;
  for (final v in o.values) {
    final l = v.trim().toLowerCase();
    if (onWords.contains(l)) on = v;
    if (offWords.contains(l)) off = v;
  }
  return on != null && off != null ? (on: on, off: off) : null;
}

/// Edit every option of one emulator core with full Light & Dark mode support.
class CoreSettingsScreen extends StatefulWidget {
  final String coreLibName;
  final bool live;

  const CoreSettingsScreen({
    super.key,
    required this.coreLibName,
    this.live = false,
  });

  @override
  State<CoreSettingsScreen> createState() => _CoreSettingsScreenState();
}

class _CoreSettingsScreenState extends State<CoreSettingsScreen> {
  List<CoreOption> _options = [];
  Map<String, String> _overrides = {};
  AppliedPreset? _appliedPreset;
  String? _suggestedPreset; // from this device's RAM / CPU / GPU (see DeviceProfile)
  String _query = '';
  bool _advanced = false; // false: only options with a plain-English hint (or changed); true: everything
  final ValueNotifier<int> _tick = ValueNotifier(0); // lets pushed category pages rebuild with this state

  @override
  void setState(VoidCallback fn) {
    super.setState(fn);
    _tick.value++;
  }
  OptionCategory? _category;
  bool _loading = true;
  bool _fromCatalog = false;
  final TextEditingController _searchCtrl = TextEditingController();
  Timer? _searchDebounce;

  /// Category of each option, worked out once. CorePresets.categoryOf is keyword matching, and
  /// the list used to repeat it for every option, for every category, on every rebuild.
  final Map<String, OptionCategory> _catCache = {};
  OptionCategory _catOf(CoreOption o) =>
      _catCache.putIfAbsent(o.key, () => CorePresets.categoryOf(o));

  @override
  void initState() {
    super.initState();
    _load();
    DeviceProfile.load().then((d) {
      if (mounted && d != null) setState(() => _suggestedPreset = d.recommendedPreset);
    });
  }

  @override
  void dispose() {
    _searchDebounce?.cancel();
    _searchCtrl.dispose();
    _tick.dispose();
    super.dispose();
  }

  Future<void> _load() async {
    final overrides = await CoreSettings.loadOverrides(widget.coreLibName);
    var options = <CoreOption>[];
    if (widget.live) {
      options = await EmulatorBridge.getCoreOptions();
      if (options.isNotEmpty) {
        await CoreSettings.saveSchema(widget.coreLibName, options);
      }
    }
    if (options.isEmpty) {
      options = await CoreSettings.loadSchema(widget.coreLibName);
    }
    var fromCatalog = false;
    if (options.isEmpty) {
      options = CoreCatalog.forCore(widget.coreLibName);
      fromCatalog = true;
    }
    options.removeWhere((o) => o.isIneffective);
    // Hide values that crash cores / exhaust GPU memory and mark restart-only options.
    options = [
      for (final o in options) CoreSettings.safeOption(o, live: widget.live),
    ];
    // Drop saved values that are empty or unsafe (older builds allowed them and they would
    // crash the core again on every launch).
    for (final k in [
      for (final e in overrides.entries)
        if (e.value.trim().isEmpty ||
            CoreSettings.isBlockedValue(e.key, e.value))
          e.key,
    ]) {
      overrides.remove(k);
      await CoreSettings.clearOverride(widget.coreLibName, k);
    }
    final renderer = CoreSettings.rendererOption(widget.coreLibName);
    if (renderer != null) {
      options.removeWhere((o) => o.key == renderer.key);
      options.add(renderer);
    }
    options.sort((a, b) {
      final ha = CoreHints.of(a) == null ? 1 : 0, hb = CoreHints.of(b) == null ? 1 : 0;
      if (ha != hb) return ha - hb; // explained options first
      return _prettyLabel(a.label).toLowerCase().compareTo(
        _prettyLabel(b.label).toLowerCase(),
      );
    });
    final applied = await CorePresets.loadApplied(widget.coreLibName);
    if (!mounted) return;
    setState(() {
      _appliedPreset = applied;
      _overrides = overrides;
      _options = options;
      _fromCatalog = fromCatalog;
      _loading = false;
    });
  }

  /// The option's real default. The first listed value is only a guess (it is wrong for e.g.
  /// Yabause frameskip / threads and Mupen64 screen size), so known defaults win.
  String _default(CoreOption o) {
    final known = CoreCatalog.defaultFor(o.key);
    if (known != null && (o.values.isEmpty || o.values.contains(known))) {
      return known;
    }
    return o.values.isNotEmpty ? o.values.first : o.current;
  }

  /// Updates the value shown for options after a reset. Without this the row kept showing the
  /// value the game had when the screen opened, as if "Reset" had done nothing.
  void _setCurrent(Map<String, String> vals) {
    _options = [
      for (final o in _options)
        vals.containsKey(o.key)
            ? CoreOption(
                key: o.key,
                current: vals[o.key]!,
                label: o.label,
                values: o.values,
              )
            : o,
    ];
  }

  Set<String> get _activePresets => CorePresets.activeLevels(
    widget.coreLibName,
    _overrides,
    applied: _appliedPreset,
  );

  String _shown(CoreOption o) =>
      _overrides[o.key] ?? (o.current.isEmpty ? _default(o) : o.current);

  /// Common options: the ones that come with a plain-English hint, plus anything you changed.
  bool _isEssential(CoreOption o) =>
      _overrides.containsKey(o.key) || CoreHints.of(o) != null;

  /// Plain-language status under the "Quick setup" title.
  String get _presetStatus {
    final active = [
      for (final p in CorePresets.presets)
        if (_activePresets.contains(p.id)) p.label,
    ];
    if (active.isNotEmpty) return 'Using the ${active.join(' + ')} preset';
    if (_overrides.isEmpty) return 'Using the core\'s default settings';
    final n = _overrides.length;
    return 'Custom: $n option${n == 1 ? '' : 's'} changed';
  }

  /// "Suggested for this device: Balanced", or null when nothing is suggested / it is already active.
  String? get _suggestionLine {
    final id = _suggestedPreset;
    if (id == null || _activePresets.contains(id)) return null;
    for (final p in CorePresets.presets) {
      if (p.id == id) return 'Suggested for this device: ${p.label}';
    }
    return null;
  }

  Widget _restartPill(XEmuColors c) => Container(
    margin: const EdgeInsets.only(left: 8),
    padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 2),
    decoration: BoxDecoration(
      color: c.secondaryFill,
      borderRadius: BorderRadius.circular(6),
    ),
    child: Row(
      mainAxisSize: MainAxisSize.min,
      children: [
        Icon(CupertinoIcons.arrow_clockwise, size: 10.5, color: c.secondaryText),
        const SizedBox(width: 3),
        Text(
          'Restart needed',
          style: TextStyle(fontSize: 10.5, color: c.secondaryText),
        ),
      ],
    ),
  );

  /// Small "Reset to <default>" link under a changed option. Replaces the bare undo icon, which
  /// also pushed the "tap to edit" chevron out of the row.
  Widget _resetLink(CoreOption o, XEmuColors c) => Padding(
    padding: const EdgeInsets.only(top: 2),
    child: GestureDetector(
      behavior: HitTestBehavior.opaque,
      onTap: () => _reset(o),
      child: Padding(
        padding: const EdgeInsets.symmetric(vertical: 4),
        child: Row(
          mainAxisSize: MainAxisSize.min,
          children: [
            Icon(CupertinoIcons.arrow_uturn_left, size: 12, color: c.accent),
            const SizedBox(width: 4),
            Flexible(
              child: Text(
                'Reset to ${_prettyValue(_default(o))}',
                maxLines: 1,
                overflow: TextOverflow.ellipsis,
                style: TextStyle(
                  fontSize: 12,
                  fontWeight: FontWeight.w600,
                  color: c.accent,
                ),
              ),
            ),
          ],
        ),
      ),
    ),
  );

  /// True while a live change is being sent to the core: extra taps are ignored so changes can
  /// never pile up on a core that is still rebuilding its renderer.
  bool _applying = false;

  void _note(String msg) {
    if (!mounted) return;
    ScaffoldMessenger.of(context)
      ..hideCurrentSnackBar()
      ..showSnackBar(
        SnackBar(
          content: Text(msg),
          duration: const Duration(milliseconds: 2200),
        ),
      );
  }

  /// Sends [changes] to the running core in ONE call. Options that can't change mid-game are
  /// only saved. Returns a short message for the user, or null when everything applied now.
  Future<String?> _applyLive(Map<String, String> changes) async {
    if (!widget.live || changes.isEmpty) return null;
    final immediate = {
      for (final e in changes.entries)
        if (!CoreSettings.needsRestart(e.key)) e.key: e.value,
    };
    final deferred = changes.length - immediate.length;
    var ok = true;
    if (immediate.isNotEmpty) {
      // If this change takes the app down, the next launch starts with defaults.
      await CoreSettings.beginRiskyChange(widget.coreLibName);
      ok = await EmulatorBridge.setCoreOptions(immediate);
      if (ok) {
        Future<void>.delayed(
          const Duration(seconds: 8),
          () => CoreSettings.markLaunchStable(widget.coreLibName),
        );
      } else {
        await CoreSettings.markLaunchStable(widget.coreLibName);
      }
    }
    if (!ok) return 'Game is still loading - saved, applies next launch';
    if (deferred == changes.length) {
      return 'Saved - applies next time the game starts';
    }
    if (deferred > 0) {
      return '$deferred option(s) apply next time the game starts';
    }
    return null;
  }

  Future<void> _set(CoreOption o, String value) async {
    if (_applying) return;
    final v = value.trim();
    if (v.isEmpty) {
      _note('Value can\'t be empty');
      return;
    }
    if (CoreSettings.isBlockedValue(o.key, v)) {
      _note('That value is not supported on phones');
      return;
    }
    _applying = true;
    try {
      await CoreSettings.setOverride(widget.coreLibName, o.key, v);
      if (mounted) setState(() => _overrides[o.key] = v);
      final msg = await _applyLive({o.key: v});
      if (msg != null) _note(msg);
    } finally {
      _applying = false;
    }
  }

  Future<void> _reset(CoreOption o) async {
    if (_applying) return;
    _applying = true;
    try {
      await CoreSettings.clearOverride(widget.coreLibName, o.key);
      final d = _default(o);
      if (mounted) {
        setState(() {
          _overrides.remove(o.key);
          if (d.isNotEmpty) _setCurrent({o.key: d});
        });
      }
      if (d.isNotEmpty) {
        final msg = await _applyLive({o.key: d});
        if (msg != null) _note(msg);
      }
    } finally {
      _applying = false;
    }
  }

  Future<void> _resetAll() async {
    final ok = await showCupertinoDialog<bool>(
      context: context,
      builder: (ctx) => CupertinoAlertDialog(
        title: const Text('Reset All Options?'),
        content: Text(
          'Restore ${CoreSettings.coreTitle(widget.coreLibName)} to its defaults.',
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
    if (ok != true || _applying) return;
    _applying = true;
    try {
      final defaults = <String, String>{
        for (final o in _options)
          if (_overrides.containsKey(o.key) && _default(o).isNotEmpty)
            o.key: _default(o),
      };
      await CoreSettings.clearAll(widget.coreLibName);
      if (mounted) {
        setState(() {
          _overrides.clear();
          _setCurrent(defaults);
        });
      }
      // One combined update instead of dozens of separate changes.
      final msg = await _applyLive(defaults);
      if (msg != null) _note(msg);
    } finally {
      _applying = false;
    }
  }

  Future<void> _applyPreset(CorePreset p) async {
    if (_applying) return;
    _applying = true;
    try {
      final wanted = CorePresets.forCore(widget.coreLibName, p.id);
      final byKey = {for (final o in _options) o.key: o};
      final chosen = <String, String>{};
      for (final e in wanted.entries) {
        final o = byKey[e.key];
        if (o == null || o.isRegion) continue;
        if (e.value.trim().isEmpty ||
            CoreSettings.isBlockedValue(e.key, e.value)) {
          continue;
        }
        var value = e.value;
        if (!_fromCatalog) {
          final m = CorePresets.matchValue(o, e.value);
          if (m == null) continue;
          value = m;
        }
        if (CoreSettings.isBlockedValue(e.key, value)) continue;
        chosen[e.key] = value;
      }
      if (chosen.isNotEmpty) {
        await CoreSettings.setOverrides(widget.coreLibName, chosen);
        await CorePresets.rememberApplied(widget.coreLibName, p.id, chosen);
      }
      if (!mounted) return;
      setState(() {
        _overrides.addAll(chosen);
        if (chosen.isNotEmpty) _appliedPreset = AppliedPreset(p.id, chosen);
      });
      // All live-safe options go to the core together, in a single update.
      final liveMsg = await _applyLive(chosen);
      if (!mounted) return;
      ScaffoldMessenger.of(context)
        ..hideCurrentSnackBar()
        ..showSnackBar(
          SnackBar(
            content: Text(
              chosen.isEmpty
                  ? 'No matching options in this core yet. Launch a game once and try again.'
                  : '${p.label}: ${chosen.length} options set'
                        '${widget.live ? (liveMsg == null ? '' : ' - $liveMsg') : ' (applies on next launch)'}',
            ),
          ),
        );
    } finally {
      _applying = false;
    }
  }

  Future<void> _edit(CoreOption o, XEmuColors c) async {
    final shown = _shown(o);
    if (o.values.isNotEmpty) {
      final size = MediaQuery.sizeOf(context);
      final landscape = size.width > size.height;
      final picked = await showModalBottomSheet<String>(
        context: context,
        isScrollControlled: true,
        useSafeArea: true,
        // Landscape: a narrow, centered, taller sheet instead of a full-width 60% one.
        constraints: BoxConstraints(
          maxWidth: landscape ? 560 : double.infinity,
        ),
        backgroundColor: c.cardBg,
        shape: const RoundedRectangleBorder(
          borderRadius: BorderRadius.vertical(top: Radius.circular(20)),
        ),
        builder: (_) =>
            _PickerSheet(option: o, selected: shown, landscape: landscape),
      );
      if (picked != null) await _set(o, picked);
    } else {
      final ctrl = TextEditingController(text: shown);
      final text = await showDialog<String>(
        context: context,
        builder: (ctx) => AlertDialog(
          backgroundColor: c.cardBg,
          title: Text(_prettyLabel(o.label), style: TextStyle(color: c.primaryText)),
          content: TextField(
            controller: ctrl,
            autofocus: true,
            style: TextStyle(color: c.primaryText),
          ),
          actions: [
            TextButton(
              onPressed: () => Navigator.pop(ctx),
              child: const Text('Cancel'),
            ),
            FilledButton(
              onPressed: () => Navigator.pop(ctx, ctrl.text),
              child: const Text('Save'),
            ),
          ],
        ),
      );
      if (text != null) await _set(o, text);
    }
  }

  // ───────── Widgets ─────────

  IconData _presetIcon(String id) => switch (id) {
    'perf' => CupertinoIcons.bolt_fill,
    'balanced' => CupertinoIcons.slider_horizontal_3,
    _ => CupertinoIcons.sparkles,
  };

  /// The hint stays the same for every preset; the one that fits this phone / PC gets a star and is
  /// named in the status line instead (a preset used to lose its hint when it was the suggested one).
  String _hintFor(CorePreset p) => p.hint;

  // ───────── Option counts ─────────

  List<CoreOption> get _listable => _options.where((o) => !o.isRegion).toList();
  int get _commonCount => _listable.where(_isEssential).length;
  int get _changedCount =>
      _listable.where((o) => _overrides.containsKey(o.key)).length;

  /// "Common" only makes sense for long lists that really have something to hide.
  bool get _hasCommon => _commonCount >= 4 && _commonCount < _listable.length;

  // ───────── Landscape helpers ─────────

  Widget _searchField(XEmuColors c, {EdgeInsets? padding}) => Padding(
    padding: padding ?? const EdgeInsets.fromLTRB(16, 10, 16, 2),
    child: Container(
      height: 38,
      decoration: BoxDecoration(
        color: c.secondaryFill,
        borderRadius: BorderRadius.circular(12),
      ),
      child: TextField(
        controller: _searchCtrl,
        onChanged: (v) {
          _searchDebounce?.cancel();
          _searchDebounce = Timer(const Duration(milliseconds: 140), () {
            if (mounted) setState(() => _query = v.trim());
          });
        },
        style: TextStyle(color: c.primaryText, fontSize: 15),
        decoration: InputDecoration(
          isDense: true,
          border: InputBorder.none,
          contentPadding: const EdgeInsets.symmetric(vertical: 9),
          prefixIcon: Icon(
            CupertinoIcons.search,
            size: 18,
            color: c.secondaryText,
          ),
          hintText: 'Search options',
          hintStyle: TextStyle(color: c.secondaryText, fontSize: 15),
        ),
      ),
    ),
  );

  /// How changes behave. Shown once, at the bottom of the list, instead of above it.
  String get _infoText => widget.live
      ? 'Changes apply right away, except options marked "Restart needed".'
      : 'Saved for every game that uses this core.';

  /// Only when the list is the built-in starter list, because that changes what the person sees.
  Widget _catalogBanner(XEmuColors c) {
    if (!_fromCatalog) return const SizedBox.shrink();
    return Padding(
      padding: const EdgeInsets.fromLTRB(16, 8, 16, 0),
      child: Row(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Icon(CupertinoIcons.info, size: 14, color: c.secondaryText),
          const SizedBox(width: 6),
          Expanded(
            child: Text(
              'Starter list. Play a game with this core once to see every option.',
              style: TextStyle(fontSize: 12, color: c.secondaryText),
            ),
          ),
        ],
      ),
    );
  }

  Widget _presetCard(XEmuColors c) => Container(
      decoration: BoxDecoration(
        color: c.cardBg,
        borderRadius: BorderRadius.circular(14),
        border: Border.all(color: c.hairline, width: 0.6),
      ),
      clipBehavior: Clip.antiAlias,
      child: Column(
        children: [
          for (var i = 0; i < CorePresets.presets.length; i++) ...[
            if (i > 0)
              Divider(
                height: 0.5,
                thickness: 0.5,
                indent: 40,
                color: c.hairline,
              ),
            InkWell(
              onTap: () => _applyPreset(CorePresets.presets[i]),
              child: Padding(
                padding: const EdgeInsets.symmetric(
                  horizontal: 12,
                  vertical: 9,
                ),
                child: Row(
                  children: [
                    Icon(
                      _presetIcon(CorePresets.presets[i].id),
                      size: 18,
                      color: c.accent,
                    ),
                    const SizedBox(width: 12),
                    Expanded(
                      child: Row(
                        children: [
                          Flexible(
                            child: Text(
                              CorePresets.presets[i].label,
                              style: TextStyle(
                                fontSize: 13.5,
                                fontWeight: FontWeight.w700,
                                color: c.primaryText,
                              ),
                            ),
                          ),
                          if (CorePresets.presets[i].id == _suggestedPreset) ...[
                            const SizedBox(width: 4),
                            Icon(CupertinoIcons.star_fill, size: 11, color: c.accent),
                          ],
                        ],
                      ),
                    ),
                    Text(
                      _hintFor(CorePresets.presets[i]),
                      style: TextStyle(fontSize: 11, color: c.secondaryText),
                    ),
                    if (_activePresets.contains(CorePresets.presets[i].id)) ...[
                      const SizedBox(width: 8),
                      Icon(
                        CupertinoIcons.checkmark_alt,
                        size: 16,
                        color: c.accent,
                      ),
                    ],
                  ],
                ),
              ),
            ),
          ],
        ],
      ),
  );

  /// Only the rows on screen are built and laid out (a core can have 100+ options; the old
  /// ListView(children: ...) built every one of them on every rebuild).
  Widget _lazyList(List<Widget> items, {EdgeInsetsGeometry? padding}) =>
      ListView.builder(
        physics: const BouncingScrollPhysics(),
        padding: padding,
        itemCount: items.length,
        itemBuilder: (_, i) => items[i],
      );

  /// Title line shared by every row: label, "restart" pill. Changed options are highlighted.
  Widget _titleLine(CoreOption o, XEmuColors c, {required bool overridden}) {
    final restart = widget.live && CoreSettings.needsRestart(o.key);
    return Row(
      children: [
        Flexible(
          child: Text(
            _prettyLabel(o.label),
            style: TextStyle(
              fontSize: 15,
              fontWeight: FontWeight.w500,
              color: overridden ? c.accent : c.primaryText,
            ),
          ),
        ),
        if (restart) _restartPill(c),
      ],
    );
  }

  Widget _hintLine(CoreOption o, XEmuColors c) {
    final hint = CoreHints.of(o);
    if (hint == null) return const SizedBox.shrink();
    return Padding(
      padding: const EdgeInsets.only(top: 2),
      child: Text(hint, style: TextStyle(fontSize: 12, color: c.secondaryText)),
    );
  }

  Widget _tile(CoreOption o, XEmuColors c) {
    if (o.isRegion) return const SizedBox.shrink(); // fixed to US; explained in the list footer
    final overridden = _overrides.containsKey(o.key);
    final shown = _shown(o);

    // On / off option -> a switch. One tap, no menu.
    final toggle = _asToggle(o);
    if (toggle != null) {
      final on = shown == toggle.on;
      return Padding(
        padding: const EdgeInsets.fromLTRB(16, 10, 12, 10),
        child: Row(
          children: [
            Expanded(
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: [
                  _titleLine(o, c, overridden: overridden),
                  _hintLine(o, c),
                  if (overridden) _resetLink(o, c),
                ],
              ),
            ),
            const SizedBox(width: 8),
            CupertinoSwitch(
              value: on,
              onChanged: (v) => _set(o, v ? toggle.on : toggle.off),
            ),
          ],
        ),
      );
    }

    // Two or three choices -> all of them visible at once.
    if (o.values.length >= 2 && o.values.length <= 3) {
      return Padding(
        padding: const EdgeInsets.fromLTRB(16, 10, 12, 10),
        child: Column(
          crossAxisAlignment: CrossAxisAlignment.start,
          children: [
            _titleLine(o, c, overridden: overridden),
            _hintLine(o, c),
            const SizedBox(height: 6),
            Wrap(
              spacing: 8,
              children: [
                for (final v in o.values)
                  ChoiceChip(
                    label: Text(_prettyValue(v)),
                    selected: shown == v,
                    onSelected: (_) => _set(o, v),
                  ),
              ],
            ),
            if (overridden) _resetLink(o, c),
          ],
        ),
      );
    }

    // Longer lists and free text -> the current value on the right, tap to change.
    return ListTile(
      title: _titleLine(o, c, overridden: overridden),
      subtitle: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          _hintLine(o, c),
          if (overridden) _resetLink(o, c),
        ],
      ),
      trailing: Row(
        mainAxisSize: MainAxisSize.min,
        children: [
          ConstrainedBox(
            constraints: const BoxConstraints(maxWidth: 140),
            child: Text(
              _prettyValue(shown),
              maxLines: 1,
              overflow: TextOverflow.ellipsis,
              textAlign: TextAlign.end,
              style: TextStyle(
                fontSize: 14,
                color: overridden ? c.accent : c.secondaryText,
              ),
            ),
          ),
          const SizedBox(width: 4),
          Icon(CupertinoIcons.chevron_right, size: 16, color: c.tertiaryText),
        ],
      ),
      onTap: () => _edit(o, c),
    );
  }

  // ───────── iOS-style grouped layout ─────────
  //
  // Settings-app structure: a short top page (search, quick setup, one row per category), and each
  // category opens its own page of grouped rows. Nothing is hidden behind a button at the bottom.

  Color _catColor(OptionCategory cat) => switch (cat) {
    OptionCategory.video => const Color(0xFF0A84FF),
    OptionCategory.performance => const Color(0xFFFF9F0A),
    OptionCategory.audio => const Color(0xFFFF375F),
    OptionCategory.input => const Color(0xFF30D158),
    OptionCategory.system => const Color(0xFF8E8E93),
    OptionCategory.other => const Color(0xFF636366),
  };

  /// Options the lists show now. "Advanced" off hides the ones without a plain-English hint.
  List<CoreOption> get _pool => _advanced || !_hasCommon
      ? _listable
      : _listable.where(_isEssential).toList();

  Widget _sectionHeader(String text, XEmuColors c) => Padding(
    padding: const EdgeInsets.fromLTRB(32, 20, 16, 7),
    child: Text(
      text.toUpperCase(),
      style: TextStyle(fontSize: 12.5, color: c.secondaryText, letterSpacing: 0.3),
    ),
  );

  Widget _sectionFooter(Widget child) =>
      Padding(padding: const EdgeInsets.fromLTRB(32, 8, 32, 0), child: child);

  /// One inset-grouped card made of [rows].
  List<Widget> _section(
    XEmuColors c,
    List<Widget> rows, {
    String? header,
    Widget? footer,
    double indent = 16,
  }) => [
    if (header != null) _sectionHeader(header, c),
    if (header == null) const SizedBox(height: 20),
    for (var i = 0; i < rows.length; i++)
      _CardSegment(
        first: i == 0,
        last: i == rows.length - 1,
        margin: 16,
        fill: c.cardBg,
        line: c.hairline,
        dividerIndent: indent,
        child: rows[i],
      ),
    if (footer != null) _sectionFooter(footer),
  ];

  Widget _navRow(
    XEmuColors c, {
    required IconData icon,
    required Color color,
    required String label,
    required String detail,
    required VoidCallback onTap,
    bool dot = false,
  }) => InkWell(
    onTap: onTap,
    child: Padding(
      padding: const EdgeInsets.fromLTRB(16, 9, 14, 9),
      child: Row(
        children: [
          Container(
            width: 30,
            height: 30,
            decoration: BoxDecoration(
              color: color,
              borderRadius: BorderRadius.circular(7),
            ),
            child: Icon(icon, size: 18, color: const Color(0xFFFFFFFF)),
          ),
          const SizedBox(width: 14),
          Expanded(
            child: Text(
              label,
              style: TextStyle(fontSize: 16, color: c.primaryText),
            ),
          ),
          if (dot)
            Container(
              width: 7,
              height: 7,
              margin: const EdgeInsets.only(right: 8),
              decoration: BoxDecoration(color: c.accent, shape: BoxShape.circle),
            ),
          Text(detail, style: TextStyle(fontSize: 15, color: c.secondaryText)),
          const SizedBox(width: 6),
          Icon(CupertinoIcons.chevron_right, size: 15, color: c.tertiaryText),
        ],
      ),
    ),
  );

  void _openPage(String title, bool Function(CoreOption) test, {String? empty}) {
    Navigator.of(context).push(
      CupertinoPageRoute(
        builder: (_) => _OptionsPage(owner: this, title: title, test: test, empty: empty),
      ),
    );
  }

  bool _matches(CoreOption o, String q) =>
      o.label.toLowerCase().contains(q) ||
      o.key.toLowerCase().contains(q) ||
      _prettyLabel(o.label).toLowerCase().contains(q);

  /// Top page.
  List<Widget> _rootItems(XEmuColors c) {
    final q = _query.toLowerCase();
    final out = <Widget>[_searchField(c), _catalogBanner(c)];

    if (q.isNotEmpty) {
      final hits = _listable.where((o) => _matches(o, q)).toList();
      if (hits.isEmpty) {
        out.add(
          Padding(
            padding: const EdgeInsets.all(40),
            child: Center(
              child: Text('No options match.', style: TextStyle(color: c.secondaryText)),
            ),
          ),
        );
      } else {
        out.addAll(_section(c, [for (final o in hits) _tile(o, c)], header: 'Results'));
      }
      out.add(const SizedBox(height: 32));
      return out;
    }

    if (CorePresets.hasPresets(widget.coreLibName)) {
      final suggestion = _suggestionLine;
      final note = CorePresets.noteFor(widget.coreLibName);
      out.add(_sectionHeader('Quick setup', c));
      out.add(Padding(padding: const EdgeInsets.symmetric(horizontal: 16), child: _presetCard(c)));
      out.add(
        _sectionFooter(
          Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            children: [
              Text(_presetStatus, style: TextStyle(fontSize: 12.5, color: c.secondaryText)),
              if (suggestion != null)
                Text(suggestion, style: TextStyle(fontSize: 12.5, color: c.accent)),
              if (note != null)
                Padding(
                  padding: const EdgeInsets.only(top: 4),
                  child: Text(note, style: TextStyle(fontSize: 12, color: c.secondaryText)),
                ),
            ],
          ),
        ),
      );
    }

    // Categories (and "Changed" when there is something to see).
    final pool = _pool;
    final rows = <Widget>[];
    if (_changedCount > 0) {
      rows.add(
        _navRow(
          c,
          icon: CupertinoIcons.pencil,
          color: c.accent,
          label: 'Changed options',
          detail: '$_changedCount',
          onTap: () => _openPage(
            'Changed options',
            (o) => _overrides.containsKey(o.key),
            empty: 'Nothing changed.\nEvery option is at its default.',
          ),
        ),
      );
    }
    for (final cat in OptionCategory.values) {
      final inCat = pool.where((o) => _catOf(o) == cat).toList();
      if (inCat.isEmpty) continue;
      rows.add(
        _navRow(
          c,
          icon: cat.icon,
          color: _catColor(cat),
          label: cat.label,
          detail: '${inCat.length}',
          dot: inCat.any((o) => _overrides.containsKey(o.key)),
          onTap: () => _openPage(cat.label, (o) => _catOf(o) == cat),
        ),
      );
    }
    if (rows.isNotEmpty) {
      out.addAll(_section(c, rows, header: 'Options', indent: 60));
    }

    if (_hasCommon) {
      out.addAll(
        _section(
          c,
          [
            Padding(
              padding: const EdgeInsets.fromLTRB(16, 8, 12, 8),
              child: Row(
                children: [
                  Expanded(
                    child: Text(
                      'Show advanced options',
                      style: TextStyle(fontSize: 16, color: c.primaryText),
                    ),
                  ),
                  CupertinoSwitch(
                    value: _advanced,
                    onChanged: (v) => setState(() => _advanced = v),
                  ),
                ],
              ),
            ),
          ],
          footer: Text(
            _advanced
                ? 'Showing all ${_listable.length} options.'
                : 'Showing the ${_commonCount} common options. Searching always looks at all ${_listable.length}.',
            style: TextStyle(fontSize: 12.5, color: c.secondaryText),
          ),
        ),
      );
    }

    out.addAll(
      _section(
        c,
        [
          InkWell(
            onTap: _overrides.isEmpty ? null : _resetAll,
            child: Padding(
              padding: const EdgeInsets.symmetric(vertical: 13),
              child: Center(
                child: Text(
                  'Reset All Options',
                  style: TextStyle(
                    fontSize: 16,
                    color: _overrides.isEmpty
                        ? c.tertiaryText
                        : CupertinoColors.systemRed,
                  ),
                ),
              ),
            ),
          ),
        ],
        footer: Text(
          '$_infoText\nHighlighted options differ from the core\'s default.\nRegion is always set to US.',
          style: TextStyle(fontSize: 12, height: 1.4, color: c.secondaryText),
        ),
      ),
    );
    out.add(const SizedBox(height: 32));
    return out;
  }

  /// A category page (or the "Changed" page): one grouped card of option rows.
  List<Widget> _pageItems(XEmuColors c, bool Function(CoreOption) test, String? empty) {
    final opts = _pool.where(test).toList();
    if (opts.isEmpty) {
      return [
        Padding(
          padding: const EdgeInsets.all(40),
          child: Center(
            child: Text(
              empty ?? 'No options here.',
              textAlign: TextAlign.center,
              style: TextStyle(color: c.secondaryText),
            ),
          ),
        ),
      ];
    }
    return [
      ..._section(c, [for (final o in opts) _tile(o, c)]),
      _sectionFooter(
        Text(
          'Highlighted options differ from the core\'s default.',
          style: TextStyle(fontSize: 12, color: c.secondaryText),
        ),
      ),
      const SizedBox(height: 32),
    ];
  }

  Widget _centered(Widget child) => SafeArea(
    top: false,
    bottom: false,
    child: Align(
      alignment: Alignment.topCenter,
      child: ConstrainedBox(constraints: const BoxConstraints(maxWidth: 640), child: child),
    ),
  );

  @override
  Widget build(BuildContext context) {
    final c = XEmuColors.of(context);
    final Widget body;
    if (_loading) {
      body = const Center(child: CupertinoActivityIndicator());
    } else if (_options.isEmpty) {
      body = Center(
        child: Padding(
          padding: const EdgeInsets.all(24),
          child: Text(
            'No options known for this core yet.\nLaunch any game with it once and they will appear here.',
            textAlign: TextAlign.center,
            style: TextStyle(color: c.secondaryText),
          ),
        ),
      );
    } else {
      body = _centered(_lazyList(_rootItems(c)));
    }

    return c.dotted(
      Scaffold(
        backgroundColor: c.pageBg,
        appBar: AppBar(
          backgroundColor: c.pageBg,
          centerTitle: true,
          title: Text(
            '${CoreSettings.coreTitle(widget.coreLibName)} Options',
            style: const TextStyle(fontWeight: FontWeight.w700, fontSize: 17),
          ),
        ),
        body: body,
      ),
    );
  }

}

/// A pushed category page. It reads everything from the main screen's state and rebuilds whenever
/// that state changes, so a switch flipped here is applied and shown at once.
class _OptionsPage extends StatelessWidget {
  final _CoreSettingsScreenState owner;
  final String title;
  final bool Function(CoreOption) test;
  final String? empty;
  const _OptionsPage({
    required this.owner,
    required this.title,
    required this.test,
    this.empty,
  });

  @override
  Widget build(BuildContext context) {
    return ValueListenableBuilder<int>(
      valueListenable: owner._tick,
      builder: (ctx, _, _) {
        final c = XEmuColors.of(ctx);
        return c.dotted(
          Scaffold(
            backgroundColor: c.pageBg,
            appBar: AppBar(
              backgroundColor: c.pageBg,
              centerTitle: true,
              title: Text(
                title,
                style: const TextStyle(fontWeight: FontWeight.w700, fontSize: 17),
              ),
            ),
            body: owner._centered(owner._lazyList(owner._pageItems(c, test, empty))),
          ),
        );
      },
    );
  }
}

class _PickerSheet extends StatefulWidget {
  final CoreOption option;
  final String selected;
  final bool landscape;
  const _PickerSheet({
    required this.option,
    required this.selected,
    this.landscape = false,
  });

  @override
  State<_PickerSheet> createState() => _PickerSheetState();
}

class _PickerSheetState extends State<_PickerSheet> {
  String _q = '';

  @override
  Widget build(BuildContext context) {
    final c = XEmuColors.of(context);
    final values = widget.option.values
        .where((v) => _q.isEmpty || v.toLowerCase().contains(_q.toLowerCase()))
        .toList();
    return SafeArea(
      child: SizedBox(
        height:
            MediaQuery.of(context).size.height *
            (widget.landscape ? 0.78 : 0.6),
        child: Column(
          children: [
            const SizedBox(height: 8),
            Container(
              width: 36,
              height: 4,
              decoration: BoxDecoration(
                color: c.tertiaryText,
                borderRadius: BorderRadius.circular(2),
              ),
            ),
            Padding(
              padding: const EdgeInsets.fromLTRB(20, 14, 20, 10),
              child: Align(
                alignment: Alignment.centerLeft,
                child: Text(
                  _prettyLabel(widget.option.label),
                  style: TextStyle(
                    fontSize: 17,
                    fontWeight: FontWeight.w700,
                    color: c.primaryText,
                  ),
                ),
              ),
            ),
            if (widget.option.values.length > 12)
              Padding(
                padding: const EdgeInsets.fromLTRB(16, 0, 16, 8),
                child: Container(
                  height: 38,
                  decoration: BoxDecoration(
                    color: c.secondaryFill,
                    borderRadius: BorderRadius.circular(12),
                  ),
                  child: TextField(
                    onChanged: (v) => setState(() => _q = v),
                    style: TextStyle(color: c.primaryText),
                    decoration: InputDecoration(
                      isDense: true,
                      border: InputBorder.none,
                      contentPadding: const EdgeInsets.symmetric(vertical: 9),
                      prefixIcon: Icon(
                        CupertinoIcons.search,
                        size: 18,
                        color: c.secondaryText,
                      ),
                      hintText: 'Filter',
                      hintStyle: TextStyle(color: c.secondaryText),
                    ),
                  ),
                ),
              ),
            Expanded(
              child: ListView.separated(
                physics: const BouncingScrollPhysics(),
                itemCount: values.length,
                separatorBuilder: (_, _) => Divider(
                  height: 0.5,
                  thickness: 0.5,
                  indent: 20,
                  color: c.hairline,
                ),
                itemBuilder: (_, i) {
                  final v = values[i];
                  return ListTile(
                    title: Text(_prettyValue(v), style: TextStyle(color: c.primaryText)),
                    trailing: v == widget.selected
                        ? Icon(CupertinoIcons.checkmark_alt, color: c.accent)
                        : null,
                    onTap: () => Navigator.pop(context, v),
                  );
                },
              ),
            ),
          ],
        ),
      ),
    );
  }
}

/// One row of an options card. Stacked back to back, the segments look exactly like the old
/// single rounded card (same fill, 0.5 hairline outline, 14 radius, dividers between rows) but
/// each row can be built lazily by the list.
class _CardSegment extends StatelessWidget {
  final bool first;
  final bool last;
  final double margin;
  final Color fill;
  final Color line;
  final double dividerIndent;
  final Widget child;

  const _CardSegment({
    required this.first,
    required this.last,
    required this.margin,
    required this.fill,
    required this.line,
    required this.dividerIndent,
    required this.child,
  });

  static const double _radius = 14;

  @override
  Widget build(BuildContext context) {
    Widget content = Column(
      mainAxisSize: MainAxisSize.min,
      children: [
        if (!first)
          Divider(
            height: 0.5,
            thickness: 0.5,
            indent: dividerIndent,
            color: line,
          ),
        child,
      ],
    );
    // Only the first / last row have rounded corners to clip to.
    if (first || last) {
      content = ClipRRect(
        borderRadius: BorderRadius.vertical(
          top: first ? const Radius.circular(_radius) : Radius.zero,
          bottom: last ? const Radius.circular(_radius) : Radius.zero,
        ),
        child: content,
      );
    }
    return Padding(
      padding: EdgeInsets.symmetric(horizontal: margin),
      child: CustomPaint(
        painter: _SegmentPainter(first, last, fill, line),
        child: content,
      ),
    );
  }
}

class _SegmentPainter extends CustomPainter {
  final bool first;
  final bool last;
  final Color fill;
  final Color line;
  const _SegmentPainter(this.first, this.last, this.fill, this.line);

  static const double _w = 0.5;

  @override
  void paint(Canvas canvas, Size size) {
    const r = Radius.circular(_CardSegment._radius);
    final rect = Offset.zero & size;
    final rrect = RRect.fromRectAndCorners(
      rect,
      topLeft: first ? r : Radius.zero,
      topRight: first ? r : Radius.zero,
      bottomLeft: last ? r : Radius.zero,
      bottomRight: last ? r : Radius.zero,
    );
    canvas.drawRRect(rrect, Paint()..color = fill);

    // Outline: left / right sides always, top only on the first row, bottom only on the last
    // (rows in between are separated by the Divider instead).
    canvas.save();
    canvas.clipRect(
      Rect.fromLTRB(
        0,
        first ? 0 : _w,
        size.width,
        last ? size.height : size.height - _w,
      ),
    );
    canvas.drawRRect(
      rrect.deflate(_w / 2),
      Paint()
        ..color = line
        ..style = PaintingStyle.stroke
        ..strokeWidth = _w,
    );
    canvas.restore();
  }

  @override
  bool shouldRepaint(_SegmentPainter old) =>
      old.first != first ||
      old.last != last ||
      old.fill != fill ||
      old.line != line;
}