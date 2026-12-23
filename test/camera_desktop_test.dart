import 'dart:async';

import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:camera_desktop/camera_desktop.dart';
import 'package:camera_desktop/src/image_stream_ffi.dart';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('CameraDesktopPlugin', () {
    late CameraDesktopPlugin plugin;
    late MethodChannel channel;
    final List<MethodCall> log = <MethodCall>[];

    setUp(() {
      channel = const MethodChannel('plugins.flutter.io/camera_desktop');
      plugin = CameraDesktopPlugin(channel: channel);
      log.clear();

      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(channel, (MethodCall call) async {
            log.add(call);
            switch (call.method) {
              case 'availableCameras':
                return <Map<String, dynamic>>[
                  {
                    'name': 'Test Camera (/dev/video0)',
                    'lensDirection': 2,
                    'sensorOrientation': 0,
                  },
                ];
              case 'create':
                return {'cameraId': 1, 'textureId': 42};
              case 'initialize':
                return {'previewWidth': 1280.0, 'previewHeight': 720.0};
              case 'takePicture':
                return '/tmp/test.jpg';
              case 'startVideoRecording':
                return null;
              case 'stopVideoRecording':
                return {'path': '/tmp/test_video.mp4', 'framesDropped': 0};
              case 'startImageStream':
              case 'stopImageStream':
              case 'dispose':
              case 'pausePreview':
              case 'resumePreview':
                return null;
              default:
                return null;
            }
          });
    });

    tearDown(() {
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(channel, null);
    });

    test('registerWith sets CameraPlatform.instance', () {
      CameraDesktopPlugin.registerWith();
      expect(CameraPlatform.instance, isA<CameraDesktopPlugin>());
    });

    test('availableCameras returns camera list', () async {
      final cameras = await plugin.availableCameras();
      expect(cameras, hasLength(1));
      expect(cameras.first.name, contains('Test Camera'));
      expect(cameras.first.lensDirection, CameraLensDirection.external);
    });

    test('createCameraWithSettings returns cameraId', () async {
      const description = CameraDescription(
        name: 'Test Camera (/dev/video0)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      final cameraId = await plugin.createCameraWithSettings(
        description,
        const MediaSettings(resolutionPreset: ResolutionPreset.high),
      );
      expect(cameraId, 1);
      expect(log.last.method, 'create');
    });

    test('initializeCamera fires CameraInitializedEvent', () async {
      // Create first so textureId mapping exists.
      const description = CameraDescription(
        name: 'Test Camera (/dev/video0)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      final cameraId = await plugin.createCameraWithSettings(
        description,
        const MediaSettings(resolutionPreset: ResolutionPreset.high),
      );

      // Listen for the initialized event.
      final eventFuture = plugin.onCameraInitialized(cameraId).first;
      await plugin.initializeCamera(cameraId);
      final event = await eventFuture;

      expect(event.cameraId, cameraId);
      expect(event.previewWidth, 1280.0);
      expect(event.previewHeight, 720.0);
    });

    test('buildPreview returns Texture widget', () async {
      const description = CameraDescription(
        name: 'Test Camera (/dev/video0)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      final cameraId = await plugin.createCameraWithSettings(
        description,
        const MediaSettings(resolutionPreset: ResolutionPreset.high),
      );

      final widget = plugin.buildPreview(cameraId);
      expect(widget, isA<Texture>());
    });

    test('takePicture returns XFile', () async {
      const description = CameraDescription(
        name: 'Test Camera (/dev/video0)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      final cameraId = await plugin.createCameraWithSettings(
        description,
        const MediaSettings(resolutionPreset: ResolutionPreset.high),
      );
      await plugin.initializeCamera(cameraId);

      final file = await plugin.takePicture(cameraId);
      expect(file.path, '/tmp/test.jpg');
    });

    test('dispose calls native dispose', () async {
      const description = CameraDescription(
        name: 'Test Camera (/dev/video0)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      final cameraId = await plugin.createCameraWithSettings(
        description,
        const MediaSettings(resolutionPreset: ResolutionPreset.high),
      );
      await plugin.dispose(cameraId);
      expect(log.last.method, 'dispose');
    });

    test('startVideoRecording calls native method', () async {
      const description = CameraDescription(
        name: 'Test Camera (/dev/video0)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      final cameraId = await plugin.createCameraWithSettings(
        description,
        const MediaSettings(resolutionPreset: ResolutionPreset.high),
      );
      await plugin.initializeCamera(cameraId);
      await plugin.startVideoRecording(cameraId);
      expect(log.last.method, 'startVideoRecording');
    });

    test('stopVideoRecording returns XFile', () async {
      const description = CameraDescription(
        name: 'Test Camera (/dev/video0)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      final cameraId = await plugin.createCameraWithSettings(
        description,
        const MediaSettings(resolutionPreset: ResolutionPreset.high),
      );
      await plugin.initializeCamera(cameraId);
      await plugin.startVideoRecording(cameraId);
      final file = await plugin.stopVideoRecording(cameraId);
      expect(file.path, '/tmp/test_video.mp4');
    });

    test('supportsImageStreaming returns true', () {
      expect(plugin.supportsImageStreaming(), isTrue);
    });

    test('onStreamedFrameAvailable starts and stops stream', () async {
      const description = CameraDescription(
        name: 'Test Camera (/dev/video0)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      final cameraId = await plugin.createCameraWithSettings(
        description,
        const MediaSettings(resolutionPreset: ResolutionPreset.high),
      );

      final stream = plugin.onStreamedFrameAvailable(cameraId);
      final subscription = stream.listen((_) {});
      // Starting the stream should have called startImageStream.
      await Future<void>.delayed(Duration.zero);
      expect(log.last.method, 'startImageStream');

      await subscription.cancel();
      await Future<void>.delayed(Duration.zero);
      expect(log.last.method, 'stopImageStream');
    });

    test('setFlashMode off is no-op, others throw', () async {
      // FlashMode.off is silently accepted.
      await plugin.setFlashMode(1, FlashMode.off);
      // Non-off flash modes throw.
      expect(
        () => plugin.setFlashMode(1, FlashMode.torch),
        throwsA(isA<CameraException>()),
      );
    });

    test('setExposureMode auto is no-op, locked throws', () async {
      await plugin.setExposureMode(1, ExposureMode.auto);
      expect(
        () => plugin.setExposureMode(1, ExposureMode.locked),
        throwsA(isA<CameraException>()),
      );
    });

    test('setFocusMode auto is no-op, locked throws', () async {
      await plugin.setFocusMode(1, FocusMode.auto);
      expect(
        () => plugin.setFocusMode(1, FocusMode.locked),
        throwsA(isA<CameraException>()),
      );
    });

    test('unsupported methods throw CameraException', () async {
      expect(
        () => plugin.pauseVideoRecording(1),
        throwsA(isA<CameraException>()),
      );
    });

    test('zoom returns 1.0 bounds', () async {
      expect(await plugin.getMinZoomLevel(1), 1.0);
      expect(await plugin.getMaxZoomLevel(1), 1.0);
    });

    test('exposure offset returns 0.0', () async {
      expect(await plugin.getMinExposureOffset(1), 0.0);
      expect(await plugin.getMaxExposureOffset(1), 0.0);
      expect(await plugin.getExposureOffsetStepSize(1), 0.0);
    });

    test('imageStreamPollerFactory default is ImageStreamFfi.tryCreate', () {
      // Sanity: the seam defaults to the real FFI factory in production.
      expect(plugin.imageStreamPollerFactory(1), isNull); // null in tests
    });

    test('ImageStreamFfi.tryCreate returns null in test environment', () {
      // In the test environment, no native library is loaded, so FFI
      // symbol lookup should fail and tryCreate should return null.
      final ffi = ImageStreamFfi.tryCreate(1);
      expect(ffi, isNull);
    });

    test('dispose tears down an FFI stream whose subscription was never '
        'cancelled', () async {
      // Inject a fake poller so the FFI fast path is exercised without a
      // native library. Mirrors what happens on a real device when an app
      // disposes its CameraController without first calling stopImageStream().
      final fake = _FakeImageStreamPoller();
      plugin.imageStreamPollerFactory = (_) => fake;

      const description = CameraDescription(
        name: 'Test Camera (/dev/video0)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      final cameraId = await plugin.createCameraWithSettings(
        description,
        const MediaSettings(resolutionPreset: ResolutionPreset.high),
      );

      // Start streaming but DO NOT cancel the subscription.
      final subscription = plugin
          .onStreamedFrameAvailable(cameraId)
          .listen((_) {});
      await Future<void>.delayed(Duration.zero);
      await Future<void>.delayed(Duration.zero);
      expect(fake.started, isTrue, reason: 'poller should be started');
      expect(fake.stopped, isFalse);

      // Dispose the camera without cancelling the stream subscription.
      await plugin.dispose(cameraId);

      // The fix: dispose must tear the poller down so its timer does not leak.
      expect(
        fake.stopped,
        isTrue,
        reason: 'dispose must stop the orphaned poller',
      );
      expect(
        fake.disposed,
        isTrue,
        reason: 'dispose must dispose the orphaned poller',
      );

      await subscription.cancel();
    });

    test('onStreamedFrameAvailable uses MethodChannel fallback when FFI '
        'unavailable', () async {
      const description = CameraDescription(
        name: 'Test Camera (/dev/video0)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      final cameraId = await plugin.createCameraWithSettings(
        description,
        const MediaSettings(resolutionPreset: ResolutionPreset.high),
      );

      // Start the image stream, should use MethodChannel fallback since
      // FFI symbols are not available in the test environment.
      final stream = plugin.onStreamedFrameAvailable(cameraId);
      final subscription = stream.listen((_) {});
      await Future<void>.delayed(Duration.zero);
      expect(log.last.method, 'startImageStream');

      await subscription.cancel();
      await Future<void>.delayed(Duration.zero);
      expect(log.last.method, 'stopImageStream');
    });

    test('fallback frames are labelled BGRA and passed through unchanged, '
        'including row padding', () async {
      const description = CameraDescription(
        name: 'Test Camera (/dev/video0)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      final cameraId = await plugin.createCameraWithSettings(
        description,
        const MediaSettings(resolutionPreset: ResolutionPreset.high),
      );

      final frames = <CameraImageData>[];
      final subscription = plugin
          .onStreamedFrameAvailable(cameraId)
          .listen(frames.add);
      await Future<void>.delayed(Duration.zero);

      // 2x1 frame in BGRA order (a blue pixel, then a red one) with 4 bytes
      // of row padding, as macOS can deliver.
      final bytes = Uint8List.fromList(<int>[
        255, 0, 0, 255, //
        0, 0, 255, 255, //
        0, 0, 0, 0,
      ]);
      await _sendNativeCall(
        channel,
        MethodCall('imageStreamFrame', <String, Object>{
          'cameraId': cameraId,
          'width': 2,
          'height': 1,
          'bytesPerRow': 12,
          'bytes': bytes,
        }),
      );

      expect(frames, hasLength(1));
      final frame = frames.single;
      expect(frame.format.group, ImageFormatGroup.bgra8888);
      expect(frame.format.raw, 'BGRA');
      expect(frame.width, 2);
      expect(frame.height, 1);
      expect(frame.planes, hasLength(1));
      expect(frame.planes.single.bytes, bytes);
      expect(frame.planes.single.bytesPerRow, 12);
      expect(frame.planes.single.bytesPerPixel, 4);

      await subscription.cancel();
    });

    test(
      'fallback frames without bytesPerRow default to a tight stride',
      () async {
        const description = CameraDescription(
          name: 'Test Camera (/dev/video0)',
          lensDirection: CameraLensDirection.external,
          sensorOrientation: 0,
        );
        final cameraId = await plugin.createCameraWithSettings(
          description,
          const MediaSettings(resolutionPreset: ResolutionPreset.high),
        );

        final frames = <CameraImageData>[];
        final subscription = plugin
            .onStreamedFrameAvailable(cameraId)
            .listen(frames.add);
        await Future<void>.delayed(Duration.zero);

        await _sendNativeCall(
          channel,
          MethodCall('imageStreamFrame', <String, Object>{
            'cameraId': cameraId,
            'width': 3,
            'height': 2,
            'bytes': Uint8List(3 * 2 * 4),
          }),
        );

        expect(frames.single.planes.single.bytesPerRow, 12);
        expect(frames.single.format.raw, 'BGRA');

        await subscription.cancel();
      },
    );

    test('initializeCamera sends the requested imageFormatGroup', () async {
      const description = CameraDescription(
        name: 'Test Camera (/dev/video0)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      final cameraId = await plugin.createCameraWithSettings(
        description,
        const MediaSettings(resolutionPreset: ResolutionPreset.high),
      );

      await plugin.initializeCamera(cameraId);
      await plugin.initializeCamera(
        cameraId,
        imageFormatGroup: ImageFormatGroup.yuv420,
      );

      final initializeArgs = [
        for (final call in log)
          if (call.method == 'initialize') call.arguments as Map,
      ];
      expect(initializeArgs, [
        {'cameraId': cameraId, 'imageFormatGroup': 'unknown'},
        {'cameraId': cameraId, 'imageFormatGroup': 'yuv420'},
      ]);
    });

    test('planar fallback frames are delivered as yuv420 with a Y and an '
        'interleaved CbCr plane, like camera_avfoundation', () async {
      const description = CameraDescription(
        name: 'Test Camera (/dev/video0)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      final cameraId = await plugin.createCameraWithSettings(
        description,
        const MediaSettings(resolutionPreset: ResolutionPreset.high),
      );

      final frames = <CameraImageData>[];
      final subscription = plugin
          .onStreamedFrameAvailable(cameraId)
          .listen(frames.add);
      await Future<void>.delayed(Duration.zero);

      // 3x3 frame: padded 4-byte Y rows, and 2x2 CbCr samples of 2 bytes in
      // padded 8-byte rows.
      final y = Uint8List.fromList(List<int>.generate(12, (i) => 16 + i));
      final cbcr = Uint8List.fromList(List<int>.generate(16, (i) => 128 + i));
      await _sendNativeCall(
        channel,
        MethodCall('imageStreamFrame', <String, Object>{
          'cameraId': cameraId,
          'width': 3,
          'height': 3,
          'formatCode': 875704438,
          'planes': <Object>[
            <String, Object>{
              'bytes': y,
              'bytesPerRow': 4,
              'width': 3,
              'height': 3,
            },
            <String, Object>{
              'bytes': cbcr,
              'bytesPerRow': 8,
              'width': 2,
              'height': 2,
            },
          ],
        }),
      );
      // Unknown planar layouts are dropped rather than mislabelled.
      await _sendNativeCall(
        channel,
        MethodCall('imageStreamFrame', <String, Object>{
          'cameraId': cameraId,
          'width': 3,
          'height': 3,
          'formatCode': 1234,
          'planes': <Object>[],
        }),
      );

      expect(frames, hasLength(1));
      final frame = frames.single;
      expect(frame.format.group, ImageFormatGroup.yuv420);
      expect(frame.format.raw, 875704438);
      expect(frame.width, 3);
      expect(frame.height, 3);
      expect(frame.planes, hasLength(2));
      final [yPlane, cbcrPlane] = frame.planes;
      expect(yPlane.bytes, y);
      expect(yPlane.bytesPerRow, 4);
      expect(yPlane.bytesPerPixel, 1);
      expect((yPlane.width, yPlane.height), (3, 3));
      expect(cbcrPlane.bytes, cbcr);
      expect(cbcrPlane.bytesPerRow, 8);
      expect(cbcrPlane.bytesPerPixel, 2);
      expect((cbcrPlane.width, cbcrPlane.height), (2, 2));

      await subscription.cancel();
    });

    test('initializeCamera sends the name of every ImageFormatGroup', () async {
      const description = CameraDescription(
        name: 'Test Camera (/dev/video0)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      final cameraId = await plugin.createCameraWithSettings(
        description,
        const MediaSettings(resolutionPreset: ResolutionPreset.high),
      );

      // The macOS side matches these strings exactly
      // (CameraSession.pixelFormat(forImageFormatGroup:)).
      const expected = <ImageFormatGroup, String>{
        ImageFormatGroup.unknown: 'unknown',
        ImageFormatGroup.yuv420: 'yuv420',
        ImageFormatGroup.bgra8888: 'bgra8888',
        ImageFormatGroup.jpeg: 'jpeg',
        ImageFormatGroup.nv21: 'nv21',
      };
      expect(expected.keys, unorderedEquals(ImageFormatGroup.values));

      for (final group in ImageFormatGroup.values) {
        log.clear();
        await plugin.initializeCamera(cameraId, imageFormatGroup: group);
        final call = log.singleWhere((c) => c.method == 'initialize');
        expect(call.arguments, {
          'cameraId': cameraId,
          'imageFormatGroup': expected[group],
        }, reason: '$group');
      }
    });

    test(
      'planar fallback frames with an unknown format code or the wrong '
      'plane count are dropped, and valid frames around them still arrive',
      () async {
        const description = CameraDescription(
          name: 'Test Camera (/dev/video0)',
          lensDirection: CameraLensDirection.external,
          sensorOrientation: 0,
        );
        final cameraId = await plugin.createCameraWithSettings(
          description,
          const MediaSettings(resolutionPreset: ResolutionPreset.high),
        );

        final frames = <CameraImageData>[];
        final subscription = plugin
            .onStreamedFrameAvailable(cameraId)
            .listen(frames.add);
        await Future<void>.delayed(Duration.zero);

        // 5x4: Y rows padded to 8 bytes, 3x2 CbCr samples in 8-byte rows.
        final y = Uint8List.fromList(List<int>.generate(32, (i) => 16 + i));
        final cbcr = Uint8List.fromList(List<int>.generate(16, (i) => 100 + i));
        Map<String, Object> plane(Uint8List bytes, int w, int h) => {
          'bytes': bytes,
          'bytesPerRow': 8,
          'width': w,
          'height': h,
        };
        Future<void> send(int formatCode, List<Object> planes) =>
            _sendNativeCall(
              channel,
              MethodCall('imageStreamFrame', <String, Object>{
                'cameraId': cameraId,
                'width': 5,
                'height': 4,
                'formatCode': formatCode,
                'planes': planes,
              }),
            );
        final yPlane = plane(y, 5, 4);
        final cbcrPlane = plane(cbcr, 3, 2);

        await send(875704438, [yPlane, cbcrPlane]); // delivered
        // '420f' (full range): not what yuv420 requests, so not mislabelled.
        await send(875704422, [yPlane, cbcrPlane]);
        await send(875704438, [yPlane]); // one plane
        await send(875704438, [yPlane, cbcrPlane, cbcrPlane]); // three planes
        await send(875704438, []); // no planes
        // A packed BGRA fallback frame between them.
        final bgra = Uint8List.fromList(List<int>.generate(80, (i) => i));
        await _sendNativeCall(
          channel,
          MethodCall('imageStreamFrame', <String, Object>{
            'cameraId': cameraId,
            'width': 5,
            'height': 4,
            'bytesPerRow': 20,
            'bytes': bgra,
          }),
        );
        await send(875704438, [yPlane, cbcrPlane]); // delivered

        expect(frames.map((f) => f.format.group), [
          ImageFormatGroup.yuv420,
          ImageFormatGroup.bgra8888,
          ImageFormatGroup.yuv420,
        ]);
        for (final frame in [frames[0], frames[2]]) {
          expect(frame.format.raw, 875704438);
          expect((frame.width, frame.height), (5, 4));
          final [yOut, cbcrOut] = frame.planes;
          expect(yOut.bytes, y);
          expect((yOut.width, yOut.height, yOut.bytesPerRow), (5, 4, 8));
          expect(yOut.bytesPerPixel, 1);
          expect(cbcrOut.bytes, cbcr);
          expect(
            (cbcrOut.width, cbcrOut.height, cbcrOut.bytesPerRow),
            (3, 2, 8),
          );
          expect(cbcrOut.bytesPerPixel, 2);
        }
        expect(frames[1].format.raw, 'BGRA');
        expect(frames[1].planes.single.bytes, bgra);
        expect(frames[1].planes.single.bytesPerRow, 20);

        await subscription.cancel();
      },
    );

    test('setCameraSettings sends yuv420Range for that camera only, until '
        'cleared', () async {
      const camera = CameraDescription(
        name: 'Test Camera (abc)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      const other = CameraDescription(
        name: 'Other Camera (def)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      Future<Map<Object?, Object?>> initArgs(CameraDescription c) async {
        final id = await plugin.createCamera(c, ResolutionPreset.high);
        await plugin.initializeCamera(
          id,
          imageFormatGroup: ImageFormatGroup.yuv420,
        );
        await plugin.dispose(id);
        return log.lastWhere((call) => call.method == 'initialize').arguments
            as Map<Object?, Object?>;
      }

      plugin.setCameraSettings(
        camera,
        const CameraDesktopSettings(yuv420Range: CameraDesktopYuvRange.full),
      );
      expect((await initArgs(camera))['yuv420Range'], 'full');
      expect((await initArgs(other)).containsKey('yuv420Range'), isFalse);

      // The default is not sent.
      plugin.setCameraSettings(camera, const CameraDesktopSettings());
      expect((await initArgs(camera)).containsKey('yuv420Range'), isFalse);

      plugin.setCameraSettings(
        camera,
        const CameraDesktopSettings(yuv420Range: CameraDesktopYuvRange.full),
      );
      plugin.setCameraSettings(camera, null);
      expect((await initArgs(camera)).containsKey('yuv420Range'), isFalse);
    });

    test('fixedFrameRate is sent only when set, and isFrameRateFixed reports '
        'what the platform held', () async {
      const camera = CameraDescription(
        name: 'Test Camera (abc)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      // The platform reply: held when asked (macOS), or not reported at all
      // (a platform that can't hold the rate).
      var reportsFixed = true;
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(channel, (MethodCall call) async {
            log.add(call);
            final args = call.arguments as Map<Object?, Object?>?;
            return switch (call.method) {
              'create' => {'cameraId': 1, 'textureId': 1},
              'initialize' => {
                'previewWidth': 2.0,
                'previewHeight': 2.0,
                if (reportsFixed)
                  'frameRateFixed': args?['fixedFrameRate'] == true,
              },
              _ => null,
            };
          });
      addTearDown(() => plugin.setCameraSettings(camera, null));

      Future<(Map<Object?, Object?>, bool?)> open() async {
        final id = await plugin.createCamera(camera, ResolutionPreset.high);
        expect(plugin.isFrameRateFixed(id), isNull, reason: 'before init');
        await plugin.initializeCamera(id);
        final fixed = plugin.isFrameRateFixed(id);
        await plugin.dispose(id);
        expect(plugin.isFrameRateFixed(id), isNull, reason: 'after dispose');
        final args =
            log.lastWhere((call) => call.method == 'initialize').arguments
                as Map<Object?, Object?>;
        return (args, fixed);
      }

      // Not asked: not sent, not held.
      var (args, fixed) = await open();
      expect(args.containsKey('fixedFrameRate'), isFalse);
      expect(fixed, isFalse);

      plugin.setCameraSettings(
        camera,
        const CameraDesktopSettings(fixedFrameRate: true),
      );
      (args, fixed) = await open();
      expect(args['fixedFrameRate'], isTrue);
      expect(fixed, isTrue);

      // A platform that doesn't report it can't hold the rate.
      reportsFixed = false;
      (args, fixed) = await open();
      expect(args['fixedFrameRate'], isTrue);
      expect(fixed, isFalse);
    });

    test('mirror is sent only when turned off', () async {
      const camera = CameraDescription(
        name: 'Test Camera (abc)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(channel, (MethodCall call) async {
            log.add(call);
            return switch (call.method) {
              'create' => {'cameraId': 1, 'textureId': 1},
              'initialize' => {'previewWidth': 2.0, 'previewHeight': 2.0},
              _ => null,
            };
          });
      addTearDown(() => plugin.setCameraSettings(camera, null));

      Future<Map<Object?, Object?>> open() async {
        final id = await plugin.createCamera(camera, ResolutionPreset.high);
        await plugin.initializeCamera(id);
        await plugin.dispose(id);
        return log.lastWhere((call) => call.method == 'initialize').arguments
            as Map<Object?, Object?>;
      }

      // The default, mirrored: not sent.
      expect((await open()).containsKey('mirror'), isFalse);
      plugin.setCameraSettings(camera, const CameraDesktopSettings());
      expect((await open()).containsKey('mirror'), isFalse);

      plugin.setCameraSettings(
        camera,
        const CameraDesktopSettings(mirror: false),
      );
      expect((await open())['mirror'], isFalse);
    });

    test('squareSize and squareOverlay are sent only when set', () async {
      const camera = CameraDescription(
        name: 'Test Camera (abc)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(channel, (MethodCall call) async {
            log.add(call);
            return switch (call.method) {
              'create' => {'cameraId': 1, 'textureId': 1},
              'initialize' => {'previewWidth': 2.0, 'previewHeight': 2.0},
              _ => null,
            };
          });
      addTearDown(() => plugin.setCameraSettings(camera, null));

      Future<Map<Object?, Object?>> open() async {
        final id = await plugin.createCamera(camera, ResolutionPreset.high);
        await plugin.initializeCamera(id);
        await plugin.dispose(id);
        return log.lastWhere((call) => call.method == 'initialize').arguments
            as Map<Object?, Object?>;
      }

      expect((await open()).containsKey('squareSize'), isFalse);

      plugin.setCameraSettings(
        camera,
        const CameraDesktopSettings(squareSize: 480),
      );
      final args = await open();
      expect(args['squareSize'], 480);
      expect(args.containsKey('squareOverlay'), isFalse);

      plugin.setCameraSettings(
        camera,
        CameraDesktopSettings(
          squareSize: 480,
          squareOverlay: Uint8List.fromList([1, 2]),
        ),
      );
      expect((await open())['squareOverlay'], [1, 2]);
    });

    test('squareOverlay needs squareSize', () {
      expect(
        () => CameraDesktopSettings(squareOverlay: Uint8List(1)),
        throwsAssertionError,
      );
    });

    test('squareSize must be positive and even', () {
      for (final size in [0, -2, 481]) {
        expect(
          () => CameraDesktopSettings(squareSize: size),
          throwsAssertionError,
        );
      }
    });

    test('CameraDesktopSettings compares by value', () {
      const a = CameraDesktopSettings(fixedFrameRate: true);
      expect(a, const CameraDesktopSettings(fixedFrameRate: true));
      expect(
        a.hashCode,
        const CameraDesktopSettings(fixedFrameRate: true).hashCode,
      );
      expect(a, isNot(const CameraDesktopSettings()));
      expect(
        a,
        isNot(
          const CameraDesktopSettings(
            yuv420Range: CameraDesktopYuvRange.full,
            fixedFrameRate: true,
          ),
        ),
      );
      expect(a.toString(), contains('fixedFrameRate: true'));

      const b = CameraDesktopSettings(mirror: false);
      expect(b, const CameraDesktopSettings(mirror: false));
      expect(b.hashCode, const CameraDesktopSettings(mirror: false).hashCode);
      expect(b, isNot(const CameraDesktopSettings()));
      expect(const CameraDesktopSettings().mirror, isTrue);
      expect(b.toString(), contains('mirror: false'));

      const c = CameraDesktopSettings(squareSize: 480);
      expect(c, const CameraDesktopSettings(squareSize: 480));
      expect(c.hashCode, const CameraDesktopSettings(squareSize: 480).hashCode);
      expect(c, isNot(const CameraDesktopSettings()));
      expect(c.toString(), contains('squareSize: 480'));

      CameraDesktopSettings overlay(int byte) => CameraDesktopSettings(
        squareSize: 480,
        squareOverlay: Uint8List.fromList([byte]),
      );
      expect(overlay(1), overlay(1));
      expect(overlay(1).hashCode, overlay(1).hashCode);
      expect(overlay(1), isNot(overlay(2)));
      expect(overlay(1), isNot(c));
    });

    test('a full range camera\'s fallback frames are 420f; other range '
        'frames are dropped', () async {
      const fullRangeCamera = CameraDescription(
        name: 'Full Range Camera (abc)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      const videoRangeCamera = CameraDescription(
        name: 'Video Range Camera (def)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      // A camera id per camera (the shared mock always returns 1).
      var nextId = 1;
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(channel, (MethodCall call) async {
            log.add(call);
            return switch (call.method) {
              'create' => {'cameraId': nextId, 'textureId': nextId++},
              'initialize' => {'previewWidth': 2.0, 'previewHeight': 2.0},
              _ => null,
            };
          });
      plugin.setCameraSettings(
        fullRangeCamera,
        const CameraDesktopSettings(yuv420Range: CameraDesktopYuvRange.full),
      );
      addTearDown(() => plugin.setCameraSettings(fullRangeCamera, null));

      Future<(int, List<CameraImageData>)> open(CameraDescription c) async {
        final id = await plugin.createCamera(c, ResolutionPreset.high);
        await plugin.initializeCamera(
          id,
          imageFormatGroup: ImageFormatGroup.yuv420,
        );
        final frames = <CameraImageData>[];
        final subscription = plugin
            .onStreamedFrameAvailable(id)
            .listen(frames.add);
        addTearDown(subscription.cancel);
        await Future<void>.delayed(Duration.zero);
        return (id, frames);
      }

      Future<void> send(int cameraId, int formatCode) => _sendNativeCall(
        channel,
        MethodCall('imageStreamFrame', <String, Object>{
          'cameraId': cameraId,
          'width': 2,
          'height': 2,
          'formatCode': formatCode,
          'planes': <Object>[
            <String, Object>{
              'bytes': Uint8List.fromList([0, 85, 170, 255]),
              'bytesPerRow': 2,
              'width': 2,
              'height': 2,
            },
            <String, Object>{
              'bytes': Uint8List.fromList([128, 128]),
              'bytesPerRow': 2,
              'width': 1,
              'height': 1,
            },
          ],
        }),
      );

      final (fullId, fullFrames) = await open(fullRangeCamera);
      final (videoId, videoFrames) = await open(videoRangeCamera);

      await send(fullId, 875704422); // '420f'
      await send(fullId, 875704438); // '420v': not what it was set up for
      await send(videoId, 875704422); // '420f': not what it was set up for
      await send(videoId, 875704438); // '420v'

      expect(fullFrames.map((f) => f.format.raw), [875704422]);
      expect(fullFrames.single.format.group, ImageFormatGroup.yuv420);
      expect(fullFrames.single.planes[0].bytes, [0, 85, 170, 255]);
      expect(videoFrames.map((f) => f.format.raw), [875704438]);
    });

    test('cancelling while startImageStream is in flight stops the stream '
        'with its real handle and never starts a poller', () async {
      final startCompleter = Completer<Object?>();
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(channel, (MethodCall call) async {
            log.add(call);
            switch (call.method) {
              case 'create':
                return {'cameraId': 1, 'textureId': 42};
              case 'startImageStream':
                return startCompleter.future;
              default:
                return null;
            }
          });
      final fake = _FakeImageStreamPoller();
      var factoryCalls = 0;
      plugin.imageStreamPollerFactory = (_) {
        factoryCalls++;
        return fake;
      };

      const description = CameraDescription(
        name: 'Test Camera (/dev/video0)',
        lensDirection: CameraLensDirection.external,
        sensorOrientation: 0,
      );
      final cameraId = await plugin.createCameraWithSettings(
        description,
        const MediaSettings(resolutionPreset: ResolutionPreset.high),
      );

      final subscription = plugin
          .onStreamedFrameAvailable(cameraId)
          .listen((_) {});
      await Future<void>.delayed(Duration.zero);
      expect(log.last.method, 'startImageStream');

      // Cancel before native has answered startImageStream.
      await subscription.cancel();
      expect(
        log.where((c) => c.method == 'stopImageStream'),
        isEmpty,
        reason: 'the stop must wait for the real stream handle',
      );

      startCompleter.complete(<String, Object>{'streamHandle': 7});
      await Future<void>.delayed(Duration.zero);
      await Future<void>.delayed(Duration.zero);

      final stops = log.where((c) => c.method == 'stopImageStream').toList();
      expect(stops, hasLength(1));
      expect(
        (stops.single.arguments as Map<Object?, Object?>)['streamHandle'],
        7,
      );
      expect(factoryCalls, 0, reason: 'no poller may start after cancel');
      expect(fake.started, isFalse);
    });

    test(
      'cancelling after the stream started stops it with its real handle',
      () async {
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
            .setMockMethodCallHandler(channel, (MethodCall call) async {
              log.add(call);
              switch (call.method) {
                case 'create':
                  return {'cameraId': 1, 'textureId': 42};
                case 'startImageStream':
                  return <String, Object>{'streamHandle': 9};
                default:
                  return null;
              }
            });
        final fake = _FakeImageStreamPoller();
        plugin.imageStreamPollerFactory = (_) => fake;

        const description = CameraDescription(
          name: 'Test Camera (/dev/video0)',
          lensDirection: CameraLensDirection.external,
          sensorOrientation: 0,
        );
        final cameraId = await plugin.createCameraWithSettings(
          description,
          const MediaSettings(resolutionPreset: ResolutionPreset.high),
        );

        final subscription = plugin
            .onStreamedFrameAvailable(cameraId)
            .listen((_) {});
        await Future<void>.delayed(Duration.zero);
        await Future<void>.delayed(Duration.zero);
        expect(fake.started, isTrue);

        await subscription.cancel();

        final stops = log.where((c) => c.method == 'stopImageStream').toList();
        expect(stops, hasLength(1));
        expect(
          (stops.single.arguments as Map<Object?, Object?>)['streamHandle'],
          9,
        );
        expect(fake.stopped, isTrue);
        expect(fake.disposed, isTrue);
      },
    );
  });
}

/// Test double for [ImageStreamPoller] that records lifecycle calls.
class _FakeImageStreamPoller implements ImageStreamPoller {
  bool started = false;
  bool stopped = false;
  bool disposed = false;

  @override
  void start(StreamController<CameraImageData> controller) {
    started = true;
  }

  @override
  void stop() {
    stopped = true;
  }

  @override
  void dispose() {
    disposed = true;
  }
}

/// Delivers [call] to the plugin as if the native side had invoked it.
Future<void> _sendNativeCall(MethodChannel channel, MethodCall call) async {
  await TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
      .handlePlatformMessage(
        channel.name,
        channel.codec.encodeMethodCall(call),
        (_) {},
      );
}
