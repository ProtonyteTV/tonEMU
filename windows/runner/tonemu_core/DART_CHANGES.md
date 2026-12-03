# Dart changes (Windows only; Android code path stays as is)

## services/emulator_bridge.dart  -- add:
```dart
  /// Windows: starts the core natively and returns the Flutter texture id (null on failure).
  static Future<int?> startGame(Map<String, dynamic> params) async {
    try {
      return await _channel.invokeMethod<int>('startGame', params);
    } on PlatformException {
      return null;
    }
  }
```

## screens/game_screen.dart  -- _buildSurface()
```dart
  Future<int?>? _winTexture;   // add as a field of the State class

  Widget _buildSurface() {
    final params = <String, dynamic>{ ...same map as now... };
    if (Platform.isWindows) {
      _winTexture ??= EmulatorBridge.startGame({
        ...params,
        'root': StorageService.instance.rootDir.path,   // use whatever accessor your app has
      });
      return FutureBuilder<int?>(
        future: _winTexture,
        builder: (context, snap) => snap.data == null
            ? const SizedBox.shrink()
            : Texture(textureId: snap.data!, filterQuality: FilterQuality.none),
      );
    }
    return PlatformViewLink( ...unchanged... );
  }
```
`Texture` stretches to its parent box, so keep your existing AspectRatio wrapper (fed by getVideoAspect).

## Keyboard (no Dart keyboard mapping exists yet)
Wrap the game screen in a `Focus(autofocus: true, onKeyEvent: ...)` that calls
`EmulatorBridge.sendButton(EmulatorBridge.keyUp, isDown)` etc. (arrows, Z/X/A/S, Enter, Shift...).
