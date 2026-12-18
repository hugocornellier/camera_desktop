#ifndef CAMERA_DESKTOP_WINDOWS_FRAME_RATE_HOLD_H_
#define CAMERA_DESKTOP_WINDOWS_FRAME_RATE_HOLD_H_

// CameraDesktopSettings.fixedFrameRate: holds a camera's frame rate in dim
// light by turning off its auto exposure priority
// (KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY, the UVC "auto-exposure
// priority" control). With it on (the usual default),
// auto exposure may lower the frame rate to expose each frame for longer;
// with it off, the rate holds and frames get darker instead.
//
// The rule is plain C++ (the same in linux/ and windows/), and the device is
// reached through AutoExposurePriority, so tests can fake a camera (see
// test/native/frame_rate_hold_test.cc). The real control is in
// camera.cpp (IKsControl on the IMFMediaSource).

#include <cstdint>

namespace frame_rate_hold {

// A camera's auto exposure priority control: 0 holds the frame rate, 1 lets
// auto exposure lower it.
class AutoExposurePriority {
 public:
  virtual ~AutoExposurePriority() = default;
  // Reads the control. False when the camera has no such control (or it
  // can't be set), or the read fails.
  virtual bool Get(int32_t* value) = 0;
  // Sets the control. False when it fails.
  virtual bool Set(int32_t value) = 0;
};

// What Hold did.
struct HoldResult {
  // The rate is held: the control reads back 0 (what isFrameRateFixed
  // reports).
  bool held = false;
  // Hold changed the control, so Release sets it back to original (camera
  // controls outlive the app, for example on a USB camera).
  bool changed = false;
  int32_t original = 0;
};

// Turns the control off (0) and reads it back. A camera without the control,
// or one that refuses or ignores the change, is not held, and still opens.
inline HoldResult Hold(AutoExposurePriority& control) {
  HoldResult result;
  int32_t value = 0;
  if (!control.Get(&value)) return result;
  if (value != 0) {
    if (!control.Set(0)) return result;
    result.changed = true;
    result.original = value;
    if (!control.Get(&value)) return result;
  }
  result.held = value == 0;
  return result;
}

// Sets the control back to what it was before Hold, if Hold changed it.
// Returns false when that fails.
inline bool Release(AutoExposurePriority& control, const HoldResult& hold) {
  if (!hold.changed) return true;
  return control.Set(hold.original);
}

}  // namespace frame_rate_hold

#endif  // CAMERA_DESKTOP_WINDOWS_FRAME_RATE_HOLD_H_
