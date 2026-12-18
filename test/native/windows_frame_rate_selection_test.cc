// Unit tests for windows/frame_rate_selection.h, the choice of the camera's
// media type from the resolution preset (the rule all platforms share, see
// capture_format_chooser_test.cc) and MediaSettings.fps. The header is
// plain C++, so this also builds on macOS/Linux. From the repo root (CI does
// this in the test-native-windows and test-native-linux jobs):
//   cl /std:c++17 /W4 /WX /EHsc /utf-8 /Iwindows /Itest\native
//      test\native\windows_frame_rate_selection_test.cc
//   c++ -std=c++17 -Wall -Wextra -Werror -Wconversion -Iwindows -Itest/native
//       test/native/windows_frame_rate_selection_test.cc

#include <cmath>

#include "check.h"
#include "frame_rate_selection.h"

using frame_rate_selection::Mode;
using frame_rate_selection::SelectMode;
using frame_rate_selection::SupportedFrameRate;

static bool Near(double a, double b) { return std::fabs(a - b) < 1e-9; }

// ---------------------------------------------------------------------------
// SupportedFrameRate
// ---------------------------------------------------------------------------

static void DiscreteRates() {
  const std::vector<double> rates = {30, 15, 60, 25};
  CHECK(Near(SupportedFrameRate(15, rates), 15));
  CHECK(Near(SupportedFrameRate(30, rates), 30));
  CHECK(Near(SupportedFrameRate(60, rates), 60));
  CHECK(Near(SupportedFrameRate(25, rates), 25));
  // Unsupported: the highest supported rate below the request.
  CHECK(Near(SupportedFrameRate(50, rates), 30));
  CHECK(Near(SupportedFrameRate(24, rates), 15));
  CHECK(Near(SupportedFrameRate(29, rates), 25));
}

static void NtscRates() {
  const std::vector<double> rates = {30000.0 / 1001, 60000.0 / 1001,
                                     15000.0 / 1001};
  // 30 is not offered: 29.97 is the highest rate below it.
  CHECK(Near(SupportedFrameRate(30, rates), 30000.0 / 1001));
  CHECK(Near(SupportedFrameRate(60, rates), 60000.0 / 1001));
  CHECK(Near(SupportedFrameRate(15, rates), 15000.0 / 1001));
  // A request of 29.97 itself matches (within the tolerance).
  CHECK(Near(SupportedFrameRate(29.97, rates), 30000.0 / 1001));
  CHECK(Near(SupportedFrameRate(59.94, rates), 60000.0 / 1001));
  // Both 30 and 29.97 offered: 30 asked gives exactly 30.
  const std::vector<double> both = {30000.0 / 1001, 30, 25};
  CHECK(Near(SupportedFrameRate(30, both), 30));
  CHECK(Near(SupportedFrameRate(29.97, both), 30000.0 / 1001));
}

static void RequestAboveAll() {
  const std::vector<double> rates = {15, 30, 24};
  CHECK(Near(SupportedFrameRate(60, rates), 30));
  CHECK(Near(SupportedFrameRate(120, rates), 30));
}

static void RequestBelowAll() {
  const std::vector<double> rates = {30, 15, 60};
  CHECK(Near(SupportedFrameRate(10, rates), 15));
  CHECK(Near(SupportedFrameRate(1, rates), 15));
}

static void NoRates() {
  CHECK(Near(SupportedFrameRate(30, {}), 0));
  CHECK(Near(SupportedFrameRate(30, {0, -5}), 0));
  // Zero rates are ignored, not taken as "below".
  CHECK(Near(SupportedFrameRate(30, {0, 60}), 60));
}

// ---------------------------------------------------------------------------
// SelectMode
// ---------------------------------------------------------------------------

// A typical USB webcam: several sizes, discrete rates, two subtypes (MJPG
// first, then YUY2) with the same size and rate.
static std::vector<Mode> Webcam() {
  return {
      {1920, 1080, 30}, {1920, 1080, 15}, {1280, 720, 60}, {1280, 720, 30},
      {1280, 720, 15},  {640, 480, 30},   {640, 480, 15},  {640, 480, 5},
      {1280, 720, 30},  {640, 480, 60},   {320, 240, 30},  {1920, 1080, 5},
  };
}

static void NotPassedTakesThePresetsMode() {
  const auto modes = Webcam();
  // Biggest size within the preset, then its highest rate (min 15 fps).
  CHECK(SelectMode(modes, 1080, 15, 0) == 0);    // 1920x1080@30
  CHECK(SelectMode(modes, 720, 15, 0) == 2);     // 1280x720@60
  CHECK(SelectMode(modes, 480, 15, 0) == 9);     // 640x480@60
  CHECK(SelectMode(modes, 240, 15, 0) == 10);    // 320x240@30
  // Nothing that small: the smallest, 320x240.
  CHECK(SelectMode(modes, 100, 15, 0) == 10);
  CHECK(SelectMode(modes, 0xFFFFFFFF, 15, 0) == 0);  // max: 1920x1080@30
  // The record stream: min fps = encoder rate (30 by default).
  CHECK(SelectMode(modes, 1080, 30, 0) == 0);
  CHECK(SelectMode(modes, 1080, 60, 0) == 2);    // 1280x720@60
  // Nothing reaches the rate: the biggest size, at its highest rate.
  CHECK(SelectMode(modes, 1080, 120, 0) == 0);
  CHECK(SelectMode({}, 1080, 15, 0) == -1);
}

static void RequestKeepsTheSizeAndSetsTheRate() {
  const auto modes = Webcam();
  CHECK(SelectMode(modes, 720, 15, 15) == 4);    // 1280x720@15
  CHECK(SelectMode(modes, 720, 15, 30) == 3);    // first 1280x720@30
  CHECK(SelectMode(modes, 720, 15, 60) == 2);    // 1280x720@60
  CHECK(SelectMode(modes, 720, 15, 50) == 3);    // fallback below: 30
  CHECK(SelectMode(modes, 720, 15, 10) == 4);    // below all: lowest, 15
  // 1080p does not offer 60: the size stays, the rate falls back to 30
  // (not 1280x720@60).
  CHECK(SelectMode(modes, 1080, 15, 60) == 0);
  // Rates below the 15 fps size filter are still offered at that size.
  CHECK(SelectMode(modes, 1080, 15, 5) == 11);   // 1920x1080@5
  CHECK(SelectMode(modes, 480, 15, 10) == 7);    // 640x480@5, highest below
  CHECK(SelectMode(modes, 480, 15, 5) == 7);
  // Only rates of the selected size count: 320x240 has only 30.
  CHECK(SelectMode(modes, 240, 15, 60) == 10);
  CHECK(SelectMode(modes, 240, 15, 15) == 10);
  // The smallest size when nothing fits, at the requested rate.
  CHECK(SelectMode(modes, 100, 15, 30) == 10);
}

static void NtscModes() {
  const std::vector<Mode> modes = {
      {1280, 720, 30000.0 / 1001}, {1280, 720, 60000.0 / 1001},
      {1280, 720, 15000.0 / 1001}, {640, 480, 30}};
  CHECK(SelectMode(modes, 720, 15, 0) == 1);     // highest: 59.94
  CHECK(SelectMode(modes, 720, 15, 30) == 0);    // 29.97
  CHECK(SelectMode(modes, 720, 15, 60) == 1);    // 59.94
  CHECK(SelectMode(modes, 720, 15, 15) == 2);    // 14.985
  CHECK(SelectMode(modes, 720, 15, 24) == 2);    // highest below 24
}

static void TallerThenWider() {
  // The tallest size wins, then the widest: 640x480 over 800x400 and
  // 1000x400, wherever they are in the list.
  const std::vector<Mode> modes = {
      {800, 400, 30}, {640, 480, 30}, {1000, 400, 60}, {640, 480, 15}};
  CHECK(SelectMode(modes, 1080, 15, 0) == 1);
  // Requests keep that size: 640x480 offers 30 and 15.
  CHECK(SelectMode(modes, 1080, 15, 15) == 3);
  CHECK(SelectMode(modes, 1080, 15, 60) == 1);
  // Within 400 high: the wider, 1000x400.
  CHECK(SelectMode(modes, 400, 15, 0) == 2);
}

static void OnlyLandscapeModesCount() {
  const std::vector<Mode> modes = {
      {1280, 720, 30}, {720, 1280, 30}, {1440, 1440, 30}};
  CHECK(SelectMode(modes, 0xFFFFFFFF, 15, 0) == 0);
}

int main() {
  DiscreteRates();
  NtscRates();
  RequestAboveAll();
  RequestBelowAll();
  NoRates();
  NotPassedTakesThePresetsMode();
  RequestKeepsTheSizeAndSetsTheRate();
  NtscModes();
  TallerThenWider();
  OnlyLandscapeModesCount();
  return FinishTests("windows_frame_rate_selection_test");
}
