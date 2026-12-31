import 'dart:async';
import 'dart:io';
import 'dart:ui' show AppExitType;

import 'package:camera_desktop/camera_desktop.dart';
import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';

/// The image controls of a V4L2 camera (`CameraDesktopPlugin.cameraControls`)
/// against the kernel, checked with `v4l2-ctl`, another program.
///
/// Runs only on CI, with two virtual cameras given by device path:
///
/// * `--dart-define=CAMERA_CONTROLS_TEST_CAMERA=/dev/videoN`: a `vivid`
///   camera, whose brightness, contrast and gain can be set. It has no
///   exposure time or white balance.
/// * `--dart-define=CAMERA_CONTROLS_TEST_CAMERA_WITHOUT=/dev/videoN`: a
///   v4l2loopback camera, which has none of the controls.
///
/// Built as an app (`flutter build linux -t` this file) and started with the
/// environment variables `CAMERA_CONTROLS_TEST_CLOSE` and
/// `CAMERA_CONTROLS_TEST_CAMERA`, it changes a control and closes in one of the
/// ways an app does ([_closeApp]), for CI to check that the control is set
/// back.
const String _device = String.fromEnvironment('CAMERA_CONTROLS_TEST_CAMERA');
const String _deviceWithout = String.fromEnvironment(
  'CAMERA_CONTROLS_TEST_CAMERA_WITHOUT',
);

CameraDesktopPlugin get _plugin =>
    CameraPlatform.instance as CameraDesktopPlugin;

CameraDescription _camera(String device) => CameraDescription(
  name: 'CI ($device)',
  lensDirection: CameraLensDirection.external,
  sensorOrientation: 0,
);

void main() {
  final close = Platform.environment['CAMERA_CONTROLS_TEST_CLOSE'];
  if (close != null) {
    unawaited(_closeApp(close));
  } else {
    _tests();
  }
}

/// Opens the camera, changes its brightness, says so, and closes: with
/// `window` when CI closes the window, with `pop` or `exitApplication` by
/// itself.
Future<void> _closeApp(String how) async {
  WidgetsFlutterBinding.ensureInitialized();
  runApp(const ColoredBox(color: Color(0xFF0000FF)));
  final camera = _camera(Platform.environment['CAMERA_CONTROLS_TEST_CAMERA']!);
  final id = await _plugin.createCameraWithSettings(
    camera,
    const MediaSettings(resolutionPreset: ResolutionPreset.low),
  );
  await _plugin.initializeCamera(id);
  final now = await _plugin.setCameraControl(
    camera,
    CameraDesktopControl.brightness,
    7,
  );
  stdout.writeln('brightness is $now');
  await stdout.flush();
  // For CI to see it changed.
  await Future<void>.delayed(const Duration(seconds: 3));
  switch (how) {
    case 'window':
      break;
    case 'pop':
      await SystemNavigator.pop();
    case 'exitApplication':
      await ServicesBinding.instance.exitApplication(AppExitType.required);
    default:
      throw ArgumentError.value(how, 'CAMERA_CONTROLS_TEST_CLOSE');
  }
}

void _tests() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();

  final skip = _device.isEmpty || _deviceWithout.isEmpty
      ? "Needs CI's virtual cameras."
      : null;
  final camera = _camera(_device);

  Future<String> v4l2Ctl(List<String> arguments) async {
    final result = await Process.run('v4l2-ctl', ['-d', _device, ...arguments]);
    expect(result.exitCode, 0, reason: '${result.stderr}');
    return result.stdout as String;
  }

  /// The brightness, contrast and gain, as another program sees them.
  Future<List<int>> values() async => [
    for (final line in (await v4l2Ctl([
      '-C',
      'brightness,contrast,gain',
    ])).trim().split('\n'))
      int.parse(line.split(':').last),
  ];

  Matcher throwsCode(String code, String description) => throwsA(
    isA<CameraException>()
        .having((e) => e.code, 'code', code)
        .having((e) => e.description, 'description', description),
  );

  setUp(() async {
    if (skip != null) return;
    // Values that are not the defaults, so that setting back can't be mistaken
    // for a reset. With its automatic gain on, vivid's gain changes by itself.
    await v4l2Ctl(['-c', 'gain_automatic=0']);
    await v4l2Ctl(['-c', 'brightness=90,contrast=91,gain=92']);
  });

  testWidgets('lists what the camera has', (tester) async {
    final controls = await _plugin.cameraControls(camera);
    expect(
      [
        for (final c in controls)
          (c.control, c.minimum, c.maximum, c.step, c.defaultValue, c.value),
      ],
      [
        (CameraDesktopControl.gain, 0, 255, 1, 100, 92),
        (CameraDesktopControl.brightness, 0, 255, 1, 128, 90),
        (CameraDesktopControl.contrast, 0, 255, 1, 128, 91),
      ],
    );
    expect(await values(), [90, 91, 92]);
  }, skip: skip != null);

  testWidgets('sets controls before and while the camera runs, and sets them '
      'back at dispose', (tester) async {
    expect(
      await _plugin.setCameraControl(
        camera,
        CameraDesktopControl.brightness,
        10,
      ),
      10,
    );
    expect(await values(), [10, 91, 92]);

    final id = await _plugin.createCameraWithSettings(
      camera,
      const MediaSettings(resolutionPreset: ResolutionPreset.low),
    );
    await _plugin.initializeCamera(id);
    expect(await values(), [10, 91, 92]);
    final frames = StreamIterator(_plugin.onStreamedFrameAvailable(id));
    expect(await frames.moveNext(), isTrue);
    await _plugin.setCameraControls(camera, {
      CameraDesktopControl.contrast: 20,
      CameraDesktopControl.gain: 30,
      CameraDesktopControl.brightness: 40,
    });
    expect(await values(), [40, 20, 30]);
    expect(await frames.moveNext(), isTrue);
    await frames.cancel();

    // Requests in flight when the camera is disposed: they come first.
    unawaited(
      _plugin.setCameraControl(camera, CameraDesktopControl.contrast, 21),
    );
    await _plugin.dispose(id);
    expect(await values(), [90, 91, 92]);
  }, skip: skip != null);

  testWidgets('says what is wrong', (tester) async {
    await expectLater(
      _plugin.setCameraControl(camera, CameraDesktopControl.exposureTime, 100),
      throwsCode(
        'camera_control_unavailable',
        'The camera has no control exposureTime',
      ),
    );
    await expectLater(
      _plugin.setCameraControl(camera, CameraDesktopControl.gain, 256),
      throwsCode(
        'camera_control_out_of_range',
        '256 is outside the range of gain',
      ),
    );
    await expectLater(
      _plugin.cameraControls(
        const CameraDescription(
          name: 'CI',
          lensDirection: CameraLensDirection.external,
          sensorOrientation: 0,
        ),
      ),
      throwsCode(
        'invalid_camera_name',
        'Could not extract device path from camera name',
      ),
    );
    const channel = MethodChannel('plugins.flutter.io/camera_desktop');
    await expectLater(
      channel.invokeMethod<void>('setCameraControls', {
        'cameraName': camera.name,
        'controls': ['gain', 'contrast'],
        'values': [1],
      }),
      throwsA(
        isA<PlatformException>()
            .having((e) => e.code, 'code', 'invalid_args')
            .having((e) => e.message, 'message', 'Missing controls or values'),
      ),
    );
    expect(await values(), [90, 91, 92]);
    final capabilities = await channel.invokeMapMethod<String, Object?>(
      'getPlatformCapabilities',
    );
    expect(capabilities?['supportsCameraControls'], isTrue);
  }, skip: skip != null);

  testWidgets('a camera without controls has none', (tester) async {
    for (final device in [_deviceWithout, 'pw:42', '/dev/video99']) {
      expect(await _plugin.cameraControls(_camera(device)), isEmpty);
      await expectLater(
        _plugin.setCameraControl(
          _camera(device),
          CameraDesktopControl.brightness,
          1,
        ),
        throwsCode(
          'camera_control_unavailable',
          'The camera has no control brightness',
        ),
      );
    }
  }, skip: skip != null);
}
