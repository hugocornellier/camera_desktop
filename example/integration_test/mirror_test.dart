import 'dart:async';
import 'dart:io';
import 'dart:math';
import 'dart:typed_data';

import 'package:camera_desktop/camera_desktop.dart';
import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';

/// Mirroring: `setMirror` on a running camera keeps its frame rate, and
/// `CameraDesktopSettings.mirror` sets mirroring before the camera starts.
///
/// macOS: runs on every connected camera, or only those whose names contain
/// one of `--dart-define=CAMERA_DESKTOP_TEST_CAMERAS=<name>,<name>`.
void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();

  final plugin = CameraPlatform.instance as CameraDesktopPlugin;

  Future<List<CameraDescription>> cameras() async {
    if (!Platform.isMacOS) return const [];
    const only = String.fromEnvironment('CAMERA_DESKTOP_TEST_CAMERAS');
    final names = only
        .split(',')
        .map((n) => n.trim())
        .where((n) => n.isNotEmpty);
    final all = await plugin.availableCameras();
    if (names.isEmpty) return all;
    return [
      for (final c in all)
        if (names.any(c.name.contains)) c,
    ];
  }

  /// Creates and initializes [camera] at 15 fps, held, streaming `yuv420`.
  Future<int> open(CameraDescription camera, {bool mirror = true}) async {
    plugin.setCameraSettings(
      camera,
      CameraDesktopSettings(fixedFrameRate: true, mirror: mirror),
    );
    final cameraId = await plugin.createCameraWithSettings(
      camera,
      const MediaSettings(resolutionPreset: ResolutionPreset.max, fps: 15),
    );
    addTearDown(() async {
      await plugin.dispose(cameraId);
      plugin.setCameraSettings(camera, null);
    });
    await plugin.initializeCamera(
      cameraId,
      imageFormatGroup: ImageFormatGroup.yuv420,
    );
    return cameraId;
  }

  /// The frames per second [frames] delivers over 3 s, after a 1 s warm-up.
  Future<double> measure(Stream<CameraImageData> frames) async {
    var count = 0;
    final subscription = frames.listen((_) => count++);
    await Future<void>.delayed(const Duration(seconds: 1));
    count = 0;
    await Future<void>.delayed(const Duration(seconds: 3));
    await subscription.cancel();
    return count / 3;
  }

  testWidgets('setMirror keeps the frame rate', (tester) async {
    final all = await cameras();
    if (all.isEmpty) {
      markTestSkipped('No macOS camera.');
      return;
    }
    for (final camera in all) {
      final cameraId = await open(camera);
      final frames = plugin
          .onStreamedFrameAvailable(cameraId)
          .asBroadcastStream();
      final active = plugin.activeCaptureFormat(cameraId)!;
      final fixed = plugin.isFrameRateFixed(cameraId)!;
      expect(active.frameRate, closeTo(15, 0.01));

      final before = await measure(frames);
      await plugin.setMirror(cameraId, false);
      final after = await measure(frames);
      // ignore: avoid_print
      print(
        '[mirror] ${camera.name}: ${before.toStringAsFixed(1)} fps, after '
        'setMirror ${after.toStringAsFixed(1)} fps; $active, held $fixed',
      );
      // What initialize reported still describes what is running: no faster
      // than its rate (dim light may slow a camera that isn't held), and at
      // it when held.
      for (final fps in [before, after]) {
        expect(fps, lessThan(active.frameRate! + 1.5));
        if (fixed) expect(fps, closeTo(active.frameRate!, 1.5));
      }
      await plugin.dispose(cameraId);
    }
  }, timeout: const Timeout(Duration(minutes: 3)));

  testWidgets('CameraDesktopSettings.mirror: false captures unmirrored '
      'frames from the first one', (tester) async {
    final all = await cameras();
    if (all.isEmpty) {
      markTestSkipped('No macOS camera.');
      return;
    }
    for (final camera in all) {
      // The scene as the camera sees it, then mirrored at runtime.
      final cameraId = await open(camera, mirror: false);
      final frames = plugin
          .onStreamedFrameAvailable(cameraId)
          .asBroadcastStream();
      // After a second: a camera's first frames can be dark while it starts.
      Future<Float64List> settled() async {
        final subscription = frames.listen((_) {});
        await Future<void>.delayed(const Duration(seconds: 1));
        await subscription.cancel();
        return _thumbnail(await frames.first);
      }

      final unmirrored = await settled();
      await plugin.setMirror(cameraId, true);
      final mirrored = await settled();
      await plugin.dispose(cameraId);

      // Correlation, so exposure changing between the frames doesn't matter.
      final asIs = _correlation(mirrored, unmirrored);
      final flipped = _correlation(mirrored, _flip(unmirrored));
      final symmetry = _correlation(unmirrored, _flip(unmirrored));
      // ignore: avoid_print
      print(
        '[mirror] ${camera.name}: mirrored frame vs unmirrored r = '
        '${asIs.toStringAsFixed(2)}, vs unmirrored flipped r = '
        '${flipped.toStringAsFixed(2)} (scene vs flipped r = '
        '${symmetry.toStringAsFixed(2)})',
      );
      // A scene that looks the same flipped can't tell them apart.
      if (symmetry < 0.8) expect(flipped, greaterThan(asIs + 0.1));
    }
  }, timeout: const Timeout(Duration(minutes: 3)));
}

const _cols = 32, _rows = 18;

/// The frame's luma averaged over a 32x18 grid.
Float64List _thumbnail(CameraImageData frame) {
  final y = frame.planes[0];
  final sums = Float64List(_cols * _rows);
  final counts = Int32List(_cols * _rows);
  for (var row = 0; row < frame.height; row += 4) {
    final r = row * _rows ~/ frame.height;
    for (var col = 0; col < frame.width; col += 4) {
      final i = r * _cols + col * _cols ~/ frame.width;
      sums[i] += y.bytes[row * y.bytesPerRow + col];
      counts[i]++;
    }
  }
  for (var i = 0; i < sums.length; i++) {
    sums[i] /= counts[i];
  }
  return sums;
}

Float64List _flip(Float64List t) => Float64List.fromList([
  for (var r = 0; r < _rows; r++)
    for (var c = _cols - 1; c >= 0; c--) t[r * _cols + c],
]);

/// Pearson correlation of two thumbnails.
double _correlation(Float64List a, Float64List b) {
  double mean(Float64List t) => t.reduce((x, y) => x + y) / t.length;
  final ma = mean(a), mb = mean(b);
  var ab = 0.0, aa = 0.0, bb = 0.0;
  for (var i = 0; i < a.length; i++) {
    ab += (a[i] - ma) * (b[i] - mb);
    aa += (a[i] - ma) * (a[i] - ma);
    bb += (b[i] - mb) * (b[i] - mb);
  }
  return aa == 0 || bb == 0 ? 1 : ab / sqrt(aa * bb);
}
