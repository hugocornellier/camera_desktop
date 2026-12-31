import Foundation
import IOKit
import IOKit.usb.IOUSBLib

/// The control requests of one USB device, so tests can fake a camera.
protocol UvcTransport: AnyObject {
    /// The device's configuration descriptor.
    func configurationDescriptor() -> [UInt8]?
    /// Reads [length] bytes with a class request to a unit of the video
    /// control interface; nil when the camera refuses.
    func get(_ request: UInt8, value: UInt16, index: UInt16, length: Int) -> [UInt8]?
    /// Writes [data] (`SET_CUR`); false when the camera refuses.
    func set(value: UInt16, index: UInt16, data: [UInt8]) -> Bool
    /// Whether the device was unplugged. Asks the device itself nothing.
    var isGone: Bool { get }
}

/// The image controls of a USB camera (USB Video Class): exposure, gain and
/// the like, which AVFoundation does not offer for external cameras.
///
/// Requests go to the device's default control pipe without opening the
/// device, so they work while macOS captures from it.
final class UvcControls {
    /// Whether a control belongs to the camera terminal or the processing unit.
    enum Unit { case camera, processing }

    /// A control as the UVC specification defines it (1.1, 4.2.2 and A.9).
    struct Definition {
        let name: String
        let unit: Unit
        /// Its bit in the unit's `bmControls`.
        let bit: Int
        let selector: UInt8
        let length: Int
        var signed = false
    }

    /// Names match Dart's `CameraDesktopControl`. `autoExposure` is last, so
    /// that restoring the others comes first: a camera refuses to set the
    /// exposure time or gain while its auto exposure is on.
    static let definitions = [
        Definition(name: "exposureTime", unit: .camera, bit: 3, selector: 0x04, length: 4),
        Definition(name: "gain", unit: .processing, bit: 9, selector: 0x04, length: 2),
        Definition(name: "brightness", unit: .processing, bit: 0, selector: 0x02, length: 2, signed: true),
        Definition(name: "contrast", unit: .processing, bit: 1, selector: 0x03, length: 2),
        Definition(name: "gamma", unit: .processing, bit: 5, selector: 0x09, length: 2),
        Definition(name: "sharpness", unit: .processing, bit: 4, selector: 0x08, length: 2),
        Definition(name: "backlightCompensation", unit: .processing, bit: 8, selector: 0x01, length: 2),
        Definition(name: "whiteBalanceTemperature", unit: .processing, bit: 6, selector: 0x0A, length: 2),
        Definition(name: "autoWhiteBalance", unit: .processing, bit: 12, selector: 0x0B, length: 1),
        Definition(name: autoExposure, unit: .camera, bit: 1, selector: 0x02, length: 1),
    ]
    static let autoExposure = "autoExposure"

    /// The automatic controls: the bits that are set while each is on, what
    /// turns it off, and the control that the camera then chooses itself.
    private static let modes: [(name: String, on: UInt8, manual: UInt8, value: String)] = [
        (autoExposure, 0b1010, 1, "exposureTime"),
        ("autoWhiteBalance", 0xFF, 0, "whiteBalanceTemperature"),
    ]

    /// A control's range and present value.
    struct Range: Equatable {
        let name: String
        let minimum, maximum, step, defaultValue, value: Int

        var map: [String: Any] {
            ["control": name, "minimum": minimum, "maximum": maximum, "step": step,
             "defaultValue": defaultValue, "value": value]
        }
    }

    enum Failure: Error, Equatable {
        /// The camera has no such control.
        case unavailable
        /// The value is outside the control's range.
        case outOfRange
        /// The camera refused the value, or kept another one.
        case refused
    }

    /// Where the units are, from the configuration descriptor.
    struct Layout: Equatable {
        var interface = 0
        var cameraTerminal: Int?
        var cameraControls = 0
        var processingUnit: Int?
        var processingControls = 0
    }

    private static let getCurrent: UInt8 = 0x81, getMinimum: UInt8 = 0x82, getMaximum: UInt8 = 0x83
    private static let getResolution: UInt8 = 0x84, getDefault: UInt8 = 0x87

    private let transport: UvcTransport
    private let layout: Layout
    /// The values before this plugin first changed them, by control name.
    private var originals: [String: [UInt8]] = [:]
    /// The ranges read when a control was first set.
    private var limits: [String: Range] = [:]
    /// The requests that got no answer in three attempts. They are made once
    /// from then on, as the camera may never answer them.
    private var unanswered: Set<UInt32> = []
    /// When to stop asking again. See [begin].
    private var deadline = DispatchTime.distantFuture

    init?(transport: UvcTransport) {
        guard let descriptor = transport.configurationDescriptor(),
              let layout = UvcControls.layout(of: descriptor) else { return nil }
        self.transport = transport
        self.layout = layout
    }

    /// Finds the first video control interface, its camera terminal and its
    /// processing unit; nil when the device has no video control interface.
    static func layout(of descriptor: [UInt8]) -> Layout? {
        var layout: Layout?
        var inControl = false
        var i = 0
        while i + 2 < descriptor.count {
            let length = Int(descriptor[i])
            guard length >= 3, i + length <= descriptor.count else { break }
            let d = Array(descriptor[i..<(i + length)])
            func bits(at start: Int, count: Int) -> Int {
                (0..<min(count, 4)).reduce(0) {
                    start + $1 < d.count ? $0 | Int(d[start + $1]) << (8 * $1) : $0
                }
            }
            if d[1] == 4, length >= 9 {  // interface: video (14), control (1)
                inControl = d[5] == 14 && d[6] == 1 && layout == nil
                if inControl { layout = Layout(interface: Int(d[2])) }
            } else if inControl, d[1] == 0x24 {
                if d[2] == 2, length >= 15, d[4] == 1, d[5] == 2,
                   layout?.cameraTerminal == nil {  // input terminal: camera (0x0201)
                    layout?.cameraTerminal = Int(d[3])
                    layout?.cameraControls = bits(at: 15, count: Int(d[14]))
                } else if d[2] == 5, length >= 8, layout?.processingUnit == nil {
                    layout?.processingUnit = Int(d[3])
                    layout?.processingControls = bits(at: 8, count: Int(d[7]))
                }
            }
            i += length
        }
        return layout
    }

    /// Whether the camera was unplugged.
    var isGone: Bool { transport.isGone }

    /// Starts a job of several requests. A camera that hangs takes long for
    /// every one, so after two seconds none is repeated.
    func begin() { deadline = .now() + 2 }

    private var isLate: Bool { DispatchTime.now() >= deadline }

    /// Whether to try again after [attempt]; waits a moment before that.
    private func again(after attempt: Int, of attempts: Int = 3) -> Bool {
        if attempt == attempts || isLate || isGone { return false }
        Thread.sleep(forTimeInterval: 0.03)
        return true
    }

    /// Every control the camera has and answers for.
    func ranges() -> [Range] {
        UvcControls.definitions.compactMap(range)
    }

    func range(_ definition: Definition) -> Range? {
        guard let index = index(of: definition),
              let current = read(definition, UvcControls.getCurrent, index) else { return nil }
        if definition.name == UvcControls.autoExposure {
            // A bit for each mode: 1 is manual, 4 sets only the time by hand.
            // Without a manual mode there is nothing to switch.
            guard let modes = read(definition, UvcControls.getResolution, index),
                  modes & 1 != 0, modes & 0b1010 != 0 else { return nil }
            let standard = read(definition, UvcControls.getDefault, index) ?? 0
            return Range(name: definition.name, minimum: 0, maximum: 1, step: 1,
                         defaultValue: standard & 0b1010 != 0 ? 1 : 0,
                         value: current & 0b1010 != 0 ? 1 : 0)
        }
        let isSwitch = definition.length == 1
        guard let minimum = isSwitch ? 0 : read(definition, UvcControls.getMinimum, index),
              let maximum = isSwitch ? 1 : read(definition, UvcControls.getMaximum, index),
              minimum < maximum else { return nil }
        return Range(name: definition.name, minimum: minimum, maximum: maximum,
                     step: max(1, isSwitch ? 1 : read(definition, UvcControls.getResolution, index) ?? 1),
                     defaultValue: read(definition, UvcControls.getDefault, index) ?? current,
                     value: current)
    }

    /// Sets a control and returns the value the camera then reports.
    func set(_ name: String, to value: Int) throws -> Int {
        let (definition, index) = try send(name, value)
        guard let now = read(definition, UvcControls.getCurrent, index) else { throw Failure.refused }
        return name == UvcControls.autoExposure ? (now & 0b1010 != 0 ? 1 : 0) : now
    }

    /// Sets a control without asking for it afterwards.
    @discardableResult
    func send(_ name: String, _ value: Int) throws -> (Definition, UInt16) {
        guard let definition = UvcControls.definitions.first(where: { $0.name == name }),
              let index = index(of: definition),
              let range = limits[name] ?? range(definition) else { throw Failure.unavailable }
        limits[name] = range  // asked once: every request takes time
        guard value >= range.minimum, value <= range.maximum else { throw Failure.outOfRange }
        var raw = value
        if name == UvcControls.autoExposure {
            // Aperture priority (8) sets the time alone, auto (2) also an iris.
            if value == 0 {
                raw = 1
            } else if let modes = read(definition, UvcControls.getResolution, index) {
                raw = modes & 8 != 0 ? 8 : 2
            } else {
                throw Failure.refused
            }
        }
        // Not every camera refuses the value while it chooses it itself: some
        // ignore it, or keep it for later.
        if let mode = UvcControls.modes.first(where: { $0.value == name }), isOn(mode.name, mode.on) {
            throw Failure.refused
        }
        guard remember(definition, index) else { throw Failure.refused }
        let data = (0..<definition.length).map { UInt8(truncatingIfNeeded: raw >> (8 * $0)) }
        guard write(definition, index, data) else { throw Failure.refused }
        return (definition, index)
    }

    /// Writes a value. Some cameras report an error now and then although they
    /// took the value, or take it when asked again.
    private func write(_ definition: Definition, _ index: UInt16, _ data: [UInt8]) -> Bool {
        var attempt = 0
        repeat {
            attempt += 1
            if transport.set(value: selector(definition), index: index, data: data)
                || ask(definition, UvcControls.getCurrent, index) == data { return true }
        } while again(after: attempt)
        return false
    }

    /// Whether an automatic mode is on. Not when the camera lacks it, or
    /// doesn't tell: then it is up to the camera to refuse a value.
    private func isOn(_ mode: String, _ bits: UInt8) -> Bool {
        guard let definition = UvcControls.definitions.first(where: { $0.name == mode }),
              let index = index(of: definition),
              let now = get(definition, UvcControls.getCurrent, index) else { return false }
        return now[0] & bits != 0
    }

    /// Keeps what a control is now, to restore it, unless it was changed
    /// before. False when the camera doesn't tell.
    private func remember(_ definition: Definition, _ index: UInt16) -> Bool {
        if originals[definition.name] != nil { return true }
        guard let now = get(definition, UvcControls.getCurrent, index) else { return false }
        originals[definition.name] = now
        return true
    }

    private func ask(_ definition: Definition, _ request: UInt8, _ index: UInt16) -> [UInt8]? {
        transport.get(request, value: selector(definition), index: index, length: definition.length)
    }

    /// Asks again when there is no answer, as a camera can miss a request.
    private func get(_ definition: Definition, _ request: UInt8, _ index: UInt16) -> [UInt8]? {
        let key = UInt32(index) << 16 | UInt32(selector(definition)) | UInt32(request)
        let attempts = unanswered.contains(key) ? 1 : 3
        var attempt = 0
        repeat {
            attempt += 1
            if let data = ask(definition, request, index) {
                unanswered.remove(key)
                return data
            }
        } while again(after: attempt, of: attempts)
        if attempt == attempts { unanswered.insert(key) }
        return nil
    }

    /// Sets every control this plugin changed back to what it was. False when
    /// the camera refused one: then it can be tried again. A camera that was
    /// unplugged has forgotten its values, and so does this.
    @discardableResult
    func restore() -> Bool {
        // A camera refuses the exposure time while it chooses it itself, so
        // that is off meanwhile: this app, or another one, may have turned it
        // on again. It is restored last, to what it is now if only another app
        // changed it. The gain can be refused too, when this app changed both.
        for mode in UvcControls.modes {
            let needed = originals[mode.value] != nil
                || (mode.name == UvcControls.autoExposure
                    && originals[mode.name] != nil && originals["gain"] != nil)
            guard needed, isOn(mode.name, mode.on),
                  let definition = UvcControls.definitions.first(where: { $0.name == mode.name }),
                  let index = index(of: definition), remember(definition, index) else { continue }
            _ = write(definition, index, [mode.manual])
        }
        var restored = true
        for definition in UvcControls.definitions {
            guard let data = originals[definition.name], let index = index(of: definition) else { continue }
            if write(definition, index, data) { continue }
            if isGone { restored = true; break }
            restored = false
            if isLate { break }
        }
        if restored { originals.removeAll() }
        return restored
    }

    private func selector(_ definition: Definition) -> UInt16 { UInt16(definition.selector) << 8 }

    /// The request's `wIndex` (unit and interface), or nil without the control.
    private func index(of definition: Definition) -> UInt16? {
        let (unit, controls) = definition.unit == .camera
            ? (layout.cameraTerminal, layout.cameraControls)
            : (layout.processingUnit, layout.processingControls)
        guard let id = unit, controls >> definition.bit & 1 == 1 else { return nil }
        return UInt16(id) << 8 | UInt16(layout.interface)
    }

    private func read(_ definition: Definition, _ request: UInt8, _ index: UInt16) -> Int? {
        guard let data = get(definition, request, index) else { return nil }
        let value = data.enumerated().reduce(0) { $0 | Int($1.element) << (8 * $1.offset) }
        let top = 1 << (8 * definition.length - 1)
        return definition.signed && value & top != 0 ? value - 2 * top : value
    }
}

/// The controls of every USB camera asked for, by its AVFoundation unique ID.
/// Requests run one after another, off the main thread.
final class UvcCameras {
    static let shared = UvcCameras { id in
        usbAddress(ofUniqueId: id).flatMap {
            UsbDevice(location: $0.location, vendor: $0.vendor, product: $0.product)
        }
    }

    /// Finds a camera's USB device, so tests can fake one.
    private let open: (String) -> UvcTransport?
    private let queue = DispatchQueue(label: "camera_desktop.uvc")
    /// Set on [queue] alone, to tell whether the code runs there.
    private let onQueue = DispatchSpecificKey<Bool>()
    private var cameras: [String: UvcControls] = [:]

    init(open: @escaping (String) -> UvcTransport?) {
        self.open = open
        queue.setSpecific(key: onQueue, value: true)
    }

    /// The USB location, vendor and product in a USB camera's unique ID
    /// ("0x" and hexadecimal digits, the last eight of them vendor and
    /// product); nil for other cameras.
    static func usbAddress(ofUniqueId id: String) -> (location: UInt32, vendor: UInt16, product: UInt16)? {
        guard id.hasPrefix("0x"), id.count > 10, let all = UInt64(id.dropFirst(2), radix: 16),
              all >> 32 != 0 else { return nil }
        return (UInt32(all >> 32), UInt16(all >> 16 & 0xFFFF), UInt16(all & 0xFFFF))
    }

    /// Runs [work] with the camera's controls, or nil when it has none, or
    /// when [stop] is set by then.
    func with(_ uniqueId: String, unless stop: StopFlag? = nil,
              _ work: @escaping (UvcControls?) -> Void) {
        queue.async {
            let controls = stop?.isSet == true ? nil : self.controls(uniqueId)
            controls?.begin()
            work(controls)
        }
    }

    /// Restores what was changed on a camera, then calls [done], both off the
    /// main thread.
    func restore(_ uniqueId: String, then done: @escaping () -> Void) {
        queue.async {
            self.restoreNow(uniqueId)
            done()
        }
    }

    /// Restores what was changed on these cameras. Waits until done, as the
    /// app may be closing, but not longer than [limit] for a camera that hangs.
    func restoreAndWait(_ uniqueIds: Set<String>, limit: TimeInterval = 5) {
        if uniqueIds.isEmpty { return }
        if DispatchQueue.getSpecific(key: onQueue) == true {  // waiting would never end
            uniqueIds.forEach(restoreNow)
            return
        }
        let work = DispatchWorkItem { uniqueIds.forEach(self.restoreNow) }
        queue.async(execute: work)
        if work.wait(timeout: .now() + limit) == .timedOut {
            NSLog("[camera_desktop] A camera did not answer, its controls may not be restored")
        }
    }

    private func restoreNow(_ uniqueId: String) {
        guard let camera = cameras[uniqueId] else { return }
        camera.begin()
        if camera.restore() { cameras[uniqueId] = nil }
    }

    private func controls(_ uniqueId: String) -> UvcControls? {
        // One that is gone was unplugged, perhaps plugged in again. What it was
        // set to before is then not for the next one.
        if let known = cameras[uniqueId], !known.isGone { return known }
        cameras[uniqueId] = nil
        guard let device = open(uniqueId),
              let controls = UvcControls(transport: device) else { return nil }
        cameras[uniqueId] = controls
        return controls
    }
}

/// Tells work on another thread that it is no longer needed.
final class StopFlag {
    private let lock = NSLock()
    private var value = false

    var isSet: Bool {
        lock.lock()
        defer { lock.unlock() }
        return value
    }

    func set() {
        lock.lock()
        value = true
        lock.unlock()
    }
}

/// A USB device found by where it is plugged in, asked through IOKit.
final class UsbDevice: UvcTransport {
    private typealias Interface = UnsafeMutablePointer<UnsafeMutablePointer<IOUSBDeviceInterface182>?>
    private let device: Interface
    /// Its ID in the I/O Registry: a device that is plugged in again gets
    /// another one.
    private let registryId: UInt64
    /// In milliseconds; answers take up to about 90.
    private static let timeLimit: UInt32 = 250

    init?(location: UInt32, vendor: UInt16, product: UInt16) {
        var iterator: io_iterator_t = 0
        guard IOServiceGetMatchingServices(0, IOServiceMatching("IOUSBHostDevice"), &iterator)
                == KERN_SUCCESS else { return nil }
        defer { IOObjectRelease(iterator) }
        func property(_ service: io_service_t, _ key: String) -> UInt32? {
            (IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0)?
                .takeRetainedValue() as? NSNumber)?.uint32Value
        }
        var found: Interface?
        var registryId: UInt64 = 0
        while found == nil, case let service = IOIteratorNext(iterator), service != 0 {
            defer { IOObjectRelease(service) }
            if property(service, "locationID") == location,
               property(service, "idVendor") == UInt32(vendor),
               property(service, "idProduct") == UInt32(product),
               IORegistryEntryGetRegistryEntryID(service, &registryId) == KERN_SUCCESS {
                found = UsbDevice.open(service)
            }
        }
        guard let device = found else { return nil }
        self.device = device
        self.registryId = registryId
    }

    var isGone: Bool {
        let service = IOServiceGetMatchingService(0, IORegistryEntryIDMatching(registryId))
        guard service != 0 else { return true }
        IOObjectRelease(service)
        return false
    }

    deinit { _ = device.pointee?.pointee.Release(device) }

    private static func open(_ service: io_service_t) -> Interface? {
        // kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID and
        // kIOUSBDeviceInterfaceID182 are C macros that Swift doesn't import.
        func uuid(_ text: String) -> CFUUID { CFUUIDCreateFromString(nil, text as CFString) }
        var plugin: UnsafeMutablePointer<UnsafeMutablePointer<IOCFPlugInInterface>?>?
        var score: Int32 = 0
        guard IOCreatePlugInInterfaceForService(
            service, uuid("9DC7B780-9EC0-11D4-A54F-000A27052861"),
            uuid("C244E858-109C-11D4-91D4-0050E4C6426F"), &plugin, &score) == KERN_SUCCESS,
            let plugin = plugin else { return nil }
        defer { IODestroyPlugInInterface(plugin) }
        var device: Interface?
        let result = withUnsafeMutablePointer(to: &device) {
            $0.withMemoryRebound(to: Optional<LPVOID>.self, capacity: 1) {
                plugin.pointee?.pointee.QueryInterface(
                    plugin, CFUUIDGetUUIDBytes(uuid("152FC496-4891-11D5-9D52-000A27801E86")), $0)
            }
        }
        return result == S_OK ? device : nil
    }

    func configurationDescriptor() -> [UInt8]? {
        var descriptor: IOUSBConfigurationDescriptorPtr?
        guard device.pointee?.pointee.GetConfigurationDescriptorPtr(device, 0, &descriptor)
                == kIOReturnSuccess, let start = descriptor else { return nil }
        let length = Int(UInt16(littleEndian: start.pointee.wTotalLength))
        return start.withMemoryRebound(to: UInt8.self, capacity: length) {
            Array(UnsafeBufferPointer(start: $0, count: length))
        }
    }

    func get(_ request: UInt8, value: UInt16, index: UInt16, length: Int) -> [UInt8]? {
        var data = [UInt8](repeating: 0, count: length)
        // 0xA1: device to host, class, interface.
        return send(0xA1, request, value, index, &data) ? data : nil
    }

    func set(value: UInt16, index: UInt16, data: [UInt8]) -> Bool {
        var copy = data
        return send(0x21, 0x01, value, index, &copy)  // SET_CUR
    }

    private func send(_ type: UInt8, _ request: UInt8, _ value: UInt16, _ index: UInt16,
                      _ data: inout [UInt8]) -> Bool {
        let length = UInt16(data.count)
        return data.withUnsafeMutableBytes { bytes in
            // With a time limit: a camera can leave a request without an
            // answer, and without a limit it would never return.
            var request = IOUSBDevRequestTO(
                bmRequestType: type, bRequest: request, wValue: value, wIndex: index,
                wLength: length, pData: bytes.baseAddress, wLenDone: 0,
                noDataTimeout: UsbDevice.timeLimit, completionTimeout: UsbDevice.timeLimit)
            return device.pointee?.pointee.DeviceRequestTO(device, &request) == kIOReturnSuccess
                && request.wLenDone == UInt32(length)
        }
    }
}
