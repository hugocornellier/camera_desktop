#ifndef CAMERA_DESKTOP_PIXEL_UTILS_H_
#define CAMERA_DESKTOP_PIXEL_UTILS_H_

// Pure pixel helpers for the Windows preview/stream path. Kept free of Media
// Foundation and Flutter types so they can be unit tested on any platform
// (see test/native/windows_pixel_utils_test.cc).

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

namespace pixel_utils {

// Packs a 4-byte-per-pixel image from an IMF2DBuffer::Lock2D view into |dst|
// (tightly packed, top row first). Lock2D returns the top displayed row in
// |scan0| and a signed |pitch|, so row r is always at scan0 + r * pitch, for
// top-down (positive pitch) and bottom-up (negative pitch) buffers alike.
inline void PackRowsFromScan0(uint8_t* dst, const uint8_t* scan0, long pitch,
                              int width, int height) {
  const size_t row_bytes = static_cast<size_t>(width) * 4;
  for (int row = 0; row < height; ++row) {
    const ptrdiff_t src_off =
        static_cast<ptrdiff_t>(row) * static_cast<ptrdiff_t>(pitch);
    std::memcpy(dst + static_cast<size_t>(row) * row_bytes, scan0 + src_off,
                row_bytes);
  }
}

// Packs a 4-byte-per-pixel image from a contiguous IMFMediaBuffer::Lock view
// into |dst| (tightly packed, top row first). |stride| is the media type's
// signed default stride: its magnitude is the row pitch in memory, and a
// negative sign means the bottom row comes first. Returns false, leaving
// |dst| untouched, if the stride is too small or the buffer too short.
inline bool PackRowsFromContiguous(uint8_t* dst, const uint8_t* raw,
                                   size_t raw_len, long stride, int width,
                                   int height) {
  const size_t row_bytes = static_cast<size_t>(width) * 4;
  const size_t abs_stride = static_cast<size_t>(stride < 0 ? -stride : stride);
  if (abs_stride < row_bytes ||
      raw_len < abs_stride * static_cast<size_t>(height)) {
    return false;
  }
  for (int row = 0; row < height; ++row) {
    const size_t src_row = stride < 0 ? static_cast<size_t>(height - 1 - row)
                                      : static_cast<size_t>(row);
    std::memcpy(dst + static_cast<size_t>(row) * row_bytes,
                raw + src_row * abs_stride, row_bytes);
  }
  return true;
}

// Swaps bytes 0 and 2 of every pixel in place (BGRA <-> RGBA).
inline void SwapRBChannels(uint8_t* data, int width, int height) {
  const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height);
  for (size_t i = 0; i < n; ++i) {
    std::swap(data[i * 4 + 0], data[i * 4 + 2]);
  }
}

// Mirrors every row of a tightly packed 4-byte-per-pixel image in place.
inline void FlipHorizontal(uint8_t* data, int width, int height) {
  for (int y = 0; y < height; ++y) {
    uint8_t* row =
        data + static_cast<size_t>(y) * static_cast<size_t>(width) * 4;
    int l = 0, r = width - 1;
    while (l < r) {
      uint8_t tmp[4];
      std::memcpy(tmp, row + l * 4, 4);
      std::memcpy(row + l * 4, row + r * 4, 4);
      std::memcpy(row + r * 4, tmp, 4);
      ++l;
      --r;
    }
  }
}

// Per-frame output ordering for a packed BGRA camera frame: hands the frame
// to |on_stream_frame| unchanged (BGRA, matching ImageFormatGroup.bgra8888)
// when |streaming|, and only then swaps it in place to the RGBA that
// Flutter's pixel buffer texture expects. |on_stream_frame| must copy the
// pixels before returning.
template <typename StreamFn>
inline void EmitStreamFrameThenSwapToRgba(uint8_t* frame, int width,
                                          int height, bool streaming,
                                          StreamFn&& on_stream_frame) {
  if (streaming) on_stream_frame(static_cast<const uint8_t*>(frame));
  SwapRBChannels(frame, width, height);
}


// ---------------------------------------------------------------------------
// ImageFormatGroup.yuv420 image streams (NV12)
//
// With `imageFormatGroup: 'yuv420'` the stream delivers bi-planar 4:2:0
// frames with the layout macOS uses (and `camera_avfoundation` on iOS):
// plane 0 is the full-resolution luma (Y) plane, plane 1 the interleaved
// CbCr plane at half resolution in both directions, rounded up for odd
// sizes. The init argument `yuv420Range: 'full'` selects full range (luma
// 0-255) instead of the default video range (luma 16-235, chroma 16-240).
//
// The frames are converted from the RGB frame on the CPU with the BT.601
// matrix at every size, the matrix of JPEG and of the usual YUV to RGB code.
// Each chroma sample is the average of the (up to) 2x2 pixels it covers.
// This code is kept identical on Linux and Windows apart from the input
// channel order; test/native/nv12_checks.h runs the same checks on both.
// ---------------------------------------------------------------------------

// What the image stream delivers, chosen at initialization.
enum class StreamFormat {
  kBgra,            // one packed BGRA plane (the default)
  kNv12VideoRange,  // NV12, luma 16-235 ('420v')
  kNv12FullRange,   // NV12, luma 0-255 ('420f')
};

// ImageStreamBuffer.format values shared with Dart and macOS.
constexpr int32_t kFfiFormatBgra = 0;
constexpr int32_t kFfiFormatNv12VideoRange = 2;
constexpr int32_t kFfiFormatNv12FullRange = 3;

// MethodChannel `formatCode` (and Dart `format.raw`) of NV12 frames: the
// CoreVideo pixel format FourCCs '420v' and '420f', as on macOS.
constexpr int64_t kNv12VideoRangeFormatCode = 875704438;
constexpr int64_t kNv12FullRangeFormatCode = 875704422;

// Maps the `initialize` arguments to a stream format like macOS does: only
// `imageFormatGroup` "yuv420" selects NV12 (anything else, or null, keeps
// BGRA), and then `yuv420Range` "full" selects full range.
inline StreamFormat SelectStreamFormat(const char* image_format_group,
                                       const char* yuv420_range) {
  if (image_format_group == nullptr ||
      std::strcmp(image_format_group, "yuv420") != 0) {
    return StreamFormat::kBgra;
  }
  if (yuv420_range != nullptr && std::strcmp(yuv420_range, "full") == 0) {
    return StreamFormat::kNv12FullRange;
  }
  return StreamFormat::kNv12VideoRange;
}

inline bool IsNv12(StreamFormat format) {
  return format != StreamFormat::kBgra;
}

inline int32_t FfiFormatCode(StreamFormat format) {
  switch (format) {
    case StreamFormat::kNv12VideoRange:
      return kFfiFormatNv12VideoRange;
    case StreamFormat::kNv12FullRange:
      return kFfiFormatNv12FullRange;
    case StreamFormat::kBgra:
      break;
  }
  return kFfiFormatBgra;
}

inline int64_t Nv12FormatCode(StreamFormat format) {
  return format == StreamFormat::kNv12FullRange ? kNv12FullRangeFormatCode
                                                : kNv12VideoRangeFormatCode;
}

// Bytes per row of the tightly packed planes of a width x height NV12 frame,
// and their heights.
inline int Nv12LumaStride(int width) { return width; }
inline int Nv12ChromaStride(int width) { return ((width + 1) / 2) * 2; }
inline int Nv12ChromaHeight(int height) { return (height + 1) / 2; }

// Size of a tightly packed NV12 frame: the Y plane followed by the CbCr
// plane.
inline size_t Nv12FrameSize(int width, int height) {
  return static_cast<size_t>(Nv12LumaStride(width)) *
             static_cast<size_t>(height) +
         static_cast<size_t>(Nv12ChromaStride(width)) *
             static_cast<size_t>(Nv12ChromaHeight(height));
}

namespace nv12_detail {

// BT.601 coefficients in 16.16 fixed point. Video range scales luma by
// 219/255 and chroma by 224/255. Each chroma row sums to exactly 0, so
// grays always give Cb = Cr = 128.
struct Coefficients {
  int32_t yr, yg, yb, y_offset;
  int32_t ur, ug, ub;
  int32_t vr, vg, vb;
};

constexpr Coefficients kVideoRange = {16829,  33039,  6416, 16,    -9714,
                                      -19070, 28784,  28784, -24103, -4681};
constexpr Coefficients kFullRange = {19595,  38470,  7471, 0,     -11058,
                                     -21710, 32768,  32768, -27439, -5329};

inline uint8_t ClampToByte(int32_t v) {
  return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

// Luma of one pixel, rounded to nearest (|y_bias| holds the offset and the
// rounding half).
inline uint8_t Luma(const Coefficients& k, int32_t r, int32_t g, int32_t b,
                    int32_t y_bias) {
  return ClampToByte((k.yr * r + k.yg * g + k.yb * b + y_bias) >> 16);
}

// Chroma from the RGB sums of |log2_count| power-of-two pixels (1, 2 or 4),
// rounded to nearest. The 128 offset is added before the shift so the
// shifted value is never negative.
inline uint8_t Chroma(int32_t cr, int32_t cg, int32_t cb, int32_t sum_r,
                      int32_t sum_g, int32_t sum_b, int log2_count) {
  const int shift = 16 + log2_count;
  const int32_t acc = cr * sum_r + cg * sum_g + cb * sum_b +
                      (128 << shift) + (1 << (shift - 1));
  return ClampToByte(acc >> shift);
}

}  // namespace nv12_detail

// Converts a 4-byte-per-pixel frame whose red, green and blue are at byte
// offsets kR, kG and kB (source rows |src_stride| bytes apart) to NV12:
// |y_dst| gets |height| rows of |width| luma bytes, |y_stride| bytes apart,
// and |uv_dst| gets (height + 1) / 2 rows of (width + 1) / 2 Cb, Cr pairs,
// |uv_stride| bytes apart. Bytes past each row's end are left untouched.
template <int kR, int kG, int kB>
inline void ConvertToNv12(uint8_t* y_dst, int y_stride, uint8_t* uv_dst,
                          int uv_stride, const uint8_t* src, int src_stride,
                          int width, int height, bool full_range) {
  const nv12_detail::Coefficients k =
      full_range ? nv12_detail::kFullRange : nv12_detail::kVideoRange;
  const int32_t y_bias = (k.y_offset << 16) + (1 << 15);

  for (int row = 0; row < height; row += 2) {
    const uint8_t* s0 =
        src + static_cast<size_t>(row) * static_cast<size_t>(src_stride);
    const bool has_row1 = row + 1 < height;
    const uint8_t* s1 = has_row1 ? s0 + src_stride : s0;
    uint8_t* y0 =
        y_dst + static_cast<size_t>(row) * static_cast<size_t>(y_stride);
    uint8_t* y1 = y0 + y_stride;
    uint8_t* uv = uv_dst + static_cast<size_t>(row / 2) *
                               static_cast<size_t>(uv_stride);

    // Full 2x2 blocks: straight-line code, no edge checks.
    int x = 0;
    if (has_row1) {
      const int even_width = width & ~1;
      for (; x < even_width; x += 2) {
        // Load the block's pixels before storing anything: the stores are
        // bytes, which the compiler must assume can alias the source.
        const uint8_t* a = s0 + static_cast<size_t>(x) * 4;
        const uint8_t* c = s1 + static_cast<size_t>(x) * 4;
        const int32_t ar = a[kR], ag = a[kG], ab = a[kB];
        const int32_t br = a[4 + kR], bg = a[4 + kG], bb = a[4 + kB];
        const int32_t cr = c[kR], cg = c[kG], cb = c[kB];
        const int32_t dr = c[4 + kR], dg = c[4 + kG], db = c[4 + kB];
        const int32_t sum_r = ar + br + cr + dr;
        const int32_t sum_g = ag + bg + cg + dg;
        const int32_t sum_b = ab + bb + cb + db;
        y0[x] = nv12_detail::Luma(k, ar, ag, ab, y_bias);
        y0[x + 1] = nv12_detail::Luma(k, br, bg, bb, y_bias);
        y1[x] = nv12_detail::Luma(k, cr, cg, cb, y_bias);
        y1[x + 1] = nv12_detail::Luma(k, dr, dg, db, y_bias);
        uv[x] = nv12_detail::Chroma(k.ur, k.ug, k.ub, sum_r, sum_g, sum_b, 2);
        uv[x + 1] =
            nv12_detail::Chroma(k.vr, k.vg, k.vb, sum_r, sum_g, sum_b, 2);
      }
    }

    // The right column of an odd width, and the last row of an odd height.
    for (; x < width; x += 2) {
      const bool has_col1 = x + 1 < width;
      int32_t sum_r = 0, sum_g = 0, sum_b = 0;
      int log2_count = 0;

      // Luma of the (up to) 2x2 block, and its RGB sums for the chroma.
      const uint8_t* rows[2] = {s0, s1};
      uint8_t* outs[2] = {y0, y1};
      for (int r = 0; r < (has_row1 ? 2 : 1); ++r) {
        for (int c = 0; c < (has_col1 ? 2 : 1); ++c) {
          const uint8_t* p = rows[r] + static_cast<size_t>(x + c) * 4;
          const int32_t pr = p[kR], pg = p[kG], pb = p[kB];
          outs[r][x + c] = nv12_detail::Luma(k, pr, pg, pb, y_bias);
          sum_r += pr;
          sum_g += pg;
          sum_b += pb;
        }
      }
      log2_count = (has_row1 ? 1 : 0) + (has_col1 ? 1 : 0);

      uv[x] = nv12_detail::Chroma(k.ur, k.ug, k.ub, sum_r, sum_g, sum_b,
                                  log2_count);
      uv[x + 1] = nv12_detail::Chroma(k.vr, k.vg, k.vb, sum_r, sum_g, sum_b,
                                      log2_count);
    }
  }
}

// Converts the BGRA frame the stream receives to NV12 (see ConvertToNv12).
inline void ConvertBgraToNv12(uint8_t* y_dst, int y_stride, uint8_t* uv_dst,
                              int uv_stride, const uint8_t* src, int src_stride,
                              int width, int height, bool full_range) {
  ConvertToNv12<2, 1, 0>(y_dst, y_stride, uv_dst, uv_stride, src, src_stride,
                          width, height, full_range);
}

}  // namespace pixel_utils

#endif  // CAMERA_DESKTOP_PIXEL_UTILS_H_
