import 'dart:io';
import 'dart:math';
import 'dart:typed_data';

import 'package:camera_desktop/camera_desktop.dart';
import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';

/// Microphone selection end to end: `availableMicrophones` and
/// `CameraDesktopSettings.microphoneId`, on CI's virtual cameras.
///
/// Runs only with `--dart-define=MICROPHONE_TEST=true`. That alone checks what
/// needs no microphone: the list, an unknown microphone, and a recording with
/// none chosen.
///
/// Which microphone is recorded needs two that carry their own tone, one
/// 440 Hz and one 1000 Hz (ci/fake_microphones.sh makes them on Linux):
///
/// * `MICROPHONE_TEST_440`, `MICROPHONE_TEST_1000`: their ids.
/// * `MICROPHONE_TEST_TOOL`: the program that changes them. It is run with
///   `default ID OTHER`, `unplug ID` and `plug ID`.
/// * `MICROPHONE_TEST_FFMPEG`: the ffmpeg that decodes the recordings.
const bool _enabled = bool.fromEnvironment('MICROPHONE_TEST');
const String _tool = String.fromEnvironment('MICROPHONE_TEST_TOOL');
const String _ffmpeg = String.fromEnvironment(
  'MICROPHONE_TEST_FFMPEG',
  defaultValue: 'ffmpeg',
);
const List<String> _ids = [
  String.fromEnvironment('MICROPHONE_TEST_440'),
  String.fromEnvironment('MICROPHONE_TEST_1000'),
];
const List<double> _hz = [440, 1000];
const int _rate = 48000;

/// Longer than any device change takes to reach the app.
const Duration _settle = Duration(seconds: 1);

Matcher _throwsUnavailable(String id) => throwsA(
  isA<CameraException>()
      .having((e) => e.code, 'code', 'microphone_unavailable')
      .having((e) => e.description, 'description', contains(id)),
);

void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();
  final plugin = CameraPlatform.instance as CameraDesktopPlugin;

  /// Opens the camera with the microphone [id] and calls [body].
  Future<void> withCamera(
    String? id,
    Future<void> Function(int cameraId) body, {
    bool enableAudio = true,
  }) async {
    // Not a PipeWire camera ("pw:"), which would ask for permission.
    final camera = (await plugin.availableCameras()).firstWhere(
      (c) => !c.name.contains('pw:'),
    );
    plugin.setCameraSettings(camera, CameraDesktopSettings(microphoneId: id));
    final cameraId = await plugin.createCameraWithSettings(
      camera,
      MediaSettings(
        resolutionPreset: ResolutionPreset.medium,
        fps: 30,
        enableAudio: enableAudio,
      ),
    );
    try {
      await plugin.initializeCamera(cameraId);
      await body(cameraId);
    } finally {
      await plugin.dispose(cameraId);
      plugin.setCameraSettings(camera, null);
    }
  }

  Future<File> record(int cameraId, {Future<void> Function()? during}) async {
    await plugin.startVideoRecording(cameraId);
    await Future<void>.delayed(const Duration(seconds: 2));
    await during?.call();
    final video = await plugin.stopVideoRecording(cameraId);
    return File(video.path);
  }

  group('any machine', () {
    testWidgets('lists microphones with their own ids, at most one default', (
      tester,
    ) async {
      final microphones = await plugin.availableMicrophones();
      _log('microphones: $microphones');
      expect({
        for (final m in microphones) m.id,
      }, hasLength(microphones.length));
      expect(
        microphones.where((m) => m.isDefault).length,
        lessThanOrEqualTo(1),
      );
      for (final m in microphones) {
        expect(m.id, isNotEmpty);
        expect(m.name, isNotEmpty);
      }
    });

    testWidgets('an unknown microphone fails initialize', (tester) async {
      await tester.runAsync(() async {
        const id = 'no-such-microphone';
        await expectLater(withCamera(id, (_) async {}), _throwsUnavailable(id));
        // Without sound there is no microphone to choose.
        await withCamera(id, (_) async {}, enableAudio: false);
      });
    });

    testWidgets('records with none chosen', (tester) async {
      await tester.runAsync(() async {
        await withCamera(null, (camera) async {
          final video = await record(camera);
          expect(video.lengthSync(), greaterThan(1000));
          video.deleteSync();
        });
      });
    });
  }, skip: !_enabled);

  group('two microphones', () {
    Future<void> tool(List<String> arguments) async {
      final result = await Process.run(_tool, arguments);
      expect(
        result.exitCode,
        0,
        reason: '$arguments: ${result.stdout}${result.stderr}',
      );
      await Future<void>.delayed(_settle);
    }

    Future<void> setDefault(int i) => tool(['default', _ids[i], _ids[1 - i]]);

    /// Expects [video] to have the tone of microphone [i] for at least
    /// [seconds], and the other's at no time. Deletes it.
    Future<void> expectOnly(int i, File video, {double seconds = 1.2}) async {
      final tones = await _tones(video);
      _log(
        '${video.path}: ${[for (final t in tones) t.toStringAsFixed(2)]} s '
        'of $_hz Hz',
      );
      expect(tones[i], greaterThan(seconds), reason: 'the chosen microphone');
      expect(tones[1 - i], 0, reason: 'the other microphone');
      video.deleteSync();
    }

    testWidgets('lists both, and which is the default', (tester) async {
      await tester.runAsync(() async {
        for (final i in [1, 0]) {
          await setDefault(i);
          final microphones = await plugin.availableMicrophones();
          _log('default ${_ids[i]}: $microphones');
          expect([for (final m in microphones) m.id], unorderedEquals(_ids));
          expect(microphones.singleWhere((m) => m.isDefault).id, _ids[i]);
        }
      });
    });

    testWidgets('records the chosen one whichever is the default, and the '
        'default when none is chosen', (tester) async {
      await tester.runAsync(() async {
        for (final byDefault in [1, 0]) {
          await setDefault(byDefault);
          for (final chosen in [0, 1, null]) {
            _log('default $byDefault, chosen $chosen');
            await withCamera(chosen == null ? null : _ids[chosen], (
              camera,
            ) async {
              await expectOnly(chosen ?? byDefault, await record(camera));
            });
          }
        }
      });
    });

    testWidgets('unplugged after initialize, it fails the recording', (
      tester,
    ) async {
      await tester.runAsync(() async {
        await setDefault(1);
        await withCamera(_ids[0], (camera) async {
          await tool(['unplug', _ids[0]]);
          try {
            expect(
              [for (final m in await plugin.availableMicrophones()) m.id],
              [_ids[1]],
            );
            await expectLater(
              plugin.startVideoRecording(camera),
              _throwsUnavailable(_ids[0]),
            );
          } finally {
            await tool(['plug', _ids[0]]);
          }
          // Plugged in again, it has the same id.
          await expectOnly(0, await record(camera));
        });
      });
    });

    testWidgets('unplugged during a recording, it is reported and never '
        'replaced', (tester) async {
      await tester.runAsync(() async {
        await setDefault(1);
        await withCamera(_ids[0], (camera) async {
          final errors = <String>[];
          final subscription = plugin
              .onCameraError(camera)
              .listen((e) => errors.add(e.description));
          try {
            final video = await record(
              camera,
              during: () async {
                expect(errors, isEmpty);
                await tool(['unplug', _ids[0]]);
                await Future<void>.delayed(const Duration(seconds: 2));
              },
            );
            _log('errors: $errors');
            if (Platform.isWindows) {
              // Media Foundation stops the camera, and may say so twice.
              expect(errors, isNotEmpty);
              expect(await _videoSeconds(video), greaterThan(1.5));
            } else {
              expect(errors, hasLength(1));
              // The video goes on without sound: 2 s before, 3 s after.
              expect(await _videoSeconds(video), greaterThan(4));
            }
            await expectOnly(0, video);
            await expectLater(
              plugin.startVideoRecording(camera),
              _throwsUnavailable(_ids[0]),
            );
          } finally {
            await subscription.cancel();
            await tool(['plug', _ids[0]]);
          }
        });
      });
    });
  }, skip: !_enabled || _tool.isEmpty);
}

// ignore: avoid_print
void _log(String message) => print('[microphone] $message');

/// For how many seconds of [video]'s sound each of [_hz] is heard.
Future<List<double>> _tones(File video) async {
  final result = await Process.run(_ffmpeg, [
    ...['-v', 'error', '-i', video.path, '-vn', '-ac', '1'],
    ...['-ar', '$_rate', '-f', 'f32le', '-'],
  ], stdoutEncoding: null);
  expect(result.exitCode, 0, reason: '${result.stderr}');
  final bytes = Uint8List.fromList(result.stdout as List<int>);
  final samples = Float32List.view(bytes.buffer, 0, bytes.length ~/ 4);
  // A tenth of a second holds whole periods of both tones.
  const window = _rate ~/ 10;
  final seconds = [0.0, 0.0];
  for (var start = 0; start + window <= samples.length; start += window) {
    for (var tone = 0; tone < _hz.length; tone++) {
      var re = 0.0, im = 0.0;
      for (var i = 0; i < window; i++) {
        final phase = 2 * pi * _hz[tone] * i / _rate;
        re += samples[start + i] * cos(phase);
        im += samples[start + i] * sin(phase);
      }
      if (2 * sqrt(re * re + im * im) / window > 0.05) seconds[tone] += 0.1;
    }
  }
  return seconds;
}

/// The length of [video]'s picture, from its frames.
Future<double> _videoSeconds(File video) async {
  final result = await Process.run(_ffmpeg, [
    ...['-i', video.path, '-map', '0:v:0', '-f', 'null', '-'],
  ]);
  final times = RegExp(
    r'time=(\d+):(\d+):([\d.]+)',
  ).allMatches('${result.stderr}');
  expect(times, isNotEmpty, reason: '${result.stderr}');
  final last = times.last;
  return int.parse(last[1]!) * 3600 +
      int.parse(last[2]!) * 60 +
      double.parse(last[3]!);
}
