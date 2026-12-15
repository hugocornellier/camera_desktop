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

// Index in |modes| of the media type to use, or -1 when none qualifies.
//
// The size is the one the preset has always selected: among the modes at
// most |max_height| high and at least |min_fps|, the first with the biggest
// size, then the highest rate among those of that size.
//
// When |requested_fps| <= 0 (MediaSettings.fps not passed) that mode is the
// answer, unchanged. Otherwise the rate is SupportedFrameRate(requested_fps)
// over every rate the device offers at that size (also those below
// |min_fps|), and the answer is the first mode of that size and rate, so the
// size never changes, only the rate.
inline int SelectMode(const std::vector<Mode>& modes, uint32_t max_height,
                      double min_fps, double requested_fps) {
  int best = -1;
  uint32_t best_w = 0;
  uint32_t best_h = 0;
  double best_fps = 0.0;
  for (size_t i = 0; i < modes.size(); ++i) {
    const Mode& m = modes[i];
    if (m.fps <= 0.0 || m.fps < min_fps) continue;
    if (m.height > max_height) continue;
    // The comparison the plugin has always used; keep it so presets select
    // the same modes as before.
    if (m.width > best_w || m.height > best_h ||
        (m.width == best_w && m.height == best_h && m.fps > best_fps)) {
      best = static_cast<int>(i);
      best_w = m.width;
      best_h = m.height;
      best_fps = m.fps;
    }
  }
  if (best < 0 || requested_fps <= 0.0) return best;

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
