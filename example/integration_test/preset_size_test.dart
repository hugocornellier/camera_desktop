import 'dart:io';

import 'package:camera_desktop/camera_desktop.dart';
import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';

/// `ResolutionPreset`: every preset selects the same size on every platform,
/// as the `camera_platform_interface` docs give them (low ~240p, medium
/// ~480p, high ~720p, veryHigh ~1080p, ultraHigh ~2160p, max the highest),
/// and frames arrive at that size.
///
/// The rule (capture_format::PresetMode on Linux and Windows,
/// CaptureFormatChooser.presetFormat on macOS): only formats wider than tall
/// count, unless the camera has none. Of those, the biggest (tallest, then
/// widest) at most the preset's height that reaches 15 fps; else the biggest
/// at most that height; else the smallest. At that size, the highest rate.
///
/// macOS: runs on every connected camera, or only those whose names contain
/// one of `--dart-define=CAMERA_DESKTOP_TEST_CAMERAS=<name>,<name>`, and
/// checks each preset against the rule over the camera's listed formats.
///
/// Linux and Windows: runs only on CI's virtual cameras, selected with
/// `--dart-define=PRESET_SIZE_TEST_CAMERA=<kind>`:
///
/// * `windows-fake-large`: the test-only fake camera
///   (windows/fake_camera_source.h) with
///   `CAMERA_DESKTOP_FAKE_CAMERA_LARGE_SIZES=1`, which adds NV12 sizes up to
///   5000x4000, so every preset has a size of its own. Checked against a
///   fixed table.
/// * `linux-loopback`: the two v4l2loopback cameras of the capture format
///   test, one format each. Checked against the rule.
const String _ciCamera = String.fromEnvironment('PRESET_SIZE_TEST_CAMERA');

/// The tallest frame each preset selects.
const Map<ResolutionPreset, int?> _maxHeight = {
  ResolutionPreset.low: 240,
  ResolutionPreset.medium: 480,
  ResolutionPreset.high: 720,
  ResolutionPreset.veryHigh: 1080,
  ResolutionPreset.ultraHigh: 2160,
  ResolutionPreset.max: null,
};

/// The size [preset] selects among [formats], by the rule above, and the
/// highest rate at that size.
((int, int), double) _expected(
  List<CameraDesktopCaptureFormat> formats,
  ResolutionPreset preset,
) {
  final limit = _maxHeight[preset];
  final anyLandscape = formats.any((f) => f.width > f.height);
  final counted = [
    for (final f in formats)
      if (!anyLandscape || f.width > f.height) f,
  ];
  bool bigger(CameraDesktopCaptureFormat a, CameraDesktopCaptureFormat b) =>
      a.height != b.height ? a.height > b.height : a.width > b.width;
  CameraDesktopCaptureFormat? best(
    Iterable<CameraDesktopCaptureFormat> eligible,
    bool Function(CameraDesktopCaptureFormat, CameraDesktopCaptureFormat)
    better,
  ) {
    CameraDesktopCaptureFormat? found;
    for (final f in eligible) {
      if (found == null || better(f, found)) found = f;
    }
    return found;
  }

  final fitting = counted.where((f) => limit == null || f.height <= limit);
  final chosen =
      best(fitting.where((f) => f.maxFrameRate >= 15), bigger) ??
      best(fitting, bigger) ??
      best(counted, (a, b) => bigger(b, a))!;
  var rate = 0.0;
  for (final f in counted) {
    if (f.width == chosen.width &&
        f.height == chosen.height &&
        f.maxFrameRate > rate) {
      rate = f.maxFrameRate;
    }
  }
  return ((chosen.width, chosen.height), rate);
}

void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();

  final plugin = CameraPlatform.instance as CameraDesktopPlugin;

  Future<List<CameraDescription>> cameras() async {
    final all = await plugin.availableCameras();
    // ignore: avoid_print
    print('[preset-size] cameras: ${all.map((c) => c.name).join(', ')}');
    if (_ciCamera == 'linux-loopback') {
      return [
        for (final c in all)
          if (c.name.contains('CI Camera')) c,
      ];
    }
    if (_ciCamera.isNotEmpty || !Platform.isMacOS) return const [];
    const only = String.fromEnvironment('CAMERA_DESKTOP_TEST_CAMERAS');
    final names = only
        .split(',')
        .map((n) => n.trim())
        .where((n) => n.isNotEmpty);
    if (names.isEmpty) return all;
    return [
      for (final c in all)
        if (names.any(c.name.contains)) c,
    ];
  }

  /// Opens [camera] at [preset] and returns the active capture format, the
  /// preview size and the first streamed frame's size.
  Future<(CameraDesktopActiveCaptureFormat?, (int, int), (int, int))> open(
    CameraDescription camera,
    ResolutionPreset preset,
  ) async {
    final cameraId = await plugin.createCameraWithSettings(
      camera,
      MediaSettings(resolutionPreset: preset),
    );
    try {
      final initialized = plugin.onCameraInitialized(cameraId).first;
      await plugin.initializeCamera(
        cameraId,
        imageFormatGroup: ImageFormatGroup.yuv420,
      );
      final event = await initialized.timeout(const Duration(seconds: 20));
      final frame = await plugin
          .onStreamedFrameAvailable(cameraId)
          .first
          .timeout(const Duration(seconds: 20));
      final active = plugin.activeCaptureFormat(cameraId);
      // ignore: avoid_print
      print(
        '[preset-size] ${camera.name} ${preset.name}: $active, preview '
        '${event.previewWidth.round()}x${event.previewHeight.round()}, '
        'frames ${frame.width}x${frame.height}',
      );
      return (
        active,
        (event.previewWidth.round(), event.previewHeight.round()),
        (frame.width, frame.height),
      );
    } finally {
      await plugin.dispose(cameraId);
    }
  }

  testWidgets('every preset selects the size the rule gives', (tester) async {
    final all = await cameras();
    if (all.isEmpty) {
      markTestSkipped('No camera to check.');
      return;
    }
    for (final camera in all) {
      plugin.setCameraSettings(camera, null);
      final formats = await plugin.availableCaptureFormats(camera);
      // ignore: avoid_print
      print('[preset-size] ${camera.name}: ${formats.join('; ')}');
      expect(formats, isNotEmpty);
      for (final preset in ResolutionPreset.values) {
        final (size, rate) = _expected(formats, preset);
        final (active, preview, frames) = await open(camera, preset);
        final reason = '${camera.name} ${preset.name}';
        expect(active, isNotNull, reason: reason);
        expect(
          (active!.format.width, active.format.height),
          size,
          reason: reason,
        );
        expect(active.frameRate, closeTo(rate, 0.01), reason: reason);
        expect(preview, size, reason: reason);
        expect(frames, size, reason: reason);
      }
    }
  }, timeout: const Timeout(Duration(minutes: 10)));

  testWidgets('the Windows fake camera with large sizes, preset by preset', (
    tester,
  ) async {
    final camera = (await plugin.availableCameras()).first;
    plugin.setCameraSettings(camera, null);
    final formats = await plugin.availableCaptureFormats(camera);
    // ignore: avoid_print
    print('[preset-size] ${camera.name}: ${formats.join('; ')}');
    expect(
      formats.map((f) => (f.width, f.height)),
      containsAll([(1920, 1080), (5000, 4000), (3840, 2160), (4000, 3000)]),
      reason: 'CAMERA_DESKTOP_FAKE_CAMERA_LARGE_SIZES=1 not set',
    );
    // 5000x4000 runs at 5 fps, below the 15 max needs.
    const expected = {
      ResolutionPreset.low: ((320, 240), 60.0),
      ResolutionPreset.medium: ((640, 480), 60.0),
      ResolutionPreset.high: ((1280, 720), 30.0),
      ResolutionPreset.veryHigh: ((1920, 1080), 30.0),
      ResolutionPreset.ultraHigh: ((3840, 2160), 15.0),
      ResolutionPreset.max: ((4000, 3000), 15.0),
    };
    for (final MapEntry(key: preset, value: (size, rate)) in expected.entries) {
      // The fixed table and the rule agree.
      expect(_expected(formats, preset), (size, rate), reason: preset.name);
      final (active, preview, frames) = await open(camera, preset);
      expect(
        (active?.format.width, active?.format.height),
        size,
        reason: preset.name,
      );
      expect(active?.frameRate, closeTo(rate, 0.01), reason: preset.name);
      expect(preview, size, reason: preset.name);
      expect(frames, size, reason: preset.name);
    }
  }, skip: _ciCamera != 'windows-fake-large');
}
