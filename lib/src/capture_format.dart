import 'camera_desktop_plugin.dart';
import 'camera_settings.dart';

/// Common names for how a camera encodes the frames it sends (its capture
/// format), the same on every platform. The platform's own code is
/// [CameraDesktopCaptureFormat.rawEncoding].
///
/// This is what the camera sends, not what the app receives: image stream
/// frames are BGRA or `yuv420` (see [CameraDesktopSettings.yuv420Range])
/// whatever the capture encoding.
enum CameraDesktopCaptureEncoding {
  /// Bi-planar 4:2:0 YUV. macOS: `420v` (video range) and `420f` (full
  /// range), listed as separate formats. On macOS a USB camera's MJPEG modes
  /// are decoded by the system and listed as `420v` too. Windows and Linux:
  /// `NV12`.
  nv12,

  /// Packed 4:2:2 YUV, Y0 Cb Y1 Cr. macOS: `yuvs`. Windows: `YUY2`. Linux:
  /// `YUYV`.
  yuy2,

  /// Packed 4:2:2 YUV, Cb Y0 Cr Y1. macOS: `2vuy`. Windows and Linux: `UYVY`.
  uyvy,

  /// Motion JPEG. macOS: `dmb1` or `jpeg`, when a camera lists it. Windows:
  /// `MJPG`. Linux: `MJPG` or `JPEG`.
  mjpeg,
}

/// A range of frame rates a capture format supports. When [min] equals
/// [max] it is a single rate; USB cameras usually list several single rates
/// (60, 30, 25, ...) rather than one range.
class CameraDesktopFrameRateRange {
  /// Creates a frame rate range.
  const CameraDesktopFrameRateRange(this.min, this.max);

  /// Builds a range from the map the platform sends.
  factory CameraDesktopFrameRateRange.fromMap(Map<Object?, Object?> map) =>
      CameraDesktopFrameRateRange(
        (map['min']! as num).toDouble(),
        (map['max']! as num).toDouble(),
      );

  /// The lowest frame rate of the range.
  final double min;

  /// The highest frame rate of the range.
  final double max;

  /// Whether the range includes [fps] (within 0.01, for rates such as
  /// 29.97 or 60.00024).
  bool contains(double fps) => fps >= min - 0.01 && fps <= max + 0.01;

  @override
  bool operator ==(Object other) =>
      other is CameraDesktopFrameRateRange &&
      other.min == min &&
      other.max == max;

  @override
  int get hashCode => Object.hash(min, max);

  @override
  String toString() => min == max ? _rate(max) : '${_rate(min)}-${_rate(max)}';
}

/// [fps] as a whole number when it is one, else with two decimals (29.97).
String _rate(double fps) => (fps - fps.round()).abs() < 0.01
    ? '${fps.round()}'
    : fps.toStringAsFixed(2);

/// One format a camera can capture in, from
/// [CameraDesktopPlugin.availableCaptureFormats].
class CameraDesktopCaptureFormat {
  /// Creates a capture format description.
  const CameraDesktopCaptureFormat({
    required this.width,
    required this.height,
    required this.encoding,
    required this.rawEncoding,
    required this.frameRateRanges,
  });

  /// Builds a format from the map the platform sends.
  factory CameraDesktopCaptureFormat.fromMap(Map<Object?, Object?> map) {
    final name = map['encoding'] as String?;
    return CameraDesktopCaptureFormat(
      width: map['width']! as int,
      height: map['height']! as int,
      encoding: CameraDesktopCaptureEncoding.values
          .where((e) => e.name == name)
          .firstOrNull,
      rawEncoding: map['rawEncoding']! as String,
      frameRateRanges: [
        for (final r in map['frameRateRanges']! as List<Object?>)
          CameraDesktopFrameRateRange.fromMap(r! as Map<Object?, Object?>),
      ],
    );
  }

  /// The width of the frames the camera sends in this format.
  final int width;

  /// The height of the frames the camera sends in this format.
  final int height;

  /// The encoding's common name, or null when it has none.
  final CameraDesktopCaptureEncoding? encoding;

  /// The platform's code for the encoding. macOS: the format's media
  /// subtype, such as `420v` or `yuvs`. Windows: the Media Foundation
  /// subtype's four-character code, such as `YUY2`, `NV12` or `MJPG`, or a
  /// name such as `RGB32` for the subtypes that have none. Linux: the V4L2
  /// pixel format, such as `YUYV`, `MJPG` or `NV12`.
  final String rawEncoding;

  /// The frame rates the format supports.
  final List<CameraDesktopFrameRateRange> frameRateRanges;

  /// The highest frame rate the format supports.
  double get maxFrameRate =>
      frameRateRanges.fold(0, (max, r) => r.max > max ? r.max : max);

  /// Whether the format supports [fps] (within 0.01).
  bool supportsFrameRate(double fps) =>
      frameRateRanges.any((r) => r.contains(fps));

  @override
  bool operator ==(Object other) =>
      other is CameraDesktopCaptureFormat &&
      other.width == width &&
      other.height == height &&
      other.encoding == encoding &&
      other.rawEncoding == rawEncoding &&
      _listEquals(other.frameRateRanges, frameRateRanges);

  @override
  int get hashCode => Object.hash(
    width,
    height,
    encoding,
    rawEncoding,
    Object.hashAll(frameRateRanges),
  );

  @override
  String toString() =>
      '${encoding?.name ?? rawEncoding}'
      '${encoding == null ? '' : ' ($rawEncoding)'} ${width}x$height '
      'fps ${frameRateRanges.join(', ')}';
}

bool _listEquals<T>(List<T> a, List<T> b) {
  if (a.length != b.length) return false;
  for (var i = 0; i < a.length; i++) {
    if (a[i] != b[i]) return false;
  }
  return true;
}

/// A capture format to use for a camera, set with
/// [CameraDesktopSettings.captureFormat].
///
/// It replaces the resolution preset's choice: the camera captures in a
/// format of exactly [width] x [height] (and [encoding] or [rawEncoding],
/// when given), and frames are delivered at that size, not scaled to the
/// preset. When the camera has no such format, initializing it throws a
/// `CameraException` with code `capture_format_unavailable`; see
/// [CameraDesktopPlugin.availableCaptureFormats].
class CameraDesktopCaptureFormatRequest {
  /// Creates a capture format request.
  const CameraDesktopCaptureFormatRequest({
    required this.width,
    required this.height,
    this.encoding,
    this.rawEncoding,
    this.frameRate,
  });

  /// Requests [format] exactly (by its [CameraDesktopCaptureFormat.rawEncoding]),
  /// optionally at [frameRate].
  CameraDesktopCaptureFormatRequest.of(
    CameraDesktopCaptureFormat format, {
    double? frameRate,
  }) : this(
         width: format.width,
         height: format.height,
         encoding: format.encoding,
         rawEncoding: format.rawEncoding,
         frameRate: frameRate,
       );

  /// The frame width to capture at.
  final int width;

  /// The frame height to capture at.
  final int height;

  /// The encoding to capture in, or null for any.
  final CameraDesktopCaptureEncoding? encoding;

  /// The platform's exact encoding code (see
  /// [CameraDesktopCaptureFormat.rawEncoding]), or null. Takes precedence
  /// over [encoding].
  final String? rawEncoding;

  /// The frame rate to run the camera at, or null for `MediaSettings.fps`,
  /// else the format's own rate. When the format doesn't support it, the
  /// highest supported rate below it is used (or the lowest, when it is
  /// below them all), as for `MediaSettings.fps`. When several formats
  /// match, the first (in the camera's order) that supports it is used,
  /// else the first.
  final double? frameRate;

  /// The map sent to the platform.
  Map<String, Object> toMap() => {
    'width': width,
    'height': height,
    'encoding': ?encoding?.name,
    'rawEncoding': ?rawEncoding,
    'frameRate': ?frameRate,
  };

  @override
  bool operator ==(Object other) =>
      other is CameraDesktopCaptureFormatRequest &&
      other.width == width &&
      other.height == height &&
      other.encoding == encoding &&
      other.rawEncoding == rawEncoding &&
      other.frameRate == frameRate;

  @override
  int get hashCode =>
      Object.hash(width, height, encoding, rawEncoding, frameRate);

  @override
  String toString() =>
      '${rawEncoding ?? encoding?.name ?? 'any'} ${width}x$height'
      '${frameRate == null ? '' : ' at ${_rate(frameRate!)} fps'}';
}

/// The format an initialized camera captures in, from
/// [CameraDesktopPlugin.activeCaptureFormat]: the one its resolution preset
/// selected, or its [CameraDesktopSettings.captureFormat].
class CameraDesktopActiveCaptureFormat {
  /// Creates an active capture format description.
  const CameraDesktopActiveCaptureFormat({
    required this.format,
    required this.frameRate,
  });

  /// Builds the description from the map the platform sends, or returns
  /// null when it sends none.
  static CameraDesktopActiveCaptureFormat? fromMap(Map<Object?, Object?>? map) {
    if (map == null) return null;
    return CameraDesktopActiveCaptureFormat(
      format: CameraDesktopCaptureFormat.fromMap(map),
      frameRate: (map['frameRate'] as num?)?.toDouble(),
    );
  }

  /// The camera's capture format.
  final CameraDesktopCaptureFormat format;

  /// The most frames per second the camera is set to deliver, or null when
  /// unknown. In dim light a camera may deliver fewer, unless
  /// [CameraDesktopPlugin.isFrameRateFixed].
  final double? frameRate;

  @override
  String toString() =>
      '$format${frameRate == null ? '' : ', at ${_rate(frameRate!)} fps'}';
}
