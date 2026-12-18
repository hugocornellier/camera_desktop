import AVFoundation

/// Capture formats (`CameraDesktopSettings.captureFormat`): describes a
/// camera's formats and chooses the one a request asks for, from plain values
/// so the choice can be tested without a camera.
enum CaptureFormatChooser {
    /// One format a camera offers (an `AVCaptureDevice.Format`).
    struct Candidate: Equatable {
        let width: Int32
        let height: Int32
        /// The format's media subtype as a four-character code (`420v`,
        /// `yuvs`, ...).
        let rawEncoding: String
        let frameRateRanges: [(min: Double, max: Double)]

        static func == (a: Candidate, b: Candidate) -> Bool {
            a.width == b.width && a.height == b.height && a.rawEncoding == b.rawEncoding
                && a.frameRateRanges.elementsEqual(b.frameRateRanges) {
                    $0.min == $1.min && $0.max == $1.max
                }
        }
    }

    /// A `CameraDesktopCaptureFormatRequest`.
    struct Request: Equatable {
        let width: Int32
        let height: Int32
        /// A common encoding name (`nv12`, `yuy2`, `uyvy`, `mjpeg`), or nil
        /// for any.
        var encoding: String? = nil
        /// An exact four-character code, or nil. Takes precedence over
        /// [encoding].
        var rawEncoding: String? = nil
        /// The frame rate to run at, used to break ties, or nil.
        var frameRate: Double? = nil

        /// Reads the map the Dart side sends, or nil when it is malformed.
        init?(map: [String: Any]) {
            guard let width = map["width"] as? Int, let height = map["height"] as? Int,
                  width > 0, height > 0 else { return nil }
            self.init(width: Int32(width), height: Int32(height),
                      encoding: map["encoding"] as? String,
                      rawEncoding: map["rawEncoding"] as? String,
                      frameRate: (map["frameRate"] as? NSNumber)?.doubleValue)
        }

        init(width: Int32, height: Int32, encoding: String? = nil,
             rawEncoding: String? = nil, frameRate: Double? = nil) {
            self.width = width
            self.height = height
            self.encoding = encoding
            self.rawEncoding = rawEncoding
            self.frameRate = frameRate
        }
    }

    /// The common encoding name (`CameraDesktopCaptureEncoding`) of a
    /// four-character code, or nil when it has none. Both NV12 ranges are
    /// `nv12`. USB cameras' MJPEG modes reach apps decoded, as `420v`.
    static func encoding(ofRaw raw: String) -> String? {
        switch raw {
        case "420v", "420f": return "nv12"
        case "yuvs": return "yuy2"
        case "2vuy": return "uyvy"
        case "dmb1", "jpeg": return "mjpeg"
        default: return nil
        }
    }

    /// [code] as its four characters (`875704438` -> `420v`).
    static func fourCC(_ code: FourCharCode) -> String {
        let bytes = [24, 16, 8, 0].map { UInt8((code >> $0) & 0xFF) }
        return String(decoding: bytes, as: UTF8.self)
    }

    /// The index of the format [request] selects: exactly its size, and its
    /// raw encoding or else its common encoding when given. Among several,
    /// the first (in the camera's order) that supports [frameRate], else the
    /// first. Nil when none matches.
    static func requestedFormat(_ candidates: [Candidate], _ request: Request,
                                frameRate: Double?) -> Int? {
        let matching = candidates.indices.filter { i in
            let c = candidates[i]
            guard c.width == request.width && c.height == request.height else { return false }
            if let raw = request.rawEncoding { return c.rawEncoding == raw }
            if let name = request.encoding { return encoding(ofRaw: c.rawEncoding) == name }
            return true
        }
        if let rate = frameRate,
           let reaching = matching.first(where: { i in
               candidates[i].frameRateRanges.contains {
                   rate >= $0.min - 0.01 && rate <= $0.max + 0.01
               }
           }) {
            return reaching
        }
        return matching.first
    }

    /// The plain description of a device format.
    static func candidate(_ format: AVCaptureDevice.Format) -> Candidate {
        let dims = CMVideoFormatDescriptionGetDimensions(format.formatDescription)
        return Candidate(
            width: dims.width,
            height: dims.height,
            rawEncoding: fourCC(CMFormatDescriptionGetMediaSubType(format.formatDescription)),
            frameRateRanges: format.videoSupportedFrameRateRanges.map {
                ($0.minFrameRate, $0.maxFrameRate)
            })
    }

    /// A format as the Dart side reads it (`CameraDesktopCaptureFormat`).
    static func map(_ c: Candidate) -> [String: Any] {
        var map: [String: Any] = [
            "width": Int(c.width),
            "height": Int(c.height),
            "rawEncoding": c.rawEncoding,
            "frameRateRanges": c.frameRateRanges.map { ["min": $0.min, "max": $0.max] },
        ]
        if let name = encoding(ofRaw: c.rawEncoding) { map["encoding"] = name }
        return map
    }

    /// The device's active format and the frame rate it is set to, for the
    /// initialize result (`CameraDesktopActiveCaptureFormat`).
    static func activeMap(_ device: AVCaptureDevice) -> [String: Any] {
        var map = map(candidate(device.activeFormat))
        let duration = device.activeVideoMinFrameDuration
        if duration.isValid && duration.value > 0 {
            map["frameRate"] = Double(duration.timescale) / Double(duration.value)
        }
        return map
    }
}
