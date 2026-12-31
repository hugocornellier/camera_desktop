// Unit tests for linux/camera_controls.h (CameraDesktopPlugin.cameraControls
// on Linux): which controls are listed, how one is set, and that everything
// that was changed is set back, with a fake camera that fails the ways real
// ones do. From the repo root, on Linux (CI does this in the test-native-linux
// job):
//   g++ -std=c++17 -Wall -Wextra -Werror -Wconversion -Ilinux -Itest/native
//       test/native/linux_camera_controls_test.cc

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "camera_controls.h"
#include "check.h"

using camera_controls::Answer;
using camera_controls::Cameras;
using camera_controls::Device;
using camera_controls::Error;
using camera_controls::Range;
using camera_controls::System;

namespace {

constexpr uint32_t kExposureMode = V4L2_CID_EXPOSURE_AUTO;
constexpr uint32_t kExposureTime = V4L2_CID_EXPOSURE_ABSOLUTE;
constexpr uint32_t kGain = V4L2_CID_GAIN;
constexpr uint32_t kBrightness = V4L2_CID_BRIGHTNESS;
constexpr uint32_t kAutoWhite = V4L2_CID_AUTO_WHITE_BALANCE;
constexpr uint32_t kWhite = V4L2_CID_WHITE_BALANCE_TEMPERATURE;
constexpr uint32_t kFrameRatePriority = V4L2_CID_EXPOSURE_AUTO_PRIORITY;

using Write = std::pair<uint32_t, int32_t>;

struct FakeControl {
  uint32_t type = V4L2_CTRL_TYPE_INTEGER;
  int32_t minimum = 0;
  int32_t maximum = 255;
  int32_t step = 1;
  int32_t default_value = 100;
  uint32_t flags = 0;
  std::vector<int32_t> items;  // Of a menu.
  int32_t value = 100;
  // The next requests that fail, -1 for all.
  int failing_queries = 0;
  int failing_gets = 0;
  int failing_sets = 0;
  // A set that fails took the value all the same.
  bool takes_when_failing = false;
};

// A camera, plugged in or not.
struct FakeCamera {
  std::map<uint32_t, FakeControl> controls;
  bool gone = false;
  // How long every request takes.
  std::chrono::milliseconds delay{0};
  // Refuses the values an automatic mode chooses while it is on, as uvcvideo.
  bool refuses_in_auto = true;
  std::vector<Write> writes;  // Those the camera took.
  int requests = 0;
  int open = 0;
};

// Fails now, and counts down.
bool Fails(int* left) {
  if (*left == 0) return false;
  if (*left > 0) --*left;
  return true;
}

// Everything outside the rules: which camera is at which path, and the time.
struct World {
  std::map<std::string, std::shared_ptr<FakeCamera>> cameras;
  std::chrono::steady_clock::time_point now;
  int pauses = 0;
  int opens = 0;

  System system();
};

class FakeDevice : public Device {
 public:
  FakeDevice(World* world, std::shared_ptr<FakeCamera> camera)
      : world_(world), camera_(std::move(camera)) {
    ++camera_->open;
  }
  ~FakeDevice() override { --camera_->open; }

  Answer Query(uint32_t id, v4l2_queryctrl* query) override {
    if (!Request()) return Answer::kError;
    FakeControl* control = Find(id);
    if (control == nullptr) return Answer::kNo;
    if (Fails(&control->failing_queries)) return Answer::kError;
    *query = {};
    query->id = id;
    query->type = control->type;
    query->minimum = control->minimum;
    query->maximum = control->maximum;
    query->step = control->step;
    query->default_value = control->default_value;
    query->flags = control->flags;
    return Answer::kYes;
  }

  Answer HasItem(uint32_t id, int32_t item) override {
    if (!Request()) return Answer::kError;
    FakeControl* control = Find(id);
    if (control == nullptr) return Answer::kNo;
    const auto& items = control->items;
    return std::find(items.begin(), items.end(), item) != items.end()
               ? Answer::kYes
               : Answer::kNo;
  }

  bool Get(uint32_t id, int32_t* value) override {
    if (!Request()) return false;
    FakeControl* control = Find(id);
    if (control == nullptr || Fails(&control->failing_gets)) return false;
    *value = control->value;
    return true;
  }

  bool Set(uint32_t id, int32_t value) override {
    if (!Request()) return false;
    FakeControl* control = Find(id);
    if (control == nullptr) return false;
    if (camera_->refuses_in_auto &&
        ((id == kExposureTime && AutoExposureOn()) ||
         (id == kWhite && Find(kAutoWhite) != nullptr &&
          Find(kAutoWhite)->value != 0))) {
      return false;
    }
    if (control->type == V4L2_CTRL_TYPE_MENU &&
        std::find(control->items.begin(), control->items.end(), value) ==
            control->items.end()) {
      return false;
    }
    const bool fails = Fails(&control->failing_sets);
    if (fails && !control->takes_when_failing) return false;
    // As uvcvideo: the nearest step.
    if (control->type == V4L2_CTRL_TYPE_INTEGER && control->step > 1) {
      value = control->minimum +
              (value - control->minimum + control->step / 2) / control->step *
                  control->step;
    }
    control->value = value;
    camera_->writes.emplace_back(id, value);
    return !fails;
  }

  bool IsGone() override { return camera_->gone; }

 private:
  bool Request() {
    ++camera_->requests;
    world_->now += camera_->delay;
    return !camera_->gone;
  }

  FakeControl* Find(uint32_t id) {
    const auto control = camera_->controls.find(id);
    return control == camera_->controls.end() ? nullptr : &control->second;
  }

  bool AutoExposureOn() {
    FakeControl* mode = Find(kExposureMode);
    return mode != nullptr && mode->value != V4L2_EXPOSURE_MANUAL;
  }

  World* world_;
  std::shared_ptr<FakeCamera> camera_;
};

System World::system() {
  System system;
  system.open = [this](const std::string& path) -> std::unique_ptr<Device> {
    ++opens;
    const auto camera = cameras.find(path);
    if (camera == cameras.end() || camera->second->gone) return nullptr;
    return std::make_unique<FakeDevice>(this, camera->second);
  };
  system.pause = [this] {
    ++pauses;
    now += std::chrono::milliseconds(30);
  };
  system.now = [this] { return now; };
  return system;
}

// A usual webcam: automatic exposure and white balance, both on.
std::shared_ptr<FakeCamera> Webcam() {
  auto camera = std::make_shared<FakeCamera>();
  FakeControl mode;
  mode.type = V4L2_CTRL_TYPE_MENU;
  mode.maximum = 3;
  mode.items = {V4L2_EXPOSURE_MANUAL, V4L2_EXPOSURE_APERTURE_PRIORITY};
  mode.value = mode.default_value = V4L2_EXPOSURE_APERTURE_PRIORITY;
  camera->controls[kExposureMode] = mode;
  FakeControl time;
  time.minimum = 3;
  time.maximum = 2047;
  time.value = 250;
  time.default_value = 156;
  camera->controls[kExposureTime] = time;
  FakeControl gain;
  gain.value = 64;
  gain.default_value = 0;
  camera->controls[kGain] = gain;
  FakeControl brightness;
  brightness.minimum = -64;
  brightness.maximum = 64;
  brightness.value = 5;
  brightness.default_value = 0;
  camera->controls[kBrightness] = brightness;
  FakeControl auto_white;
  auto_white.type = V4L2_CTRL_TYPE_BOOLEAN;
  auto_white.maximum = 1;
  auto_white.value = auto_white.default_value = 1;
  camera->controls[kAutoWhite] = auto_white;
  FakeControl white;
  white.minimum = 2000;
  white.maximum = 6500;
  white.step = 10;
  white.value = 4000;
  white.default_value = 4600;
  camera->controls[kWhite] = white;
  FakeControl priority;
  priority.type = V4L2_CTRL_TYPE_BOOLEAN;
  priority.maximum = 1;
  priority.value = 1;
  camera->controls[kFrameRatePriority] = priority;
  return camera;
}

const char* const kPath = "/dev/video0";

// One webcam at kPath, and the plugin's side of it.
struct Fixture {
  World world;
  std::shared_ptr<FakeCamera> camera = Webcam();
  Cameras cameras{world.system()};
  Error error;
  int32_t reported = -1;

  Fixture() { world.cameras[kPath] = camera; }

  // Sets one and reads it back, as setCameraControl.
  bool Set(const std::string& name, int64_t value) {
    error = Error();
    reported = -1;
    return cameras.Set(kPath, {{name, value}}, [] { return false; },
                       &reported, &error);
  }

  // Sets several, as setCameraControls.
  bool SetAll(const std::vector<std::pair<std::string, int64_t>>& values) {
    error = Error();
    return cameras.Set(kPath, values, [] { return false; }, nullptr, &error);
  }

  std::map<uint32_t, int32_t> Values() const {
    std::map<uint32_t, int32_t> values;
    for (const auto& control : camera->controls) {
      values[control.first] = control.second.value;
    }
    return values;
  }

  FakeControl& control(uint32_t id) { return camera->controls[id]; }
};

const Range* FindRange(const std::vector<Range>& ranges,
                       const std::string& name) {
  for (const Range& range : ranges) {
    if (range.name == name) return &range;
  }
  return nullptr;
}

// --- Listing ---

void ListsWhatTheCameraHas() {
  Fixture f;
  const auto before = f.Values();
  const std::vector<Range> ranges = f.cameras.List(kPath);
  // Not the frame rate priority, which is fixedFrameRate's.
  CHECK(ranges.size() == 6);
  const Range* time = FindRange(ranges, "exposureTime");
  CHECK(time != nullptr && time->minimum == 3 && time->maximum == 2047 &&
        time->step == 1 && time->default_value == 156 && time->value == 250);
  const Range* brightness = FindRange(ranges, "brightness");
  CHECK(brightness != nullptr && brightness->minimum == -64 &&
        brightness->maximum == 64 && brightness->value == 5);
  const Range* white = FindRange(ranges, "whiteBalanceTemperature");
  CHECK(white != nullptr && white->minimum == 2000 && white->maximum == 6500 &&
        white->step == 10 && white->value == 4000);
  const Range* mode = FindRange(ranges, "autoExposure");
  CHECK(mode != nullptr && mode->minimum == 0 && mode->maximum == 1 &&
        mode->step == 1 && mode->default_value == 1 && mode->value == 1);
  const Range* auto_white = FindRange(ranges, "autoWhiteBalance");
  CHECK(auto_white != nullptr && auto_white->minimum == 0 &&
        auto_white->maximum == 1 && auto_white->value == 1);
  // Listing changes nothing, and leaves nothing open.
  CHECK(f.Values() == before);
  CHECK(f.camera->writes.empty());
  CHECK(f.camera->open == 0);
}

void LeavesOutWhatCannotBeSet() {
  Fixture f;
  f.control(kGain).flags = V4L2_CTRL_FLAG_DISABLED;
  f.control(kBrightness).flags = V4L2_CTRL_FLAG_READ_ONLY;
  f.control(kWhite).minimum = f.control(kWhite).maximum;
  // The camera chooses it for now, but it can be set after a change of mode.
  f.control(kExposureTime).flags = V4L2_CTRL_FLAG_INACTIVE;
  f.control(kExposureTime).step = 0;
  const std::vector<Range> ranges = f.cameras.List(kPath);
  CHECK(FindRange(ranges, "gain") == nullptr);
  CHECK(FindRange(ranges, "brightness") == nullptr);
  CHECK(FindRange(ranges, "whiteBalanceTemperature") == nullptr);
  const Range* time = FindRange(ranges, "exposureTime");
  CHECK(time != nullptr && time->step == 1);
  CHECK(!f.Set("gain", 1));
  CHECK(f.error.code == "camera_control_unavailable");
  CHECK(!f.Set("brightness", 1));
  CHECK(f.error.code == "camera_control_unavailable");
}

void ExposureModesDiffer() {
  Fixture f;
  FakeControl& mode = f.control(kExposureMode);
  const auto listed = [&f] {
    const std::vector<Range> ranges = f.cameras.List(kPath);
    const Range* range = FindRange(ranges, "autoExposure");
    return range == nullptr ? -1 : range->value;
  };
  // A camera with an iris: "auto" is on, "shutter priority" is off.
  mode.items = {V4L2_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL,
                V4L2_EXPOSURE_SHUTTER_PRIORITY};
  mode.value = V4L2_EXPOSURE_AUTO;
  CHECK(listed() == 1);
  mode.value = V4L2_EXPOSURE_SHUTTER_PRIORITY;
  CHECK(listed() == 0);
  CHECK(f.Set("autoExposure", 1) && f.reported == 1);
  CHECK(mode.value == V4L2_EXPOSURE_AUTO);
  CHECK(f.Set("autoExposure", 0) && f.reported == 0);
  CHECK(mode.value == V4L2_EXPOSURE_MANUAL);
  // Set back to exactly what it was, not just to off.
  f.cameras.Restore(kPath);
  CHECK(mode.value == V4L2_EXPOSURE_SHUTTER_PRIORITY);
  // Nothing to switch.
  mode.items = {V4L2_EXPOSURE_APERTURE_PRIORITY};
  CHECK(listed() == -1);
  mode.items = {V4L2_EXPOSURE_MANUAL};
  CHECK(listed() == -1);
  CHECK(!f.Set("autoExposure", 0));
  CHECK(f.error.code == "camera_control_unavailable");
}

void ListsNothingWithoutACamera() {
  Fixture f;
  CHECK(f.cameras.List("/dev/video9").empty());
  CHECK(!f.cameras.Set("/dev/video9", {{"gain", 1}}, [] { return false; },
                       &f.reported, &f.error));
  CHECK(f.error.code == "camera_control_unavailable");
  CHECK(f.error.message == "The camera has no control gain");
  f.camera->controls.clear();
  CHECK(f.cameras.List(kPath).empty());
}

void ListsAControlThatFailsAtFirst() {
  Fixture f;
  f.control(kGain).failing_queries = 2;
  f.control(kBrightness).failing_gets = 2;
  f.control(kWhite).failing_gets = 3;
  const std::vector<Range> ranges = f.cameras.List(kPath);
  CHECK(FindRange(ranges, "gain") != nullptr);
  CHECK(FindRange(ranges, "brightness") != nullptr);
  CHECK(FindRange(ranges, "whiteBalanceTemperature") == nullptr);
  CHECK(FindRange(ranges, "autoExposure") != nullptr);
}

// --- Setting ---

void SetsAndReadsBack() {
  Fixture f;
  CHECK(f.Set("gain", 10));
  CHECK(f.reported == 10);
  CHECK(f.control(kGain).value == 10);
  // The camera's own value, not the one asked for.
  CHECK(f.Set("autoWhiteBalance", 0));
  CHECK(f.Set("whiteBalanceTemperature", 3004));
  CHECK(f.reported == 3000);
  CHECK(f.Set("autoExposure", 0) && f.reported == 0);
  CHECK(f.Set("exposureTime", 100) && f.reported == 100);
  CHECK(f.Set("brightness", -64) && f.reported == -64);
}

void RefusesWhatIsOutOfRange() {
  Fixture f;
  for (const int64_t value :
       {int64_t{-1}, int64_t{256}, int64_t{4294967296}, INT64_MIN, INT64_MAX}) {
    CHECK(!f.Set("gain", value));
    CHECK(f.error.code == "camera_control_out_of_range");
    CHECK(f.error.message ==
          std::to_string(value) + " is outside the range of gain");
  }
  CHECK(!f.Set("autoExposure", 3));
  CHECK(f.error.code == "camera_control_out_of_range");
  CHECK(!f.Set("zoom", 1));
  CHECK(f.error.code == "camera_control_unavailable");
  CHECK(f.error.message == "The camera has no control zoom");
  CHECK(f.camera->writes.empty());
  CHECK(f.camera->open == 0);
}

// Also with a driver that would take the value, or ignore it.
void RefusesAValueTheCameraChooses() {
  for (const bool refuses : {true, false}) {
    Fixture f;
    f.camera->refuses_in_auto = refuses;
    CHECK(!f.Set("exposureTime", 100));
    CHECK(f.error.code == "camera_control_failed");
    CHECK(f.error.message == "The camera refused 100 for exposureTime");
    CHECK(!f.Set("whiteBalanceTemperature", 3000));
    CHECK(f.error.code == "camera_control_failed");
    // The automatic modes were not turned off for it.
    CHECK(f.camera->writes.empty());
    CHECK(f.camera->open == 0);
    // Out of range is said first.
    CHECK(!f.Set("exposureTime", 1));
    CHECK(f.error.code == "camera_control_out_of_range");
  }
}

void SetsATimeWithoutAnAutomaticMode() {
  Fixture f;
  f.camera->controls.erase(kExposureMode);
  CHECK(f.Set("exposureTime", 100) && f.reported == 100);
}

void AsksAgainWhenTheCameraFails() {
  Fixture f;
  f.control(kGain).failing_sets = 2;
  CHECK(f.Set("gain", 10) && f.reported == 10);
  CHECK(f.world.pauses == 2);
  f.control(kGain).failing_sets = 3;
  CHECK(!f.Set("gain", 20));
  CHECK(f.error.code == "camera_control_failed");
  CHECK(f.control(kGain).failing_sets == 0);  // Three attempts, not more.
  // It reports an error but took the value.
  f.control(kGain).failing_sets = -1;
  f.control(kGain).takes_when_failing = true;
  CHECK(f.Set("gain", 30) && f.reported == 30);
  f.control(kGain).failing_sets = 0;
  f.cameras.Restore(kPath);
  CHECK(f.control(kGain).value == 64);
}

// A value that can't be known can't be set back, so it isn't changed.
void ChangesNothingItCannotSetBack() {
  Fixture f;
  f.control(kGain).failing_gets = -1;
  CHECK(!f.Set("gain", 10));
  CHECK(f.error.code == "camera_control_failed");
  CHECK(f.camera->writes.empty());
}

void FailsWhenTheControlDoesNotAnswer() {
  Fixture f;
  f.control(kGain).failing_queries = -1;
  CHECK(!f.Set("gain", 10));
  CHECK(f.error.code == "camera_control_failed");
  f.control(kExposureMode).failing_gets = -1;
  CHECK(!f.Set("exposureTime", 10));
  CHECK(f.error.code == "camera_control_failed");
  CHECK(f.camera->writes.empty());
}

void SetsSeveralInOrder() {
  Fixture f;
  CHECK(f.SetAll({{"autoExposure", 0}, {"exposureTime", 50}, {"gain", 1}}));
  CHECK(f.camera->writes ==
        std::vector<Write>({{kExposureMode, V4L2_EXPOSURE_MANUAL},
                            {kExposureTime, 50},
                            {kGain, 1}}));
  // The first that fails is the last: what came before stays.
  CHECK(!f.SetAll({{"gain", 2}, {"brightness", 65}, {"exposureTime", 60}}));
  CHECK(f.error.code == "camera_control_out_of_range");
  CHECK(f.error.message == "65 is outside the range of brightness");
  CHECK(f.control(kGain).value == 2);
  CHECK(f.control(kExposureTime).value == 50);
  CHECK(f.SetAll({}));
}

void StopsWhenTheAppCloses() {
  Fixture f;
  int asked = 0;
  CHECK(!f.cameras.Set(kPath, {{"gain", 1}, {"brightness", 1}},
                       [&asked] { return ++asked > 1; }, nullptr, &f.error));
  CHECK(f.error.code == "camera_control_failed");
  CHECK(f.control(kGain).value == 1);
  CHECK(f.control(kBrightness).value == 5);
  f.cameras.RestoreAll();
  CHECK(f.control(kGain).value == 64);
}

// --- Setting back ---

void SetsEverythingBack() {
  Fixture f;
  const auto before = f.Values();
  CHECK(f.SetAll({{"autoExposure", 0},
                  {"exposureTime", 50},
                  {"autoWhiteBalance", 0},
                  {"whiteBalanceTemperature", 3000},
                  {"gain", 1},
                  {"gain", 2},
                  {"brightness", 7}}));
  CHECK(f.camera->open == 1);
  f.camera->writes.clear();
  CHECK(f.cameras.Restore(kPath));
  CHECK(f.Values() == before);
  // The automatic modes last.
  CHECK(f.camera->writes ==
        std::vector<Write>({{kExposureTime, 250},
                            {kGain, 64},
                            {kBrightness, 5},
                            {kWhite, 4000},
                            {kAutoWhite, 1},
                            {kExposureMode, V4L2_EXPOSURE_APERTURE_PRIORITY}}));
  // Once, and then the camera is left alone.
  CHECK(f.camera->open == 0);
  f.camera->writes.clear();
  const int requests = f.camera->requests;
  CHECK(!f.cameras.Restore(kPath));
  f.cameras.RestoreAll();
  CHECK(f.camera->requests == requests);
}

// Nothing was set: nothing is sent, not even opened.
void LeavesAnUnchangedCameraAlone() {
  Fixture f;
  f.cameras.List(kPath);
  const int requests = f.camera->requests;
  const int opens = f.world.opens;
  CHECK(!f.cameras.Restore(kPath));
  f.cameras.RestoreAll();
  CHECK(f.camera->requests == requests);
  CHECK(f.world.opens == opens);
}

void SetsBackWithTheModeOnAgain() {
  Fixture f;
  const auto before = f.Values();
  CHECK(f.SetAll({{"autoExposure", 0},
                  {"exposureTime", 50},
                  {"gain", 3},
                  {"autoExposure", 1},
                  {"autoWhiteBalance", 0},
                  {"whiteBalanceTemperature", 3000},
                  {"autoWhiteBalance", 1}}));
  f.cameras.Restore(kPath);
  CHECK(f.Values() == before);
}

// The app never changed the mode: another program turned it on. It stays on.
void SetsBackWithTheModeTurnedOnByAnother() {
  Fixture f;
  f.control(kExposureMode).value = V4L2_EXPOSURE_MANUAL;
  CHECK(f.Set("exposureTime", 50));
  f.control(kExposureMode).value = V4L2_EXPOSURE_APERTURE_PRIORITY;
  f.cameras.Restore(kPath);
  CHECK(f.control(kExposureTime).value == 250);
  CHECK(f.control(kExposureMode).value == V4L2_EXPOSURE_APERTURE_PRIORITY);
}

// A gain that was set with auto exposure on is set back with it on.
void LeavesTheModeAloneForTheGain() {
  Fixture f;
  CHECK(f.Set("gain", 3));
  f.camera->writes.clear();
  f.cameras.Restore(kPath);
  CHECK(f.camera->writes == std::vector<Write>({{kGain, 64}}));
}

// Failed and refused requests in between don't replace what is remembered.
void KeepsTheFirstValues() {
  Fixture f;
  CHECK(f.Set("gain", 10));
  f.control(kGain).failing_sets = -1;
  CHECK(!f.Set("gain", 20));
  f.control(kGain).failing_sets = 0;
  CHECK(!f.Set("gain", 1000));
  CHECK(!f.Set("exposureTime", 100));
  CHECK(!f.Set("zoom", 100));
  CHECK(f.Set("gain", 30));
  f.cameras.List(kPath);
  f.cameras.Restore(kPath);
  CHECK(f.control(kGain).value == 64);
}

void TriesAgainWhatCouldNotBeSetBack() {
  Fixture f;
  const auto before = f.Values();
  CHECK(f.SetAll({{"autoExposure", 0}, {"exposureTime", 50}, {"gain", 1}}));
  f.control(kExposureTime).failing_sets = 3;
  f.cameras.Restore(kPath);
  // The rest was.
  CHECK(f.control(kExposureTime).value == 50);
  CHECK(f.control(kGain).value == 64);
  CHECK(f.control(kExposureMode).value == V4L2_EXPOSURE_APERTURE_PRIORITY);
  CHECK(f.camera->open == 1);
  // When the app closes. The mode is on again by now.
  f.cameras.RestoreAll();
  CHECK(f.Values() == before);
  CHECK(f.camera->open == 0);
}

void SetsBackEveryCamera() {
  Fixture f;
  auto other = Webcam();
  other->controls[kGain].value = 77;
  f.world.cameras["/dev/video2"] = other;
  CHECK(f.Set("gain", 1));
  CHECK(f.cameras.Set("/dev/video2", {{"gain", 2}}, [] { return false; },
                      nullptr, &f.error));
  f.cameras.Restore(kPath);
  CHECK(f.control(kGain).value == 64);
  CHECK(other->controls[kGain].value == 2);
  f.cameras.RestoreAll();
  CHECK(other->controls[kGain].value == 77);
}

// fixedFrameRate turns its control off and on by itself, in either order.
void LeavesFixedFrameRateAlone() {
  for (const bool released_first : {true, false}) {
    Fixture f;
    CHECK(f.SetAll({{"autoExposure", 0}, {"exposureTime", 50}}));
    f.control(kFrameRatePriority).value = 0;
    if (released_first) f.control(kFrameRatePriority).value = 1;
    f.cameras.Restore(kPath);
    CHECK(f.control(kFrameRatePriority).value == (released_first ? 1 : 0));
    for (const Write& write : f.camera->writes) {
      CHECK(write.first != kFrameRatePriority);
    }
  }
}

// --- Unplugged ---

void ForgetsAnUnpluggedCamera() {
  Fixture f;
  CHECK(f.Set("gain", 1));
  f.camera->gone = true;
  CHECK(!f.Set("gain", 2));
  CHECK(f.error.code == "camera_control_unavailable");
  CHECK(f.cameras.List(kPath).empty());
  f.cameras.RestoreAll();
  CHECK(f.camera->open == 0);
}

// Another camera gets the path. It must not get the first one's values.
void NeverSetsBackAnotherCamera() {
  for (const bool used : {true, false}) {
    Fixture f;
    CHECK(f.Set("gain", 1));
    f.camera->gone = true;
    auto other = Webcam();
    other->controls[kGain].value = 200;
    f.world.cameras[kPath] = other;
    if (used) {
      CHECK(f.Set("brightness", 9));
      CHECK(other->controls[kBrightness].value == 9);
    }
    f.cameras.Restore(kPath);
    f.cameras.RestoreAll();
    CHECK(other->controls[kGain].value == 200);
    CHECK(other->controls[kBrightness].value == 5);
    CHECK(other->writes.size() == (used ? 2 : 0));
    CHECK(f.camera->open == 0);
    CHECK(other->open == 0);
  }
}

// --- A camera that hangs: every request takes 5 seconds and fails ---

void DoesNotRepeatWhatTakesTooLong() {
  Fixture f;
  CHECK(f.SetAll({{"gain", 1}, {"brightness", 1}, {"autoWhiteBalance", 0}}));
  f.camera->delay = std::chrono::seconds(5);
  for (auto& control : f.camera->controls) {
    control.second.failing_queries = -1;
    control.second.failing_gets = -1;
    control.second.failing_sets = -1;
  }
  f.camera->requests = 0;
  CHECK(!f.Set("gain", 2));
  CHECK(f.error.code == "camera_control_failed");
  CHECK(f.camera->requests == 1);
  f.camera->requests = 0;
  CHECK(f.cameras.List(kPath).empty());
  CHECK(f.camera->requests == 1);
  f.camera->requests = 0;
  f.cameras.Restore(kPath);
  CHECK(f.camera->requests == 2);  // One write, and one look at the value.
  // It answers again: nothing was lost.
  f.camera->delay = std::chrono::seconds(0);
  for (auto& control : f.camera->controls) {
    control.second.failing_queries = 0;
    control.second.failing_gets = 0;
    control.second.failing_sets = 0;
  }
  f.cameras.RestoreAll();
  CHECK(f.control(kGain).value == 64);
  CHECK(f.control(kBrightness).value == 5);
  CHECK(f.control(kAutoWhite).value == 1);
}

}  // namespace

int main() {
  ListsWhatTheCameraHas();
  LeavesOutWhatCannotBeSet();
  ExposureModesDiffer();
  ListsNothingWithoutACamera();
  ListsAControlThatFailsAtFirst();
  SetsAndReadsBack();
  RefusesWhatIsOutOfRange();
  RefusesAValueTheCameraChooses();
  SetsATimeWithoutAnAutomaticMode();
  AsksAgainWhenTheCameraFails();
  ChangesNothingItCannotSetBack();
  FailsWhenTheControlDoesNotAnswer();
  SetsSeveralInOrder();
  StopsWhenTheAppCloses();
  SetsEverythingBack();
  LeavesAnUnchangedCameraAlone();
  SetsBackWithTheModeOnAgain();
  SetsBackWithTheModeTurnedOnByAnother();
  LeavesTheModeAloneForTheGain();
  KeepsTheFirstValues();
  TriesAgainWhatCouldNotBeSetBack();
  SetsBackEveryCamera();
  LeavesFixedFrameRateAlone();
  ForgetsAnUnpluggedCamera();
  NeverSetsBackAnotherCamera();
  DoesNotRepeatWhatTakesTooLong();
  return FinishTests("linux_camera_controls_test");
}
