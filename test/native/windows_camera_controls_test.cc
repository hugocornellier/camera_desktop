// Tests for windows/camera_controls.h and windows/camera_control_worker.h:
// the rules for listing, setting and restoring camera controls, and the
// thread they run on. The cameras are fakes.
//
// Plain C++: builds with any compiler, no camera and no Windows needed. See
// .github/workflows/ci.yml for the build commands.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "camera_control_worker.h"
#include "camera_controls.h"
#include "check.h"

using namespace camera_controls;

namespace {

// What a camera keeps, also while nothing has it open.
struct FakeCamera {
  struct Item {
    Range range;
    Setting now;
  };
  std::map<Property, Item> items;
  // Every value taken, such as "exposure -5 manual".
  std::vector<std::string> log;
  int requests = 0;
  int waits = 0;
  int most_waits = 1000;
  // Fail this many of the next requests of each kind.
  int fail_ranges = 0;
  int fail_gets = 0;
  int fail_sets = 0;
  // Fail this many sets after taking the value.
  int false_failures = 0;
  // Take a value but keep the old one.
  bool ignores_values = false;
  // This one always fails to be set.
  bool refuses = false;
  Property refused = Property::kGain;
};

const char* NameOf(Property property) {
  switch (property) {
    case Property::kExposure:     return "exposure";
    case Property::kGain:         return "gain";
    case Property::kBrightness:   return "brightness";
    case Property::kContrast:     return "contrast";
    case Property::kGamma:        return "gamma";
    case Property::kSharpness:    return "sharpness";
    case Property::kBacklight:    return "backlight";
    case Property::kWhiteBalance: return "white balance";
  }
  return "?";
}

class FakeDevice : public Device {
 public:
  explicit FakeDevice(FakeCamera* camera) : camera_(camera) {}

  Answer GetRange(Property property, Range* range) override {
    ++camera_->requests;
    if (Fails(&camera_->fail_ranges)) return Answer::kFailed;
    const auto item = camera_->items.find(property);
    if (item == camera_->items.end()) return Answer::kNone;
    *range = item->second.range;
    return Answer::kOk;
  }

  Answer Get(Property property, Setting* setting) override {
    ++camera_->requests;
    if (Fails(&camera_->fail_gets)) return Answer::kFailed;
    const auto item = camera_->items.find(property);
    if (item == camera_->items.end()) return Answer::kNone;
    *setting = item->second.now;
    return Answer::kOk;
  }

  Answer Set(Property property, const Setting& setting) override {
    ++camera_->requests;
    if (Fails(&camera_->fail_sets)) return Answer::kFailed;
    if (camera_->refuses && camera_->refused == property) {
      return Answer::kFailed;
    }
    const auto item = camera_->items.find(property);
    if (item == camera_->items.end()) return Answer::kNone;
    const Range& range = item->second.range;
    if (setting.value < range.minimum || setting.value > range.maximum ||
        (setting.flags != kAuto && setting.flags != kManual) ||
        (setting.flags & range.caps) == 0) {
      return Answer::kFailed;
    }
    item->second.now.flags = setting.flags;
    if (setting.flags == kManual && !camera_->ignores_values) {
      item->second.now.value = setting.value;
    }
    camera_->log.push_back(
        std::string(NameOf(property)) + " " +
        (setting.flags == kAuto ? "auto" : std::to_string(setting.value)));
    return Fails(&camera_->false_failures) ? Answer::kFailed : Answer::kOk;
  }

  bool Wait() override {
    ++camera_->waits;
    return camera_->waits <= camera_->most_waits;
  }

 private:
  static bool Fails(int* times) {
    if (*times <= 0) return false;
    --*times;
    return true;
  }

  FakeCamera* camera_;
};

constexpr int32_t kBoth = kAuto | kManual;

// A UVC webcam: exposure 2^-11 to 2^-2 s and white balance, both automatic,
// and a few plain controls.
FakeCamera Webcam() {
  FakeCamera camera;
  camera.items[Property::kExposure] = {{-11, -2, 1, -5, kBoth}, {-6, kAuto}};
  camera.items[Property::kGain] = {{0, 255, 1, 0, kManual}, {64, kManual}};
  camera.items[Property::kBrightness] = {{-64, 64, 1, 0, kManual},
                                         {3, kManual}};
  camera.items[Property::kSharpness] = {{0, 100, 25, 50, kManual},
                                        {75, kManual}};
  camera.items[Property::kWhiteBalance] = {{2800, 6500, 10, 4600, kBoth},
                                           {5000, kAuto}};
  return camera;
}

using Log = std::vector<std::string>;

bool Is(const Control& control, const char* name, int32_t minimum,
        int32_t maximum, int32_t step, int32_t default_value, int32_t value) {
  return control.name == name && control.minimum == minimum &&
         control.maximum == maximum && control.step == step &&
         control.default_value == default_value && control.value == value;
}

// Sets a control and returns the error's code, or "" when it was set.
std::string SetCode(CameraControls& controls, FakeCamera& camera,
                    const std::string& name, int64_t value,
                    int32_t* reported = nullptr) {
  FakeDevice device(&camera);
  return controls.Set(&device, name, value, reported).code;
}

void Restore(CameraControls& controls, FakeCamera& camera) {
  FakeDevice device(&camera);
  controls.Restore(device);
}

void TestExposureTime() {
  // 2^n seconds in units of 100 microseconds.
  CHECK(ExposureTime(2) == 40000);
  CHECK(ExposureTime(1) == 20000);
  CHECK(ExposureTime(0) == 10000);
  CHECK(ExposureTime(-1) == 5000);
  CHECK(ExposureTime(-4) == 625);
  CHECK(ExposureTime(-5) == 313);  // 312.5
  CHECK(ExposureTime(-6) == 156);  // 156.25
  CHECK(ExposureTime(-7) == 78);   // 78.125
  CHECK(ExposureTime(-8) == 39);   // 39.06
  CHECK(ExposureTime(-9) == 20);   // 19.53
  CHECK(ExposureTime(-10) == 10);  // 9.77
  CHECK(ExposureTime(-11) == 5);   // 4.88
  CHECK(ExposureTime(-12) == 2);   // 2.44
  CHECK(ExposureTime(-13) == 1);   // 1.22
  // Never 0, however short.
  CHECK(ExposureTime(-14) == 1);
  CHECK(ExposureTime(-15) == 1);
  CHECK(ExposureTime(-20) == 1);
  CHECK(ExposureTime(INT32_MIN) == 1);
  // The longest that fit.
  CHECK(ExposureTime(17) == 1310720000);
  CHECK(ExposureTime(18) == 1310720000);
  CHECK(ExposureTime(INT32_MAX) == 1310720000);
}

void TestExposureRange() {
  ExposureRange range;
  CHECK(ReadExposureRange({-11, -2, 1, -5, kBoth}, &range));
  CHECK(range.first == -11 && range.last == -2 && range.step == 1);
  // The last that the steps reach.
  CHECK(ReadExposureRange({-10, -3, 2, -5, kBoth}, &range));
  CHECK(range.first == -10 && range.last == -4 && range.step == 2);
  // A step of 0 counts as 1.
  CHECK(ReadExposureRange({-3, -1, 0, -2, kBoth}, &range));
  CHECK(range.step == 1);
  // Out of this world: only what can be told, still on the camera's steps.
  CHECK(ReadExposureRange({-101, 1000, 3, 0, kBoth}, &range));
  CHECK(range.first == -20 && range.last == 16 && range.step == 3);
  CHECK(ReadExposureRange({INT32_MIN, INT32_MAX, 1, 0, kBoth}, &range));
  CHECK(range.first == -20 && range.last == 17);
  // No two different times.
  CHECK(!ReadExposureRange({-5, -5, 1, -5, kBoth}, &range));
  CHECK(!ReadExposureRange({-2, -5, 1, -5, kBoth}, &range));
  CHECK(!ReadExposureRange({-15, -13, 1, -13, kBoth}, &range));
  CHECK(!ReadExposureRange({-5, -2, 10, -5, kBoth}, &range));
  CHECK(!ReadExposureRange({20, 30, 1, 20, kBoth}, &range));
  CHECK(!ReadExposureRange({INT32_MIN, -30, 1, -30, kBoth}, &range));
  CHECK(!ReadExposureRange({-5, INT32_MAX, INT32_MAX, 0, kBoth}, &range));
}

void TestNearestExposure() {
  const ExposureRange all = {-11, -2, 1};
  // Every time the camera has comes back to its own exponent.
  for (int32_t n = -13; n <= 5; ++n) {
    CHECK(NearestExposure({-13, 5, 1}, ExposureTime(n)) == n);
  }
  CHECK(NearestExposure(all, 300) == -5);   // 313
  CHECK(NearestExposure(all, 235) == -5);   // 78 away, and 156 is 79 away
  CHECK(NearestExposure(all, 234) == -6);
  CHECK(NearestExposure(all, 333) == -5);   // 1/30 s
  CHECK(NearestExposure(all, 167) == -6);   // 1/60 s
  CHECK(NearestExposure(all, 5) == -11);
  CHECK(NearestExposure(all, 2500) == -2);
  // Equally near: the shorter.
  CHECK(NearestExposure({0, 1, 1}, 15000) == 0);
  CHECK(NearestExposure({-10, -9, 1}, 15) == -10);
  CHECK(NearestExposure({0, 1, 1}, 15001) == 1);
  // On the camera's steps.
  CHECK(NearestExposure({-10, -4, 2}, 313) == -6);  // 156 or 625
  CHECK(NearestExposure({-10, -4, 2}, 400) == -4);
  // Times that round to the same number: the longest of them.
  CHECK(NearestExposure({-16, -2, 1}, 1) == -13);
  CHECK(NearestExposure({-20, -14, 2}, 1) == -14);
  CHECK(NearestExposure({-16, -2, 1}, 2) == -12);
}

void TestList() {
  FakeCamera camera = Webcam();
  FakeDevice device(&camera);
  const std::vector<Control> controls = CameraControls::List(device);
  CHECK(controls.size() == 7);
  if (controls.size() != 7) return;
  CHECK(Is(controls[0], "exposureTime", 5, 2500, 1, 313, 156));
  CHECK(Is(controls[1], "gain", 0, 255, 1, 0, 64));
  CHECK(Is(controls[2], "brightness", -64, 64, 1, 0, 3));
  CHECK(Is(controls[3], "sharpness", 0, 100, 25, 50, 75));
  CHECK(Is(controls[4], "whiteBalanceTemperature", 2800, 6500, 10, 4600,
           5000));
  CHECK(Is(controls[5], "autoWhiteBalance", 0, 1, 1, 1, 1));
  CHECK(Is(controls[6], "autoExposure", 0, 1, 1, 1, 1));
  // Listing sets nothing.
  CHECK(camera.log.empty());
}

void TestListLeavesOutWhatCannotBeSet() {
  FakeCamera camera;
  {
    FakeDevice device(&camera);
    CHECK(CameraControls::List(device).empty());
  }
  // One value only, always automatic, and nothing at all.
  camera.items[Property::kGain] = {{5, 5, 1, 5, kManual}, {5, kManual}};
  camera.items[Property::kContrast] = {{0, 9, 1, 5, kAuto}, {5, kAuto}};
  camera.items[Property::kGamma] = {{0, 9, 1, 5, 0}, {5, 0}};
  camera.items[Property::kWhiteBalance] = {{1, 9, 1, 5, kAuto}, {5, kAuto}};
  FakeDevice device(&camera);
  CHECK(CameraControls::List(device).empty());
  CameraControls controls;
  for (const char* name : {"gain", "contrast", "gamma", "autoWhiteBalance",
                           "whiteBalanceTemperature", "sharpness"}) {
    CHECK(SetCode(controls, camera, name, 1) == "camera_control_unavailable");
  }
  CHECK(!controls.changed());
  CHECK(camera.log.empty());
  // A mode can be there without a range of values, and the other way round.
  camera.items.clear();
  camera.items[Property::kExposure] = {{-5, -5, 1, -5, kBoth}, {-5, kManual}};
  camera.items[Property::kWhiteBalance] = {{1, 9, 0, 5, kManual},
                                           {5, kManual}};
  const std::vector<Control> listed = CameraControls::List(device);
  CHECK(listed.size() == 2);
  if (listed.size() != 2) return;
  CHECK(Is(listed[0], "whiteBalanceTemperature", 1, 9, 1, 5, 5));
  CHECK(Is(listed[1], "autoExposure", 0, 1, 1, 1, 0));
}

void TestListRepeatsFailedRequests() {
  FakeCamera camera = Webcam();
  camera.fail_ranges = 2;
  FakeDevice device(&camera);
  CHECK(CameraControls::List(device).size() == 7);
  CHECK(camera.waits == 2);
  camera.fail_gets = 2;
  CHECK(CameraControls::List(device).size() == 7);
  // A third failure loses only that control.
  camera.fail_gets = 3;
  CHECK(CameraControls::List(device).size() == 6);
  camera.fail_ranges = 3;
  CHECK(CameraControls::List(device).size() == 6);
  // A property the camera doesn't have isn't asked for again.
  camera.waits = 0;
  CHECK(CameraControls::List(device).size() == 7);
  CHECK(camera.waits == 0);
  // Nothing is repeated once the camera has taken too long.
  camera.most_waits = 0;
  camera.fail_gets = 2;
  CHECK(CameraControls::List(device).size() == 5);
}

void TestErrors() {
  FakeCamera camera = Webcam();
  FakeDevice device(&camera);
  CameraControls controls;
  int32_t reported = -1;

  Error error = controls.Set(nullptr, "gain", 1, &reported);
  CHECK(error.code == "camera_control_unavailable");
  CHECK(error.message == "The camera has no control of this kind");
  error = controls.Set(&device, "contrast", 1, &reported);
  CHECK(error.code == "camera_control_unavailable");
  CHECK(error.message == "The camera has no control contrast");
  CHECK(SetCode(controls, camera, "zoom", 1) == "camera_control_unavailable");
  CHECK(SetCode(controls, camera, "", 1) == "camera_control_unavailable");

  error = controls.Set(&device, "gain", 256, &reported);
  CHECK(error.code == "camera_control_out_of_range");
  CHECK(error.message == "256 is outside the range of gain");
  for (const auto& [name, value] :
       std::vector<std::pair<std::string, int64_t>>{
           {"gain", -1}, {"brightness", -65}, {"autoExposure", 2},
           {"autoExposure", -1}, {"autoWhiteBalance", 2},
           {"exposureTime", 4}, {"exposureTime", 2501}, {"exposureTime", 0},
           {"whiteBalanceTemperature", 2799}, {"gain", INT64_MAX},
           {"gain", INT64_MIN}, {"exposureTime", INT64_MAX},
           // 1 when cut to 32 bits.
           {"gain", (int64_t{1} << 32) + 1}}) {
    CHECK(SetCode(controls, camera, name, value) ==
          "camera_control_out_of_range");
  }
  CHECK(camera.log.empty());
  CHECK(!controls.changed());

  camera.refuses = true;
  error = controls.Set(&device, "gain", 7, &reported);
  CHECK(error.code == "camera_control_failed");
  CHECK(error.message == "The camera refused 7 for gain");
  CHECK(camera.waits == 2);
  CHECK(reported == -1);
}

void TestSet() {
  FakeCamera camera = Webcam();
  CameraControls controls;
  int32_t reported = -1;
  CHECK(SetCode(controls, camera, "gain", 100, &reported).empty());
  CHECK(reported == 100);
  CHECK(SetCode(controls, camera, "brightness", -64, &reported).empty());
  CHECK(reported == -64);
  // To the nearest step, the lower of two equally near.
  CHECK(SetCode(controls, camera, "sharpness", 38, &reported).empty());
  CHECK(reported == 50);
  CHECK(SetCode(controls, camera, "sharpness", 37, &reported).empty());
  CHECK(reported == 25);
  CHECK(camera.log == Log({"gain 100", "brightness -64", "sharpness 50",
                           "sharpness 25"}));

  // What the camera reports, not what was asked for.
  camera.ignores_values = true;
  CHECK(SetCode(controls, camera, "gain", 5, &reported).empty());
  CHECK(reported == 100);

  // Rounding never leaves the range, nor the steps.
  camera = FakeCamera();
  camera.items[Property::kGain] = {{1, 10, 4, 1, kManual}, {1, kManual}};
  camera.items[Property::kGamma] = {{0, 10, 4, 0, kManual}, {0, kManual}};
  camera.items[Property::kContrast] = {{INT32_MIN, INT32_MAX, 1, 0, kManual},
                                       {0, kManual}};
  CameraControls odd;
  CHECK(SetCode(odd, camera, "gain", 10, &reported).empty());
  CHECK(reported == 9);
  CHECK(SetCode(odd, camera, "gain", 3, &reported).empty());
  CHECK(reported == 1);
  CHECK(SetCode(odd, camera, "gamma", 2, &reported).empty());
  CHECK(reported == 0);
  CHECK(SetCode(odd, camera, "gamma", 3, &reported).empty());
  CHECK(reported == 4);
  CHECK(SetCode(odd, camera, "contrast", INT32_MIN, &reported).empty());
  CHECK(reported == INT32_MIN);
  CHECK(SetCode(odd, camera, "contrast", INT32_MAX, &reported).empty());
  CHECK(reported == INT32_MAX);
}

void TestSetWithoutReadBack() {
  FakeCamera camera = Webcam();
  CameraControls controls;
  CHECK(SetCode(controls, camera, "gain", 1).empty());
  // Later values take one request each, as for a slider.
  camera.requests = 0;
  CHECK(SetCode(controls, camera, "gain", 2).empty());
  CHECK(camera.requests == 1);
  // One more while the camera may choose the value itself.
  CHECK(SetCode(controls, camera, "autoExposure", 0).empty());
  camera.requests = 0;
  CHECK(SetCode(controls, camera, "exposureTime", 100).empty());
  CHECK(camera.requests == 2);
}

void TestAutomaticModes() {
  FakeCamera camera = Webcam();
  CameraControls controls;
  int32_t reported = -1;
  // Setting the value would turn the mode off.
  CHECK(SetCode(controls, camera, "exposureTime", 100) ==
        "camera_control_failed");
  CHECK(SetCode(controls, camera, "whiteBalanceTemperature", 3000) ==
        "camera_control_failed");
  CHECK(camera.log.empty());
  CHECK(!controls.changed());
  CHECK(camera.waits == 0);
  // Out of range comes first, as on the other platforms.
  CHECK(SetCode(controls, camera, "exposureTime", 1) ==
        "camera_control_out_of_range");

  // Off keeps the present value.
  CHECK(SetCode(controls, camera, "autoExposure", 0, &reported).empty());
  CHECK(reported == 0);
  CHECK(camera.log == Log({"exposure -6"}));
  CHECK(SetCode(controls, camera, "exposureTime", 300, &reported).empty());
  CHECK(reported == 313);
  CHECK(SetCode(controls, camera, "autoWhiteBalance", 0, &reported).empty());
  CHECK(SetCode(controls, camera, "whiteBalanceTemperature", 3004, &reported)
            .empty());
  CHECK(reported == 3000);
  // And on again.
  CHECK(SetCode(controls, camera, "autoExposure", 1, &reported).empty());
  CHECK(reported == 1);
  CHECK(SetCode(controls, camera, "exposureTime", 100) ==
        "camera_control_failed");
  CHECK(camera.items[Property::kExposure].now.flags == kAuto);

  // A camera that chose a value outside its own range.
  camera = Webcam();
  camera.items[Property::kExposure].now.value = 0;
  CameraControls outside;
  CHECK(SetCode(outside, camera, "autoExposure", 0).empty());
  CHECK(camera.log == Log({"exposure -2"}));

  // An automatic gain has no control of its own: a value turns it off, and
  // restoring turns it on again.
  camera = Webcam();
  camera.items[Property::kGain] = {{0, 255, 1, 0, kBoth}, {64, kAuto}};
  CameraControls gain;
  CHECK(SetCode(gain, camera, "gain", 10, &reported).empty());
  CHECK(reported == 10);
  Restore(gain, camera);
  CHECK(camera.log == Log({"gain 10", "gain 64", "gain auto"}));
  CHECK(!gain.changed());
}

void TestSetRepeatsFailedRequests() {
  FakeCamera camera = Webcam();
  CameraControls controls;
  int32_t reported = -1;
  camera.fail_ranges = 2;
  camera.fail_sets = 2;
  CHECK(SetCode(controls, camera, "gain", 9, &reported).empty());
  CHECK(reported == 9);
  CHECK(camera.waits == 4);
  camera.fail_sets = 3;
  CHECK(SetCode(controls, camera, "gain", 10) == "camera_control_failed");
  CHECK(camera.log == Log({"gain 9"}));

  // Reported as failed, but done: not set again.
  camera.waits = 0;
  camera.false_failures = 1;
  CHECK(SetCode(controls, camera, "gain", 11, &reported).empty());
  CHECK(reported == 11);
  CHECK(camera.waits == 0);
  CHECK(camera.log == Log({"gain 9", "gain 11"}));
  // Also for the modes.
  camera.false_failures = 1;
  CHECK(SetCode(controls, camera, "autoExposure", 0).empty());
  camera.false_failures = 1;
  CHECK(SetCode(controls, camera, "autoExposure", 1).empty());
  CHECK(camera.waits == 0);
  // A value that reads back in the other mode is not done.
  CameraControls again;
  camera = Webcam();
  camera.fail_sets = 3;
  CHECK(SetCode(again, camera, "autoExposure", 0) == "camera_control_failed");
  CHECK(camera.items[Property::kExposure].now.flags == kAuto);

  // A read back that fails.
  camera = Webcam();
  CameraControls blind;
  CHECK(SetCode(blind, camera, "gain", 1).empty());
  camera.fail_gets = 2;
  CHECK(SetCode(blind, camera, "gain", 2, &reported).empty());
  CHECK(reported == 2);
  camera.fail_gets = 3;
  CHECK(SetCode(blind, camera, "gain", 3, &reported) ==
        "camera_control_failed");
  // The range can't be read: may work the next time.
  camera = Webcam();
  camera.fail_ranges = 3;
  CameraControls late;
  CHECK(SetCode(late, camera, "gain", 3) == "camera_control_unavailable");
  CHECK(SetCode(late, camera, "gain", 3).empty());
}

void TestOriginalMustBeKnown() {
  // Without the present value nothing is set, as it couldn't be set back.
  FakeCamera camera = Webcam();
  camera.fail_gets = 3;
  CameraControls controls;
  CHECK(SetCode(controls, camera, "gain", 9) == "camera_control_failed");
  CHECK(camera.log.empty());
  CHECK(!controls.changed());
}

void TestRestore() {
  FakeCamera camera = Webcam();
  CameraControls controls;
  // Nothing changed: nothing sent.
  Restore(controls, camera);
  CHECK(camera.requests == 0);

  CHECK(SetCode(controls, camera, "autoWhiteBalance", 0).empty());
  CHECK(SetCode(controls, camera, "whiteBalanceTemperature", 3000).empty());
  CHECK(SetCode(controls, camera, "gain", 1).empty());
  CHECK(SetCode(controls, camera, "gain", 2).empty());
  CHECK(SetCode(controls, camera, "autoExposure", 0).empty());
  CHECK(SetCode(controls, camera, "exposureTime", 5).empty());
  CHECK(controls.changed());
  camera.log.clear();
  Restore(controls, camera);
  // All the values, then the modes. What wasn't changed isn't touched.
  CHECK(camera.log == Log({"exposure -6", "gain 64", "white balance 5000",
                           "exposure auto", "white balance auto"}));
  CHECK(!controls.changed());
  camera.log.clear();
  Restore(controls, camera);
  CHECK(camera.log.empty());

  // Changed again: the original is read again.
  camera.items[Property::kGain].now.value = 80;
  CHECK(SetCode(controls, camera, "gain", 1).empty());
  Restore(controls, camera);
  CHECK(camera.log == Log({"gain 1", "gain 80"}));
}

void TestRestoreManualExposure() {
  // The mode was off before: it ends off, also when the app turned it on.
  FakeCamera camera = Webcam();
  camera.items[Property::kExposure].now = {-4, kManual};
  CameraControls controls;
  CHECK(SetCode(controls, camera, "exposureTime", 5).empty());
  CHECK(SetCode(controls, camera, "autoExposure", 1).empty());
  camera.log.clear();
  Restore(controls, camera);
  CHECK(camera.log == Log({"exposure -4"}));
  CHECK(camera.items[Property::kExposure].now.value == -4);
  CHECK(camera.items[Property::kExposure].now.flags == kManual);
}

void TestRestoreAfterModeTurnedOnAgain() {
  // The value is set back too, though the mode is on again already.
  FakeCamera camera = Webcam();
  CameraControls controls;
  CHECK(SetCode(controls, camera, "autoExposure", 0).empty());
  CHECK(SetCode(controls, camera, "exposureTime", 5).empty());
  CHECK(SetCode(controls, camera, "autoExposure", 1).empty());
  camera.log.clear();
  Restore(controls, camera);
  CHECK(camera.log == Log({"exposure -6", "exposure auto"}));
  CHECK(camera.items[Property::kExposure].now.value == -6);
}

void TestRestoreAfterFailures() {
  FakeCamera camera = Webcam();
  CameraControls controls;
  CHECK(SetCode(controls, camera, "gain", 1).empty());
  // A failed set doesn't lose the original, or replace it.
  camera.fail_sets = 3;
  CHECK(SetCode(controls, camera, "gain", 2) == "camera_control_failed");
  // Missed requests are repeated.
  camera.fail_sets = 2;
  Restore(controls, camera);
  CHECK(!controls.changed());
  CHECK(camera.items[Property::kGain].now.value == 64);

  // What the camera refuses is kept, the rest is set back.
  CHECK(SetCode(controls, camera, "gain", 1).empty());
  CHECK(SetCode(controls, camera, "brightness", 1).empty());
  camera.refuses = true;
  Restore(controls, camera);
  CHECK(controls.changed());
  CHECK(camera.items[Property::kGain].now.value == 1);
  CHECK(camera.items[Property::kBrightness].now.value == 3);
  camera.refuses = false;
  camera.log.clear();
  Restore(controls, camera);
  CHECK(camera.log == Log({"gain 64"}));
  CHECK(!controls.changed());

  // A mode that can't be turned on yet is kept too.
  CHECK(SetCode(controls, camera, "autoExposure", 0).empty());
  CHECK(SetCode(controls, camera, "exposureTime", 5).empty());
  camera.items[Property::kExposure].range.caps = kManual;
  Restore(controls, camera);
  CHECK(controls.changed());
  camera.items[Property::kExposure].range.caps = kBoth;
  Restore(controls, camera);
  CHECK(!controls.changed());
  CHECK(camera.items[Property::kExposure].now.value == -6);
  CHECK(camera.items[Property::kExposure].now.flags == kAuto);
}

// The worker, with cameras by link.
struct Cameras {
  std::mutex mutex;
  std::map<std::wstring, FakeCamera> cameras;
  std::map<std::wstring, int> opened;
  bool unplugged = false;
  std::atomic<int> started{0};
  std::atomic<int> ended{0};
  std::atomic<int> open_now{0};
};

class OpenedDevice : public FakeDevice {
 public:
  OpenedDevice(Cameras* cameras, FakeCamera* camera)
      : FakeDevice(camera), cameras_(cameras) {
    ++cameras_->open_now;
  }
  ~OpenedDevice() override { --cameras_->open_now; }

 private:
  Cameras* cameras_;
};

Worker::System SystemOf(Cameras* cameras) {
  return {[cameras](const std::wstring& link) -> std::unique_ptr<Device> {
            std::lock_guard<std::mutex> lock(cameras->mutex);
            ++cameras->opened[link];
            CHECK(cameras->open_now == 0);
            const auto camera = cameras->cameras.find(link);
            if (cameras->unplugged || camera == cameras->cameras.end()) {
              return nullptr;
            }
            return std::make_unique<OpenedDevice>(cameras, &camera->second);
          },
          [cameras] { ++cameras->started; }, [cameras] { ++cameras->ended; }};
}

Worker::Work SetWork(const char* name, int64_t value) {
  return [name, value](CameraControls& controls, Device* device) {
    controls.Set(device, name, value, nullptr);
  };
}

// Lets a request wait until the test says so.
class Gate {
 public:
  void Open() {
    std::lock_guard<std::mutex> lock(mutex_);
    open_ = true;
    changed_.notify_all();
  }
  void Wait() {
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait(lock, [this] { return open_; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool open_ = false;
};

void TestWorkerWithoutRequests() {
  Cameras cameras;
  {
    Worker worker(SystemOf(&cameras));
    worker.Restore(L"a");
    worker.CancelRequests();
    worker.Close();
    worker.Restore(L"a");
    worker.Run(L"a", SetWork("gain", 1));
  }
  CHECK(cameras.started == 0);
  CHECK(cameras.opened.empty());
}

void TestWorkerRestoresOneCamera() {
  Cameras cameras;
  cameras.cameras[L"a"] = Webcam();
  cameras.cameras[L"b"] = Webcam();
  Worker worker(SystemOf(&cameras));
  const std::thread::id here = std::this_thread::get_id();
  std::atomic<bool> elsewhere{false};
  worker.Run(L"a", [&](CameraControls&, Device* device) {
    elsewhere = std::this_thread::get_id() != here && device != nullptr;
  });
  // In order, and Restore waits for all of it.
  worker.Run(L"a", SetWork("gain", 1));
  worker.Run(L"b", SetWork("gain", 2));
  worker.Run(L"a", SetWork("gain", 3));
  worker.Restore(L"a");
  CHECK(elsewhere);
  CHECK(cameras.cameras[L"a"].log == Log({"gain 1", "gain 3", "gain 64"}));
  CHECK(cameras.cameras[L"b"].log == Log({"gain 2"}));
  // Nothing left: the camera isn't opened again.
  const int opened = cameras.opened[L"a"];
  worker.Restore(L"a");
  CHECK(cameras.opened[L"a"] == opened);
  // Closing restores the other.
  worker.Close();
  CHECK(cameras.cameras[L"b"].log == Log({"gain 2", "gain 64"}));
  CHECK(cameras.started == 1);
  CHECK(cameras.ended == 1);
  CHECK(cameras.open_now == 0);
}

void TestWorkerWithoutCamera() {
  Cameras cameras;
  Worker worker(SystemOf(&cameras));
  std::atomic<bool> null_device{false};
  worker.Run(L"none", [&](CameraControls&, Device* device) {
    null_device = device == nullptr;
  });
  worker.Restore(L"none");
  CHECK(null_device);
}

void TestWorkerUnpluggedCamera() {
  Cameras cameras;
  cameras.cameras[L"a"] = Webcam();
  cameras.cameras[L"b"] = Webcam();
  Worker worker(SystemOf(&cameras));
  worker.Run(L"a", SetWork("gain", 1));
  worker.Restore(L"b");
  // Unplugged: the original is kept, and no other camera gets it.
  cameras.unplugged = true;
  worker.Restore(L"a");
  CHECK(cameras.cameras[L"a"].log == Log({"gain 1"}));
  cameras.unplugged = false;
  worker.Run(L"b", SetWork("brightness", 1));
  worker.Restore(L"b");
  CHECK(cameras.cameras[L"b"].log == Log({"brightness 1", "brightness 3"}));
  // Back again.
  worker.Close();
  CHECK(cameras.cameras[L"a"].log == Log({"gain 1", "gain 64"}));
}

void TestWorkerCancel() {
  Cameras cameras;
  cameras.cameras[L"a"] = Webcam();
  Worker worker(SystemOf(&cameras));
  Gate running, gate;
  worker.Run(L"a", [&](CameraControls& controls, Device* device) {
    controls.Set(device, "gain", 1, nullptr);
    running.Open();
    gate.Wait();
  });
  auto kept = std::make_shared<int>(0);
  const std::weak_ptr<int> watched = kept;
  worker.Run(L"a", [kept](CameraControls&, Device*) { *kept = 1; });
  kept.reset();
  running.Wait();
  // A dispose that waits already.
  std::thread dispose([&] { worker.Restore(L"a"); });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  worker.CancelRequests();
  CHECK(watched.expired());
  worker.Run(L"a", SetWork("gain", 5));
  gate.Open();
  dispose.join();
  CHECK(cameras.cameras[L"a"].log == Log({"gain 1", "gain 64"}));
  // Still restores after that.
  worker.Restore(L"a");
  worker.Close();
  worker.Close();
  CHECK(cameras.cameras[L"a"].log == Log({"gain 1", "gain 64"}));
}

void TestWorkerCloseWithRequestRunning() {
  Cameras cameras;
  cameras.cameras[L"a"] = Webcam();
  Gate running;
  {
    Worker worker(SystemOf(&cameras));
    worker.Run(L"a", [&](CameraControls& controls, Device* device) {
      running.Open();
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      controls.Set(device, "gain", 1, nullptr);
    });
    running.Wait();
  }
  CHECK(cameras.cameras[L"a"].log == Log({"gain 1", "gain 64"}));
  CHECK(cameras.ended == 1);
}

void TestWorkerManyThreads() {
  Cameras cameras;
  cameras.cameras[L"a"] = Webcam();
  cameras.cameras[L"b"] = Webcam();
  Worker worker(SystemOf(&cameras));
  std::atomic<int> ran{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      const std::wstring link = t % 2 == 0 ? L"a" : L"b";
      for (int i = 0; i < 50; ++i) {
        worker.Run(link, [&ran, i](CameraControls& controls, Device* device) {
          controls.Set(device, "gain", i, nullptr);
          ++ran;
        });
        if (i % 10 == 9) worker.Restore(link);
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  worker.Restore(L"a");
  worker.Restore(L"b");
  CHECK(ran == 200);
  CHECK(cameras.cameras[L"a"].items[Property::kGain].now.value == 64);
  CHECK(cameras.cameras[L"b"].items[Property::kGain].now.value == 64);
}

}  // namespace

int main() {
  TestExposureTime();
  TestExposureRange();
  TestNearestExposure();
  TestList();
  TestListLeavesOutWhatCannotBeSet();
  TestListRepeatsFailedRequests();
  TestErrors();
  TestSet();
  TestSetWithoutReadBack();
  TestAutomaticModes();
  TestSetRepeatsFailedRequests();
  TestOriginalMustBeKnown();
  TestRestore();
  TestRestoreManualExposure();
  TestRestoreAfterModeTurnedOnAgain();
  TestRestoreAfterFailures();
  TestWorkerWithoutRequests();
  TestWorkerRestoresOneCamera();
  TestWorkerWithoutCamera();
  TestWorkerUnpluggedCamera();
  TestWorkerCancel();
  TestWorkerCloseWithRequestRunning();
  TestWorkerManyThreads();
  return FinishTests("windows_camera_controls_test");
}
