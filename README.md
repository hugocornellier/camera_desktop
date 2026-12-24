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
  camera: ^0.11.0
  camera_desktop: ^3.0.0
```

That's it. All three desktop platforms are covered, no additional packages needed.

## Usage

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
```

### Advanced Settings

`CameraController` (camera 0.11.x+) accepts optional `fps`, `videoBitrate`, and
`audioBitrate` parameters at construction time:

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

These settings are applied during `initialize()`. To change them you must
`dispose()` the controller and create a new one, see [Limitations](#limitations).

#### Resolution presets

Each `ResolutionPreset` selects the same size on Linux, macOS and Windows, as
the `camera` docs give them:

| Preset | Selects |
|--------|---------|
| `low` | up to 240p |
| `medium` | up to 480p |
| `high` | up to 720p |
| `veryHigh` | up to 1080p |
| `ultraHigh` | up to 2160p |
| `max` | the camera's highest |

The preset is a height limit: the camera's biggest (tallest, then widest)
format within it that reaches 15 fps is used, at that size's highest frame
rate. If none reaches 15 fps, the biggest within the limit at any rate; if
none fits, the camera's smallest. Only formats wider than tall count, unless
the camera has none. A `CameraDesktopSettings.captureFormat` request (see
below) replaces the preset's choice.

Presets are targets, as the `camera` docs say, not exact sizes: frames arrive
at the real camera format's own size and are never scaled. A camera with
nothing as small as `low` or `medium` delivers its smallest real size for
them. For example, on a MacBook camera whose smallest format is 640x480,
`low` and `medium` both give 640x480. Read the size from the frames (or
`activeCaptureFormat`) rather than assuming it from the preset.

#### Frame rate

On macOS and Windows, `fps` also sets the camera's frame rate within the
format the resolution preset selects (as `camera` does on iOS), besides the
recording encoder's rate. The preset selects the same size as without `fps`:

- A rate the format doesn't support falls back to the highest supported rate
  below it, or to the lowest when it is below them all. For example, 60 on a
  camera limited to 30 gives 30, and 50 on a camera offering 60 and 30 gives 30.
- It is the most the camera delivers. Within a range such as 15-30 fps the
  camera may slow down in dim light to expose longer. USB cameras usually
  offer single rates (60, 30, 25, ...), which are held.
- With auto exposure, many USB cameras also lengthen exposures in dim light
  whatever rate is set, and deliver fewer frames; more light restores the rate.
- On Windows the rate is one of the camera's media types at that size, so
  29.97 fps cameras give 29.97 for 30. Without `fps`, Windows keeps the
  highest rate at that size, as before.

On Linux, the camera runs at a rate it supports and frames are dropped to
match `fps` (30 when not passed, 5 to 60). Above the camera's rate the image
stream gets no extra frames: asking 60 of a 30 fps camera still streams 30.

##### Holding the rate in dim light

To keep the rate in dim light, with frames getting darker instead, set
`fixedFrameRate` for that camera before it is initialized (this also works with
`CameraController`). It suits motion analysis and constant frame rate
recording, and holds `fps`, or the format's rate when `fps` isn't passed:

```dart
final plugin = CameraPlatform.instance as CameraDesktopPlugin;
plugin.setCameraSettings(
  camera,
  const CameraDesktopSettings(fixedFrameRate: true),
);
// After initializing:
final held = plugin.isFrameRateFixed(cameraId); // controller.cameraId
```

`isFrameRateFixed` says whether the rate is really held: true for built-in
cameras and Continuity Camera. An external USB camera is set the same way but
reported as not held, because its own auto exposure can still slow it down,
which macOS doesn't let apps control.

On Linux and Windows, `fixedFrameRate` turns off the camera's auto exposure
priority, a UVC control most USB webcams have (`exposure_auto_priority` in
`v4l2-ctl --list-ctrls`), so auto exposure can't lower the rate. It is set
back when the camera is disposed; an app killed before that leaves it off
until the camera is unplugged. `isFrameRateFixed` is true when the camera
has the control and it reads back off, and false for cameras without it (many
virtual cameras) and for PipeWire cameras on Linux, which still open as usual.

#### Capture formats

A resolution preset picks the camera's capture format for you. To choose one
yourself (a size, an encoding and a frame rate the camera offers), list the
camera's formats and request one before the camera is initialized (this also
works with `CameraController`):

```dart
final plugin = CameraPlatform.instance as CameraDesktopPlugin;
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
// After initializing: the format the camera captures in, whether chosen by
// the preset or the request.
final active = plugin.activeCaptureFormat(cameraId); // controller.cameraId
```

- **Exact or fail:** the camera captures at exactly that size (and encoding,
  when given), and frames are delivered at that size. When the camera has no
  such format, initializing throws a `CameraException` with code
  `capture_format_unavailable`; where the camera
  or platform can't select formats, `capture_format_unsupported`.
- **Ties:** when several formats match, the first in the camera's order that
  supports the frame rate is used, else the first. The rate falls back as for
  `fps`, and `fixedFrameRate` applies to it.
- **Encodings** have common names on every platform (`nv12`, `yuy2`, `uyvy`,
  `mjpeg`); `rawEncoding` is the platform's own code:
  - macOS: the format's media subtype, such as `420v`, `420f` or `yuvs`.
    `420v` and `420f` are listed as separate `nv12` formats, and a USB
    camera's MJPEG modes are decoded by the system and listed as `420v`.
  - Windows: the Media Foundation subtype, such as `YUY2`, `NV12` or `MJPG`
    (`RGB32` and the other RGB subtypes by name). Formats are the camera's
    device media types on its preview stream, grouped by size and encoding,
    with each frame rate it lists.
  - Linux: the V4L2 pixel format, such as `YUYV`, `MJPG` or `NV12`. Only the
    formats the plugin's GStreamer pipeline can capture are listed (raw YUV,
    RGB and gray formats, and motion JPEG, which it decodes). A camera that
    lists sizes as a range offers the common sizes within it.
- **Platforms:** macOS and Windows support it for every camera. On Linux, V4L2
  cameras do; PipeWire cameras (`pw:` in their name) don't
  (`supportsCaptureFormatSelection` is false and `activeCaptureFormat` is
  null). On Linux the camera runs at the requested rate, and frames are
  delivered at that rate too (`fps` alone drops frames to match).
- **Capture is not delivery:** the capture encoding is what the camera sends.
  Image stream frames are still BGRA or `yuv420` (with `yuv420Range`), whatever
  the camera captures in.

#### Microphones

Recordings use the system's default microphone. To choose one yourself, list
the microphones and pass an `id` before the camera is initialized (this also
works with `CameraController`):

```dart
final plugin = CameraPlatform.instance as CameraDesktopPlugin;
final microphones = await plugin.availableMicrophones();
// e.g. Built-in Microphone (default), USB Microphone
plugin.setCameraSettings(
  camera,
  CameraDesktopSettings(microphoneId: microphones[i].id),
);
```

- **Default:** with no `microphoneId`, the system's default microphone when
  the recording is set up (`isDefault` in the list), and video without sound
  when there is none. `microphoneId` only matters with `enableAudio`.
- **Exact or fail:** a chosen microphone is never replaced by another. When it
  isn't there, initializing throws a `CameraException` with code
  `microphone_unavailable`, and so does starting a recording when it was
  unplugged since.
- **Unplugged during a recording:** `onCameraError` reports it. On macOS and
  Linux the video goes on without sound. On Windows the camera stops, as it
  does when the default microphone is unplugged: `stopVideoRecording` returns
  the recording up to there, and the camera has to be created again.
- **Ids** stay the same while the device does, so they can be saved. Show
  `name` to users; two microphones can share one.
- **Platforms:** the id is the device's `uniqueID` on macOS, its endpoint ID
  on Windows and its PulseAudio or PipeWire source name on Linux. On Linux,
  the monitors of outputs are left out, and with ALSA alone the id is the
  card's own and no microphone is marked as the default.

## Platform-Specific Setup

### Linux

Install GStreamer development libraries:

```bash
# Ubuntu/Debian
sudo apt install libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev gstreamer1.0-plugins-good

# Fedora
sudo dnf install gstreamer1-devel gstreamer1-plugins-base-devel gstreamer1-plugins-good

# Arch
sudo pacman -S gstreamer gst-plugins-base gst-plugins-good
```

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
```

### Windows

No additional setup required.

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

## Mirror / Flip Behavior

On every platform the camera's frames are mirrored natively (like a webcam
selfie view), so `buildPreview()` returns the texture as-is. The preview, image
stream frames, photos and recordings all come from the same mirrored frames:

* **macOS**: the capture connections' `isVideoMirrored`.
* **Linux**: a GStreamer `videoflip` element before the preview, photo and
  recording branches.
* **Windows**: a Media Foundation effect on the capture engine's source
  (`IMFCaptureSource::AddEffect`), before the preview and record sinks.

The mirror state can be toggled at runtime via `setMirror()`:

```dart
import 'package:camera_desktop/camera_desktop.dart';

final plugin = CameraDesktopPlugin();
await plugin.setMirror(cameraId, false); // disable mirror
await plugin.setMirror(cameraId, true);  // re-enable mirror
```

The camera keeps its capture format, size and frame rate when mirroring
changes, and a recording in progress follows the change.

To capture unmirrored frames from the start (for image analysis, for example),
set `mirror: false` before the camera is initialized instead:

```dart
plugin.setCameraSettings(camera, const CameraDesktopSettings(mirror: false));
```

Before 3.0.0, Windows did not mirror natively: `buildPreview()` flipped the
preview widget with a `Transform`, while stream frames, photos and recordings
were not mirrored. From 3.0.0 they are all mirrored by default. Apps that
flipped Windows stream coordinates, photos or recordings themselves to match
the preview should stop doing so. To keep the old unmirrored Windows frames,
photos and recordings, use `CameraDesktopSettings(mirror: false)` (the
preview is then unmirrored too).

## Image Stream Format

By default, frames from `startImageStream` use the same format on every desktop
platform, matching `camera` on iOS and macOS:

- `image.format.group` is `ImageFormatGroup.bgra8888` and `image.format.raw` is
  `'BGRA'`.
- There is a single plane with 4 bytes per pixel in **B, G, R, A** order.
- Rows can be padded (macOS in particular), so always use
  `planes[0].bytesPerRow` as the row stride rather than `width * 4`.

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

`ImageFormatGroup.yuv420` works as it does with `camera` on iOS
(`camera_avfoundation`) on every desktop platform: macOS since 2.1.0, Linux and
Windows since 2.3.0. Stream frames are bi-planar 4:2:0 video range (NV12,
`kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange`) with the same layout as on
iOS. Earlier versions ignored the request and streamed BGRA.

```dart
final controller = CameraController(
  camera,
  ResolutionPreset.high,
  imageFormatGroup: ImageFormatGroup.yuv420,
);
```

- `image.format.group` is `ImageFormatGroup.yuv420` and `image.format.raw` is
  `875704438` (`'420v'`).
- `planes[0]` is the luma (Y) plane, one byte per pixel at full resolution. It
  is a grayscale image, ready for computer vision without color conversion.
- `planes[1]` is the interleaved chroma (Cb, Cr) plane at half the width and
  height, 2 bytes per sample. Odd sizes round up: a 641x481 frame has 321x241
  CbCr samples.
- Use each plane's `bytesPerRow` as its row stride.

Frames are a third of the size of BGRA (1.5 instead of 4 bytes per pixel).
The preview, `takePicture` and video recording work the same in either format.
Other groups (`jpeg`, `nv21`) fall back to BGRA everywhere, as on iOS.

On macOS the camera produces 4:2:0 natively, so no conversion happens on
capture. Linux and Windows already turn every camera frame into RGB for the
preview, and convert that to NV12 for the stream on the CPU:

- The matrix is **BT.601** (Rec. 601), the matrix of JPEG and of most YUV to
  RGB code written for camera frames. Its luma is the usual grayscale
  `0.299 R + 0.587 G + 0.114 B`.
- The range is **video range**, as `'420v'` says: Y is 16-235 and Cb, Cr are
  16-240. Pure red, for example, is Y 81, Cb 90, Cr 240.
- Each CbCr sample is the average of the 2x2 pixels it covers (fewer at the
  right and bottom edges of odd sizes).
- The conversion runs only while a `yuv420` stream is active. On one core of
  a GitHub Actions runner a 1920x1080 frame takes 1.2 to 2.7 ms on Linux and
  4 to 6 ms on Windows (4 to 18% of the frame time at 30 fps), and a
  1280x720 frame less than half of that.
- With full range (below), Y and CbCr span 0-255 instead. Pure red is then
  Y 76, Cb 85, Cr 255.

#### Full range

Video range keeps luma in 16-235. For luma spanning 0-255, like an 8-bit
grayscale image, ask for full range for that camera before it is initialized
(this also works with `CameraController`):

```dart
(CameraPlatform.instance as CameraDesktopPlugin).setCameraSettings(
  camera,
  const CameraDesktopSettings(yuv420Range: CameraDesktopYuvRange.full),
);
```

Frames then have `image.format.raw` `875704422` (`'420f'`,
`kCVPixelFormatType_420YpCbCr8BiPlanarFullRange`) and the same layout, on
macOS, Linux and Windows. `setCameraSettings(camera, null)` returns the camera
to the defaults.

## Platform Capabilities

Query what the current platform supports at runtime:

```dart
import 'package:camera_desktop/camera_desktop.dart';

final caps = await CameraDesktopPlugin().getPlatformCapabilities();
// caps['supportsMirrorControl'] == true
// caps['supportsVideoFpsControl'] == true
// caps['supportsVideoBitrateControl'] == true
// caps['supportsAudioBitrateControl'] == true
```

This is useful when building UIs that conditionally expose controls based on the
running platform.

## Limitations

Desktop cameras generally do not support mobile-oriented features:

- Flash/torch control
- Exposure/focus point selection
- Zoom (beyond 1.0x)
- Device orientation changes
- Pause/resume video recording

These methods either no-op or throw `CameraException` as appropriate.

`fps`, `videoBitrate`, and `audioBitrate` are applied at initialization and cannot
be changed on a running controller. To update them, `dispose()` the controller and
create a new one with the desired settings.
