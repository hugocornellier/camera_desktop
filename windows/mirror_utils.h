#ifndef FLUTTER_PLUGIN_CAMERA_DESKTOP_MIRROR_UTILS_H_
#define FLUTTER_PLUGIN_CAMERA_DESKTOP_MIRROR_UTILS_H_

// Horizontal mirroring of uncompressed camera frames. Used by the
// Windows capture source effect (mirror_transform.h), which mirrors every
// frame before it reaches the preview, image stream, photo and record paths.
//
// Plain C++ with no Windows headers, so the native unit tests build it on
// every platform (test/native/windows_mirror_utils_test.cc).

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace mirror_utils {

// How a frame's bytes are laid out, which decides how a row is mirrored.
enum class Layout {
  kUnsupported,  // Compressed (MJPG, H264, ...) or unknown: never mirrored.
  kPacked1,      // 1 byte a pixel (L8, Y800).
  kPacked2,      // 2 bytes a pixel (RGB565, RGB555).
  kPacked3,      // 3 bytes a pixel (RGB24).
  kPacked4,      // 4 bytes a pixel (RGB32, ARGB32, AYUV).
  kYuyv,         // 4 bytes for 2 pixels, Y at bytes 0 and 2 (YUY2, YUYV, YVYU).
  kUyvy,         // 4 bytes for 2 pixels, Y at bytes 1 and 3 (UYVY).
  kNv12,         // Y plane, then a half-height plane of interleaved U V.
  kPlanar420,    // Y plane, then two half-size planes (I420, IYUV, YV12).
};

constexpr uint32_t FourCC(char a, char b, char c, char d) {
  return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
         (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
         (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

// The layout of a Media Foundation video subtype, from its GUID's first
// field (a FOURCC, or a D3DFORMAT value for the RGB subtypes). The caller
// checks the rest of the GUID is the MFVideoFormat base.
inline Layout LayoutForSubtype(uint32_t data1) {
  switch (data1) {
    case 20:  // D3DFMT_R8G8B8, MFVideoFormat_RGB24
      return Layout::kPacked3;
    case 21:  // D3DFMT_A8R8G8B8, MFVideoFormat_ARGB32
    case 22:  // D3DFMT_X8R8G8B8, MFVideoFormat_RGB32
      return Layout::kPacked4;
    case 23:  // D3DFMT_R5G6B5, MFVideoFormat_RGB565
    case 24:  // D3DFMT_X1R5G5B5, MFVideoFormat_RGB555
      return Layout::kPacked2;
    case 50:  // D3DFMT_L8, MFVideoFormat_L8
      return Layout::kPacked1;
    default:
      break;
  }
  if (data1 == FourCC('Y', '8', '0', '0') || data1 == FourCC('G', 'R', 'E', 'Y'))
    return Layout::kPacked1;
  if (data1 == FourCC('A', 'Y', 'U', 'V')) return Layout::kPacked4;
  if (data1 == FourCC('Y', 'U', 'Y', '2') || data1 == FourCC('Y', 'U', 'Y', 'V') ||
      data1 == FourCC('Y', 'V', 'Y', 'U'))
    return Layout::kYuyv;
  if (data1 == FourCC('U', 'Y', 'V', 'Y')) return Layout::kUyvy;
  if (data1 == FourCC('N', 'V', '1', '2')) return Layout::kNv12;
  if (data1 == FourCC('I', '4', '2', '0') || data1 == FourCC('I', 'Y', 'U', 'V') ||
      data1 == FourCC('Y', 'V', '1', '2'))
    return Layout::kPlanar420;
  return Layout::kUnsupported;
}

// Bytes in one row of the first plane, without padding.
inline size_t RowBytes(Layout layout, int width) {
  const size_t w = width > 0 ? static_cast<size_t>(width) : 0;
  switch (layout) {
    case Layout::kPacked1:
    case Layout::kNv12:
    case Layout::kPlanar420:
      return w;
    case Layout::kPacked2:
    case Layout::kYuyv:
    case Layout::kUyvy:
      return w * 2;
    case Layout::kPacked3:
      return w * 3;
    case Layout::kPacked4:
      return w * 4;
    case Layout::kUnsupported:
      break;
  }
  return 0;
}

// Reverses the order of |count| units of |unit| bytes in |row|.
inline void ReverseUnits(uint8_t* row, size_t count, size_t unit) {
  if (count < 2) return;
  uint8_t tmp[4];
  size_t l = 0, r = count - 1;
  while (l < r) {
    std::memcpy(tmp, row + l * unit, unit);
    std::memcpy(row + l * unit, row + r * unit, unit);
    std::memcpy(row + r * unit, tmp, unit);
    ++l;
    --r;
  }
}

// Mirrors one 4:2:2 packed row (two pixels in each 4 bytes): the 4-byte
// groups swap ends, then the two luma bytes in each group swap, so pixel x
// lands at width - 1 - x and keeps its pair's chroma.
inline void MirrorYuv422Row(uint8_t* row, int width, size_t y0) {
  const size_t pairs = static_cast<size_t>(width > 0 ? width : 0) / 2;
  ReverseUnits(row, pairs, 4);
  for (size_t i = 0; i < pairs; ++i) {
    uint8_t* g = row + i * 4;
    const uint8_t t = g[y0];
    g[y0] = g[y0 + 2];
    g[y0 + 2] = t;
  }
}

// Rows the Y plane takes in a mapped Direct3D surface of |length| bytes
// holding a 4:2:0 frame (NV12, I420): the surface may pad the Y plane's
// height, and its chroma planes then start after the padding. Never fewer
// than |height|.
inline size_t PlanarLumaRows(size_t length, size_t stride, int height) {
  const size_t h = height > 0 ? static_cast<size_t>(height) : 0;
  if (stride == 0) return h;
  // A buffer holding Y rows then half as many chroma rows of the same
  // stride: rows * stride * 3 / 2 bytes.
  const size_t rows = (length / stride) * 2 / 3;
  return rows > h ? rows : h;
}

// Mirrors one row of the first plane in place.
inline void MirrorRow(Layout layout, uint8_t* row, int width) {
  const size_t w = width > 0 ? static_cast<size_t>(width) : 0;
  switch (layout) {
    case Layout::kPacked1:
    case Layout::kNv12:
    case Layout::kPlanar420:
      ReverseUnits(row, w, 1);
      break;
    case Layout::kPacked2:
      ReverseUnits(row, w, 2);
      break;
    case Layout::kPacked3:
      ReverseUnits(row, w, 3);
      break;
    case Layout::kPacked4:
      ReverseUnits(row, w, 4);
      break;
    case Layout::kYuyv:
      MirrorYuv422Row(row, width, 0);
      break;
    case Layout::kUyvy:
      MirrorYuv422Row(row, width, 1);
      break;
    case Layout::kUnsupported:
      break;
  }
}

// Bytes a frame of |height| rows takes with rows |stride| bytes apart and
// the chroma planes |luma_rows| rows after the first row (4:2:0 formats; the
// U and V planes of I420 have half the stride).
inline size_t RequiredBytes(Layout layout, size_t stride, int width,
                            int height, size_t luma_rows) {
  if (height <= 0 || width <= 0) return 0;
  const size_t h = static_cast<size_t>(height);
  const size_t row = RowBytes(layout, width);
  switch (layout) {
    case Layout::kNv12:
      // Y plane, then (h + 1) / 2 rows of U V pairs.
      return stride * luma_rows + stride * ((h + 1) / 2 - 1) + row;
    case Layout::kPlanar420: {
      const size_t cstride = stride / 2;
      const size_t crow = (static_cast<size_t>(width) + 1) / 2;
      const size_t crows = (h + 1) / 2;
      return stride * luma_rows + cstride * crows + cstride * (crows - 1) +
             crow;
    }
    case Layout::kUnsupported:
      return 0;
    default:
      return stride * (h - 1) + row;
  }
}

// Copies a frame from |src| into |dst| mirrored horizontally (or, with
// |mirror| false, as it is: the same copy, the same checks).
//
// |src_top| is the first displayed row of the first plane and |src_pitch|
// the distance to the next displayed row: negative for a bottom-up RGB
// frame, as IMF2DBuffer::Lock2D reports it. For NV12 and I420 the chroma
// planes start |src_luma_rows| rows after |src_top| (a Direct3D surface may
// pad the Y plane; 0 means |height|), and the pitch must be positive.
//
// |dst| is the lowest address of a buffer laid out with |dst_stride|, as a
// media type's MF_MT_DEFAULT_STRIDE gives it: negative stores the bottom row
// first, as Media Foundation lays out bottom-up RGB in a plain buffer. The
// buffer holds RequiredBytes(layout, |dst_stride|, width, height, height).
//
// Returns false, writing nothing, for a compressed or unknown layout, an
// odd-width 4:2:2 frame, a pitch or stride shorter than a row, or a planar
// frame with a negative pitch or stride.
inline bool MirrorCopy(Layout layout, const uint8_t* src_top,
                       std::ptrdiff_t src_pitch, size_t src_luma_rows,
                       uint8_t* dst, std::ptrdiff_t dst_stride, int width,
                       int height, bool mirror = true) {
  if (!src_top || !dst || width <= 0 || height <= 0) return false;
  if (layout == Layout::kUnsupported) return false;
  if ((layout == Layout::kYuyv || layout == Layout::kUyvy) && (width % 2) != 0)
    return false;
  const size_t row = RowBytes(layout, width);
  const size_t src_abs =
      static_cast<size_t>(src_pitch < 0 ? -src_pitch : src_pitch);
  const size_t dst_abs =
      static_cast<size_t>(dst_stride < 0 ? -dst_stride : dst_stride);
  if (src_abs < row || dst_abs < row) return false;
  const bool planar = layout == Layout::kNv12 || layout == Layout::kPlanar420;
  if (planar && (src_pitch < 0 || dst_stride < 0)) return false;

  const size_t h = static_cast<size_t>(height);
  const size_t w = static_cast<size_t>(width);
  // The first displayed row of |dst| and the step to the next one.
  uint8_t* dst_top = dst_stride < 0 ? dst + (h - 1) * dst_abs : dst;
  for (size_t y = 0; y < h; ++y) {
    const uint8_t* s = src_top + static_cast<std::ptrdiff_t>(y) * src_pitch;
    uint8_t* d = dst_top + static_cast<std::ptrdiff_t>(y) * dst_stride;
    std::memcpy(d, s, row);
    if (mirror) MirrorRow(layout, d, width);
  }
  if (!planar) return true;

  if (src_luma_rows < h) src_luma_rows = h;
  const size_t crows = (h + 1) / 2;
  const uint8_t* src_chroma = src_top + src_abs * src_luma_rows;
  uint8_t* dst_chroma = dst + dst_abs * h;
  if (layout == Layout::kNv12) {
    // U V pairs, one per two pixels: mirror the pairs as 2-byte units.
    const size_t pairs = (w + 1) / 2;
    for (size_t y = 0; y < crows; ++y) {
      uint8_t* d = dst_chroma + y * dst_abs;
      std::memcpy(d, src_chroma + y * src_abs, pairs * 2);
      if (mirror) ReverseUnits(d, pairs, 2);
    }
    return true;
  }
  // I420: U then V, each at half the stride.
  const size_t src_c = src_abs / 2;
  const size_t dst_c = dst_abs / 2;
  const size_t cw = (w + 1) / 2;
  for (size_t plane = 0; plane < 2; ++plane) {
    const uint8_t* sp = src_chroma + plane * src_c * crows;
    uint8_t* dp = dst_chroma + plane * dst_c * crows;
    for (size_t y = 0; y < crows; ++y) {
      uint8_t* d = dp + y * dst_c;
      std::memcpy(d, sp + y * src_c, cw);
      if (mirror) ReverseUnits(d, cw, 1);
    }
  }
  return true;
}

}  // namespace mirror_utils

#endif  // FLUTTER_PLUGIN_CAMERA_DESKTOP_MIRROR_UTILS_H_
