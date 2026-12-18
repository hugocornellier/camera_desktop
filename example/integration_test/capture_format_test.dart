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
///
/// Linux and Windows: runs only on CI's virtual cameras, whose formats are
/// known, selected with `--dart-define=CAPTURE_FORMAT_TEST_CAMERA=<kind>`:
///
/// * `windows-fake`: the test-only fake camera (windows/fake_camera_source.h):
///   YUY2 640x480 and 320x240 at 30, 15 and 60 fps, then 160x120 in YUY2 at
///   15 and in NV12 at 15 and 30.
/// * `linux-loopback`: two v4l2loopback cameras, "CI Camera A" fed YUY2
///   640x480 at 30 fps and "CI Camera B" fed motion JPEG 320x240 at 15 fps.
///   With exclusive_caps=1 each lists only the format it is fed.
const String _ciCamera = String.fromEnvironment('CAPTURE_FORMAT_TEST_CAMERA');

void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();

  final plugin = CameraPlatform.instance as CameraDesktopPlugin;

  Future<List<CameraDescription>> cameras() async {
    if (!Platform.isMacOS || _ciCamera.isNotEmpty) return const [];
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
    CameraDescription camera, {
    int? fps,
  }) async {
    final cameraId = await plugin.createCameraWithSettings(
      camera,
      MediaSettings(resolutionPreset: ResolutionPreset.low, fps: fps),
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

  /// Opens [camera] with [request] and checks it captures in [expected] at
  /// [rate], delivering frames at [expected]'s size.
  Future<void> expectFormat(
    CameraDescription camera,
    CameraDesktopCaptureFormatRequest request,
    CameraDesktopCaptureFormat expected,
    double rate, {
    int? fps,
  }) async {
    plugin.setCameraSettings(
      camera,
      CameraDesktopSettings(captureFormat: request),
    );
    final (active, width, height) = await open(camera, fps: fps);
    // ignore: avoid_print
    print(
      '[capture-format] ${camera.name}: asked $request'
      '${fps == null ? '' : ' (MediaSettings.fps $fps)'}, got $active, '
      'frames ${width}x$height',
    );
    expect(active?.format, expected, reason: '$request');
    expect(active?.frameRate, closeTo(rate, 0.01), reason: '$request');
    expect((width, height), (expected.width, expected.height));
  }

  Future<void> expectUnavailable(
    CameraDescription camera,
    CameraDesktopCaptureFormatRequest request,
  ) async {
    plugin.setCameraSettings(
      camera,
      CameraDesktopSettings(captureFormat: request),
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
      reason: '$request',
    );
  }

  CameraDesktopCaptureFormat format(
    CameraDesktopCaptureEncoding? encoding,
    String raw,
    int width,
    int height,
    List<double> rates,
  ) => CameraDesktopCaptureFormat(
    width: width,
    height: height,
    encoding: encoding,
    rawEncoding: raw,
    frameRateRanges: [for (final r in rates) CameraDesktopFrameRateRange(r, r)],
  );

  Future<CameraDescription> ciCamera(String name) async {
    final all = await plugin.availableCameras();
    // ignore: avoid_print
    print('[capture-format] cameras: ${all.map((c) => c.name).join(', ')}');
    return all.firstWhere(
      (c) => c.name.contains(name),
      orElse: () => fail('No camera named "$name"'),
    );
  }

  testWidgets('the Windows fake camera lists and captures its formats', (
    tester,
  ) async {
    final camera = await ciCamera('');
    addTearDown(() => plugin.setCameraSettings(camera, null));
    expect(await plugin.supportsCaptureFormatSelection(camera), isTrue);
    final formats = await plugin.availableCaptureFormats(camera);
    // ignore: avoid_print
    print('[capture-format] ${camera.name}: ${formats.join('; ')}');
    const yuy2 = CameraDesktopCaptureEncoding.yuy2;
    const nv12 = CameraDesktopCaptureEncoding.nv12;
    final yuy2Vga = format(yuy2, 'YUY2', 640, 480, [30, 15, 60]);
    final yuy2Qvga = format(yuy2, 'YUY2', 320, 240, [30, 15, 60]);
    final yuy2Small = format(yuy2, 'YUY2', 160, 120, [15]);
    final nv12Small = format(nv12, 'NV12', 160, 120, [15, 30]);
    expect(formats, [yuy2Vga, yuy2Qvga, yuy2Small, nv12Small]);

    // Without a request: the low preset's format, at its highest rate.
    plugin.setCameraSettings(camera, null);
    final (preset, _, _) = await open(camera);
    expect(preset?.format, yuy2Qvga);
    expect(preset?.frameRate, closeTo(60, 0.01));

    // Exactly the one asked for, by its raw code.
    await expectFormat(
      camera,
      CameraDesktopCaptureFormatRequest.of(nv12Small, frameRate: 30),
      nv12Small,
      30,
    );
    // Two formats of one size: the first that supports the rate...
    await expectFormat(
      camera,
      const CameraDesktopCaptureFormatRequest(
        width: 160,
        height: 120,
        frameRate: 30,
      ),
      nv12Small,
      30,
    );
    // ...also when MediaSettings.fps sets it...
    await expectFormat(
      camera,
      const CameraDesktopCaptureFormatRequest(width: 160, height: 120),
      nv12Small,
      30,
      fps: 30,
    );
    // ...else the first, at its highest rate below the request.
    await expectFormat(
      camera,
      const CameraDesktopCaptureFormatRequest(width: 160, height: 120),
      yuy2Small,
      15,
    );
    await expectFormat(
      camera,
      const CameraDesktopCaptureFormatRequest(
        width: 160,
        height: 120,
        frameRate: 60,
      ),
      yuy2Small,
      15,
    );
    // An encoding, at the highest of its rates below the request.
    await expectFormat(
      camera,
      const CameraDesktopCaptureFormatRequest(
        width: 160,
        height: 120,
        encoding: nv12,
        frameRate: 20,
      ),
      nv12Small,
      15,
    );
    // The raw code wins over the common name.
    await expectFormat(
      camera,
      const CameraDesktopCaptureFormatRequest(
        width: 320,
        height: 240,
        encoding: nv12,
        rawEncoding: 'YUY2',
      ),
      yuy2Qvga,
      60,
    );
    // Exact or fail.
    await expectUnavailable(
      camera,
      const CameraDesktopCaptureFormatRequest(
        width: 320,
        height: 240,
        encoding: nv12,
      ),
    );
    await expectUnavailable(
      camera,
      const CameraDesktopCaptureFormatRequest(width: 123, height: 45),
    );
  }, skip: _ciCamera != 'windows-fake');

  testWidgets('the Linux loopback cameras list and capture their formats', (
    tester,
  ) async {
    final a = await ciCamera('CI Camera A');
    final b = await ciCamera('CI Camera B');
    addTearDown(() => plugin.setCameraSettings(a, null));
    addTearDown(() => plugin.setCameraSettings(b, null));
    for (final camera in [a, b]) {
      expect(await plugin.supportsCaptureFormatSelection(camera), isTrue);
    }
    final aFormats = await plugin.availableCaptureFormats(a);
    final bFormats = await plugin.availableCaptureFormats(b);
    // ignore: avoid_print
    print('[capture-format] ${a.name}: ${aFormats.join('; ')}');
    // ignore: avoid_print
    print('[capture-format] ${b.name}: ${bFormats.join('; ')}');
    final yuyv = format(CameraDesktopCaptureEncoding.yuy2, 'YUYV', 640, 480, [
      30,
    ]);
    expect(aFormats, [yuyv]);
    // Motion JPEG: v4l2loopback stores the pixel format v4l2sink picks for
    // image/jpeg, MJPG or JPEG.
    expect(bFormats, hasLength(1));
    final mjpeg = bFormats.single;
    expect(mjpeg.encoding, CameraDesktopCaptureEncoding.mjpeg);
    expect(mjpeg.rawEncoding, anyOf('MJPG', 'JPEG'));
    expect((mjpeg.width, mjpeg.height), (320, 240));
    expect(mjpeg.frameRateRanges, [const CameraDesktopFrameRateRange(15, 15)]);

    // Without a request: the format the preset's pipeline negotiated.
    plugin.setCameraSettings(a, null);
    final (preset, _, _) = await open(a);
    expect(preset?.format, yuyv);
    expect(preset?.frameRate, closeTo(30, 0.01));

    await expectFormat(
      a,
      const CameraDesktopCaptureFormatRequest(width: 640, height: 480),
      yuyv,
      30,
    );
    // A rate below every one the format has: its lowest.
    await expectFormat(
      a,
      const CameraDesktopCaptureFormatRequest(
        width: 640,
        height: 480,
        encoding: CameraDesktopCaptureEncoding.yuy2,
        frameRate: 15,
      ),
      yuyv,
      30,
    );
    // Motion JPEG, decoded by the pipeline, at the format's own size.
    await expectFormat(
      b,
      CameraDesktopCaptureFormatRequest.of(mjpeg, frameRate: 15),
      mjpeg,
      15,
    );
    // Exact or fail.
    await expectUnavailable(
      a,
      const CameraDesktopCaptureFormatRequest(
        width: 640,
        height: 480,
        encoding: CameraDesktopCaptureEncoding.mjpeg,
      ),
    );
    await expectUnavailable(
      a,
      const CameraDesktopCaptureFormatRequest(width: 320, height: 240),
    );
  }, skip: _ciCamera != 'linux-loopback');
}
