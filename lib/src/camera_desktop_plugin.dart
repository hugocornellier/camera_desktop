import 'dart:async';
import 'dart:math';

import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';
import 'package:stream_transform/stream_transform.dart';

import 'camera_control.dart';
import 'camera_settings.dart';
import 'capture_format.dart';
import 'image_stream_ffi.dart';
import 'microphone.dart';

/// Desktop implementation of [CameraPlatform].
///
/// On Linux, uses GStreamer + V4L2. On macOS, uses AVFoundation.
/// On Windows, uses Media Foundation (IMFCaptureEngine).
///
/// This plugin registers itself as the camera platform implementation for
/// desktop. When an app depends on both `camera` and `camera_desktop`, Flutter
/// automatically calls [registerWith], making [CameraController] work out of
/// the box.
class CameraDesktopPlugin extends CameraPlatform {
  /// Creates a new [CameraDesktopPlugin].
  ///
  /// The [channel] parameter is exposed for testing only.
  CameraDesktopPlugin({
    @visibleForTesting MethodChannel? channel,
    this.mirrorPreview = true,
  }) : _channel =
           channel ?? const MethodChannel('plugins.flutter.io/camera_desktop');

  /// Registers this class as the default [CameraPlatform] implementation.
  static void registerWith() {
    CameraPlatform.instance = CameraDesktopPlugin();
  }

  /// The method channel used to communicate with the native platform.
  final MethodChannel _channel;

  /// Returns desktop backend capabilities for feature-gating advanced controls.
  ///
  /// Keys are stable capability names (e.g. `supportsMirrorControl`).
  /// If the native side does not implement this method yet, returns an empty map.
  Future<Map<String, bool>> getPlatformCapabilities() async {
    try {
      final raw = await _channel.invokeMapMethod<String, dynamic>(
        'getPlatformCapabilities',
      );
      if (raw == null) return const <String, bool>{};
      final out = <String, bool>{};
      raw.forEach((key, value) {
        if (value is bool) {
          out[key] = value;
        }
      });
      return out;
    } on MissingPluginException {
      return const <String, bool>{};
    } on PlatformException {
      return const <String, bool>{};
    }
  }

  /// Has no effect: mirroring is done natively on every platform.
  ///
  /// Use [CameraDesktopSettings.mirror] before a camera is initialized, or
  /// [setMirror] while it runs.
  @Deprecated(
    'Has no effect. Use CameraDesktopSettings.mirror or setMirror instead.',
  )
  final bool mirrorPreview;

  /// Whether the native → Dart method-call handler has been installed.
  bool _nativeCallHandlerSet = false;

  /// Lazily installs the native → Dart method-call handler.
  ///
  /// Called before the first camera is created. This cannot run in the
  /// constructor because [registerWith] executes during plugin registration,
  /// before [WidgetsFlutterBinding.ensureInitialized].
  void _ensureNativeCallHandler() {
    if (!_nativeCallHandlerSet) {
      _channel.setMethodCallHandler(_handleNativeCall);
      _nativeCallHandlerSet = true;
    }
  }

  /// Mapping from cameraId to textureId (separate to decouple lifecycles).
  final Map<int, int> _textureIds = {};

  /// Settings from [setCameraSettings], by camera name.
  final Map<String, CameraDesktopSettings> _settings = {};

  /// Camera names, by camera id, to find a camera's settings at
  /// initialization.
  final Map<int, String> _cameraNames = {};

  /// Cameras initialized to stream full-range `yuv420` frames: their
  /// fallback frames are `'420f'`, everyone else's `'420v'`.
  final Set<int> _fullRangeCameras = {};

  /// Whether each initialized camera holds its frame rate.
  final Map<int, bool> _frameRateFixed = {};

  /// The format each initialized camera captures in, where reported.
  final Map<int, CameraDesktopActiveCaptureFormat> _activeCaptureFormats = {};

  /// Sets [camera]'s settings beyond the `camera` API (null: the defaults).
  /// They apply when the camera is next initialized, including by a
  /// `CameraController`, which creates and initializes a camera in one call.
  ///
  /// ```dart
  /// (CameraPlatform.instance as CameraDesktopPlugin).setCameraSettings(
  ///   camera,
  ///   const CameraDesktopSettings(yuv420Range: CameraDesktopYuvRange.full),
  /// );
  /// ```
  void setCameraSettings(
    CameraDescription camera,
    CameraDesktopSettings? settings,
  ) {
    if (settings == null) {
      _settings.remove(camera.name);
    } else {
      _settings[camera.name] = settings;
    }
  }

  /// Whether [cameraId] holds its frame rate in dim light, as asked with
  /// [CameraDesktopSettings.fixedFrameRate]: false when it wasn't asked, or
  /// when the camera or platform can't; null before the camera is
  /// initialized. With a `CameraController`, pass its `cameraId`.
  bool? isFrameRateFixed(int cameraId) => _frameRateFixed[cameraId];

  /// Whether [camera] can list and select capture formats
  /// ([availableCaptureFormats], [CameraDesktopSettings.captureFormat]):
  /// true on macOS and Windows, and on Linux for V4L2 cameras; false for
  /// Linux PipeWire cameras, and where the platform doesn't implement it.
  Future<bool> supportsCaptureFormatSelection(CameraDescription camera) =>
      _supportsCaptureFormatSelection(camera.name);

  Future<bool> _supportsCaptureFormatSelection(String cameraName) async {
    try {
      return await _channel.invokeMethod<bool>(
            'supportsCaptureFormatSelection',
            {'cameraName': cameraName},
          ) ??
          false;
    } on MissingPluginException {
      return false;
    }
  }

  /// The formats [camera] can capture in, in the camera's own order, for
  /// [CameraDesktopSettings.captureFormat]. Empty when
  /// [supportsCaptureFormatSelection] is false.
  Future<List<CameraDesktopCaptureFormat>> availableCaptureFormats(
    CameraDescription camera,
  ) async {
    if (!await supportsCaptureFormatSelection(camera)) return const [];
    try {
      final result = await _channel.invokeListMethod<Map<Object?, Object?>>(
        'availableCaptureFormats',
        {'cameraName': camera.name},
      );
      return [...?result?.map(CameraDesktopCaptureFormat.fromMap)];
    } on PlatformException catch (e) {
      throw CameraException(e.code, e.message);
    }
  }

  /// The format [cameraId] captures in, whether its resolution preset or its
  /// [CameraDesktopSettings.captureFormat] selected it; null before the
  /// camera is initialized, and where the platform doesn't report it. With a
  /// `CameraController`, pass its `cameraId`.
  CameraDesktopActiveCaptureFormat? activeCaptureFormat(int cameraId) =>
      _activeCaptureFormats[cameraId];

  /// The microphones that can record now, for
  /// [CameraDesktopSettings.microphoneId]. Empty when there are none.
  ///
  /// Needs no microphone permission, and doesn't ask for it.
  Future<List<CameraDesktopMicrophone>> availableMicrophones() async {
    try {
      final result = await _channel.invokeListMethod<Map<Object?, Object?>>(
        'availableMicrophones',
      );
      return [...?result?.map(CameraDesktopMicrophone.fromMap)];
    } on PlatformException catch (e) {
      throw CameraException(e.code, e.message);
    }
  }

  /// The image controls [camera] has, such as its exposure time, with their
  /// ranges and present values, in the order of [CameraDesktopControl].
  ///
  /// Empty for a camera without any. On macOS only USB cameras have them, on
  /// Linux V4L2 cameras (not PipeWire ones), and on Windows cameras whose
  /// driver does. A sandboxed macOS app needs the
  /// `com.apple.security.device.usb` entitlement; without it, the list is
  /// empty too.
  Future<List<CameraDesktopControlRange>> cameraControls(
    CameraDescription camera,
  ) async {
    try {
      final result = await _channel.invokeListMethod<Map<Object?, Object?>>(
        'cameraControls',
        {'cameraName': camera.name},
      );
      return [...?result?.map(CameraDesktopControlRange.fromMap).nonNulls]
        ..sort((a, b) => a.control.index.compareTo(b.control.index));
    } on MissingPluginException {
      return const [];
    } on PlatformException catch (e) {
      throw CameraException(e.code, e.message);
    }
  }

  /// Sets one of [camera]'s [cameraControls] and returns the value the camera
  /// then reports. It works while the camera runs, and before.
  ///
  /// To set the exposure by hand, turn [CameraDesktopControl.autoExposure]
  /// off first:
  ///
  /// ```dart
  /// await plugin.setCameraControl(camera, CameraDesktopControl.autoExposure, 0);
  /// await plugin.setCameraControl(camera, CameraDesktopControl.exposureTime, 100);
  /// ```
  ///
  /// The camera keeps the values until it is unplugged, for every app that
  /// uses it, so they are set back to what they were when the camera is
  /// disposed or the app closes. That doesn't happen when the app is killed or
  /// ends with `exit()`, nor on Windows with `exitApplication`: wait for the
  /// camera's `dispose` first.
  ///
  /// Throws a `CameraException`: `camera_control_unavailable` when the camera
  /// or platform doesn't have the control, `camera_control_out_of_range`, or
  /// `camera_control_failed` when the camera refuses the value.
  Future<int> setCameraControl(
    CameraDescription camera,
    CameraDesktopControl control,
    int value,
  ) async {
    try {
      final result = await _channel.invokeMethod<int>('setCameraControl', {
        'cameraName': camera.name,
        'control': control.name,
        'value': value,
      });
      return result!;
    } on MissingPluginException {
      throw CameraException(
        'camera_control_unavailable',
        'Camera controls are not available on this platform',
      );
    } on PlatformException catch (e) {
      throw CameraException(e.code, e.message);
    }
  }

  /// Sets several of [camera]'s [cameraControls], in the order given, without
  /// reading them back: the quickest way to change between two exposures while
  /// the camera runs. Otherwise as [setCameraControl]; what came before a
  /// control that fails stays set.
  Future<void> setCameraControls(
    CameraDescription camera,
    Map<CameraDesktopControl, int> values,
  ) async {
    if (values.isEmpty) return;
    try {
      await _channel.invokeMethod<void>('setCameraControls', {
        'cameraName': camera.name,
        'controls': [for (final control in values.keys) control.name],
        'values': [...values.values],
      });
    } on MissingPluginException {
      throw CameraException(
        'camera_control_unavailable',
        'Camera controls are not available on this platform',
      );
    } on PlatformException catch (e) {
      throw CameraException(e.code, e.message);
    }
  }

  /// Broadcast stream for all camera events, filtered by cameraId downstream.
  final StreamController<CameraEvent> _eventStreamController =
      StreamController<CameraEvent>.broadcast();

  /// Per-camera image stream controllers for [onStreamedFrameAvailable].
  ///
  /// Only populated when [ImageStreamFfi] is unavailable and the fallback
  /// MethodChannel path is used for frame delivery. When FFI is active,
  /// frames bypass this map entirely and `_handleNativeCall`'s
  /// `imageStreamFrame` branch is a no-op for that camera.
  final Map<int, StreamController<CameraImageData>> _imageStreamControllers =
      {};

  /// Active image streams (FFI or fallback) keyed by cameraId.
  ///
  /// Lets [dispose] tear down a stream whose subscription was never cancelled —
  /// e.g. when an app disposes its `CameraController` without first calling
  /// `stopImageStream()`. In that case `onCancel` never fires, so without this
  /// the FFI poll timer (and its controller) would leak and keep polling.
  final Map<int, _ActiveImageStream> _activeImageStreams = {};

  /// Factory for the FFI image-stream poller. Overridable in tests to inject a
  /// fake (or capture the real) poller without depending on call timing.
  @visibleForTesting
  ImageStreamPoller? Function(int streamHandle) imageStreamPollerFactory =
      ImageStreamFfi.tryCreate;

  /// Handles method calls from the native side (events pushed to Dart).
  ///
  /// Dispatches `cameraError`, `cameraClosing`, and `imageStreamFrame`
  /// events from native code into the appropriate Dart stream controllers.
  Future<dynamic> _handleNativeCall(MethodCall call) async {
    final args = call.arguments as Map<Object?, Object?>?;
    switch (call.method) {
      case 'cameraError':
        final cameraId = args!['cameraId']! as int;
        final description = args['description']! as String;
        _eventStreamController.add(CameraErrorEvent(cameraId, description));
      case 'cameraClosing':
        final cameraId = args!['cameraId']! as int;
        _eventStreamController.add(CameraClosingEvent(cameraId));
      case 'imageStreamFrame':
        final cameraId = args!['cameraId']! as int;
        final controller = _imageStreamControllers[cameraId];
        if (controller != null && !controller.isClosed) {
          final width = args['width']! as int;
          final height = args['height']! as int;
          final planes = args['planes'] as List<Object?>?;
          if (planes != null) {
            final frame = _planarFrame(
              args,
              width,
              height,
              planes,
              fullRange: _fullRangeCameras.contains(cameraId),
            );
            if (frame != null) controller.add(frame);
            return;
          }
          final bytesPerRow = args['bytesPerRow'] as int? ?? (width * 4);
          final bytes = args['bytes']! as Uint8List;
          controller.add(
            CameraImageData(
              format: const CameraImageFormat(
                ImageFormatGroup.bgra8888,
                raw: 'BGRA',
              ),
              width: width,
              height: height,
              planes: [
                CameraImagePlane(
                  bytes: bytes,
                  bytesPerRow: bytesPerRow,
                  bytesPerPixel: 4,
                  width: width,
                  height: height,
                ),
              ],
            ),
          );
        }
    }
  }

  /// Builds an NV12 MethodChannel fallback frame (`formatCode` + two
  /// `planes`, sent by every platform for `ImageFormatGroup.yuv420`), or
  /// returns null for any other planar layout. A [fullRange] camera sends
  /// `'420f'` frames, others `'420v'`.
  static CameraImageData? _planarFrame(
    Map<Object?, Object?> args,
    int width,
    int height,
    List<Object?> planes, {
    required bool fullRange,
  }) {
    final expected = fullRange
        ? nv12FullRangeFormatCode
        : nv12VideoRangeFormatCode;
    if (args['formatCode'] != expected || planes.length != 2) {
      return null;
    }
    final y = planes[0]! as Map<Object?, Object?>;
    final cbcr = planes[1]! as Map<Object?, Object?>;
    return nv12CameraImage(
      width: width,
      height: height,
      fullRange: fullRange,
      yBytes: y['bytes']! as Uint8List,
      yBytesPerRow: y['bytesPerRow']! as int,
      cbcrBytes: cbcr['bytes']! as Uint8List,
      cbcrBytesPerRow: cbcr['bytesPerRow']! as int,
    );
  }

  /// Filters the global event stream to events for a specific [cameraId].
  Stream<CameraEvent> _cameraEvents(int cameraId) => _eventStreamController
      .stream
      .where((CameraEvent e) => e.cameraId == cameraId);

  @override
  Future<List<CameraDescription>> availableCameras() async {
    final result = await _channel.invokeListMethod<Map<dynamic, dynamic>>(
      'availableCameras',
    );
    if (result == null) return <CameraDescription>[];
    return result.map((Map<dynamic, dynamic> m) {
      return CameraDescription(
        name: m['name'] as String,
        lensDirection: CameraLensDirection.values[m['lensDirection'] as int],
        sensorOrientation: m['sensorOrientation'] as int,
      );
    }).toList();
  }

  @override
  Future<int> createCamera(
    CameraDescription cameraDescription,
    ResolutionPreset? resolutionPreset, {
    bool enableAudio = false,
  }) async {
    return createCameraWithSettings(
      cameraDescription,
      MediaSettings(
        resolutionPreset: resolutionPreset,
        enableAudio: enableAudio,
      ),
    );
  }

  /// Creates a camera with the given [mediaSettings].
  ///
  /// The `videoBitrate` and `audioBitrate` fields are accessed via dynamic
  /// dispatch with try/catch because older versions of
  /// `camera_platform_interface` may not expose them.
  @override
  Future<int> createCameraWithSettings(
    CameraDescription cameraDescription,
    MediaSettings mediaSettings,
  ) async {
    _ensureNativeCallHandler();
    int? videoBitrate;
    try {
      final dynamic dynamicSettings = mediaSettings;
      final dynamic value = dynamicSettings.videoBitrate;
      if (value is int) {
        videoBitrate = value;
      } else if (value is num) {
        videoBitrate = value.toInt();
      }
    } catch (_) {}
    int? audioBitrate;
    try {
      final dynamic dynamicSettings = mediaSettings;
      final dynamic value = dynamicSettings.audioBitrate;
      if (value is int) {
        audioBitrate = value;
      } else if (value is num) {
        audioBitrate = value.toInt();
      }
    } catch (_) {}
    try {
      final result = await _channel.invokeMapMethod<String, dynamic>('create', {
        'cameraName': cameraDescription.name,
        'resolutionPreset':
            mediaSettings.resolutionPreset?.index ?? ResolutionPreset.max.index,
        'enableAudio': mediaSettings.enableAudio,
        'fps': mediaSettings.fps,
        'videoBitrate': ?videoBitrate,
        'audioBitrate': ?audioBitrate,
      });
      final cameraId = result!['cameraId'] as int;
      final textureId = result['textureId'] as int;
      _textureIds[cameraId] = textureId;
      _cameraNames[cameraId] = cameraDescription.name;
      return cameraId;
    } on PlatformException catch (e) {
      throw CameraException(e.code, e.message);
    }
  }

  @override
  Future<void> initializeCamera(
    int cameraId, {
    ImageFormatGroup imageFormatGroup = ImageFormatGroup.unknown,
  }) async {
    final settings = _settings[_cameraNames[cameraId]];
    final fullRange = settings?.yuv420Range == CameraDesktopYuvRange.full;
    final fixedFrameRate = settings?.fixedFrameRate ?? false;
    final captureFormat = settings?.captureFormat;
    final mirror = settings?.mirror ?? true;
    final microphoneId = settings?.microphoneId;
    try {
      // Exact or fail: a request is never silently replaced by the preset.
      if (captureFormat != null &&
          !await _supportsCaptureFormatSelection(_cameraNames[cameraId]!)) {
        throw PlatformException(
          code: 'capture_format_unsupported',
          message: 'This camera or platform cannot select capture formats',
        );
      }
      // Not a choice of the default: the platforms could read it as one.
      if (microphoneId == '') {
        throw PlatformException(
          code: 'microphone_unavailable',
          message: 'The microphone id is empty',
        );
      }
      final result = await _channel.invokeMapMethod<String, dynamic>(
        'initialize',
        {
          'cameraId': cameraId,
          'imageFormatGroup': imageFormatGroup.name(),
          // only when not the default
          if (fullRange) 'yuv420Range': 'full',
          if (fixedFrameRate) 'fixedFrameRate': true,
          if (captureFormat != null) 'captureFormat': captureFormat.toMap(),
          if (!mirror) 'mirror': false,
          'microphoneId': ?microphoneId,
        },
      );
      final active = CameraDesktopActiveCaptureFormat.fromMap(
        result?['captureFormat'] as Map<Object?, Object?>?,
      );
      if (active == null) {
        _activeCaptureFormats.remove(cameraId);
      } else {
        _activeCaptureFormats[cameraId] = active;
      }
      // Platforms that can't hold the rate don't report it.
      _frameRateFixed[cameraId] = result?['frameRateFixed'] == true;
      if (fullRange && imageFormatGroup == ImageFormatGroup.yuv420) {
        _fullRangeCameras.add(cameraId);
      } else {
        _fullRangeCameras.remove(cameraId);
      }
      _eventStreamController.add(
        CameraInitializedEvent(
          cameraId,
          (result!['previewWidth'] as num).toDouble(),
          (result['previewHeight'] as num).toDouble(),
          ExposureMode.auto,
          false,
          FocusMode.auto,
          false,
        ),
      );
    } on PlatformException catch (e) {
      _eventStreamController.add(
        CameraErrorEvent(cameraId, e.message ?? 'Initialization failed'),
      );
      throw CameraException(e.code, e.message);
    }
  }

  /// Disposes the camera and releases all associated resources.
  ///
  /// Platform exceptions during disposal are silently ignored to ensure
  /// cleanup always completes.
  @override
  Future<void> dispose(int cameraId) async {
    // Stop any active image-stream poller BEFORE native dispose. This prevents
    // a leaked 8ms poll timer when the stream subscription was never cancelled
    // (CameraController.dispose() does not stop image streams), and ensures no
    // Dart poll reads a shared buffer the native side is about to free.
    final active = _activeImageStreams.remove(cameraId);
    if (active != null) {
      active.tornDown = true;
      active.ffi?.stop();
    }
    try {
      await _channel.invokeMethod<void>('dispose', {'cameraId': cameraId});
    } on PlatformException catch (_) {
    } finally {
      _textureIds.remove(cameraId);
      _cameraNames.remove(cameraId);
      _fullRangeCameras.remove(cameraId);
      _frameRateFixed.remove(cameraId);
      _activeCaptureFormats.remove(cameraId);
      final imageController = _imageStreamControllers.remove(cameraId);
      if (imageController != null && !imageController.isClosed) {
        imageController.close();
      }
      if (active != null) {
        active.ffi?.dispose();
        if (!active.controller.isClosed) {
          await active.controller.close();
        }
      }
    }
  }

  @override
  Stream<CameraInitializedEvent> onCameraInitialized(int cameraId) =>
      _cameraEvents(cameraId).whereType<CameraInitializedEvent>();

  @override
  Stream<CameraResolutionChangedEvent> onCameraResolutionChanged(
    int cameraId,
  ) => _cameraEvents(cameraId).whereType<CameraResolutionChangedEvent>();

  @override
  Stream<CameraClosingEvent> onCameraClosing(int cameraId) =>
      _cameraEvents(cameraId).whereType<CameraClosingEvent>();

  @override
  Stream<CameraErrorEvent> onCameraError(int cameraId) =>
      _cameraEvents(cameraId).whereType<CameraErrorEvent>();

  @override
  Stream<VideoRecordedEvent> onVideoRecordedEvent(int cameraId) =>
      _cameraEvents(cameraId).whereType<VideoRecordedEvent>();

  @override
  Stream<DeviceOrientationChangedEvent> onDeviceOrientationChanged() =>
      Stream<DeviceOrientationChangedEvent>.value(
        const DeviceOrientationChangedEvent(DeviceOrientation.landscapeLeft),
      );

  /// Builds the camera preview widget for the given [cameraId].
  ///
  /// Every platform mirrors the frames natively (see [setMirror] and
  /// [CameraDesktopSettings.mirror]), so the [Texture] widget is returned
  /// as-is.
  @override
  Widget buildPreview(int cameraId) {
    final textureId = _textureIds[cameraId];
    if (textureId == null) {
      throw CameraException(
        'buildPreview',
        'Camera $cameraId has no registered texture. '
            'Was createCamera called?',
      );
    }
    return Texture(textureId: textureId);
  }

  @override
  Future<void> pausePreview(int cameraId) async {
    try {
      await _channel.invokeMethod<void>('pausePreview', {'cameraId': cameraId});
    } on PlatformException catch (e) {
      throw CameraException(e.code, e.message);
    }
  }

  @override
  Future<void> resumePreview(int cameraId) async {
    try {
      await _channel.invokeMethod<void>('resumePreview', {
        'cameraId': cameraId,
      });
    } on PlatformException catch (e) {
      throw CameraException(e.code, e.message);
    }
  }

  /// Toggles horizontal mirroring on the live camera feed.
  ///
  /// On macOS, this sets `isVideoMirrored` on the AVCaptureConnection.
  /// On Linux, this toggles the `videoflip` GStreamer element's method.
  /// On Windows, this toggles the plugin's capture source effect, which
  /// mirrors frames before the preview, image stream, photo and record
  /// paths.
  ///
  /// Can be called while the camera is running, no restart needed. The
  /// camera keeps its capture format, size and frame rate. To capture
  /// unmirrored frames from the start, use [CameraDesktopSettings.mirror]
  /// instead.
  /// Silently ignored via [MissingPluginException] if the native side
  /// has no handler for this platform.
  Future<void> setMirror(int cameraId, bool mirrored) async {
    try {
      await _channel.invokeMethod<void>('setMirror', {
        'cameraId': cameraId,
        'mirrored': mirrored,
      });
    } on MissingPluginException catch (_) {
    } on PlatformException catch (e) {
      throw CameraException(e.code, e.message);
    }
  }

  @override
  bool supportsImageStreaming() => true;

  /// Returns a stream of [CameraImageData] frames from the camera.
  ///
  /// Image delivery uses a two-path architecture:
  /// 1. **FFI path** (preferred): reads directly from a native shared buffer
  ///    via `dart:ffi` for minimal copies (1 per frame). When active, frames
  ///    bypass [_imageStreamControllers] entirely, so `_handleNativeCall`'s
  ///    `imageStreamFrame` branch is a no-op for that camera.
  /// 2. **MethodChannel fallback**: if FFI setup fails (symbols not found),
  ///    frames are delivered through `_handleNativeCall` and stored in
  ///    [_imageStreamControllers].
  ///
  /// The stream handle returned by native `startImageStream` may be an int
  /// directly or a map containing a `streamHandle` key. Falls back to
  /// [cameraId] for backward compatibility with older native implementations.
  @override
  Stream<CameraImageData> onStreamedFrameAvailable(
    int cameraId, {
    CameraImageStreamOptions? options,
  }) {
    int extractStreamHandle(dynamic value) {
      if (value is int) return value;
      if (value is Map<dynamic, dynamic>) {
        final dynamic raw = value['streamHandle'];
        if (raw is int) return raw;
      }
      return cameraId;
    }

    ImageStreamPoller? ffi;
    // Null until native startImageStream returns the real handle.
    int? streamHandle;
    _ActiveImageStream? active;
    var cancelled = false;
    late final StreamController<CameraImageData> controller;

    Future<void> stopNativeStream(int handle) async {
      // Wrapped defensively: the camera may have been disposed meanwhile.
      try {
        await _channel.invokeMethod<void>('stopImageStream', {
          'cameraId': cameraId,
          'streamHandle': handle,
        });
      } on PlatformException catch (_) {}
    }

    controller = StreamController<CameraImageData>(
      onListen: () async {
        // Register the active stream up front so a concurrent dispose() can
        // find and tear it down even while startImageStream is still in flight.
        final current = _ActiveImageStream(controller);
        active = current;
        _activeImageStreams[cameraId] = current;

        final dynamic value = await _channel.invokeMethod<dynamic>(
          'startImageStream',
          {'cameraId': cameraId},
        );
        final handle = extractStreamHandle(value);
        streamHandle = handle;

        // dispose() may have run while we awaited startImageStream. If so, do
        // not start polling — the camera is already being torn down.
        if (current.tornDown) return;

        // The subscription may have been cancelled while startImageStream was
        // in flight. onCancel left the native stop to us, since only now is
        // the real stream handle known.
        if (cancelled) {
          await stopNativeStream(handle);
          return;
        }

        ffi = imageStreamPollerFactory(handle);
        current.ffi = ffi;
        if (ffi == null) {
          _imageStreamControllers[cameraId] = controller;
        } else {
          ffi!.start(controller);
        }
      },
      onCancel: () async {
        cancelled = true;
        final current = active;
        if (current != null &&
            identical(_activeImageStreams[cameraId], current)) {
          _activeImageStreams.remove(cameraId);
        }
        // If dispose() already took over teardown, it owns the native stop and
        // FFI cleanup. Just ensure the local poller is stopped and bail, so we
        // never call stopImageStream on an already-disposed camera.
        if (current == null || current.tornDown) {
          ffi?.stop();
          ffi?.dispose();
          return;
        }

        // startImageStream is still in flight: onListen sends the stop once
        // it has the real handle, and never starts a poller.
        final handle = streamHandle;
        if (handle == null) return;

        // Unregister the native callback first so no new frames are dispatched.
        ffi?.stop();
        if (identical(_imageStreamControllers[cameraId], controller)) {
          _imageStreamControllers.remove(cameraId);
        }
        await stopNativeStream(handle);
        // Native has stopped, safe to release FFI resources.
        ffi?.dispose();
      },
      onPause: () {},
      onResume: () {},
    );

    return controller.stream;
  }

  @override
  Future<XFile> takePicture(int cameraId) async {
    try {
      final path = await _channel.invokeMethod<String>('takePicture', {
        'cameraId': cameraId,
      });
      return XFile(path!);
    } on PlatformException catch (e) {
      throw CameraException(e.code, e.message);
    }
  }

  /// No-op on desktop, no preparation needed before recording.
  @override
  Future<void> prepareForVideoRecording() async {}

  @override
  Future<void> startVideoCapturing(VideoCaptureOptions options) async {
    if (options.streamCallback != null) {
      throw CameraException(
        'startVideoCapturing',
        'Simultaneous recording and streaming via streamCallback is not yet supported on desktop. Use onStreamedFrameAvailable() and startVideoRecording() separately.',
      );
    }
    await startVideoRecording(options.cameraId);
  }

  @override
  Future<void> startVideoRecording(
    int cameraId, {
    Duration? maxVideoDuration,
  }) async {
    try {
      await _channel.invokeMethod<void>('startVideoRecording', {
        'cameraId': cameraId,
        if (maxVideoDuration != null)
          'maxVideoDuration': maxVideoDuration.inMilliseconds,
      });
    } on PlatformException catch (e) {
      throw CameraException(e.code, e.message);
    }
  }

  @override
  Future<XFile> stopVideoRecording(int cameraId) async {
    try {
      final dynamic value = await _channel.invokeMethod<dynamic>(
        'stopVideoRecording',
        {'cameraId': cameraId},
      );
      if (value is String) {
        return XFile(value);
      }
      final map = value as Map<dynamic, dynamic>;
      final path = map['path'] as String?;
      if (path == null || path.isEmpty) {
        throw CameraException(
          'stopVideoRecording',
          'Native stopVideoRecording returned no output path.',
        );
      }
      return XFile(path);
    } on PlatformException catch (e) {
      throw CameraException(e.code, e.message);
    }
  }

  @override
  Future<void> pauseVideoRecording(int cameraId) async {
    throw CameraException(
      'pauseVideoRecording',
      'Pausing video recording is not supported on desktop.',
    );
  }

  @override
  Future<void> resumeVideoRecording(int cameraId) async {
    throw CameraException(
      'resumeVideoRecording',
      'Resuming video recording is not supported on desktop.',
    );
  }

  /// No-op for [FlashMode.off]; desktop cameras typically lack flash hardware.
  @override
  Future<void> setFlashMode(int cameraId, FlashMode mode) async {
    if (mode == FlashMode.off) {
      return;
    }
    throw CameraException(
      'setFlashMode',
      'Flash mode is not supported on desktop.',
    );
  }

  /// No-op for [ExposureMode.auto] (the default); throws otherwise.
  @override
  Future<void> setExposureMode(int cameraId, ExposureMode mode) async {
    if (mode == ExposureMode.auto) return;
    throw CameraException(
      'setExposureMode',
      'Exposure mode control is not supported on desktop.',
    );
  }

  @override
  Future<void> setExposurePoint(int cameraId, Point<double>? point) async {
    throw CameraException(
      'setExposurePoint',
      'Exposure point is not supported on desktop.',
    );
  }

  @override
  Future<double> getMinExposureOffset(int cameraId) async => 0.0;

  @override
  Future<double> getMaxExposureOffset(int cameraId) async => 0.0;

  @override
  Future<double> getExposureOffsetStepSize(int cameraId) async => 0.0;

  @override
  Future<double> setExposureOffset(int cameraId, double offset) async => 0.0;

  /// No-op for [FocusMode.auto] (the default); throws otherwise.
  @override
  Future<void> setFocusMode(int cameraId, FocusMode mode) async {
    if (mode == FocusMode.auto) return;
    throw CameraException(
      'setFocusMode',
      'Focus mode control is not supported on desktop.',
    );
  }

  @override
  Future<void> setFocusPoint(int cameraId, Point<double>? point) async {
    throw CameraException(
      'setFocusPoint',
      'Focus point is not supported on desktop.',
    );
  }

  @override
  Future<double> getMinZoomLevel(int cameraId) async => 1.0;

  @override
  Future<double> getMaxZoomLevel(int cameraId) async => 1.0;

  @override
  Future<void> setZoomLevel(int cameraId, double zoom) async {
    if (zoom != 1.0) {
      throw CameraException(
        'setZoomLevel',
        'Zoom is not supported on desktop. Only 1.0 is accepted.',
      );
    }
  }

  /// No-op on desktop, orientation locking is not applicable.
  @override
  Future<void> lockCaptureOrientation(
    int cameraId,
    DeviceOrientation orientation,
  ) async {}

  /// No-op on desktop, orientation locking is not applicable.
  @override
  Future<void> unlockCaptureOrientation(int cameraId) async {}

  @override
  Future<void> setDescriptionWhileRecording(
    CameraDescription description,
  ) async {
    throw CameraException(
      'setDescriptionWhileRecording',
      'Switching camera during recording is not supported on desktop.',
    );
  }
}

/// Tracks a single active image stream so [CameraDesktopPlugin.dispose] can tear
/// it down even when its subscription was never cancelled.
class _ActiveImageStream {
  _ActiveImageStream(this.controller);

  /// The controller backing the camera's image stream.
  final StreamController<CameraImageData> controller;

  /// The FFI poller, if the FFI fast path is active (null on the fallback path).
  ImageStreamPoller? ffi;

  /// Set once [CameraDesktopPlugin.dispose] has taken over teardown, so
  /// `onListen`/`onCancel` know not to start polling or to double-stop native.
  bool tornDown = false;
}
