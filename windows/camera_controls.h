#ifndef CAMERA_DESKTOP_WINDOWS_CAMERA_CONTROLS_H_
#define CAMERA_DESKTOP_WINDOWS_CAMERA_CONTROLS_H_

// The rules behind cameraControls, setCameraControl and setCameraControls:
// lists and sets a camera's controls, and sets them back.
//
// Plain C++, with the camera reached through Device, so tests can fake one
// (see test/native/windows_camera_controls_test.cc). The real camera
// (IAMCameraControl and IAMVideoProcAmp) is in camera_control_device.cpp, and
// the thread the requests run on in camera_control_worker.h.

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace camera_controls {

// What Windows can set. Exposure belongs to IAMCameraControl, the others to
// IAMVideoProcAmp. In the order they are set back: the exposure first, as a
// camera can refuse the gain while it sets the exposure itself.
enum class Property {
  kExposure,
  kGain,
  kBrightness,
  kContrast,
  kGamma,
  kSharpness,
  kBacklight,
  kWhiteBalance,
};

// The flags of a value, and what a property can do. The same numbers in
// CameraControlFlags and VideoProcAmpFlags.
constexpr int32_t kAuto = 1;
constexpr int32_t kManual = 2;

struct Range {
  int32_t minimum = 0;
  int32_t maximum = 0;
  int32_t step = 0;
  int32_t default_value = 0;
  // kAuto, kManual, or both.
  int32_t caps = 0;
};

struct Setting {
  int32_t value = 0;
  // kAuto or kManual. While kAuto, the camera chooses the value.
  int32_t flags = 0;
};

enum class Answer {
  kOk,
  // The request failed. It may work when repeated.
  kFailed,
  // The camera has no such property.
  kNone,
};

// An open camera.
class Device {
 public:
  virtual ~Device() = default;
  virtual Answer GetRange(Property property, Range* range) = 0;
  virtual Answer Get(Property property, Setting* setting) = 0;
  virtual Answer Set(Property property, const Setting& setting) = 0;
  // Waits before a request is repeated. False when it isn't worth repeating
  // any more, as the camera has taken so long already.
  virtual bool Wait() = 0;
};

// Exposure times. Windows gives them as the base 2 logarithm of the seconds,
// Dart in units of 100 microseconds.

// 2^|exponent| seconds in units of 100 microseconds, rounded, and at least 1.
inline int32_t ExposureTime(int32_t exponent) {
  constexpr int64_t kSecond = 10000;
  // 2^17 seconds are the longest that fit.
  if (exponent >= 0) {
    return static_cast<int32_t>(kSecond << std::min(exponent, 17));
  }
  const int shift = exponent < -20 ? 20 : -exponent;
  const int64_t time = (kSecond + (int64_t{1} << (shift - 1))) >> shift;
  return static_cast<int32_t>(std::max<int64_t>(time, 1));
}

// The exponents a camera takes, within what ExposureTime can tell.
struct ExposureRange {
  int32_t first = 0;
  int32_t last = 0;
  int32_t step = 1;
};

// False when the camera has no two different exposure times.
inline bool ReadExposureRange(const Range& range, ExposureRange* exposure) {
  const int64_t step = std::max(range.step, 1);
  int64_t first = range.minimum;
  if (first < -20) first += (-20 - first + step - 1) / step * step;
  int64_t last = std::min(range.maximum, 17);
  if (first > last) return false;
  last = first + (last - first) / step * step;
  exposure->first = static_cast<int32_t>(first);
  exposure->last = static_cast<int32_t>(last);
  exposure->step = static_cast<int32_t>(step);
  return ExposureTime(exposure->first) < ExposureTime(exposure->last);
}

// The exponent whose time is nearest to |time|. Between two equally near
// times it is the shorter.
//
// Below 2^-13 seconds every time rounds to 1. For 1 this takes the longest of
// those, which is 2^-13 (1.2 units) when the camera has it: the nearest to 1,
// and the brightest of the pictures that a time of 1 can mean.
inline int32_t NearestExposure(const ExposureRange& range, int64_t time) {
  int32_t best = range.first;
  int64_t best_time = ExposureTime(best);
  for (int32_t n = range.first; n <= range.last; n += range.step) {
    const int64_t candidate = ExposureTime(n);
    const int64_t distance = std::max(candidate - time, time - candidate);
    const int64_t best_distance = std::max(best_time - time, time - best_time);
    if (distance < best_distance ||
        (distance == best_distance && candidate == best_time)) {
      best = n;
      best_time = candidate;
    }
  }
  return best;
}

// A control's range and present value, as Dart sees it.
struct Control {
  std::string name;
  int32_t minimum = 0;
  int32_t maximum = 0;
  int32_t step = 1;
  int32_t default_value = 0;
  int32_t value = 0;
};

// Why a control could not be set. No code when it was.
struct Error {
  std::string code;
  std::string message;
};

// The controls of one camera, and what they were before they were changed.
// The camera can be opened anew for each request.
class CameraControls {
 public:
  // Whether there is anything to set back.
  bool changed() const { return !originals_.empty(); }

  // Every control the camera has, answers for and lets us set.
  static std::vector<Control> List(Device& device) {
    std::vector<Control> controls;
    for (const Definition& definition : Definitions()) {
      Range range;
      Setting now;
      Control control;
      if (ReadRange(device, definition.property, &range) &&
          Limits(definition, range, &control) &&
          Read(device, definition.property, &now)) {
        control.value = Reported(definition, now);
        controls.push_back(control);
      }
    }
    return controls;
  }

  // Sets a control. |device| is null for a camera that can't be opened, or
  // that has no controls at all. With |reported|, reads back what the camera
  // made of the value.
  Error Set(Device* device, const std::string& name, int64_t value,
            int32_t* reported) {
    if (device == nullptr) return Unavailable("of this kind");
    const Definition* definition = Find(name);
    if (definition == nullptr) return Unavailable(name);
    const Property property = definition->property;
    // Asked for once: every request takes time, and a slider sets often.
    if (ranges_.count(property) == 0) {
      Range range;
      if (!ReadRange(*device, property, &range)) return Unavailable(name);
      ranges_[property] = range;
    }
    const Range& range = ranges_[property];
    Control limits;
    if (!Limits(*definition, range, &limits)) return Unavailable(name);
    if (value < limits.minimum || value > limits.maximum) {
      return {"camera_control_out_of_range",
              std::to_string(value) + " is outside the range of " + name};
    }
    const Error refused = {
        "camera_control_failed",
        "The camera refused " + std::to_string(value) + " for " + name};

    // The present setting: to set back later, to know whether the camera sets
    // the value itself, and to keep the value when only that changes.
    const bool can_be_auto = (range.caps & kAuto) != 0;
    Setting now;
    if ((can_be_auto || originals_.count(property) == 0) &&
        !Read(*device, property, &now)) {
      return refused;
    }
    const bool is_auto = can_be_auto && IsAuto(now);
    Setting next;
    next.flags = kManual;
    if (definition->is_mode) {
      next.value = std::clamp(now.value, range.minimum, range.maximum);
      if (value != 0) next.flags = kAuto;
    } else if (is_auto && HasMode(property)) {
      // Setting the value would turn the automatic mode off, as a side
      // effect. Other cameras and systems refuse it.
      return refused;
    } else {
      next.value = Raw(property, range, value);
    }
    if (originals_.count(property) == 0) {
      Original original;
      // A camera that chooses a value itself can be outside its own range.
      original.value = std::clamp(now.value, range.minimum, range.maximum);
      original.is_auto = is_auto;
      originals_[property] = original;
    }
    if (!Write(*device, property, next)) return refused;
    if (reported != nullptr) {
      if (!Read(*device, property, &now)) return refused;
      *reported = Reported(*definition, now);
    }
    return {};
  }

  // Sets every changed control back: all the values first, then the automatic
  // modes. What the camera refuses is kept, to try again later (changed()
  // stays true).
  void Restore(Device& device) {
    std::vector<Property> restored;
    // Setting a value turns the property's automatic mode off, also when the
    // app has turned it on again. The exposure is the first.
    for (const auto& [property, original] : originals_) {
      if (Write(device, property, {original.value, kManual})) {
        restored.push_back(property);
      }
    }
    for (const Property property : restored) {
      const Original& original = originals_[property];
      if (!original.is_auto ||
          Write(device, property, {original.value, kAuto})) {
        originals_.erase(property);
      }
    }
  }

 private:
  struct Definition {
    const char* name;
    Property property;
    // Whether this is the property's automatic mode, not its value.
    bool is_mode;
  };

  struct Original {
    int32_t value = 0;
    bool is_auto = false;
  };

  static constexpr int kAttempts = 3;

  static const std::vector<Definition>& Definitions() {
    static const std::vector<Definition> definitions = {
        {"exposureTime", Property::kExposure, false},
        {"gain", Property::kGain, false},
        {"brightness", Property::kBrightness, false},
        {"contrast", Property::kContrast, false},
        {"gamma", Property::kGamma, false},
        {"sharpness", Property::kSharpness, false},
        {"backlightCompensation", Property::kBacklight, false},
        {"whiteBalanceTemperature", Property::kWhiteBalance, false},
        {"autoWhiteBalance", Property::kWhiteBalance, true},
        {"autoExposure", Property::kExposure, true},
    };
    return definitions;
  }

  static const Definition* Find(const std::string& name) {
    for (const Definition& definition : Definitions()) {
      if (name == definition.name) return &definition;
    }
    return nullptr;
  }

  // Whether Dart has a control for the property's automatic mode. A driver
  // may have one for others too (the gain): those are turned off when the
  // value is set, and on again when it is set back.
  static bool HasMode(Property property) {
    return property == Property::kExposure ||
           property == Property::kWhiteBalance;
  }

  static bool IsAuto(const Setting& setting) {
    return (setting.flags & kAuto) != 0;
  }

  static Error Unavailable(const std::string& name) {
    return {"camera_control_unavailable",
            "The camera has no control " + name};
  }

  // The control's range (without its present value), as Dart sees it. False
  // when the camera doesn't have it, or it can't be set.
  static bool Limits(const Definition& definition, const Range& range,
                     Control* control) {
    // A value that is always automatic is ignored when it is set.
    if ((range.caps & kManual) == 0) return false;
    control->name = definition.name;
    if (definition.is_mode) {
      if ((range.caps & kAuto) == 0) return false;
      control->minimum = 0;
      control->maximum = 1;
      control->step = 1;
      // Windows doesn't tell the default mode. Webcams have it on.
      control->default_value = 1;
      return true;
    }
    if (definition.property == Property::kExposure) {
      ExposureRange exposure;
      if (!ReadExposureRange(range, &exposure)) return false;
      control->minimum = ExposureTime(exposure.first);
      control->maximum = ExposureTime(exposure.last);
      control->step = 1;
      control->default_value = ExposureTime(range.default_value);
      return true;
    }
    if (range.minimum >= range.maximum) return false;
    control->minimum = range.minimum;
    control->maximum = range.maximum;
    control->step = std::max(range.step, 1);
    control->default_value = range.default_value;
    return true;
  }

  // The camera's nearest to |value|, which is within the range. Between two
  // equally near ones it is the lower.
  static int32_t Raw(Property property, const Range& range, int64_t value) {
    if (property == Property::kExposure) {
      ExposureRange exposure;
      ReadExposureRange(range, &exposure);
      return NearestExposure(exposure, value);
    }
    const int64_t step = std::max(range.step, 1);
    const int64_t steps = (value - range.minimum + (step - 1) / 2) / step;
    const int64_t most = (int64_t{range.maximum} - range.minimum) / step;
    return static_cast<int32_t>(range.minimum + std::min(steps, most) * step);
  }

  static int32_t Reported(const Definition& definition,
                          const Setting& setting) {
    if (definition.is_mode) return IsAuto(setting) ? 1 : 0;
    return definition.property == Property::kExposure
               ? ExposureTime(setting.value)
               : setting.value;
  }

  // Repeats |request| while it fails, as a camera can miss a request.
  template <typename Request>
  static bool Repeat(Device& device, const Request& request) {
    for (int attempt = 1;; ++attempt) {
      const Answer answer = request();
      if (answer != Answer::kFailed) return answer == Answer::kOk;
      if (attempt == kAttempts || !device.Wait()) return false;
    }
  }

  static bool ReadRange(Device& device, Property property, Range* range) {
    return Repeat(device, [&] { return device.GetRange(property, range); });
  }

  static bool Read(Device& device, Property property, Setting* setting) {
    return Repeat(device, [&] { return device.Get(property, setting); });
  }

  // Some cameras report an error now and then although they took the value.
  static bool Write(Device& device, Property property,
                    const Setting& setting) {
    return Repeat(device, [&] {
      const Answer answer = device.Set(property, setting);
      Setting now;
      if (answer == Answer::kFailed &&
          device.Get(property, &now) == Answer::kOk &&
          IsAuto(now) == IsAuto(setting) &&
          (IsAuto(setting) || now.value == setting.value)) {
        return Answer::kOk;
      }
      return answer;
    });
  }

  std::map<Property, Original> originals_;
  std::map<Property, Range> ranges_;
};

}  // namespace camera_controls

#endif  // CAMERA_DESKTOP_WINDOWS_CAMERA_CONTROLS_H_
