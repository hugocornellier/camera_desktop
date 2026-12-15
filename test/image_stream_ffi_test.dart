import 'dart:async';
import 'dart:ffi';
import 'dart:io';
import 'dart:typed_data';

import 'package:camera_desktop/src/image_stream_ffi.dart';
import 'package:camera_platform_interface/camera_platform_interface.dart';
import 'package:flutter_test/flutter_test.dart';

/// Unit tests of the FFI shared-buffer read path ([ImageStreamFfi]), with a
/// buffer the test allocates and fills the way the native writers do
/// (macOS `ImageStreamFFI.swift`, Linux and Windows `image_stream_buffer`).

typedef _MallocNative = Pointer<Void> Function(IntPtr size);
typedef _MallocDart = Pointer<Void> Function(int size);
typedef _FreeNative = Void Function(Pointer<Void> ptr);
typedef _FreeDart = void Function(Pointer<Void> ptr);

/// The C runtime's allocator, so the test needs no extra package.
final DynamicLibrary _libc = Platform.isWindows
    ? DynamicLibrary.open('ucrtbase.dll')
    : DynamicLibrary.process();
final _MallocDart _malloc = _libc.lookupFunction<_MallocNative, _MallocDart>(
  'malloc',
);
final _FreeDart _free = _libc.lookupFunction<_FreeNative, _FreeDart>('free');

const int _headerSize = 32;

/// A native buffer with the 32-byte ImageStreamBuffer header, written like
/// the native side: `ready=0`, pixels, header fields, then `ready=1`.
class _SharedBuffer {
  _SharedBuffer(this.capacity)
    : ptr = _malloc(_headerSize + capacity).cast<Uint8>() {
    bytes.fillRange(0, bytes.length, 0);
  }

  final int capacity;
  final Pointer<Uint8> ptr;

  Uint8List get bytes => ptr.asTypedList(_headerSize + capacity);
  ImageStreamBuffer get header => ptr.cast<ImageStreamBuffer>().ref;

  void write({
    required int sequence,
    required int width,
    required int height,
    required int bytesPerRow,
    required int format,
    required List<Uint8List> planes,
    int plane1BytesPerRow = 0,
  }) {
    header.ready = 0;
    var offset = _headerSize;
    for (final plane in planes) {
      bytes.setRange(offset, offset + plane.length, plane);
      offset += plane.length;
    }
    header
      ..sequence = sequence
      ..width = width
      ..height = height
      ..bytesPerRow = bytesPerRow
      ..format = format
      ..plane1BytesPerRow = plane1BytesPerRow
      ..ready = 1;
  }

  void free() => _free(ptr.cast());
}

/// A plane of [rows] rows of [stride] bytes whose bytes all differ from their
/// neighbours, padding included, so any offset or stride mistake shows.
Uint8List _pattern(int stride, int rows, int seed) => Uint8List.fromList(
  List<int>.generate(stride * rows, (i) => (seed + i * 7 + i ~/ stride) & 0xFF),
);

/// A started poller over [buffer] that adds frames to [frames] synchronously.
(ImageStreamFfi, StreamController<CameraImageData>) _startPoller(
  _SharedBuffer buffer,
  List<CameraImageData> frames,
) {
  final poller = ImageStreamFfi.forTesting(() => buffer.ptr.cast());
  final controller = StreamController<CameraImageData>(sync: true);
  controller.stream.listen(frames.add);
  poller.start(controller);
  return (poller, controller);
}

void main() {
  test('the Dart header struct is 32 bytes, matching every native writer', () {
    expect(sizeOf<ImageStreamBuffer>(), _headerSize);
  });

  group('ImageStreamFfi NV12 frames', () {
    // (width, height, Y stride, CbCr stride): odd and even sizes, tight and
    // padded strides (CoreVideo pads rows, to 64 bytes for camera buffers).
    const cases = <(int, int, int, int)>[
      (1, 1, 1, 2),
      (2, 2, 2, 2),
      (3, 3, 3, 4),
      (3, 3, 16, 16),
      (5, 4, 5, 6),
      (5, 4, 64, 64),
      (4, 5, 8, 8),
      (7, 1, 7, 8),
      (1, 7, 1, 2),
      (33, 17, 64, 64),
      (640, 480, 640, 640),
      (641, 481, 704, 704),
    ];

    for (final (width, height, yStride, cbcrStride) in cases) {
      test('${width}x$height, Y stride $yStride, CbCr stride $cbcrStride', () {
        final chromaWidth = (width + 1) ~/ 2;
        final chromaHeight = (height + 1) ~/ 2;
        final y = _pattern(yStride, height, 11);
        final cbcr = _pattern(cbcrStride, chromaHeight, 201);
        final buffer = _SharedBuffer(y.length + cbcr.length);
        addTearDown(buffer.free);
        buffer.write(
          sequence: 1,
          width: width,
          height: height,
          bytesPerRow: yStride,
          format: imageStreamFormatNv12,
          plane1BytesPerRow: cbcrStride,
          planes: [y, cbcr],
        );

        final frames = <CameraImageData>[];
        final (poller, controller) = _startPoller(buffer, frames);
        addTearDown(controller.close);
        addTearDown(poller.dispose);

        expect(frames, hasLength(1));
        final frame = frames.single;
        expect(frame.format.group, ImageFormatGroup.yuv420);
        expect(frame.format.raw, nv12VideoRangeFormatCode);
        expect(frame.format.raw, 875704438);
        expect((frame.width, frame.height), (width, height));
        expect(frame.planes, hasLength(2));
        final [yPlane, cbcrPlane] = frame.planes;

        expect(yPlane.bytes, y, reason: 'Y plane byte for byte');
        expect(yPlane.bytes.length, yStride * height);
        expect(yPlane.bytesPerRow, yStride);
        expect(yPlane.bytesPerPixel, 1);
        expect((yPlane.width, yPlane.height), (width, height));

        expect(cbcrPlane.bytes, cbcr, reason: 'CbCr plane byte for byte');
        expect(cbcrPlane.bytes.length, cbcrStride * chromaHeight);
        expect(cbcrPlane.bytesPerRow, cbcrStride);
        expect(cbcrPlane.bytesPerPixel, 2);
        expect(
          (cbcrPlane.width, cbcrPlane.height),
          (chromaWidth, chromaHeight),
        );
      });
    }

    test('plane bytes are copies, not views of the shared buffer', () {
      final y = _pattern(4, 3, 1);
      final cbcr = _pattern(4, 2, 2);
      final buffer = _SharedBuffer(y.length + cbcr.length);
      addTearDown(buffer.free);
      buffer.write(
        sequence: 1,
        width: 3,
        height: 3,
        bytesPerRow: 4,
        format: imageStreamFormatNv12,
        plane1BytesPerRow: 4,
        planes: [y, cbcr],
      );
      final frames = <CameraImageData>[];
      final (poller, controller) = _startPoller(buffer, frames);
      addTearDown(controller.close);
      addTearDown(poller.dispose);

      // Native code reuses the buffer for the next frame.
      buffer.bytes.fillRange(_headerSize, buffer.bytes.length, 0xEE);

      final [yPlane, cbcrPlane] = frames.single.planes;
      expect(yPlane.bytes, y);
      expect(cbcrPlane.bytes, cbcr);
    });

    test('a buffer that switches between BGRA and NV12 is read by its '
        'current format each frame', () {
      final bgra = _pattern(16, 3, 3);
      final y = _pattern(4, 3, 4);
      final cbcr = _pattern(4, 2, 5);
      final buffer = _SharedBuffer(64);
      addTearDown(buffer.free);
      buffer.write(
        sequence: 1,
        width: 3,
        height: 3,
        bytesPerRow: 4,
        format: imageStreamFormatNv12,
        plane1BytesPerRow: 4,
        planes: [y, cbcr],
      );
      final frames = <CameraImageData>[];
      final (poller, controller) = _startPoller(buffer, frames);
      addTearDown(controller.close);
      addTearDown(poller.dispose);

      buffer.write(
        sequence: 2,
        width: 3,
        height: 3,
        bytesPerRow: 16,
        format: imageStreamFormatBgra,
        planes: [bgra],
      );
      poller.pollOnce();
      buffer.write(
        sequence: 3,
        width: 3,
        height: 3,
        bytesPerRow: 4,
        format: imageStreamFormatNv12,
        plane1BytesPerRow: 4,
        planes: [y, cbcr],
      );
      poller.pollOnce();

      expect(frames.map((f) => f.format.group), [
        ImageFormatGroup.yuv420,
        ImageFormatGroup.bgra8888,
        ImageFormatGroup.yuv420,
      ]);
      expect(frames[1].planes.single.bytes, bgra);
      expect(frames[2].planes[0].bytes, y);
      expect(frames[2].planes[1].bytes, cbcr);
    });
  });

  group('ImageStreamFfi full range NV12 frames', () {
    test('format code 3 is read as yuv420 with the 420f raw format', () {
      const width = 5, height = 4, yStride = 8, cbcrStride = 8;
      final y = _pattern(yStride, height, 13);
      final cbcr = _pattern(cbcrStride, (height + 1) ~/ 2, 99);
      final buffer = _SharedBuffer(y.length + cbcr.length);
      addTearDown(buffer.free);
      buffer.write(
        sequence: 1,
        width: width,
        height: height,
        bytesPerRow: yStride,
        format: imageStreamFormatNv12FullRange,
        plane1BytesPerRow: cbcrStride,
        planes: [y, cbcr],
      );

      final frames = <CameraImageData>[];
      final (poller, controller) = _startPoller(buffer, frames);
      addTearDown(controller.close);
      addTearDown(poller.dispose);

      expect(imageStreamFormatNv12FullRange, 3);
      final frame = frames.single;
      expect(frame.format.group, ImageFormatGroup.yuv420);
      expect(frame.format.raw, nv12FullRangeFormatCode);
      expect(frame.planes, hasLength(2));
      expect(frame.planes[0].bytes, y);
      expect(frame.planes[1].bytes, cbcr);
      expect(frame.planes[1].bytesPerRow, cbcrStride);
    });

    test('the format code is 420f as a FourCC', () {
      const fourCC = 0x34323066; // '4' '2' '0' 'f'
      expect(nv12FullRangeFormatCode, fourCC);
    });
  });

  group('ImageStreamFfi BGRA frames', () {
    for (final (width, height, stride) in const <(int, int, int)>[
      (1, 1, 4),
      (3, 3, 12),
      (3, 3, 64),
      (5, 4, 32),
      (640, 480, 2560),
    ]) {
      test('${width}x$height, stride $stride', () {
        final pixels = _pattern(stride, height, 7);
        final buffer = _SharedBuffer(pixels.length);
        addTearDown(buffer.free);
        buffer.write(
          sequence: 1,
          width: width,
          height: height,
          bytesPerRow: stride,
          format: imageStreamFormatBgra,
          planes: [pixels],
        );
        final frames = <CameraImageData>[];
        final (poller, controller) = _startPoller(buffer, frames);
        addTearDown(controller.close);
        addTearDown(poller.dispose);

        final frame = frames.single;
        expect(frame.format.group, ImageFormatGroup.bgra8888);
        expect(frame.format.raw, 'BGRA');
        expect((frame.width, frame.height), (width, height));
        final plane = frame.planes.single;
        expect(plane.bytes, pixels);
        expect(plane.bytesPerRow, stride);
        expect(plane.bytesPerPixel, 4);
        expect((plane.width, plane.height), (width, height));
      });
    }

    test('a stale plane1 stride from an earlier NV12 frame is ignored', () {
      final pixels = _pattern(12, 3, 9);
      final buffer = _SharedBuffer(pixels.length + 64);
      addTearDown(buffer.free);
      buffer.write(
        sequence: 1,
        width: 3,
        height: 3,
        bytesPerRow: 12,
        format: imageStreamFormatBgra,
        plane1BytesPerRow: 64,
        planes: [pixels],
      );
      final frames = <CameraImageData>[];
      final (poller, controller) = _startPoller(buffer, frames);
      addTearDown(controller.close);
      addTearDown(poller.dispose);

      expect(frames.single.planes.single.bytes, pixels);
    });
  });

  group('ImageStreamFfi torn and duplicate reads (NV12)', () {
    late _SharedBuffer buffer;
    late Uint8List y;
    late Uint8List cbcr;
    late List<CameraImageData> frames;
    late ImageStreamFfi poller;

    void writeFrame(int sequence) => buffer.write(
      sequence: sequence,
      width: 5,
      height: 4,
      bytesPerRow: 8,
      format: imageStreamFormatNv12,
      plane1BytesPerRow: 8,
      planes: [y, cbcr],
    );

    setUp(() {
      y = _pattern(8, 4, 21);
      cbcr = _pattern(8, 2, 22);
      buffer = _SharedBuffer(y.length + cbcr.length);
      frames = <CameraImageData>[];
      poller = ImageStreamFfi.forTesting(() => buffer.ptr.cast());
      final controller = StreamController<CameraImageData>(sync: true);
      controller.stream.listen(frames.add);
      addTearDown(controller.close);
      addTearDown(buffer.free);
      addTearDown(poller.dispose);
      poller.start(controller);
    });

    test('nothing is read while native code is writing (ready=0)', () {
      writeFrame(1);
      buffer.header.ready = 0;
      poller.pollOnce();
      expect(frames, isEmpty);

      buffer.header.ready = 1;
      poller.pollOnce();
      expect(frames, hasLength(1));
    });

    test('a frame whose ready flag drops during the copy is discarded and '
        'the next frame is still delivered', () {
      writeFrame(1);
      poller.debugOnPixelsCopied = () => buffer.header.ready = 0;
      poller.pollOnce();
      expect(frames, isEmpty);

      poller.debugOnPixelsCopied = null;
      writeFrame(2);
      poller.pollOnce();
      expect(frames, hasLength(1));
      expect(frames.single.planes[0].bytes, y);
      expect(frames.single.planes[1].bytes, cbcr);
    });

    test('a frame whose sequence changes during the copy is discarded, and '
        'the frame that replaced it is delivered once', () {
      writeFrame(1);
      poller.debugOnPixelsCopied = () {
        poller.debugOnPixelsCopied = null;
        writeFrame(2);
      };
      poller.pollOnce();
      expect(frames, isEmpty, reason: 'torn frame 1 is dropped');

      poller.pollOnce();
      poller.pollOnce();
      expect(frames, hasLength(1), reason: 'frame 2 is delivered once');
      expect(frames.single.format.group, ImageFormatGroup.yuv420);
    });

    test('a sequence that does not advance is not delivered again', () {
      writeFrame(5);
      poller.pollOnce();
      poller.pollOnce();
      writeFrame(4);
      poller.pollOnce();
      expect(frames, hasLength(1));
      writeFrame(6);
      poller.pollOnce();
      expect(frames, hasLength(2));
    });

    test('a null buffer (stream not started natively) delivers nothing', () {
      final nullPoller = ImageStreamFfi.forTesting(() => nullptr);
      final controller = StreamController<CameraImageData>(sync: true);
      final got = <CameraImageData>[];
      controller.stream.listen(got.add);
      addTearDown(controller.close);
      addTearDown(nullPoller.dispose);
      nullPoller.start(controller);
      nullPoller.pollOnce();
      expect(got, isEmpty);
    });
  });

  group('nv12CameraImage', () {
    for (final (width, height) in const <(int, int)>[
      (1, 1),
      (2, 2),
      (3, 3),
      (5, 4),
      (4, 5),
      (1920, 1080),
      (1921, 1081),
    ]) {
      test('${width}x$height has iOS camera_avfoundation layout', () {
        final yBytes = Uint8List(1);
        final cbcrBytes = Uint8List(2);
        final image = nv12CameraImage(
          width: width,
          height: height,
          yBytes: yBytes,
          yBytesPerRow: width + 3,
          cbcrBytes: cbcrBytes,
          cbcrBytesPerRow: width + 5,
        );
        expect(image.format.group, ImageFormatGroup.yuv420);
        expect(image.format.raw, 875704438);
        expect((image.width, image.height), (width, height));
        expect(image.planes, hasLength(2));
        final [yPlane, cbcrPlane] = image.planes;
        expect(identical(yPlane.bytes, yBytes), isTrue);
        expect(yPlane.bytesPerRow, width + 3);
        expect(yPlane.bytesPerPixel, 1);
        expect((yPlane.width, yPlane.height), (width, height));
        expect(identical(cbcrPlane.bytes, cbcrBytes), isTrue);
        expect(cbcrPlane.bytesPerRow, width + 5);
        expect(cbcrPlane.bytesPerPixel, 2);
        expect(
          (cbcrPlane.width, cbcrPlane.height),
          ((width + 1) ~/ 2, (height + 1) ~/ 2),
        );
      });
    }

    test('the format code is 420v as a FourCC', () {
      const fourCC = 0x34323076; // '4' '2' '0' 'v'
      expect(nv12VideoRangeFormatCode, fourCC);
    });
  });
}
