// Unit tests for windows/mirror_utils.h, the horizontal mirror the
// Windows capture source effect applies to every camera frame. The header is
// plain C++, so this also builds on macOS/Linux. From the repo root (CI does
// this in the test-native-windows and test-native-linux jobs):
//   cl /std:c++17 /W4 /WX /EHsc /utf-8 /Iwindows /Itest\native
//      test/native/windows_mirror_utils_test.cc
//   c++ -std=c++17 -Wall -Wextra -Werror -Iwindows -Itest/native
//       test/native/windows_mirror_utils_test.cc -o windows_mirror_utils_test

#include "mirror_utils.h"

#include "check.h"

using Bytes = std::vector<uint8_t>;
using mirror_utils::Layout;
using mirror_utils::MirrorCopy;

// Mirrors top-down |src| (rows |stride| apart, chroma |luma_rows| rows in)
// into a buffer of the same layout, pre-filled with 0xEE so bytes the copy
// must not write show up. Returns the buffer, or {} when MirrorCopy refused.
static Bytes Mirror(Layout layout, const Bytes& src, size_t stride, int width,
                    int height, size_t luma_rows = 0) {
  Bytes dst(src.size(), 0xEE);
  if (!MirrorCopy(layout, src.data(), static_cast<std::ptrdiff_t>(stride),
                  luma_rows, dst.data(), static_cast<std::ptrdiff_t>(stride),
                  width, height)) {
    return {};
  }
  return dst;
}

static void SubtypeLayouts() {
  using mirror_utils::FourCC;
  using mirror_utils::LayoutForSubtype;
  CHECK(LayoutForSubtype(22) == Layout::kPacked4);  // RGB32
  CHECK(LayoutForSubtype(21) == Layout::kPacked4);  // ARGB32
  CHECK(LayoutForSubtype(20) == Layout::kPacked3);  // RGB24
  CHECK(LayoutForSubtype(23) == Layout::kPacked2);  // RGB565
  CHECK(LayoutForSubtype(24) == Layout::kPacked2);  // RGB555
  CHECK(LayoutForSubtype(50) == Layout::kPacked1);  // L8
  CHECK(LayoutForSubtype(FourCC('Y', '8', '0', '0')) == Layout::kPacked1);
  CHECK(LayoutForSubtype(FourCC('A', 'Y', 'U', 'V')) == Layout::kPacked4);
  CHECK(LayoutForSubtype(FourCC('Y', 'U', 'Y', '2')) == Layout::kYuyv);
  CHECK(LayoutForSubtype(FourCC('Y', 'V', 'Y', 'U')) == Layout::kYuyv);
  CHECK(LayoutForSubtype(FourCC('U', 'Y', 'V', 'Y')) == Layout::kUyvy);
  CHECK(LayoutForSubtype(FourCC('N', 'V', '1', '2')) == Layout::kNv12);
  CHECK(LayoutForSubtype(FourCC('I', '4', '2', '0')) == Layout::kPlanar420);
  CHECK(LayoutForSubtype(FourCC('I', 'Y', 'U', 'V')) == Layout::kPlanar420);
  CHECK(LayoutForSubtype(FourCC('Y', 'V', '1', '2')) == Layout::kPlanar420);
  // Compressed formats are never touched.
  CHECK(LayoutForSubtype(FourCC('M', 'J', 'P', 'G')) == Layout::kUnsupported);
  CHECK(LayoutForSubtype(FourCC('H', '2', '6', '4')) == Layout::kUnsupported);
  CHECK(LayoutForSubtype(0) == Layout::kUnsupported);
}

// 3x2 RGB32 with 4 bytes of row padding: each row's pixels reverse, the
// padding is not written.
static void Packed4WithPadding() {
  const Bytes f = {1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 0xAB, 0xAB, 0xAB, 0xAB,
                   4, 4, 4, 4, 5, 5, 5, 5, 6, 6, 6, 7, 0xAB, 0xAB, 0xAB, 0xAB};
  CHECK_BYTES(Mirror(Layout::kPacked4, f, 16, 3, 2),
              (Bytes{3, 3, 3, 3, 2, 2, 2, 2, 1, 1, 1, 1, 0xEE, 0xEE, 0xEE,
                     0xEE, 6, 6, 6, 7, 5, 5, 5, 5, 4, 4, 4, 4, 0xEE, 0xEE,
                     0xEE, 0xEE}));
}

static void Packed3Packed2Packed1() {
  CHECK_BYTES(Mirror(Layout::kPacked3, {1, 2, 3, 4, 5, 6, 7, 8, 9}, 9, 3, 1),
              (Bytes{7, 8, 9, 4, 5, 6, 1, 2, 3}));
  CHECK_BYTES(Mirror(Layout::kPacked2, {1, 2, 3, 4, 5, 6}, 6, 3, 1),
              (Bytes{5, 6, 3, 4, 1, 2}));
  CHECK_BYTES(Mirror(Layout::kPacked1, {1, 2, 3, 4, 5, 6, 7, 8}, 4, 4, 2),
              (Bytes{4, 3, 2, 1, 8, 7, 6, 5}));
}

// YUY2: Y0 U0 Y1 V0 | Y2 U1 Y3 V1. Mirrored, pixel 3 comes first and the
// pixels keep the chroma of their pair.
static void Yuy2KeepsPairChroma() {
  CHECK_BYTES(Mirror(Layout::kYuyv, {10, 100, 11, 200, 12, 101, 13, 201}, 8,
                     4, 1),
              (Bytes{13, 101, 12, 201, 11, 100, 10, 200}));
}

// UYVY: U0 Y0 V0 Y1 | U1 Y2 V1 Y3.
static void UyvyKeepsPairChroma() {
  CHECK_BYTES(Mirror(Layout::kUyvy, {100, 10, 200, 11, 101, 12, 201, 13}, 8,
                     4, 1),
              (Bytes{101, 13, 201, 12, 100, 11, 200, 10}));
}

// 4x2 NV12: two Y rows, one row of two U V pairs.
static void Nv12MirrorsLumaAndChromaPairs() {
  CHECK_BYTES(Mirror(Layout::kNv12, {1, 2, 3, 4, 5, 6, 7, 8, 100, 200, 101,
                                     201},
                     4, 4, 2),
              (Bytes{4, 3, 2, 1, 8, 7, 6, 5, 101, 201, 100, 200}));
}

// A Direct3D surface may pad the Y plane: with |luma_rows| 4 the source's
// chroma row starts after two padding rows. The copy is tightly packed.
static void Nv12PaddedSourceLumaPlane() {
  const Bytes src = {1, 2, 3, 4, 5, 6, 7, 8, 0xAB, 0xAB, 0xAB, 0xAB,
                     0xAB, 0xAB, 0xAB, 0xAB, 100, 200, 101, 201, 0xCD, 0xCD,
                     0xCD, 0xCD};
  CHECK(mirror_utils::PlanarLumaRows(src.size(), 4, 2) == 4);
  Bytes dst(12, 0xEE);
  CHECK(MirrorCopy(Layout::kNv12, src.data(), 4, 4, dst.data(), 4, 4, 2));
  CHECK_BYTES(dst, (Bytes{4, 3, 2, 1, 8, 7, 6, 5, 101, 201, 100, 200}));
}

static void PlanarLumaRowsOfTightBuffer() {
  // 640x480 NV12, tightly packed: no padding rows.
  CHECK(mirror_utils::PlanarLumaRows(640 * 480 * 3 / 2, 640, 480) == 480);
  // 1920x1080 in a 1088-row surface.
  CHECK(mirror_utils::PlanarLumaRows(2048 * 1088 * 3 / 2, 2048, 1080) == 1088);
  // Never fewer rows than the frame has.
  CHECK(mirror_utils::PlanarLumaRows(10, 640, 480) == 480);
  CHECK(mirror_utils::PlanarLumaRows(100, 0, 480) == 480);
}

// 4x2 I420: Y plane, then U (2x1) and V (2x1) at half the stride.
static void I420MirrorsEachPlane() {
  CHECK_BYTES(Mirror(Layout::kPlanar420, {1, 2, 3, 4, 5, 6, 7, 8, 100, 101,
                                          200, 201},
                     4, 4, 2),
              (Bytes{4, 3, 2, 1, 8, 7, 6, 5, 101, 100, 201, 200}));
}

// Bottom-up RGB32: Lock2D reports the top row with a negative pitch, the
// media type a negative default stride. Each displayed row is mirrored and
// lands where a bottom-up buffer keeps it (bottom row first).
static void BottomUpSourceAndDestination() {
  // Memory order: bottom row (3, 4) first, then top row (1, 2).
  const Bytes mem = {3, 3, 3, 3, 4, 4, 4, 4, 1, 1, 1, 1, 2, 2, 2, 2};
  const uint8_t* top = mem.data() + 8;
  // Into a bottom-up buffer: the same memory order, each row mirrored.
  Bytes bottom_up(16, 0xEE);
  CHECK(MirrorCopy(Layout::kPacked4, top, -8, 0, bottom_up.data(), -8, 2, 2));
  CHECK_BYTES(bottom_up,
              (Bytes{4, 4, 4, 4, 3, 3, 3, 3, 2, 2, 2, 2, 1, 1, 1, 1}));
  // Into a top-down buffer: the top row first.
  Bytes top_down(16, 0xEE);
  CHECK(MirrorCopy(Layout::kPacked4, top, -8, 0, top_down.data(), 8, 2, 2));
  CHECK_BYTES(top_down,
              (Bytes{2, 2, 2, 2, 1, 1, 1, 1, 4, 4, 4, 4, 3, 3, 3, 3}));
}

static void RefusesWhatItCannotMirror() {
  const Bytes f = {1, 2, 3, 4, 5, 6, 7, 8};
  Bytes dst(8, 0xEE);
  const Bytes untouched(8, 0xEE);
  CHECK(!MirrorCopy(Layout::kUnsupported, f.data(), 8, 0, dst.data(), 8, 2, 1));
  // 4:2:2 needs an even width.
  CHECK(!MirrorCopy(Layout::kYuyv, f.data(), 8, 0, dst.data(), 8, 3, 1));
  // Pitch or stride shorter than a row.
  CHECK(!MirrorCopy(Layout::kPacked4, f.data(), 4, 0, dst.data(), 8, 2, 1));
  CHECK(!MirrorCopy(Layout::kPacked4, f.data(), 8, 0, dst.data(), 4, 2, 1));
  // Planar frames are never bottom-up.
  CHECK(!MirrorCopy(Layout::kNv12, f.data(), -4, 0, dst.data(), 4, 4, 1));
  CHECK(!MirrorCopy(Layout::kNv12, f.data(), 4, 0, dst.data(), -4, 4, 1));
  CHECK(!MirrorCopy(Layout::kPacked4, nullptr, 8, 0, dst.data(), 8, 2, 1));
  CHECK(!MirrorCopy(Layout::kPacked4, f.data(), 8, 0, nullptr, 8, 2, 1));
  CHECK(!MirrorCopy(Layout::kPacked4, f.data(), 8, 0, dst.data(), 8, 0, 1));
  CHECK_BYTES(dst, untouched);
}

static void RequiredBytesOfEachLayout() {
  using mirror_utils::RequiredBytes;
  CHECK(RequiredBytes(Layout::kPacked4, 16, 3, 2, 2) == 28);
  CHECK(RequiredBytes(Layout::kYuyv, 1280, 640, 480, 480) == 1280 * 480);
  CHECK(RequiredBytes(Layout::kNv12, 640, 640, 480, 480) == 640 * 720);
  CHECK(RequiredBytes(Layout::kPlanar420, 640, 640, 480, 480) == 640 * 720);
  CHECK(RequiredBytes(Layout::kUnsupported, 640, 640, 480, 480) == 0);
}

// Mirroring twice gives the frame back, for every layout and an odd height
// (the last chroma row of 4:2:0 frames covers one luma row).
static void TwiceIsIdentity() {
  const Layout layouts[] = {Layout::kPacked1, Layout::kPacked2,
                            Layout::kPacked3, Layout::kPacked4,
                            Layout::kYuyv,    Layout::kUyvy,
                            Layout::kNv12,    Layout::kPlanar420};
  for (Layout layout : layouts) {
    const int width = 6, height = 5;
    const size_t stride = mirror_utils::RowBytes(layout, width) + 2;
    const size_t size =
        mirror_utils::RequiredBytes(layout, stride, width, height, height);
    Bytes f(size);
    for (size_t i = 0; i < size; ++i)
      f[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFF);
    // Padding bytes are not copied, so compare after a first pass that
    // fixes them to 0xEE.
    const Bytes once = Mirror(layout, f, stride, width, height);
    CHECK(!once.empty());
    const Bytes twice = Mirror(layout, once, stride, width, height);
    CHECK(!twice.empty());
    CHECK(twice != once);
    CHECK_BYTES(Mirror(layout, twice, stride, width, height), once);
  }
}

// With mirror false the copy keeps the frame as it is, through the same
// layouts, strides and planes: copying unmirrored and then mirroring gives
// what mirroring the source gives.
static void CopiesUnmirrored() {
  const Layout layouts[] = {Layout::kPacked1, Layout::kPacked2,
                            Layout::kPacked3, Layout::kPacked4,
                            Layout::kYuyv,    Layout::kUyvy,
                            Layout::kNv12,    Layout::kPlanar420};
  for (Layout layout : layouts) {
    const int width = 6, height = 5;
    const size_t stride = mirror_utils::RowBytes(layout, width) + 2;
    const size_t size =
        mirror_utils::RequiredBytes(layout, stride, width, height, height);
    Bytes f(size);
    for (size_t i = 0; i < size; ++i)
      f[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFF);
    Bytes copy(size, 0xEE);
    CHECK(MirrorCopy(layout, f.data(), static_cast<std::ptrdiff_t>(stride), 0,
                     copy.data(), static_cast<std::ptrdiff_t>(stride), width,
                     height, false));
    CHECK(copy != Mirror(layout, f, stride, width, height));
    CHECK_BYTES(Mirror(layout, copy, stride, width, height),
                Mirror(layout, f, stride, width, height));
  }
  // A padded NV12 source plane and a bottom-up RGB32 frame, unmirrored.
  const Bytes nv12 = {1, 2, 3, 4, 5, 6, 7, 8, 0xAB, 0xAB, 0xAB, 0xAB,
                      0xAB, 0xAB, 0xAB, 0xAB, 100, 200, 101, 201};
  Bytes dst(12, 0xEE);
  CHECK(MirrorCopy(Layout::kNv12, nv12.data(), 4, 4, dst.data(), 4, 4, 2,
                   false));
  CHECK_BYTES(dst, (Bytes{1, 2, 3, 4, 5, 6, 7, 8, 100, 200, 101, 201}));
  const Bytes mem = {3, 3, 3, 3, 4, 4, 4, 4, 1, 1, 1, 1, 2, 2, 2, 2};
  Bytes top_down(16, 0xEE);
  CHECK(MirrorCopy(Layout::kPacked4, mem.data() + 8, -8, 0, top_down.data(),
                   8, 2, 2, false));
  CHECK_BYTES(top_down,
              (Bytes{1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4}));
  // It refuses what MirrorCopy refuses.
  Bytes f(16, 1);
  CHECK(!MirrorCopy(Layout::kYuyv, f.data(), 8, 0, dst.data(), 8, 3, 1,
                    false));
}

int main() {
  SubtypeLayouts();
  Packed4WithPadding();
  Packed3Packed2Packed1();
  Yuy2KeepsPairChroma();
  UyvyKeepsPairChroma();
  Nv12MirrorsLumaAndChromaPairs();
  Nv12PaddedSourceLumaPlane();
  PlanarLumaRowsOfTightBuffer();
  I420MirrorsEachPlane();
  BottomUpSourceAndDestination();
  RefusesWhatItCannotMirror();
  RequiredBytesOfEachLayout();
  TwiceIsIdentity();
  CopiesUnmirrored();
  return FinishTests("windows_mirror_utils_test");
}
