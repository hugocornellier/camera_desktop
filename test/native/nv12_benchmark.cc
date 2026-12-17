// Times the yuv420 (NV12) stream conversion at common frame sizes. Build
// optimized with either platform's header, e.g. from the repo root:
//   c++ -std=c++17 -O2 -Ilinux test/native/nv12_benchmark.cc -o nv12_bench
//   cl /std:c++17 /O2 /EHsc /Iwindows test\native\nv12_benchmark.cc
// CI runs it in the native test jobs and prints the time per frame.

#include "pixel_utils.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>

int main() {
  const int sizes[][2] = {{640, 480}, {1280, 720}, {1920, 1080}};
  for (const auto& s : sizes) {
    const int w = s[0], h = s[1];
    std::vector<uint8_t> src(static_cast<size_t>(w) * static_cast<size_t>(h) *
                             4);
    for (size_t i = 0; i < src.size(); ++i) {
      src[i] = static_cast<uint8_t>((i * 2654435761u) >> 13);
    }
    std::vector<uint8_t> dst(pixel_utils::Nv12FrameSize(w, h));
    const size_t y_size = static_cast<size_t>(w) * static_cast<size_t>(h);
    for (bool full : {false, true}) {
      const int frames = 60;
      std::vector<double> ms;
      for (int i = 0; i < frames; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        pixel_utils::ConvertToNv12<2, 1, 0>(
            dst.data(), w, dst.data() + y_size, pixel_utils::Nv12ChromaStride(w),
            src.data(), w * 4, w, h, full);
        const auto t1 = std::chrono::steady_clock::now();
        ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
      }
      std::sort(ms.begin(), ms.end());
      unsigned checksum = 0;
      for (uint8_t b : dst) checksum = checksum * 31u + b;
      std::printf(
          "nv12 benchmark %dx%d %s range: median %.2f ms, max %.2f ms per "
          "frame (%.1f%% of a 30 fps frame interval) [checksum %08x]\n",
          w, h, full ? "full" : "video", ms[ms.size() / 2], ms.back(),
          ms[ms.size() / 2] / (1000.0 / 30.0) * 100.0, checksum);
    }
  }
  return 0;
}
