import 'dart:async';
import 'dart:io';
import 'dart:ui' show AppExitResponse;

import 'package:camera_desktop/camera_desktop.dart';
import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';

/// `cameraControls`, `setCameraControl` and `setCameraControls` on Windows,
/// with CI's fake camera (windows/fake_camera_source.h). It keeps what its
/// controls are set to, and writes every value it takes to the file named by
/// the environment variable `CAMERA_DESKTOP_FAKE_CAMERA_CONTROLS_LOG`, which
/// this test needs too.
///
/// `--dart-define=CAMERA_CONTROLS_TEST=<kind>`:
///
/// * `windows-fake`: the tests.
/// * `close`: not a test but an app, that changes controls and is then
///   closed, to check from outside that closing sets them back (see
///   .github/workflows/ci.yml). How is in the environment variable
///   `CAMERA_CONTROLS_CLOSE`.
const String _kind = String.fromEnvironment('CAMERA_CONTROLS_TEST');

final File _log = File(
  Platform.environment['CAMERA_DESKTOP_FAKE_CAMERA_CONTROLS_LOG'] ?? '',
);

CameraDesktopPlugin get _plugin =>
    CameraPlatform.instance as CameraDesktopPlugin;

void main() {
  if (_kind == 'close') {
    unawaited(_changeControlsUntilClosed());
    return;
  }
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();
  if (_kind.isEmpty) {
    testWidgets('camera controls on Windows', (tester) async {
      markTestSkipped('No CAMERA_CONTROLS_TEST.');
    });
    return;
  }

  const channel = MethodChannel('plugins.flutter.io/camera_desktop');
  late CameraDescription camera;
  var linesRead = 0;

  /// What the fake camera took since the last call.
  List<String> taken() {
    final lines = _log.existsSync() ? _log.readAsLinesSync() : <String>[];
    final fresh = lines.sublist(linesRead);
    linesRead = lines.length;
    // ignore: avoid_print
    print('[camera-controls] taken: $fresh');
    return fresh;
  }

  Future<Map<CameraDesktopControl, int>> values() async => {
    for (final range in await _plugin.cameraControls(camera))
      range.control: range.value,
  };

  Matcher throwsCode(String code, [String? description]) => throwsA(
    isA<CameraException>()
        .having((e) => e.code, 'code', code)
        .having((e) => e.description, 'description', description ?? isNotEmpty),
  );

  Future<int> open() async {
    final cameraId = await _plugin.createCameraWithSettings(
      camera,
      const MediaSettings(resolutionPreset: ResolutionPreset.low, fps: 30),
    );
    await _plugin.initializeCamera(cameraId);
    return cameraId;
  }

  // What the fake camera starts with, and must end every test with.
  const original = {
    CameraDesktopControl.autoExposure: 1,
    CameraDesktopControl.exposureTime: 156,
    CameraDesktopControl.gain: 64,
    CameraDesktopControl.brightness: 3,
    CameraDesktopControl.sharpness: 75,
    CameraDesktopControl.backlightCompensation: 1,
    CameraDesktopControl.autoWhiteBalance: 1,
    CameraDesktopControl.whiteBalanceTemperature: 5000,
  };

  setUp(() async {
    camera = (await _plugin.availableCameras()).first;
    taken();
  });

  testWidgets('lists the controls and their ranges', (tester) async {
    final controls = await _plugin.cameraControls(camera);
    expect(
      [
        for (final c in controls)
          (c.control, c.minimum, c.maximum, c.step, c.defaultValue, c.value),
      ],
      [
        (CameraDesktopControl.autoExposure, 0, 1, 1, 1, 1),
        // 2^-11 to 2^-2 seconds.
        (CameraDesktopControl.exposureTime, 5, 2500, 1, 313, 156),
        (CameraDesktopControl.gain, 0, 255, 1, 0, 64),
        (CameraDesktopControl.brightness, -64, 64, 1, 0, 3),
        (CameraDesktopControl.sharpness, 0, 100, 25, 50, 75),
        (CameraDesktopControl.backlightCompensation, 0, 1, 1, 0, 1),
        (CameraDesktopControl.autoWhiteBalance, 0, 1, 1, 1, 1),
        (
          CameraDesktopControl.whiteBalanceTemperature,
          2800,
          6500,
          10,
          4600,
          5000,
        ),
      ],
    );
    final capabilities = await channel.invokeMapMethod<String, Object?>(
      'getPlatformCapabilities',
    );
    expect(capabilities!['supportsCameraControls'], isTrue);
    // Opening and closing the camera sets nothing either.
    await _plugin.dispose(await open());
    expect(taken(), isEmpty);
  });

  testWidgets('sets controls before the camera runs, dispose sets them back', (
    tester,
  ) async {
    Future<int> set(CameraDesktopControl control, int value) =>
        _plugin.setCameraControl(camera, control, value);

    expect(await set(CameraDesktopControl.autoExposure, 0), 0);
    // The nearest time the camera has: 1/64 s for 1/60 s.
    expect(await set(CameraDesktopControl.exposureTime, 167), 156);
    expect(await set(CameraDesktopControl.exposureTime, 25), 20);
    expect(await set(CameraDesktopControl.gain, 100), 100);
    expect(await set(CameraDesktopControl.sharpness, 60), 50);
    expect(taken(), [
      'exposure -6',
      'exposure -6',
      'exposure -9',
      'gain 100',
      'sharpness 50',
    ]);

    final cameraId = await open();
    expect(await values(), {
      ...original,
      CameraDesktopControl.autoExposure: 0,
      CameraDesktopControl.exposureTime: 20,
      CameraDesktopControl.gain: 100,
      CameraDesktopControl.sharpness: 50,
    });
    expect(taken(), isEmpty);
    await _plugin.dispose(cameraId);
    // Already done when dispose returns: values first, modes last.
    expect(taken(), [
      'exposure -6',
      'gain 64',
      'sharpness 75',
      'exposure auto',
    ]);
    expect(await values(), original);
  });

  testWidgets('sets controls while the camera runs', (tester) async {
    final cameraId = await open();
    final frames = StreamIterator(_plugin.onStreamedFrameAvailable(cameraId));
    Future<void> expectFrames() async {
      for (var i = 0; i < 5; i++) {
        expect(
          await frames.moveNext().timeout(const Duration(seconds: 20)),
          isTrue,
        );
      }
    }

    await expectFrames();
    await _plugin.setCameraControls(camera, {
      CameraDesktopControl.autoExposure: 0,
      CameraDesktopControl.exposureTime: 40,
      CameraDesktopControl.autoWhiteBalance: 0,
      CameraDesktopControl.whiteBalanceTemperature: 3004,
    });
    expect(taken(), [
      'exposure -6',
      'exposure -8',
      'white balance 5000',
      'white balance 3000',
    ]);
    await expectFrames();
    // Several at once run in the order they were asked for.
    final results = await Future.wait([
      _plugin.setCameraControl(camera, CameraDesktopControl.gain, 1),
      _plugin.setCameraControl(camera, CameraDesktopControl.gain, 2),
      _plugin.setCameraControl(camera, CameraDesktopControl.brightness, -5),
      _plugin.setCameraControl(camera, CameraDesktopControl.autoExposure, 1),
    ]);
    expect(results, [1, 2, -5, 1]);
    expect(taken(), ['gain 1', 'gain 2', 'brightness -5', 'exposure auto']);
    await expectFrames();
    await frames.cancel();

    // The exposure time is set back too, though its mode is on again.
    await _plugin.dispose(cameraId);
    expect(taken(), [
      'exposure -6',
      'gain 64',
      'brightness 3',
      'white balance 5000',
      'exposure auto',
      'white balance auto',
    ]);
    expect(await values(), original);
  });

  testWidgets('dispose finishes a request that is still running', (
    tester,
  ) async {
    final cameraId = await open();
    final set = _plugin.setCameraControl(camera, CameraDesktopControl.gain, 9);
    final disposed = _plugin.dispose(cameraId);
    expect(await set, 9);
    await disposed;
    expect(taken(), ['gain 9', 'gain 64']);
    // The camera opens again.
    await _plugin.dispose(await open());
    expect(await values(), original);
  });

  testWidgets('reports errors', (tester) async {
    Future<int> set(CameraDesktopControl control, int value) =>
        _plugin.setCameraControl(camera, control, value);

    await expectLater(
      set(CameraDesktopControl.contrast, 1),
      throwsCode(
        'camera_control_unavailable',
        'The camera has no control contrast',
      ),
    );
    await expectLater(
      set(CameraDesktopControl.gain, 256),
      throwsCode(
        'camera_control_out_of_range',
        '256 is outside the range of gain',
      ),
    );
    await expectLater(
      set(CameraDesktopControl.gain, 1 << 40),
      throwsCode('camera_control_out_of_range'),
    );
    // Would turn the automatic mode off.
    await expectLater(
      set(CameraDesktopControl.exposureTime, 100),
      throwsCode(
        'camera_control_failed',
        'The camera refused 100 for exposureTime',
      ),
    );
    await expectLater(
      set(CameraDesktopControl.whiteBalanceTemperature, 3000),
      throwsCode('camera_control_failed'),
    );
    const other = CameraDescription(
      name: 'nope',
      lensDirection: CameraLensDirection.external,
      sensorOrientation: 0,
    );
    await expectLater(
      _plugin.cameraControls(other),
      throwsCode('camera_not_found'),
    );
    final name = camera.name;
    for (final (method, arguments) in [
      ('cameraControls', <String, Object?>{}),
      ('setCameraControl', {'cameraName': name, 'control': 'gain'}),
      ('setCameraControl', {'cameraName': name, 'value': 1}),
      ('setCameraControl', {'cameraName': name, 'control': 1, 'value': 1}),
      ('setCameraControl', {'control': 'gain', 'value': 1}),
      ('setCameraControls', {'cameraName': name, 'controls': <String>[]}),
      (
        'setCameraControls',
        {
          'cameraName': name,
          'controls': ['gain'],
          'values': <int>[],
        },
      ),
    ]) {
      await expectLater(
        channel.invokeMethod<Object?>(method, arguments),
        throwsA(
          isA<PlatformException>().having(
            (e) => e.code,
            'code',
            'invalid_args',
          ),
        ),
        reason: '$method $arguments',
      );
    }
    expect(taken(), isEmpty);

    // Stops at the first failure; what came before stays set.
    await expectLater(
      _plugin.setCameraControls(camera, {
        CameraDesktopControl.gain: 5,
        CameraDesktopControl.brightness: 65,
        CameraDesktopControl.sharpness: 0,
      }),
      throwsCode('camera_control_out_of_range'),
    );
    await _plugin.setCameraControls(camera, {});
    expect(taken(), ['gain 5']);
    await _plugin.dispose(await open());
    expect(taken(), ['gain 64']);
    expect(await values(), original);
  });
}

/// Changes the exposure and the gain, writes "app ready" to the fake camera's
/// record, and waits for its window to be closed. `CAMERA_CONTROLS_CLOSE`:
///
/// * `no-camera`: no camera is created.
/// * `camera`: a camera runs.
/// * `busy`: a camera runs, and the gain is set all the time.
/// * `dispose`: a camera runs, and closing the window starts its dispose
///   without waiting for it.
Future<void> _changeControlsUntilClosed() async {
  WidgetsFlutterBinding.ensureInitialized();
  runApp(const SizedBox());
  final how = Platform.environment['CAMERA_CONTROLS_CLOSE'];
  final camera = (await _plugin.availableCameras()).first;
  int? cameraId;
  if (how != 'no-camera') {
    cameraId = await _plugin.createCameraWithSettings(
      camera,
      const MediaSettings(resolutionPreset: ResolutionPreset.low, fps: 30),
    );
    await _plugin.initializeCamera(cameraId);
  }
  await _plugin.setCameraControls(camera, {
    CameraDesktopControl.autoExposure: 0,
    CameraDesktopControl.exposureTime: 20,
    CameraDesktopControl.gain: 10,
  });
  _log.writeAsStringSync('app ready\n', mode: FileMode.append, flush: true);
  switch (how) {
    case 'busy':
      var gain = 0;
      Timer.periodic(const Duration(milliseconds: 1), (_) {
        for (var i = 0; i < 5; i++) {
          gain = (gain + 1) % 60;
          unawaited(
            _plugin.setCameraControl(camera, CameraDesktopControl.gain, gain),
          );
        }
      });
    case 'dispose':
      AppLifecycleListener(
        onExitRequested: () async {
          unawaited(_plugin.dispose(cameraId!));
          return AppExitResponse.exit;
        },
      );
  }
}
