#ifndef CAMERA_DESKTOP_LINUX_CAMERA_CONTROLS_H_
#define CAMERA_DESKTOP_LINUX_CAMERA_CONTROLS_H_

// The image controls of a V4L2 camera (CameraDesktopPlugin.cameraControls):
// exposure, gain and the like. Lists them, sets them, and sets every one that
// was changed back to what it was.
//
// The rules are plain C++, and the camera is reached through Device, so tests
// can fake one (see test/native/linux_camera_controls_test.cc). The real one
// is in v4l2_controls.cc.
//
// Nothing here is thread safe: the plugin uses it from one background thread
// (camera_control_worker.h), as a camera can take long to answer.

#include <linux/videodev2.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace camera_controls {

// What a camera answers to a question about a control.
enum class Answer {
  kYes,
  // It has no such control (or menu item).
  kNo,
  // It did not answer, or reported an error.
  kError,
};

// An open camera. Ids are V4L2_CID_*.
class Device {
 public:
  virtual ~Device() = default;
  // The control's type, limits and flags.
  virtual Answer Query(uint32_t id, v4l2_queryctrl* query) = 0;
  // Whether a menu control has the item.
  virtual Answer HasItem(uint32_t id, int32_t item) = 0;
  virtual bool Get(uint32_t id, int32_t* value) = 0;
  virtual bool Set(uint32_t id, int32_t value) = 0;
  // Whether the camera was unplugged. Asks the camera itself nothing.
  virtual bool IsGone() = 0;
};

// What the rules need from outside, so tests can fake it.
struct System {
  // Opens the camera at a device path; null when that fails.
  std::function<std::unique_ptr<Device>(const std::string&)> open;
  // Waits before a request is repeated.
  std::function<void()> pause;
  std::function<std::chrono::steady_clock::time_point()> now;
};

struct Definition {
  // As Dart's CameraDesktopControl.
  const char* name;
  uint32_t id;
  // The automatic mode that has to be off to set this control, or 0.
  uint32_t mode;
};

// In the order they are set back. The automatic modes come last, as a camera
// refuses the values they choose while they are on. V4L2's exposure time is in
// units of 100 microseconds and its white balance in kelvins, as in Dart.
inline const std::vector<Definition>& Definitions() {
  static const auto* const definitions = new std::vector<Definition>{
      {"exposureTime", V4L2_CID_EXPOSURE_ABSOLUTE, V4L2_CID_EXPOSURE_AUTO},
      {"gain", V4L2_CID_GAIN, 0},
      {"brightness", V4L2_CID_BRIGHTNESS, 0},
      {"contrast", V4L2_CID_CONTRAST, 0},
      {"gamma", V4L2_CID_GAMMA, 0},
      {"sharpness", V4L2_CID_SHARPNESS, 0},
      {"backlightCompensation", V4L2_CID_BACKLIGHT_COMPENSATION, 0},
      {"whiteBalanceTemperature", V4L2_CID_WHITE_BALANCE_TEMPERATURE,
       V4L2_CID_AUTO_WHITE_BALANCE},
      {"autoWhiteBalance", V4L2_CID_AUTO_WHITE_BALANCE, 0},
      {"autoExposure", V4L2_CID_EXPOSURE_AUTO, 0},
  };
  return *definitions;
}

inline const Definition* Find(const std::string& name) {
  for (const Definition& definition : Definitions()) {
    if (name == definition.name) return &definition;
  }
  return nullptr;
}

// Whether the automatic mode |id| is on at |raw|, its V4L2 value. The exposure
// mode is a menu: in "auto" and "aperture priority" the camera chooses the
// time, in "manual" and "shutter priority" the app does.
inline bool IsOn(uint32_t id, int32_t raw) {
  if (id == V4L2_CID_EXPOSURE_AUTO) {
    return raw == V4L2_EXPOSURE_AUTO || raw == V4L2_EXPOSURE_APERTURE_PRIORITY;
  }
  return raw != 0;
}

inline int32_t OffValue(uint32_t id) {
  return id == V4L2_CID_EXPOSURE_AUTO ? V4L2_EXPOSURE_MANUAL : 0;
}

// A control's range and present value.
struct Range {
  std::string name;
  int32_t minimum = 0;
  int32_t maximum = 0;
  int32_t step = 1;
  int32_t default_value = 0;
  int32_t value = 0;
};

enum class Status {
  kDone,
  // The camera has no such control.
  kUnavailable,
  // The value is outside the control's range.
  kOutOfRange,
  // The camera refused the value, or did not answer.
  kRefused,
};

// One open camera, and what its controls were before they were changed.
class Controls {
 public:
  Controls(std::unique_ptr<Device> device, const System& system)
      : device_(std::move(device)), system_(system) {}

  bool IsGone() { return device_->IsGone(); }
  // Whether there is anything to set back.
  bool changed() const { return !originals_.empty(); }

  // Every control the camera has and answers for.
  std::vector<Range> List() {
    Begin();
    std::vector<Range> ranges;
    for (const Definition& definition : Definitions()) {
      Range range;
      const Answer has = Limits(definition, &range);
      if (has == Answer::kNo) continue;
      int32_t raw = 0;
      if (has == Answer::kYes && Get(definition.id, &raw)) {
        range.value = Reported(definition.id, raw);
        ranges.push_back(range);
      } else if (OutOfTime()) {
        break;
      }
    }
    return ranges;
  }

  // Sets a control. With |reported|, reads back what the camera made of it.
  Status Set(const std::string& name, int64_t value, int32_t* reported) {
    Begin();
    const Definition* definition = Find(name);
    if (definition == nullptr) return Status::kUnavailable;
    Range range;
    const Answer has = Limits(*definition, &range);
    if (has == Answer::kNo) return Status::kUnavailable;
    if (has == Answer::kError) return Status::kRefused;
    if (value < range.minimum || value > range.maximum) {
      return Status::kOutOfRange;
    }
    if (definition->mode != 0 && !IsManual(definition->mode)) {
      return Status::kRefused;
    }
    int32_t raw = static_cast<int32_t>(value);
    if (definition->id == V4L2_CID_EXPOSURE_AUTO &&
        !ExposureMode(value, &raw)) {
      return Status::kRefused;
    }
    // Known before the first change, or there is no change.
    if (!Remember(definition->id)) return Status::kRefused;
    if (!Write(definition->id, raw)) return Status::kRefused;
    if (reported != nullptr) {
      if (!Get(definition->id, &raw)) return Status::kRefused;
      *reported = Reported(definition->id, raw);
    }
    return Status::kDone;
  }

  // Sets every changed control back. What the camera refuses is kept, to try
  // again later (changed() stays true).
  void Restore() {
    Begin();
    TurnModesOff();
    for (const Definition& definition : Definitions()) {
      const auto original = originals_.find(definition.id);
      if (original == originals_.end()) continue;
      if (Write(definition.id, original->second)) {
        originals_.erase(original);
      } else if (device_->IsGone()) {
        // Unplugged: it has forgotten its values, and so do we.
        originals_.clear();
        return;
      } else if (OutOfTime()) {
        return;
      }
    }
  }

 private:
  static constexpr int kAttempts = 3;

  // A camera that hangs can take seconds for every single request. After this
  // long, a request that fails is not repeated.
  void Begin() { deadline_ = system_.now() + std::chrono::seconds(2); }
  bool OutOfTime() { return system_.now() >= deadline_; }

  // Repeats |request| until it returns true. A camera can miss a request, or
  // report an error now and then.
  bool Repeat(const std::function<bool()>& request) {
    for (int attempt = 1;; ++attempt) {
      if (request()) return true;
      if (attempt == kAttempts || device_->IsGone() || OutOfTime()) {
        return false;
      }
      system_.pause();
    }
  }

  Answer Ask(const std::function<Answer()>& question) {
    Answer answer = Answer::kError;
    Repeat([&] {
      answer = question();
      return answer != Answer::kError;
    });
    return answer;
  }

  Answer Query(uint32_t id, v4l2_queryctrl* query) {
    return Ask([&] { return device_->Query(id, query); });
  }

  Answer HasItem(uint32_t id, int32_t item) {
    return Ask([&] { return device_->HasItem(id, item); });
  }

  bool Get(uint32_t id, int32_t* value) {
    return Repeat([&] { return device_->Get(id, value); });
  }

  // Some cameras report an error although they took the value.
  bool Write(uint32_t id, int32_t value) {
    return Repeat([&] {
      if (device_->Set(id, value)) return true;
      int32_t now = 0;
      return device_->Get(id, &now) && now == value;
    });
  }

  // The control's range (without its present value), as Dart sees it.
  // kNo when the camera doesn't have it, or it can't be set.
  Answer Limits(const Definition& definition, Range* range) {
    v4l2_queryctrl query = {};
    const Answer has = Query(definition.id, &query);
    if (has != Answer::kYes) return has;
    if ((query.flags & (V4L2_CTRL_FLAG_DISABLED | V4L2_CTRL_FLAG_READ_ONLY)) !=
            0 ||
        query.minimum >= query.maximum) {
      return Answer::kNo;
    }
    range->name = definition.name;
    if (definition.id == V4L2_CID_EXPOSURE_AUTO) {
      if (query.type != V4L2_CTRL_TYPE_MENU) return Answer::kNo;
      // Without both a manual and an automatic mode there is nothing to
      // switch.
      int32_t raw = 0;
      const Answer manual = HasItem(definition.id, V4L2_EXPOSURE_MANUAL);
      if (manual != Answer::kYes) return manual;
      const Answer automatic = AutoItem(&raw);
      if (automatic != Answer::kYes) return automatic;
    } else if (query.type != V4L2_CTRL_TYPE_INTEGER &&
               query.type != V4L2_CTRL_TYPE_BOOLEAN &&
               query.type != V4L2_CTRL_TYPE_MENU) {
      return Answer::kNo;
    }
    if (IsMode(definition.id)) {
      range->minimum = 0;
      range->maximum = 1;
      range->step = 1;
    } else {
      range->minimum = query.minimum;
      range->maximum = query.maximum;
      range->step = std::max(1, query.step);
    }
    range->default_value = Reported(definition.id, query.default_value);
    return Answer::kYes;
  }

  // The exposure mode in which the camera chooses the time. Aperture priority
  // is what webcams have; "auto" also chooses the iris.
  Answer AutoItem(int32_t* item) {
    for (int32_t candidate :
         {V4L2_EXPOSURE_APERTURE_PRIORITY, V4L2_EXPOSURE_AUTO}) {
      *item = candidate;
      const Answer has = HasItem(V4L2_CID_EXPOSURE_AUTO, candidate);
      if (has != Answer::kNo) return has;
    }
    return Answer::kNo;
  }

  // The V4L2 exposure mode for autoExposure |value|.
  bool ExposureMode(int64_t value, int32_t* raw) {
    if (value == 0) {
      *raw = V4L2_EXPOSURE_MANUAL;
      return true;
    }
    return AutoItem(raw) == Answer::kYes;
  }

  static bool IsMode(uint32_t id) {
    return id == V4L2_CID_EXPOSURE_AUTO || id == V4L2_CID_AUTO_WHITE_BALANCE;
  }

  static int32_t Reported(uint32_t id, int32_t raw) {
    if (!IsMode(id)) return raw;
    return IsOn(id, raw) ? 1 : 0;
  }

  // Whether the automatic mode is off, or the camera has none. Asked, as
  // drivers differ in what they do with a value while the mode is on: refuse
  // it, ignore it, or keep it for later.
  bool IsManual(uint32_t mode) {
    v4l2_queryctrl query = {};
    const Answer has = Query(mode, &query);
    if (has == Answer::kNo) return true;
    if (has == Answer::kYes && (query.flags & V4L2_CTRL_FLAG_DISABLED) != 0) {
      return true;
    }
    int32_t raw = 0;
    return has == Answer::kYes && Get(mode, &raw) && !IsOn(mode, raw);
  }

  // Remembers what a control is now, unless it was changed before.
  bool Remember(uint32_t id) {
    if (originals_.count(id) != 0) return true;
    int32_t raw = 0;
    if (!Get(id, &raw)) return false;
    originals_[id] = raw;
    return true;
  }

  // Turns off the automatic modes that are on and would make the camera refuse
  // a value that is to be set back: the app, or another one, may have turned
  // them on again. Setting back the modes comes last, and undoes this.
  void TurnModesOff() {
    for (const uint32_t mode :
         {uint32_t{V4L2_CID_EXPOSURE_AUTO},
          uint32_t{V4L2_CID_AUTO_WHITE_BALANCE}}) {
      const bool mode_changed = originals_.count(mode) != 0;
      bool needed = false;
      for (const Definition& definition : Definitions()) {
        if (originals_.count(definition.id) == 0) continue;
        needed = needed || definition.mode == mode;
        // Auto exposure can also choose the gain, but V4L2 lets it be set.
        needed = needed || (mode_changed && mode == V4L2_CID_EXPOSURE_AUTO &&
                            definition.id == V4L2_CID_GAIN);
      }
      int32_t raw = 0;
      if (!needed || !Get(mode, &raw) || !IsOn(mode, raw)) continue;
      if (Remember(mode)) Write(mode, OffValue(mode));
    }
  }

  std::unique_ptr<Device> device_;
  System system_;
  std::map<uint32_t, int32_t> originals_;
  std::chrono::steady_clock::time_point deadline_;
};

struct Error {
  std::string code;
  std::string message;
};

// The controls of every camera, by device path. A camera stays open from its
// first change until it is set back: the open device is that very camera, also
// when another one gets its path meanwhile. Otherwise it is only open during a
// request.
class Cameras {
 public:
  explicit Cameras(System system) : system_(std::move(system)) {}

  // Empty for a camera without controls, or that can't be opened.
  std::vector<Range> List(const std::string& path) {
    std::vector<Range> ranges;
    With(path, [&](Controls& controls) { ranges = controls.List(); });
    return ranges;
  }

  // Sets the controls in order. Stops at the first that fails, with |error|
  // set; what came before stays set. With |reported|, reads the last one back.
  // |stop| is asked before each one: when true, the rest fails.
  bool Set(const std::string& path,
           const std::vector<std::pair<std::string, int64_t>>& values,
           const std::function<bool()>& stop, int32_t* reported,
           Error* error) {
    bool opened = false;
    bool done = true;
    const auto set = [&](Controls& controls) {
      opened = true;
      for (const auto& value : values) {
        const Status status =
            stop() ? Status::kRefused
                   : controls.Set(value.first, value.second, reported);
        if (status == Status::kDone) continue;
        *error = Describe(status, value.first, value.second);
        done = false;
        return;
      }
    };
    if (values.empty()) return true;
    With(path, set);
    if (opened) return done;
    *error = Describe(Status::kUnavailable, values[0].first, values[0].second);
    return false;
  }

  // Sets back what was changed on one camera. Returns whether anything was
  // changed.
  bool Restore(const std::string& path) {
    const auto camera = cameras_.find(path);
    if (camera == cameras_.end()) return false;
    camera->second->Restore();
    if (!camera->second->changed()) cameras_.erase(camera);
    return true;
  }

  // The same on every camera.
  void RestoreAll() {
    std::vector<std::string> paths;
    for (const auto& camera : cameras_) paths.push_back(camera.first);
    for (const std::string& path : paths) Restore(path);
  }

 private:
  static Error Describe(Status status, const std::string& name,
                        int64_t value) {
    if (status == Status::kUnavailable) {
      return {"camera_control_unavailable",
              "The camera has no control " + name};
    }
    if (status == Status::kOutOfRange) {
      return {"camera_control_out_of_range",
              std::to_string(value) + " is outside the range of " + name};
    }
    return {"camera_control_failed",
            "The camera refused " + std::to_string(value) + " for " + name};
  }

  // Runs |use| with the camera at |path|, unless it can't be opened.
  void With(const std::string& path,
            const std::function<void(Controls&)>& use) {
    auto camera = cameras_.find(path);
    if (camera != cameras_.end() && camera->second->IsGone()) {
      // Unplugged. What it was set to before is not for the next camera.
      cameras_.erase(camera);
      camera = cameras_.end();
    }
    if (camera == cameras_.end()) {
      std::unique_ptr<Device> device = system_.open(path);
      if (device == nullptr) return;
      camera = cameras_
                   .emplace(path, std::make_unique<Controls>(std::move(device),
                                                             system_))
                   .first;
    }
    use(*camera->second);
    if (!camera->second->changed()) cameras_.erase(camera);
  }

  System system_;
  std::map<std::string, std::unique_ptr<Controls>> cameras_;
};

}  // namespace camera_controls

#endif  // CAMERA_DESKTOP_LINUX_CAMERA_CONTROLS_H_
