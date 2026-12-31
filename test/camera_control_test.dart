import 'package:camera_desktop/camera_desktop.dart';
import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  const channel = MethodChannel('plugins.flutter.io/camera_desktop');
  const camera = CameraDescription(
    name: 'USB Camera (0x120000012345678)',
    lensDirection: CameraLensDirection.external,
    sensorOrientation: 0,
  );
  final plugin = CameraDesktopPlugin();
  final log = <MethodCall>[];
  final messenger =
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger;

  void reply(Object? Function(MethodCall call) answer) =>
      messenger.setMockMethodCallHandler(channel, (call) async {
        log.add(call);
        return answer(call);
      });

  setUp(log.clear);
  tearDown(() => messenger.setMockMethodCallHandler(channel, null));

  Map<String, Object> range(String control, {int value = 156}) => {
    'control': control,
    'minimum': 1,
    'maximum': 10000,
    'step': 1,
    'defaultValue': 156,
    'value': value,
  };

  test('cameraControls lists the controls in their order, without unknown '
      'ones', () async {
    reply(
      (_) => [range('exposureTime'), range('later'), range('autoExposure')],
    );
    final controls = await plugin.cameraControls(camera);
    expect(controls.map((c) => c.control), [
      CameraDesktopControl.autoExposure,
      CameraDesktopControl.exposureTime,
    ]);
    expect(
      controls.last,
      const CameraDesktopControlRange(
        control: CameraDesktopControl.exposureTime,
        minimum: 1,
        maximum: 10000,
        step: 1,
        defaultValue: 156,
        value: 156,
      ),
    );
    expect(log.single.arguments, {'cameraName': camera.name});
  });

  test('a camera or platform without controls has none', () async {
    reply((_) => <Object>[]);
    expect(await plugin.cameraControls(camera), isEmpty);
    messenger.setMockMethodCallHandler(channel, null);
    expect(await plugin.cameraControls(camera), isEmpty);
  });

  test('setCameraControl returns what the camera then reports', () async {
    reply((_) => 98);
    expect(
      await plugin.setCameraControl(
        camera,
        CameraDesktopControl.exposureTime,
        100,
      ),
      98,
    );
    expect(log.single.method, 'setCameraControl');
    expect(log.single.arguments, {
      'cameraName': camera.name,
      'control': 'exposureTime',
      'value': 100,
    });
  });

  test('setCameraControls sends them in order', () async {
    reply((_) => null);
    await plugin.setCameraControls(camera, {
      CameraDesktopControl.autoExposure: 0,
      CameraDesktopControl.exposureTime: 100,
    });
    expect(log.single.method, 'setCameraControls');
    expect(log.single.arguments, {
      'cameraName': camera.name,
      'controls': ['autoExposure', 'exposureTime'],
      'values': [0, 100],
    });
    reply((_) => throw PlatformException(code: 'camera_control_failed'));
    await expectLater(
      plugin.setCameraControls(camera, {CameraDesktopControl.gain: 5}),
      throwsA(isA<CameraException>()),
    );
  });

  test('setCameraControls without any does nothing', () async {
    reply((_) => null);
    await plugin.setCameraControls(camera, {});
    expect(log, isEmpty);
  });

  test('setCameraControl throws CameraException', () async {
    Matcher fails(String code) =>
        throwsA(isA<CameraException>().having((e) => e.code, 'code', code));
    Future<int> set() =>
        plugin.setCameraControl(camera, CameraDesktopControl.gain, 5);
    reply((_) => throw PlatformException(code: 'camera_control_failed'));
    await expectLater(set(), fails('camera_control_failed'));
    messenger.setMockMethodCallHandler(channel, null);
    await expectLater(set(), fails('camera_control_unavailable'));
  });
}
