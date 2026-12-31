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

    /// The automatic controls, what turns each off, and the controls a camera
    /// can refuse while it is on.
    private static let modes: [(name: String, manual: UInt8, values: [String])] = [
        (autoExposure, 1, ["exposureTime", "gain"]),
        ("autoWhiteBalance", 0, ["whiteBalanceTemperature"]),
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

    /// Whether the camera still answers. Asked again when it doesn't, as a
    /// camera can miss a request: taken for unplugged, what it was set to
    /// before would be forgotten, and not restored.
    var answers: Bool {
        for definition in UvcControls.definitions {
            guard let index = index(of: definition) else { continue }
            for attempt in 0..<3 {
                if attempt > 0 { Thread.sleep(forTimeInterval: 0.03) }
                if read(definition, UvcControls.getCurrent, index) != nil { return true }
            }
            return false
        }
        return false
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
            let modes = read(definition, UvcControls.getResolution, index) ?? 0
            // Aperture priority (8) sets the time alone, auto (2) also an iris.
            raw = value == 0 ? 1 : modes & 8 != 0 ? 8 : 2
        }
        if originals[name] == nil {
            guard let before = current(definition, index) else { throw Failure.unavailable }
            originals[name] = before
        }
        let data = (0..<definition.length).map { UInt8(truncatingIfNeeded: raw >> (8 * $0)) }
        guard write(definition, index, data) else { throw Failure.refused }
        return (definition, index)
    }

    /// Writes a value. Some cameras report an error now and then although they
    /// took the value, or take it when asked again.
    private func write(_ definition: Definition, _ index: UInt16, _ data: [UInt8]) -> Bool {
        for attempt in 0..<3 {
            if attempt > 0 { Thread.sleep(forTimeInterval: 0.03) }
            if transport.set(value: selector(definition), index: index, data: data)
                || current(definition, index) == data { return true }
        }
        return false
    }

    private func current(_ definition: Definition, _ index: UInt16) -> [UInt8]? {
        transport.get(UvcControls.getCurrent, value: selector(definition), index: index,
                      length: definition.length)
    }

    /// Sets every control this plugin changed back to what it was.
    func restore() {
        // A camera refuses the exposure time while it sets it itself, so that
        // is off meanwhile, in case the app has turned it on again.
        for (mode, manual, values) in UvcControls.modes
        where originals[mode] != nil && values.contains(where: { originals[$0] != nil }) {
            guard let definition = UvcControls.definitions.first(where: { $0.name == mode }),
                  let index = index(of: definition),
                  current(definition, index) != [manual] else { continue }
            _ = write(definition, index, [manual])
        }
        for definition in UvcControls.definitions {
            guard let data = originals[definition.name], let index = index(of: definition) else { continue }
            _ = write(definition, index, data)
        }
        originals.removeAll()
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
        guard let data = transport.get(request, value: selector(definition), index: index,
                                       length: definition.length) else { return nil }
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
    private var cameras: [String: UvcControls] = [:]

    init(open: @escaping (String) -> UvcTransport?) { self.open = open }

    /// The USB location, vendor and product in a USB camera's unique ID
    /// ("0x" and hexadecimal digits, the last eight of them vendor and
    /// product); nil for other cameras.
    static func usbAddress(ofUniqueId id: String) -> (location: UInt32, vendor: UInt16, product: UInt16)? {
        guard id.hasPrefix("0x"), id.count > 10, let all = UInt64(id.dropFirst(2), radix: 16),
              all >> 32 != 0 else { return nil }
        return (UInt32(all >> 32), UInt16(all >> 16 & 0xFFFF), UInt16(all & 0xFFFF))
    }

    /// Runs [work] with the camera's controls, or nil when it has none.
    func with(_ uniqueId: String, _ work: @escaping (UvcControls?) -> Void) {
        queue.async { work(self.controls(uniqueId)) }
    }

    /// Restores what was changed on one camera, or on all. Waits until done,
    /// as the app may be closing.
    func restore(_ uniqueId: String? = nil) {
        queue.sync {
            for id in uniqueId.map({ [$0] }) ?? Array(cameras.keys) {
                cameras.removeValue(forKey: id)?.restore()
            }
        }
    }

    private func controls(_ uniqueId: String) -> UvcControls? {
        // One that no longer answers was unplugged, perhaps plugged in again.
        // (One request, when it answers: each takes up to a frame's time.)
        if let known = cameras[uniqueId], known.answers { return known }
        cameras[uniqueId] = nil
        guard let device = open(uniqueId),
              let controls = UvcControls(transport: device) else { return nil }
        cameras[uniqueId] = controls
        return controls
    }
}

/// A USB device found by where it is plugged in, asked through IOKit.
final class UsbDevice: UvcTransport {
    private typealias Interface = UnsafeMutablePointer<UnsafeMutablePointer<IOUSBDeviceInterface182>?>
    private let device: Interface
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
        while found == nil, case let service = IOIteratorNext(iterator), service != 0 {
            defer { IOObjectRelease(service) }
            if property(service, "locationID") == location,
               property(service, "idVendor") == UInt32(vendor),
               property(service, "idProduct") == UInt32(product) {
                found = UsbDevice.open(service)
            }
        }
        guard let device = found else { return nil }
        self.device = device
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
