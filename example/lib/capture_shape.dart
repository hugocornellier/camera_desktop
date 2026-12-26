import 'dart:typed_data';
import 'dart:ui' as ui;

import 'package:flutter/widgets.dart';

/// What the example captures: the whole frame, or a square with a shape in it.
enum CaptureShape {
  off('Off'),
  square('Square'),
  circle('Circle', CircleBorder()),
  star('Star', StarBorder(innerRadiusRatio: 0.5));

  const CaptureShape(this.label, [this._border]);

  final String label;
  final ShapeBorder? _border;

  /// Whether there is anything around the shape to color.
  bool get hasOverlay => _border != null;

  /// A PNG for `CameraDesktopSettings.squareOverlay`: [color] around the shape,
  /// transparent inside it. Null when there is nothing to cover.
  Future<Uint8List?> overlay(int size, Color color) async {
    final border = _border;
    if (border == null) return null;
    final bounds = Offset.zero & Size.square(size.toDouble());
    final around = Path.combine(
      PathOperation.difference,
      Path()..addRect(bounds),
      border.getOuterPath(bounds),
    );
    final recorder = ui.PictureRecorder();
    Canvas(recorder).drawPath(around, Paint()..color = color);
    final picture = recorder.endRecording();
    final image = await picture.toImage(size, size);
    final png = await image.toByteData(format: ui.ImageByteFormat.png);
    image.dispose();
    picture.dispose();
    return png!.buffer.asUint8List();
  }
}
