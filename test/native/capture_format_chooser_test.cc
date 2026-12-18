// Unit tests for capture_format_chooser.h (CameraDesktopSettings.captureFormat
// on Linux and Windows): common encoding names, grouping a camera's modes
// into formats, the rate a format runs at, the format a request selects, and
// the size a ResolutionPreset selects (the rule macOS's
// CaptureFormatChooser.presetFormat shares; RunnerTests.swift checks it on
// the same cameras).
// The header is plain C++ and the same in linux/ and windows/, so CI builds
// this test against each. From the repo root (CI does this in the
// test-native-linux and test-native-windows jobs):
//   c++ -std=c++17 -Wall -Wextra -Werror -Wconversion -Ilinux -Itest/native
//       test/native/capture_format_chooser_test.cc
//   cl /std:c++17 /W4 /WX /EHsc /utf-8 /Iwindows /Itest\native
//      test\native\capture_format_chooser_test.cc

#include <string>
#include <vector>

#include "capture_format_chooser.h"
#include "check.h"

using capture_format::EncodingOfRaw;
using capture_format::FindFormat;
using capture_format::FindMode;
using capture_format::FourCC;
using capture_format::Format;
using capture_format::GroupModes;
using capture_format::Mode;
using capture_format::PresetMaxHeight;
using capture_format::PresetMode;
using capture_format::RateRange;
using capture_format::Request;
using capture_format::RequestedFormat;
using capture_format::RunRate;
using capture_format::SizeRate;
using capture_format::SupportsRate;

namespace {

Format MakeFormat(uint32_t w, uint32_t h, const std::string& raw,
                  std::vector<RateRange> rates) {
  Format f;
  f.width = w;
  f.height = h;
  f.raw = raw;
  f.rates = std::move(rates);
  return f;
}

Request MakeRequest(uint32_t w, uint32_t h, const std::string& encoding = "",
                    const std::string& raw = "", double rate = 0.0) {
  Request r;
  r.width = w;
  r.height = h;
  r.encoding = encoding;
  r.raw = raw;
  r.frame_rate = rate;
  return r;
}

// A USB camera as V4L2 lists it: YUYV and MJPG at two sizes, then NV12.
std::vector<Format> UsbCamera() {
  return {
      MakeFormat(640, 480, "YUYV", {{30, 30}, {15, 15}}),
      MakeFormat(1280, 720, "YUYV", {{10, 10}}),
      MakeFormat(640, 480, "MJPG", {{60, 60}, {30, 30}}),
      MakeFormat(1280, 720, "MJPG", {{30, 30}}),
      MakeFormat(640, 480, "NV12", {{5, 30}}),
  };
}

}  // namespace

static void CommonEncodingNames() {
  CHECK(EncodingOfRaw("NV12") == "nv12");
  CHECK(EncodingOfRaw("YUYV") == "yuy2");  // V4L2
  CHECK(EncodingOfRaw("YUY2") == "yuy2");  // Media Foundation
  CHECK(EncodingOfRaw("UYVY") == "uyvy");
  CHECK(EncodingOfRaw("MJPG") == "mjpeg");
  CHECK(EncodingOfRaw("JPEG") == "mjpeg");
  CHECK(EncodingOfRaw("H264").empty());
  CHECK(EncodingOfRaw("RGB3").empty());
  CHECK(EncodingOfRaw("").empty());
}

static void FourCharacterCodes() {
  // V4L2_PIX_FMT_YUYV and MFVideoFormat_NV12's first field.
  CHECK(FourCC(0x56595559u) == "YUYV");
  CHECK(FourCC(0x3231564Eu) == "NV12");
  CHECK(FourCC(0x47504A4Du) == "MJPG");
}

static void OnlyTheExactSizeMatches() {
  const auto formats = UsbCamera();
  CHECK(RequestedFormat(formats, MakeRequest(640, 480), 0) == 0);
  CHECK(RequestedFormat(formats, MakeRequest(1280, 720), 0) == 1);
  CHECK(RequestedFormat(formats, MakeRequest(640, 481), 0) == -1);
  CHECK(RequestedFormat(formats, MakeRequest(480, 640), 0) == -1);
  CHECK(RequestedFormat(formats, MakeRequest(1920, 1080), 0) == -1);
  CHECK(RequestedFormat({}, MakeRequest(640, 480), 0) == -1);
}

static void TiesGoToTheFirstThatSupportsTheRateElseTheFirst() {
  const auto formats = UsbCamera();
  // 640x480: YUYV (30, 15), MJPG (60, 30), NV12 (5-30).
  CHECK(RequestedFormat(formats, MakeRequest(640, 480), 30) == 0);
  CHECK(RequestedFormat(formats, MakeRequest(640, 480), 15) == 0);
  CHECK(RequestedFormat(formats, MakeRequest(640, 480), 60) == 2);
  CHECK(RequestedFormat(formats, MakeRequest(640, 480), 59.995) == 2);
  CHECK(RequestedFormat(formats, MakeRequest(640, 480), 20) == 4);
  // None supports it: the first.
  CHECK(RequestedFormat(formats, MakeRequest(640, 480), 120) == 0);
  // The rate only breaks ties within the size and encoding.
  CHECK(RequestedFormat(formats, MakeRequest(1280, 720, "yuy2"), 30) == 1);
}

static void ACommonEncodingMatchesEveryRawCodeForIt() {
  const std::vector<Format> formats = {
      MakeFormat(640, 480, "YUY2", {{30, 30}}),
      MakeFormat(640, 480, "YUYV", {{60, 60}}),
  };
  CHECK(RequestedFormat(formats, MakeRequest(640, 480, "yuy2"), 0) == 0);
  CHECK(RequestedFormat(formats, MakeRequest(640, 480, "yuy2"), 60) == 1);
  CHECK(RequestedFormat(formats, MakeRequest(640, 480, "nv12"), 0) == -1);
  const auto usb = UsbCamera();
  CHECK(RequestedFormat(usb, MakeRequest(640, 480, "mjpeg"), 0) == 2);
  CHECK(RequestedFormat(usb, MakeRequest(1280, 720, "mjpeg"), 0) == 3);
  CHECK(RequestedFormat(usb, MakeRequest(640, 480, "nv12"), 0) == 4);
  CHECK(RequestedFormat(usb, MakeRequest(1280, 720, "nv12"), 0) == -1);
  CHECK(RequestedFormat(usb, MakeRequest(640, 480, "uyvy"), 0) == -1);
}

static void ARawEncodingMatchesExactlyAndWinsOverTheCommonName() {
  const auto usb = UsbCamera();
  CHECK(RequestedFormat(usb, MakeRequest(640, 480, "", "MJPG"), 0) == 2);
  CHECK(RequestedFormat(usb, MakeRequest(640, 480, "nv12", "MJPG"), 0) == 2);
  CHECK(RequestedFormat(usb, MakeRequest(640, 480, "mjpeg", "YUYV"), 0) == 0);
  CHECK(RequestedFormat(usb, MakeRequest(640, 480, "", "JPEG"), 0) == -1);
  CHECK(RequestedFormat(usb, MakeRequest(640, 480, "", "yuyv"), 0) == -1);
}

static void RatesAsForMediaSettingsFps() {
  const Format single =
      MakeFormat(640, 480, "MJPG", {{60, 60}, {30, 30}, {25, 25}, {15, 15}});
  const Format range = MakeFormat(640, 480, "NV12", {{15, 30}});
  // Supported: as requested.
  CHECK(RunRate(single, 25) == 25);
  CHECK(RunRate(single, 60) == 60);
  CHECK(RunRate(range, 24) == 24);
  CHECK(RunRate(range, 15) == 15);
  // Not: the highest below.
  CHECK(RunRate(single, 50) == 30);
  CHECK(RunRate(single, 120) == 60);
  CHECK(RunRate(range, 60) == 30);
  // Below every rate: the lowest.
  CHECK(RunRate(single, 5) == 15);
  CHECK(RunRate(range, 1) == 15);
  // Within rounding of a rate: that rate.
  CHECK(RunRate(MakeFormat(1, 1, "X", {{29.97, 29.97}}), 29.97) == 29.97);
  CHECK(RunRate(MakeFormat(1, 1, "X", {{1, 29.97}}), 30) == 29.97);
  CHECK(RunRate(MakeFormat(1, 1, "X", {{29.995, 29.995}}), 30) == 29.995);
  // None asked: the highest.
  CHECK(RunRate(single, 0) == 60);
  CHECK(RunRate(range, 0) == 30);
  // No rates listed.
  CHECK(RunRate(MakeFormat(1, 1, "X", {}), 30) == 0);
  CHECK(RunRate(MakeFormat(1, 1, "X", {}), 0) == 0);
  CHECK(SupportsRate(single, 30));
  CHECK(SupportsRate(single, 30.005));
  CHECK(!SupportsRate(single, 31));
  CHECK(SupportsRate(range, 20));
  CHECK(!SupportsRate(range, 14));
}

// Windows lists one device media type per size, encoding and rate.
static void ModesAreGroupedIntoFormatsInTheirOrder() {
  const std::vector<Mode> modes = {
      {640, 480, "YUY2", 30}, {640, 480, "YUY2", 15}, {640, 480, "YUY2", 60},
      {320, 240, "YUY2", 30}, {160, 120, "NV12", 15}, {640, 480, "YUY2", 30},
      {160, 120, "NV12", 30}, {640, 480, "NV12", 30}, {160, 120, "YUY2", 0},
  };
  const auto formats = GroupModes(modes);
  CHECK(formats.size() == 5);
  if (formats.size() != 5) return;
  CHECK(formats[0].width == 640 && formats[0].height == 480);
  CHECK(formats[0].raw == "YUY2");
  CHECK(formats[0].rates.size() == 3);  // The repeated 30 once.
  if (formats[0].rates.size() == 3) {
    CHECK(formats[0].rates[0].min == 30 && formats[0].rates[0].max == 30);
    CHECK(formats[0].rates[1].min == 15 && formats[0].rates[1].max == 15);
    CHECK(formats[0].rates[2].min == 60 && formats[0].rates[2].max == 60);
  }
  CHECK(formats[1].width == 320 && formats[1].raw == "YUY2");
  CHECK(formats[2].width == 160 && formats[2].raw == "NV12");
  CHECK(formats[2].rates.size() == 2);
  CHECK(formats[3].width == 640 && formats[3].raw == "NV12");
  // A mode without a rate is listed, without rates.
  CHECK(formats[4].width == 160 && formats[4].raw == "YUY2");
  CHECK(formats[4].rates.empty());

  CHECK(FindFormat(formats, 160, 120, "NV12") == 2);
  CHECK(FindFormat(formats, 160, 120, "YUY2") == 4);
  CHECK(FindFormat(formats, 160, 120, "UYVY") == -1);

  // The device media type of a format at a rate.
  CHECK(FindMode(modes, formats[0], 15) == 1);
  CHECK(FindMode(modes, formats[0], 30) == 0);
  CHECK(FindMode(modes, formats[2], 30) == 6);
  CHECK(FindMode(modes, formats[2], 30.004) == 6);
  CHECK(FindMode(modes, formats[2], 60) == -1);
}

// The Windows fake camera's media types (windows/fake_camera_source.cpp),
// and the choices the end to end test makes on it.
static void TheFakeCamerasChoices() {
  std::vector<Mode> modes;
  for (uint32_t size : {640u, 320u}) {
    for (double fps : {30.0, 15.0, 60.0}) {
      modes.push_back({size, size * 3 / 4, "YUY2", fps});
    }
  }
  modes.push_back({160, 120, "YUY2", 15});
  modes.push_back({160, 120, "NV12", 15});
  modes.push_back({160, 120, "NV12", 30});
  const auto formats = GroupModes(modes);
  CHECK(formats.size() == 4);
  if (formats.size() != 4) return;
  // 160x120 at 30: only NV12 supports it.
  CHECK(RequestedFormat(formats, MakeRequest(160, 120), 30) == 3);
  // No rate, or one neither supports: the first, YUY2.
  CHECK(RequestedFormat(formats, MakeRequest(160, 120), 0) == 2);
  CHECK(RequestedFormat(formats, MakeRequest(160, 120), 60) == 2);
  CHECK(RunRate(formats[2], 60) == 15);
  // NV12 at 20: 15, the highest below.
  const int nv12 = RequestedFormat(formats, MakeRequest(160, 120, "nv12"), 20);
  CHECK(nv12 == 3);
  if (nv12 == 3) {
    CHECK(RunRate(formats[3], 20) == 15);
    CHECK(FindMode(modes, formats[3], 15) == 7);
  }
  // The raw code wins.
  CHECK(RequestedFormat(formats, MakeRequest(320, 240, "nv12", "YUY2"), 0) ==
        1);
  CHECK(RequestedFormat(formats, MakeRequest(320, 240, "nv12"), 0) == -1);
}

// The heights from the camera_platform_interface docs, by the Dart index.
static void PresetHeights() {
  CHECK(PresetMaxHeight(0) == 240);
  CHECK(PresetMaxHeight(1) == 480);
  CHECK(PresetMaxHeight(2) == 720);
  CHECK(PresetMaxHeight(3) == 1080);
  CHECK(PresetMaxHeight(4) == 2160);
  CHECK(PresetMaxHeight(5) == UINT32_MAX);
  CHECK(PresetMaxHeight(99) == UINT32_MAX);
  CHECK(PresetMaxHeight(-1) == UINT32_MAX);
}

static int Preset(const std::vector<SizeRate>& modes, int preset) {
  return PresetMode(modes, PresetMaxHeight(preset),
                    capture_format::kPresetMinRate);
}

// A 4K camera, in its own order: a slow 12 MP mode, a portrait mode, a 4:3
// mode between 1080p and 2160p, and 1080p twice (the second faster).
static std::vector<SizeRate> FourKCamera() {
  return {
      {3840, 2160, 30},  // 0
      {1920, 1080, 30},  // 1
      {1920, 1080, 60},  // 2
      {1280, 720, 30},   // 3
      {1080, 1920, 30},  // 4: portrait
      {1920, 1440, 30},  // 5
      {640, 480, 30},    // 6
      {4000, 3000, 10},  // 7: below 15 fps
      {320, 240, 30},    // 8
      {160, 120, 30},    // 9
  };
}

static void EveryPresetOnA4KCamera() {
  const std::vector<SizeRate> cam = FourKCamera();
  CHECK(Preset(cam, 0) == 8);  // low: 320x240
  CHECK(Preset(cam, 1) == 6);  // medium: 640x480
  CHECK(Preset(cam, 2) == 3);  // high: 1280x720
  CHECK(Preset(cam, 3) == 2);  // veryHigh: 1920x1080 at its 60 fps
  CHECK(Preset(cam, 4) == 0);  // ultraHigh: 3840x2160, taller than 1920x1440
  // max: 4000x3000 is below 15 fps, so 3840x2160.
  CHECK(Preset(cam, 5) == 0);
  CHECK(Preset(cam, 99) == 0);
}

static void TallerThenWider() {
  // The same height: the wider. 1440x1080 before 1920x1080 in the list.
  CHECK(Preset({{1440, 1080, 30}, {1920, 1080, 30}}, 3) == 1);
  // Taller beats wider: 1920x1440 over 2560x1080 for max.
  CHECK(Preset({{2560, 1080, 30}, {1920, 1440, 30}}, 5) == 1);
}

static void TheFirstAmongEqualModes() {
  CHECK(Preset({{1280, 720, 30}, {1280, 720, 30}}, 2) == 0);
  // The same size: the highest rate, wherever it is.
  CHECK(Preset({{1280, 720, 15}, {1280, 720, 30}, {1280, 720, 30}}, 2) == 1);
}

static void FallBacksWhenNothingFits() {
  // Only slow modes within the height: the biggest of them.
  CHECK(Preset({{4000, 3000, 10}, {2000, 1500, 5}}, 5) == 0);
  CHECK(Preset({{640, 480, 30}, {320, 240, 10}}, 0) == 1);
  // Nothing within the height: the smallest.
  CHECK(Preset({{1280, 720, 30}, {640, 480, 30}, {1920, 1080, 30}}, 0) == 1);
  // The smallest is the shortest, then the narrowest.
  CHECK(Preset({{720, 480, 30}, {640, 480, 30}}, 0) == 1);
  // Unknown rates (0) still count, at the second step.
  CHECK(Preset({{1280, 720, 0}}, 2) == 0);
  CHECK(Preset({}, 5) == -1);
}

static void OnlyLandscapeModesCount() {
  // max would otherwise pick the taller portrait or square mode.
  CHECK(Preset({{1280, 720, 30}, {720, 1280, 30}}, 5) == 0);
  CHECK(Preset({{1440, 1440, 30}, {1280, 720, 30}}, 5) == 1);
  // Even when nothing landscape fits: the smallest landscape mode.
  CHECK(Preset({{1280, 720, 30}, {240, 320, 30}}, 0) == 0);
  // A camera with no landscape modes: all of them count.
  CHECK(Preset({{1080, 1920, 30}, {720, 1280, 30}}, 5) == 0);
  CHECK(Preset({{1080, 1920, 30}, {720, 1280, 30}}, 3) == 1);
  CHECK(Preset({{1080, 1920, 30}, {1440, 1440, 30}}, 0) == 1);
}

int main() {
  CommonEncodingNames();
  FourCharacterCodes();
  OnlyTheExactSizeMatches();
  TiesGoToTheFirstThatSupportsTheRateElseTheFirst();
  ACommonEncodingMatchesEveryRawCodeForIt();
  ARawEncodingMatchesExactlyAndWinsOverTheCommonName();
  RatesAsForMediaSettingsFps();
  ModesAreGroupedIntoFormatsInTheirOrder();
  TheFakeCamerasChoices();
  PresetHeights();
  EveryPresetOnA4KCamera();
  TallerThenWider();
  TheFirstAmongEqualModes();
  FallBacksWhenNothingFits();
  OnlyLandscapeModesCount();
  return FinishTests("capture_format_chooser_test");
}
