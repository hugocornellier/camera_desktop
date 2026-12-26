// Unit tests for square_crop.h (CameraDesktopSettings.squareSize and
// squareOverlay on Linux and Windows). The header is plain C++ and the same
// in linux/ and windows/, so CI builds this test against each. From the repo
// root (CI does this in the test-native-linux and test-native-windows jobs):
//   c++ -std=c++17 -Wall -Wextra -Werror -Wconversion -Ilinux -Itest/native
//       test/native/square_crop_test.cc
//   cl /std:c++17 /W4 /WX /EHsc /utf-8 /Iwindows /Itest\native
//      test\native\square_crop_test.cc

#include <cstdlib>
#include <memory>
#include <vector>

#include "check.h"
#include "square_crop.h"

using square_crop::Config;
using square_crop::MakeOverlay;
using square_crop::Overlay;
using square_crop::SquareCrop;

namespace {

using Bytes = std::vector<uint8_t>;

const Bytes kRed = {255, 0, 0, 255};
const Bytes kGreen = {0, 255, 0, 255};
const Bytes kBlue = {0, 0, 255, 255};
const Bytes kGray = {100, 150, 200, 255};

struct Frame {
  Frame(int w, int h, size_t padding, const Bytes& color)
      : width(w), height(h), stride(static_cast<size_t>(w) * 4 + padding),
        bytes(stride * static_cast<size_t>(h), 77) {
    Fill(0, 0, w, h, color);
  }
  void Fill(int left, int top, int right, int bottom, const Bytes& color) {
    for (int y = top; y < bottom; ++y) {
      for (int x = left; x < right; ++x) {
        for (size_t c = 0; c < 4; ++c) {
          bytes[static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4 +
                c] = color[c];
        }
      }
    }
  }
  int width;
  int height;
  size_t stride;
  Bytes bytes;
};

Bytes At(const Bytes& square, int size, int x, int y) {
  const auto at = square.begin() + (y * size + x) * 4;
  return Bytes(at, at + 4);
}

Bytes Crop(const Frame& frame, int size,
           std::shared_ptr<const Overlay> overlay = nullptr) {
  Config config;
  config.size = size;
  config.overlay = std::move(overlay);
  SquareCrop crop(config);
  return crop.Crop(frame.bytes.data(), frame.width, frame.height,
                   frame.stride);
}

void TestValidSizes() {
  CHECK(square_crop::IsValidSize(2));
  CHECK(square_crop::IsValidSize(480));
  for (int64_t size : {int64_t{0}, int64_t{-2}, int64_t{481}, int64_t{1} << 40}) {
    CHECK(!square_crop::IsValidSize(size));
  }
}

// Green sides, a gray square with a red band along its top. Scaled down, the
// same, and up; wide, tall and odd frames; padded rows.
void TestKeepsOnlyTheCenterSquare() {
  struct Case { int width, height, size; };
  for (const Case& c : {Case{1280, 720, 480}, Case{640, 480, 480},
                        Case{320, 240, 480}, Case{720, 1280, 480},
                        Case{641, 479, 320}, Case{4, 2, 2}, Case{3, 1, 2}}) {
    const int side = c.width < c.height ? c.width : c.height;
    const int left = (c.width - side) / 2, top = (c.height - side) / 2;
    Frame frame(c.width, c.height, 12, kGreen);
    frame.Fill(left, top, left + side, top + side, kGray);
    const Bytes square = Crop(frame, c.size);
    CHECK(square.size() == static_cast<size_t>(c.size * c.size * 4));
    // Flat color in, the same flat color out to the last pixel: no green
    // bleeds in and no brightness is lost.
    bool flat = true;
    for (int y = 0; y < c.size; ++y) {
      for (int x = 0; x < c.size; ++x) {
        flat = flat && At(square, c.size, x, y) == kGray;
      }
    }
    CHECK(flat);
  }
}

void TestKeepsTheOrientation() {
  Frame frame(1280, 720, 0, kGray);
  frame.Fill(280, 0, 640, 360, kRed);
  frame.Fill(640, 0, 1000, 360, kBlue);
  const Bytes square = Crop(frame, 480);
  CHECK_BYTES(At(square, 480, 120, 120), kRed);
  CHECK_BYTES(At(square, 480, 360, 120), kBlue);
  CHECK_BYTES(At(square, 480, 120, 360), kGray);
}

// One-pixel stripes average out instead of turning into moire.
void TestAveragesWhenScalingDown() {
  Frame frame(960, 960, 0, {0, 0, 0, 255});
  for (int x = 0; x < 960; x += 2) frame.Fill(x, 0, x + 1, 960, {200, 200, 200, 255});
  const Bytes square = Crop(frame, 240);
  bool even = true;
  for (int x = 1; x < 239; ++x) {
    even = even && std::abs(At(square, 240, x, 100)[0] - 100) <= 2;
  }
  CHECK(even);
}

void TestReusesItselfWhenTheFrameSizeChanges() {
  Config config;
  config.size = 100;
  SquareCrop crop(config);
  const Frame red(640, 480, 0, kRed), blue(320, 240, 0, kBlue);
  for (const Frame* f : {&red, &blue, &red}) {
    const Bytes square = crop.Crop(f->bytes.data(), f->width, f->height, f->stride);
    CHECK_BYTES(At(square, 100, 50, 50), f == &blue ? kBlue : kRed);
  }
}

void TestDrawsTheOverlay() {
  // 4x4: top half opaque green, one half transparent row, the rest clear.
  Frame picture(4, 4, 0, {255, 255, 255, 0});
  picture.Fill(0, 0, 4, 2, kGreen);
  picture.Fill(0, 2, 4, 3, {0, 255, 0, 128});
  auto overlay = std::make_shared<const Overlay>(
      MakeOverlay(picture.bytes, 4, 4, 4));
  const Bytes square = Crop(Frame(8, 4, 0, kRed), 4, overlay);
  CHECK_BYTES(At(square, 4, 0, 0), kGreen);
  CHECK_BYTES(At(square, 4, 3, 1), kGreen);
  CHECK_BYTES(At(square, 4, 1, 2), (Bytes{127, 128, 0, 255}));
  // Clear pixels leave the frame alone, whatever color they hide.
  CHECK_BYTES(At(square, 4, 2, 3), kRed);
}

void TestStretchesTheOverlay() {
  Frame picture(20, 10, 0, {255, 255, 255, 0});
  picture.Fill(0, 0, 10, 10, kGreen);
  auto overlay = std::make_shared<const Overlay>(
      MakeOverlay(picture.bytes, 20, 10, 480));
  const Bytes square = Crop(Frame(640, 480, 0, kRed), 480, overlay);
  CHECK_BYTES(At(square, 480, 5, 5), kGreen);
  CHECK_BYTES(At(square, 480, 200, 470), kGreen);
  CHECK_BYTES(At(square, 480, 280, 5), kRed);
  CHECK_BYTES(At(square, 480, 475, 475), kRed);
}

}  // namespace

int main() {
  TestValidSizes();
  TestKeepsOnlyTheCenterSquare();
  TestKeepsTheOrientation();
  TestAveragesWhenScalingDown();
  TestReusesItselfWhenTheFrameSizeChanges();
  TestDrawsTheOverlay();
  TestStretchesTheOverlay();
  return FinishTests("square_crop_test");
}
