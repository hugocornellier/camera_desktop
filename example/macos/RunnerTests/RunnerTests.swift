import Cocoa
import FlutterMacOS
import XCTest
import AVFoundation
import CoreImage
import ImageIO
import Metal
@testable import camera_desktop

class RunnerTests: XCTestCase {

  func testDeviceEnumeration() {
    // Should return a list (may be empty on CI/headless machines).
    let devices = DeviceEnumerator.enumerateDevices()
    XCTAssertNotNil(devices)
  }

  func testDeviceIdExtraction() {
    let name = "FaceTime HD Camera (0x1234567890)"
    let deviceId = DeviceEnumerator.extractDeviceId(from: name)
    XCTAssertEqual(deviceId, "0x1234567890")
  }

  func testDeviceIdExtractionNoParens() {
    let name = "NoParen"
    let deviceId = DeviceEnumerator.extractDeviceId(from: name)
    XCTAssertNil(deviceId)
  }

  func testDeviceIdExtractionNestedParens() {
    let name = "Camera (Model X) (ABC123)"
    let deviceId = DeviceEnumerator.extractDeviceId(from: name)
    XCTAssertEqual(deviceId, "ABC123")
  }

  func testPhotoPathGeneration() {
    let path = PhotoHandler.generatePath(cameraId: 42)
    XCTAssertTrue(path.contains("camera_desktop_42_"))
    XCTAssertTrue(path.hasSuffix(".jpg"))
  }

  func testRecordPathGeneration() {
    let path = RecordHandler.generatePath()
    XCTAssertTrue(path.contains("camera_desktop_video_"))
    XCTAssertTrue(path.hasSuffix(".mp4"))
  }

  /// Regression test for the image-stream buffer-release fix.
  ///
  /// Before the fix, stopping the image stream left both shared FFI buffers
  /// allocated until full session disposal. This asserts (deterministically,
  /// no camera or process-memory measurement required) that releaseBuffers()
  /// reclaims all buffer memory and that the instance stays reusable afterward.
  func testImageStreamBuffersReleasedOnStop() {
    let width = 640
    let height = 480

    var pb: CVPixelBuffer?
    let status = CVPixelBufferCreate(
      kCFAllocatorDefault, width, height,
      kCVPixelFormatType_32BGRA, [:] as CFDictionary, &pb)
    XCTAssertEqual(status, kCVReturnSuccess)
    guard let pixelBuffer = pb else {
      XCTFail("Failed to create test pixel buffer")
      return
    }

    CVPixelBufferLockBaseAddress(pixelBuffer, [])
    let bytesPerRow = CVPixelBufferGetBytesPerRow(pixelBuffer)
    if let base = CVPixelBufferGetBaseAddress(pixelBuffer) {
      memset(base, 0x7F, bytesPerRow * height)
    }
    CVPixelBufferUnlockBaseAddress(pixelBuffer, [])
    let perBuffer = ImageStreamFFI.headerSize + bytesPerRow * height

    let ffi = ImageStreamFFI()
    XCTAssertEqual(ffi.allocatedByteCount, 0, "starts with nothing allocated")

    ffi.writeFrame(pixelBuffer: pixelBuffer, cameraId: 1)
    ffi.writeFrame(pixelBuffer: pixelBuffer, cameraId: 1)
    XCTAssertEqual(ffi.allocatedByteCount, 2 * perBuffer,
                   "both shared buffers are allocated while streaming")
    XCTAssertNotNil(ffi.getBufferPointer(), "front buffer is readable while streaming")

    // The fix under test: stopping the stream reclaims all buffer memory.
    ffi.releaseBuffers()
    XCTAssertEqual(ffi.allocatedByteCount, 0, "releaseBuffers() reclaims all buffer memory")
    XCTAssertNil(ffi.getBufferPointer(), "no front buffer after release")

    // The instance remains usable: a later frame re-allocates lazily.
    ffi.writeFrame(pixelBuffer: pixelBuffer, cameraId: 1)
    XCTAssertEqual(ffi.allocatedByteCount, perBuffer,
                   "one buffer is re-allocated after release")
  }
}

// MARK: - ImageFormatGroup.yuv420 (NV12) support

/// Synthetic CVPixelBuffers for the NV12 tests: no camera needed.
enum TestPixelBuffers {
  static let nv12 = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
  static let nv12FullRange = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
  /// Both NV12 ranges: video ('420v', the default) and full ('420f').
  static let nv12Formats = [nv12, nv12FullRange]

  /// A pixel buffer of `format`. `alignment` pads rows (0 = CoreVideo's
  /// default); `ioSurface` backs it with an IOSurface like camera frames,
  /// which Metal (the Flutter preview) needs.
  static func make(width: Int, height: Int, format: OSType,
                   alignment: Int = 0, ioSurface: Bool = false) -> CVPixelBuffer? {
    var attrs: [String: Any] = [:]
    if alignment > 0 {
      attrs[kCVPixelBufferBytesPerRowAlignmentKey as String] = alignment
    }
    if ioSurface {
      attrs[kCVPixelBufferIOSurfacePropertiesKey as String] = [String: Any]()
      attrs[kCVPixelBufferMetalCompatibilityKey as String] = true
    }
    var pb: CVPixelBuffer?
    let status = CVPixelBufferCreate(kCFAllocatorDefault, width, height, format,
                                     attrs as CFDictionary, &pb)
    return status == kCVReturnSuccess ? pb : nil
  }

  /// Every byte of every plane (row padding included) set to a value that
  /// differs from its neighbours and from the other plane's.
  static func fillPattern(_ pb: CVPixelBuffer) {
    CVPixelBufferLockBaseAddress(pb, [])
    defer { CVPixelBufferUnlockBaseAddress(pb, []) }
    for plane in 0..<max(CVPixelBufferGetPlaneCount(pb), 1) {
      let (base, count, stride) = region(pb, plane)
      let bytes = base.assumingMemoryBound(to: UInt8.self)
      for i in 0..<count {
        bytes[i] = UInt8(truncatingIfNeeded: plane * 101 + i * 7 + i / stride)
      }
    }
  }

  /// Fills an NV12 buffer with one colour.
  static func fillNV12(_ pb: CVPixelBuffer, y: UInt8, cb: UInt8, cr: UInt8) {
    CVPixelBufferLockBaseAddress(pb, [])
    defer { CVPixelBufferUnlockBaseAddress(pb, []) }
    let (yBase, yCount, _) = region(pb, 0)
    memset(yBase, Int32(y), yCount)
    let (cBase, cCount, _) = region(pb, 1)
    let c = cBase.assumingMemoryBound(to: UInt8.self)
    for i in stride(from: 0, to: cCount - 1, by: 2) {
      c[i] = cb
      c[i + 1] = cr
    }
  }

  /// Fills a BGRA buffer with one opaque colour.
  static func fillBGRA(_ pb: CVPixelBuffer, r: UInt8, g: UInt8, b: UInt8) {
    CVPixelBufferLockBaseAddress(pb, [])
    defer { CVPixelBufferUnlockBaseAddress(pb, []) }
    let (base, count, _) = region(pb, -1)
    let p = base.assumingMemoryBound(to: UInt8.self)
    for i in stride(from: 0, to: count - 3, by: 4) {
      p[i] = b; p[i + 1] = g; p[i + 2] = r; p[i + 3] = 255
    }
  }

  /// Tags an NV12 buffer as BT.601, as AVFoundation tags frames (the range
  /// comes from the pixel format).
  static func tagBT601(_ pb: CVPixelBuffer) {
    CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey,
                          kCVImageBufferYCbCrMatrix_ITU_R_601_4, .shouldPropagate)
    CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey,
                          kCVImageBufferColorPrimaries_ITU_R_709_2, .shouldPropagate)
    CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey,
                          kCVImageBufferTransferFunction_ITU_R_709_2, .shouldPropagate)
  }

  /// (base, bytesPerRow * rows, bytesPerRow) of `plane`, or of the whole
  /// buffer for -1 / non-planar buffers. The buffer must be locked.
  static func region(_ pb: CVPixelBuffer, _ plane: Int) -> (UnsafeMutableRawPointer, Int, Int) {
    if plane < 0 || !CVPixelBufferIsPlanar(pb) {
      let stride = CVPixelBufferGetBytesPerRow(pb)
      return (CVPixelBufferGetBaseAddress(pb)!, stride * CVPixelBufferGetHeight(pb), stride)
    }
    let stride = CVPixelBufferGetBytesPerRowOfPlane(pb, plane)
    return (CVPixelBufferGetBaseAddressOfPlane(pb, plane)!,
            stride * CVPixelBufferGetHeightOfPlane(pb, plane), stride)
  }

  /// A copy of `plane`'s bytes (rows times bytesPerRow).
  static func bytes(_ pb: CVPixelBuffer, _ plane: Int) -> [UInt8] {
    CVPixelBufferLockBaseAddress(pb, .readOnly)
    defer { CVPixelBufferUnlockBaseAddress(pb, .readOnly) }
    let (base, count, _) = region(pb, plane)
    return Array(UnsafeRawBufferPointer(start: base, count: count))
  }

  /// BT.601 Y, Cb, Cr of an RGB colour, in video range (Y 16-235, the
  /// default) or full range (Y 0-255).
  static func ycbcr601(r: Double, g: Double, b: Double,
                       fullRange: Bool = false) -> (UInt8, UInt8, UInt8) {
    let y: Double, cb: Double, cr: Double
    if fullRange {
      y = 0.299 * r + 0.587 * g + 0.114 * b
      cb = 128 + (-0.168736 * r - 0.331264 * g + 0.5 * b)
      cr = 128 + (0.5 * r - 0.418688 * g - 0.081312 * b)
    } else {
      y = 16 + (65.738 * r + 129.057 * g + 25.064 * b) / 256
      cb = 128 + (-37.945 * r - 74.494 * g + 112.439 * b) / 256
      cr = 128 + (112.439 * r - 94.154 * g - 18.285 * b) / 256
    }
    return (UInt8(y.rounded()), UInt8(cb.rounded()), UInt8(cr.rounded()))
  }

  /// Fills an NV12 buffer of either range with one RGB colour, tagged BT.601.
  static func fillNV12(_ pb: CVPixelBuffer, colour: (Double, Double, Double)) {
    let fullRange = CVPixelBufferGetPixelFormatType(pb) == nv12FullRange
    let (y, cb, cr) = ycbcr601(r: colour.0, g: colour.1, b: colour.2, fullRange: fullRange)
    fillNV12(pb, y: y, cb: cb, cr: cr)
    tagBT601(pb)
  }

  /// '420v' or '420f', for test labels.
  static func name(_ format: OSType) -> String {
    format == nv12FullRange ? "420f" : format == nv12 ? "420v" : "\(format)"
  }

  /// A video sample buffer holding `pb` at frame `index` of a 30 fps stream.
  static func sampleBuffer(_ pb: CVPixelBuffer, index: Int) -> CMSampleBuffer? {
    var format: CMVideoFormatDescription?
    guard CMVideoFormatDescriptionCreateForImageBuffer(
      allocator: kCFAllocatorDefault, imageBuffer: pb,
      formatDescriptionOut: &format) == noErr, let format = format else { return nil }
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 30),
      presentationTimeStamp: CMTime(value: CMTimeValue(index), timescale: 30),
      decodeTimeStamp: .invalid)
    var sample: CMSampleBuffer?
    guard CMSampleBufferCreateReadyWithImageBuffer(
      allocator: kCFAllocatorDefault, imageBuffer: pb, formatDescription: format,
      sampleTiming: &timing, sampleBufferOut: &sample) == noErr else { return nil }
    return sample
  }

  /// The RGB of the centre pixel of `image`, drawn in device RGB (the colour
  /// space PhotoHandler encodes in).
  static func centrePixel(_ image: CGImage) -> (Int, Int, Int)? {
    let w = image.width, h = image.height
    var data = [UInt8](repeating: 0, count: w * h * 4)
    let drawn: Bool = data.withUnsafeMutableBytes { raw in
      guard let ctx = CGContext(
        data: raw.baseAddress, width: w, height: h, bitsPerComponent: 8,
        bytesPerRow: w * 4, space: CGColorSpaceCreateDeviceRGB(),
        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return false }
      ctx.draw(image, in: CGRect(x: 0, y: 0, width: w, height: h))
      return true
    }
    guard drawn else { return nil }
    let i = ((h / 2) * w + w / 2) * 4
    return (Int(data[i]), Int(data[i + 1]), Int(data[i + 2]))
  }
}

/// ImageFormatGroup -> AVCaptureVideoDataOutput pixel format.
class PixelFormatSelectionTests: XCTestCase {

  func testYuv420SelectsNV12VideoRange() {
    XCTAssertEqual(CameraSession.pixelFormat(forImageFormatGroup: "yuv420"),
                   kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
    XCTAssertEqual(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 875704438,
                   "the format.raw Dart reports for yuv420 frames")
  }

  func testYuv420FullRangeSelectsNV12FullRange() {
    XCTAssertEqual(CameraSession.pixelFormat(forImageFormatGroup: "yuv420", fullRange: true),
                   kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
    XCTAssertEqual(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, 875704422,
                   "the format.raw Dart reports for full range yuv420 frames")
    XCTAssertEqual(CameraSession.pixelFormat(forImageFormatGroup: "yuv420", fullRange: false),
                   kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
  }

  func testFullRangeOnlyAffectsYuv420() {
    for name in ["bgra8888", "jpeg", "unknown", nil] as [String?] {
      XCTAssertEqual(CameraSession.pixelFormat(forImageFormatGroup: name, fullRange: true),
                     kCVPixelFormatType_32BGRA, "\(String(describing: name))")
    }
  }

  func testEveryOtherGroupSelectsBGRA() {
    // Every other Dart ImageFormatGroup name, plus no value and near misses.
    let others: [String?] = ["bgra8888", "jpeg", "nv21", "unknown", nil, "",
                             "YUV420", "yuv420 ", "nv12", "420v"]
    for name in others {
      XCTAssertEqual(CameraSession.pixelFormat(forImageFormatGroup: name),
                     kCVPixelFormatType_32BGRA, "\(String(describing: name))")
    }
  }
}

/// ImageStreamFFI.writeFrame: the shared buffer Dart reads (see
/// lib/src/image_stream_ffi.dart).
class ImageStreamFFINV12Tests: XCTestCase {

  struct Header: Equatable {
    var sequence: Int64, width: Int32, height: Int32, bytesPerRow: Int32
    var format: Int32, ready: Int32, plane1BytesPerRow: Int32
  }

  func header(_ p: UnsafeMutableRawPointer) -> Header {
    Header(sequence: p.load(fromByteOffset: 0, as: Int64.self),
           width: p.load(fromByteOffset: 8, as: Int32.self),
           height: p.load(fromByteOffset: 12, as: Int32.self),
           bytesPerRow: p.load(fromByteOffset: 16, as: Int32.self),
           format: p.load(fromByteOffset: 20, as: Int32.self),
           ready: p.load(fromByteOffset: 24, as: Int32.self),
           plane1BytesPerRow: p.load(fromByteOffset: 28, as: Int32.self))
  }

  func payload(_ p: UnsafeMutableRawPointer, offset: Int, count: Int) -> [UInt8] {
    Array(UnsafeRawBufferPointer(start: p + ImageStreamFFI.headerSize + offset, count: count))
  }

  /// (width, height, row alignment, IOSurface-backed)
  let nv12Cases: [(Int, Int, Int, Bool)] = [
    (2, 2, 0, false), (3, 3, 0, false), (5, 4, 0, false), (4, 5, 0, false),
    (3, 3, 64, false), (5, 4, 64, false), (33, 17, 64, false), (7, 1, 16, false),
    (1, 7, 16, false), (640, 480, 0, false), (641, 481, 64, false),
    (64, 48, 0, true), (33, 17, 0, true), (1280, 720, 0, true), (1920, 1080, 0, true),
  ]

  func testWriteFrameNV12CopiesHeaderAndBothPlanes() throws {
    for (w, h, alignment, ioSurface) in nv12Cases {
      let label = "\(w)x\(h) align \(alignment) ioSurface \(ioSurface)"
      let pb = try XCTUnwrap(TestPixelBuffers.make(
        width: w, height: h, format: TestPixelBuffers.nv12,
        alignment: alignment, ioSurface: ioSurface), label)
      TestPixelBuffers.fillPattern(pb)
      XCTAssertEqual(CVPixelBufferGetPlaneCount(pb), 2, label)
      XCTAssertEqual(CVPixelBufferGetWidthOfPlane(pb, 1), (w + 1) / 2, label)
      XCTAssertEqual(CVPixelBufferGetHeightOfPlane(pb, 1), (h + 1) / 2, label)
      let yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0)
      let cStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1)
      XCTAssertGreaterThanOrEqual(yStride, w, label)
      XCTAssertGreaterThanOrEqual(cStride, 2 * ((w + 1) / 2), label)
      let y = TestPixelBuffers.bytes(pb, 0)
      let cbcr = TestPixelBuffers.bytes(pb, 1)
      XCTAssertEqual(y.count, yStride * h, label)
      XCTAssertEqual(cbcr.count, cStride * ((h + 1) / 2), label)

      let ffi = ImageStreamFFI()
      ffi.writeFrame(pixelBuffer: pb, cameraId: 3)
      let p = try XCTUnwrap(ffi.getBufferPointer(), label)
      XCTAssertEqual(header(p), Header(
        sequence: 1, width: Int32(w), height: Int32(h), bytesPerRow: Int32(yStride),
        format: ImageStreamFFI.formatNV12, ready: 1, plane1BytesPerRow: Int32(cStride)),
        label)
      XCTAssertEqual(ImageStreamFFI.formatNV12, 2)
      XCTAssertEqual(payload(p, offset: 0, count: y.count), y, "Y plane, \(label)")
      XCTAssertEqual(payload(p, offset: y.count, count: cbcr.count), cbcr,
                     "CbCr plane right after Y, \(label)")
      XCTAssertEqual(ffi.allocatedByteCount,
                     ImageStreamFFI.headerSize + y.count + cbcr.count, label)

      // The next frame goes to the other buffer with the next sequence.
      ffi.writeFrame(pixelBuffer: pb, cameraId: 3)
      let p2 = try XCTUnwrap(ffi.getBufferPointer(), label)
      XCTAssertNotEqual(p2, p, "front and back buffers swap, \(label)")
      XCTAssertEqual(header(p2).sequence, 2, label)
      XCTAssertEqual(payload(p2, offset: y.count, count: cbcr.count), cbcr, label)
    }
  }

  func testWriteFrameBGRA() throws {
    for (w, h, alignment) in [(1, 1, 0), (3, 3, 0), (5, 4, 64), (641, 481, 64), (1920, 1080, 0)] {
      let label = "\(w)x\(h) align \(alignment)"
      let pb = try XCTUnwrap(TestPixelBuffers.make(
        width: w, height: h, format: kCVPixelFormatType_32BGRA, alignment: alignment), label)
      TestPixelBuffers.fillPattern(pb)
      let stride = CVPixelBufferGetBytesPerRow(pb)
      let pixels = TestPixelBuffers.bytes(pb, -1)

      let ffi = ImageStreamFFI()
      ffi.writeFrame(pixelBuffer: pb, cameraId: 1)
      let p = try XCTUnwrap(ffi.getBufferPointer(), label)
      XCTAssertEqual(header(p), Header(
        sequence: 1, width: Int32(w), height: Int32(h), bytesPerRow: Int32(stride),
        format: ImageStreamFFI.formatBGRA, ready: 1, plane1BytesPerRow: 0), label)
      XCTAssertEqual(payload(p, offset: 0, count: pixels.count), pixels, label)
      XCTAssertEqual(ffi.allocatedByteCount, ImageStreamFFI.headerSize + pixels.count, label)
    }
  }

  func testSwitchingFormatsRewritesEveryHeaderField() throws {
    let nv12 = try XCTUnwrap(TestPixelBuffers.make(
      width: 64, height: 48, format: TestPixelBuffers.nv12, alignment: 64))
    let bgra = try XCTUnwrap(TestPixelBuffers.make(
      width: 32, height: 24, format: kCVPixelFormatType_32BGRA))
    TestPixelBuffers.fillPattern(nv12)
    TestPixelBuffers.fillPattern(bgra)
    let ffi = ImageStreamFFI()
    // Both back buffers hold an NV12 frame first, so a stale field would show.
    ffi.writeFrame(pixelBuffer: nv12, cameraId: 1)
    ffi.writeFrame(pixelBuffer: nv12, cameraId: 1)
    ffi.writeFrame(pixelBuffer: bgra, cameraId: 1)
    var p = try XCTUnwrap(ffi.getBufferPointer())
    XCTAssertEqual(header(p), Header(
      sequence: 3, width: 32, height: 24,
      bytesPerRow: Int32(CVPixelBufferGetBytesPerRow(bgra)),
      format: ImageStreamFFI.formatBGRA, ready: 1, plane1BytesPerRow: 0))
    XCTAssertEqual(payload(p, offset: 0, count: CVPixelBufferGetBytesPerRow(bgra) * 24),
                   TestPixelBuffers.bytes(bgra, -1))

    ffi.writeFrame(pixelBuffer: nv12, cameraId: 1)
    p = try XCTUnwrap(ffi.getBufferPointer())
    let y = TestPixelBuffers.bytes(nv12, 0)
    XCTAssertEqual(header(p).format, ImageStreamFFI.formatNV12)
    XCTAssertEqual(header(p).sequence, 4)
    XCTAssertEqual(header(p).plane1BytesPerRow,
                   Int32(CVPixelBufferGetBytesPerRowOfPlane(nv12, 1)))
    XCTAssertEqual(payload(p, offset: y.count, count: TestPixelBuffers.bytes(nv12, 1).count),
                   TestPixelBuffers.bytes(nv12, 1))
  }

  func testOtherPlanarFormatsAreNotWritten() throws {
    // Three-plane 4:2:0 is not what yuv420 selects, so it must not be written
    // with an NV12 label.
    let format = kCVPixelFormatType_420YpCbCr8Planar
    let pb = try XCTUnwrap(TestPixelBuffers.make(width: 16, height: 16, format: format))
    let ffi = ImageStreamFFI()
    ffi.writeFrame(pixelBuffer: pb, cameraId: 1)
    XCTAssertNil(ffi.getBufferPointer())
    XCTAssertEqual(ffi.allocatedByteCount, 0)
  }

  func testWriteFrameFullRangeNV12IsLabelledFullRange() throws {
    // CameraDesktopYuvRange.full: the same layout as NV12, format code 3.
    for (w, h, alignment, ioSurface) in nv12Cases {
      let label = "\(w)x\(h) align \(alignment) ioSurface \(ioSurface)"
      let pb = try XCTUnwrap(TestPixelBuffers.make(
        width: w, height: h, format: kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
        alignment: alignment, ioSurface: ioSurface), label)
      TestPixelBuffers.fillPattern(pb)
      let yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0)
      let cStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1)
      let y = TestPixelBuffers.bytes(pb, 0)
      let cbcr = TestPixelBuffers.bytes(pb, 1)

      let ffi = ImageStreamFFI()
      ffi.writeFrame(pixelBuffer: pb, cameraId: 3)
      let p = try XCTUnwrap(ffi.getBufferPointer(), label)
      XCTAssertEqual(header(p), Header(
        sequence: 1, width: Int32(w), height: Int32(h), bytesPerRow: Int32(yStride),
        format: ImageStreamFFI.formatNV12FullRange, ready: 1,
        plane1BytesPerRow: Int32(cStride)), label)
      XCTAssertEqual(ImageStreamFFI.formatNV12FullRange, 3)
      XCTAssertEqual(payload(p, offset: 0, count: y.count), y, "Y plane, \(label)")
      XCTAssertEqual(payload(p, offset: y.count, count: cbcr.count), cbcr,
                     "CbCr plane right after Y, \(label)")
    }
  }
}

/// takePicture with yuv420 capture: CameraSession keeps the latest NV12 frame
/// (video or full range) and PhotoHandler encodes it.
class PhotoHandlerNV12Tests: XCTestCase {

  /// (r, g, b) test colours, away from the gamut edges.
  let colours: [(Double, Double, Double)] = [
    (200, 60, 40), (40, 160, 70), (50, 80, 200), (128, 128, 128), (235, 235, 235),
  ]

  func decode(_ path: String) throws -> CGImage {
    let url = URL(fileURLWithPath: path)
    let source = try XCTUnwrap(CGImageSourceCreateWithURL(url as CFURL, nil))
    XCTAssertEqual(CGImageSourceGetType(source) as String?, "public.jpeg")
    return try XCTUnwrap(CGImageSourceCreateImageAtIndex(source, 0, nil))
  }

  func assertClose(_ got: (Int, Int, Int)?, _ want: (Double, Double, Double),
                   tolerance: Int, _ label: String) {
    guard let got = got else { return XCTFail("no pixel, \(label)") }
    let diffs = [abs(got.0 - Int(want.0)), abs(got.1 - Int(want.1)), abs(got.2 - Int(want.2))]
    XCTAssertLessThanOrEqual(diffs.max()!, tolerance,
                             "got \(got) want \(want), \(label)")
  }

  func testNV12PictureIsAJpegOfTheRightSizeAndColour() throws {
    for format in TestPixelBuffers.nv12Formats {
      for (w, h) in [(64, 48), (33, 17), (640, 480), (1280, 720)] {
        for colour in colours {
          let label = "\(TestPixelBuffers.name(format)) \(w)x\(h) colour \(colour)"
          let pb = try XCTUnwrap(TestPixelBuffers.make(
            width: w, height: h, format: format, ioSurface: true), label)
          TestPixelBuffers.fillNV12(pb, colour: colour)

          let path = NSTemporaryDirectory() + "camera_desktop_nv12_test_\(w)x\(h).jpg"
          defer { try? FileManager.default.removeItem(atPath: path) }
          XCTAssertTrue(PhotoHandler.takePicture(from: pb, outputPath: path), label)
          let data = try Data(contentsOf: URL(fileURLWithPath: path))
          XCTAssertEqual(Array(data.prefix(2)), [0xFF, 0xD8], "JPEG SOI, \(label)")
          let image = try decode(path)
          XCTAssertEqual(image.width, w, label)
          XCTAssertEqual(image.height, h, label)
          assertClose(TestPixelBuffers.centrePixel(image), colour, tolerance: 30, label)
        }
      }
    }
  }

  func testNV12AndBGRAPicturesOfTheSameColourMatch() throws {
    for format in TestPixelBuffers.nv12Formats {
      for colour in colours {
        let label = "\(TestPixelBuffers.name(format)) colour \(colour)"
        let nv12 = try XCTUnwrap(TestPixelBuffers.make(
          width: 64, height: 48, format: format, ioSurface: true))
        TestPixelBuffers.fillNV12(nv12, colour: colour)
        let bgra = try XCTUnwrap(TestPixelBuffers.make(
          width: 64, height: 48, format: kCVPixelFormatType_32BGRA, ioSurface: true))
        TestPixelBuffers.fillBGRA(bgra, r: UInt8(colour.0), g: UInt8(colour.1), b: UInt8(colour.2))

        let nv12Path = NSTemporaryDirectory() + "camera_desktop_nv12_cmp.jpg"
        let bgraPath = NSTemporaryDirectory() + "camera_desktop_bgra_cmp.jpg"
        defer {
          try? FileManager.default.removeItem(atPath: nv12Path)
          try? FileManager.default.removeItem(atPath: bgraPath)
        }
        XCTAssertTrue(PhotoHandler.takePicture(from: nv12, outputPath: nv12Path), label)
        XCTAssertTrue(PhotoHandler.takePicture(from: bgra, outputPath: bgraPath), label)
        let a = try XCTUnwrap(TestPixelBuffers.centrePixel(try decode(nv12Path)), label)
        let b = try XCTUnwrap(TestPixelBuffers.centrePixel(try decode(bgraPath)), label)
        assertClose(a, (Double(b.0), Double(b.1), Double(b.2)), tolerance: 24,
                    "NV12 vs BGRA, \(label)")
      }
    }
  }

  /// A full range picture matches the video range picture of the same colour
  /// closely. Decoding one range as the other moves dark and bright tones by
  /// 13 or more levels, which the BGRA comparison's tolerance would miss.
  func testFullAndVideoRangePicturesOfTheSameColourMatch() throws {
    let greys: [(Double, Double, Double)] = [(20, 20, 20), (40, 40, 40), (216, 216, 216),
                                             (235, 235, 235)]
    for colour in colours + greys {
      let label = "colour \(colour)"
      var pixels: [(Int, Int, Int)] = []
      for format in TestPixelBuffers.nv12Formats {
        let pb = try XCTUnwrap(TestPixelBuffers.make(
          width: 64, height: 48, format: format, ioSurface: true), label)
        TestPixelBuffers.fillNV12(pb, colour: colour)
        let path = NSTemporaryDirectory()
          + "camera_desktop_\(TestPixelBuffers.name(format))_range_cmp.jpg"
        defer { try? FileManager.default.removeItem(atPath: path) }
        XCTAssertTrue(PhotoHandler.takePicture(from: pb, outputPath: path), label)
        pixels.append(try XCTUnwrap(TestPixelBuffers.centrePixel(try decode(path)), label))
      }
      let video = pixels[0]
      assertClose(pixels[1], (Double(video.0), Double(video.1), Double(video.2)),
                  tolerance: 4, "420f vs 420v, \(label)")
    }
  }
}

/// Video recording with yuv420 capture: RecordHandler gets NV12 sample buffers.
class RecordHandlerNV12Tests: XCTestCase {

  func record(format: OSType, width: Int, height: Int, frames: Int,
              colour: (Double, Double, Double)) throws -> (String, Int) {
    let handler = RecordHandler()
    let path = try handler.startRecording(
      width: width, height: height, targetFps: 30, targetBitrate: 0,
      audioBitrate: 0, enableAudio: false)
    XCTAssertTrue(handler.isRecording)
    for i in 0..<frames {
      let pb = try XCTUnwrap(TestPixelBuffers.make(
        width: width, height: height, format: format, ioSurface: true))
      if TestPixelBuffers.nv12Formats.contains(format) {
        TestPixelBuffers.fillNV12(pb, colour: colour)
      } else {
        TestPixelBuffers.fillBGRA(pb, r: UInt8(colour.0), g: UInt8(colour.1), b: UInt8(colour.2))
      }
      handler.appendVideoBuffer(try XCTUnwrap(TestPixelBuffers.sampleBuffer(pb, index: i)))
      // Camera pacing: the writer input expects real-time data.
      Thread.sleep(forTimeInterval: 1.0 / 30.0)
    }
    let done = expectation(description: "finishWriting")
    var finished: String?
    handler.stopRecording { finished = $0; done.fulfill() }
    wait(for: [done], timeout: 60)
    XCTAssertFalse(handler.isRecording)
    XCTAssertEqual(finished, path, "stopRecording reports the file")

    // Count the frames that reached the file.
    let asset = AVURLAsset(url: URL(fileURLWithPath: path))
    let track = try XCTUnwrap(asset.tracks(withMediaType: .video).first)
    let reader = try AVAssetReader(asset: asset)
    let output = AVAssetReaderTrackOutput(track: track, outputSettings: nil)
    reader.add(output)
    XCTAssertTrue(reader.startReading())
    var count = 0
    while let sample = output.copyNextSampleBuffer() {
      if CMSampleBufferGetNumSamples(sample) > 0 { count += 1 }
    }
    return (path, count)
  }

  func checkMovie(format: OSType, width: Int, height: Int) throws {
    let colour = (200.0, 60.0, 40.0)
    let label = "format \(format) \(width)x\(height)"
    let (path, count) = try record(format: format, width: width, height: height,
                                   frames: 30, colour: colour)
    defer { try? FileManager.default.removeItem(atPath: path) }
    print("[nv12-record] \(label): \(count) of 30 frames in the movie")
    XCTAssertGreaterThan(count, 0, "the movie has video frames, \(label)")

    let asset = AVURLAsset(url: URL(fileURLWithPath: path))
    let track = try XCTUnwrap(asset.tracks(withMediaType: .video).first, label)
    XCTAssertEqual(track.naturalSize, CGSize(width: width, height: height), label)
    let description = try XCTUnwrap(track.formatDescriptions.first, label)
    let codec = CMFormatDescriptionGetMediaSubType(description as! CMFormatDescription)
    XCTAssertEqual(codec, kCMVideoCodecType_H264, label)

    let generator = AVAssetImageGenerator(asset: asset)
    generator.requestedTimeToleranceBefore = .positiveInfinity
    generator.requestedTimeToleranceAfter = .positiveInfinity
    let image = try generator.copyCGImage(at: .zero, actualTime: nil)
    XCTAssertEqual(image.width, width, label)
    XCTAssertEqual(image.height, height, label)
    let px = try XCTUnwrap(TestPixelBuffers.centrePixel(image), label)
    let diffs = [abs(px.0 - 200), abs(px.1 - 60), abs(px.2 - 40)]
    XCTAssertLessThanOrEqual(diffs.max()!, 40, "decoded \(px), \(label)")
  }

  func testNV12Recording640x480() throws {
    try checkMovie(format: TestPixelBuffers.nv12, width: 640, height: 480)
  }

  func testNV12Recording1280x720() throws {
    try checkMovie(format: TestPixelBuffers.nv12, width: 1280, height: 720)
  }

  func testNV12FullRangeRecording640x480() throws {
    try checkMovie(format: TestPixelBuffers.nv12FullRange, width: 640, height: 480)
  }

  func testNV12FullRangeRecording1280x720() throws {
    try checkMovie(format: TestPixelBuffers.nv12FullRange, width: 1280, height: 720)
  }

  func testBGRARecording640x480() throws {
    try checkMovie(format: kCVPixelFormatType_32BGRA, width: 640, height: 480)
  }
}

/// The MethodChannel fallback (no FFI callback registered).
class MethodChannelFallbackNV12Tests: XCTestCase {

  final class RecordingMessenger: NSObject, FlutterBinaryMessenger {
    var onSend: ((String, Data?) -> Void)?
    func send(onChannel channel: String, message: Data?) { onSend?(channel, message) }
    func send(onChannel channel: String, message: Data?, binaryReply callback: FlutterBinaryReply?) {
      onSend?(channel, message)
    }
    func setMessageHandlerOnChannel(_ channel: String,
                                    binaryMessageHandler handler: FlutterBinaryMessageHandler?)
      -> FlutterBinaryMessengerConnection { 0 }
    func cleanUpConnection(_ connection: FlutterBinaryMessengerConnection) {}
  }

  final class NullTextureRegistry: NSObject, FlutterTextureRegistry {
    func register(_ texture: FlutterTexture) -> Int64 { 1 }
    func textureFrameAvailable(_ textureId: Int64) {}
    func unregisterTexture(_ textureId: Int64) {}
  }

  let messenger = RecordingMessenger()
  let registry = NullTextureRegistry()

  /// Sends `pb` through CameraSession's fallback and returns the decoded call.
  func sendThroughFallback(_ pb: CVPixelBuffer) throws -> FlutterMethodCall {
    let channel = FlutterMethodChannel(name: "plugins.flutter.io/camera_desktop",
                                       binaryMessenger: messenger)
    let session = CameraSession(
      cameraId: 9,
      config: .init(deviceId: "test", resolutionPreset: 0, enableAudio: false,
                    targetFps: 30, targetBitrate: 0, audioBitrate: 0),
      textureRegistry: registry, methodChannel: channel)
    let sent = expectation(description: "imageStreamFrame sent")
    var message: Data?
    messenger.onSend = { name, data in
      XCTAssertEqual(name, "plugins.flutter.io/camera_desktop")
      message = data
      sent.fulfill()
    }
    // CameraSession holds the channel weakly and posts with [weak self], so
    // keep both alive until the main-queue send has run.
    withExtendedLifetime((session, channel)) {
      session.sendFrameOverMethodChannel(
        pb, width: CVPixelBufferGetWidth(pb), height: CVPixelBufferGetHeight(pb))
      wait(for: [sent], timeout: 10)
    }
    return FlutterStandardMethodCodec.sharedInstance().decodeMethodCall(try XCTUnwrap(message))
  }

  func testNV12FrameSendsFormatCodeAndTwoPlanes() throws {
    // Full range frames carry their own format code (875704422, '420f').
    for (format, code) in [(TestPixelBuffers.nv12, 875704438),
                           (TestPixelBuffers.nv12FullRange, 875704422)] {
      for (w, h, alignment) in [(5, 4, 0), (33, 17, 64), (640, 480, 0)] {
        let label = "\(TestPixelBuffers.name(format)) \(w)x\(h) align \(alignment)"
        let pb = try XCTUnwrap(TestPixelBuffers.make(
          width: w, height: h, format: format, alignment: alignment), label)
        TestPixelBuffers.fillPattern(pb)
        let call = try sendThroughFallback(pb)
        XCTAssertEqual(call.method, "imageStreamFrame", label)
        let args = try XCTUnwrap(call.arguments as? [String: Any], label)
        XCTAssertEqual(args["cameraId"] as? Int, 9, label)
        XCTAssertEqual(args["width"] as? Int, w, label)
        XCTAssertEqual(args["height"] as? Int, h, label)
        XCTAssertEqual(args["formatCode"] as? Int, code, label)
        XCTAssertNil(args["bytes"], label)
        let planes = try XCTUnwrap(args["planes"] as? [[String: Any]], label)
        XCTAssertEqual(planes.count, 2, label)
        let planeSizes = [(w, h), ((w + 1) / 2, (h + 1) / 2)]
        for i in 0..<2 {
          let (pw, ph) = planeSizes[i]
          let plane = planes[i]
          XCTAssertEqual(plane["width"] as? Int, pw, "plane \(i), \(label)")
          XCTAssertEqual(plane["height"] as? Int, ph, "plane \(i), \(label)")
          XCTAssertEqual(plane["bytesPerRow"] as? Int,
                         CVPixelBufferGetBytesPerRowOfPlane(pb, i), "plane \(i), \(label)")
          let bytes = try XCTUnwrap(plane["bytes"] as? FlutterStandardTypedData, label)
          XCTAssertEqual(Array(bytes.data), TestPixelBuffers.bytes(pb, i),
                         "plane \(i) byte for byte, \(label)")
        }
      }
    }
  }

  func testBGRAFrameSendsOnePackedPlane() throws {
    let pb = try XCTUnwrap(TestPixelBuffers.make(
      width: 5, height: 4, format: kCVPixelFormatType_32BGRA, alignment: 64))
    TestPixelBuffers.fillPattern(pb)
    let call = try sendThroughFallback(pb)
    let args = try XCTUnwrap(call.arguments as? [String: Any])
    XCTAssertEqual(args["width"] as? Int, 5)
    XCTAssertEqual(args["height"] as? Int, 4)
    XCTAssertNil(args["planes"])
    XCTAssertNil(args["formatCode"])
    XCTAssertEqual(args["bytesPerRow"] as? Int, CVPixelBufferGetBytesPerRow(pb))
    let bytes = try XCTUnwrap(args["bytes"] as? FlutterStandardTypedData)
    XCTAssertEqual(Array(bytes.data), TestPixelBuffers.bytes(pb, -1))
  }
}

/// The preview: CameraTexture hands NV12 buffers to Flutter's macOS engine,
/// whose FlutterExternalTexture accepts 420v and 420f (as BT.601 limited and
/// full range) and maps plane 0 as R8Unorm and
/// plane 1 as RG8Unorm through a CVMetalTextureCache
/// (engine/src/flutter/shell/platform/darwin/macos/framework/Source/
/// FlutterExternalTexture.mm). This repeats those calls.
class CameraTextureNV12Tests: XCTestCase {

  func testCopyPixelBufferReturnsTheNV12FrameUnchanged() throws {
    for format in TestPixelBuffers.nv12Formats {
      let texture = CameraTexture()
      XCTAssertNil(texture.copyPixelBuffer())
      let pb = try XCTUnwrap(TestPixelBuffers.make(
        width: 64, height: 48, format: format, ioSurface: true))
      texture.update(buffer: pb)
      let copied = try XCTUnwrap(texture.copyPixelBuffer()).takeRetainedValue()
      XCTAssertTrue(copied === pb)
      XCTAssertEqual(CVPixelBufferGetPixelFormatType(copied), format)
    }
  }

  func testNV12FramesMapToMetalTexturesLikeFlutterExternalTexture() throws {
    guard let device = MTLCreateSystemDefaultDevice() else {
      throw XCTSkip("No Metal device on this machine")
    }
    var cacheOut: CVMetalTextureCache?
    XCTAssertEqual(CVMetalTextureCacheCreate(kCFAllocatorDefault, nil, device, nil, &cacheOut),
                   kCVReturnSuccess)
    let cache = try XCTUnwrap(cacheOut)
    let queue = try XCTUnwrap(device.makeCommandQueue())

      for format in TestPixelBuffers.nv12Formats {
      for (w, h) in [(64, 48), (33, 17), (640, 480), (1920, 1080)] {
        let label = "\(TestPixelBuffers.name(format)) \(w)x\(h)"
        let pb = try XCTUnwrap(TestPixelBuffers.make(
          width: w, height: h, format: format, ioSurface: true), label)
        TestPixelBuffers.fillNV12(pb, y: 81, cb: 90, cr: 240)
        let texture = CameraTexture()
        texture.update(buffer: pb)
        let frame = try XCTUnwrap(texture.copyPixelBuffer(), label).takeRetainedValue()

        for (plane, format, value) in [(0, MTLPixelFormat.r8Unorm, [UInt8(81)]),
                                       (1, MTLPixelFormat.rg8Unorm, [UInt8(90), UInt8(240)])] {
          let pw = CVPixelBufferGetWidthOfPlane(frame, plane)
          let ph = CVPixelBufferGetHeightOfPlane(frame, plane)
          var cvTexture: CVMetalTexture?
          XCTAssertEqual(CVMetalTextureCacheCreateTextureFromImage(
            kCFAllocatorDefault, cache, frame, nil, format, pw, ph, plane, &cvTexture),
            kCVReturnSuccess, "plane \(plane), \(label)")
          let mtl = try XCTUnwrap(CVMetalTextureGetTexture(try XCTUnwrap(cvTexture)),
                                  "plane \(plane), \(label)")
          XCTAssertEqual(mtl.width, plane == 0 ? w : (w + 1) / 2, label)
          XCTAssertEqual(mtl.height, plane == 0 ? h : (h + 1) / 2, label)
          XCTAssertEqual(mtl.pixelFormat, format, label)
          // Read the texture back on the GPU, the way the engine samples it.
          let texels = try gpuReadback(mtl, device: device, queue: queue,
                                       bytesPerTexel: value.count)
          var bad = 0
          for t in stride(from: 0, to: texels.count, by: value.count)
            where Array(texels[t..<t + value.count]) != value { bad += 1 }
          XCTAssertEqual(bad, 0, "plane \(plane) texels not \(value) (first \(Array(texels.prefix(4)))), "
                         + "\(label), \(device.name)")
        }
      }
      }
  }

  /// Every texel of `texture`, copied out with a blit (row padding dropped).
  func gpuReadback(_ texture: MTLTexture, device: MTLDevice, queue: MTLCommandQueue,
                   bytesPerTexel: Int) throws -> [UInt8] {
    let rowBytes = (texture.width * bytesPerTexel + 255) / 256 * 256
    let buffer = try XCTUnwrap(device.makeBuffer(length: rowBytes * texture.height,
                                                 options: .storageModeShared))
    let commands = try XCTUnwrap(queue.makeCommandBuffer())
    let blit = try XCTUnwrap(commands.makeBlitCommandEncoder())
    blit.copy(from: texture, sourceSlice: 0, sourceLevel: 0,
              sourceOrigin: MTLOrigin(x: 0, y: 0, z: 0),
              sourceSize: MTLSize(width: texture.width, height: texture.height, depth: 1),
              to: buffer, destinationOffset: 0, destinationBytesPerRow: rowBytes,
              destinationBytesPerImage: rowBytes * texture.height)
    blit.endEncoding()
    commands.commit()
    commands.waitUntilCompleted()
    XCTAssertNil(commands.error)
    let raw = buffer.contents().assumingMemoryBound(to: UInt8.self)
    var out: [UInt8] = []
    out.reserveCapacity(texture.width * texture.height * bytesPerTexel)
    for row in 0..<texture.height {
      out.append(contentsOf: UnsafeBufferPointer(start: raw + row * rowBytes,
                                                 count: texture.width * bytesPerTexel))
    }
    return out
  }
}

/// MediaSettings.fps: the rate set for a request, given the active format's
/// supported ranges (CameraSession.supportedFrameRate).
class FrameRateSelectionTests: XCTestCase {
  /// A USB camera's single rates: 60, 30, 25, 23, 20, 15 and 10 fps.
  let singleRates: [(min: Double, max: Double)] =
    [60, 30, 25, 23, 20, 15, 10].map { ($0, $0) }

  /// A built-in camera's continuous range.
  let range15to30: [(min: Double, max: Double)] = [(15, 30)]

  func rate(_ requested: Double, _ ranges: [(min: Double, max: Double)]) -> Double? {
    CameraSession.supportedFrameRate(requested, in: ranges)?.rate
  }

  func testSupportedRatesAreUsedAsRequested() {
    XCTAssertEqual(rate(60, singleRates), 60)
    XCTAssertEqual(rate(25, singleRates), 25)
    XCTAssertEqual(rate(15, range15to30), 15)
    XCTAssertEqual(rate(24, range15to30), 24)
    XCTAssertEqual(rate(30, range15to30), 30)
  }

  func testUnsupportedRatesFallBackToTheHighestRateBelow() {
    XCTAssertEqual(rate(50, singleRates), 30)
    XCTAssertEqual(rate(120, singleRates), 60)
    XCTAssertEqual(rate(60, range15to30), 30)
  }

  func testRatesBelowEveryRangeUseTheLowest() {
    XCTAssertEqual(rate(5, singleRates), 10)
    XCTAssertEqual(rate(1, range15to30), 15)
  }

  func testRatesWithinRoundingOfARangeEndUseThatEnd() {
    // 29.97 fps formats, and USB cameras reporting 60.00024
    XCTAssertEqual(rate(30, [(1, 29.97)]), 29.97)
    XCTAssertEqual(rate(60, [(60.00024, 60.00024)]), 60.00024)
  }

  func testTheRangeIndexIsReturned() {
    XCTAssertEqual(CameraSession.supportedFrameRate(23, in: singleRates)?.range, 3)
    XCTAssertEqual(CameraSession.supportedFrameRate(50, in: singleRates)?.range, 1)
  }

  func testNoRangesGiveNoRate() {
    XCTAssertNil(CameraSession.supportedFrameRate(30, in: []))
  }
}

/// CameraDesktopSettings.fixedFrameRate: whether a camera is reported as
/// holding its rate (CameraSession.holdsFrameRate).
class FixedFrameRateTests: XCTestCase {
  let thirtyFps = CMTime(value: 1, timescale: 30)
  let fifteenFps = CMTime(value: 1, timescale: 15)

  func testEqualLimitsHoldTheRate() {
    XCTAssertTrue(CameraSession.holdsFrameRate(
      isExternal: false, minFrameDuration: thirtyFps, maxFrameDuration: thirtyFps))
    // The same duration with another timescale (as cameras report rates).
    XCTAssertTrue(CameraSession.holdsFrameRate(
      isExternal: false, minFrameDuration: thirtyFps,
      maxFrameDuration: CMTime(value: 1000, timescale: 30000)))
  }

  func testARangeDoesNotHoldTheRate() {
    XCTAssertFalse(CameraSession.holdsFrameRate(
      isExternal: false, minFrameDuration: thirtyFps, maxFrameDuration: fifteenFps))
  }

  /// A USB camera's own auto exposure can still slow it down.
  func testExternalCamerasAreNotReportedAsHeld() {
    XCTAssertFalse(CameraSession.holdsFrameRate(
      isExternal: true, minFrameDuration: thirtyFps, maxFrameDuration: thirtyFps))
  }

  func testInvalidDurationsAreNotHeld() {
    XCTAssertFalse(CameraSession.holdsFrameRate(
      isExternal: false, minFrameDuration: .invalid, maxFrameDuration: .invalid))
  }
}

/// CameraDesktopSettings.captureFormat: choosing a camera's format
/// (CaptureFormatChooser).
class CaptureFormatChooserTests: XCTestCase {
  typealias C = CaptureFormatChooser.Candidate
  typealias R = CaptureFormatChooser.Request

  /// A camera's formats, in its own order: two encodings at 1920x1080 (the
  /// first without 60 fps), both NV12 ranges at 1280x720, and a format
  /// without a common name.
  let formats: [C] = [
    C(width: 1920, height: 1080, rawEncoding: "yuvs", frameRateRanges: [(30, 30), (15, 15)]),
    C(width: 1920, height: 1080, rawEncoding: "420v", frameRateRanges: [(60, 60), (30, 30)]),
    C(width: 1280, height: 720, rawEncoding: "420v", frameRateRanges: [(15, 30)]),
    C(width: 1280, height: 720, rawEncoding: "420f", frameRateRanges: [(15, 30)]),
    C(width: 640, height: 480, rawEncoding: "abcd", frameRateRanges: [(30, 30)]),
  ]

  func choose(_ request: R, frameRate: Double? = nil) -> Int? {
    CaptureFormatChooser.requestedFormat(formats, request, frameRate: frameRate)
  }

  func testOnlyTheExactSizeMatches() {
    XCTAssertNil(choose(R(width: 1920, height: 1088)))
    XCTAssertNil(choose(R(width: 1080, height: 1920)))
    XCTAssertNil(choose(R(width: 320, height: 240)))
    XCTAssertEqual(choose(R(width: 640, height: 480)), 4)
  }

  func testTiesGoToTheFirstThatReachesTheRateElseTheFirst() {
    XCTAssertEqual(choose(R(width: 1920, height: 1080)), 0)
    XCTAssertEqual(choose(R(width: 1920, height: 1080), frameRate: 30), 0)
    XCTAssertEqual(choose(R(width: 1920, height: 1080), frameRate: 60), 1)
    // Within 0.01, as cameras report 60.00024 and the like.
    XCTAssertEqual(choose(R(width: 1920, height: 1080), frameRate: 59.995), 1)
    // None reaches it: the first.
    XCTAssertEqual(choose(R(width: 1920, height: 1080), frameRate: 120), 0)
  }

  func testACommonEncodingMatchesEveryRawCodeForIt() {
    XCTAssertEqual(choose(R(width: 1920, height: 1080, encoding: "nv12")), 1)
    XCTAssertEqual(choose(R(width: 1920, height: 1080, encoding: "yuy2")), 0)
    XCTAssertNil(choose(R(width: 1920, height: 1080, encoding: "mjpeg")))
    // 420v and 420f are both nv12: the first in the camera's order.
    XCTAssertEqual(choose(R(width: 1280, height: 720, encoding: "nv12")), 2)
  }

  func testARawEncodingMatchesExactlyAndWinsOverTheCommonName() {
    XCTAssertEqual(choose(R(width: 1280, height: 720, rawEncoding: "420f")), 3)
    XCTAssertEqual(choose(R(width: 1280, height: 720, encoding: "nv12",
                            rawEncoding: "420f")), 3)
    XCTAssertEqual(choose(R(width: 640, height: 480, rawEncoding: "abcd")), 4)
    XCTAssertNil(choose(R(width: 1280, height: 720, encoding: "nv12",
                          rawEncoding: "yuvs")))
  }

  func testCommonEncodingNames() {
    let expected: [String: String?] = [
      "420v": "nv12", "420f": "nv12", "yuvs": "yuy2", "2vuy": "uyvy",
      "dmb1": "mjpeg", "jpeg": "mjpeg", "BGRA": nil, "abcd": nil,
    ]
    for (raw, name) in expected {
      XCTAssertEqual(CaptureFormatChooser.encoding(ofRaw: raw), name, raw)
    }
  }

  func testFourCC() {
    XCTAssertEqual(CaptureFormatChooser.fourCC(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange), "420v")
    XCTAssertEqual(CaptureFormatChooser.fourCC(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange), "420f")
    XCTAssertEqual(CaptureFormatChooser.fourCC(kCVPixelFormatType_422YpCbCr8_yuvs), "yuvs")
    XCTAssertEqual(CaptureFormatChooser.fourCC(kCVPixelFormatType_422YpCbCr8), "2vuy")
  }

  func testRequestsFromDart() {
    let full = R(map: ["width": 1280, "height": 720, "encoding": "nv12",
                       "rawEncoding": "420f", "frameRate": 29.97])
    XCTAssertEqual(full, R(width: 1280, height: 720, encoding: "nv12",
                           rawEncoding: "420f", frameRate: 29.97))
    XCTAssertEqual(R(map: ["width": 640, "height": 480]), R(width: 640, height: 480))
    // A whole-number rate arrives as an Int.
    XCTAssertEqual(R(map: ["width": 640, "height": 480, "frameRate": 30])?.frameRate, 30)
    XCTAssertNil(R(map: ["width": 640]))
    XCTAssertNil(R(map: ["width": 0, "height": 480]))
    XCTAssertNil(R(map: ["width": "640", "height": 480]))
  }

  func testListedFormatsAsDartReadsThem() {
    let nv12 = CaptureFormatChooser.map(formats[1])
    XCTAssertEqual(nv12["width"] as? Int, 1920)
    XCTAssertEqual(nv12["height"] as? Int, 1080)
    XCTAssertEqual(nv12["rawEncoding"] as? String, "420v")
    XCTAssertEqual(nv12["encoding"] as? String, "nv12")
    let ranges = nv12["frameRateRanges"] as? [[String: Double]]
    XCTAssertEqual(ranges ?? [], [["min": 60, "max": 60], ["min": 30, "max": 30]])
    // No common name: no encoding key.
    XCTAssertNil(CaptureFormatChooser.map(formats[4])["encoding"])
  }
}

/// ResolutionPreset: the format each preset selects
/// (CaptureFormatChooser.presetFormat), by the rule Linux and Windows share.
/// test/native/capture_format_chooser_test.cc checks capture_format::PresetMode
/// on the same cameras.
class PresetFormatTests: XCTestCase {
  typealias C = CaptureFormatChooser.Candidate

  func c(_ width: Int32, _ height: Int32, _ maxRate: Double,
         _ raw: String = "420v") -> C {
    C(width: width, height: height, rawEncoding: raw,
      frameRateRanges: [(min: 1, max: maxRate)])
  }

  func choose(_ formats: [C], _ preset: Int, frameRate: Double? = nil) -> Int? {
    CaptureFormatChooser.presetFormat(formats, preset: preset, frameRate: frameRate)
  }

  /// A 4K camera, in its own order: a slow 12 MP format, a portrait format,
  /// a 4:3 format between 1080p and 2160p, and 1080p twice (the second
  /// faster).
  lazy var fourK: [C] = [
    c(3840, 2160, 30),  // 0
    c(1920, 1080, 30),  // 1
    c(1920, 1080, 60, "yuvs"),  // 2
    c(1280, 720, 30),  // 3
    c(1080, 1920, 30),  // 4: portrait
    c(1920, 1440, 30),  // 5
    c(640, 480, 30),  // 6
    c(4000, 3000, 10),  // 7: below 15 fps
    c(320, 240, 30),  // 8
    c(160, 120, 30),  // 9
  ]

  func testPresetHeights() {
    let expected: [Int: Int32] = [0: 240, 1: 480, 2: 720, 3: 1080, 4: 2160]
    for (preset, height) in expected {
      XCTAssertEqual(CaptureFormatChooser.presetMaxHeight(preset), height)
    }
    XCTAssertEqual(CaptureFormatChooser.presetMaxHeight(5), Int32.max)
    XCTAssertEqual(CaptureFormatChooser.presetMaxHeight(99), Int32.max)
  }

  func testEveryPresetOnA4KCamera() {
    XCTAssertEqual(choose(fourK, 0), 8)  // low: 320x240
    XCTAssertEqual(choose(fourK, 1), 6)  // medium: 640x480
    XCTAssertEqual(choose(fourK, 2), 3)  // high: 1280x720
    XCTAssertEqual(choose(fourK, 3), 2)  // veryHigh: 1920x1080 at its 60 fps
    XCTAssertEqual(choose(fourK, 4), 0)  // ultraHigh: 3840x2160
    // max: 4000x3000 is below 15 fps, so 3840x2160 (it was 1920x1080).
    XCTAssertEqual(choose(fourK, 5), 0)
    XCTAssertEqual(choose(fourK, 99), 0)
  }

  func testAFrameRateSelectsAmongFormatsOfTheSize() {
    // The first of the size that supports it...
    XCTAssertEqual(choose(fourK, 3, frameRate: 30), 1)
    XCTAssertEqual(choose(fourK, 3, frameRate: 60), 2)
    // ...else the fastest. The size never changes.
    XCTAssertEqual(choose(fourK, 3, frameRate: 120), 2)
    XCTAssertEqual(choose(fourK, 5, frameRate: 60), 0)
  }

  func testTallerThenWider() {
    XCTAssertEqual(choose([c(1440, 1080, 30), c(1920, 1080, 30)], 3), 1)
    XCTAssertEqual(choose([c(2560, 1080, 30), c(1920, 1440, 30)], 5), 1)
  }

  func testTheFirstAmongEqualFormats() {
    XCTAssertEqual(choose([c(1280, 720, 30), c(1280, 720, 30)], 2), 0)
    XCTAssertEqual(
      choose([c(1280, 720, 15), c(1280, 720, 30), c(1280, 720, 30)], 2), 1)
    // The highest rate of any range counts.
    let ranges = C(width: 1280, height: 720, rawEncoding: "420v",
                   frameRateRanges: [(min: 1, max: 10), (min: 20, max: 30)])
    XCTAssertEqual(choose([c(1280, 720, 15), ranges], 2), 1)
  }

  func testFallBacksWhenNothingFits() {
    // Only slow formats within the height: the biggest of them.
    XCTAssertEqual(choose([c(4000, 3000, 10), c(2000, 1500, 5)], 5), 0)
    XCTAssertEqual(choose([c(640, 480, 30), c(320, 240, 10)], 0), 1)
    // Nothing within the height: the smallest.
    XCTAssertEqual(choose([c(1280, 720, 30), c(640, 480, 30), c(1920, 1080, 30)], 0), 1)
    XCTAssertEqual(choose([c(720, 480, 30), c(640, 480, 30)], 0), 1)
    // A format without rates still counts, at the second step.
    let noRates = C(width: 1280, height: 720, rawEncoding: "420v", frameRateRanges: [])
    XCTAssertEqual(choose([noRates], 2), 0)
    XCTAssertNil(choose([], 5))
  }

  func testOnlyLandscapeFormatsCount() {
    // max would otherwise pick the taller portrait or square format.
    XCTAssertEqual(choose([c(1280, 720, 30), c(720, 1280, 30)], 5), 0)
    XCTAssertEqual(choose([c(1440, 1440, 30), c(1280, 720, 30)], 5), 1)
    XCTAssertEqual(choose([c(1280, 720, 30), c(240, 320, 30)], 0), 0)
    // A camera with no landscape formats: all of them count.
    XCTAssertEqual(choose([c(1080, 1920, 30), c(720, 1280, 30)], 5), 0)
    XCTAssertEqual(choose([c(1080, 1920, 30), c(720, 1280, 30)], 3), 1)
    XCTAssertEqual(choose([c(1080, 1920, 30), c(1440, 1440, 30)], 0), 1)
  }

  /// A camera whose smallest landscape format is 1280x720 (with square and
  /// portrait ones, like a Center Stage camera): low and medium fall back to
  /// 1280x720, as nothing is that short, and max is 1080p.
  func testA1080pCamera() {
    let mac = [c(1920, 1080, 30), c(1280, 720, 30), c(1552, 1552, 30), c(1080, 1920, 30)]
    XCTAssertEqual(choose(mac, 0), 1)
    XCTAssertEqual(choose(mac, 1), 1)
    XCTAssertEqual(choose(mac, 2), 1)
    XCTAssertEqual(choose(mac, 3), 0)
    XCTAssertEqual(choose(mac, 5), 0)
  }
}

/// Mirroring a running camera (`setMirror`) and `CameraDesktopSettings.mirror`,
/// on a real session. Uses the built-in camera only; skipped where there is
/// none (CI) or the test host hasn't been granted camera access.
/// `example/integration_test/mirror_test.dart` checks the same through the
/// plugin on every camera.
class MirrorTests: XCTestCase {

  func builtInCamera() throws -> AVCaptureDevice {
    guard let device = AVCaptureDevice.DiscoverySession(
      deviceTypes: [.builtInWideAngleCamera], mediaType: .video, position: .unspecified
    ).devices.first else {
      throw XCTSkip("No built-in camera")
    }
    guard AVCaptureDevice.authorizationStatus(for: .video) == .authorized else {
      throw XCTSkip("Camera access not granted to the test host")
    }
    return device
  }

  /// Starts [device] at 15 fps, held, and returns the session and its
  /// initialize reply (sent at the first frame).
  func start(_ device: AVCaptureDevice, mirror: Bool = true) throws
    -> (CameraSession, [String: Any]) {
    let channel = FlutterMethodChannel(
      name: "plugins.flutter.io/camera_desktop",
      binaryMessenger: MethodChannelFallbackNV12Tests.RecordingMessenger())
    var config = CameraSession.CameraConfig(
      deviceId: device.uniqueID, resolutionPreset: 2, enableAudio: false,
      targetFps: 30, targetBitrate: 0, audioBitrate: 0)
    config.requestedFps = 15
    let session = CameraSession(
      cameraId: 1, config: config,
      textureRegistry: MethodChannelFallbackNV12Tests.NullTextureRegistry(),
      methodChannel: channel)
    let started = expectation(description: "initialized")
    var reply: Any?
    session.initialize(fixedFrameRate: true, mirror: mirror) {
      reply = $0
      started.fulfill()
    }
    wait(for: [started], timeout: 20)
    addTeardownBlock { withExtendedLifetime(channel) { session.dispose() } }
    return (session, try XCTUnwrap(reply as? [String: Any], "\(String(describing: reply))"))
  }

  func testSetMirrorKeepsTheFormatAndFrameRate() throws {
    let device = try builtInCamera()
    let (session, reply) = try start(device)
    XCTAssertTrue(session.isMirrored, "mirrored by default")
    let format = device.activeFormat
    let minDuration = device.activeVideoMinFrameDuration
    let maxDuration = device.activeVideoMaxFrameDuration
    XCTAssertEqual(minDuration, CMTime(value: 1, timescale: 15))

    for mirrored in [false, true] {
      let applied = expectation(description: "setMirror(\(mirrored))")
      session.setMirror(mirrored: mirrored) { applied.fulfill() }
      wait(for: [applied], timeout: 5)
      // Give a reconfiguration that is still under way time to land.
      RunLoop.current.run(until: Date().addingTimeInterval(1))

      XCTAssertEqual(session.isMirrored, mirrored)
      XCTAssertEqual(device.activeFormat, format)
      XCTAssertEqual(device.activeVideoMinFrameDuration, minDuration)
      XCTAssertEqual(device.activeVideoMaxFrameDuration, maxDuration)
      // What initialize reported (activeCaptureFormat, isFrameRateFixed)
      // still matches what is running.
      XCTAssertEqual(
        CaptureFormatChooser.activeMap(device) as NSDictionary,
        reply["captureFormat"] as? NSDictionary)
      XCTAssertEqual(
        CameraSession.holdsFrameRate(
          isExternal: CameraSession.isExternal(device),
          minFrameDuration: device.activeVideoMinFrameDuration,
          maxFrameDuration: device.activeVideoMaxFrameDuration),
        reply["frameRateFixed"] as? Bool)
    }
  }

  func testTheMirrorSettingAppliesFromTheStart() throws {
    let device = try builtInCamera()
    let (session, _) = try start(device, mirror: false)
    XCTAssertFalse(session.isMirrored)
    XCTAssertEqual(device.activeVideoMinFrameDuration, CMTime(value: 1, timescale: 15))
  }
}

/// Choosing a microphone (`CameraDesktopSettings.microphoneId`).
class MicrophoneTests: XCTestCase {

  func testMicrophoneEnumeration() {
    // The list may be empty on CI/headless machines.
    let microphones = DeviceEnumerator.enumerateMicrophones()
    XCTAssertEqual(Set(microphones.map(\.id)).count, microphones.count)
    XCTAssertLessThanOrEqual(microphones.filter(\.isDefault).count, 1)
  }

  func testTheDefaultMicrophoneIsTheSystemsElseTheFirst() {
    let devices = [(id: "a", name: "A"), (id: "b", name: "B")]
    XCTAssertEqual(DeviceEnumerator.microphones(devices, defaultId: "b"), [
      MicrophoneInfo(id: "a", name: "A", isDefault: false),
      MicrophoneInfo(id: "b", name: "B", isDefault: true),
    ])
    XCTAssertEqual(
      DeviceEnumerator.microphones(devices, defaultId: nil).map(\.isDefault),
      [true, false])
    XCTAssertEqual(DeviceEnumerator.microphones([], defaultId: nil), [])
  }

  func testAnUnknownMicrophoneFailsBeforeTheCameraIsOpened() throws {
    let channel = FlutterMethodChannel(
      name: "plugins.flutter.io/camera_desktop",
      binaryMessenger: MethodChannelFallbackNV12Tests.RecordingMessenger())
    let session = CameraSession(
      cameraId: 1,
      config: .init(deviceId: "test", resolutionPreset: 0, enableAudio: true,
                    targetFps: 30, targetBitrate: 0, audioBitrate: 0),
      textureRegistry: MethodChannelFallbackNV12Tests.NullTextureRegistry(),
      methodChannel: channel)
    session.microphoneId = "no-such-microphone"
    let replied = expectation(description: "replied")
    var reply: Any?
    session.setupSession { reply = $0; replied.fulfill() }
    wait(for: [replied], timeout: 10)
    let error = try XCTUnwrap(reply as? FlutterError)
    XCTAssertEqual(error.code, "microphone_unavailable")
    XCTAssertEqual(error.message, "There is no microphone no-such-microphone")
  }

  /// A microphone unplugged after the first second: the video must go on.
  func testVideoGoesOnAfterTheAudioTrackEnds() throws {
    let handler = RecordHandler()
    let path = try handler.startRecording(
      width: 640, height: 480, targetFps: 30, targetBitrate: 0,
      audioBitrate: 0, enableAudio: true)
    defer { try? FileManager.default.removeItem(atPath: path) }
    let frames = 120
    for i in 0..<frames {
      let pb = try XCTUnwrap(TestPixelBuffers.make(
        width: 640, height: 480, format: TestPixelBuffers.nv12, ioSurface: true))
      TestPixelBuffers.fillNV12(pb, colour: (200, 60, 40))
      handler.appendVideoBuffer(try XCTUnwrap(TestPixelBuffers.sampleBuffer(pb, index: i)))
      if i < 30 { handler.appendAudioBuffer(try silence(index: i)) }
      if i == 30 { handler.finishAudio() }
      Thread.sleep(forTimeInterval: 1.0 / 30.0)
    }
    let done = expectation(description: "finishWriting")
    var finished: String?
    handler.stopRecording { finished = $0; done.fulfill() }
    wait(for: [done], timeout: 60)
    XCTAssertEqual(finished, path)

    let asset = AVURLAsset(url: URL(fileURLWithPath: path))
    let video = try XCTUnwrap(asset.tracks(withMediaType: .video).first)
    let audio = try XCTUnwrap(asset.tracks(withMediaType: .audio).first)
    XCTAssertEqual(video.timeRange.duration.seconds, 4, accuracy: 0.2)
    XCTAssertEqual(audio.timeRange.duration.seconds, 1, accuracy: 0.2)
  }

  /// 1/30 s of 48 kHz mono silence, at frame [index] of a 30 fps stream.
  private func silence(index: Int) throws -> CMSampleBuffer {
    let count = 1600
    var description = AudioStreamBasicDescription(
      mSampleRate: 48000, mFormatID: kAudioFormatLinearPCM,
      mFormatFlags: kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
      mBytesPerPacket: 2, mFramesPerPacket: 1, mBytesPerFrame: 2,
      mChannelsPerFrame: 1, mBitsPerChannel: 16, mReserved: 0)
    var format: CMAudioFormatDescription?
    CMAudioFormatDescriptionCreate(
      allocator: nil, asbd: &description, layoutSize: 0, layout: nil,
      magicCookieSize: 0, magicCookie: nil, extensions: nil,
      formatDescriptionOut: &format)
    var block: CMBlockBuffer?
    CMBlockBufferCreateWithMemoryBlock(
      allocator: nil, memoryBlock: nil, blockLength: count * 2,
      blockAllocator: nil, customBlockSource: nil, offsetToData: 0,
      dataLength: count * 2, flags: kCMBlockBufferAssureMemoryNowFlag,
      blockBufferOut: &block)
    CMBlockBufferFillDataBytes(
      with: 0, blockBuffer: try XCTUnwrap(block), offsetIntoDestination: 0,
      dataLength: count * 2)
    var sample: CMSampleBuffer?
    CMAudioSampleBufferCreateReadyWithPacketDescriptions(
      allocator: nil, dataBuffer: try XCTUnwrap(block),
      formatDescription: try XCTUnwrap(format), sampleCount: count,
      presentationTimeStamp: CMTime(value: CMTimeValue(index * count), timescale: 48000),
      packetDescriptions: nil, sampleBufferOut: &sample)
    return try XCTUnwrap(sample)
  }
}

/// A USB camera made of a table of values, as a real one answers.
private final class FakeUvcCamera: UvcTransport {
  /// By unit and selector: minimum, maximum, step, default, current.
  var values: [UInt16: [Int]]
  /// Each write, as unit and selector, and value.
  var writes: [(UInt16, Int)] = []
  var descriptor: [UInt8]
  var reads = 0
  /// How many of the next writes report an error, and whether they are
  /// carried out all the same.
  var errors = 0, errorsApply = false
  /// How many of the next reads get no answer.
  var missedReads = 0
  /// The unit and selector it gets no answer for, although the descriptor
  /// lists the control.
  var silent: UInt16?
  /// Holds every read until it is signaled, five seconds at most.
  var gate: DispatchSemaphore?
  /// Signaled at every read.
  let reading = DispatchSemaphore(value: 0)
  /// Unplugged: nothing is answered.
  var isGone = false
  /// Answers nothing, and takes this many seconds for each request.
  var hang: TimeInterval?
  /// How many requests it got while it hung.
  var hungRequests = 0
  /// Keeps the nearest multiple of this for the gain.
  var gainStep = 1
  /// Refuses the exposure time and the white balance temperature while the
  /// camera sets them itself, as many do: each control, with its mode's
  /// control and the mode in which it is set by hand.
  var whileAutomatic = WhileAutomatic.refuses
  enum WhileAutomatic { case refuses, ignores, accepts }
  private let manualOnly: [UInt16: (mode: UInt16, manual: Int)] = [
    0x0104: (0x0102, 1), 0x020A: (0x020B, 0),
  ]

  init(cameraControls: Int = 0b1010, processingControls: Int = 1 << 9 | 1) {
    values = [
      0x0102: [0, 0, 0b1001, 8, 8],
      0x0104: [1, 10000, 1, 156, 156],
      0x0204: [0, 190, 1, 140, 140],
      0x0202: [-64, 64, 1, 0, -3],
      0x020A: [2800, 6500, 10, 4600, 4600],
      0x020B: [0, 1, 1, 1, 1],
    ]
    func bytes(_ value: Int, _ count: Int) -> [UInt8] {
      (0..<count).map { UInt8(value >> (8 * $0) & 0xFF) }
    }
    descriptor = [9, 2, 0, 0, 2, 1, 0, 0x80, 250]
      + [9, 4, 3, 0, 1, 14, 1, 0, 0]  // interface 3: video control
      + [18, 0x24, 2, 1, 0x01, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 3] + bytes(cameraControls, 3)
      + [13, 0x24, 5, 2, 1, 0, 0, 3] + bytes(processingControls, 3) + [0, 0]
      + [9, 4, 4, 0, 0, 14, 2, 0, 0]  // interface 4: video streaming
      + [13, 0x24, 5, 9, 1, 0, 0, 3, 0xFF, 0xFF, 0xFF, 0, 0]
  }

  private func key(_ value: UInt16, _ index: UInt16) -> UInt16 {
    XCTAssertEqual(index & 0xFF, 3, "the video control interface")
    return index & 0xFF00 | value >> 8
  }

  func configurationDescriptor() -> [UInt8]? { descriptor }

  func get(_ request: UInt8, value: UInt16, index: UInt16, length: Int) -> [UInt8]? {
    reads += 1
    reading.signal()
    if isHanging() { return nil }
    if gate?.wait(timeout: .now() + 5) == .timedOut { gate = nil }
    if missedReads > 0 {
      missedReads -= 1
      return nil
    }
    if key(value, index) == silent { return nil }
    let place: [UInt8: Int] = [0x82: 0, 0x83: 1, 0x84: 2, 0x87: 3, 0x81: 4]
    guard let v = values[key(value, index)], let i = place[request] else { return nil }
    return (0..<length).map { UInt8(truncatingIfNeeded: v[i] >> (8 * $0)) }
  }

  private func isHanging() -> Bool {
    guard let hang = hang else { return isGone }
    hungRequests += 1
    Thread.sleep(forTimeInterval: hang)
    return true
  }

  func set(value: UInt16, index: UInt16, data: [UInt8]) -> Bool {
    if isHanging() { return false }
    let key = key(value, index)
    guard values[key] != nil else { return false }
    if let (mode, manual) = manualOnly[key], values[mode]?[4] != manual, whileAutomatic != .accepts {
      return whileAutomatic == .ignores
    }
    let failing = errors > 0
    if failing {
      errors -= 1
      if !errorsApply { return false }
    }
    var number = data.enumerated().reduce(0) { $0 | Int($1.element) << (8 * $1.offset) }
    if key == 0x0202, number > 0x7FFF { number -= 0x10000 }
    if key == 0x0204 { number = (number + gainStep / 2) / gainStep * gainStep }
    values[key]?[4] = number
    writes.append((key, number))
    return !failing
  }
}

class UvcControlsTests: XCTestCase {

  func testListsTheControlsTheCameraHas() throws {
    let controls = try XCTUnwrap(UvcControls(transport: FakeUvcCamera()))
    XCTAssertEqual(controls.ranges(), [
      .init(name: "exposureTime", minimum: 1, maximum: 10000, step: 1, defaultValue: 156, value: 156),
      .init(name: "gain", minimum: 0, maximum: 190, step: 1, defaultValue: 140, value: 140),
      .init(name: "brightness", minimum: -64, maximum: 64, step: 1, defaultValue: 0, value: -3),
      .init(name: "autoExposure", minimum: 0, maximum: 1, step: 1, defaultValue: 1, value: 1),
    ])
  }

  func testAControlTheDescriptorLacksIsUnavailable() throws {
    let camera = FakeUvcCamera(cameraControls: 0b10, processingControls: 0)
    let controls = try XCTUnwrap(UvcControls(transport: camera))
    XCTAssertEqual(controls.ranges().map(\.name), ["autoExposure"])
    for name in ["exposureTime", "gain", "nonsense"] {
      XCTAssertThrowsError(try controls.set(name, to: 5)) {
        XCTAssertEqual($0 as? UvcControls.Failure, .unavailable)
      }
    }
  }

  func testSetsTheExposureByHandAndRestoresIt() throws {
    let camera = FakeUvcCamera()
    let controls = try XCTUnwrap(UvcControls(transport: camera))
    XCTAssertThrowsError(try controls.set("exposureTime", to: 80)) {
      XCTAssertEqual($0 as? UvcControls.Failure, .refused)
    }
    XCTAssertEqual(try controls.set("autoExposure", to: 0), 0)
    XCTAssertEqual(try controls.set("exposureTime", to: 80), 80)
    XCTAssertEqual(try controls.set("exposureTime", to: 300), 300)
    XCTAssertEqual(try controls.set("brightness", to: -20), -20)
    camera.writes.removeAll()
    controls.restore()
    XCTAssertEqual(camera.writes.map(\.0), [0x0104, 0x0202, 0x0102], "the exposure mode last")
    XCTAssertEqual(camera.writes.map(\.1), [156, -3, 8])
    camera.writes.removeAll()
    controls.restore()
    XCTAssertTrue(camera.writes.isEmpty, "nothing left to restore")
  }

  func testAnErrorNowAndThenIsNotAFailure() throws {
    let camera = FakeUvcCamera()
    let controls = try XCTUnwrap(UvcControls(transport: camera))
    camera.errors = 1
    XCTAssertEqual(try controls.set("gain", to: 60), 60, "asked again")
    camera.errors = 1
    camera.errorsApply = true
    XCTAssertEqual(try controls.set("gain", to: 70), 70, "it had taken the value")
    XCTAssertEqual(camera.writes.map(\.1), [60, 70])
    camera.errors = 3
    camera.errorsApply = false
    XCTAssertThrowsError(try controls.set("gain", to: 80)) {
      XCTAssertEqual($0 as? UvcControls.Failure, .refused)
    }
  }

  func testValuesOutsideTheRangeAreNotSent() throws {
    let camera = FakeUvcCamera()
    let controls = try XCTUnwrap(UvcControls(transport: camera))
    for (name, value) in [("gain", 191), ("gain", -1), ("autoExposure", 2)] {
      XCTAssertThrowsError(try controls.set(name, to: value)) {
        XCTAssertEqual($0 as? UvcControls.Failure, .outOfRange)
      }
    }
    XCTAssertTrue(camera.writes.isEmpty)
  }

  /// Also when the camera would take the value, ignore it without an error, or
  /// has just that value.
  func testAValueTheCameraChoosesItselfIsRefused() throws {
    for behaviour in [FakeUvcCamera.WhileAutomatic.refuses, .ignores, .accepts] {
      let camera = FakeUvcCamera(processingControls: 1 << 6 | 1 << 12)
      camera.whileAutomatic = behaviour
      let controls = try XCTUnwrap(UvcControls(transport: camera))
      for (name, value) in [("exposureTime", 80), ("exposureTime", 156),
                            ("whiteBalanceTemperature", 3000), ("whiteBalanceTemperature", 4600)] {
        XCTAssertThrowsError(try controls.set(name, to: value), "\(behaviour) \(name) \(value)") {
          XCTAssertEqual($0 as? UvcControls.Failure, .refused)
        }
      }
      XCTAssertTrue(camera.writes.isEmpty)
    }
    // Shutter priority: only the iris is automatic.
    let camera = FakeUvcCamera()
    camera.whileAutomatic = .accepts
    camera.values[0x0102]?[4] = 4
    let controls = try XCTUnwrap(UvcControls(transport: camera))
    XCTAssertEqual(try controls.set("exposureTime", to: 80), 80)
  }

  func testACameraWithoutAnAutomaticModeTakesTheTime() throws {
    let camera = FakeUvcCamera(cameraControls: 0b1000)
    camera.whileAutomatic = .accepts
    let controls = try XCTUnwrap(UvcControls(transport: camera))
    XCTAssertEqual(try controls.set("exposureTime", to: 80), 80)
  }

  /// The app only set the time; another one turned the automatic mode on.
  func testRestoresTheExposureTimeAfterAnotherAppTurnedAutoExposureOn() throws {
    let camera = FakeUvcCamera()
    camera.values[0x0102]?[4] = 1
    let controls = try XCTUnwrap(UvcControls(transport: camera))
    XCTAssertEqual(try controls.set("exposureTime", to: 80), 80)
    camera.values[0x0102]?[4] = 8
    XCTAssertTrue(controls.restore())
    XCTAssertEqual(camera.values[0x0104]?[4], 156)
    XCTAssertEqual(camera.values[0x0102]?[4], 8, "as the other app left it")
  }

  /// Four changed controls take about 26 requests when each is repeated.
  func testACameraThatHangsIsNotAskedForever() throws {
    let camera = FakeUvcCamera()
    let controls = try XCTUnwrap(UvcControls(transport: camera))
    for (name, value) in [("autoExposure", 0), ("exposureTime", 80), ("gain", 60), ("brightness", 5)] {
      XCTAssertEqual(try controls.set(name, to: value), value)
    }
    camera.hang = 0.25
    controls.begin()
    XCTAssertFalse(controls.restore())
    XCTAssertLessThanOrEqual(camera.hungRequests, 12)
    camera.hang = nil
    controls.begin()
    XCTAssertTrue(controls.restore(), "it can be tried again")
    XCTAssertEqual(camera.values[0x0104]?[4], 156)
    XCTAssertEqual(camera.values[0x0204]?[4], 140)
    XCTAssertEqual(camera.values[0x0202]?[4], -3)
    XCTAssertEqual(camera.values[0x0102]?[4], 8)
  }

  func testNothingIsRestoredToAnUnpluggedCamera() throws {
    let camera = FakeUvcCamera()
    let controls = try XCTUnwrap(UvcControls(transport: camera))
    XCTAssertEqual(try controls.set("gain", to: 60), 60)
    camera.isGone = true
    XCTAssertTrue(controls.restore(), "nothing is left to try again")
    camera.isGone = false
    camera.writes.removeAll()
    XCTAssertTrue(controls.restore())
    XCTAssertTrue(camera.writes.isEmpty)
  }

  func testAMissedReadIsAskedAgain() throws {
    for missed in [1, 2] {
      let camera = FakeUvcCamera()
      let controls = try XCTUnwrap(UvcControls(transport: camera))
      camera.missedReads = missed
      XCTAssertEqual(controls.ranges().count, 4, "all are listed")
      camera.missedReads = missed
      XCTAssertEqual(try controls.set("gain", to: 60), 60, "not known as unavailable")
      camera.missedReads = missed
      XCTAssertEqual(try controls.set("gain", to: 70), 70, "it had taken the value")
    }
  }

  /// A read without an answer costs two more, but only the first time.
  func testARequestThatIsNeverAnsweredIsMadeOnceLater() throws {
    let camera = FakeUvcCamera()
    let controls = try XCTUnwrap(UvcControls(transport: camera))
    _ = controls.ranges()
    camera.silent = 0x0104
    for reads in [3, 1, 1] {
      camera.reads = 0
      let definition = try XCTUnwrap(UvcControls.definitions.first { $0.name == "exposureTime" })
      XCTAssertNil(controls.range(definition))
      XCTAssertEqual(camera.reads, reads)
    }
    camera.silent = nil
    XCTAssertEqual(controls.ranges().count, 4, "it answers after all")
  }

  /// The camera has mode 8 alone: 2 would be refused.
  func testAMissedReadOfTheModesDoesNotSendAnother() throws {
    let camera = FakeUvcCamera()
    let controls = try XCTUnwrap(UvcControls(transport: camera))
    XCTAssertEqual(try controls.set("autoExposure", to: 0), 0)
    camera.missedReads = 1
    XCTAssertEqual(try controls.set("autoExposure", to: 1), 1)
    camera.missedReads = 3
    XCTAssertThrowsError(try controls.set("autoExposure", to: 1)) {
      XCTAssertEqual($0 as? UvcControls.Failure, .refused)
    }
    XCTAssertEqual(camera.writes.map(\.1), [1, 8])
  }

  func testWhatCouldNotBeRestoredIsKept() throws {
    let camera = FakeUvcCamera()
    let controls = try XCTUnwrap(UvcControls(transport: camera))
    XCTAssertEqual(try controls.set("gain", to: 60), 60)
    camera.errors = 3
    XCTAssertFalse(controls.restore())
    XCTAssertEqual(camera.values[0x0204]?[4], 60)
    XCTAssertTrue(controls.restore())
    XCTAssertEqual(camera.values[0x0204]?[4], 140)
  }

  /// Auto exposure on again before the camera is disposed: it then refuses the
  /// exposure time, which must be restored all the same.
  func testRestoresTheExposureTimeAfterAutoExposureIsBackOn() throws {
    let camera = FakeUvcCamera()
    let controls = try XCTUnwrap(UvcControls(transport: camera))
    XCTAssertEqual(try controls.set("autoExposure", to: 0), 0)
    XCTAssertEqual(try controls.set("exposureTime", to: 80), 80)
    XCTAssertEqual(try controls.set("autoExposure", to: 1), 1)
    controls.restore()
    XCTAssertEqual(camera.values[0x0104]?[4], 156)
    XCTAssertEqual(camera.values[0x0102]?[4], 8)
  }

  func testRestoresTheWhiteBalanceAfterItIsAutomaticAgain() throws {
    let camera = FakeUvcCamera(processingControls: 1 << 6 | 1 << 12)
    let controls = try XCTUnwrap(UvcControls(transport: camera))
    XCTAssertThrowsError(try controls.set("whiteBalanceTemperature", to: 3000))
    XCTAssertEqual(try controls.set("autoWhiteBalance", to: 0), 0)
    XCTAssertEqual(try controls.set("whiteBalanceTemperature", to: 3000), 3000)
    XCTAssertEqual(try controls.set("autoWhiteBalance", to: 1), 1)
    controls.restore()
    XCTAssertEqual(camera.values[0x020A]?[4], 4600)
    XCTAssertEqual(camera.values[0x020B]?[4], 1)
  }

  /// 2 is automatic, 8 sets the time alone; a camera has one or both.
  func testAutoExposureUsesTheModeTheCameraHas() throws {
    for (modes, automatic) in [(0b0011, 2), (0b1001, 8), (0b1011, 8)] {
      let camera = FakeUvcCamera()
      camera.values[0x0102] = [0, 0, modes, automatic, 1]
      let controls = try XCTUnwrap(UvcControls(transport: camera))
      XCTAssertEqual(try controls.set("autoExposure", to: 1), 1)
      XCTAssertEqual(camera.values[0x0102]?[4], automatic)
    }
    for modes in [0b0001, 0b1000] {  // nothing to switch between
      let camera = FakeUvcCamera()
      camera.values[0x0102] = [0, 0, modes, modes, modes]
      let controls = try XCTUnwrap(UvcControls(transport: camera))
      XCTAssertFalse(controls.ranges().contains { $0.name == "autoExposure" })
    }
  }

  func testReturnsTheValueTheCameraKept() throws {
    let camera = FakeUvcCamera()
    camera.gainStep = 20
    let controls = try XCTUnwrap(UvcControls(transport: camera))
    XCTAssertEqual(try controls.set("gain", to: 67), 60)
  }

  func testDevicesWithoutVideoControlHaveNoControls() {
    let camera = FakeUvcCamera()
    camera.descriptor = [9, 2, 18, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0, 1, 3, 1, 1, 0]
    XCTAssertNil(UvcControls(transport: camera))
    camera.descriptor = [9, 2, 0]  // cut short
    XCTAssertNil(UvcControls(transport: camera))
  }

  func testUsbAddressesInUniqueIds() throws {
    let address = try XCTUnwrap(UvcCameras.usbAddress(ofUniqueId: "0x120000012345678"))
    XCTAssertEqual(address.location, 0x0120_0000)
    XCTAssertEqual(address.vendor, 0x1234)
    XCTAssertEqual(address.product, 0x5678)
    for id in ["3F45E80A-0176-46F7-B185-BB9E2C0E82E3", "", "0x12345678", "0xnothex12345"] {
      XCTAssertNil(UvcCameras.usbAddress(ofUniqueId: id), id)
    }
  }
}

/// The camera controls through the method channel's handler, as Dart calls it.
class CameraControlCallTests: XCTestCase {

  private var camera = FakeUvcCamera()
  /// How often the USB device was looked for.
  private var opened = 0
  private lazy var plugin = plugin(UvcCameras { [unowned self] id in
    opened += 1
    return id == "usb" ? camera : nil
  })

  private func plugin(_ cameras: UvcCameras) -> CameraDesktopPlugin {
    let plugin = CameraDesktopPlugin(
      textureRegistry: MethodChannelFallbackNV12Tests.NullTextureRegistry(),
      methodChannel: FlutterMethodChannel(
        name: "plugins.flutter.io/camera_desktop",
        binaryMessenger: MethodChannelFallbackNV12Tests.RecordingMessenger()))
    plugin.usbCameras = cameras
    return plugin
  }

  /// Tells the plugin that the app quits as Flutter does, which only calls a
  /// method with the right name.
  private func quit(_ plugin: CameraDesktopPlugin) {
    let registrar = FlutterAppLifecycleRegistrar()
    registrar.add(plugin)
    registrar.handleWillTerminate(Notification(name: NSApplication.willTerminateNotification))
  }

  private func call(_ method: String, _ arguments: [String: Any] = [:],
                    camera: String = "USB Camera (usb)") -> Any? {
    let replied = expectation(description: method)
    var reply: Any?
    plugin.handle(FlutterMethodCall(
      methodName: method,
      arguments: arguments.merging(["cameraName": camera]) { given, _ in given })
    ) { reply = $0; replied.fulfill() }
    wait(for: [replied], timeout: 10)
    return reply
  }

  private func set(_ controls: [String], _ values: [Int]) -> Any? {
    call("setCameraControls", ["controls": controls, "values": values])
  }

  func testListsTheControls() throws {
    let list = try XCTUnwrap(call("cameraControls") as? [[String: Any]])
    XCTAssertEqual(
      list.map { $0["control"] as? String },
      ["exposureTime", "gain", "brightness", "autoExposure"])
    XCTAssertEqual(list.first as NSDictionary?, [
      "control": "exposureTime", "minimum": 1, "maximum": 10000, "step": 1,
      "defaultValue": 156, "value": 156,
    ])
    let capabilities = call("getPlatformCapabilities") as? [String: Any]
    XCTAssertEqual(capabilities?["supportsCameraControls"] as? Bool, true)
  }

  func testACameraThatIsNotUsbHasNoControls() throws {
    let builtIn = "Camera (3F45E80A-0176-46F7-B185-BB9E2C0E82E3)"
    XCTAssertEqual((call("cameraControls", camera: builtIn) as? [Any])?.count, 0)
    let error = call("setCameraControl", ["control": "gain", "value": 5], camera: builtIn)
    XCTAssertEqual((error as? FlutterError)?.code, "camera_control_unavailable")
  }

  func testSetsOneAndRepliesWithItsValue() {
    XCTAssertEqual(call("setCameraControl", ["control": "gain", "value": 60]) as? Int, 60)
  }

  func testSetsSeveralInOrder() {
    XCTAssertNil(set(["autoExposure", "exposureTime"], [0, 100]))
    XCTAssertEqual(camera.writes.map(\.0), [0x0102, 0x0104])
    XCTAssertEqual(camera.writes.map(\.1), [1, 100])
    // Without reading them back: one read, whether auto exposure is off.
    camera.reads = 0
    XCTAssertNil(set(["exposureTime"], [200]))
    XCTAssertEqual(camera.reads, 1)
    XCTAssertEqual(camera.values[0x0104]?[4], 200)
    camera.reads = 0
    XCTAssertNil(set(["gain"], [60]))
    camera.reads = 0
    XCTAssertNil(set(["gain"], [70]))
    XCTAssertEqual(camera.reads, 0)
  }

  func testWhatCameBeforeAFailureStaysSet() throws {
    let error = try XCTUnwrap(set(["gain", "brightness", "autoExposure"], [60, 65, 0]) as? FlutterError)
    XCTAssertEqual(error.code, "camera_control_out_of_range")
    XCTAssertEqual(error.message, "65 is outside the range of brightness")
    XCTAssertEqual(camera.writes.map(\.1), [60], "nothing after it is sent")
  }

  func testErrorCodes() {
    func code(_ control: String, _ value: Int) -> String? {
      (call("setCameraControl", ["control": control, "value": value]) as? FlutterError)?.code
    }
    XCTAssertEqual(code("contrast", 5), "camera_control_unavailable")
    XCTAssertEqual(code("gain", 191), "camera_control_out_of_range")
    XCTAssertEqual(code("exposureTime", 80), "camera_control_failed")
    XCTAssertEqual((set(["gain"], []) as? FlutterError)?.code, "invalid_args")
  }

  /// A camera can miss a request; what to restore must not be forgotten then.
  func testRestoresAfterAMissedAnswerWhenTheAppCloses() {
    XCTAssertNil(set(["gain"], [60]))
    camera.missedReads = 40
    XCTAssertEqual((call("cameraControls") as? [Any])?.count, 0)
    camera.missedReads = 0
    XCTAssertNil(set(["gain"], [70]))
    XCTAssertEqual(opened, 1)
    quit(plugin)
    XCTAssertEqual(camera.values[0x0204]?[4], 140)
  }

  /// A camera that hangs, with many requests waiting: they are dropped, and
  /// closing the app does not wait for all of them.
  func testACameraThatHangsDoesNotKeepTheAppOpen() {
    XCTAssertNil(set(["autoExposure", "exposureTime", "gain"], [0, 80, 60]))
    camera.hang = 0.25
    let replied = expectation(description: "every request is answered")
    replied.expectedFulfillmentCount = 30
    for i in 0..<30 {
      plugin.handle(FlutterMethodCall(
        methodName: i % 2 == 0 ? "cameraControls" : "setCameraControls",
        arguments: ["cameraName": "USB Camera (usb)", "controls": ["gain"], "values": [i]])
      ) { _ in replied.fulfill() }
    }
    let start = Date()
    quit(plugin)
    XCTAssertLessThan(Date().timeIntervalSince(start), 8, "five seconds at most, on a busy Mac more")
    wait(for: [replied], timeout: 20)
  }

  func testRestoresACameraThatNeverAnswersForItsFirstControl() {
    camera.silent = 0x0104
    XCTAssertNil(set(["autoExposure"], [0]))
    XCTAssertNil(set(["gain"], [60]))
    XCTAssertNil(set(["gain"], [70]))
    XCTAssertEqual(opened, 1)
    quit(plugin)
    XCTAssertEqual(camera.values[0x0204]?[4], 140)
    XCTAssertEqual(camera.values[0x0102]?[4], 8)
  }

  func testACameraPluggedInAgainIsFoundAgain() {
    XCTAssertNil(set(["gain"], [60]))
    let unplugged = camera
    unplugged.isGone = true
    camera = FakeUvcCamera()
    camera.values[0x0204]?[4] = 100
    XCTAssertNil(set(["gain"], [70]))
    XCTAssertEqual(opened, 2)
    quit(plugin)
    XCTAssertEqual(camera.values[0x0204]?[4], 100, "its own value, not the other's")
  }

  /// While a USB camera is being asked, disposing any camera neither waits on
  /// the main thread nor, for one whose controls were not set, at all.
  func testDisposingDoesNotWaitForARequest() throws {
    func create(_ name: String) throws -> Int {
      let reply = call("create", ["cameraName": name, "resolutionPreset": 0]) as? [String: Any]
      return try XCTUnwrap(reply?["cameraId"] as? Int)
    }
    let builtIn = try create("Camera (built-in)"), usb = try create("USB Camera (usb)")
    XCTAssertNil(set(["gain"], [60]))

    let gate = DispatchSemaphore(value: 0)
    camera.gate = gate
    var replies: [String] = []
    let listed = expectation(description: "listed"), restored = expectation(description: "restored")
    plugin.handle(FlutterMethodCall(
      methodName: "cameraControls", arguments: ["cameraName": "USB Camera (usb)"])
    ) { _ in replies.append("list"); listed.fulfill() }
    XCTAssertNil(call("dispose", ["cameraId": builtIn]))
    replies.append("built-in")
    plugin.handle(FlutterMethodCall(methodName: "dispose", arguments: ["cameraId": usb])) { [camera] _ in
      XCTAssertEqual(camera.values[0x0204]?[4], 140, "restored before the reply")
      replies.append("usb")
      restored.fulfill()
    }
    replies.append("handled")
    for _ in 0..<100 { gate.signal() }
    wait(for: [listed, restored], timeout: 10)
    XCTAssertEqual(replies, ["built-in", "handled", "list", "usb"])
  }

  /// The plugin is freed while a request runs. It waits for it and restores,
  /// and must not do so on the cameras' own queue, where it would never end.
  func testTheEngineCanGoAwayDuringARequest() {
    let gate = DispatchSemaphore(value: 0)
    camera.gate = gate
    let replied = expectation(description: "replied")
    weak var freed: CameraDesktopPlugin?
    autoreleasepool {
      let plugin = plugin(UvcCameras { [camera] _ in camera })
      freed = plugin
      plugin.handle(FlutterMethodCall(
        methodName: "setCameraControl",
        arguments: ["cameraName": "USB Camera (usb)", "control": "gain", "value": 60])
      ) { XCTAssertEqual($0 as? Int, 60); replied.fulfill() }
      XCTAssertEqual(camera.reading.wait(timeout: .now() + 10), .success, "the request runs")
      DispatchQueue.global().asyncAfter(deadline: .now() + 0.2) {
        for _ in 0..<100 { gate.signal() }
      }
    }
    XCTAssertNil(freed)
    XCTAssertEqual(camera.writes.map(\.1), [60, 140])
    wait(for: [replied], timeout: 10)
  }

  /// The plugin is freed while a request still waits for its turn, behind one
  /// that takes longer than the five seconds that closing waits.
  func testARequestThatWaitsWhenTheEngineGoesAwayIsDropped() {
    let cameras = UvcCameras { [camera] _ in camera }
    let turn = DispatchSemaphore(value: 0)
    let replied = expectation(description: "replied")
    cameras.with("other") { _ in _ = turn.wait(timeout: .now() + 60) }
    weak var freed: CameraDesktopPlugin?
    autoreleasepool {
      let plugin = plugin(cameras)
      freed = plugin
      plugin.handle(FlutterMethodCall(
        methodName: "setCameraControl",
        arguments: ["cameraName": "USB Camera (usb)", "control": "gain", "value": 60])
      ) { XCTAssertTrue($0 is FlutterError); replied.fulfill() }
    }
    XCTAssertNil(freed)
    turn.signal()
    wait(for: [replied], timeout: 10)
    XCTAssertTrue(camera.writes.isEmpty)
  }

  func testRestoringOnTheCamerasOwnQueueDoesNotWaitForItself() {
    let cameras = UvcCameras { [camera] _ in camera }
    let done = expectation(description: "restored")
    cameras.with("usb") { controls in
      _ = try? controls?.set("gain", to: 60)
      cameras.restoreAndWait(["usb"])
      done.fulfill()
    }
    wait(for: [done], timeout: 10)
    XCTAssertEqual(camera.writes.map(\.1), [60, 140])
  }

  /// All engines share the cameras.
  func testAnEngineThatGoesAwayRestoresOnlyTheCamerasItSet() {
    let other = FakeUvcCamera()
    let cameras = UvcCameras { [camera] in $0 == "usb" ? camera : other }
    let first = plugin(cameras), second = plugin(cameras)
    for (plugin, name) in [(first, "Camera (usb)"), (second, "Camera (other)")] {
      let replied = expectation(description: name)
      plugin.handle(FlutterMethodCall(
        methodName: "setCameraControl",
        arguments: ["cameraName": name, "control": "gain", "value": 60])
      ) { _ in replied.fulfill() }
      wait(for: [replied], timeout: 10)
    }
    quit(second)
    XCTAssertEqual(other.values[0x0204]?[4], 140)
    XCTAssertEqual(camera.values[0x0204]?[4], 60)
    quit(first)
    XCTAssertEqual(camera.values[0x0204]?[4], 140)
  }
}
