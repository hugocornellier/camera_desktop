import 'camera_desktop_plugin.dart';

/// An image control of a camera, read with
/// [CameraDesktopPlugin.cameraControls] and set with
/// [CameraDesktopPlugin.setCameraControl].
///
/// Values are the camera's own numbers. Only [autoExposure],
/// [autoWhiteBalance], [exposureTime] and [whiteBalanceTemperature] mean the
/// same on every camera; the others only have a range.
enum CameraDesktopControl {
  /// 1 while the camera sets its exposure itself, 0 when it is set by hand.
  /// While it is 1, a new [exposureTime] is refused, by many cameras a new
  /// [gain] too.
  autoExposure,

  /// How long each frame is exposed, in units of 100 microseconds: 156 is
  /// 15.6 ms. A time longer than a frame lowers the frame rate. On Windows,
  /// times are powers of two of a second, and the nearest one is used.
  exposureTime,

  /// How much the sensor's signal is amplified: brighter, with more noise.
  gain,

  /// Added to every pixel.
  brightness,

  /// The contrast.
  contrast,

  /// The gamma curve.
  gamma,

  /// How much the camera sharpens edges and fine detail.
  sharpness,

  /// How much the camera favors what is dark in front of a bright background.
  backlightCompensation,

  /// 1 while the camera sets its white balance itself, 0 when it is set by
  /// hand. While it is 1, a new [whiteBalanceTemperature] is refused.
  autoWhiteBalance,

  /// The white balance, in kelvins.
  whiteBalanceTemperature,
}

/// A [CameraDesktopControl] of a camera: its range and its present value.
class CameraDesktopControlRange {
  /// Creates a control's range.
  const CameraDesktopControlRange({
    required this.control,
    required this.minimum,
    required this.maximum,
    required this.step,
    required this.defaultValue,
    required this.value,
  });

  /// Builds a range from the map the platform sends; null for a control this
  /// version doesn't know.
  static CameraDesktopControlRange? fromMap(Map<Object?, Object?> map) {
    final control = CameraDesktopControl.values.asNameMap()[map['control']];
    if (control == null) return null;
    return CameraDesktopControlRange(
      control: control,
      minimum: map['minimum']! as int,
      maximum: map['maximum']! as int,
      step: map['step']! as int,
      defaultValue: map['defaultValue']! as int,
      value: map['value']! as int,
    );
  }

  /// The control.
  final CameraDesktopControl control;

  /// The smallest value.
  final int minimum;

  /// The largest value.
  final int maximum;

  /// The step between values, counted from [minimum]. A camera may not have
  /// every value in between; the nearest one it has is used, and
  /// [CameraDesktopPlugin.setCameraControl] returns it.
  final int step;

  /// The camera's default.
  final int defaultValue;

  /// The value when it was read. While the camera sets a control itself, some
  /// cameras report the last value set by hand instead.
  final int value;

  @override
  bool operator ==(Object other) =>
      other is CameraDesktopControlRange &&
      other.control == control &&
      other.minimum == minimum &&
      other.maximum == maximum &&
      other.step == step &&
      other.defaultValue == defaultValue &&
      other.value == value;

  @override
  int get hashCode =>
      Object.hash(control, minimum, maximum, step, defaultValue, value);

  @override
  String toString() =>
      '${control.name} $value ($minimum to $maximum, step $step, '
      'default $defaultValue)';
}
