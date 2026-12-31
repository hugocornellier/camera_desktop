<h1 align="center">camera_desktop</h1>

<p align="center">
<a href="https://flutter.dev"><img src="https://img.shields.io/badge/Platform-Flutter-02569B?logo=flutter" alt="Platform"></a>
<a href="https://dart.dev"><img src="https://img.shields.io/badge/language-Dart-blue" alt="Language: Dart"></a>
<br>
<a href="https://pub.dev/packages/camera_desktop"><img src="https://img.shields.io/pub/v/camera_desktop?label=pub.dev&labelColor=333940&logo=dart" alt="Pub Version"></a>
<a href="https://pub.dev/packages/camera_desktop/score"><img src="https://img.shields.io/pub/points/camera_desktop?color=2E8B57&label=pub%20points" alt="pub points"></a>
<a href="https://github.com/hugocornellier/camera_desktop/actions/workflows/ci.yml"><img src="https://github.com/hugocornellier/camera_desktop/actions/workflows/ci.yml/badge.svg" alt="Flutter CI"></a>
<a href="https://github.com/hugocornellier/camera_desktop/blob/main/LICENSE"><img src="https://img.shields.io/badge/License-MIT-007A88.svg" alt="License"></a>
</p>

A Flutter camera plugin for desktop platforms. Implements
[`camera_platform_interface`](https://pub.dev/packages/camera_platform_interface)
so it works seamlessly with the standard
[`camera`](https://pub.dev/packages/camera) package and `CameraController`.

## Platform Support

| Platform | Backend | Status |
|----------|---------|--------|
| **Linux** | GStreamer + V4L2 | Included |
| **macOS** | AVFoundation | Included |
| **Windows** | Media Foundation | Included |

## Installation

Add `camera_desktop` alongside `camera` in your `pubspec.yaml`:

```yaml
dependencies:
  camera: ^0.12.0
  camera_desktop: ^3.2.0
```

One package covers all three platforms. Needs Flutter 3.41+ (Dart 3.11+) and
macOS 10.15+. Then do the [platform setup](#platform-specific-setup).

## Quick Start

Use the standard `camera` package API:

```dart
import 'package:camera/camera.dart';

final cameras = await availableCameras();
final controller = CameraController(cameras.first, ResolutionPreset.high);
await controller.initialize();

// Preview
CameraPreview(controller);

// Capture
final file = await controller.takePicture();

// Record
await controller.startVideoRecording();
final video = await controller.stopVideoRecording();

// Release the camera
await controller.dispose();
```

## Features

| Feature | Linux | macOS | Windows |
|---------|-------|-------|---------|
| Camera enumeration | Yes | Yes | Yes |
| Live preview | Yes | Yes | Yes |
| Photo capture | Yes | Yes | Yes |
| Video recording | Yes | Yes | Yes |
| Image streaming | Yes | Yes | Yes |
| Audio recording | Yes | Yes | Yes |
| Microphone selection | Yes | Yes | Yes |
| Resolution presets | Yes | Yes | Yes |
| Custom FPS | Yes | Yes | Yes |
| Video bitrate control | Yes | Yes | Yes |
| Audio bitrate control | Yes | Yes | Yes |
| Mirror control | Yes | Yes | Yes |
| Exposure, gain and other image controls | Yes | Yes | Yes |

## Advanced Settings

- **Files** are `.jpg` and `.mp4` in the system's temp folder. Move the ones you
  keep.
- **Sound** is recorded by default. Pass `enableAudio: false` for none.
- **Camera names** look like `FaceTime HD Camera (device id)`. Show users the
  part before the last ` (`.

`CameraController` takes optional `fps`, `videoBitrate` and
`audioBitrate`:

```dart
final controller = CameraController(
  cameras.first,
  ResolutionPreset.veryHigh,
  enableAudio: true,
  fps: 30,
  videoBitrate: 5000000,   // 5 Mbps
  audioBitrate: 128000,    // 128 kbps
);
```

They are fixed once initialized. To change them, `dispose()` the controller and
create a new one.

Everything else is set per camera with `CameraDesktopSettings`, **before** the
camera is initialized. It works with `CameraController`:

```dart
import 'package:camera_desktop/camera_desktop.dart';
import 'package:camera_platform_interface/camera_platform_interface.dart'; // add to pubspec

final plugin = CameraPlatform.instance as CameraDesktopPlugin;
plugin.setCameraSettings(
  camera,
  const CameraDesktopSettings(mirror: false, fixedFrameRate: true),
);
```

Each call replaces the camera's previous settings. Pass `null` to reset them.

### Resolution presets

Presets are the same on Linux, macOS and Windows:

| Preset | Selects |
|--------|---------|
| `low` | up to 240p |
| `medium` | up to 480p |
| `high` | up to 720p |
| `veryHigh` | up to 1080p |
| `ultraHigh` | up to 2160p |
| `max` | the camera's highest |

- A preset is a **height limit**. It picks the biggest landscape format within
  it that reaches 15 fps (any rate if none does).
- Nothing small enough? You get the camera's smallest format. A MacBook camera
  that starts at 640x480 gives 640x480 for both `low` and `medium`.
- Frames are never scaled. Read the size from the frame or
  `activeCaptureFormat`, not from the preset.
- To pick an exact format, see [Capture formats](#capture-formats).

### Frame rate

`fps` sets the camera's rate and the recording's. It never changes the size.

- **Unsupported rate:** the next lower supported one is used, or the lowest if
  there is none. 60 on a 30 fps camera gives 30.
- **It is a maximum.** Many cameras slow down in dim light. To prevent that, see
  [below](#holding-the-rate-in-dim-light).
- **Windows:** rates are the camera's own, so 30 can mean 29.97. Without `fps`,
  the highest rate is used.
- **Linux:** frames are dropped to match `fps` (5 to 60, default 30).

#### Holding the rate in dim light

`fixedFrameRate: true` keeps the rate; frames get darker instead. Use it for
motion analysis or constant frame rate recording. Not every camera can, so check
after initializing:

```dart
final held = plugin.isFrameRateFixed(controller.cameraId);
```

- **macOS:** true for built-in cameras and Continuity Camera. False for USB
  cameras: their own auto exposure can still slow them down.
- **Linux and Windows:** true for cameras with an auto exposure priority control
  (most USB webcams). False for many virtual cameras and for PipeWire cameras.
  The control is restored on dispose. If the app is killed first, it stays off
  until the camera is unplugged.

### Capture formats

Choose an exact size, encoding and frame rate instead of a preset:

```dart
if (await plugin.supportsCaptureFormatSelection(camera)) {
  final formats = await plugin.availableCaptureFormats(camera);
  // e.g. nv12 (420v) 1920x1080 fps 60, 30; yuy2 (yuvs) 1920x1080 fps 30, ...
  plugin.setCameraSettings(
    camera,
    CameraDesktopSettings(
      captureFormat: CameraDesktopCaptureFormatRequest(
        width: 1920,
        height: 1080,
        encoding: CameraDesktopCaptureEncoding.yuy2, // optional: any
        frameRate: 60, // optional: else `fps`, else the format's rate
      ),
      // or CameraDesktopCaptureFormatRequest.of(formats[i], frameRate: 60)
    ),
  );
}
// After initializing, the format in use (from a preset too):
final active = plugin.activeCaptureFormat(controller.cameraId);
```

- **Exact or fail:** initializing throws a `CameraException`:
  `capture_format_unavailable` if the camera lacks the format,
  `capture_format_unsupported` if formats can't be selected.
- **Frame rate** falls back as `fps` does. If several formats match, the first
  that supports the rate wins, else the first.
- **Support:** every camera on macOS and Windows, V4L2 cameras on Linux. Not
  PipeWire cameras (`pw:` in the name): `supportsCaptureFormatSelection` is
  false and `activeCaptureFormat` is null.
- **Capture only:** this is what the camera sends. Stream frames are still BGRA
  or `yuv420`.
- **Encodings:** `encoding` is the common name (`nv12`, `yuy2`, `uyvy`, `mjpeg`,
  or null). `rawEncoding` is the platform's code:

| Platform | `rawEncoding` | Notes |
|----------|---------------|-------|
| macOS | `420v`, `420f`, `yuvs`, ... | `420v` and `420f` are both `nv12`. USB MJPEG modes are listed as `420v`. |
| Windows | `YUY2`, `NV12`, `MJPG`, `RGB32`, ... | Media Foundation subtypes. |
| Linux | `YUYV`, `MJPG`, `NV12`, ... | V4L2 formats. Only those the plugin can capture (raw and motion JPEG) are listed. |

### Exposure, gain and other image controls

Read and set the camera's own controls, before it starts or while it runs:

```dart
for (final c in await plugin.cameraControls(camera)) {
  print(c); // e.g. exposureTime 156 (1 to 10000, step 1, default 156)
}
await plugin.setCameraControl(camera, CameraDesktopControl.autoExposure, 0);
await plugin.setCameraControl(camera, CameraDesktopControl.exposureTime, 100);
```

- **Several at once:** `setCameraControls` sets a map of them without reading them
  back, for changing quickly between two exposures while the camera runs.
- **Which controls:** those the camera has, of `CameraDesktopControl`. The list
  is empty for a camera without any.
- **macOS:** USB cameras only, not built-in ones or Continuity Camera. Sandboxed
  apps need the `com.apple.security.device.usb` [entitlement](#macos).
- **Linux:** V4L2 cameras. Not PipeWire cameras (`pw:` in the name).
- **Windows:** cameras whose driver has these controls.
- **Exposure time** is in units of 100 microseconds, so 100 is 10 ms. Turn
  `autoExposure` off first: while it is on, a time is refused. The same goes for
  `whiteBalanceTemperature` and `autoWhiteBalance`. On Windows, times are powers
  of two of a second (1/64, 1/128), and the nearest one is used.
- **Restored on dispose**, and when the app closes. If the app is killed or ends
  with `exit()`, the values stay until the camera is unplugged. On Windows, wait
  for the camera's `dispose()` before `ServicesBinding.instance.exitApplication`,
  which skips this too.

### Microphones

Recordings use the system's default microphone. To choose another:

```dart
final microphones = await plugin.availableMicrophones();
// e.g. Built-in Microphone (isDefault), USB Microphone
plugin.setCameraSettings(
  camera,
  CameraDesktopSettings(microphoneId: microphones[i].id),
);
```

- **Needs `enableAudio`.** With no microphone chosen and none connected, video
  has no sound.
- **Exact or fail:** a chosen microphone is never replaced. If it is missing,
  initializing or starting a recording throws a `CameraException` with code
  `microphone_unavailable`.
- **Unplugged while recording:** `onCameraError` reports it. On macOS and Linux
  the video goes on without sound. On Windows the camera stops:
  `stopVideoRecording` returns the video so far, then create the camera again.
  Windows does the same when the default microphone is unplugged.
- **Save the `id`, show the `name`.** Ids are stable; names can repeat.
- **Linux with ALSA alone:** no microphone is marked as the default.

## Errors

Failed calls throw a `CameraException`. Check its `code`:

| Code | Meaning |
|------|---------|
| `permission_denied` | The user refused the camera (macOS). |
| `no_camera`, `camera_not_found` | The camera is gone (macOS; Linux and Windows). |
| `initialization_failed`, `initialization_timeout`, `input_failed`, `output_failed` | The camera could not start. It may be in use. |
| `capture_format_unavailable`, `capture_format_unsupported`, `capture_format_failed` | See [Capture formats](#capture-formats). |
| `camera_control_unavailable`, `camera_control_out_of_range`, `camera_control_failed` | The camera lacks the [control](#exposure-gain-and-other-image-controls), or refused the value. |
| `microphone_unavailable` | See [Microphones](#microphones). |
| `not_running`, `no_frame`, `capture_failed` | No photo could be taken. |
| `recording_failed`, `recording_setup_failed`, `recording_start_failed`, `recording_stop_failed` | The recording failed. On Linux, often a missing [package](#linux). |

Errors while the camera runs arrive here:

```dart
CameraPlatform.instance.onCameraError(controller.cameraId).listen((error) {
  print(error.description);
});
```

## Platform-Specific Setup

### Linux

Install GStreamer, to build and to run your app:

```bash
# Ubuntu/Debian
sudo apt install libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
  gstreamer1.0-plugins-good gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly

# Fedora
sudo dnf install gstreamer1-devel gstreamer1-plugins-base-devel \
  gstreamer1-plugins-good gstreamer1-plugins-bad-free gstreamer1-plugin-openh264

# Arch
sudo pacman -S gstreamer gst-plugins-base gst-plugins-good gst-plugins-bad gst-plugins-ugly
```

- **Your users need the plugins too** (not the `-dev` and `-devel` packages).
- **Recording** needs the last two on each line: an H.264 encoder and
  `h264parse`. Preview, photos and streaming work without them.
- **Flatpak:** cameras come through PipeWire and its permission prompt.

### macOS

Add camera and microphone usage descriptions to your `Info.plist`:

```xml
<key>NSCameraUsageDescription</key>
<string>This app needs camera access.</string>
<key>NSMicrophoneUsageDescription</key>
<string>This app needs microphone access for video recording.</string>
```

For sandboxed apps, add to your entitlements:

```xml
<key>com.apple.security.device.camera</key>
<true/>
<key>com.apple.security.device.audio-input</key>
<true/>
<!-- Only to set the image controls of USB cameras -->
<key>com.apple.security.device.usb</key>
<true/>
```

- The camera prompt appears at `initialize()`.
- **Permission refused without a prompt?** Started from a terminal or IDE, the
  app can be judged by that program's permission. Start it with `open` instead.

### Windows

Nothing to install. If Windows blocks microphone access, `initialize()` fails
unless `enableAudio` is false.

## Mirror / Flip Behavior

Frames are mirrored by default, like a selfie view. The preview, image stream,
photos and recordings always match.

```dart
// Unmirrored from the first frame (for image analysis, for example):
plugin.setCameraSettings(camera, const CameraDesktopSettings(mirror: false));

// Or change it while the camera runs, even during a recording:
await plugin.setMirror(controller.cameraId, false);
```

Changing it keeps the capture format, size and frame rate.

**Upgrading from before 3.0.0 on Windows:** only the preview was mirrored then.
Now everything is. Remove any flipping you did yourself, or set `mirror: false`
(which also unmirrors the preview).

## Image Stream Format

`startImageStream` delivers BGRA by default on every platform:

- `image.format.group` is `ImageFormatGroup.bgra8888`, `image.format.raw` is
  `'BGRA'`.
- One plane, 4 bytes per pixel, in **B, G, R, A** order.
- Rows can be padded. Use `planes[0].bytesPerRow` as the stride, not
  `width * 4`.

With [`package:image`](https://pub.dev/packages/image):

```dart
final plane = image.planes[0];
final decoded = img.Image.fromBytes(
  width: image.width,
  height: image.height,
  bytes: plane.bytes.buffer,
  bytesOffset: plane.bytes.offsetInBytes,
  rowStride: plane.bytesPerRow,
  numChannels: 4,
  order: img.ChannelOrder.bgra,
);
```

### YUV 4:2:0

Ask for `yuv420` to get NV12 frames, laid out as `camera` does on iOS. They are
well under half the size of BGRA (1.5 bytes per pixel instead of 4):

```dart
final controller = CameraController(
  camera,
  ResolutionPreset.high,
  imageFormatGroup: ImageFormatGroup.yuv420,
);
```

- `image.format.group` is `ImageFormatGroup.yuv420`, `image.format.raw` is
  `875704438` (`'420v'`).
- `planes[0]` is luma (Y), 1 byte per pixel: a ready-made grayscale image.
- `planes[1]` is interleaved Cb, Cr at half the width and height, 2 bytes per
  sample. Odd sizes round up: 641x481 has 321x241 samples.
- Use each plane's `bytesPerRow` as its stride.
- Values are video range: Y 16-235, Cb and Cr 16-240.
- The preview, photos and recordings are unaffected.
- Other groups (`jpeg`, `nv21`) give BGRA.

**Cost:** none on macOS, where the camera produces it. Linux and Windows convert
from RGB (BT.601) on the CPU, only while streaming. A 1080p frame took 1 to 3 ms
on Linux and 4 to 6 ms on Windows on a CI machine.

#### Full range

For luma that spans 0-255, like an 8-bit grayscale image:

```dart
plugin.setCameraSettings(
  camera,
  const CameraDesktopSettings(yuv420Range: CameraDesktopYuvRange.full),
);
```

`image.format.raw` is then `875704422` (`'420f'`). The layout is the same.

### Streaming while recording

`startVideoRecording(onAvailable: ...)` throws on desktop. Listen to the frames
yourself instead, before or during the recording:

```dart
final frames = CameraPlatform.instance
    .onStreamedFrameAvailable(controller.cameraId)
    .listen((frame) { /* same planes and format as above */ });
await controller.startVideoRecording();
// ...
final video = await controller.stopVideoRecording();
await frames.cancel();
```

## Platform Capabilities

Check at runtime which controls to show:

```dart
final caps = await plugin.getPlatformCapabilities();
// supportsMirrorControl, supportsVideoFpsControl,
// supportsVideoBitrateControl, supportsAudioBitrateControl,
// supportsCameraControls: true or false
```

## Limitations

Not supported on desktop. These calls do nothing or throw:

- Flash and torch
- Exposure and focus points (for exposure by hand, see
  [image controls](#exposure-gain-and-other-image-controls))
- Zoom beyond 1.0x
- Device orientation changes
- Pausing and resuming a recording
- Switching cameras during a recording
- Video stabilization and zero shutter lag
- Photo quality and format (photos are always JPEG)
