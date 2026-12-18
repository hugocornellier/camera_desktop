import 'package:camera_desktop/camera_desktop.dart';
import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';

/// A listed format as the platform sends it.
Map<String, Object> _formatMap(
  int width,
  int height,
  String raw, {
  String? encoding,
  List<(double, double)> rates = const [(30, 30)],
}) => {
  'width': width,
  'height': height,
  'rawEncoding': raw,
  'encoding': ?encoding,
  'frameRateRanges': [
    for (final (min, max) in rates) {'min': min, 'max': max},
  ],
};

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('CameraDesktopCaptureFormat', () {
    test('reads the platform map, with or without a common name', () {
      final nv12 = CameraDesktopCaptureFormat.fromMap(
        _formatMap(
          1920,
          1080,
          '420v',
          encoding: 'nv12',
          rates: [(60.00024, 60.00024), (30, 30)],
        ),
      );
      expect(nv12.width, 1920);
      expect(nv12.height, 1080);
      expect(nv12.encoding, CameraDesktopCaptureEncoding.nv12);
      expect(nv12.rawEncoding, '420v');
      expect(nv12.frameRateRanges, const [
        CameraDesktopFrameRateRange(60.00024, 60.00024),
        CameraDesktopFrameRateRange(30, 30),
      ]);
      expect(nv12.maxFrameRate, 60.00024);
      expect(nv12.supportsFrameRate(60), isTrue, reason: 'within 0.01');
      expect(nv12.supportsFrameRate(25), isFalse);
      expect(nv12.toString(), 'nv12 (420v) 1920x1080 fps 60, 30');

      // No common name, or one this version doesn't know.
      for (final name in [null, 'h265']) {
        final other = CameraDesktopCaptureFormat.fromMap(
          _formatMap(640, 480, 'abcd', encoding: name, rates: [(15, 30)]),
        );
        expect(other.encoding, isNull);
        expect(other.rawEncoding, 'abcd');
        expect(other.supportsFrameRate(24), isTrue);
        expect(other.toString(), 'abcd 640x480 fps 15-30');
      }
    });

    test('compares by value', () {
      final a = CameraDesktopCaptureFormat.fromMap(
        _formatMap(1280, 720, 'yuvs', encoding: 'yuy2'),
      );
      final b = CameraDesktopCaptureFormat.fromMap(
        _formatMap(1280, 720, 'yuvs', encoding: 'yuy2'),
      );
      expect(a, b);
      expect(a.hashCode, b.hashCode);
      expect(
        a,
        isNot(
          CameraDesktopCaptureFormat.fromMap(
            _formatMap(1280, 720, 'yuvs', encoding: 'yuy2', rates: [(60, 60)]),
          ),
        ),
      );
    });
  });

  group('CameraDesktopCaptureFormatRequest', () {
    test('sends only what is set', () {
      expect(
        const CameraDesktopCaptureFormatRequest(
          width: 1920,
          height: 1080,
        ).toMap(),
        {'width': 1920, 'height': 1080},
      );
      expect(
        const CameraDesktopCaptureFormatRequest(
          width: 1920,
          height: 1080,
          encoding: CameraDesktopCaptureEncoding.yuy2,
          rawEncoding: 'yuvs',
          frameRate: 29.97,
        ).toMap(),
        {
          'width': 1920,
          'height': 1080,
          'encoding': 'yuy2',
          'rawEncoding': 'yuvs',
          'frameRate': 29.97,
        },
      );
    });

    test('.of requests a listed format exactly', () {
      final format = CameraDesktopCaptureFormat.fromMap(
        _formatMap(1280, 720, '420f', encoding: 'nv12'),
      );
      final request = CameraDesktopCaptureFormatRequest.of(
        format,
        frameRate: 30,
      );
      expect(
        request,
        const CameraDesktopCaptureFormatRequest(
          width: 1280,
          height: 720,
          encoding: CameraDesktopCaptureEncoding.nv12,
          rawEncoding: '420f',
          frameRate: 30,
        ),
      );
      expect(request.toString(), '420f 1280x720 at 30 fps');
    });

    test('is part of CameraDesktopSettings equality', () {
      const request = CameraDesktopCaptureFormatRequest(width: 64, height: 48);
      expect(
        const CameraDesktopSettings(captureFormat: request),
        const CameraDesktopSettings(
          captureFormat: CameraDesktopCaptureFormatRequest(
            width: 64,
            height: 48,
          ),
        ),
      );
      expect(
        const CameraDesktopSettings(captureFormat: request),
        isNot(const CameraDesktopSettings()),
      );
    });
  });

  group('CameraDesktopPlugin capture formats', () {
    const channel = MethodChannel('plugins.flutter.io/camera_desktop');
    const camera = CameraDescription(
      name: 'Test Camera (abc)',
      lensDirection: CameraLensDirection.external,
      sensorOrientation: 0,
    );
    late CameraDesktopPlugin plugin;
    final log = <MethodCall>[];
    // What the mock platform does.
    late bool supported;
    late bool implemented;
    late Object? Function(Map<Object?, Object?> args) initializeReply;

    setUp(() {
      plugin = CameraDesktopPlugin(channel: channel);
      log.clear();
      supported = true;
      implemented = true;
      initializeReply = (_) => {'previewWidth': 64.0, 'previewHeight': 48.0};
      var nextId = 1;
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(channel, (MethodCall call) async {
            log.add(call);
            final args = call.arguments as Map<Object?, Object?>? ?? {};
            switch (call.method) {
              case 'supportsCaptureFormatSelection':
                if (!implemented) throw MissingPluginException();
                return supported;
              case 'availableCaptureFormats':
                return [
                  _formatMap(1920, 1080, '420v', encoding: 'nv12'),
                  _formatMap(1920, 1080, 'yuvs', encoding: 'yuy2'),
                ];
              case 'create':
                return {'cameraId': nextId, 'textureId': nextId++};
              case 'initialize':
                return initializeReply(args);
              default:
                return null;
            }
          });
      addTearDown(() => plugin.setCameraSettings(camera, null));
    });

    tearDown(() {
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(channel, null);
    });

    List<String> methods() => [for (final call in log) call.method];

    test('supportsCaptureFormatSelection asks the platform for that camera; '
        'false where it is not implemented', () async {
      expect(await plugin.supportsCaptureFormatSelection(camera), isTrue);
      expect(log.single.arguments, {'cameraName': camera.name});
      supported = false;
      expect(await plugin.supportsCaptureFormatSelection(camera), isFalse);
      implemented = false;
      expect(await plugin.supportsCaptureFormatSelection(camera), isFalse);
    });

    test('availableCaptureFormats lists the camera\'s formats, or none when '
        'unsupported', () async {
      final formats = await plugin.availableCaptureFormats(camera);
      expect(
        [for (final f in formats) f.toString()],
        ['nv12 (420v) 1920x1080 fps 30', 'yuy2 (yuvs) 1920x1080 fps 30'],
      );

      log.clear();
      supported = false;
      expect(await plugin.availableCaptureFormats(camera), isEmpty);
      expect(methods(), ['supportsCaptureFormatSelection']);
    });

    test('a request is sent at initialize, and the active format is '
        'reported until dispose', () async {
      initializeReply = (args) => {
        'previewWidth': 1920.0,
        'previewHeight': 1080.0,
        'captureFormat': {
          ..._formatMap(1920, 1080, 'yuvs', encoding: 'yuy2'),
          'frameRate': 30.0,
        },
      };
      plugin.setCameraSettings(
        camera,
        const CameraDesktopSettings(
          captureFormat: CameraDesktopCaptureFormatRequest(
            width: 1920,
            height: 1080,
            encoding: CameraDesktopCaptureEncoding.yuy2,
          ),
        ),
      );
      final id = await plugin.createCamera(camera, ResolutionPreset.low);
      expect(plugin.activeCaptureFormat(id), isNull, reason: 'before init');
      await plugin.initializeCamera(id);

      final initialize = log.lastWhere((c) => c.method == 'initialize');
      expect((initialize.arguments as Map)['captureFormat'], {
        'width': 1920,
        'height': 1080,
        'encoding': 'yuy2',
      });
      final active = plugin.activeCaptureFormat(id)!;
      expect(active.format.encoding, CameraDesktopCaptureEncoding.yuy2);
      expect(active.format.rawEncoding, 'yuvs');
      expect(active.frameRate, 30);
      expect(active.toString(), 'yuy2 (yuvs) 1920x1080 fps 30, at 30 fps');

      await plugin.dispose(id);
      expect(plugin.activeCaptureFormat(id), isNull, reason: 'after dispose');
    });

    test('without a request nothing extra is sent or asked; the active '
        'format is still reported where the platform does', () async {
      initializeReply = (_) => {
        'previewWidth': 1280.0,
        'previewHeight': 720.0,
        'captureFormat': _formatMap(1280, 720, '420v', encoding: 'nv12'),
      };
      final id = await plugin.createCamera(camera, ResolutionPreset.high);
      await plugin.initializeCamera(id);
      expect(methods(), ['create', 'initialize']);
      expect((log.last.arguments as Map).containsKey('captureFormat'), isFalse);
      expect(plugin.activeCaptureFormat(id)!.format.rawEncoding, '420v');
      expect(plugin.activeCaptureFormat(id)!.frameRate, isNull);

      // A platform that doesn't report it.
      initializeReply = (_) => {'previewWidth': 1.0, 'previewHeight': 1.0};
      await plugin.initializeCamera(id);
      expect(plugin.activeCaptureFormat(id), isNull);
    });

    test('a request fails with capture_format_unsupported where formats '
        'cannot be selected, without initializing', () async {
      plugin.setCameraSettings(
        camera,
        const CameraDesktopSettings(
          captureFormat: CameraDesktopCaptureFormatRequest(
            width: 640,
            height: 480,
          ),
        ),
      );
      for (final notImplemented in [false, true]) {
        supported = false;
        implemented = !notImplemented;
        log.clear();
        final id = await plugin.createCamera(camera, ResolutionPreset.low);
        final errors = <CameraErrorEvent>[];
        final subscription = plugin.onCameraError(id).listen(errors.add);
        await expectLater(
          plugin.initializeCamera(id),
          throwsA(
            isA<CameraException>().having(
              (e) => e.code,
              'code',
              'capture_format_unsupported',
            ),
          ),
        );
        await Future<void>.delayed(Duration.zero);
        await subscription.cancel();
        expect(methods(), ['create', 'supportsCaptureFormatSelection']);
        expect(errors, hasLength(1));
        expect(plugin.activeCaptureFormat(id), isNull);
      }
    });

    test(
      'the platform\'s capture_format_unavailable reaches the app',
      () async {
        initializeReply = (_) => throw PlatformException(
          code: 'capture_format_unavailable',
          message: 'The camera has no 123x45 capture format',
        );
        plugin.setCameraSettings(
          camera,
          const CameraDesktopSettings(
            captureFormat: CameraDesktopCaptureFormatRequest(
              width: 123,
              height: 45,
            ),
          ),
        );
        final id = await plugin.createCamera(camera, ResolutionPreset.low);
        await expectLater(
          plugin.initializeCamera(id),
          throwsA(
            isA<CameraException>()
                .having((e) => e.code, 'code', 'capture_format_unavailable')
                .having(
                  (e) => e.description,
                  'description',
                  contains('123x45'),
                ),
          ),
        );
      },
    );
  });
}
