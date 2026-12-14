import 'dart:async';
import 'dart:io';

import 'package:camera_desktop/camera_desktop.dart';
import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';

/// macOS: `MediaSettings.fps` sets the camera's frame rate, falling back to a
/// supported one. Runs on every connected camera, or only those whose names
/// contain one of `--dart-define=CAMERA_DESKTOP_TEST_CAMERAS=<name>,<name>`.
///
/// Delivered rates need good light: with auto exposure, some cameras slow
/// down in dim light whatever rate is set.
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

  /// Streams [cameraId] for [seconds] after a 1.5 s warm-up (a Continuity
  /// Camera takes a moment to change rate) and returns the frames per second
  /// delivered.
  Future<double> measure(int cameraId, {double seconds = 3}) async {
    final warmUp = Stopwatch();
    final watch = Stopwatch();
    var counted = 0;
    final done = Completer<void>();
    final sub = plugin.onStreamedFrameAvailable(cameraId).listen((_) {
      if (!warmUp.isRunning && !watch.isRunning) warmUp.start();
      if (warmUp.isRunning && warmUp.elapsedMilliseconds >= 1500) {
        warmUp.stop();
        watch.start();
        return;
      }
      if (watch.isRunning) counted++;
      if (watch.elapsedMicroseconds > seconds * 1e6 && !done.isCompleted) {
        done.complete();
      }
    });
    try {
      await done.future.timeout(Duration(seconds: (seconds + 30).round()));
    } finally {
      await sub.cancel();
    }
    return counted / (watch.elapsedMicroseconds / 1e6);
  }

  testWidgets('MediaSettings.fps sets the camera\'s frame rate', (
    tester,
  ) async {
    final all = await cameras();
    if (all.isEmpty) {
      markTestSkipped('No camera (or not macOS).');
      return;
    }
    for (final camera in all) {
      for (final requested in [15, 30, 50, 60]) {
        final cameraId = await plugin.createCameraWithSettings(
          camera,
          MediaSettings(
            resolutionPreset: ResolutionPreset.high,
            fps: requested,
          ),
        );
        try {
          await plugin.initializeCamera(
            cameraId,
            imageFormatGroup: ImageFormatGroup.yuv420,
          );
          final fps = await measure(cameraId);
          // ignore: avoid_print
          print(
            '[frame-rate] ${camera.name}: asked $requested, '
            'delivered ${fps.toStringAsFixed(1)} fps',
          );
          if (requested <= 30) {
            // Every camera tested supports 15 and 30 (their usual default is
            // 30, so 15 shows the rate is applied).
            expect(fps, closeTo(requested, requested * 0.15));
          } else {
            // The requested rate, or a fallback below it (at least 30).
            expect(fps, lessThan(requested * 1.15));
            expect(fps, greaterThan(30 * 0.85));
          }
        } finally {
          await plugin.dispose(cameraId);
        }
      }
    }
  }, timeout: const Timeout(Duration(minutes: 5)));
}
