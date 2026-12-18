#ifndef CAMERA_DESKTOP_WINDOWS_CAPTURE_FORMAT_CHOOSER_H_
#define CAMERA_DESKTOP_WINDOWS_CAPTURE_FORMAT_CHOOSER_H_

// Capture formats (CameraDesktopSettings.captureFormat): the formats a camera
// offers and the one a request selects, from plain values, as macOS's
// CaptureFormatChooser.swift does. Plain C++ with no platform headers, and
// the same in linux/ and windows/, so the native unit tests
// (test/native/capture_format_chooser_test.cc) build it with a bare compiler
// on every platform.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace capture_format {

// A requested rate within this of a supported one counts as that rate.
constexpr double kRateTolerance = 0.01;

// A range of frame rates a format supports; min == max for a single rate.
struct RateRange {
  double min = 0.0;
  double max = 0.0;
};

// One format a camera offers: a size and an encoding, at its rates.
struct Format {
  uint32_t width = 0;
  uint32_t height = 0;
  // The platform's code for the encoding: a V4L2 pixel format (YUYV, MJPG,
  // ...) on Linux, a Media Foundation subtype (YUY2, NV12, ...) on Windows.
  std::string raw;
  std::vector<RateRange> rates;
};

// A CameraDesktopCaptureFormatRequest.
struct Request {
  uint32_t width = 0;
  uint32_t height = 0;
  std::string encoding;  // A common name (nv12, yuy2, uyvy, mjpeg), or empty.
  std::string raw;       // An exact code, or empty. Wins over |encoding|.
  double frame_rate = 0.0;  // <= 0: none.
};

// The common encoding name (CameraDesktopCaptureEncoding) of a raw code, or
// an empty string when it has none. Covers both platforms' codes.
inline std::string EncodingOfRaw(const std::string& raw) {
  if (raw == "NV12") return "nv12";
  if (raw == "YUYV" || raw == "YUY2") return "yuy2";
  if (raw == "UYVY") return "uyvy";
  if (raw == "MJPG" || raw == "JPEG") return "mjpeg";
  return "";
}

// A 32-bit four-character code as its four characters, low byte first
// (V4L2 pixel formats and the first field of Media Foundation subtypes).
inline std::string FourCC(uint32_t code) {
  std::string s;
  for (int i = 0; i < 4; ++i) {
    s.push_back(static_cast<char>((code >> (8 * i)) & 0xFF));
  }
  return s;
}

inline bool Contains(const RateRange& r, double rate) {
  return rate >= r.min - kRateTolerance && rate <= r.max + kRateTolerance;
}

inline bool SupportsRate(const Format& f, double rate) {
  for (const RateRange& r : f.rates) {
    if (Contains(r, rate)) return true;
  }
  return false;
}

inline double MaxRate(const Format& f) {
  double best = 0.0;
  for (const RateRange& r : f.rates) {
    if (r.max > best) best = r.max;
  }
  return best;
}

// The rate a format runs at for |requested|, as for MediaSettings.fps on
// macOS: the requested rate when a range contains it (clamped to that range,
// so 30 on a 29.97 format gives 29.97 only within kRateTolerance), else the
// highest rate below it, else the lowest rate. |requested| <= 0 gives the
// format's highest rate. 0 when the format lists no rates.
inline double RunRate(const Format& f, double requested) {
  if (f.rates.empty()) return 0.0;
  if (requested <= 0.0) return MaxRate(f);
  for (const RateRange& r : f.rates) {
    if (Contains(r, requested)) {
      return requested < r.min ? r.min : requested > r.max ? r.max : requested;
    }
  }
  double below = 0.0;
  bool found_below = false;
  double lowest = f.rates[0].min;
  for (const RateRange& r : f.rates) {
    if (r.max < requested && (!found_below || r.max > below)) {
      below = r.max;
      found_below = true;
    }
    if (r.min < lowest) lowest = r.min;
  }
  return found_below ? below : lowest;
}

// Whether |f| is the size and encoding |request| asks for.
inline bool Matches(const Format& f, const Request& request) {
  if (f.width != request.width || f.height != request.height) return false;
  if (!request.raw.empty()) return f.raw == request.raw;
  if (!request.encoding.empty()) {
    return EncodingOfRaw(f.raw) == request.encoding;
  }
  return true;
}

// The index of the format |request| selects: exactly its size, and its raw
// encoding or else its common encoding when given. Among several, the first
// (in the camera's order) that supports |frame_rate| (> 0), else the first.
// -1 when none matches.
inline int RequestedFormat(const std::vector<Format>& formats,
                           const Request& request, double frame_rate) {
  int first = -1;
  for (size_t i = 0; i < formats.size(); ++i) {
    if (!Matches(formats[i], request)) continue;
    if (first < 0) first = static_cast<int>(i);
    if (frame_rate > 0.0 && SupportsRate(formats[i], frame_rate)) {
      return static_cast<int>(i);
    }
  }
  return first;
}

// The index of the first format of exactly this size and raw encoding, or
// -1 (to report the format a camera runs in).
inline int FindFormat(const std::vector<Format>& formats, uint32_t width,
                      uint32_t height, const std::string& raw) {
  for (size_t i = 0; i < formats.size(); ++i) {
    const Format& f = formats[i];
    if (f.width == width && f.height == height && f.raw == raw) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

// One camera mode with a single rate (a Windows device media type).
struct Mode {
  uint32_t width = 0;
  uint32_t height = 0;
  std::string raw;
  double fps = 0.0;
};

// The formats of |modes|: one per size and encoding, in the order each first
// appears, with each of its rates once as a single-rate range, in the order
// they appear.
inline std::vector<Format> GroupModes(const std::vector<Mode>& modes) {
  std::vector<Format> formats;
  for (const Mode& m : modes) {
    int i = FindFormat(formats, m.width, m.height, m.raw);
    if (i < 0) {
      Format f;
      f.width = m.width;
      f.height = m.height;
      f.raw = m.raw;
      formats.push_back(f);
      i = static_cast<int>(formats.size()) - 1;
    }
    Format& f = formats[static_cast<size_t>(i)];
    if (m.fps <= 0.0) continue;
    bool seen = false;
    for (const RateRange& r : f.rates) {
      if (r.min == m.fps && r.max == m.fps) seen = true;
    }
    if (!seen) f.rates.push_back({m.fps, m.fps});
  }
  return formats;
}

// The index of the first mode of |format|'s size and encoding at |fps|
// (within kRateTolerance), or -1.
inline int FindMode(const std::vector<Mode>& modes, const Format& format,
                    double fps) {
  for (size_t i = 0; i < modes.size(); ++i) {
    const Mode& m = modes[i];
    if (m.width == format.width && m.height == format.height &&
        m.raw == format.raw && std::fabs(m.fps - fps) <= kRateTolerance) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

// ---------------------------------------------------------------------------
// Resolution presets: the size a ResolutionPreset selects when no capture
// format is requested. The same rule on every platform (macOS's
// CaptureFormatChooser.presetFormat implements it in Swift).
// ---------------------------------------------------------------------------

// ResolutionPreset, in the Dart enum's index order.
enum Preset {
  kPresetLow = 0,
  kPresetMedium = 1,
  kPresetHigh = 2,
  kPresetVeryHigh = 3,
  kPresetUltraHigh = 4,
  kPresetMax = 5,
};

// A preset's first choice needs at least this rate.
constexpr double kPresetMinRate = 15.0;

// The tallest frame a preset selects, from the camera_platform_interface
// docs: low ~240p, medium ~480p, high ~720p, veryHigh ~1080p, ultraHigh
// ~2160p, max (and any other value) no limit.
inline uint32_t PresetMaxHeight(int preset) {
  switch (preset) {
    case kPresetLow:
      return 240;
    case kPresetMedium:
      return 480;
    case kPresetHigh:
      return 720;
    case kPresetVeryHigh:
      return 1080;
    case kPresetUltraHigh:
      return 2160;
    default:
      return UINT32_MAX;
  }
}

// One size a camera offers at one rate (or at its highest rate), as far as
// the preset is concerned. fps <= 0: unknown.
struct SizeRate {
  uint32_t width = 0;
  uint32_t height = 0;
  double fps = 0.0;
};

// Whether a is bigger than b: taller, then wider.
inline bool IsBigger(const SizeRate& a, const SizeRate& b) {
  if (a.height != b.height) return a.height > b.height;
  return a.width > b.width;
}

inline bool IsSameSize(const SizeRate& a, const SizeRate& b) {
  return a.width == b.width && a.height == b.height;
}

// The index in |modes| of the one a preset selects, or -1 when |modes| is
// empty. Only modes wider than tall count, unless the camera has none.
// Among those:
//   1. the biggest (tallest, then widest) at most |max_height| high that
//      reaches |min_fps|;
//   2. else the biggest at most |max_height| high, at any rate;
//   3. else the smallest the camera has.
// Within that size, the mode with the highest rate, and the first (in the
// camera's order) among equal ones.
inline int PresetMode(const std::vector<SizeRate>& modes, uint32_t max_height,
                      double min_fps) {
  bool any_landscape = false;
  for (const SizeRate& m : modes) {
    if (m.width > m.height) any_landscape = true;
  }
  auto counts = [&](const SizeRate& m) {
    return !any_landscape || m.width > m.height;
  };
  // |better| says whether a size beats the best so far in that pass.
  auto pick = [&](auto eligible, auto better) {
    int best = -1;
    for (size_t i = 0; i < modes.size(); ++i) {
      const SizeRate& m = modes[i];
      if (!counts(m) || !eligible(m)) continue;
      if (best < 0) {
        best = static_cast<int>(i);
        continue;
      }
      const SizeRate& b = modes[static_cast<size_t>(best)];
      if (IsSameSize(m, b) ? m.fps > b.fps : better(m, b)) {
        best = static_cast<int>(i);
      }
    }
    return best;
  };
  auto bigger = [](const SizeRate& a, const SizeRate& b) {
    return IsBigger(a, b);
  };
  auto smaller = [](const SizeRate& a, const SizeRate& b) {
    return IsBigger(b, a);
  };
  int best = pick(
      [&](const SizeRate& m) {
        return m.height <= max_height && m.fps >= min_fps;
      },
      bigger);
  if (best >= 0) return best;
  best = pick([&](const SizeRate& m) { return m.height <= max_height; },
              bigger);
  if (best >= 0) return best;
  return pick([](const SizeRate&) { return true; }, smaller);
}

}  // namespace capture_format

#endif  // CAMERA_DESKTOP_WINDOWS_CAPTURE_FORMAT_CHOOSER_H_
