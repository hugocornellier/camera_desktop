// Unit tests for frame_rate_hold.h (CameraDesktopSettings.fixedFrameRate on
// Linux and Windows): turning a camera's auto exposure priority off, reading
// it back, and setting it back. The header is plain C++ and the same in
// linux/ and windows/, so CI builds this test against each. From the repo
// root (CI does this in the test-native-linux and test-native-windows jobs):
//   c++ -std=c++17 -Wall -Wextra -Werror -Wconversion -Ilinux -Itest/native
//       test/native/frame_rate_hold_test.cc
//   cl /std:c++17 /W4 /WX /EHsc /utf-8 /Iwindows /Itest\native
//      test\native\frame_rate_hold_test.cc

#include <vector>

#include "check.h"
#include "frame_rate_hold.h"

using frame_rate_hold::AutoExposurePriority;
using frame_rate_hold::Hold;
using frame_rate_hold::HoldResult;
using frame_rate_hold::Release;

namespace {

// A camera's control, with the ways real cameras fail.
class FakeControl : public AutoExposurePriority {
 public:
  bool present = true;      // The camera has the control.
  int32_t value = 1;        // Its current value.
  bool set_fails = false;   // Set returns an error.
  bool set_ignored = false; // Set succeeds but the value stays.
  int gets_left = -1;       // Gets that succeed before Get fails (-1: all).
  std::vector<int32_t> sets;  // Every value Set was called with.

  bool Get(int32_t* out) override {
    if (!present) return false;
    if (gets_left == 0) return false;
    if (gets_left > 0) --gets_left;
    *out = value;
    return true;
  }

  bool Set(int32_t v) override {
    sets.push_back(v);
    if (!present || set_fails) return false;
    if (!set_ignored) value = v;
    return true;
  }
};

}  // namespace

// The usual webcam: priority on, turned off and held, then set back.
static void OnIsTurnedOffAndSetBack() {
  FakeControl control;
  HoldResult hold = Hold(control);
  CHECK(hold.held);
  CHECK(hold.changed);
  CHECK(hold.original == 1);
  CHECK(control.value == 0);
  CHECK(control.sets == std::vector<int32_t>({0}));

  CHECK(Release(control, hold));
  CHECK(control.value == 1);
  CHECK(control.sets == std::vector<int32_t>({0, 1}));
}

// Already off: held, nothing set, nothing to set back.
static void AlreadyOffIsHeldUntouched() {
  FakeControl control;
  control.value = 0;
  HoldResult hold = Hold(control);
  CHECK(hold.held);
  CHECK(!hold.changed);
  CHECK(control.sets.empty());

  CHECK(Release(control, hold));
  CHECK(control.sets.empty());
  CHECK(control.value == 0);
}

// No such control (a virtual camera, or a camera without it): not held, and
// nothing is set.
static void NoControlIsNotHeld() {
  FakeControl control;
  control.present = false;
  HoldResult hold = Hold(control);
  CHECK(!hold.held);
  CHECK(!hold.changed);
  CHECK(control.sets.empty());

  CHECK(Release(control, hold));
  CHECK(control.sets.empty());
}

// The camera refuses the change: not held, and the value is untouched.
static void RefusedSetIsNotHeld() {
  FakeControl control;
  control.set_fails = true;
  HoldResult hold = Hold(control);
  CHECK(!hold.held);
  CHECK(!hold.changed);
  CHECK(control.value == 1);

  CHECK(Release(control, hold));
  CHECK(control.sets == std::vector<int32_t>({0}));
}

// The camera accepts the change but ignores it: the read back says it is
// not held. It is still set back, in case the camera applied it later.
static void IgnoredSetIsNotHeld() {
  FakeControl control;
  control.set_ignored = true;
  HoldResult hold = Hold(control);
  CHECK(!hold.held);
  CHECK(hold.changed);
  CHECK(hold.original == 1);

  CHECK(Release(control, hold));
  CHECK(control.sets == std::vector<int32_t>({0, 1}));
}

// The read back fails: not held, but set back.
static void FailedReadBackIsNotHeld() {
  FakeControl control;
  control.gets_left = 1;
  HoldResult hold = Hold(control);
  CHECK(!hold.held);
  CHECK(hold.changed);
  CHECK(control.value == 0);

  CHECK(Release(control, hold));
  CHECK(control.value == 1);
}

// Any nonzero value counts as on and is what Release puts back.
static void OtherOriginalIsSetBack() {
  FakeControl control;
  control.value = 3;
  HoldResult hold = Hold(control);
  CHECK(hold.held);
  CHECK(hold.original == 3);

  CHECK(Release(control, hold));
  CHECK(control.value == 3);
}

// Setting back can fail (the camera was unplugged): Release says so.
static void FailedReleaseIsReported() {
  FakeControl control;
  HoldResult hold = Hold(control);
  CHECK(hold.held);
  control.set_fails = true;
  CHECK(!Release(control, hold));
  CHECK(control.value == 0);
}

// A default HoldResult (fixedFrameRate not asked for) is not held and sets
// nothing back.
static void DefaultIsNotHeld() {
  FakeControl control;
  HoldResult hold;
  CHECK(!hold.held);
  CHECK(!hold.changed);
  CHECK(Release(control, hold));
  CHECK(control.sets.empty());
}

int main() {
  OnIsTurnedOffAndSetBack();
  AlreadyOffIsHeldUntouched();
  NoControlIsNotHeld();
  RefusedSetIsNotHeld();
  IgnoredSetIsNotHeld();
  FailedReadBackIsNotHeld();
  OtherOriginalIsSetBack();
  FailedReleaseIsReported();
  DefaultIsNotHeld();
  return FinishTests("frame_rate_hold_test");
}
