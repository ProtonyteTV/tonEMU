// lib/widgets/filtered_texture.dart
import 'package:flutter/foundation.dart'
    show defaultTargetPlatform, kIsWeb, TargetPlatform;
import 'package:material_ui/material_ui.dart';

import '../services/app_settings.dart';

/// The game picture (a native `Texture`) with the video filter applied.
///
/// Android applies the filter inside LibretroDroid and Windows in its own host. The iOS plugin has no
/// shader pass, so there the filter is drawn here, on top of the texture:
///   Sharp = no smoothing, hard pixel edges
///   CRT   = scanlines and darkened corners
///   LCD   = a faint pixel grid
/// Other platforms keep the plain smoothed texture (their native side already does the work).
class FilteredTexture extends StatelessWidget {
  final int textureId;
  final VideoFilter filter;
  const FilteredTexture({super.key, required this.textureId, required this.filter});

  static bool get _drawsItself =>
      !kIsWeb && defaultTargetPlatform == TargetPlatform.iOS;

  @override
  Widget build(BuildContext context) {
    final active = _drawsItself ? filter : VideoFilter.none;
    final tex = Texture(
      textureId: textureId,
      filterQuality: active == VideoFilter.sharp
          ? FilterQuality.none
          : FilterQuality.medium,
    );
    if (active == VideoFilter.none || active == VideoFilter.sharp) return tex;
    return Stack(
      fit: StackFit.expand,
      children: [
        tex,
        IgnorePointer(
          child: RepaintBoundary(
            child: CustomPaint(painter: _FilterPainter(active)),
          ),
        ),
      ],
    );
  }
}

class _FilterPainter extends CustomPainter {
  final VideoFilter filter;
  const _FilterPainter(this.filter);

  @override
  void paint(Canvas canvas, Size size) {
    if (size.isEmpty) return;
    final rect = Offset.zero & size;
    // Spacing in logical pixels; about one emulated pixel on a typical upscaled handheld picture.
    const pitch = 3.0;
    if (filter == VideoFilter.crt) {
      final lines = Path();
      for (var y = pitch - 1; y < size.height; y += pitch) {
        lines.addRect(Rect.fromLTWH(0, y, size.width, 1.2));
      }
      canvas.drawPath(lines, Paint()..color = const Color(0x52000000));
      canvas.drawRect(
        rect,
        Paint()
          ..shader = const RadialGradient(
            radius: 0.95,
            colors: [Color(0x00000000), Color(0x00000000), Color(0x66000000)],
            stops: [0.0, 0.62, 1.0],
          ).createShader(rect),
      );
    } else if (filter == VideoFilter.lcd) {
      final grid = Path();
      for (var y = pitch - 1; y < size.height; y += pitch) {
        grid.addRect(Rect.fromLTWH(0, y, size.width, 1));
      }
      for (var x = pitch - 1; x < size.width; x += pitch) {
        grid.addRect(Rect.fromLTWH(x, 0, 1, size.height));
      }
      canvas.drawPath(grid, Paint()..color = const Color(0x33000000));
    }
  }

  @override
  bool shouldRepaint(_FilterPainter old) => old.filter != filter;
}