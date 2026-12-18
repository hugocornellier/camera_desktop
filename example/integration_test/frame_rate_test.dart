import 'dart:async';
import 'dart:io';

import 'package:camera_desktop/camera_desktop.dart';
import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';

/// `MediaSettings.fps` sets the camera's frame rate, falling back to a
/// supported one.
///
/// macOS: runs on every connected camera, or only those whose names contain
/// one of `--dart-define=CAMERA_DESKTOP_TEST_CAMERAS=<name>,<name>`.
/// Delivered rates need good light: with auto exposure, some cameras slow
/// down in dim light whatever rate is set.
///
/// Linux and Windows: runs only on CI's virtual cameras, whose rates are
/// known, selected with `--dart-define=FRAME_RATE_TEST_CAMERA=<kind>`:
///
/// * `windows-fake`: the test-only fake camera (windows/fake_camera_source.h),
///   which offers 15, 30 and 60 fps and delivers the selected rate.
/// * `linux-loopback`: a v4l2loopback camera fed at 30 fps. The plugin's
///   GStreamer pipeline resamples (videorate) to the requested rate. Below
///   the camera's rate frames are dropped, so the request is delivered;
///   above it, the stream still delivers the camera's 30 fps.
///
/// `CameraDesktopSettings.fixedFrameRate` is held on the Windows fake camera
/// (it has the auto exposure priority control) and not on the v4l2loopback
/// camera (it has no such control).
const String _ciCamera = String.fromEnvironment('FRAME_RATE_TEST_CAMERA');

void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();

  final plugin = CameraPlatform.instance as CameraDesktopPlugin;

  Future<List<CameraDescription>> cameras() async {
    if (_ciCamera.isNotEmpty) {
      final all = await plugin.availableCameras();
      if (all.isEmpty) fail('FRAME_RATE_TEST_CAMERA set but no camera found');
      return [all.first];
    }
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

  /// Streams [cameraId] for [windows] one-second windows after a 1.5 s
  /// warm-up and returns the median of the windows' frame counts: the rate
  /// the camera runs at, with a one-off stall of a busy CI runner (half a
  /// second without frames now and then) left out.
  Future<double> steadyRate(int cameraId, {int windows = 5}) async {
    final warmUp = Stopwatch();
    final watch = Stopwatch();
    final counts = List<int>.filled(windows, 0);
    final done = Completer<void>();
    final sub = plugin.onStreamedFrameAvailable(cameraId).listen((_) {
      if (!warmUp.isRunning && !watch.isRunning) warmUp.start();
      if (warmUp.isRunning && warmUp.elapsedMilliseconds >= 1500) {
        warmUp.stop();
        watch.start();
        return;
      }
      if (!watch.isRunning) return;
      final window = watch.elapsedMicroseconds ~/ 1000000;
      if (window < windows) {
        counts[window]++;
      } else if (!done.isCompleted) {
        done.complete();
      }
    });
    try {
      await done.future.timeout(Duration(seconds: windows + 30));
    } finally {
      await sub.cancel();
    }
    final sorted = [...counts]..sort();
    return sorted[windows ~/ 2].toDouble();
  }

  /// Creates a camera with [fps] (null: not passed), streams it and returns
  /// the delivered rate.
  Future<double> deliveredRate(
    CameraDescription camera,
    int? fps,
    ResolutionPreset preset,
  ) async {
    final cameraId = await plugin.createCameraWithSettings(
      camera,
      MediaSettings(resolutionPreset: preset, fps: fps),
    );
    try {
      await plugin.initializeCamera(
        cameraId,
        imageFormatGroup: Platform.isMacOS
            ? ImageFormatGroup.yuv420
            : ImageFormatGroup.bgra8888,
      );
      final delivered = await measure(cameraId);
      // ignore: avoid_print
      print(
        '[frame-rate] ${camera.name}: asked ${fps ?? 'none'}, '
        'delivered ${delivered.toStringAsFixed(1)} fps',
      );
      return delivered;
    } finally {
      await plugin.dispose(cameraId);
    }
  }

  testWidgets('MediaSettings.fps sets the camera\'s frame rate', (
    tester,
  ) async {
    final all = await cameras();
    if (all.isEmpty) {
      markTestSkipped(
        'No camera (macOS), or no FRAME_RATE_TEST_CAMERA (Linux, Windows).',
      );
      return;
    }

    if (_ciCamera.isNotEmpty) {
      // The rate each request must give on CI's virtual camera (null: fps
      // not passed). Small sizes keep the runners' CPU out of the way.
      final Map<int?, double> expected = switch (_ciCamera) {
        // Offers 15, 30, 60. Not passed: the highest rate, as before.
        'windows-fake' => {null: 60, 15: 15, 30: 30, 60: 60, 50: 30, 10: 15},
        // Fed at 30: up to 30 as asked (default 30), above it 30.
        'linux-loopback' => {null: 30, 15: 15, 30: 30, 60: 30, 50: 30, 10: 10},
        _ => throw ArgumentError('Unknown FRAME_RATE_TEST_CAMERA $_ciCamera'),
      };
      final failures = <String>[];
      for (final MapEntry(key: fps, value: want) in expected.entries) {
        final got = await deliveredRate(all.first, fps, ResolutionPreset.low);
        if ((got - want).abs() > want * _ciTolerance) {
          failures.add(
            'asked ${fps ?? 'none'}: expected $want '
            '(+-${(_ciTolerance * 100).round()}%), got ${got.toStringAsFixed(1)}',
          );
        }
      }
      expect(failures, isEmpty);
      return;
    }

    for (final camera in all) {
      for (final requested in [15, 30, 50, 60]) {
        final fps = await deliveredRate(
          camera,
          requested,
          ResolutionPreset.high,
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
      }
    }
  }, timeout: const Timeout(Duration(minutes: 5)));

  testWidgets('CameraDesktopSettings.fixedFrameRate is reported', (
    tester,
  ) async {
    final all = Platform.isMacOS || _ciCamera.isNotEmpty
        ? await cameras()
        : const <CameraDescription>[];
    if (all.isEmpty) {
      markTestSkipped(
        'No camera (macOS), or no FRAME_RATE_TEST_CAMERA (Linux, Windows).',
      );
      return;
    }
    // CI's virtual cameras: whether a fixed rate is held, and the rate
    // delivered when fps is not passed (as in the test above).
    final ({bool held, double defaultRate})? ci = switch (_ciCamera) {
      '' => null,
      'windows-fake' => (held: true, defaultRate: 60),
      'linux-loopback' => (held: false, defaultRate: 30),
      _ => throw ArgumentError('Unknown FRAME_RATE_TEST_CAMERA $_ciCamera'),
    };
    for (final camera in all) {
      // fps null: hold the format's own rate (30 on every camera tested).
      for (final (fixed, fps) in [(false, 30), (true, 30), (true, null)]) {
        plugin.setCameraSettings(
          camera,
          CameraDesktopSettings(fixedFrameRate: fixed),
        );
        final cameraId = await plugin.createCameraWithSettings(
          camera,
          MediaSettings(
            resolutionPreset: ci == null
                ? ResolutionPreset.high
                : ResolutionPreset.low,
            fps: fps,
          ),
        );
        try {
          expect(plugin.isFrameRateFixed(cameraId), isNull);
          await plugin.initializeCamera(cameraId);
          final held = plugin.isFrameRateFixed(cameraId);
          final delivered = await steadyRate(cameraId);
          // ignore: avoid_print
          print(
            '[frame-rate] ${camera.name}: fixedFrameRate $fixed, '
            'fps ${fps ?? 'none'}, held $held, '
            'delivered ${delivered.toStringAsFixed(1)} fps',
          );
          if (ci != null) {
            expect(held, fixed && ci.held);
            // Holding the rate doesn't change the rate itself.
            final want = fps?.toDouble() ?? ci.defaultRate;
            expect(delivered, closeTo(want, want * _ciTolerance));
          } else if (!fixed) {
            expect(held, isFalse);
          } else if (held == true) {
            // Held (built-in cameras and Continuity Camera): the rate, even
            // in dim light.
            expect(delivered, greaterThan(30 * 0.85));
          }
          // Not held (external cameras): their own auto exposure may still
          // slow them down.
        } finally {
          await plugin.dispose(cameraId);
          plugin.setCameraSettings(camera, null);
        }
      }
    }
  }, timeout: const Timeout(Duration(minutes: 5)));
}

/// Relative tolerance of the delivered rate on CI's virtual cameras.
const double _ciTolerance = 0.15;
