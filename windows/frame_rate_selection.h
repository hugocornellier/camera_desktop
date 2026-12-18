#ifndef CAMERA_DESKTOP_WINDOWS_FRAME_RATE_SELECTION_H_
#define CAMERA_DESKTOP_WINDOWS_FRAME_RATE_SELECTION_H_

// Choice of the camera's device media type (frame size and rate) from the
// resolution preset and MediaSettings.fps. Plain C++ with no Windows headers,
// so the native unit tests (test/native/windows_frame_rate_selection_test.cc)
// build it with a bare compiler on every platform.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "capture_format_chooser.h"

namespace frame_rate_selection {

// One device media type, as far as the choice is concerned.
struct Mode {
  uint32_t width = 0;
  uint32_t height = 0;
  double fps = 0.0;  // MF_MT_FRAME_RATE numerator / denominator.
};

// A requested rate within this of a supported one counts as that rate.
constexpr double kRateTolerance = 0.01;

// The supported rate to run at for a requested one, as on macOS: the
// requested rate when it is supported (within kRateTolerance), else the
// highest supported rate below it, else (when it is below them all) the
// lowest supported rate. Rates <= 0 are ignored; 0 when none is left.
//
// NTSC style rates are kept as they are: 30 on a camera offering 29.97 and
// 60 gives 29.97, the highest rate below 30.
inline double SupportedFrameRate(double requested,
                                 const std::vector<double>& rates) {
  double below = 0.0;
  double lowest = 0.0;
  for (double rate : rates) {
    if (rate <= 0.0) continue;
    if (std::fabs(rate - requested) <= kRateTolerance) return rate;
    if (rate < requested && rate > below) below = rate;
    if (lowest == 0.0 || rate < lowest) lowest = rate;
  }
  return below > 0.0 ? below : lowest;
}

// Index in |modes| of the media type to use, or -1 when |modes| is empty.
//
// The size is the one the preset selects by the rule every platform shares
// (capture_format::PresetMode): among the modes at most |max_height| high
// and at least |min_fps|, the biggest (tallest, then widest), at its highest
// rate; else the biggest at most |max_height| high at any rate; else the
// smallest. Only modes wider than tall count, unless the camera has none.
//
// When |requested_fps| <= 0 (MediaSettings.fps not passed) that mode is the
// answer, unchanged. Otherwise the rate is SupportedFrameRate(requested_fps)
// over every rate the device offers at that size (also those below
// |min_fps|), and the answer is the first mode of that size and rate, so the
// size never changes, only the rate.
inline int SelectMode(const std::vector<Mode>& modes, uint32_t max_height,
                      double min_fps, double requested_fps) {
  std::vector<capture_format::SizeRate> sizes;
  sizes.reserve(modes.size());
  for (const Mode& m : modes) sizes.push_back({m.width, m.height, m.fps});
  const int best = capture_format::PresetMode(sizes, max_height, min_fps);
  if (best < 0) return best;
  const uint32_t best_w = modes[static_cast<size_t>(best)].width;
  const uint32_t best_h = modes[static_cast<size_t>(best)].height;
  if (requested_fps <= 0.0) return best;

  std::vector<double> rates;
  for (const Mode& m : modes) {
    if (m.width == best_w && m.height == best_h) rates.push_back(m.fps);
  }
  const double rate = SupportedFrameRate(requested_fps, rates);
  for (size_t i = 0; i < modes.size(); ++i) {
    const Mode& m = modes[i];
    if (m.width == best_w && m.height == best_h && m.fps == rate) {
      return static_cast<int>(i);
    }
  }
  return best;
}

}  // namespace frame_rate_selection

#endif  // CAMERA_DESKTOP_WINDOWS_FRAME_RATE_SELECTION_H_
