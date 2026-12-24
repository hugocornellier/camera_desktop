import 'package:camera_desktop/camera_desktop.dart';
import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  test('CameraDesktopMicrophone equality and toString', () {
    const microphone = CameraDesktopMicrophone(
      id: 'usb-1',
      name: 'USB Mic',
      isDefault: true,
    );
    final same = CameraDesktopMicrophone.fromMap(const {
      'id': 'usb-1',
      'name': 'USB Mic',
      'isDefault': true,
    });
    expect(same, microphone);
    expect(same.hashCode, microphone.hashCode);
    for (final other in const [
      CameraDesktopMicrophone(id: 'usb-2', name: 'USB Mic', isDefault: true),
      CameraDesktopMicrophone(id: 'usb-1', name: 'Other', isDefault: true),
      CameraDesktopMicrophone(id: 'usb-1', name: 'USB Mic', isDefault: false),
    ]) {
      expect(other, isNot(microphone));
    }
    expect(microphone.toString(), 'USB Mic (usb-1), default');
  });

  test('microphoneId is part of CameraDesktopSettings', () {
    const settings = CameraDesktopSettings(microphoneId: 'usb-1');
    expect(const CameraDesktopSettings().microphoneId, isNull);
    expect(settings, CameraDesktopSettings(microphoneId: 'usb-${1}'));
    expect(
      settings.hashCode,
      CameraDesktopSettings(microphoneId: 'usb-${1}').hashCode,
    );
    expect(settings, isNot(const CameraDesktopSettings()));
    expect(settings, isNot(const CameraDesktopSettings(microphoneId: 'usb-2')));
    expect(settings.toString(), contains('microphoneId: usb-1'));
  });

  group('CameraDesktopPlugin microphones', () {
    const channel = MethodChannel('plugins.flutter.io/camera_desktop');
    const camera = CameraDescription(
      name: 'Test Camera (abc)',
      lensDirection: CameraLensDirection.external,
      sensorOrientation: 0,
    );
    late CameraDesktopPlugin plugin;
    final log = <MethodCall>[];
    // What the mock platform answers, by method.
    late Map<String, Object? Function()> replies;

    setUp(() {
      plugin = CameraDesktopPlugin(channel: channel);
      log.clear();
      replies = {
        'create': () => {'cameraId': 1, 'textureId': 1},
        'initialize': () => {'previewWidth': 64.0, 'previewHeight': 48.0},
      };
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(channel, (call) async {
            log.add(call);
            return replies[call.method]?.call();
          });
      addTearDown(() => plugin.setCameraSettings(camera, null));
    });

    tearDown(() {
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(channel, null);
    });

    Matcher throwsUnavailable() => throwsA(
      isA<CameraException>()
          .having((e) => e.code, 'code', 'microphone_unavailable')
          .having((e) => e.description, 'description', contains('usb-1')),
    );

    Never unavailable() => throw PlatformException(
      code: 'microphone_unavailable',
      message: 'There is no microphone usb-1',
    );

    test('availableMicrophones lists what the platform sends', () async {
      replies['availableMicrophones'] = () => [
        {'id': 'usb-1', 'name': 'USB Mic', 'isDefault': false},
        {'id': 'built-in', 'name': 'Built-in', 'isDefault': true},
      ];
      expect(await plugin.availableMicrophones(), const [
        CameraDesktopMicrophone(id: 'usb-1', name: 'USB Mic', isDefault: false),
        CameraDesktopMicrophone(
          id: 'built-in',
          name: 'Built-in',
          isDefault: true,
        ),
      ]);
    });

    test('availableMicrophones is empty when there are none', () async {
      replies['availableMicrophones'] = () => <Object>[];
      expect(await plugin.availableMicrophones(), isEmpty);
    });

    test('availableMicrophones throws CameraException', () async {
      replies['availableMicrophones'] = () =>
          throw PlatformException(code: 'failed', message: 'why');
      await expectLater(
        plugin.availableMicrophones(),
        throwsA(isA<CameraException>().having((e) => e.code, 'code', 'failed')),
      );
    });

    Future<Map<Object?, Object?>> initializeArguments() async {
      final id = await plugin.createCamera(camera, ResolutionPreset.low);
      await plugin.initializeCamera(id);
      return log.last.arguments as Map<Object?, Object?>;
    }

    test('the chosen microphone is sent at initialize', () async {
      plugin.setCameraSettings(
        camera,
        const CameraDesktopSettings(microphoneId: 'usb-1'),
      );
      expect((await initializeArguments())['microphoneId'], 'usb-1');
    });

    test('nothing is sent when none is chosen', () async {
      expect(
        (await initializeArguments()).containsKey('microphoneId'),
        isFalse,
      );
      plugin.setCameraSettings(camera, const CameraDesktopSettings());
      expect(
        (await initializeArguments()).containsKey('microphoneId'),
        isFalse,
      );
    });

    test('an empty id is no choice of the default', () async {
      plugin.setCameraSettings(
        camera,
        const CameraDesktopSettings(microphoneId: ''),
      );
      final id = await plugin.createCamera(camera, ResolutionPreset.low);
      await expectLater(
        plugin.initializeCamera(id),
        throwsA(
          isA<CameraException>().having(
            (e) => e.code,
            'code',
            'microphone_unavailable',
          ),
        ),
      );
      expect(log.last.method, 'create');
    });

    test('microphone_unavailable reaches the app from initialize and from '
        'startVideoRecording', () async {
      replies['initialize'] = unavailable;
      replies['startVideoRecording'] = unavailable;
      plugin.setCameraSettings(
        camera,
        const CameraDesktopSettings(microphoneId: 'usb-1'),
      );
      final id = await plugin.createCamera(camera, ResolutionPreset.low);
      await expectLater(plugin.initializeCamera(id), throwsUnavailable());
      await expectLater(plugin.startVideoRecording(id), throwsUnavailable());
    });
  });
}
