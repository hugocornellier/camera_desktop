#ifndef CAMERA_DESKTOP_WINDOWS_SQUARE_CROP_H_
#define CAMERA_DESKTOP_WINDOWS_SQUARE_CROP_H_

// CameraDesktopSettings.squareSize and squareOverlay: the center square of a
// frame, scaled, with a picture drawn over it.
//
// Plain C++ on 4-byte pixels in any channel order with alpha last, kept
// identical on Linux and Windows apart from the include guard, so the native
// unit tests build both on every platform (test/native/square_crop_test.cc).

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace square_crop {

// (std::min) and (std::max): windows.h defines macros with those names.

// H.264 frames have even sides.
inline bool IsValidSize(int64_t size) {
  return size > 0 && size <= 16384 && size % 2 == 0;
}

// Resamples a rectangle of 4-byte pixels to |size| x |size|, averaging all
// the pixels each result covers. Pixels outside the rectangle never count.
// Not thread safe: keeps its working rows between frames.
class Scaler {
 public:
  Scaler(int width, int height, int size)
      : width_(width),
        size_(size),
        columns_(width, size),
        rows_(height, size),
        sums_(static_cast<size_t>(width) * 4),
        row_(static_cast<size_t>(width) * 4) {}

  // Rows are |src_stride| and |dst_stride| bytes apart.
  void Scale(const uint8_t* src, size_t src_stride, uint8_t* dst,
             size_t dst_stride) {
    const size_t row_bytes = static_cast<size_t>(width_) * 4;
    for (int y = 0; y < size_; ++y) {
      // Rows first: whole rows at a time, which compilers vectorize.
      std::fill(sums_.begin(), sums_.end(), 0u);
      const uint32_t* weights = rows_.Weights(y);
      for (int i = 0; i < rows_.taps; ++i) {
        const uint32_t weight = weights[i];
        if (weight == 0) continue;
        const uint8_t* s =
            src + static_cast<size_t>(rows_.first[Index(y)] + i) * src_stride;
        uint32_t* sums = sums_.data();
        for (size_t x = 0; x < row_bytes; ++x) sums[x] += s[x] * weight;
      }
      // 8.14 to 8.8 fixed point, so the next product fits 32 bits.
      for (size_t x = 0; x < row_bytes; ++x) {
        row_[x] = static_cast<uint16_t>((sums_[x] + 32) >> 6);
      }
      uint8_t* d = dst + static_cast<size_t>(y) * dst_stride;
      for (int x = 0; x < size_; ++x) {
        const uint32_t* w = columns_.Weights(x);
        const uint16_t* s = row_.data() + Index(columns_.first[Index(x)]) * 4;
        uint32_t c0 = 0, c1 = 0, c2 = 0, c3 = 0;
        for (int i = 0; i < columns_.taps; ++i, s += 4) {
          c0 += s[0] * w[i];
          c1 += s[1] * w[i];
          c2 += s[2] * w[i];
          c3 += s[3] * w[i];
        }
        const uint32_t half = 1u << 21;
        d[0] = static_cast<uint8_t>((c0 + half) >> 22);
        d[1] = static_cast<uint8_t>((c1 + half) >> 22);
        d[2] = static_cast<uint8_t>((c2 + half) >> 22);
        d[3] = static_cast<uint8_t>((c3 + half) >> 22);
        d += 4;
      }
    }
  }

 private:
  static size_t Index(int i) { return static_cast<size_t>(i); }

  // For each result pixel, the first source pixel and its |taps| weights,
  // which add up to 1 << 14.
  struct Axis {
    Axis(int from, int to) {
      const double scale = static_cast<double>(from) / to;
      const double reach = (std::max)(1.0, scale);
      taps = (std::min)(from, static_cast<int>(std::ceil(reach * 2)) + 1);
      first.resize(Index(to));
      weights.resize(Index(to) * Index(taps));
      std::vector<double> w(Index(taps));
      for (int i = 0; i < to; ++i) {
        const double center = (i + 0.5) * scale - 0.5;
        const int start = (std::min)(
            (std::max)(0, static_cast<int>(std::floor(center - reach)) + 1),
            from - taps);
        double sum = 0;
        for (int t = 0; t < taps; ++t) {
          w[Index(t)] =
              (std::max)(0.0, 1.0 - std::fabs(start + t - center) / reach);
          sum += w[Index(t)];
        }
        first[Index(i)] = start;
        uint32_t* out = weights.data() + Index(i) * Index(taps);
        uint32_t left = 1u << 14;
        int biggest = 0;
        for (int t = 0; t < taps; ++t) {
          out[t] = static_cast<uint32_t>(w[Index(t)] / sum * (1 << 14));
          left -= out[t];
          if (out[t] > out[biggest]) biggest = t;
        }
        out[biggest] += left;
      }
    }
    const uint32_t* Weights(int i) const {
      return weights.data() + Index(i) * Index(taps);
    }
    int taps;
    std::vector<int> first;
    std::vector<uint32_t> weights;
  };

  int width_;
  int size_;
  Axis columns_;
  Axis rows_;
  std::vector<uint32_t> sums_;
  std::vector<uint16_t> row_;
};

// |size| x |size| premultiplied pixels.
using Overlay = std::vector<uint8_t>;

// Stretches a tightly packed picture with straight (not premultiplied) alpha
// to an overlay.
inline Overlay MakeOverlay(std::vector<uint8_t> picture, int width, int height,
                           int size) {
  for (size_t i = 0; i + 3 < picture.size(); i += 4) {
    for (size_t c = 0; c < 3; ++c) {
      picture[i + c] =
          static_cast<uint8_t>((picture[i + c] * picture[i + 3] + 127) / 255);
    }
  }
  const size_t stride = static_cast<size_t>(size) * 4;
  Overlay overlay(stride * static_cast<size_t>(size));
  Scaler(width, height, size)
      .Scale(picture.data(), static_cast<size_t>(width) * 4, overlay.data(),
             stride);
  return overlay;
}

// Draws |overlay| over a |size| x |size| picture.
inline void DrawOverlay(const Overlay& overlay, int size, uint8_t* pixels,
                        size_t stride) {
  const uint8_t* o = overlay.data();
  for (int y = 0; y < size; ++y) {
    uint8_t* p = pixels + static_cast<size_t>(y) * stride;
    for (int x = 0; x < size; ++x, o += 4, p += 4) {
      const int rest = 255 - o[3];
      if (rest == 255) continue;
      for (int c = 0; c < 3; ++c) {
        p[c] = static_cast<uint8_t>(
            (std::min)(255, o[c] + (p[c] * rest + 127) / 255));
      }
      p[3] = 255;
    }
  }
}

// What a camera captures; |size| 0 for whole frames.
struct Config {
  int size = 0;
  std::shared_ptr<const Overlay> overlay;
};

// Makes square pictures of a camera's frames. Not thread safe.
class SquareCrop {
 public:
  explicit SquareCrop(Config config) : config_(std::move(config)) {}

  // The square picture of a |width| x |height| frame, tightly packed; valid
  // until the next call.
  const std::vector<uint8_t>& Crop(const uint8_t* frame, int width, int height,
                                   size_t stride) {
    const int side = (std::min)(width, height);
    const size_t row = static_cast<size_t>(config_.size) * 4;
    if (!scaler_ || side != side_) {
      side_ = side;
      scaler_ = std::make_unique<Scaler>(side, side, config_.size);
      square_.resize(row * static_cast<size_t>(config_.size));
    }
    scaler_->Scale(frame + static_cast<size_t>((height - side) / 2) * stride +
                       static_cast<size_t>((width - side) / 2) * 4,
                   stride, square_.data(), row);
    if (config_.overlay) {
      DrawOverlay(*config_.overlay, config_.size, square_.data(), row);
    }
    return square_;
  }

 private:
  Config config_;
  int side_ = 0;
  std::unique_ptr<Scaler> scaler_;
  std::vector<uint8_t> square_;
};

}  // namespace square_crop

#endif  // CAMERA_DESKTOP_WINDOWS_SQUARE_CROP_H_
