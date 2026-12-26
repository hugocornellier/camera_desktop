import 'dart:typed_data';

import 'package:camera_platform_interface/camera_platform_interface.dart';

import 'package:flutter/foundation.dart' show listEquals;

import 'capture_format.dart';
import 'microphone.dart';

/// The luma range of `ImageFormatGroup.yuv420` image stream frames.
enum CameraDesktopYuvRange {
  /// Video range (`420v`): luma 16-235, chroma 16-240. The default, as in
  /// `camera` on iOS (`camera_avfoundation`).
  video,

  /// Full range (`420f`): luma 0-255, like an 8-bit grayscale image.
  full,
}

/// Per-camera settings beyond the `camera` API, set with
/// [CameraDesktopPlugin.setCameraSettings] and read when the camera is
/// initialized.
class CameraDesktopSettings {
  /// Creates camera settings; every setting defaults to the `camera`
  /// behaviour.
  const CameraDesktopSettings({
    this.yuv420Range = CameraDesktopYuvRange.video,
    this.fixedFrameRate = false,
    this.captureFormat,
    this.mirror = true,
    this.squareSize,
    this.squareOverlay,
    this.microphoneId,
  }) : assert(
         squareSize == null || (squareSize > 0 && squareSize % 2 == 0),
         'squareSize must be positive and even',
       ),
       assert(
         squareOverlay == null || squareSize != null,
         'squareOverlay needs squareSize',
       );

  /// The luma range of `ImageFormatGroup.yuv420` image stream frames (how
  /// frames are delivered, not how the camera captures them).
  ///
  /// With [CameraDesktopYuvRange.full], frames are full range bi-planar
  /// 4:2:0 (`kCVPixelFormatType_420YpCbCr8BiPlanarFullRange`) and their
  /// [CameraImageFormat.raw] is `875704422` (`'420f'`), on macOS, Linux and
  /// Windows.
  final CameraDesktopYuvRange yuv420Range;

  /// Holds the camera's frame rate in dim light. Off by default.
  ///
  /// By default a camera may slow down in dim light (for example from 30 to
  /// 15 fps) so that auto exposure can expose each frame for longer. With
  /// [fixedFrameRate] it keeps its rate (`MediaSettings.fps`, else the
  /// format's) and frames get darker instead, which suits motion analysis and
  /// constant frame rate recording.
  ///
  /// Not every camera or platform can do this: after initializing, check
  /// [CameraDesktopPlugin.isFrameRateFixed]. On macOS it holds cameras whose
  /// exposure AVFoundation controls (built-in cameras and Continuity Camera),
  /// but not an external USB camera's own auto exposure. On Linux and Windows
  /// it turns off the camera's auto exposure priority (a UVC control most USB
  /// webcams have) and sets it back at dispose, so it holds cameras that have
  /// that control.
  final bool fixedFrameRate;

  /// The format the camera captures in, instead of the one its resolution
  /// preset selects; null (the default) keeps the preset's choice.
  ///
  /// Exact or fail: initializing the camera throws a `CameraException` with
  /// code `capture_format_unavailable` when the camera has no such format,
  /// and `capture_format_unsupported` when the camera or platform can't
  /// select formats (see [CameraDesktopPlugin.supportsCaptureFormatSelection]).
  ///
  /// This is what the camera sends; [yuv420Range] is what image stream frames
  /// are delivered as, and the two are independent.
  final CameraDesktopCaptureFormatRequest? captureFormat;

  /// Whether frames are mirrored horizontally (like a mirror), in the
  /// preview, the image stream, pictures and recordings. True by default.
  ///
  /// Applied before the camera starts, so frames are unmirrored from the
  /// first one when false. [CameraDesktopPlugin.setMirror] changes it while
  /// the camera runs.
  final bool mirror;

  /// The side, in pixels, of square pictures and recordings; null (the
  /// default) keeps the camera's whole frame.
  ///
  /// The center of each frame is cropped to a square and scaled to this size,
  /// so what is left out is not in the file. The preview and the image stream
  /// keep the whole frame. Must be even, as video encoders require.
  final int? squareSize;

  /// An encoded picture (such as a PNG) drawn over square pictures and
  /// recordings, stretched to [squareSize], which it needs; null for none.
  ///
  /// Where it is opaque, the camera's picture is not in the file. A color with
  /// a transparent hole gives the capture that hole's shape (a circle, for
  /// example); a transparent picture with a logo is a watermark. Files are
  /// never transparent themselves: JPEG and H.264 can't be.
  final Uint8List? squareOverlay;

  /// The [CameraDesktopMicrophone.id] of the microphone to record sound from;
  /// null (the default) uses the system's default microphone. Only used with
  /// `MediaSettings.enableAudio`.
  ///
  /// Exact or fail: another microphone never takes its place. Initializing
  /// the camera throws a `CameraException` with code `microphone_unavailable`
  /// when the microphone isn't there, and so does starting a recording when
  /// it was unplugged since. When it is unplugged during a recording,
  /// `onCameraError` reports it, and the video goes on without sound (on
  /// Windows, the camera stops and the recording ends there, unless
  /// [squareSize] is set). With null, video is recorded without sound when
  /// there is no microphone.
  final String? microphoneId;

  @override
  bool operator ==(Object other) =>
      other is CameraDesktopSettings &&
      other.yuv420Range == yuv420Range &&
      other.fixedFrameRate == fixedFrameRate &&
      other.captureFormat == captureFormat &&
      other.mirror == mirror &&
      other.squareSize == squareSize &&
      listEquals(other.squareOverlay, squareOverlay) &&
      other.microphoneId == microphoneId;

  @override
  int get hashCode => Object.hash(
    yuv420Range,
    fixedFrameRate,
    captureFormat,
    mirror,
    squareSize,
    Object.hashAll(squareOverlay ?? const []),
    microphoneId,
  );

  @override
  String toString() =>
      'CameraDesktopSettings(yuv420Range: ${yuv420Range.name}, '
      'fixedFrameRate: $fixedFrameRate, captureFormat: $captureFormat, '
      'mirror: $mirror, squareSize: $squareSize, '
      'squareOverlay: ${squareOverlay?.length} bytes, '
      'microphoneId: $microphoneId)';
}
