## 3.2.1

### Fixes

* macOS: camera controls that were changed are now set back when the app quits, as documented. Flutter never told the plugin that the app quit, so they stayed changed.

## 3.2.0

### Features

* Read and set a camera's exposure, gain and other image controls, on macOS, Linux and Windows (#42, #43, thanks @travishaagen). `CameraDesktopPlugin.cameraControls(camera)` lists the controls a camera has (`CameraDesktopControlRange`: range, step, default and present value). `setCameraControl` sets one and returns the value the camera then reports. `setCameraControls` sets several without reading them back, for changing quickly between two exposures. They work before and while the camera runs. What was changed is set back when the camera is disposed or the app closes. Nothing is sent to a camera unless the app sets a control.
  * macOS: USB cameras only. A sandboxed app needs the `com.apple.security.device.usb` entitlement.
  * Linux: V4L2 cameras. The list is empty for PipeWire cameras.
  * Windows: cameras whose driver has these controls. Exposure times are powers of two of a second, and the nearest one is used.
  * `getPlatformCapabilities()` returns `supportsCameraControls`.

### Fixes

* Windows: disposing a camera now completes once the camera is closed. It completed at once, while the camera was still closing.

## 3.1.0

### Features

* Choose the microphone that records, on macOS, Linux and Windows. `CameraDesktopPlugin.availableMicrophones()` lists the microphones (`CameraDesktopMicrophone`: `id`, `name` and `isDefault`), and `CameraDesktopSettings(microphoneId: ...)` records with exactly the one chosen. When it isn't there, initializing fails with `microphone_unavailable`, and so does starting a recording when it was unplugged since; it is never replaced by another. When it is unplugged during a recording, `onCameraError` reports it and the video goes on without sound (on Windows, the camera stops and the recording ends there). Without a `microphoneId`, recordings use the system's default microphone, as before.
* The example app has a microphone menu in its settings, and shows camera errors.

### Documentation

* The README is shorter and in simpler sentences. It now also covers errors, streaming while recording, where files are saved, and the Linux packages that recording needs (the install commands lacked them).

### Fixes

* `getPlatformCapabilities()` now returns `supportsAudioBitrateControl`, as the README said. `audioBitrate` already worked on every platform.
* macOS: errors of a running camera (a capture session error or interruption) now reach `onCameraError`. They were sent without the description the Dart side reads, so they were lost.

### Tests

* A microphone integration test on Linux CI, with PulseAudio and with PipeWire: two virtual microphones, each with its own tone, recorded with each chosen and with none, whichever is the default, and the tone found in each recording; and the chosen one unplugged before and during a recording. On Windows CI, which has no microphone, the list, an unknown microphone and none chosen. XCTests on macOS for the list, an unknown microphone, and a recording whose sound ends early.

## 3.0.1

### Fixes

* macOS and Windows: recordings use the system's default microphone instead of the first one listed (#38, thanks @azamat7g). The first can be a virtual device, which recorded a silent audio track. Linux already lets the system choose (`autoaudiosrc`), so it is unchanged.
* Windows: opening a camera could now and then (up to 1 in 100 times in a stress test) give no frames, or a `startVideoRecording` that never returned. Since 3.0.0, a needless call before adding the mirror effect made Media Foundation drop the start of the preview or the recording. Without it, 3 of 10,000 openings in the same test still stalled.

## 3.0.0

### Breaking changes

* **Resolution presets now select the sizes the `camera` docs give, on every platform** (#17, #33, thanks @travishaagen for the report). Each preset is a height limit: `low` up to 240p, `medium` up to 480p, `high` up to 720p, `veryHigh` up to 1080p, `ultraHigh` up to 2160p, `max` the camera's highest. Linux, macOS and Windows share one rule: the camera's biggest (tallest, then widest) format within the limit that reaches 15 fps, at that size's highest rate; else the biggest within the limit at any rate; else the camera's smallest. Only formats wider than tall count, unless the camera has none.
  * Presets are targets, as the `camera` docs say, and frames are never scaled: they arrive at the real camera format's own size. A camera with nothing as small as `low` or `medium` delivers its smallest real size for them. For example, on a MacBook camera whose smallest format is 640x480, `low` and `medium` both give 640x480.
  * macOS: `veryHigh` was 1280x720 and is now up to 1080p; `ultraHigh` was 1920x1080 and is now up to 2160p; `max` was 1920x1080 and is now the camera's highest. Frames are no longer scaled to 320x240, 640x480, 1280x720 or 1920x1080, so `low` and `medium` can now be bigger than before (see above).
  * Windows: `veryHigh` was up to 720p and is now up to 1080p; `ultraHigh` was up to 1080p and is now up to 2160p. A camera with no format within the limit now opens in its smallest instead of failing. When no preset is passed to the native side at all, it now defaults to `max`, the same as the Dart side sends when `resolutionPreset` is null (so apps using the Dart API see no change from this).
  * Linux: the same limits as before. Formats taller than wide are now skipped when the camera also has landscape ones, and sizes are compared taller first, then wider.
  * Migration: `max` and the bigger presets can now select a bigger format, which costs more CPU and memory per frame (for example `max` on a 4K Mac camera goes from 1080p to 4K). To keep an exact size, pass the preset that selects it (`veryHigh` for 1080p) or request the format with `CameraDesktopSettings(captureFormat: ...)`, which still wins over the preset. Apps that relied on macOS scaling `low` or `medium` to exactly 320x240 or 640x480 should read the frame size from the frames (or `activeCaptureFormat`) instead of assuming it. `captureFormat`, `fps`, `fixedFrameRate` and `activeCaptureFormat` work as before.
* **Windows: frames are now mirrored natively, as on macOS and Linux, and `buildPreview()` no longer flips the Windows preview** (#32, #35). A Media Foundation effect on the capture engine's source mirrors every frame before the preview and record sinks, so the preview, image stream frames, photos and recordings are all mirrored by default. `buildPreview()` returns the `Texture` directly on every platform, since the texture itself is mirrored.
  * Image stream frames, photos and recordings were not mirrored on Windows and now are, by default.
  * Migration: to get the old unmirrored Windows frames, photos and recordings, pass `CameraDesktopSettings(mirror: false)` before the camera is initialized, or call `setMirror(cameraId, false)`; the preview is then unmirrored too. Apps that flipped Windows stream coordinates, photos or recordings themselves to match the mirrored preview should stop doing so. Apps that read `buildPreview()`'s widget tree expecting a `Transform` get the `Texture` directly.

### Features

* `CameraDesktopSettings(mirror: false)` captures unmirrored frames from the first one, on macOS (#34, thanks @travishaagen), Linux and Windows (#35). Mirrored by default, as before. `setMirror` still changes it on a running camera.
* Windows: `setMirror` now works (`supportsMirrorControl` is true). It toggles a running camera, a recording in progress included, and keeps the camera's capture format, size and frame rate (#35).

### Fixes

* macOS: `setMirror` on a running camera keeps its capture format and frame rate (#32, #34, thanks @travishaagen). Changing mirroring made the session reconfigure and re-apply its preset, which replaced the format chosen by the resolution preset or `CameraDesktopSettings.captureFormat` and reset `MediaSettings.fps` and `fixedFrameRate`, while `activeCaptureFormat` and `isFrameRateFixed` still reported the original values. `setMirror` now also completes once the change is applied.
* Linux: video recording fixes (#35). Starting a recording no longer reports "No file name specified for writing" and a state change failure through `onCameraError`; stopping a recording no longer sometimes ends the camera's stream ("Camera stream ended unexpectedly"); and a second recording on the same camera works, where `stopVideoRecording` used to never return. Each recording now gets its own encoder branch off the pipeline, built when it starts and removed once its file is written, and the end of the file is sent into that branch only, so it no longer reaches the camera source.
* The example app no longer flips Windows recordings when playing them back.

### Tests

* Native unit tests for the preset rule (`capture_format_chooser_test` on Linux and Windows, XCTest on macOS, on the same cameras), and a resolution preset integration test on the Windows CI fake camera, which can now also offer NV12 sizes up to 5000x4000 (`CAMERA_DESKTOP_FAKE_CAMERA_LARGE_SIZES=1`), and on the Linux v4l2loopback cameras: every preset's format, rate, preview and frame size, end to end (#33).
* A mirror integration test on the Linux v4l2loopback camera and the Windows fake camera, both shown a red | blue picture (`CAMERA_DESKTOP_FAKE_CAMERA_PATTERN=split` on Windows, which can now also offer motion JPEG formats with `CAMERA_DESKTOP_FAKE_CAMERA_MJPG=1`): frames mirrored by default from the first one, unmirrored from the first one with `mirror: false`, `setMirror` both ways keeping the size, formats and frame rate, photos in each state, two recordings on the same camera, and every frame of the recordings checked in CI; on Windows also on a motion JPEG format. Native unit tests for the Windows row mirroring (every layout, strides, bottom-up frames, padded planes) (#35).
* macOS: XCTests for `setMirror` keeping the format and rate and for `mirror: false`, and a `mirror_test` integration test to run on real cameras (#34).

## 2.5.0

* macOS: choose a camera's capture format (#16). `CameraDesktopPlugin.availableCaptureFormats(camera)` lists the formats a camera offers (size, encoding and frame rates), and `CameraDesktopSettings(captureFormat: CameraDesktopCaptureFormatRequest(...))` captures in exactly the one requested instead of the resolution preset's, with frames delivered at its size. Encodings have common names on every platform (`CameraDesktopCaptureEncoding`: `nv12`, `yuy2`, `uyvy`, `mjpeg`) plus the platform's raw code. A request the camera can't meet fails with `capture_format_unavailable`, and `capture_format_unsupported` where formats can't be selected (`supportsCaptureFormatSelection(camera)`). `activeCaptureFormat(cameraId)` reports the format an initialized camera captures in, whether chosen by the preset or a request. Without a request, presets select formats as before (#29, thanks @travishaagen).
* Linux and Windows: the same capture format API (#30). On Windows the formats are the camera's Media Foundation device media types (`rawEncoding` `YUY2`, `NV12`, `MJPG`, ...), and the request sets the capture engine's preview (and, when it has the same mode, record) stream to it. On Linux they are the V4L2 pixel formats, sizes and frame intervals the plugin's GStreamer pipeline can capture (`YUYV`, `MJPG`, `NV12`, ...), and the request sets the pipeline's source caps, decoding motion JPEG. `activeCaptureFormat` is reported on both, also when the preset chose the format, and `fixedFrameRate` still applies. PipeWire cameras on Linux can't select formats: `supportsCaptureFormatSelection` is false for them, and a request fails with `capture_format_unsupported`.
* Tests: native unit tests for the Linux and Windows format choice (ties, rates, encodings). The capture format integration test runs on the Windows CI fake camera, which now also offers 160x120 in YUY2 and NV12, and on two Linux v4l2loopback cameras fed YUY2 and UYVY: listing, exact choices, ties, encodings and the unavailable error, end to end (#30).

## 2.4.0

* macOS: `CameraDesktopSettings(fixedFrameRate: true)` holds a camera's frame rate in dim light, where it would otherwise slow down to expose longer (for example from 30 to 15 fps); frames get darker instead. It holds `fps`, or the format's rate when `fps` isn't passed. `CameraDesktopPlugin.isFrameRateFixed(cameraId)` reports whether the rate is held: true for built-in cameras and Continuity Camera, false for external USB cameras, whose own auto exposure macOS can't control. Off by default, so existing apps are not affected (#25, thanks @travishaagen).
* Linux and Windows: `fixedFrameRate` turns off the camera's auto exposure priority, the UVC control most USB webcams have (`V4L2_CID_EXPOSURE_AUTO_PRIORITY` on Linux, `KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY` on Windows), so auto exposure can't lower the frame rate, and sets it back when the camera is disposed. `isFrameRateFixed` is true when the camera has the control and it reads back off; false for cameras without it (many virtual cameras) and for PipeWire cameras on Linux, which still open as before (#27).
* Tests: native unit tests for the Linux and Windows control logic. The `fixedFrameRate` integration test now also runs on the Linux and Windows CI cameras: the v4l2loopback camera has no such control and is reported not held, and the Windows fake camera now has it, so CI checks that it is turned off, reported held and set back.

## 2.3.0

* Full range `yuv420` image streams on macOS, Linux and Windows (#15, #21, thanks @travishaagen). `CameraDesktopPlugin.setCameraSettings(camera, CameraDesktopSettings(yuv420Range: CameraDesktopYuvRange.full))` makes that camera stream full range bi-planar 4:2:0 frames (luma 0-255, `format.raw` `875704422`, `'420f'`, `kCVPixelFormatType_420YpCbCr8BiPlanarFullRange` on macOS) with the same layout. The preview, photos and recording work in both ranges. The default stays video range, as on iOS. Settings are per camera and apply when it is next initialized, so they also work with `CameraController`.
* Linux and Windows: support `ImageFormatGroup.yuv420` image streams, as macOS has since 2.1.0 (#22). Stream frames are bi-planar 4:2:0 (NV12) with the iOS layout: `format.raw` is `875704438` (`'420v'`), or `875704422` (`'420f'`) with full range, `planes[0]` is the full-resolution luma (Y) plane and `planes[1]` the interleaved CbCr plane at half resolution (rounded up for odd sizes). Both the FFI fast path and the MethodChannel fallback deliver it. The plugin converts the RGB frame it already makes for the preview with the BT.601 matrix, in video range (Y 16-235, CbCr 16-240) by default, only while a `yuv420` stream runs (1.2 to 2.7 ms per 1080p frame on Linux and 4 to 6 ms on Windows, on a GitHub Actions runner). The preview, photos and recording are unchanged, and the default stays BGRA everywhere.
* **Behaviour change on Linux and Windows:** apps that pass `imageFormatGroup: ImageFormatGroup.yuv420` used to get BGRA frames, because the request was ignored. They now get 2-plane NV12 frames. Check `image.format.group` before decoding a frame, or drop the `yuv420` request to keep BGRA. Apps that pass no `imageFormatGroup`, or any other group, are not affected.
* Tests: macOS native tests for full range photos, recording, the MethodChannel fallback and the preview texture, including a full range vs video range photo comparison; native unit tests for the Linux and Windows conversion (known colors in both ranges, a floating point reference, odd sizes, strides) and a conversion benchmark in CI; end-to-end `yuv420` stream tests in both ranges on the Linux (v4l2loopback) and Windows (fake camera) CI jobs.

## 2.2.0

* macOS: `MediaSettings.fps` now sets the camera's frame rate, as `camera` does on iOS (#14, #18, thanks @travishaagen). It was previously only the recording encoder's rate, so the camera kept its default (usually 30 fps). A rate the camera's format doesn't support falls back to the highest supported rate below it. Resolution presets select the same formats and sizes as before.
* **Behaviour change on macOS:** apps that pass `fps` (for recording) now also run the camera at that rate, or the nearest supported rate below it. To keep the camera's default rate, don't pass `fps`. Apps that don't pass `fps` are not affected.
* Windows: `MediaSettings.fps` now sets the camera's frame rate too, with the same fallback as macOS. It was previously only the recording encoder's rate (and a minimum for the recording media type), so the preview and image stream ran at the highest rate the camera offers at the preset's size. Resolution presets select the same sizes as before, and the recording media type follows the same rule when `fps` is passed.
* **Behaviour change on Windows:** apps that pass `fps` (for recording) now also run the camera at that rate, or the nearest supported rate below it, instead of the camera's highest rate. Recording keeps the preset's size as well: it used to drop to a smaller size when only that size reached the requested rate. To keep the highest rate, don't pass `fps`. Apps that don't pass `fps` are not affected.
* Linux is unchanged: it already drops frames to match `fps`, and above the camera's rate the image stream gets the camera's rate. The README now says so.
* CI measures the delivered frame rate on Linux (a v4l2loopback camera) and Windows (the test-only fake camera, which now offers 15, 30 and 60 fps), and unit tests the Windows rate choice.
* README: document the size each resolution preset selects on each platform (#17).

## 2.1.0

* Support `ImageFormatGroup.yuv420` image streams on macOS, as `camera` on iOS (`camera_avfoundation`) does (#12, thanks @travishaagen). With `yuv420` the camera captures bi-planar 4:2:0 video range (NV12), and stream frames have the iOS layout: `format.raw` is `875704438`, `planes[0]` is the full-resolution luma (Y) plane and `planes[1]` the interleaved CbCr plane at half resolution. Frames are 1.5 instead of 4 bytes per pixel, and apps that only need grayscale can use the Y plane directly. Both the FFI fast path and the MethodChannel fallback deliver it, and the preview, photos and recording work unchanged. Linux and Windows still stream BGRA whatever the request, and the default stays BGRA everywhere.
* **Behaviour change on macOS:** apps that pass `imageFormatGroup: ImageFormatGroup.yuv420` used to get BGRA frames, because the request was ignored. They now get 2-plane NV12 frames. Check `image.format.group` before decoding a frame, or drop the `yuv420` request to keep BGRA. Apps that pass no `imageFormatGroup`, or any other group, are not affected.
* Add Dart tests for the NV12 FFI read path and MethodChannel fallback, and macOS XCTests for NV12 streaming, photos, recording and the preview texture.

## 2.0.0

* **Breaking:** image stream frames on Linux and Windows are now BGRA, matching their reported `ImageFormatGroup.bgra8888`, macOS, and `camera` on iOS (#9, #11, thanks @wantroba for the report). They were previously RGBA while still reported as `bgra8888` (only `format.raw` said `'RGBA'`), so code written for iOS/macOS saw red and blue swapped. **Migration:** remove any Linux/Windows RGBA workaround, such as choosing BGRA only when `Platform.isMacOS`, or `ChannelOrder.rgba` / `ChannelOrder.rgb` with `numChannels: 4` in `package:image`. Decode every desktop platform as BGRA (or, to support both 1.x and 2.x, treat the frame as RGBA only when `format.raw == 'RGBA'`), using `planes[0].bytesPerRow` as the row stride.
* Fix cancelling an image stream while `startImageStream` was still in flight: the stop was sent with the camera id in place of the real stream handle (which could release another stream's handle), and the FFI poller then started anyway and polled forever.
* Fix torn image stream frames: the FFI reader now re-checks the frame after copying and drops it if native code started overwriting the buffer mid-copy. Windows and Linux also add the missing memory fences around the shared buffer's ready flag.
* Fix Windows frames with a bottom-up (negative) `Lock2D` pitch being read in reverse row order, and make the plain `Lock` fallback honor the preview stream's stride instead of assuming tightly packed rows. The ARGB32 preview type now requests an explicit top-down stride instead of inheriting the camera-native format's.
* Fix Linux builds on distros shipping GStreamer older than 1.20, such as Ubuntu 20.04, by falling back when `gst_element_request_pad_simple` is unavailable (#10, thanks @wantroba).
* Cap MethodChannel fallback image-stream frames queued for the platform thread on Linux and Windows, so a stalled UI thread no longer accumulates unbounded frame copies.
* Document the image stream format and mirroring in the README.
* Add native pixel-helper unit tests (Linux and Windows) and end-to-end CI jobs that stream from a virtual red camera (v4l2loopback on Linux, a test-only fake Media Foundation source on Windows) and check the bytes are really BGRA.

## 1.2.2

* Fix macOS ignoring the requested `ResolutionPreset`: frames and the preview always arrived at the camera's native format, 1920x1080 on a MacBook Pro camera, because macOS kept the device's active format whatever the session preset. The plugin now selects the smallest native format that covers the preset, holds it through session start, and asks the output for the preset's exact size: `low` 320x240, `medium` 640x480, `high` and `veryHigh` 1280x720, `ultraHigh` and `max` 1920x1080. Apps requesting `low`, `medium` or `high` on macOS now receive smaller frames than before.
* Fix the macOS FFI image-stream path never engaging: its entry points were private, so every macOS image stream silently fell back to the slower MethodChannel path. With the fast path active, the shared FFI buffers are now released in `stopImageStream` rather than only on dispose, and disposing a camera whose image stream is still subscribed no longer leaves its poll timer running.

## 1.2.1

* Fix Linux preview `Internal data stream error` (`not-negotiated`) on cameras that do not expose MJPEG, such as NV12/YUYV-only USB webcams. The MJPEG fast-path added in 1.1.7 was selected whenever its pipeline merely *parsed*, but `gst_parse_launch` succeeds even when the camera cannot produce MJPEG, so the intended raw-capture fallback never ran and initialization failed at `PLAYING`. The plugin now probes the V4L2 device (both `MJPEG` and `JPEG` pixel formats) for the target resolution before choosing the MJPEG path, and otherwise uses the always-safe raw capture path. The MJPEG pipeline pins only the resolution and lets the camera's native frame rate float, with `videorate` adapting it to the requested fps, so requesting a frame rate the camera does not expose natively in MJPEG no longer breaks negotiation. 

## 1.2.0

* Speed up Windows camera initialization by completing `initialize()` as soon as the preview starts instead of blocking until the first camera frame arrives. On a typical webcam this returns control to the app in roughly 250 ms rather than about 2 seconds. The preview fills in as frames arrive, and a watchdog reports a `cameraError` if no frames are received within 8 seconds.
* Make Windows diagnostic logging opt-in and off by default so the plugin stays quiet in your app. Set the `CAMERA_DESKTOP_LOG` environment variable to any value other than `0` to capture a trace when reporting an issue. This also removes the logging overhead that slowed camera initialization, most noticeably with a debugger or IDE attached.

## 1.1.8

* Fix Windows use-after-free crashes on camera dispose: guard the preview texture against in-flight preview samples, and defer destroying the texture until Flutter's asynchronous `UnregisterTexture` completes (its raster-thread pixel-buffer callback could otherwise run after the texture was freed) (#4)

## 1.1.7

* Fix Windows crash after camera dispose by marshalling platform channel messages to the platform thread (#4)
* Fix Linux preview `not-negotiated` error on common USB webcams (#5, thanks @jvnonce)
* Fix Linux recording on systems without `x264enc` (#5, thanks @jvnonce)
* Report max frame rate across all pixel formats during Linux device enumeration (#5, thanks @jvnonce)

## 1.1.6

* Fix Swift compiler warnings: remove unused variables in DeviceEnumerator, PhotoHandler, RecordHandler, and CameraSession

## 1.1.5

* Fix SPM integration by adding missing FlutterFramework dependency to iOS and macOS Package.swift

## 1.1.4

* Update documentation
* Remove debug logging from image stream pause/resume and video recording completion

## 1.1.3

* Fix Windows build failure (C4819 / C2220) on hosts with a non-UTF-8 system code page (e.g. CP936 on Simplified Chinese Windows) by compiling the plugin with `/utf-8` under MSVC (#2)

## 1.1.2

* Fix macOS build failure on Xcode 26+ by removing unavailable `AVCaptureSessionInterruptionReasonKey` (re-introduced in 1.1.1)
* Fix Windows build failure caused by implicit `wchar_t` to `char` conversion in debug logging

## 1.1.1

* Add comprehensive diagnostic logging across all platforms (Linux, macOS, Windows)
* Log device enumeration, backend selection, pipeline construction, resolution selection, recording lifecycle, and error paths

## 1.1.0

* Add PipeWire camera portal support for Flatpak sandbox compatibility on Linux
* Automatically detect Flatpak environment and use `pipewiresrc` instead of `v4l2src`
* Request camera access via `org.freedesktop.portal.Camera` D-Bus interface
* Enumerate PipeWire camera nodes via `GstDeviceMonitor`
* Fall back to V4L2 if portal is unavailable or user denies permission
* No new build dependencies: uses GIO (D-Bus) and GStreamer APIs already linked

## 1.0.8

* Fix macOS build failure on Xcode 26+ by removing unavailable `AVCaptureSessionInterruptionReasonKey` (iOS-only API)

## 1.0.7

* Fix camera initialization failure on Intel Macs by selecting session preset after device discovery using `device.supportsSessionPreset()` with automatic fallback (1080p → 720p → high → medium)
* Make `canAddInput`/`canAddOutput` failures return a `FlutterError` instead of silently skipping, preventing blank-screen timeouts
* Increase initialization timeout from 8s to 15s for slower USB cameras
* Subscribe to `AVCaptureSessionRuntimeError`, `WasInterrupted`, and `InterruptionEnded` notifications and forward to Dart via `cameraError`
* Fix MethodChannel image stream fallback sending hardcoded `bytesPerRow` instead of actual value from `CVPixelBuffer`
* Add diagnostic logging at all critical points in macOS session setup

## 1.0.6

* Fix Xcode build warnings by declaring PrivacyInfo.xcprivacy as a resource bundle in iOS and macOS podspecs

## 1.0.5

* Fixes #1: conflict with camera_android and camera_avfoundation dependencies

## 1.0.4

* Fix macOS Swift Package Manager compatibility

## 1.0.3

* Fix hot restart FFI crash by replacing NativeCallable with polling

## 1.0.2

* Fix macOS use-after-free crash during engine teardown by making dispose synchronous/idempotent and guarding FFI callbacks

## 1.0.1

* Fix xcprivacy build warnings by declaring resource_bundles in iOS and macOS podspecs

## 1.0.0

First stable release of `camera_desktop`

### Platform implementations

* **macOS**, AVFoundation (`AVCaptureSession`, `AVAssetWriter`). Preview via `CVPixelBuffer` textures, H.264/AAC recording, native mirror support.
* **Windows**, Media Foundation (`IMFCaptureEngine`) with Direct3D 11 texture rendering. H.264/AAC recording via `IMFSinkWriter`.
* **Linux**, GStreamer + V4L2 (`v4l2src → videoconvert → appsink` pipeline). H.264/AAC recording with automatic encoder selection, native mirror via `videoflip`.

### Features

* Live camera preview with hardware-accelerated texture rendering on all platforms
* Photo capture, video recording, and real-time image streaming
* FFI-based reduced-copy frame delivery (MethodChannel fallback for compatibility)
* Configurable resolution presets, FPS (5-60), and video bitrate
* Mirror/flip control (macOS and Linux)
* Pause/resume preview
* Runtime capability querying via `getPlatformCapabilities()`

## 0.0.8

* Migrate Windows implementation to IMFCaptureEngine

## 0.0.7

* Update example app to show settings panel

## 0.0.5

* Fix C linkage on Linux

## 0.0.4

* FFI-based image stream for reduced memory copies (3→2 per frame)
* Fix macOS Swift/ObjC interop for FFI bridge
* Fix image format reporting (Linux/Windows RGBA vs macOS BGRA)

## 0.0.3

* Performance improvements

## 0.0.2

* Add setMirror API and built-in camera sorting for DeviceEnumerator

## 0.0.1

* Linux camera support via GStreamer + V4L2.
* macOS camera support via AVFoundation.
* Windows camera support via Media Foundation.
* Full `camera_platform_interface` compliance.
* Photo capture, video recording, image streaming, and live preview.
