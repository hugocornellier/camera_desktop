import 'dart:io';

import 'package:camera_desktop/camera_desktop.dart';
import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';

/// `CameraDesktopSettings.captureFormat`: listing a camera's formats and
/// capturing in exactly the one requested.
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

  /// Opens [camera] with its current settings, streams one `yuv420` frame
  /// and returns the active capture format and the frame's size.
  Future<(CameraDesktopActiveCaptureFormat?, int, int)> open(
    CameraDescription camera,
  ) async {
    final cameraId = await plugin.createCameraWithSettings(
      camera,
      const MediaSettings(resolutionPreset: ResolutionPreset.low),
    );
    try {
      await plugin.initializeCamera(
        cameraId,
        imageFormatGroup: ImageFormatGroup.yuv420,
      );
      final frame = await plugin
          .onStreamedFrameAvailable(cameraId)
          .first
          .timeout(const Duration(seconds: 20));
      return (plugin.activeCaptureFormat(cameraId), frame.width, frame.height);
    } finally {
      await plugin.dispose(cameraId);
    }
  }

  testWidgets('capture formats are listed and requested exactly', (
    tester,
  ) async {
    final all = await cameras();
    if (all.isEmpty) {
      markTestSkipped('No macOS camera.');
      return;
    }
    for (final camera in all) {
      expect(await plugin.supportsCaptureFormatSelection(camera), isTrue);
      final formats = await plugin.availableCaptureFormats(camera);
      // ignore: avoid_print
      print('[capture-format] ${camera.name}: ${formats.length} formats');
      expect(formats, isNotEmpty);
      addTearDown(() => plugin.setCameraSettings(camera, null));

      // Without a request: the preset's format, which covers its size.
      plugin.setCameraSettings(camera, null);
      final (presetFormat, _, _) = await open(camera);
      expect(presetFormat, isNotNull);
      expect(formats, contains(presetFormat!.format));

      // The smallest format of each encoding, at its highest rate.
      final byEncoding = <String, CameraDesktopCaptureFormat>{};
      for (final f in formats) {
        final best = byEncoding[f.rawEncoding];
        if (best == null || f.width * f.height < best.width * best.height) {
          byEncoding[f.rawEncoding] = f;
        }
      }
      for (final format in byEncoding.values) {
        plugin.setCameraSettings(
          camera,
          CameraDesktopSettings(
            captureFormat: CameraDesktopCaptureFormatRequest.of(
              format,
              frameRate: format.maxFrameRate,
            ),
          ),
        );
        final (active, width, height) = await open(camera);
        // ignore: avoid_print
        print(
          '[capture-format] ${camera.name}: asked $format, got $active, '
          'frames ${width}x$height',
        );
        expect(active?.format, format);
        expect(active?.frameRate, closeTo(format.maxFrameRate, 0.01));
        // Delivered at the format's own size, not the preset's.
        expect((width, height), (format.width, format.height));
      }

      // A size the camera doesn't offer: exact or fail.
      plugin.setCameraSettings(
        camera,
        const CameraDesktopSettings(
          captureFormat: CameraDesktopCaptureFormatRequest(
            width: 123,
            height: 45,
          ),
        ),
      );
      await expectLater(
        open(camera),
        throwsA(
          isA<CameraException>().having(
            (e) => e.code,
            'code',
            'capture_format_unavailable',
          ),
        ),
      );
    }
  }, timeout: const Timeout(Duration(minutes: 5)));
}
