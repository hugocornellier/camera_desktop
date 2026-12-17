#ifndef CAMERA_DESKTOP_TEST_NATIVE_NV12_CHECKS_H_
#define CAMERA_DESKTOP_TEST_NATIVE_NV12_CHECKS_H_

// Checks for the yuv420 (NV12) stream helpers in linux/pixel_utils.h and
// windows/pixel_utils.h. Both platforms run exactly these checks, so their
// frames match byte for byte; each test file includes its own pixel_utils.h
// first and passes the channel order of the frames its stream receives.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

#include "check.h"

namespace nv12_checks {

using Bytes = std::vector<uint8_t>;

// Index arithmetic in size_t, so the checks build warning-free everywhere.
inline size_t Z(int v) { return static_cast<size_t>(v); }

struct Rgb {
  int r, g, b;
};

struct YCbCr {
  int y, cb, cr;
};

// The platform's ConvertRgbaToNv12 / ConvertBgraToNv12, and where it reads
// red, green and blue in each 4-byte pixel.
struct Platform {
  void (*convert)(uint8_t* y_dst, int y_stride, uint8_t* uv_dst,
                  int uv_stride, const uint8_t* src, int src_stride,
                  int width, int height, bool full_range);
  int r_offset, g_offset, b_offset;
};

// A width x height frame in the platform's channel order, with |stride|
// bytes per row. Alpha and row padding are noise the conversion must ignore.
inline Bytes MakeFrame(const Platform& p, int width, int height, int stride,
                       Rgb (*pixel)(int x, int y)) {
  Bytes frame(static_cast<size_t>(stride) * static_cast<size_t>(height), 0x5A);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const Rgb c = pixel(x, y);
      uint8_t* px = frame.data() + Z(y) * Z(stride) + Z(x) * 4;
      px[p.r_offset] = static_cast<uint8_t>(c.r);
      px[p.g_offset] = static_cast<uint8_t>(c.g);
      px[p.b_offset] = static_cast<uint8_t>(c.b);
      px[6 - p.r_offset - p.g_offset - p.b_offset] =
          static_cast<uint8_t>((x * 37 + y * 11) & 0xFF);  // alpha
    }
  }
  return frame;
}

// The converted frame, in buffers with optional row padding and a canary
// tail, all pre-filled with 0xEE.
struct Converted {
  int y_stride, uv_stride, uv_height;
  Bytes y, uv;
};

inline Converted Convert(const Platform& p, const Bytes& src, int src_stride,
                         int width, int height, bool full_range,
                         int y_pad = 0, int uv_pad = 0) {
  Converted out;
  out.y_stride = width + y_pad;
  out.uv_stride = pixel_utils::Nv12ChromaStride(width) + uv_pad;
  out.uv_height = pixel_utils::Nv12ChromaHeight(height);
  out.y.assign(Z(out.y_stride) * Z(height) + 8, 0xEE);
  out.uv.assign(Z(out.uv_stride) * Z(out.uv_height) + 8, 0xEE);
  p.convert(out.y.data(), out.y_stride, out.uv.data(), out.uv_stride,
            src.data(), src_stride, width, height, full_range);
  return out;
}

inline int Y(const Converted& c, int x, int y) {
  return c.y[Z(y) * Z(c.y_stride) + Z(x)];
}
inline int Cb(const Converted& c, int cx, int cy) {
  return c.uv[Z(cy) * Z(c.uv_stride) + Z(cx) * 2];
}
inline int Cr(const Converted& c, int cx, int cy) {
  return c.uv[Z(cy) * Z(c.uv_stride) + Z(cx) * 2 + 1];
}

// The BT.601 definition in floating point, for comparison.
inline double RefY(double r, double g, double b, bool full) {
  const double y = 0.299 * r + 0.587 * g + 0.114 * b;
  return full ? y : 16.0 + y * 219.0 / 255.0;
}
inline double RefCb(double r, double g, double b, bool full) {
  const double y = 0.299 * r + 0.587 * g + 0.114 * b;
  const double cb = (b - y) / 1.772;
  return 128.0 + (full ? cb : cb * 224.0 / 255.0);
}
inline double RefCr(double r, double g, double b, bool full) {
  const double y = 0.299 * r + 0.587 * g + 0.114 * b;
  const double cr = (r - y) / 1.402;
  return 128.0 + (full ? cr : cr * 224.0 / 255.0);
}
inline bool Near(int actual, double expected) {
  const double clamped = expected < 0 ? 0 : (expected > 255 ? 255 : expected);
  return std::fabs(actual - clamped) <= 1.0;
}

// --- Stream format selection, matching macOS ---------------------------------

inline void SelectsTheStreamFormatLikeMacOS() {
  using pixel_utils::SelectStreamFormat;
  using pixel_utils::StreamFormat;
  CHECK(SelectStreamFormat("yuv420", nullptr) == StreamFormat::kNv12VideoRange);
  CHECK(SelectStreamFormat("yuv420", "video") ==
        StreamFormat::kNv12VideoRange);
  CHECK(SelectStreamFormat("yuv420", "full") == StreamFormat::kNv12FullRange);
  CHECK(SelectStreamFormat("yuv420", "") == StreamFormat::kNv12VideoRange);
  CHECK(SelectStreamFormat("yuv420", "Full") ==
        StreamFormat::kNv12VideoRange);
  // Every other group, no group, and near misses keep BGRA, with or without
  // a range.
  const char* others[] = {"bgra8888", "jpeg", "nv21", "unknown", "",
                          "YUV420",   "yuv",  "yuv4200"};
  for (const char* group : others) {
    CHECK(SelectStreamFormat(group, nullptr) == StreamFormat::kBgra);
    CHECK(SelectStreamFormat(group, "full") == StreamFormat::kBgra);
  }
  CHECK(SelectStreamFormat(nullptr, nullptr) == StreamFormat::kBgra);
  CHECK(SelectStreamFormat(nullptr, "full") == StreamFormat::kBgra);
}

inline void FormatCodesMatchMacOSAndDart() {
  using pixel_utils::StreamFormat;
  // ImageStreamBuffer.format: 0 BGRA, 2 NV12 video range, 3 NV12 full range.
  CHECK(pixel_utils::FfiFormatCode(StreamFormat::kBgra) == 0);
  CHECK(pixel_utils::FfiFormatCode(StreamFormat::kNv12VideoRange) == 2);
  CHECK(pixel_utils::FfiFormatCode(StreamFormat::kNv12FullRange) == 3);
  // '420v' and '420f' as big-endian FourCCs, macOS's format.raw values.
  CHECK(pixel_utils::Nv12FormatCode(StreamFormat::kNv12VideoRange) ==
        875704438);
  CHECK(pixel_utils::Nv12FormatCode(StreamFormat::kNv12FullRange) ==
        875704422);
  CHECK(875704438 == (('4' << 24) | ('2' << 16) | ('0' << 8) | 'v'));
  CHECK(875704422 == (('4' << 24) | ('2' << 16) | ('0' << 8) | 'f'));
  CHECK(!pixel_utils::IsNv12(StreamFormat::kBgra));
  CHECK(pixel_utils::IsNv12(StreamFormat::kNv12VideoRange));
  CHECK(pixel_utils::IsNv12(StreamFormat::kNv12FullRange));
}

// Plane sizes follow macOS: chroma rounds up, (height + 1) / 2 rows of
// (width + 1) / 2 CbCr pairs.
inline void PlaneLayoutRoundsChromaUp() {
  struct Case {
    int w, h, uv_stride, uv_height;
    size_t total;
  };
  const Case cases[] = {
      {1, 1, 2, 1, 1 + 2},         {2, 2, 2, 1, 4 + 2},
      {3, 3, 4, 2, 9 + 8},         {5, 4, 6, 2, 20 + 12},
      {4, 5, 4, 3, 20 + 12},       {320, 240, 320, 120, 76800 + 38400},
      {640, 480, 640, 240, 460800}, {1920, 1080, 1920, 540, 3110400},
  };
  for (const Case& c : cases) {
    CHECK(pixel_utils::Nv12LumaStride(c.w) == c.w);
    CHECK(pixel_utils::Nv12ChromaStride(c.w) == c.uv_stride);
    CHECK(pixel_utils::Nv12ChromaHeight(c.h) == c.uv_height);
    CHECK(pixel_utils::Nv12FrameSize(c.w, c.h) == c.total);
  }
}

// --- Conversion ----------------------------------------------------------------

struct ColourCase {
  const char* name;
  Rgb rgb;
  YCbCr video, full;
};

// Expected values: the BT.601 definition rounded to nearest (clamped to
// 0-255: full range Cb of blue and Cr of red are 255.5).
static const ColourCase kColours[] = {
    {"white", {255, 255, 255}, {235, 128, 128}, {255, 128, 128}},
    {"black", {0, 0, 0}, {16, 128, 128}, {0, 128, 128}},
    {"red", {255, 0, 0}, {81, 90, 240}, {76, 85, 255}},
    {"green", {0, 255, 0}, {145, 54, 34}, {150, 44, 21}},
    {"blue", {0, 0, 255}, {41, 240, 110}, {29, 255, 107}},
    {"gray", {128, 128, 128}, {126, 128, 128}, {128, 128, 128}},
};

static Rgb g_solid;
inline Rgb Solid(int, int) { return g_solid; }

inline void KnownColoursGiveBt601Values(const Platform& p) {
  for (const ColourCase& c : kColours) {
    for (bool full : {false, true}) {
      g_solid = c.rgb;
      const Bytes src = MakeFrame(p, 4, 2, 16, Solid);
      const Converted out = Convert(p, src, 16, 4, 2, full);
      const YCbCr& e = full ? c.full : c.video;
      bool ok = true;
      for (int y = 0; y < 2; ++y) {
        for (int x = 0; x < 4; ++x) ok = ok && Y(out, x, y) == e.y;
      }
      for (int cx = 0; cx < 2; ++cx) {
        ok = ok && Cb(out, cx, 0) == e.cb && Cr(out, cx, 0) == e.cr;
      }
      CHECK(ok);
      if (!ok) {
        std::printf("  %s %s range: got Y=%d Cb=%d Cr=%d, want %d %d %d\n",
                    c.name, full ? "full" : "video", Y(out, 0, 0),
                    Cb(out, 0, 0), Cr(out, 0, 0), e.y, e.cb, e.cr);
      }
    }
  }
}

// Video range stays within 16-235 (luma) and 16-240 (chroma) for every
// input; full range uses 0-255.
inline void VideoRangeStaysInItsRange(const Platform& p) {
  for (int r = 0; r < 256; r += 15) {
    for (int g = 0; g < 256; g += 15) {
      for (int b = 0; b < 256; b += 15) {
        g_solid = {r, g, b};
        const Bytes src = MakeFrame(p, 2, 2, 8, Solid);
        const Converted v = Convert(p, src, 8, 2, 2, false);
        const int yv = Y(v, 0, 0), cb = Cb(v, 0, 0), cr = Cr(v, 0, 0);
        if (yv < 16 || yv > 235 || cb < 16 || cb > 240 || cr < 16 ||
            cr > 240) {
          CHECK(false);
          std::printf("  out of video range for %d,%d,%d: %d %d %d\n", r, g,
                      b, yv, cb, cr);
          return;
        }
      }
    }
  }
  CHECK(true);
}

// Every luma and chroma sample of an irregular image is within 1 of the
// floating point BT.601 value of its pixel (luma) or of the mean of the
// pixels it covers (chroma), for odd and even sizes and padded strides.
inline Rgb Noise(int x, int y) {
  uint32_t h = static_cast<uint32_t>(x) * 73856093u ^
               static_cast<uint32_t>(y) * 19349663u;
  h ^= h >> 13;
  h *= 0x5bd1e995u;
  h ^= h >> 15;
  return {static_cast<int>(h & 0xFF), static_cast<int>((h >> 8) & 0xFF),
          static_cast<int>((h >> 16) & 0xFF)};
}

inline void MatchesFloatingPointReference(const Platform& p) {
  const int sizes[][2] = {{1, 1}, {2, 2}, {3, 1}, {1, 3}, {5, 4},
                          {4, 5}, {7, 7}, {37, 23}, {64, 48}};
  for (const auto& s : sizes) {
    const int w = s[0], h = s[1];
    for (bool full : {false, true}) {
      const int src_stride = w * 4 + 12;
      const Bytes src = MakeFrame(p, w, h, src_stride, Noise);
      const Converted out = Convert(p, src, src_stride, w, h, full, 3, 5);
      int bad = 0;
      for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
          const Rgb c = Noise(x, y);
          if (!Near(Y(out, x, y), RefY(c.r, c.g, c.b, full))) ++bad;
        }
      }
      for (int cy = 0; cy < out.uv_height; ++cy) {
        for (int cx = 0; cx < (w + 1) / 2; ++cx) {
          double r = 0, g = 0, b = 0;
          int n = 0;
          for (int y = cy * 2; y < cy * 2 + 2 && y < h; ++y) {
            for (int x = cx * 2; x < cx * 2 + 2 && x < w; ++x) {
              const Rgb c = Noise(x, y);
              r += c.r;
              g += c.g;
              b += c.b;
              ++n;
            }
          }
          r /= n;
          g /= n;
          b /= n;
          if (!Near(Cb(out, cx, cy), RefCb(r, g, b, full))) ++bad;
          if (!Near(Cr(out, cx, cy), RefCr(r, g, b, full))) ++bad;
        }
      }
      CHECK(bad == 0);
      if (bad != 0) {
        std::printf("  %dx%d %s range: %d samples off by more than 1\n", w, h,
                    full ? "full" : "video", bad);
      }
    }
  }
}

// Odd sizes: the last chroma column and row cover only the pixels that
// exist, so a 1-pixel-wide edge keeps its own colour exactly.
inline Rgb OddEdges(int x, int y) {
  if (y == 2) return x == 2 ? Rgb{0, 255, 0} : Rgb{0, 0, 255};  // last row
  if (x == 2) return Rgb{255, 0, 0};                             // last col
  return Rgb{128, 128, 128};
}

inline void OddSizesAverageOnlyRealPixels(const Platform& p) {
  for (bool full : {false, true}) {
    const Bytes src = MakeFrame(p, 3, 3, 12, OddEdges);
    const Converted out = Convert(p, src, 12, 3, 3, full);
    const ColourCase& gray = kColours[5];
    const ColourCase& red = kColours[2];
    const ColourCase& green = kColours[3];
    const ColourCase& blue = kColours[4];
    auto want = [full](const ColourCase& c) { return full ? c.full : c.video; };
    CHECK(Cb(out, 0, 0) == want(gray).cb && Cr(out, 0, 0) == want(gray).cr);
    CHECK(Cb(out, 1, 0) == want(red).cb && Cr(out, 1, 0) == want(red).cr);
    CHECK(Cb(out, 0, 1) == want(blue).cb && Cr(out, 0, 1) == want(blue).cr);
    CHECK(Cb(out, 1, 1) == want(green).cb && Cr(out, 1, 1) == want(green).cr);
    CHECK(Y(out, 2, 0) == want(red).y && Y(out, 2, 1) == want(red).y);
    CHECK(Y(out, 0, 2) == want(blue).y && Y(out, 2, 2) == want(green).y);
    CHECK(Y(out, 1, 1) == want(gray).y);
  }
}

// Only the image bytes are written: destination row padding and anything
// past the planes keep their contents.
inline void WritesOnlyThePlanes(const Platform& p) {
  for (const auto& s : {std::pair<int, int>{5, 3}, std::pair<int, int>{4, 4}}) {
    const int w = s.first, h = s.second;
    const Bytes src = MakeFrame(p, w, h, w * 4, Noise);
    const Converted out = Convert(p, src, w * 4, w, h, false, 3, 4);
    bool untouched = true;
    for (int y = 0; y < h; ++y) {
      for (int x = w; x < out.y_stride; ++x) {
        untouched = untouched && out.y[Z(y) * Z(out.y_stride) + Z(x)] == 0xEE;
      }
    }
    const int uv_bytes = pixel_utils::Nv12ChromaStride(w);
    for (int y = 0; y < out.uv_height; ++y) {
      for (int x = uv_bytes; x < out.uv_stride; ++x) {
        untouched = untouched && out.uv[Z(y) * Z(out.uv_stride) + Z(x)] == 0xEE;
      }
    }
    for (size_t i = out.y.size() - 8; i < out.y.size(); ++i) {
      untouched = untouched && out.y[i] == 0xEE;
    }
    for (size_t i = out.uv.size() - 8; i < out.uv.size(); ++i) {
      untouched = untouched && out.uv[i] == 0xEE;
    }
    CHECK(untouched);
  }
}

// The stream writes the planes back to back in one buffer, as the FFI
// header describes: Y (width bytes per row) then CbCr.
inline void TightFrameIsBackToBack(const Platform& p) {
  const int w = 5, h = 3;
  const Bytes src = MakeFrame(p, w, h, w * 4, Noise);
  Bytes frame(pixel_utils::Nv12FrameSize(w, h) + 4, 0xEE);
  const int uv_stride = pixel_utils::Nv12ChromaStride(w);
  p.convert(frame.data(), w, frame.data() + w * h, uv_stride, src.data(),
            w * 4, w, h, false);
  const Converted ref = Convert(p, src, w * 4, w, h, false);
  CHECK_BYTES(Bytes(frame.begin(), frame.begin() + w * h),
              Bytes(ref.y.begin(), ref.y.begin() + w * h));
  CHECK_BYTES(Bytes(frame.begin() + w * h, frame.end() - 4),
              Bytes(ref.uv.begin(), ref.uv.end() - 8));
  CHECK_BYTES(Bytes(frame.end() - 4, frame.end()),
              (Bytes{0xEE, 0xEE, 0xEE, 0xEE}));
}

inline void RunAll(const Platform& p) {
  SelectsTheStreamFormatLikeMacOS();
  FormatCodesMatchMacOSAndDart();
  PlaneLayoutRoundsChromaUp();
  KnownColoursGiveBt601Values(p);
  VideoRangeStaysInItsRange(p);
  MatchesFloatingPointReference(p);
  OddSizesAverageOnlyRealPixels(p);
  WritesOnlyThePlanes(p);
  TightFrameIsBackToBack(p);
}

}  // namespace nv12_checks

#endif  // CAMERA_DESKTOP_TEST_NATIVE_NV12_CHECKS_H_
