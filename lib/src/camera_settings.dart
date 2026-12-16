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
  const CameraDesktopSettings({this.yuv420Range = CameraDesktopYuvRange.video});

  /// The luma range of `ImageFormatGroup.yuv420` image stream frames (how
  /// frames are delivered, not how the camera captures them).
  ///
  /// With [CameraDesktopYuvRange.full], frames are full range bi-planar
  /// 4:2:0 (`kCVPixelFormatType_420YpCbCr8BiPlanarFullRange`) and their
  /// [CameraImageFormat.raw] is `875704422` (`'420f'`), on macOS, Linux and
  /// Windows.
  final CameraDesktopYuvRange yuv420Range;

  @override
  bool operator ==(Object other) =>
      other is CameraDesktopSettings && other.yuv420Range == yuv420Range;

  @override
  int get hashCode => yuv420Range.hashCode;

  @override
  String toString() =>
      'CameraDesktopSettings(yuv420Range: ${yuv420Range.name})';
}
