import AVFoundation
import FlutterMacOS
import QuartzCore

// ImageStreamFFI lives in ImageStreamFFI.swift.

/// Manages a single camera session, AVCaptureSession lifecycle, preview texture,
/// photo capture, video recording, and image streaming.
///
/// One CameraSession instance exists per active camera (identified by cameraId).
class CameraSession: NSObject {
    let cameraId: Int
    private(set) var textureId: Int64 = -1

    private let config: CameraConfig
    private var captureSession: AVCaptureSession?
    private var videoDevice: AVCaptureDevice?
    private var videoOutput: AVCaptureVideoDataOutput?
    private var audioOutput: AVCaptureAudioDataOutput?
    private var texture: CameraTexture?
    private weak var textureRegistry: FlutterTextureRegistry?
    private weak var methodChannel: FlutterMethodChannel?

    private let captureQueue = DispatchQueue(label: "com.hugocornellier.camera_desktop.capture")
    private let audioQueue = DispatchQueue(label: "com.hugocornellier.camera_desktop.audio")
    private let sessionQueue = DispatchQueue(label: "com.hugocornellier.camera_desktop.session")
    private let bufferLock = UnfairLock()
    private let flagsLock = UnfairLock()

    private var lastTextureNotification: CFTimeInterval = 0
    private let textureNotificationInterval: CFTimeInterval = 1.0 / 120.0

    private var recordHandler = RecordHandler()
    private let imageStreamFFI = ImageStreamFFI()
    private var _previewPaused = false
    private var _imageStreaming = false
    private var _isDisposed = false
    private var latestBuffer: CVPixelBuffer?

    private var previewPaused: Bool {
        get { flagsLock.lock(); defer { flagsLock.unlock() }; return _previewPaused }
        set { flagsLock.lock(); _previewPaused = newValue; flagsLock.unlock() }
    }

    private var imageStreaming: Bool {
        get { flagsLock.lock(); defer { flagsLock.unlock() }; return _imageStreaming }
        set { flagsLock.lock(); _imageStreaming = newValue; flagsLock.unlock() }
    }

    /// Pixel format of the video output, chosen by `initialize`'s
    /// `imageFormatGroup` (BGRA unless `yuv420` is requested).
    private var pixelFormat: OSType = kCVPixelFormatType_32BGRA

    private var pixelFormatName: String {
        pixelFormat == kCVPixelFormatType_32BGRA ? "BGRA" : "NV12"
    }

    private var actualWidth: Int = 0
    private var actualHeight: Int = 0
    private var firstFrameReceived = false

    /// Pending initialization result callback, called when the first frame arrives.
    private var pendingInitResult: FlutterResult?

    /// Whether the app asked to hold the frame rate (`CameraDesktopSettings.fixedFrameRate`).
    private var fixedFrameRateRequested = false
    /// Whether the rate is held, checked at the first frame and reported to
    /// Dart with it.
    private var frameRateFixed = false
    /// The capture format the app asked for (`CameraDesktopSettings.captureFormat`).
    private var captureFormatRequest: CaptureFormatChooser.Request?
    /// Whether frames are mirrored from the start (`CameraDesktopSettings.mirror`).
    private var mirrorRequested = true
    /// Crops pictures and recordings, not the preview or the image stream
    /// (`CameraDesktopSettings.squareSize`); nil to keep the whole frame.
    private var squareCrop: SquareCrop?
    /// The microphone the app chose (`CameraDesktopSettings.microphoneId`), or
    /// nil for the system's default. Internal, for tests.
    var microphoneId: String?
    /// The chosen microphone, once the session has it. Its `isConnected` never
    /// turns true again: plugged back in, the microphone is another device.
    private var microphone: AVCaptureDevice?

    struct CameraConfig {
        let deviceId: String
        let resolutionPreset: Int
        let enableAudio: Bool
        let targetFps: Int
        let targetBitrate: Int
        let audioBitrate: Int
        /// The frame rate the app asked for (`MediaSettings.fps`), or nil to
        /// keep the camera's own. See `applyFrameRate`.
        var requestedFps: Double? = nil
    }

    init(cameraId: Int, config: CameraConfig,
         textureRegistry: FlutterTextureRegistry,
         methodChannel: FlutterMethodChannel) {
        self.cameraId = cameraId
        self.config = config
        self.textureRegistry = textureRegistry
        self.methodChannel = methodChannel
        super.init()
    }

    // MARK: - Texture Registration

    /// Registers a FlutterTexture and returns the texture ID.
    func registerTexture() -> Int64 {
        let tex = CameraTexture()
        texture = tex
        guard let registry = textureRegistry else { return -1 }
        textureId = registry.register(tex)
        return textureId
    }

    // MARK: - Initialization

    /// Maps a Dart `ImageFormatGroup` name to the video output's pixel format,
    /// like `camera_avfoundation`: `yuv420` selects 4:2:0 bi-planar (NV12),
    /// video range (`420v`, luma 16-235) unless [fullRange] (`420f`, luma
    /// 0-255, from `CameraDesktopSettings.yuv420Range`); anything else,
    /// including `unknown` and unsupported groups, selects BGRA.
    static func pixelFormat(forImageFormatGroup group: String?, fullRange: Bool = false) -> OSType {
        guard group == "yuv420" else { return kCVPixelFormatType_32BGRA }
        return fullRange
            ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
            : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
    }

    /// Initializes the AVCaptureSession. Responds asynchronously when the first frame arrives.
    ///
    /// With [fixedFrameRate] the camera may not slow down below its frame
    /// rate in dim light (see `applyFrameRate`). Frames are mirrored unless
    /// [mirror] is false. With [squareCrop], pictures and recordings are square.
    /// With [microphoneId], fails unless that microphone can record; it is
    /// ignored without `enableAudio`.
    func initialize(pixelFormat: OSType = kCVPixelFormatType_32BGRA,
                    fixedFrameRate: Bool = false,
                    captureFormat: CaptureFormatChooser.Request? = nil,
                    mirror: Bool = true,
                    squareCrop: SquareCrop? = nil,
                    microphoneId: String? = nil,
                    result: @escaping FlutterResult) {
        self.pixelFormat = pixelFormat
        self.fixedFrameRateRequested = fixedFrameRate
        self.captureFormatRequest = captureFormat
        self.mirrorRequested = mirror
        self.squareCrop = squareCrop
        self.microphoneId = config.enableAudio ? microphoneId : nil
        AVCaptureDevice.requestAccess(for: .video) { [weak self] granted in
            guard let self = self else { return }
            if !granted {
                DispatchQueue.main.async {
                    result(FlutterError(code: "permission_denied",
                                        message: "Camera permission was denied",
                                        details: nil))
                }
                return
            }
            self.sessionQueue.async {
                self.setupSession(result: result)
            }
        }
    }

    /// Internal, for tests.
    func setupSession(result: @escaping FlutterResult) {
        let session = AVCaptureSession()

        // Exactly the chosen microphone, checked before the camera is touched.
        microphone = nil
        if let id = microphoneId {
            guard let chosen = AVCaptureDevice.captureDevices(mediaType: .audio)
                .first(where: { $0.uniqueID == id }) else {
                DispatchQueue.main.async {
                    result(FlutterError(code: "microphone_unavailable",
                                        message: "There is no microphone \(id)",
                                        details: nil))
                }
                return
            }
            microphone = chosen
        }

        // Find the video device FIRST so we can validate preset support against it.
        let devices = AVCaptureDevice.captureDevices(mediaType: .video)
        let exactMatch = devices.first(where: { $0.uniqueID == config.deviceId })
        if exactMatch == nil {
        }
        guard let device = exactMatch ?? devices.first else {
            DispatchQueue.main.async {
                result(FlutterError(code: "no_camera",
                                    message: "No camera device found for ID: \(self.config.deviceId)",
                                    details: nil))
            }
            return
        }
        videoDevice = device

        // The resolution preset, or a capture format request, selects one of
        // the device's own formats below; the session preset only matters
        // until then. A small session preset such as .low can throttle a
        // large format's frame rate, and .high limits none.
        if session.canSetSessionPreset(.high) {
            session.sessionPreset = .high
        }

        // Configure device.
        do {
            try device.lockForConfiguration()
            if device.isFocusModeSupported(.continuousAutoFocus) {
                device.focusMode = .continuousAutoFocus
            }
            if device.isExposureModeSupported(.continuousAutoExposure) {
                device.exposureMode = .continuousAutoExposure
            }
            device.unlockForConfiguration()
        } catch {
            // Non-fatal, continue with default settings.
        }

        // Add video input.
        do {
            let videoInput = try AVCaptureDeviceInput(device: device)
            let canAdd = session.canAddInput(videoInput)
            guard canAdd else {
                DispatchQueue.main.async {
                    result(FlutterError(code: "input_failed",
                                        message: "canAddInput returned false for device=\(device.uniqueID) preset=\(self.config.resolutionPreset) format=\(self.pixelFormatName)",
                                        details: nil))
                }
                return
            }
            session.addInput(videoInput)
        } catch {
            let message = error.localizedDescription
            DispatchQueue.main.async {
                result(FlutterError(code: "input_failed",
                                    message: "Failed to create video input: \(message)",
                                    details: nil))
            }
            return
        }

        // Add audio input if enabled.
        if let microphone = microphone {
            do {
                try CameraSession.addMicrophone(microphone, to: session)
            } catch {
                let message = error.localizedDescription
                DispatchQueue.main.async {
                    result(FlutterError(code: "microphone_unavailable",
                                        message: "Could not open the microphone "
                                            + "\(microphone.uniqueID): \(message)",
                                        details: nil))
                }
                return
            }
        } else if config.enableAudio {
            // The first listed device can be a virtual one that records silence.
            let audioDevice = AVCaptureDevice.default(for: .audio)
                ?? AVCaptureDevice.captureDevices(mediaType: .audio).first
            if let audioDevice = audioDevice {
                do {
                    let audioInput = try AVCaptureDeviceInput(device: audioDevice)
                    if session.canAddInput(audioInput) {
                        session.addInput(audioInput)
                    }
                } catch {
                    // Non-fatal, continue without audio.
                }
            }
        }

        // Add video output.
        let vOutput = AVCaptureVideoDataOutput()
        vOutput.alwaysDiscardsLateVideoFrames = true
        vOutput.videoSettings = [
            kCVPixelBufferPixelFormatTypeKey as String: pixelFormat,
        ]
        vOutput.setSampleBufferDelegate(self, queue: captureQueue)
        let canAddOutput = session.canAddOutput(vOutput)
        guard canAddOutput else {
            DispatchQueue.main.async {
                result(FlutterError(code: "output_failed",
                                    message: "canAddOutput returned false for device=\(device.uniqueID) preset=\(self.config.resolutionPreset) format=\(self.pixelFormatName)",
                                    details: nil))
            }
            return
        }
        session.addOutput(vOutput)
        videoOutput = vOutput

        // Select the device format the request asks for, else the one the
        // resolution preset selects (CaptureFormatChooser.presetFormat, the
        // same rule as Linux and Windows), and deliver frames at its own
        // size. macOS otherwise keeps the device's active format whatever
        // the session preset.
        var heldForFormat = false
        // The frame rate to run at: the request's, else MediaSettings.fps.
        let frameRate = captureFormatRequest?.frameRate ?? config.requestedFps
        let candidates = device.formats.map(CaptureFormatChooser.candidate)
        let chosenFormat: Int?
        if let request = captureFormatRequest {
            // Exactly the requested format.
            guard let i = CaptureFormatChooser.requestedFormat(
                candidates, request, frameRate: frameRate) else {
                let encoding = (request.rawEncoding ?? request.encoding).map { " \($0)" } ?? ""
                DispatchQueue.main.async {
                    result(FlutterError(
                        code: "capture_format_unavailable",
                        message: "The camera has no \(request.width)x\(request.height)"
                            + "\(encoding) capture format",
                        details: nil))
                }
                return
            }
            chosenFormat = i
        } else {
            chosenFormat = CaptureFormatChooser.presetFormat(
                candidates, preset: config.resolutionPreset, frameRate: frameRate)
        }
        selectFormat: if let i = chosenFormat {
            do {
                try device.lockForConfiguration()
            } catch {
                // A preset keeps the device's current format; a request
                // can't be met without the lock.
                if captureFormatRequest == nil { break selectFormat }
                let message = error.localizedDescription
                DispatchQueue.main.async {
                    result(FlutterError(code: "capture_format_failed",
                                        message: "Could not configure the camera: \(message)",
                                        details: nil))
                }
                return
            }
            let format = device.formats[i]
            device.activeFormat = format
            heldForFormat = true
            let dims = CMVideoFormatDescriptionGetDimensions(format.formatDescription)
            vOutput.videoSettings = [
                kCVPixelBufferPixelFormatTypeKey as String: pixelFormat,
                kCVPixelBufferWidthKey as String: Int(dims.width),
                kCVPixelBufferHeightKey as String: Int(dims.height),
            ]
        }

        // Run the camera at the frame rate the app asked for, within the
        // chosen format, and hold it there if asked. Like the format, it must
        // be set with the lock held until the session starts.
        if frameRate != nil || fixedFrameRateRequested,
           heldForFormat || (try? device.lockForConfiguration()) != nil {
            heldForFormat = true
            CameraSession.applyFrameRate(frameRate, fixed: fixedFrameRateRequested,
                                         to: device)
        }

        // Mirror at the capture source so all consumers get mirrored frames
        // (unless the app asked not to). Set before the session starts:
        // changing it later makes the session reconfigure (see `setMirror`).
        if let connection = vOutput.connection(with: .video) {
            if connection.isVideoMirroringSupported {
                connection.automaticallyAdjustsVideoMirroring = false
                connection.isVideoMirrored = mirrorRequested
            }
        } else {
        }

        // Add audio output if enabled.
        if config.enableAudio {
            let aOutput = AVCaptureAudioDataOutput()
            aOutput.setSampleBufferDelegate(self, queue: audioQueue)
            if session.canAddOutput(aOutput) {
                session.addOutput(aOutput)
            }
            audioOutput = aOutput
        }

        // Subscribe to runtime error and interruption notifications.
        let nc = NotificationCenter.default
        nc.addObserver(self,
                       selector: #selector(sessionRuntimeError(_:)),
                       name: .AVCaptureSessionRuntimeError,
                       object: session)
        nc.addObserver(self,
                       selector: #selector(sessionWasInterrupted(_:)),
                       name: .AVCaptureSessionWasInterrupted,
                       object: session)
        nc.addObserver(self,
                       selector: #selector(sessionInterruptionEnded(_:)),
                       name: .AVCaptureSessionInterruptionEnded,
                       object: session)

        if let microphone = microphone {
            nc.addObserver(self,
                           selector: #selector(microphoneWasDisconnected(_:)),
                           name: .AVCaptureDeviceWasDisconnected,
                           object: microphone)
        }

        captureSession = session
        pendingInitResult = result
        firstFrameReceived = false

        squareCrop?.warmUp()

        // Start running, the first frame callback will respond to the pending result.
        session.startRunning()
        // Held until now: starting the session otherwise re-applies the preset's format.
        if heldForFormat { device.unlockForConfiguration() }

        // Timeout: if no frame arrives in 15 seconds, fail.
        DispatchQueue.main.asyncAfter(deadline: .now() + 15.0) { [weak self] in
            guard let self = self, let pending = self.pendingInitResult else { return }
            self.pendingInitResult = nil
            pending(FlutterError(code: "initialization_timeout",
                                 message: "Camera initialization timed out, no frames received",
                                 details: nil))
        }
    }

    /// Records [session]'s sound from [microphone] (internal, for tests).
    static func addMicrophone(_ microphone: AVCaptureDevice,
                              to session: AVCaptureSession) throws {
        let input = try AVCaptureDeviceInput(device: microphone)
        guard session.canAddInput(input) else {
            throw NSError(domain: "camera_desktop", code: -1, userInfo: [
                NSLocalizedDescriptionKey: "the camera session can't use it",
            ])
        }
        session.addInput(input)
    }

    /// Reports an error of the running camera (`onCameraError` in Dart).
    private func sendError(_ description: String) {
        DispatchQueue.main.async { [weak self] in
            guard let self = self else { return }
            self.methodChannel?.invokeMethod("cameraError", arguments: [
                "cameraId": self.cameraId,
                "description": description,
            ])
        }
    }

    @objc private func microphoneWasDisconnected(_ notification: Notification) {
        guard recordHandler.isRecording else { return }
        audioQueue.async { [recordHandler] in recordHandler.finishAudio() }
        sendError("The chosen microphone stopped, the recording goes on without sound")
    }

    @objc private func sessionRuntimeError(_ notification: Notification) {
        let error = notification.userInfo?[AVCaptureSessionErrorKey] as? NSError
        // The chosen microphone, unplugged: `microphoneWasDisconnected` reports
        // it, and the session goes on.
        if let microphone = microphone, error?.domain == AVFoundationErrorDomain,
           error?.code == AVError.Code.deviceWasDisconnected.rawValue,
           (error?.userInfo[AVErrorDeviceKey] as? AVCaptureDevice)?.uniqueID
               == microphone.uniqueID {
            return
        }
        sendError(error?.localizedDescription ?? "Unknown runtime error")
    }

    @objc private func sessionWasInterrupted(_ notification: Notification) {
        sendError("Camera session interrupted")
    }

    @objc private func sessionInterruptionEnded(_ notification: Notification) {
    }

    // MARK: - Photo Capture

    func takePicture(result: @escaping FlutterResult) {
        bufferLock.lock()
        let buffer = latestBuffer
        bufferLock.unlock()

        guard let buffer = buffer else {
            result(FlutterError(code: "no_frame",
                                message: "No frame available for capture",
                                details: nil))
            return
        }

        let path = PhotoHandler.generatePath(cameraId: cameraId)
        let squareCrop = self.squareCrop
        sessionQueue.async {
            let picture = squareCrop == nil ? buffer : squareCrop?.crop(buffer)
            let success = picture.map { PhotoHandler.takePicture(from: $0, outputPath: path) } ?? false
            DispatchQueue.main.async {
                if success {
                    result(path)
                } else {
                    result(FlutterError(code: "capture_failed",
                                        message: "Failed to write JPEG to disk",
                                        details: nil))
                }
            }
        }
    }

    // MARK: - Video Recording

    func startVideoRecording(result: @escaping FlutterResult) {
        let enableAudio = config.enableAudio

        sessionQueue.async { [self] in
            // Unplugged since initialize: fail instead of recording without sound.
            if let microphone = self.microphone, !microphone.isConnected {
                DispatchQueue.main.async {
                    result(FlutterError(code: "microphone_unavailable",
                                        message: "The microphone \(microphone.uniqueID) is gone",
                                        details: nil))
                }
                return
            }
            do {
                _ = try self.recordHandler.startRecording(
                    width: self.squareCrop?.size ?? self.actualWidth,
                    height: self.squareCrop?.size ?? self.actualHeight,
                    targetFps: self.config.targetFps,
                    targetBitrate: self.config.targetBitrate,
                    audioBitrate: self.config.audioBitrate,
                    enableAudio: enableAudio
                )
                DispatchQueue.main.async { result(nil) }
            } catch {
                let message = error.localizedDescription
                DispatchQueue.main.async {
                    result(FlutterError(code: "recording_failed",
                                        message: "Failed to start recording: \(message)",
                                        details: nil))
                }
            }
        }
    }

    func stopVideoRecording(result: @escaping FlutterResult) {
        guard recordHandler.isRecording else {
            result(FlutterError(code: "not_recording",
                                message: "No recording in progress",
                                details: nil))
            return
        }

        recordHandler.stopRecording { path in
            DispatchQueue.main.async {
                if let path = path {
                    result(path)
                } else {
                    result(FlutterError(code: "recording_failed",
                                        message: "Failed to finalize recording",
                                        details: nil))
                }
            }
        }
    }

    // MARK: - Image Streaming

    func startImageStream() {
        imageStreaming = true
    }

    /// Stops image streaming and reclaims the shared FFI buffers.
    ///
    /// `completion` is invoked (on the main queue) only AFTER the buffers have
    /// actually been freed, so the Dart-side `await stopImageStream` resolves
    /// only once the memory is gone. This is what closes the fast stop/restart
    /// window: were the reply sent before the free ran, a freshly-started
    /// poller could obtain — and then read — a buffer this stop is about to
    /// deallocate (stale frame / use-after-free).
    ///
    /// The free is serialized onto the capture queue so it can never race an
    /// in-flight writeFrame(): captureOutput() runs on this same serial queue,
    /// and future callbacks observe imageStreaming == false and skip
    /// writeFrame() entirely, so by the time this block runs no writer is
    /// active and none will start.
    func stopImageStream(completion: @escaping () -> Void) {
        imageStreaming = false
        captureQueue.async { [weak self] in
            self?.imageStreamFFI.releaseBuffers()
            DispatchQueue.main.async {
                completion()
            }
        }
    }

    // MARK: - FFI Image Stream Access

    func getImageStreamBufferPointer() -> UnsafeMutableRawPointer? {
        return imageStreamFFI.getBufferPointer()
    }

    func registerImageStreamCallback(_ callback: @convention(c) (Int32) -> Void) {
        imageStreamFFI.registerCallback(callback)
    }

    func unregisterImageStreamCallback() {
        imageStreamFFI.unregisterCallback()
    }

    // MARK: - Preview Control

    func pausePreview() {
        previewPaused = true
    }

    func resumePreview() {
        previewPaused = false
    }

    // MARK: - Mirror Control

    /// Whether the video connection mirrors frames (internal, for tests).
    var isMirrored: Bool {
        sessionQueue.sync { videoOutput?.connection(with: .video)?.isVideoMirrored ?? false }
    }

    /// Toggles horizontal mirroring on the live video output connection.
    /// Can be called while the session is running, no restart needed.
    /// Calls [completion] on the session queue once it is applied.
    ///
    /// Changing a running connection makes the session reconfigure, which
    /// re-applies its preset's format and frame rate. The camera's format and
    /// frame durations (from the preset, `captureFormat`, `MediaSettings.fps`
    /// and `fixedFrameRate`) are kept: the change is made with the device's
    /// configuration lock held, and anything it still changed is set back.
    func setMirror(mirrored: Bool, completion: (() -> Void)? = nil) {
        sessionQueue.async { [self] in
            defer { completion?() }
            guard let connection = self.videoOutput?.connection(with: .video),
                  connection.isVideoMirroringSupported else {
                return
            }
            guard let session = self.captureSession, let device = self.videoDevice,
                  (try? device.lockForConfiguration()) != nil else {
                connection.automaticallyAdjustsVideoMirroring = false
                connection.isVideoMirrored = mirrored
                return
            }
            let format = device.activeFormat
            let minDuration = device.activeVideoMinFrameDuration
            let maxDuration = device.activeVideoMaxFrameDuration
            session.beginConfiguration()
            connection.automaticallyAdjustsVideoMirroring = false
            connection.isVideoMirrored = mirrored
            session.commitConfiguration()
            if device.activeFormat != format { device.activeFormat = format }
            if device.activeVideoMinFrameDuration != minDuration {
                device.activeVideoMinFrameDuration = minDuration
            }
            if device.activeVideoMaxFrameDuration != maxDuration {
                device.activeVideoMaxFrameDuration = maxDuration
            }
            device.unlockForConfiguration()
        }
    }

    // MARK: - Disposal

    /// Disposes the camera session. Safe to call multiple times (idempotent).
    ///
    /// Synchronously unregisters the FFI callback, stops image streaming, stops
    /// the AVCaptureSession (which blocks until all in-flight delegate calls
    /// complete), and tears down the session graph. After this method returns,
    /// the capture queue will not invoke any more callbacks.
    /// Texture unregistration and the cameraClosing event are dispatched to the
    /// main queue as they require UI-thread access.
    func dispose() {
        // Idempotency guard, first caller wins.
        flagsLock.lock()
        if _isDisposed { flagsLock.unlock(); return }
        _isDisposed = true
        _imageStreaming = false
        flagsLock.unlock()


        // Null out the FFI callback under lock, guarantees no in-flight
        // invocation reaches Dart after this returns.
        imageStreamFFI.unregisterCallback()

        // Remove notification observers before stopping the session.
        NotificationCenter.default.removeObserver(self)

        // stopRunning() blocks until all in-flight AVCaptureOutput delegate
        // calls have returned, so after this line captureOutput() cannot fire.
        recordHandler.stopRecording { _ in }
        captureSession?.stopRunning()
        captureSession = nil
        videoDevice = nil
        videoOutput = nil
        audioOutput = nil

        // UI cleanup must happen on the main thread.
        DispatchQueue.main.async { [weak self] in
            guard let self = self else { return }
            if self.texture != nil, let registry = self.textureRegistry {
                registry.unregisterTexture(self.textureId)
            }
            self.texture = nil
            self.methodChannel?.invokeMethod("cameraClosing", arguments: ["cameraId": self.cameraId])
        }
    }
}

// MARK: - AVCaptureVideoDataOutputSampleBufferDelegate & AVCaptureAudioDataOutputSampleBufferDelegate

extension CameraSession: AVCaptureVideoDataOutputSampleBufferDelegate,
                          AVCaptureAudioDataOutputSampleBufferDelegate {

    func captureOutput(_ output: AVCaptureOutput,
                       didOutput sampleBuffer: CMSampleBuffer,
                       from connection: AVCaptureConnection) {

        // Route audio buffers to the record handler.
        if output == audioOutput {
            recordHandler.appendAudioBuffer(sampleBuffer)
            return
        }

        // Video frame handling.
        guard let pixelBuffer = CMSampleBufferGetImageBuffer(sampleBuffer) else {
            return
        }

        let width = CVPixelBufferGetWidth(pixelBuffer)
        let height = CVPixelBufferGetHeight(pixelBuffer)

        // Store the latest buffer for photo capture.
        bufferLock.lock()
        latestBuffer = pixelBuffer
        bufferLock.unlock()

        // Handle first-frame initialization response.
        let isFirstFrame = !firstFrameReceived
        if isFirstFrame {
            firstFrameReceived = true
            // Checked now: right after being set, the limits can still read
            // as the format's (for example 30-15 fps) until the session runs.
            if fixedFrameRateRequested, let device = videoDevice {
                frameRateFixed = CameraSession.holdsFrameRate(
                    isExternal: CameraSession.isExternal(device),
                    minFrameDuration: device.activeVideoMinFrameDuration,
                    maxFrameDuration: device.activeVideoMaxFrameDuration)
            }
            let frameRateFixed = self.frameRateFixed
            actualWidth = width
            actualHeight = height

            var reply: [String: Any] = [
                "previewWidth": Double(width),
                "previewHeight": Double(height),
                "frameRateFixed": frameRateFixed,
            ]
            if let device = videoDevice {
                reply["captureFormat"] = CaptureFormatChooser.activeMap(device)
            }
            DispatchQueue.main.async { [weak self] in
                guard let self = self, let pending = self.pendingInitResult else { return }
                self.pendingInitResult = nil
                pending(reply)
            }
        }

        // Update the texture for Flutter preview.
        if !previewPaused || isFirstFrame {
            texture?.update(buffer: pixelBuffer)
            let now = CACurrentMediaTime()
            if isFirstFrame || (now - lastTextureNotification) >= textureNotificationInterval {
                lastTextureNotification = now
                DispatchQueue.main.async { [weak self] in
                    guard let self = self, let registry = self.textureRegistry else { return }
                    registry.textureFrameAvailable(self.textureId)
                }
            }
        }

        // Append to recording if active.
        if let squareCrop = squareCrop {
            if recordHandler.isRecording, let square = squareCrop.crop(sampleBuffer) {
                recordHandler.appendVideoBuffer(square)
            }
        } else {
            recordHandler.appendVideoBuffer(sampleBuffer)
        }

        // Send frame to Dart image stream if active.
        if imageStreaming {
            if imageStreamFFI.hasCallback {
                imageStreamFFI.writeFrame(pixelBuffer: pixelBuffer, cameraId: cameraId)
            } else {
                sendFrameOverMethodChannel(pixelBuffer, width: width, height: height)
            }
        }
    }

    /// Image stream fallback when the FFI fast path is unavailable: copies the
    /// frame into a MethodChannel message. Packed (BGRA) frames send one
    /// `bytes`/`bytesPerRow` pair; planar (NV12) frames send `formatCode` and a
    /// `planes` list, like `camera_avfoundation`. Internal (not private) so
    /// the example's RunnerTests can check the message.
    func sendFrameOverMethodChannel(_ pixelBuffer: CVPixelBuffer, width: Int, height: Int) {
        CVPixelBufferLockBaseAddress(pixelBuffer, .readOnly)
        defer { CVPixelBufferUnlockBaseAddress(pixelBuffer, .readOnly) }
        var arguments: [String: Any] = [
            "cameraId": cameraId,
            "width": width,
            "height": height,
        ]
        if CVPixelBufferIsPlanar(pixelBuffer) {
            var planes: [[String: Any]] = []
            for i in 0..<CVPixelBufferGetPlaneCount(pixelBuffer) {
                guard let base = CVPixelBufferGetBaseAddressOfPlane(pixelBuffer, i) else { return }
                let bytesPerRow = CVPixelBufferGetBytesPerRowOfPlane(pixelBuffer, i)
                let planeHeight = CVPixelBufferGetHeightOfPlane(pixelBuffer, i)
                planes.append([
                    "bytes": FlutterStandardTypedData(
                        bytes: Data(bytes: base, count: bytesPerRow * planeHeight)),
                    "bytesPerRow": bytesPerRow,
                    "width": CVPixelBufferGetWidthOfPlane(pixelBuffer, i),
                    "height": planeHeight,
                ])
            }
            arguments["formatCode"] = Int(CVPixelBufferGetPixelFormatType(pixelBuffer))
            arguments["planes"] = planes
        } else {
            guard let baseAddress = CVPixelBufferGetBaseAddress(pixelBuffer) else { return }
            let bytesPerRow = CVPixelBufferGetBytesPerRow(pixelBuffer)
            arguments["bytesPerRow"] = bytesPerRow
            arguments["bytes"] = FlutterStandardTypedData(
                bytes: Data(bytes: baseAddress, count: bytesPerRow * height))
        }
        DispatchQueue.main.async { [weak self] in
            self?.methodChannel?.invokeMethod("imageStreamFrame", arguments: arguments)
        }
    }
}

// MARK: - Frame rate

extension CameraSession {
    /// The supported frame rate to use for a [requested] one, and the index
    /// of its range in [ranges]: the requested rate when a range contains it,
    /// else the highest supported rate below it, else (when it is below every
    /// range) the lowest supported rate. Nil when there are no ranges.
    ///
    /// Rates within 0.01 of a range count as inside it (29.97 and the like).
    static func supportedFrameRate(
        _ requested: Double,
        in ranges: [(min: Double, max: Double)]
    ) -> (rate: Double, range: Int)? {
        if let i = ranges.firstIndex(where: {
            requested >= $0.min - 0.01 && requested <= $0.max + 0.01
        }) {
            return (min(max(requested, ranges[i].min), ranges[i].max), i)
        }
        let below = ranges.indices.filter { ranges[$0].max < requested }
        if let i = below.max(by: { ranges[$0].max < ranges[$1].max }) {
            return (ranges[i].max, i)
        }
        if let i = ranges.indices.min(by: { ranges[$0].min < ranges[$1].min }) {
            return (ranges[i].min, i)
        }
        return nil
    }

    /// Sets [device]'s frame rate (its configuration lock held) to the
    /// supported rate for [requested] in its active format (see
    /// `supportedFrameRate`), or keeps the format's rate when nil.
    ///
    /// The rate is the most the camera delivers: within a range such as
    /// 15-30 fps the camera may still slow down in dim light, to expose
    /// longer, unless [fixed], which sets the slowest rate to the same.
    static func applyFrameRate(_ requested: Double?, fixed: Bool = false,
                               to device: AVCaptureDevice) {
        guard let requested = requested else {
            if fixed {
                let duration = device.activeVideoMinFrameDuration
                device.activeVideoMaxFrameDuration = duration
            }
            return
        }
        let format = device.activeFormat
        // Some cameras (an iPhone as Continuity Camera) keep the rate they last
        // ran at, ignoring new durations, while their format stays the same.
        // Switching to another format and back makes them take the new rate.
        if let other = device.formats.first(where: { $0 != format }) {
            device.activeFormat = other
            device.activeFormat = format
        }

        let ranges = format.videoSupportedFrameRateRanges
        guard let (rate, i) = supportedFrameRate(
            requested, in: ranges.map { ($0.minFrameRate, $0.maxFrameRate) })
        else { return }
        let range = ranges[i]
        // At a range's ends, use its own durations: some USB cameras report
        // 60 fps as 1000000/60000240 s and throw (an Objective-C exception,
        // which crashes the app) on a plain 1/60.
        let duration: CMTime
        if abs(range.maxFrameRate - rate) < 0.01 {
            duration = range.minFrameDuration
        } else if abs(range.minFrameRate - rate) < 0.01 {
            duration = range.maxFrameDuration
        } else {
            duration = CMTime(value: 1000, timescale: CMTimeScale((rate * 1000).rounded()))
        }
        device.activeVideoMinFrameDuration = duration
        device.activeVideoMaxFrameDuration = fixed ? duration : range.maxFrameDuration
    }

    /// Whether a camera holds its frame rate: its slowest rate equals its
    /// fastest, and AVFoundation controls its exposure. An external (USB)
    /// camera's own auto exposure can still lower its rate in dim light (the
    /// UVC auto exposure priority control, which macOS does not expose).
    static func holdsFrameRate(isExternal: Bool, minFrameDuration: CMTime,
                               maxFrameDuration: CMTime) -> Bool {
        !isExternal && minFrameDuration.isValid
            && CMTimeCompare(minFrameDuration, maxFrameDuration) == 0
    }

    /// Whether [device] is an external camera (USB and the like).
    static func isExternal(_ device: AVCaptureDevice) -> Bool {
        if #available(macOS 14.0, *) {
            return device.deviceType == .external
        }
        return device.deviceType == .externalUnknown
    }
}
