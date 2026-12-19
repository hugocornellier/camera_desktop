import 'dart:async';
import 'dart:io';
import 'dart:typed_data';
import 'dart:ui' as ui;

import 'package:camera_desktop/camera_desktop.dart';
import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';

/// Mirroring end to end on CI's virtual cameras, by pixel content: the
/// camera sees a picture whose left half is red and right half blue, so a
/// mirrored frame has blue on the left.
///
/// Covers the image stream and photos, and records videos for the CI job to
/// check (see [_videoDir]):
///
/// * frames are mirrored by default, from the first one;
/// * `CameraDesktopSettings.mirror: false` gives unmirrored frames from the
///   first one;
/// * `setMirror` toggles a running camera both ways, and the frame size, the
///   stream format, the capture format and the frame rate stay as they are.
///
/// Runs only with `--dart-define=MIRROR_TEST_CAMERA=<kind>`:
///
/// * `linux-loopback`: a v4l2loopback camera fed the split picture at
///   640x480, 30 fps.
/// * `windows-fake`: the test-only fake camera
///   (windows/fake_camera_source.h) with
///   `CAMERA_DESKTOP_FAKE_CAMERA_PATTERN=split`, in YUY2.
/// * `windows-fake-mjpg`: the same with `CAMERA_DESKTOP_FAKE_CAMERA_MJPG=1`,
///   capturing its MJPG format, as USB webcams deliver their larger sizes.
const String _ciCamera = String.fromEnvironment('MIRROR_TEST_CAMERA');

/// When set (`--dart-define=MIRROR_TEST_VIDEO_DIR=<dir>`), each test also
/// records, and copies the recording to `<dir>/<name>.mp4`. The CI job then
/// checks the frames of each file (ci/check_mirrored_video.py):
///
/// * `default-mirrored`, `setting-unmirrored`: the whole file;
/// * `toggle-off`: mirrored at the start, unmirrored at the end;
/// * `toggle-on`: recorded next on the same camera, unmirrored at the
///   start, mirrored at the end.
const String _videoDir = String.fromEnvironment('MIRROR_TEST_VIDEO_DIR');

/// The rate the virtual cameras run at.
const double _fps = 30;

/// Relative tolerance of the delivered rate, as in frame_rate_test.dart.
const double _ciTolerance = 0.15;

enum _Look { mirrored, unmirrored, other }

void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();

  final plugin = CameraPlatform.instance as CameraDesktopPlugin;

  Future<CameraDescription?> camera() async {
    if (_ciCamera.isEmpty) return null;
    final all = await plugin.availableCameras();
    if (all.isEmpty) fail('MIRROR_TEST_CAMERA set but no camera found');
    return all.first;
  }

  /// Opens [description] at 640x480, 30 fps, streaming BGRA. [mirror] null
  /// passes no CameraDesktopSettings (the default).
  Future<int> open(CameraDescription description, {bool? mirror}) async {
    final mjpg = _ciCamera == 'windows-fake-mjpg';
    if (mirror != null || mjpg) {
      plugin.setCameraSettings(
        description,
        CameraDesktopSettings(
          mirror: mirror ?? true,
          captureFormat: mjpg
              ? const CameraDesktopCaptureFormatRequest(
                  width: 640,
                  height: 480,
                  encoding: CameraDesktopCaptureEncoding.mjpeg,
                  frameRate: _fps,
                )
              : null,
        ),
      );
    }
    final cameraId = await plugin.createCameraWithSettings(
      description,
      const MediaSettings(
        resolutionPreset: ResolutionPreset.medium,
        fps: 30,
        enableAudio: false,
      ),
    );
    addTearDown(() async {
      await plugin.dispose(cameraId);
      plugin.setCameraSettings(description, null);
    });
    await plugin.initializeCamera(
      cameraId,
      imageFormatGroup: ImageFormatGroup.bgra8888,
    );
    final active = plugin.activeCaptureFormat(cameraId);
    // ignore: avoid_print
    print(
      '[mirror-pattern] $_ciCamera: opened with mirror $mirror, '
      'active ${active?.format.width}x${active?.format.height} '
      '${active?.format.rawEncoding} at ${active?.frameRate} fps',
    );
    if (mjpg) {
      expect(active?.format.encoding, CameraDesktopCaptureEncoding.mjpeg);
    }
    return cameraId;
  }

  /// The first [count] frames the stream delivers once it is listened to.
  Future<List<CameraImageData>> firstFrames(int cameraId, int count) async {
    final frames = <CameraImageData>[];
    final done = Completer<void>();
    final sub = plugin.onStreamedFrameAvailable(cameraId).listen((frame) {
      frames.add(frame);
      if (frames.length == count && !done.isCompleted) done.complete();
    });
    try {
      await done.future.timeout(const Duration(seconds: 30));
    } finally {
      await sub.cancel();
    }
    return frames;
  }

  /// Waits (up to 3 s) for a frame that looks like [want], then returns the
  /// [count] frames that follow it: a toggle applies from the next frame the
  /// camera delivers, and frames already on their way may still show the old
  /// orientation.
  Future<List<CameraImageData>> framesAfterSwitch(
    int cameraId,
    _Look want,
    int count,
  ) async {
    final frames = <CameraImageData>[];
    var switched = false;
    final done = Completer<void>();
    final sub = plugin.onStreamedFrameAvailable(cameraId).listen((frame) {
      if (!switched) {
        switched = _lookOfFrame(frame) == want;
        return;
      }
      frames.add(frame);
      if (frames.length == count && !done.isCompleted) done.complete();
    });
    try {
      await done.future.timeout(
        const Duration(seconds: 30),
        onTimeout: () => fail(
          switched
              ? 'Only ${frames.length} frames after the switch'
              : 'No frame looked $want',
        ),
      );
    } finally {
      await sub.cancel();
    }
    return frames;
  }

  /// The median of five one-second frame counts after a 1.5 s warm-up (see
  /// steadyRate in frame_rate_test.dart): a busy CI runner's one-off stall
  /// is left out.
  Future<double> steadyRate(int cameraId) async {
    const windows = 5;
    final warmUp = Stopwatch();
    final watch = Stopwatch();
    final counts = List<int>.filled(windows, 0);
    final done = Completer<void>();
    final sub = plugin.onStreamedFrameAvailable(cameraId).listen((_) {
      if (!warmUp.isRunning && !watch.isRunning) warmUp.start();
      if (warmUp.isRunning && warmUp.elapsedMilliseconds >= 1500) {
        warmUp.stop();
        watch.start();
        return;
      }
      if (!watch.isRunning) return;
      final window = watch.elapsedMicroseconds ~/ 1000000;
      if (window < windows) {
        counts[window]++;
      } else if (!done.isCompleted) {
        done.complete();
      }
    });
    try {
      await done.future.timeout(const Duration(seconds: windows + 30));
    } finally {
      await sub.cancel();
    }
    final sorted = [...counts]..sort();
    return sorted[windows ~/ 2].toDouble();
  }

  Future<_Look> photoLook(int cameraId) async {
    final photo = await plugin.takePicture(cameraId);
    final bytes = await photo.readAsBytes();
    final codec = await ui.instantiateImageCodec(bytes);
    final image = (await codec.getNextFrame()).image;
    final rgba = (await image.toByteData(
      format: ui.ImageByteFormat.rawRgba,
    ))!.buffer.asUint8List();
    final look = _look(
      rgba,
      image.width,
      image.height,
      image.width * 4,
      redOffset: 0,
      blueOffset: 2,
    );
    // ignore: avoid_print
    print(
      '[mirror-pattern] $_ciCamera: photo ${image.width}x${image.height} '
      '${look.name}',
    );
    image.dispose();
    codec.dispose();
    return look;
  }

  /// Records for [seconds] (calling [during] half way) and copies the file
  /// to [_videoDir]/[name].mp4, when [_videoDir] is set.
  Future<void> record(
    int cameraId,
    String name, {
    double seconds = 3,
    Future<void> Function()? during,
  }) async {
    if (_videoDir.isEmpty) {
      if (during != null) await during();
      return;
    }
    await plugin.startVideoRecording(cameraId);
    final half = Duration(milliseconds: (seconds * 500).round());
    await Future<void>.delayed(half);
    if (during != null) await during();
    await Future<void>.delayed(half);
    final video = await plugin.stopVideoRecording(cameraId);
    final out = File('$_videoDir${Platform.pathSeparator}$name.mp4');
    await out.parent.create(recursive: true);
    await File(video.path).copy(out.path);
    // ignore: avoid_print
    print(
      '[mirror-pattern] $_ciCamera: recorded $name '
      '(${await out.length()} bytes) from ${video.path}',
    );
  }

  void expectAll(List<CameraImageData> frames, _Look want, String what) {
    final looks = frames.map(_lookOfFrame).toList();
    // ignore: avoid_print
    print(
      '[mirror-pattern] $_ciCamera: $what: '
      '${looks.map((l) => l.name).join(' ')}',
    );
    expect(looks, everyElement(want), reason: what);
  }

  testWidgets('frames are mirrored by default, from the first one', (
    tester,
  ) async {
    final description = await camera();
    if (description == null) {
      markTestSkipped('No MIRROR_TEST_CAMERA.');
      return;
    }
    final cameraId = await open(description);
    expectAll(
      await firstFrames(cameraId, 10),
      _Look.mirrored,
      'default, first 10 frames',
    );
    expect(await photoLook(cameraId), _Look.mirrored);
    await record(cameraId, 'default-mirrored');
  }, timeout: const Timeout(Duration(minutes: 2)));

  testWidgets('CameraDesktopSettings.mirror: false gives unmirrored frames '
      'from the first one', (tester) async {
    final description = await camera();
    if (description == null) {
      markTestSkipped('No MIRROR_TEST_CAMERA.');
      return;
    }
    final cameraId = await open(description, mirror: false);
    expectAll(
      await firstFrames(cameraId, 10),
      _Look.unmirrored,
      'mirror: false, first 10 frames',
    );
    expect(await photoLook(cameraId), _Look.unmirrored);
    await record(cameraId, 'setting-unmirrored');
  }, timeout: const Timeout(Duration(minutes: 2)));

  testWidgets('setMirror toggles a running camera and keeps its size, '
      'format and frame rate', (tester) async {
    final description = await camera();
    if (description == null) {
      markTestSkipped('No MIRROR_TEST_CAMERA.');
      return;
    }
    final capabilities = await plugin.getPlatformCapabilities();
    expect(capabilities['supportsMirrorControl'], isTrue);

    final cameraId = await open(description);
    final active = plugin.activeCaptureFormat(cameraId);
    expect(active, isNotNull);
    final fixed = plugin.isFrameRateFixed(cameraId);

    final before = await firstFrames(cameraId, 5);
    expectAll(before, _Look.mirrored, 'before setMirror');
    final rateBefore = await steadyRate(cameraId);

    // Off, while recording: the recording turns unmirrored too.
    await record(
      cameraId,
      'toggle-off',
      during: () => plugin.setMirror(cameraId, false),
    );
    final off = await framesAfterSwitch(cameraId, _Look.unmirrored, 10);
    expectAll(off, _Look.unmirrored, 'after setMirror(false)');
    expect(await photoLook(cameraId), _Look.unmirrored);
    final rateOff = await steadyRate(cameraId);

    // On again, in a second recording on the same camera: recording twice
    // works, and the stream keeps running after each recording.
    await record(
      cameraId,
      'toggle-on',
      during: () => plugin.setMirror(cameraId, true),
    );
    final on = await framesAfterSwitch(cameraId, _Look.mirrored, 10);
    expectAll(on, _Look.mirrored, 'after setMirror(true)');
    expect(await photoLook(cameraId), _Look.mirrored);
    final rateOn = await steadyRate(cameraId);

    // ignore: avoid_print
    print(
      '[mirror-pattern] $_ciCamera: ${before.last.width}x'
      '${before.last.height} ${before.last.format.raw}, '
      '$rateBefore fps, off $rateOff fps, on again $rateOn fps; '
      'active ${active!.format.width}x${active.format.height} '
      '${active.format.rawEncoding} at ${active.frameRate}, held $fixed',
    );
    for (final frames in [off, on]) {
      for (final f in frames) {
        expect(f.width, before.last.width);
        expect(f.height, before.last.height);
        expect(f.format.raw, before.last.format.raw);
        expect(f.format.group, ImageFormatGroup.bgra8888);
      }
    }
    // What initialize reported still describes what is running.
    expect(plugin.activeCaptureFormat(cameraId), same(active));
    expect(before.last.width, active.format.width);
    expect(before.last.height, active.format.height);
    expect(active.frameRate, closeTo(_fps, 0.01));
    // The camera's rate, as frame_rate_test.dart checks it.
    expect(rateBefore, closeTo(_fps, _fps * _ciTolerance));
    // setMirror keeps it: each state streams at the rate measured before
    // (on the same runner, so a busy one that slows every stream down a
    // little doesn't count as a change).
    for (final rate in [rateOff, rateOn]) {
      expect(rate, closeTo(rateBefore, rateBefore * _ciTolerance));
    }
  }, timeout: const Timeout(Duration(minutes: 3)));
}

_Look _lookOfFrame(CameraImageData frame) {
  final plane = frame.planes.first;
  // BGRA: blue is byte 0, red byte 2.
  return _look(
    plane.bytes,
    frame.width,
    frame.height,
    plane.bytesPerRow,
    redOffset: 2,
    blueOffset: 0,
  );
}

/// Whether a 4-byte-a-pixel picture shows the split pattern mirrored (blue
/// left, red right), unmirrored (red left, blue right), or neither. Looks at
/// three rows, and three columns in each half away from the middle.
_Look _look(
  Uint8List bytes,
  int width,
  int height,
  int bytesPerRow, {
  required int redOffset,
  required int blueOffset,
}) {
  String colour(int x, int y) {
    final i = y * bytesPerRow + x * 4;
    final r = bytes[i + redOffset], b = bytes[i + blueOffset];
    if (r > 150 && b < 100) return 'red';
    if (b > 150 && r < 100) return 'blue';
    return 'other';
  }

  final left = <String>{}, right = <String>{};
  for (final y in [height ~/ 4, height ~/ 2, height * 3 ~/ 4]) {
    for (final x in [width ~/ 8, width ~/ 4, width * 3 ~/ 8]) {
      left.add(colour(x, y));
      right.add(colour(width - 1 - x, y));
    }
  }
  if (left.length == 1 && right.length == 1) {
    if (left.first == 'blue' && right.first == 'red') return _Look.mirrored;
    if (left.first == 'red' && right.first == 'blue') return _Look.unmirrored;
  }
  return _Look.other;
}
