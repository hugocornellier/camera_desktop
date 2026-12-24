import 'camera_desktop_plugin.dart';
import 'camera_settings.dart';

/// A microphone recordings can take their sound from, listed by
/// [CameraDesktopPlugin.availableMicrophones] and chosen with
/// [CameraDesktopSettings.microphoneId].
class CameraDesktopMicrophone {
  /// Creates a microphone description.
  const CameraDesktopMicrophone({
    required this.id,
    required this.name,
    required this.isDefault,
  });

  /// Builds a microphone from the map the platform sends.
  factory CameraDesktopMicrophone.fromMap(Map<Object?, Object?> map) =>
      CameraDesktopMicrophone(
        id: map['id']! as String,
        name: map['name']! as String,
        isDefault: map['isDefault']! as bool,
      );

  /// Identifies the microphone, for [CameraDesktopSettings.microphoneId].
  ///
  /// The system's own identifier, with no meaning beyond that. It stays the
  /// same when the app or the computer restarts and when the microphone is
  /// plugged in again, so an app can store it, but a driver update or another
  /// port can change it.
  final String id;

  /// The name to show to people. Two microphones can have the same one.
  final String name;

  /// Whether this is the system's default microphone, the one that records
  /// when none is chosen.
  ///
  /// No microphone is the default when the system doesn't say which one it
  /// is, as on Linux without a PulseAudio or PipeWire Pulse server.
  final bool isDefault;

  @override
  bool operator ==(Object other) =>
      other is CameraDesktopMicrophone &&
      other.id == id &&
      other.name == name &&
      other.isDefault == isDefault;

  @override
  int get hashCode => Object.hash(id, name, isDefault);

  @override
  String toString() => '$name ($id)${isDefault ? ', default' : ''}';
}
