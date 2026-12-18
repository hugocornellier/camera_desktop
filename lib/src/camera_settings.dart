import 'package:camera_platform_interface/camera_platform_interface.dart';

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
  });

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

  @override
  bool operator ==(Object other) =>
      other is CameraDesktopSettings &&
      other.yuv420Range == yuv420Range &&
      other.fixedFrameRate == fixedFrameRate;

  @override
  int get hashCode => Object.hash(yuv420Range, fixedFrameRate);

  @override
  String toString() =>
      'CameraDesktopSettings(yuv420Range: ${yuv420Range.name}, '
      'fixedFrameRate: $fixedFrameRate)';
}
