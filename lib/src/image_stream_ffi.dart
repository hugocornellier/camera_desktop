import 'dart:async';
import 'dart:ffi';
import 'dart:io';

import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter/foundation.dart';

/// [ImageStreamBuffer.format] of a packed BGRA frame.
const int imageStreamFormatBgra = 0;

/// [ImageStreamBuffer.format] of a bi-planar 4:2:0 video range frame
/// (`kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange`).
const int imageStreamFormatNv12 = 2;

/// [ImageStreamBuffer.format] of a bi-planar 4:2:0 full range frame
/// (`kCVPixelFormatType_420YpCbCr8BiPlanarFullRange`).
const int imageStreamFormatNv12FullRange = 3;

/// FFI struct matching the native ImageStreamBuffer layout (32-byte header).
///
/// Layout:
///   int64_t sequence      (offset 0)
///   int32_t width         (offset 8)
///   int32_t height        (offset 12)
///   int32_t bytes_per_row (offset 16)
///   int32_t format        (offset 20)  -- 0=BGRA, 1=RGBA, 2=NV12 video
///                                         range, 3=NV12 full range
///   int32_t ready         (offset 24)  -- 1=Dart may read, 0=native writing
///   int32_t plane1_bytes_per_row (offset 28) -- NV12 only, else unused
///   uint8_t pixels[]      (offset 32)
///
/// BGRA (every platform by default): one plane, `bytes_per_row * height`.
/// NV12 (every platform with `ImageFormatGroup.yuv420`): the Y plane
/// (`bytes_per_row * height`) followed by the interleaved CbCr plane
/// (`plane1_bytes_per_row * ((height + 1) ~/ 2)`).
final class ImageStreamBuffer extends Struct {
  /// Frame sequence number, incremented by native code for each new frame.
  @Int64()
  external int sequence;

  /// Frame width in pixels.
  @Int32()
  external int width;

  /// Frame height in pixels.
  @Int32()
  external int height;

  /// Number of bytes per row (may include padding beyond width * 4).
  @Int32()
  external int bytesPerRow;

  /// Pixel format: [imageStreamFormatBgra], 1 = RGBA (unused),
  /// [imageStreamFormatNv12] or [imageStreamFormatNv12FullRange].
  @Int32()
  external int format;

  /// Ready flag: 1 = Dart may read, 0 = native is writing.
  @Int32()
  external int ready;

  /// Bytes per row of the CbCr plane of an NV12 frame (unused otherwise;
  /// this was padding before NV12 support).
  @Int32()
  external int plane1BytesPerRow;
}

/// Native function signature for retrieving the shared image buffer pointer.
typedef _GetBufferNative = Pointer<Void> Function(Int64 streamHandle);

/// Dart-side function type for [_GetBufferNative].
typedef _GetBufferDart = Pointer<Void> Function(int streamHandle);

/// Native function signature for registering a frame-ready callback.
typedef _RegisterCallbackNative =
    Void Function(
      Int64 streamHandle,
      Pointer<NativeFunction<Void Function(Int32)>> callback,
    );

/// Dart-side function type for [_RegisterCallbackNative].
typedef _RegisterCallbackDart =
    void Function(
      int streamHandle,
      Pointer<NativeFunction<Void Function(Int32)>> callback,
    );

/// Native function signature for unregistering a frame-ready callback.
typedef _UnregisterCallbackNative = Void Function(Int64 streamHandle);

/// Dart-side function type for [_UnregisterCallbackNative].
typedef _UnregisterCallbackDart = void Function(int streamHandle);

/// Minimal interface for an image-stream frame poller, so the plugin can hold
/// either a real [ImageStreamFfi] or a test fake.
abstract interface class ImageStreamPoller {
  /// Begins delivering frames to [controller].
  void start(StreamController<CameraImageData> controller);

  /// Stops delivering frames (cancels the poll timer).
  void stop();

  /// Releases all resources.
  void dispose();
}

/// Manages FFI-based image stream for a single camera.
///
/// Instead of receiving frame data through MethodChannel serialization
/// (3 copies per frame), this reads directly from a native shared buffer
/// via dart:ffi (1 copy per frame, into a Dart-owned Uint8List).
///
/// If FFI setup fails (symbols not found, library not loadable), returns
/// null from [tryCreate] and the caller falls back to MethodChannel.
class ImageStreamFfi implements ImageStreamPoller {
  ImageStreamFfi._(
    this._streamHandle,
    this._getBuffer,
    this._registerCallback,
    this._unregisterCallback,
    this._nativeNoopCallback,
  );

  /// The native stream handle used to identify this stream to native code.
  final int _streamHandle;

  /// FFI function to retrieve the shared buffer pointer.
  final _GetBufferDart _getBuffer;

  /// FFI function to register a frame-ready callback with native code.
  final _RegisterCallbackDart _registerCallback;

  /// FFI function to unregister the frame-ready callback.
  final _UnregisterCallbackDart _unregisterCallback;

  /// A native no-op callback symbol.
  ///
  /// Registered with native to keep the shared-buffer FFI fast path active
  /// without storing a Dart callback trampoline that can become invalid after
  /// hot restart.
  final Pointer<NativeFunction<Void Function(Int32)>> _nativeNoopCallback;

  /// Polls the shared buffer for new sequence numbers.
  Timer? _pollTimer;

  /// Prevents re-entrant polling when frame decoding/copying takes longer than
  /// the poll interval.
  bool _pollInProgress = false;

  /// The stream controller to which decoded frames are added.
  StreamController<CameraImageData>? _controller;

  /// The sequence number of the last frame delivered, used to skip duplicates.
  int _lastSequence = 0;

  /// Number of poll ticks executed since [start]. Test/diagnostic hook used to
  /// verify the poller actually stops after the stream is torn down.
  @visibleForTesting
  int pollCount = 0;

  /// Test hook run after the pixels are copied and before `ready` and
  /// `sequence` are re-checked, so a unit test can model native code
  /// overwriting the buffer while Dart copies it (a torn read).
  @visibleForTesting
  void Function()? debugOnPixelsCopied;

  /// Creates a poller that reads the shared buffer returned by [getBuffer]
  /// instead of the native library, so unit tests can exercise the frame read
  /// path with a buffer they allocate. Registering and unregistering the
  /// native callback do nothing.
  @visibleForTesting
  factory ImageStreamFfi.forTesting(Pointer<Void> Function() getBuffer) =>
      ImageStreamFfi._(0, (_) => getBuffer(), (_, _) {}, (_) {}, nullptr);

  /// Polls the shared buffer once, as one tick of the poll timer does.
  @visibleForTesting
  void pollOnce() => _pollForFrame();

  /// Attempts to set up the FFI image stream.
  ///
  /// Returns null if the native library or required symbols cannot be found,
  /// allowing the caller to fall back to MethodChannel frame delivery.
  static ImageStreamFfi? tryCreate(int streamHandle) {
    try {
      final lib = _loadNativeLibrary();

      final getBuffer = lib.lookupFunction<_GetBufferNative, _GetBufferDart>(
        'camera_desktop_get_image_stream_buffer',
      );
      final registerCallback = lib
          .lookupFunction<_RegisterCallbackNative, _RegisterCallbackDart>(
            'camera_desktop_register_image_stream_callback',
          );
      final unregisterCallback = lib
          .lookupFunction<_UnregisterCallbackNative, _UnregisterCallbackDart>(
            'camera_desktop_unregister_image_stream_callback',
          );
      final nativeNoopCallback = lib
          .lookup<NativeFunction<Void Function(Int32)>>(
            'camera_desktop_image_stream_noop_callback',
          );

      return ImageStreamFfi._(
        streamHandle,
        getBuffer,
        registerCallback,
        unregisterCallback,
        nativeNoopCallback,
      );
    } catch (_) {
      return null;
    }
  }

  /// Loads the native library containing the FFI image stream symbols.
  ///
  /// On all desktop platforms, the plugin's native code is compiled into a
  /// shared library loaded by the Flutter engine. [DynamicLibrary.process]
  /// searches the current process's symbol table. On Windows, falls back to
  /// explicitly opening `camera_desktop_plugin.dll` if process lookup fails.
  static DynamicLibrary _loadNativeLibrary() {
    if (Platform.isMacOS || Platform.isLinux) {
      return DynamicLibrary.process();
    }
    if (Platform.isWindows) {
      try {
        return DynamicLibrary.process();
      } catch (_) {
        return DynamicLibrary.open('camera_desktop_plugin.dll');
      }
    }
    throw UnsupportedError('Unsupported platform for FFI image stream');
  }

  /// Registers a native no-op callback and starts polling the shared buffer.
  ///
  /// Using a native callback symbol (instead of [NativeCallable.listener])
  /// avoids stale Dart callback metadata crashes during hot restart.
  @override
  void start(StreamController<CameraImageData> controller) {
    _controller = controller;
    _lastSequence = 0;
    _pollInProgress = false;

    _registerCallback(_streamHandle, _nativeNoopCallback);
    _pollTimer?.cancel();
    _pollTimer = Timer.periodic(
      const Duration(milliseconds: 8),
      (_) => _pollForFrame(),
    );
    _pollForFrame();
  }

  /// Polls for one new frame and emits it if sequence has advanced.
  void _pollForFrame() {
    pollCount++;
    if (_pollInProgress) return;
    _pollInProgress = true;
    try {
      _readLatestFrame();
    } finally {
      _pollInProgress = false;
    }
  }

  /// Reads the shared buffer, skips duplicate
  /// frames by comparing sequence numbers, creates a zero-copy view over
  /// the native pixel buffer, then copies into a Dart-owned [Uint8List]
  /// (1 copy, required by the platform interface contract).
  ///
  /// Native code may start overwriting the buffer while the copy is in
  /// progress (it clears `ready` first and bumps `sequence` when done), so
  /// both are re-checked after the copy and a torn frame is dropped.
  void _readLatestFrame() {
    final controller = _controller;
    if (controller == null || controller.isClosed) return;

    final bufPtr = _getBuffer(_streamHandle);
    if (bufPtr == nullptr) return;

    final buf = bufPtr.cast<ImageStreamBuffer>().ref;
    if (buf.ready != 1) return;

    final sequence = buf.sequence;
    if (sequence <= _lastSequence) return;

    final width = buf.width;
    final height = buf.height;
    final bytesPerRow = buf.bytesPerRow;
    final format = buf.format;
    final plane1BytesPerRow = buf.plane1BytesPerRow;
    final nv12 =
        format == imageStreamFormatNv12 ||
        format == imageStreamFormatNv12FullRange;
    final plane0Size = bytesPerRow * height;
    final plane1Size = nv12 ? plane1BytesPerRow * ((height + 1) ~/ 2) : 0;

    final pixelsPtr = bufPtr.cast<Uint8>() + sizeOf<ImageStreamBuffer>();
    final plane0 = Uint8List.fromList(pixelsPtr.asTypedList(plane0Size));
    final plane1 = nv12
        ? Uint8List.fromList((pixelsPtr + plane0Size).asTypedList(plane1Size))
        : null;

    debugOnPixelsCopied?.call();
    if (buf.ready != 1 || buf.sequence != sequence) return;
    _lastSequence = sequence;

    if (plane1 != null) {
      controller.add(
        nv12CameraImage(
          width: width,
          height: height,
          fullRange: format == imageStreamFormatNv12FullRange,
          yBytes: plane0,
          yBytesPerRow: bytesPerRow,
          cbcrBytes: plane1,
          cbcrBytesPerRow: plane1BytesPerRow,
        ),
      );
      return;
    }

    final rawFormat = format == imageStreamFormatBgra ? 'BGRA' : 'RGBA';

    controller.add(
      CameraImageData(
        format: CameraImageFormat(ImageFormatGroup.bgra8888, raw: rawFormat),
        width: width,
        height: height,
        planes: [
          CameraImagePlane(
            bytes: plane0,
            bytesPerRow: bytesPerRow,
            bytesPerPixel: 4,
            width: width,
            height: height,
          ),
        ],
      ),
    );
  }

  /// Unregisters the native callback.
  @override
  void stop() {
    _pollTimer?.cancel();
    _pollTimer = null;
    _unregisterCallback(_streamHandle);
  }

  /// Releases all resources.
  @override
  void dispose() {
    stop();
    _controller = null;
  }
}

/// `kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange` ('420v'), the
/// [CameraImageFormat.raw] value of `ImageFormatGroup.yuv420` frames, as in
/// `camera_avfoundation`.
const int nv12VideoRangeFormatCode = 875704438;

/// `kCVPixelFormatType_420YpCbCr8BiPlanarFullRange` ('420f'), the
/// [CameraImageFormat.raw] value of `ImageFormatGroup.yuv420` frames with
/// `CameraDesktopYuvRange.full`.
const int nv12FullRangeFormatCode = 875704422;

/// A bi-planar 4:2:0 frame laid out like `camera_avfoundation`'s
/// `ImageFormatGroup.yuv420` frames: plane 0 is luma (Y, one byte per pixel),
/// plane 1 is interleaved chroma (Cb, Cr) at half resolution in both
/// directions. [fullRange] frames (luma 0-255) have [nv12FullRangeFormatCode]
/// as their raw format, others [nv12VideoRangeFormatCode].
CameraImageData nv12CameraImage({
  required int width,
  required int height,
  bool fullRange = false,
  required Uint8List yBytes,
  required int yBytesPerRow,
  required Uint8List cbcrBytes,
  required int cbcrBytesPerRow,
}) {
  return CameraImageData(
    format: CameraImageFormat(
      ImageFormatGroup.yuv420,
      raw: fullRange ? nv12FullRangeFormatCode : nv12VideoRangeFormatCode,
    ),
    width: width,
    height: height,
    planes: [
      CameraImagePlane(
        bytes: yBytes,
        bytesPerRow: yBytesPerRow,
        bytesPerPixel: 1,
        width: width,
        height: height,
      ),
      CameraImagePlane(
        bytes: cbcrBytes,
        bytesPerRow: cbcrBytesPerRow,
        bytesPerPixel: 2,
        width: (width + 1) ~/ 2,
        height: (height + 1) ~/ 2,
      ),
    ],
  );
}
