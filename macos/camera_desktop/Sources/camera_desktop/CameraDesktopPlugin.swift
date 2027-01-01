import FlutterMacOS
import AVFoundation

/// Flutter plugin entry point for camera_desktop on macOS.
///
/// Routes MethodChannel calls to the appropriate CameraSession instance.
/// Speaks the exact same protocol as the Linux native side so the shared
/// Dart CameraDesktopPlugin class works on both platforms.
public class CameraDesktopPlugin: NSObject, FlutterPlugin, NSApplicationDelegate {
    private var sessions: [Int: CameraSession] = [:]
    private let sessionsLock = UnfairLock()
    private var nextCameraId = 1
    private let textureRegistry: FlutterTextureRegistry
    private let methodChannel: FlutterMethodChannel

    /// The controls of USB cameras; tests replace it.
    var usbCameras = UvcCameras.shared
    /// The cameras whose controls were set through this plugin: those it
    /// restores. Other engines in the app have their own plugin and cameras.
    private var controlledCameras: Set<String> = []
    /// Set when the app closes: requests for controls that wait then are
    /// dropped, so that restoring comes at once.
    private let closing = StopFlag()

    init(textureRegistry: FlutterTextureRegistry, methodChannel: FlutterMethodChannel) {
        self.textureRegistry = textureRegistry
        self.methodChannel = methodChannel
        super.init()
    }

    public static func register(with registrar: FlutterPluginRegistrar) {
        let channel = FlutterMethodChannel(
            name: "plugins.flutter.io/camera_desktop",
            binaryMessenger: registrar.messenger
        )
        let instance = CameraDesktopPlugin(
            textureRegistry: registrar.textures,
            methodChannel: channel
        )
        registrar.addMethodCallDelegate(instance, channel: channel)
        registrar.addApplicationDelegate(instance)
    }

    deinit {
        disposeAllSessions()
    }

    /// Called by the Flutter engine when it is being detached/destroyed.
    ///
    /// Note: on macOS this does NOT reliably fire during hot restart, but it
    /// may fire during other teardown paths. Kept as defense-in-depth.
    public func detachFromEngine(for registrar: FlutterPluginRegistrar) {
        disposeAllSessions()
    }

    /// Called by Flutter's app delegate when the app quits. (On iOS, plugins
    /// get `applicationWillTerminate` instead, which is never called here.)
    public func handleWillTerminate(_ notification: Notification) {
        disposeAllSessions()
    }

    private func disposeAllSessions() {
        sessionsLock.lock()
        let snapshot = sessions
        sessions.removeAll()
        sessionsLock.unlock()

        for (cameraId, session) in snapshot {
            ImageStreamHandleBridge.releaseHandles(forCameraId: cameraId)
            session.dispose()
        }
        closing.set()
        usbCameras.restoreAndWait(controlledCameras)
    }

    public func handle(_ call: FlutterMethodCall, result: @escaping FlutterResult) {
        switch call.method {
        case "availableCameras":
            handleAvailableCameras(result: result)
        case "availableMicrophones":
            handleAvailableMicrophones(result: result)
        case "getPlatformCapabilities":
            handleGetPlatformCapabilities(result: result)
        case "supportsCaptureFormatSelection":
            // Every macOS camera lists its formats (AVCaptureDevice.formats).
            result(true)
        case "availableCaptureFormats":
            handleAvailableCaptureFormats(call: call, result: result)
        case "cameraControls":
            handleCameraControls(call: call, result: result)
        case "setCameraControl":
            handleSetCameraControl(call: call, result: result)
        case "setCameraControls":
            handleSetCameraControls(call: call, result: result)
        case "create":
            handleCreate(call: call, result: result)
        case "initialize":
            handleInitialize(call: call, result: result)
        case "takePicture":
            handleTakePicture(call: call, result: result)
        case "startVideoRecording":
            handleStartVideoRecording(call: call, result: result)
        case "stopVideoRecording":
            handleStopVideoRecording(call: call, result: result)
        case "startImageStream":
            handleStartImageStream(call: call, result: result)
        case "stopImageStream":
            handleStopImageStream(call: call, result: result)
        case "pausePreview":
            handlePausePreview(call: call, result: result)
        case "resumePreview":
            handleResumePreview(call: call, result: result)
        case "setMirror":
            handleSetMirror(call: call, result: result)
        case "dispose":
            handleDispose(call: call, result: result)
        default:
            result(FlutterMethodNotImplemented)
        }
    }

    // MARK: - Method Handlers

    private func handleGetPlatformCapabilities(result: @escaping FlutterResult) {
        result([
            "supportsMirrorControl": true,
            "supportsVideoFpsControl": true,
            "supportsVideoBitrateControl": true,
            "supportsAudioBitrateControl": true,
            "supportsCameraControls": true,
        ])
    }

    private func handleAvailableCameras(result: @escaping FlutterResult) {
        DispatchQueue.global(qos: .userInitiated).async {
            let devices = DeviceEnumerator.enumerateDevices()
            let list = devices.map { device -> [String: Any] in
                return [
                    "name": device.name,
                    "lensDirection": device.lensDirection,
                    "sensorOrientation": device.sensorOrientation,
                ]
            }
            DispatchQueue.main.async {
                result(list)
            }
        }
    }

    private func handleAvailableMicrophones(result: @escaping FlutterResult) {
        DispatchQueue.global(qos: .userInitiated).async {
            let list = DeviceEnumerator.enumerateMicrophones().map {
                ["id": $0.id, "name": $0.name, "isDefault": $0.isDefault] as [String: Any]
            }
            DispatchQueue.main.async {
                result(list)
            }
        }
    }

    /// The formats a camera offers, in its own order
    /// (`CameraDesktopPlugin.availableCaptureFormats`).
    private func handleAvailableCaptureFormats(call: FlutterMethodCall,
                                               result: @escaping FlutterResult) {
        guard let name = (call.arguments as? [String: Any])?["cameraName"] as? String,
              let deviceId = DeviceEnumerator.extractDeviceId(from: name) else {
            result(FlutterError(code: "invalid_camera_name",
                                message: "Could not extract device ID from camera name",
                                details: nil))
            return
        }
        DispatchQueue.global(qos: .userInitiated).async {
            let device = AVCaptureDevice.captureDevices(mediaType: .video)
                .first(where: { $0.uniqueID == deviceId })
            let formats = device?.formats
                .map { CaptureFormatChooser.map(CaptureFormatChooser.candidate($0)) }
            DispatchQueue.main.async {
                if let formats = formats {
                    result(formats)
                } else {
                    result(FlutterError(code: "no_camera",
                                        message: "No camera device found for ID: \(deviceId)",
                                        details: nil))
                }
            }
        }
    }

    /// The image controls of a USB camera; none for other cameras
    /// (`CameraDesktopPlugin.cameraControls`).
    private func handleCameraControls(call: FlutterMethodCall, result: @escaping FlutterResult) {
        guard let name = (call.arguments as? [String: Any])?["cameraName"] as? String,
              let deviceId = DeviceEnumerator.extractDeviceId(from: name) else {
            result(FlutterError(code: "invalid_camera_name",
                                message: "Could not extract device ID from camera name",
                                details: nil))
            return
        }
        usbCameras.with(deviceId, unless: closing) { controls in
            let list = controls?.ranges().map(\.map) ?? []
            DispatchQueue.main.async { result(list) }
        }
    }

    private func handleSetCameraControl(call: FlutterMethodCall, result: @escaping FlutterResult) {
        guard let args = call.arguments as? [String: Any],
              let control = args["control"] as? String,
              let value = args["value"] as? Int else {
            result(FlutterError(code: "invalid_args",
                                message: "Missing control or value",
                                details: nil))
            return
        }
        withControls(call: call, result: result) { controls in
            try Self.naming(control, value) { try controls.set(control, to: value) }
        }
    }

    private func handleSetCameraControls(call: FlutterMethodCall, result: @escaping FlutterResult) {
        guard let args = call.arguments as? [String: Any],
              let names = args["controls"] as? [String],
              let values = args["values"] as? [Int], names.count == values.count else {
            result(FlutterError(code: "invalid_args",
                                message: "Missing controls or values",
                                details: nil))
            return
        }
        withControls(call: call, result: result) { [closing] controls in
            for (control, value) in zip(names, values) {
                try Self.naming(control, value) {
                    if closing.isSet { throw UvcControls.Failure.refused }
                    try controls.send(control, value)
                }
            }
            return nil
        }
    }

    /// A failure of one control, with its name and value.
    private struct ControlFailure: Error {
        let control: String
        let value: Int
        let cause: Error
    }

    private static func naming<T>(_ control: String, _ value: Int, _ work: () throws -> T) throws -> T {
        do { return try work() } catch {
            throw ControlFailure(control: control, value: value, cause: error)
        }
    }

    /// Replies with what [work] returns for the camera's controls, which it
    /// may set. [work] must not hold the plugin: it would then be freed on the
    /// cameras' queue when the engine goes away meanwhile.
    private func withControls(call: FlutterMethodCall, result: @escaping FlutterResult,
                              _ work: @escaping (UvcControls) throws -> Any?) {
        guard let name = (call.arguments as? [String: Any])?["cameraName"] as? String,
              let deviceId = DeviceEnumerator.extractDeviceId(from: name) else {
            result(FlutterError(code: "invalid_camera_name",
                                message: "Could not extract device ID from camera name",
                                details: nil))
            return
        }
        controlledCameras.insert(deviceId)
        usbCameras.with(deviceId, unless: closing) { controls in
            var reply: Any?
            do {
                guard let controls = controls else { throw UvcControls.Failure.unavailable }
                reply = try work(controls)
            } catch {
                let failure = error as? ControlFailure
                let control = failure?.control ?? "of this kind", value = failure?.value ?? 0
                switch (failure?.cause ?? error) as? UvcControls.Failure {
                case .unavailable:
                    reply = FlutterError(code: "camera_control_unavailable",
                                         message: "The camera has no control \(control)", details: nil)
                case .outOfRange:
                    reply = FlutterError(code: "camera_control_out_of_range",
                                         message: "\(value) is outside the range of \(control)",
                                         details: nil)
                default:
                    reply = FlutterError(code: "camera_control_failed",
                                         message: "The camera refused \(value) for \(control)",
                                         details: nil)
                }
            }
            DispatchQueue.main.async { result(reply) }
        }
    }

    private func handleCreate(call: FlutterMethodCall, result: @escaping FlutterResult) {
        guard let args = call.arguments as? [String: Any],
              let cameraName = args["cameraName"] as? String,
              let resolutionPreset = args["resolutionPreset"] as? Int else {
            result(FlutterError(code: "invalid_args",
                                message: "Missing required arguments for create",
                                details: nil))
            return
        }

        let enableAudio = args["enableAudio"] as? Bool ?? false
        // The camera's frame rate, if the app asked for one (unclamped: the
        // session falls back to a rate the camera supports).
        // targetFps below is the recording encoder's rate.
        let requestedFps = (args["fps"] as? NSNumber).map(\.doubleValue).flatMap { $0 > 0 ? $0 : nil }
        var targetFps = 30
        if let fps = args["fps"] as? Int {
            targetFps = fps
        } else if let fps = args["fps"] as? Double {
            targetFps = Int(fps)
        }
        let rawFps = targetFps
        if targetFps < 5 { targetFps = 5 }
        if targetFps > 60 { targetFps = 60 }
        if targetFps != rawFps {
        }

        var targetBitrate = 0
        if let bitrate = args["videoBitrate"] as? Int {
            targetBitrate = bitrate
        } else if let bitrate = args["videoBitrate"] as? Double {
            targetBitrate = Int(bitrate)
        }
        let rawBitrate = targetBitrate
        if targetBitrate < 0 { targetBitrate = 0 }
        if targetBitrate != rawBitrate {
        }

        var targetAudioBitrate = 0
        if let bitrate = args["audioBitrate"] as? Int {
            targetAudioBitrate = bitrate
        } else if let bitrate = args["audioBitrate"] as? Double {
            targetAudioBitrate = Int(bitrate)
        }
        let rawAudioBitrate = targetAudioBitrate
        if targetAudioBitrate < 0 { targetAudioBitrate = 0 }
        if targetAudioBitrate != rawAudioBitrate {
        }

        // Extract device ID from camera name: "Friendly Name (deviceId)"
        guard let deviceId = DeviceEnumerator.extractDeviceId(from: cameraName) else {
            result(FlutterError(code: "invalid_camera_name",
                                message: "Could not extract device ID from camera name",
                                details: nil))
            return
        }


        let cameraId = nextCameraId
        nextCameraId += 1

        let config = CameraSession.CameraConfig(
            deviceId: deviceId,
            resolutionPreset: resolutionPreset,
            enableAudio: enableAudio,
            targetFps: targetFps,
            targetBitrate: targetBitrate,
            audioBitrate: targetAudioBitrate,
            requestedFps: requestedFps
        )

        let session = CameraSession(
            cameraId: cameraId,
            config: config,
            textureRegistry: textureRegistry,
            methodChannel: methodChannel
        )

        let textureId = session.registerTexture()
        if textureId < 0 {
            result(FlutterError(code: "texture_registration_failed",
                                message: "Failed to register Flutter texture",
                                details: nil))
            return
        }

        sessionsLock.lock()
        sessions[cameraId] = session
        sessionsLock.unlock()

        result([
            "cameraId": cameraId,
            "textureId": textureId,
        ])
    }

    private func handleInitialize(call: FlutterMethodCall, result: @escaping FlutterResult) {
        guard let session = findSession(call: call, result: result) else { return }
        let args = call.arguments as? [String: Any]
        let pixelFormat = CameraSession.pixelFormat(
            forImageFormatGroup: args?["imageFormatGroup"] as? String,
            fullRange: args?["yuv420Range"] as? String == "full")
        var captureFormat: CaptureFormatChooser.Request?
        if let map = args?["captureFormat"] as? [String: Any] {
            guard let request = CaptureFormatChooser.Request(map: map) else {
                result(FlutterError(code: "invalid_args",
                                    message: "Malformed captureFormat request: \(map)",
                                    details: nil))
                return
            }
            captureFormat = request
        }
        session.initialize(pixelFormat: pixelFormat,
                           fixedFrameRate: args?["fixedFrameRate"] as? Bool ?? false,
                           captureFormat: captureFormat,
                           mirror: args?["mirror"] as? Bool ?? true,
                           microphoneId: args?["microphoneId"] as? String,
                           result: result)
    }

    private func handleTakePicture(call: FlutterMethodCall, result: @escaping FlutterResult) {
        guard let session = findSession(call: call, result: result) else { return }
        session.takePicture(result: result)
    }

    private func handleStartVideoRecording(call: FlutterMethodCall, result: @escaping FlutterResult) {
        guard let session = findSession(call: call, result: result) else { return }
        session.startVideoRecording(result: result)
    }

    private func handleStopVideoRecording(call: FlutterMethodCall, result: @escaping FlutterResult) {
        guard let session = findSession(call: call, result: result) else { return }
        session.stopVideoRecording(result: result)
    }

    private func handleStartImageStream(call: FlutterMethodCall, result: @escaping FlutterResult) {
        guard let session = findSession(call: call, result: result) else { return }
        session.startImageStream()
        let streamHandle = ImageStreamHandleBridge.registerSession(session)
        result(["streamHandle": streamHandle])
    }

    private func handleStopImageStream(call: FlutterMethodCall, result: @escaping FlutterResult) {
        guard let session = findSession(call: call, result: result) else { return }
        if let args = call.arguments as? [String: Any] {
            if let streamHandle = args["streamHandle"] as? Int64 {
                ImageStreamHandleBridge.releaseHandle(streamHandle)
            } else if let streamHandleInt = args["streamHandle"] as? Int {
                ImageStreamHandleBridge.releaseHandle(Int64(streamHandleInt))
            }
        }
        // Reply only after the native buffer free has actually completed, so
        // Dart's `await stopImageStream` resolves once the memory is reclaimed.
        session.stopImageStream {
            result(nil)
        }
    }

    private func handlePausePreview(call: FlutterMethodCall, result: @escaping FlutterResult) {
        guard let session = findSession(call: call, result: result) else { return }
        session.pausePreview()
        result(nil)
    }

    private func handleResumePreview(call: FlutterMethodCall, result: @escaping FlutterResult) {
        guard let session = findSession(call: call, result: result) else { return }
        session.resumePreview()
        result(nil)
    }

    private func handleSetMirror(call: FlutterMethodCall, result: @escaping FlutterResult) {
        guard let session = findSession(call: call, result: result) else { return }
        guard let args = call.arguments as? [String: Any],
              let mirrored = args["mirrored"] as? Bool else {
            result(FlutterError(code: "invalid_args",
                                message: "Missing 'mirrored' argument",
                                details: nil))
            return
        }
        // Reply once it is applied, so `await setMirror` means it has.
        session.setMirror(mirrored: mirrored) {
            DispatchQueue.main.async { result(nil) }
        }
    }

    private func handleDispose(call: FlutterMethodCall, result: @escaping FlutterResult) {
        guard let args = call.arguments as? [String: Any],
              let cameraId = args["cameraId"] as? Int else {
            result(nil)
            return
        }

        sessionsLock.lock()
        let session = sessions.removeValue(forKey: cameraId)
        sessionsLock.unlock()

        ImageStreamHandleBridge.releaseHandles(forCameraId: cameraId)
        session?.dispose()
        guard let deviceId = session?.deviceId, controlledCameras.contains(deviceId) else {
            result(nil)
            return
        }
        // Not on this thread: the cameras may be busy with other requests.
        usbCameras.restore(deviceId) {
            DispatchQueue.main.async { result(nil) }
        }
    }

    // MARK: - Helpers

    private func findSession(call: FlutterMethodCall,
                              result: @escaping FlutterResult) -> CameraSession? {
        guard let args = call.arguments as? [String: Any],
              let cameraId = args["cameraId"] as? Int else {
            result(FlutterError(code: "invalid_args",
                                message: "Missing cameraId argument",
                                details: nil))
            return nil
        }

        guard let session = sessions[cameraId] else {
            result(FlutterError(code: "camera_not_found",
                                message: "No camera found with the given ID",
                                details: nil))
            return nil
        }

        return session
    }
}
