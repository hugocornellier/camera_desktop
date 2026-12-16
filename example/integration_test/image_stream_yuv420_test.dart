import 'dart:async';
import 'dart:io';

import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';
import 'package:camera_desktop/camera_desktop.dart';

/// End-to-end check of `ImageFormatGroup.yuv420` image streams, using the real
/// plugin and a real camera.
///
/// On every platform the frames must match `camera_avfoundation`'s yuv420
/// frames on iOS: bi-planar 4:2:0 video range (`raw` 875704438, '420v'),
/// plane 0 the full-resolution luma (Y) plane, plane 1 the interleaved CbCr
/// plane at half resolution. Both delivery paths are covered: the FFI fast
/// path (default) and the MethodChannel fallback (forced by making the poller
/// factory return null). With `CameraDesktopYuvRange.full`, set through
/// `setCameraSettings`, the frames are full range instead (`raw` 875704422,
/// '420f'), with the same layout.
///
/// In CI the camera is a solid red picture (v4l2loopback on Linux, the fake
/// camera on Windows) and the test runs with
/// `--dart-define=EXPECT_RED_CAMERA=true`, which also checks the BT.601 values
/// of red in each range. Without it (a real camera) the picture must not be
/// flat.
const bool _expectRedCamera = bool.fromEnvironment('EXPECT_RED_CAMERA');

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
    final fullRange = range == CameraDesktopYuvRange.full;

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
        if (_expectRedCamera) fail('EXPECT_RED_CAMERA set but no camera found');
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

      expect(frame.format.group, ImageFormatGroup.yuv420);
      expect(frame.format.raw, fullRange ? 875704422 : 875704438);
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

      if (!Platform.isMacOS) {
        // Linux and Windows write tight planes, like the FFI header says.
        expect(y.bytesPerRow, frame.width);
        expect(cbcr.bytesPerRow, chromaWidth * 2);
      }

      // Luma and chroma ranges over the whole frame.
      var min = 255, max = 0, sumY = 0;
      for (var row = 0; row < frame.height; row++) {
        for (var x = 0; x < frame.width; x++) {
          final v = y.bytes[row * y.bytesPerRow + x];
          if (v < min) min = v;
          if (v > max) max = v;
          sumY += v;
        }
      }
      var minC = 255, maxC = 0, sumCb = 0, sumCr = 0;
      for (var row = 0; row < chromaHeight; row++) {
        for (var x = 0; x < chromaWidth; x++) {
          final cb = cbcr.bytes[row * cbcr.bytesPerRow + x * 2];
          final cr = cbcr.bytes[row * cbcr.bytesPerRow + x * 2 + 1];
          for (final c in [cb, cr]) {
            if (c < minC) minC = c;
            if (c > maxC) maxC = c;
          }
          sumCb += cb;
          sumCr += cr;
        }
      }
      final meanY = sumY ~/ (frame.width * frame.height);
      final meanCb = sumCb ~/ (chromaWidth * chromaHeight);
      final meanCr = sumCr ~/ (chromaWidth * chromaHeight);
      // ignore: avoid_print
      print(
        '[yuv420-test] $path luma range [$min, $max] mean $meanY, '
        'chroma range [$minC, $maxC] means Cb $meanCb Cr $meanCr',
      );

      if (!Platform.isMacOS && !fullRange) {
        // Linux and Windows convert from RGB, so video range frames stay in
        // the nominal ranges. (Camera-made frames on macOS may use some of
        // the head- and footroom.)
        expect(min, greaterThanOrEqualTo(16), reason: 'video range luma');
        expect(max, lessThanOrEqualTo(235), reason: 'video range luma');
        expect(minC, greaterThanOrEqualTo(16), reason: 'video range chroma');
        expect(maxC, lessThanOrEqualTo(240), reason: 'video range chroma');
      }

      if (_expectRedCamera) {
        // BT.601 red: video range Y 81, Cb 90, Cr 240; full range Y 76,
        // Cb 85, Cr 255. The margin covers the camera's own YUV to RGB step.
        final (wantY, wantCb, wantCr) = fullRange
            ? (76, 85, 255)
            : (81, 90, 240);
        expect(meanY, inInclusiveRange(wantY - 8, wantY + 8), reason: 'Y');
        expect(
          meanCb,
          inInclusiveRange(wantCb - 10, wantCb + 10),
          reason: 'Cb',
        );
        expect(
          meanCr,
          inInclusiveRange(wantCr - 10, wantCr + 10 > 255 ? 255 : wantCr + 10),
          reason: 'Cr',
        );
        // A solid picture is flat.
        expect(max - min, lessThanOrEqualTo(8), reason: 'flat luma');
      } else {
        // A camera picture is not flat.
        expect(max, greaterThan(min));
      }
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

        // Take the photo while a yuv420 stream runs, after its first frame,
        // so the camera is delivering frames and the stream conversion is
        // active.
        final firstFrame = Completer<CameraImageData>();
        final sub = plugin.onStreamedFrameAvailable(cameraId).listen((frame) {
          if (!firstFrame.isCompleted) firstFrame.complete(frame);
        });
        final CameraImageData frame;
        final List<int> jpeg;
        try {
          frame = await firstFrame.future.timeout(const Duration(seconds: 20));
          final photo = await plugin.takePicture(cameraId);
          jpeg = await photo.readAsBytes();
        } finally {
          await sub.cancel();
        }
        expect(frame.format.group, ImageFormatGroup.yuv420);
        expect(
          frame.format.raw,
          range == CameraDesktopYuvRange.full ? 875704422 : 875704438,
        );
        expect(jpeg.take(2), [0xFF, 0xD8], reason: 'JPEG start-of-image');
        // ignore: avoid_print
        print(
          '[yuv420-test] ${range.name} range: photo ${jpeg.length} bytes '
          'during a yuv420 stream',
        );

        // Recording is only checked on macOS: the Linux CI runner has no
        // H.264 encoder (GStreamer's x264enc), and this repo's CI does not
        // record on Windows. On Linux and Windows the recording path never
        // reads the stream format, so yuv420 cannot change it.
        if (Platform.isMacOS) {
          await plugin.startVideoRecording(cameraId);
          await Future<void>.delayed(const Duration(seconds: 2));
          final video = await plugin.stopVideoRecording(cameraId);
          final videoLength = await video.length();
          // ignore: avoid_print
          print('[yuv420-test] ${range.name} range: video $videoLength bytes');
          expect(videoLength, greaterThan(1000));
        }
      } finally {
        await plugin.dispose(cameraId);
      }
    }, timeout: const Timeout(Duration(seconds: 90)));
  }
}
