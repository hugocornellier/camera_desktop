import AVFoundation
import CoreImage
import ImageIO

/// Crops frames to their centered square, scales it to `size` and draws an
/// overlay on it, for pictures and recordings
/// (`CameraDesktopSettings.squareSize` and `squareOverlay`).
final class SquareCrop {
    let size: Int

    // No color management: pixel values pass through unchanged.
    private let context = CIContext(options: [.workingColorSpace: NSNull(), .cacheIntermediates: false])
    private let pool: CVPixelBufferPool
    private let bounds: CGRect
    private let overlay: CIImage?

    /// Nil when [size] can't be recorded (H.264 frames have even sides) or
    /// [overlay] is not a picture.
    init?(size: Int, overlay: Data? = nil) {
        guard size > 0, size % 2 == 0 else { return nil }
        if let data = overlay {
            guard let image = SquareCrop.image(data, size: size) else { return nil }
            self.overlay = image
        } else {
            self.overlay = nil
        }
        let attributes: [String: Any] = [
            kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_32BGRA,
            kCVPixelBufferWidthKey as String: size,
            kCVPixelBufferHeightKey as String: size,
            kCVPixelBufferIOSurfacePropertiesKey as String: [String: Any](),
        ]
        var created: CVPixelBufferPool?
        CVPixelBufferPoolCreate(nil, nil, attributes as CFDictionary, &created)
        guard let pool = created else { return nil }
        self.pool = pool
        self.size = size
        bounds = CGRect(x: 0, y: 0, width: size, height: size)
    }

    /// Decodes [data] once, stretched to the square.
    private static func image(_ data: Data, size: Int) -> CIImage? {
        guard let source = CGImageSourceCreateWithData(data as CFData, nil),
              let picture = CGImageSourceCreateImageAtIndex(source, 0, nil),
              let space = CGColorSpace(name: CGColorSpace.sRGB),
              let canvas = CGContext(data: nil, width: size, height: size, bitsPerComponent: 8,
                                     bytesPerRow: 0, space: space,
                                     bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
        else { return nil }
        canvas.draw(picture, in: CGRect(x: 0, y: 0, width: size, height: size))
        return canvas.makeImage().map { CIImage(cgImage: $0, options: [.colorSpace: NSNull()]) }
    }

    /// Core Image compiles its GPU code on the first frames, which can take
    /// long enough to drop some: do it before the camera starts.
    func warmUp() {
        guard let frame = makeBuffer() else { return }
        for _ in 0..<3 { _ = crop(frame) }
    }

    func crop(_ frame: CVPixelBuffer) -> CVPixelBuffer? {
        guard let output = makeBuffer() else { return nil }
        let image = CIImage(cvPixelBuffer: frame, options: [.colorSpace: NSNull()])
        let side = min(image.extent.width, image.extent.height)
        let square = image.clampedToExtent()
            .transformed(by: CGAffineTransform(translationX: side / 2 - image.extent.midX,
                                               y: side / 2 - image.extent.midY))
            .applyingFilter("CILanczosScaleTransform", parameters: [kCIInputScaleKey: CGFloat(size) / side])
            .cropped(to: bounds)
        context.render(overlay?.composited(over: square) ?? square, to: output, bounds: bounds, colorSpace: nil)

        // Keeps the color tags, but not those describing the camera frame's shape.
        CVBufferPropagateAttachments(frame, output)
        for key in [kCVImageBufferCleanApertureKey, kCVImageBufferPixelAspectRatioKey,
                    kCVImageBufferDisplayDimensionsKey] {
            CVBufferRemoveAttachment(output, key)
        }
        return output
    }

    /// The same for a recording, keeping the frame's timing.
    func crop(_ sample: CMSampleBuffer) -> CMSampleBuffer? {
        guard let frame = CMSampleBufferGetImageBuffer(sample), let square = crop(frame) else { return nil }
        var format: CMVideoFormatDescription?
        CMVideoFormatDescriptionCreateForImageBuffer(
            allocator: nil, imageBuffer: square, formatDescriptionOut: &format)
        guard let format = format else { return nil }
        var timing = CMSampleTimingInfo(
            duration: CMSampleBufferGetDuration(sample),
            presentationTimeStamp: CMSampleBufferGetPresentationTimeStamp(sample),
            decodeTimeStamp: .invalid)
        var output: CMSampleBuffer?
        CMSampleBufferCreateReadyWithImageBuffer(
            allocator: nil, imageBuffer: square, formatDescription: format,
            sampleTiming: &timing, sampleBufferOut: &output)
        return output
    }

    private func makeBuffer() -> CVPixelBuffer? {
        var buffer: CVPixelBuffer?
        CVPixelBufferPoolCreatePixelBuffer(nil, pool, &buffer)
        return buffer
    }
}
