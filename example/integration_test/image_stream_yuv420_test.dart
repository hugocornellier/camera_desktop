import 'dart:async';
import 'dart:io';

import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';
import 'package:camera_desktop/camera_desktop.dart';

/// End-to-end check of `ImageFormatGroup.yuv420` image streams, using the real
/// plugin and a real camera.
///
/// On macOS the frames must match `camera_avfoundation`'s yuv420 frames on
/// iOS: bi-planar 4:2:0 video range (`raw` 875704438, '420v'), plane 0 the
/// full-resolution luma (Y) plane, plane 1 the interleaved CbCr plane at half
/// resolution. Both delivery paths are covered: the FFI fast path (default)
/// and the MethodChannel fallback (forced by making the poller factory return
/// null). With `CameraDesktopYuvRange.full` the frames are full range instead
/// (`raw` 875704422, '420f'), with the same layout. Other platforms ignore the
/// request and keep streaming BGRA.
void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();

  for (final (useFfi, range) in <(bool, CameraDesktopYuvRange)>[
    (true, CameraDesktopYuvRange.video),
    (false, CameraDesktopYuvRange.video),
    (true, CameraDesktopYuvRange.full),
    (false, CameraDesktopYuvRange.full),
  ]) {
    final path =
        '${useFfi ? 'FFI' : 'MethodChannel fallback'}, ${range.name} range';

    testWidgets('yuv420 image stream frames ($path)', (
      WidgetTester tester,
    ) async {
      final plugin = CameraPlatform.instance as CameraDesktopPlugin;

      var pollerCreated = false;
      final defaultFactory = plugin.imageStreamPollerFactory;
      plugin.imageStreamPollerFactory = (handle) {
        if (!useFfi) return null;
        final poller = defaultFactory(handle);
        pollerCreated = poller != null;
        return poller;
      };
      addTearDown(() => plugin.imageStreamPollerFactory = defaultFactory);

      final cameras = await plugin.availableCameras();
      if (cameras.isEmpty) {
        markTestSkipped('No camera available on this machine.');
        return;
      }

      plugin.setCameraSettings(
        cameras.first,
        CameraDesktopSettings(yuv420Range: range),
      );
      addTearDown(() => plugin.setCameraSettings(cameras.first, null));
      final cameraId = await plugin.createCameraWithSettings(
        cameras.first,
        const MediaSettings(resolutionPreset: ResolutionPreset.low),
      );
      await plugin.initializeCamera(
        cameraId,
        imageFormatGroup: ImageFormatGroup.yuv420,
      );

      // Skip the first few frames so any start-up frames are ignored.
      final frames = <CameraImageData>[];
      final gotFrames = Completer<void>();
      final sub = plugin.onStreamedFrameAvailable(cameraId).listen((frame) {
        frames.add(frame);
        if (frames.length == 5 && !gotFrames.isCompleted) gotFrames.complete();
      });

      try {
        await gotFrames.future.timeout(const Duration(seconds: 30));
      } finally {
        await sub.cancel();
        await plugin.dispose(cameraId);
      }

      if (useFfi) {
        expect(pollerCreated, isTrue, reason: 'FFI fast path should be used');
      }

      final frame = frames.last;
      // ignore: avoid_print
      print(
        '[yuv420-test] $path ${frame.width}x${frame.height} '
        'group=${frame.format.group} raw=${frame.format.raw} planes='
        '${frame.planes.map((p) => '${p.width}x${p.height}/${p.bytesPerRow}')}',
      );

      if (!Platform.isMacOS) {
        expect(frame.format.group, ImageFormatGroup.bgra8888);
        return;
      }

      expect(frame.format.group, ImageFormatGroup.yuv420);
      expect(
        frame.format.raw,
        range == CameraDesktopYuvRange.full ? 875704422 : 875704438,
      );
      expect(frame.planes, hasLength(2));
      final [y, cbcr] = frame.planes;

      expect(y.width, frame.width);
      expect(y.height, frame.height);
      expect(y.bytesPerPixel, 1);
      expect(y.bytesPerRow, greaterThanOrEqualTo(frame.width));
      expect(y.bytes.length, y.bytesPerRow * frame.height);

      final chromaWidth = (frame.width + 1) ~/ 2;
      final chromaHeight = (frame.height + 1) ~/ 2;
      expect(cbcr.width, chromaWidth);
      expect(cbcr.height, chromaHeight);
      expect(cbcr.bytesPerPixel, 2);
      expect(cbcr.bytesPerRow, greaterThanOrEqualTo(chromaWidth * 2));
      expect(cbcr.bytes.length, cbcr.bytesPerRow * chromaHeight);

      // A camera picture is not flat. (Video range nominally puts luma in
      // [16, 235], but cameras use some of the head- and footroom.)
      var min = 255, max = 0;
      for (var row = 0; row < frame.height; row++) {
        for (var x = 0; x < frame.width; x++) {
          final v = y.bytes[row * y.bytesPerRow + x];
          if (v < min) min = v;
          if (v > max) max = v;
        }
      }
      // ignore: avoid_print
      print('[yuv420-test] $path luma range [$min, $max]');
      expect(max, greaterThan(min));
    }, timeout: const Timeout(Duration(seconds: 90)));
  }

  for (final range in CameraDesktopYuvRange.values) {
    testWidgets('photos and recordings work with yuv420 capture '
        '(${range.name} range)', (WidgetTester tester) async {
      final plugin = CameraPlatform.instance as CameraDesktopPlugin;
      final cameras = await plugin.availableCameras();
      if (cameras.isEmpty) {
        markTestSkipped('No camera available on this machine.');
        return;
      }
      plugin.setCameraSettings(
        cameras.first,
        CameraDesktopSettings(yuv420Range: range),
      );
      addTearDown(() => plugin.setCameraSettings(cameras.first, null));
      final cameraId = await plugin.createCameraWithSettings(
        cameras.first,
        const MediaSettings(resolutionPreset: ResolutionPreset.low),
      );
      try {
        await plugin.initializeCamera(
          cameraId,
          imageFormatGroup: ImageFormatGroup.yuv420,
        );

        final photo = await plugin.takePicture(cameraId);
        final jpeg = await photo.readAsBytes();
        expect(jpeg.take(2), [0xFF, 0xD8], reason: 'JPEG start-of-image');

        await plugin.startVideoRecording(cameraId);
        await Future<void>.delayed(const Duration(seconds: 2));
        final video = await plugin.stopVideoRecording(cameraId);
        final videoLength = await video.length();
        // ignore: avoid_print
        print(
          '[yuv420-test] ${range.name} range: photo ${jpeg.length} bytes, '
          'video $videoLength bytes',
        );
        expect(videoLength, greaterThan(1000));
      } finally {
        await plugin.dispose(cameraId);
      }
    }, timeout: const Timeout(Duration(seconds: 90)));
  }
}
