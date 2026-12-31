// TEST ONLY. See fake_camera_source.h. Modelled on the SimpleMediaSource /
// SimpleMediaStream pair in Microsoft's Windows-Camera VirtualCamera sample.

#ifdef CAMERA_DESKTOP_FAKE_CAMERA

#include "fake_camera_source.h"

#include <mfapi.h>
#include <mferror.h>
#include <objidl.h>
#include <strmif.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ks_control.h"
#include "logging.h"

using Microsoft::WRL::ChainInterfaces;
using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;

namespace {

// KS pin category of a capture pin (PINNAME_VIDEO_CAPTURE == PINNAME_CAPTURE),
// as a plain GUID value.
constexpr GUID kPinCategoryCapture = {
    0xfb6c4281, 0x0353, 0x11d1, {0x90, 0x5f, 0x00, 0x00, 0xc0, 0xcc, 0x16, 0xba}};

// Frame sizes and rates the fake camera offers, every rate at every size, in
// this (deliberately unsorted) order. The first is its default media type.
// The stream is paced at the rate of the media type the app selects, so an
// end to end test can measure MediaSettings.fps.
constexpr UINT32 kSizes[][2] = {{640, 480}, {320, 240}};
constexpr UINT32 kRates[] = {30, 15, 60};

// Then 160x120 in YUY2 at 15 and in NV12 at 15 and 30, for the capture
// format end to end test (CameraDesktopSettings.captureFormat): two
// encodings of one size, where only the second reaches 30 fps. Presets never
// select them, since bigger sizes come first.
enum class Encoding { kYuy2, kNv12, kMjpg };
struct ExtraType {
  Encoding encoding;
  UINT32 width;
  UINT32 height;
  UINT32 fps;
};
constexpr ExtraType kExtraTypes[] = {{Encoding::kYuy2, 160, 120, 15},
                                     {Encoding::kNv12, 160, 120, 15},
                                     {Encoding::kNv12, 160, 120, 30}};

// Then, only when CAMERA_DESKTOP_FAKE_CAMERA_LARGE_SIZES=1, NV12 sizes up to
// 12 MP, unsorted, for the resolution preset end to end test
// (example/integration_test/preset_size_test.dart): every preset then has a
// size of its own. 5000x4000 runs below 15 fps, so max skips it for
// 4000x3000. Off by default, so the other tests see the formats above only.
constexpr ExtraType kLargeTypes[] = {
    {Encoding::kNv12, 1920, 1080, 30}, {Encoding::kNv12, 5000, 4000, 5},
    {Encoding::kNv12, 3840, 2160, 15}, {Encoding::kNv12, 1280, 720, 30},
    {Encoding::kNv12, 4000, 3000, 15}};

// Then, only when CAMERA_DESKTOP_FAKE_CAMERA_MJPG=1, the 640x480 sizes again
// in MJPG, as most USB webcams offer their larger sizes, for the mirror end
// to end test (example/integration_test/mirror_pattern_test.dart): the
// capture engine must decode them before the mirror effect.
constexpr ExtraType kMjpgTypes[] = {{Encoding::kMjpg, 640, 480, 30},
                                    {Encoding::kMjpg, 640, 480, 15}};

bool EnvIsOne(const wchar_t* name) {
  wchar_t value[8] = {};
  const DWORD n = GetEnvironmentVariableW(name, value, 8);
  return n == 1 && value[0] == L'1';
}

bool LargeSizesEnabled() {
  return EnvIsOne(L"CAMERA_DESKTOP_FAKE_CAMERA_LARGE_SIZES");
}

bool MjpgEnabled() { return EnvIsOne(L"CAMERA_DESKTOP_FAKE_CAMERA_MJPG"); }

// CAMERA_DESKTOP_FAKE_CAMERA_PATTERN=split: the left half of each frame is
// red and the right half blue, as the camera sees it, so a test can tell a
// mirrored frame from an unmirrored one. Otherwise frames are solid red.
bool SplitPatternEnabled() {
  wchar_t value[16] = {};
  const DWORD n = GetEnvironmentVariableW(
      L"CAMERA_DESKTOP_FAKE_CAMERA_PATTERN", value, 16);
  return n == 5 && std::wstring(value, n) == L"split";
}

// Pure red (R=255, G=0, B=0) in BT.601 limited-range YCbCr, the way a typical
// webcam delivers YUY2.
constexpr BYTE kRedY = 81;
constexpr BYTE kRedU = 90;
constexpr BYTE kRedV = 240;
// Pure blue (R=0, G=0, B=255), likewise.
constexpr BYTE kBlueY = 41;
constexpr BYTE kBlueU = 240;
constexpr BYTE kBlueV = 110;

#define RETURN_IF_FAILED(expr)                                       \
  {                                                                  \
    const HRESULT hr_ = (expr);                                      \
    if (FAILED(hr_)) {                                               \
      DebugLog(std::string("FakeCamera: ") + #expr + " failed " +    \
               HrToString(hr_));                                     \
      return hr_;                                                    \
    }                                                                \
  }

// Bytes of one uncompressed frame: YUY2 packs 2 bytes a pixel, NV12 is a
// full-size Y plane then a half-height plane of interleaved U and V.
UINT32 FrameBytes(bool nv12, UINT32 width, UINT32 height) {
  return nv12 ? width * height * 3 / 2 : width * height * 2;
}

const char* EncodingName(Encoding encoding) {
  switch (encoding) {
    case Encoding::kNv12:
      return "NV12";
    case Encoding::kMjpg:
      return "MJPG";
    case Encoding::kYuy2:
      break;
  }
  return "YUY2";
}

// Whether the pixel at column |x| of a |width| wide frame is blue (the right
// half of the split pattern) rather than red.
bool IsBlue(bool split, UINT32 x, UINT32 width) {
  return split && x >= width / 2;
}

// One JPEG picture of the current pattern at |width| x |height|, encoded with
// WIC, which every MJPG frame then carries.
HRESULT EncodeJpeg(bool split, UINT32 width, UINT32 height,
                   std::vector<BYTE>* out) {
  std::vector<BYTE> bgr(static_cast<size_t>(width) * height * 3);
  for (UINT32 y = 0; y < height; ++y) {
    for (UINT32 x = 0; x < width; ++x) {
      BYTE* p = &bgr[(static_cast<size_t>(y) * width + x) * 3];
      const bool blue = IsBlue(split, x, width);
      p[0] = blue ? 255 : 0;  // B
      p[1] = 0;               // G
      p[2] = blue ? 0 : 255;  // R
    }
  }
  // Start runs on a Media Foundation thread; make sure it has COM.
  const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  struct ComScope {
    bool owned;
    ~ComScope() {
      if (owned) CoUninitialize();
    }
  } com_scope{SUCCEEDED(com)};
  ComPtr<IWICImagingFactory> wic;
  RETURN_IF_FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                    CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)));
  ComPtr<IStream> memory;
  RETURN_IF_FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &memory));
  ComPtr<IWICBitmapEncoder> encoder;
  RETURN_IF_FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr,
                                      &encoder));
  RETURN_IF_FAILED(encoder->Initialize(memory.Get(), WICBitmapEncoderNoCache));
  ComPtr<IWICBitmapFrameEncode> frame;
  RETURN_IF_FAILED(encoder->CreateNewFrame(&frame, nullptr));
  RETURN_IF_FAILED(frame->Initialize(nullptr));
  RETURN_IF_FAILED(frame->SetSize(width, height));
  WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
  RETURN_IF_FAILED(frame->SetPixelFormat(&format));
  if (format != GUID_WICPixelFormat24bppBGR) return E_UNEXPECTED;
  RETURN_IF_FAILED(frame->WritePixels(height, width * 3,
                                      static_cast<UINT>(bgr.size()),
                                      bgr.data()));
  RETURN_IF_FAILED(frame->Commit());
  RETURN_IF_FAILED(encoder->Commit());
  STATSTG stat = {};
  RETURN_IF_FAILED(memory->Stat(&stat, STATFLAG_NONAME));
  out->resize(static_cast<size_t>(stat.cbSize.QuadPart));
  LARGE_INTEGER zero = {};
  RETURN_IF_FAILED(memory->Seek(zero, STREAM_SEEK_SET, nullptr));
  ULONG read = 0;
  RETURN_IF_FAILED(
      memory->Read(out->data(), static_cast<ULONG>(out->size()), &read));
  out->resize(read);
  return out->empty() ? E_FAIL : S_OK;
}

HRESULT MakeType(Encoding encoding, UINT32 width, UINT32 height, UINT32 fps,
                 IMFMediaType** out) {
  const bool nv12 = encoding == Encoding::kNv12;
  const bool mjpg = encoding == Encoding::kMjpg;
  ComPtr<IMFMediaType> type;
  RETURN_IF_FAILED(MFCreateMediaType(&type));
  RETURN_IF_FAILED(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
  RETURN_IF_FAILED(type->SetGUID(
      MF_MT_SUBTYPE, mjpg   ? MFVideoFormat_MJPG
                     : nv12 ? MFVideoFormat_NV12
                            : MFVideoFormat_YUY2));
  RETURN_IF_FAILED(
      type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
  RETURN_IF_FAILED(type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE));
  if (!mjpg) {
    RETURN_IF_FAILED(type->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE));
    RETURN_IF_FAILED(
        type->SetUINT32(MF_MT_SAMPLE_SIZE, FrameBytes(nv12, width, height)));
    RETURN_IF_FAILED(
        type->SetUINT32(MF_MT_DEFAULT_STRIDE, nv12 ? width : width * 2));
  }
  RETURN_IF_FAILED(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, width,
                                      height));
  RETURN_IF_FAILED(MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, fps, 1));
  RETURN_IF_FAILED(
      MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
  *out = type.Detach();
  return S_OK;
}

PROPVARIANT SystemTimeVariant() {
  PROPVARIANT value;
  PropVariantInit(&value);
  value.vt = VT_I8;
  value.hVal.QuadPart = MFGetSystemTime();
  return value;
}

HRESULT SetCameraStreamAttributes(IMFAttributes* attrs) {
  RETURN_IF_FAILED(
      attrs->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, kPinCategoryCapture));
  RETURN_IF_FAILED(attrs->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0));
  return S_OK;
}

// ---------------------------------------------------------------------------
// Stream
// ---------------------------------------------------------------------------

class FakeCameraStream
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
                          ChainInterfaces<IMFMediaStream2, IMFMediaStream,
                                          IMFMediaEventGenerator>> {
 public:
  HRESULT Init(IMFMediaSource* parent, IMFStreamDescriptor* descriptor) {
    std::lock_guard<std::mutex> lk(mu_);
    parent_ = parent;
    descriptor_ = descriptor;
    RETURN_IF_FAILED(MFCreateEventQueue(&queue_));
    return S_OK;
  }

  // IMFMediaEventGenerator
  STDMETHODIMP BeginGetEvent(IMFAsyncCallback* callback,
                             IUnknown* state) override {
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return queue_->BeginGetEvent(callback, state);
  }
  STDMETHODIMP EndGetEvent(IMFAsyncResult* result,
                           IMFMediaEvent** event) override {
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return queue_->EndGetEvent(result, event);
  }
  STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** event) override {
    // May block, so do not hold the lock while waiting.
    ComPtr<IMFMediaEventQueue> queue;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (shutdown_) return MF_E_SHUTDOWN;
      queue = queue_;
    }
    return queue->GetEvent(flags, event);
  }
  STDMETHODIMP QueueEvent(MediaEventType type, REFGUID extended_type,
                          HRESULT status, const PROPVARIANT* event_value) override {
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return queue_->QueueEventParamVar(type, extended_type, status, event_value);
  }

  // IMFMediaStream
  STDMETHODIMP GetMediaSource(IMFMediaSource** source) override {
    if (!source) return E_POINTER;
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return parent_.CopyTo(source);
  }
  STDMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** descriptor) override {
    if (!descriptor) return E_POINTER;
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return descriptor_.CopyTo(descriptor);
  }
  STDMETHODIMP RequestSample(IUnknown* token) override {
    UINT32 width = 0, height = 0;
    Encoding encoding = Encoding::kYuy2;
    LONGLONG duration = 0;
    std::chrono::steady_clock::duration wait{};
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (shutdown_) return MF_E_SHUTDOWN;
      if (state_ != MF_STREAM_STATE_RUNNING) return MF_E_INVALIDREQUEST;
      width = width_;
      height = height_;
      encoding = encoding_;
      // Pace delivery like a live camera at the selected rate. Frames are
      // due on a fixed schedule from the start, so an occasional late
      // request does not lower the average rate.
      const auto now = std::chrono::steady_clock::now();
      if (next_frame_ > now) wait = next_frame_ - now;
      next_frame_ += frame_interval_;
      if (next_frame_ < now - frame_interval_) next_frame_ = now;
      duration = frame_duration_100ns_;
    }
    if (wait.count() > 0) std::this_thread::sleep_for(wait);

    const bool split = split_;
    const DWORD size = encoding == Encoding::kMjpg
                           ? static_cast<DWORD>(jpeg_.size())
                           : FrameBytes(encoding == Encoding::kNv12, width,
                                        height);
    if (size == 0) return MF_E_INVALIDREQUEST;
    ComPtr<IMFMediaBuffer> buffer;
    RETURN_IF_FAILED(MFCreateMemoryBuffer(size, &buffer));
    BYTE* data = nullptr;
    RETURN_IF_FAILED(buffer->Lock(&data, nullptr, nullptr));
    if (encoding == Encoding::kMjpg) {
      std::memcpy(data, jpeg_.data(), size);
    } else if (encoding == Encoding::kNv12) {
      for (UINT32 y = 0; y < height; ++y) {
        BYTE* row = data + static_cast<size_t>(y) * width;
        for (UINT32 x = 0; x < width; ++x) {
          row[x] = IsBlue(split, x, width) ? kBlueY : kRedY;
        }
      }
      BYTE* chroma = data + static_cast<size_t>(width) * height;
      for (UINT32 y = 0; y < height / 2; ++y) {
        BYTE* row = chroma + static_cast<size_t>(y) * width;
        for (UINT32 x = 0; x + 1 < width; x += 2) {  // U V
          const bool blue = IsBlue(split, x, width);
          row[x + 0] = blue ? kBlueU : kRedU;
          row[x + 1] = blue ? kBlueV : kRedV;
        }
      }
    } else {
      for (UINT32 y = 0; y < height; ++y) {
        BYTE* row = data + static_cast<size_t>(y) * width * 2;
        for (UINT32 x = 0; x + 1 < width; x += 2) {  // Y0 U Y1 V
          const bool blue = IsBlue(split, x, width);
          BYTE* p = row + x * 2;
          p[0] = blue ? kBlueY : kRedY;
          p[1] = blue ? kBlueU : kRedU;
          p[2] = blue ? kBlueY : kRedY;
          p[3] = blue ? kBlueV : kRedV;
        }
      }
    }
    buffer->Unlock();
    RETURN_IF_FAILED(buffer->SetCurrentLength(size));

    ComPtr<IMFSample> sample;
    RETURN_IF_FAILED(MFCreateSample(&sample));
    RETURN_IF_FAILED(sample->AddBuffer(buffer.Get()));
    RETURN_IF_FAILED(sample->SetSampleTime(MFGetSystemTime()));
    RETURN_IF_FAILED(sample->SetSampleDuration(duration));
    if (token) {
      RETURN_IF_FAILED(sample->SetUnknown(MFSampleExtension_Token, token));
    }

    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    if (++frames_ == 1) {
      DebugLog("FakeCamera: first sample delivered (" + std::to_string(width) +
               "x" + std::to_string(height) + " " + EncodingName(encoding) +
               (split ? ", split pattern)" : ")"));
    }
    return queue_->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK,
                                      sample.Get());
  }

  // IMFMediaStream2
  STDMETHODIMP SetStreamState(MF_STREAM_STATE state) override {
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    state_ = state;
    return S_OK;
  }
  STDMETHODIMP GetStreamState(MF_STREAM_STATE* state) override {
    if (!state) return E_POINTER;
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    *state = state_;
    return S_OK;
  }

  // Called by the source.
  HRESULT Start(IMFMediaType* type) {
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    RETURN_IF_FAILED(MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &width_,
                                        &height_));
    GUID subtype = GUID_NULL;
    RETURN_IF_FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype));
    encoding_ = subtype == MFVideoFormat_NV12   ? Encoding::kNv12
                : subtype == MFVideoFormat_MJPG ? Encoding::kMjpg
                                                : Encoding::kYuy2;
    split_ = SplitPatternEnabled();
    jpeg_.clear();
    if (encoding_ == Encoding::kMjpg) {
      RETURN_IF_FAILED(EncodeJpeg(split_, width_, height_, &jpeg_));
    }
    UINT32 num = 0, den = 0;
    RETURN_IF_FAILED(MFGetAttributeRatio(type, MF_MT_FRAME_RATE, &num, &den));
    if (num == 0 || den == 0) return MF_E_INVALIDMEDIATYPE;
    frame_duration_100ns_ = 10000000LL * den / num;
    frame_interval_ = std::chrono::duration_cast<
        std::chrono::steady_clock::duration>(
        std::chrono::nanoseconds(1000000000LL * den / num));
    state_ = MF_STREAM_STATE_RUNNING;
    next_frame_ = std::chrono::steady_clock::now();
    DebugLog("FakeCamera: stream started " + std::to_string(width_) + "x" +
             std::to_string(height_) + " " + EncodingName(encoding_) +
             " at " +
             std::to_string(num) + "/" +
             std::to_string(den) + " fps");
    return queue_->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK,
                                      nullptr);
  }

  HRESULT Stop(bool send_event) {
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    state_ = MF_STREAM_STATE_STOPPED;
    if (!send_event) return S_OK;
    return queue_->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK,
                                      nullptr);
  }

  void Shutdown() {
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return;
    shutdown_ = true;
    state_ = MF_STREAM_STATE_STOPPED;
    if (queue_) queue_->Shutdown();
    parent_.Reset();  // Breaks the source <-> stream reference cycle.
  }

 private:
  std::mutex mu_;
  ComPtr<IMFMediaEventQueue> queue_;
  ComPtr<IMFMediaSource> parent_;
  ComPtr<IMFStreamDescriptor> descriptor_;
  MF_STREAM_STATE state_ = MF_STREAM_STATE_STOPPED;
  UINT32 width_ = 0;
  UINT32 height_ = 0;
  Encoding encoding_ = Encoding::kYuy2;
  bool split_ = false;
  std::vector<BYTE> jpeg_;  // The MJPG frame, encoded once in Start.
  std::chrono::steady_clock::time_point next_frame_{};
  std::chrono::steady_clock::duration frame_interval_{};
  LONGLONG frame_duration_100ns_ = 0;
  int frames_ = 0;
  bool shutdown_ = false;
};

// ---------------------------------------------------------------------------
// Source
// ---------------------------------------------------------------------------

// The fake camera's auto exposure priority
// (KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY). 1, like most webcams,
// until fixedFrameRate turns it off. Kept for the process, as a real camera
// keeps its controls after the app closes it, so a test can see that dispose
// set it back.
std::atomic<LONG> g_auto_exposure_priority{1};

// Appends |text| to the file named by the environment variable |name|, if
// set, so a test can check what the plugin set (the app's stderr doesn't reach
// `flutter test`).
void Record(const wchar_t* name, const std::string& text) {
  wchar_t path[MAX_PATH] = {};
  DWORD n = GetEnvironmentVariableW(name, path, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return;
  HANDLE file = CreateFileW(path, FILE_APPEND_DATA,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;
  const std::string line = text + "\n";
  DWORD written = 0;
  WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written,
            nullptr);
  CloseHandle(file);
}

// The fake camera's IAMCameraControl and IAMVideoProcAmp, with the ranges of a
// common UVC webcam. Kept for the process, like the auto exposure priority.
struct FakeControl {
  const char* name;
  bool is_camera_control;
  long property;
  long minimum, maximum, step, default_value, caps;
  long value, flags;
};
constexpr long kAutoFlag = CameraControl_Flags_Auto;      // Also VideoProcAmp's.
constexpr long kManualFlag = CameraControl_Flags_Manual;  // Likewise.
std::mutex g_controls_mutex;
FakeControl g_controls[] = {
    {"exposure", true, CameraControl_Exposure, -11, -2, 1, -5,
     kAutoFlag | kManualFlag, -6, kAutoFlag},
    {"gain", false, VideoProcAmp_Gain, 0, 255, 1, 0, kManualFlag, 64,
     kManualFlag},
    {"brightness", false, VideoProcAmp_Brightness, -64, 64, 1, 0, kManualFlag,
     3, kManualFlag},
    {"sharpness", false, VideoProcAmp_Sharpness, 0, 100, 25, 50, kManualFlag,
     75, kManualFlag},
    {"backlight", false, VideoProcAmp_BacklightCompensation, 0, 1, 1, 0,
     kManualFlag, 1, kManualFlag},
    {"white balance", false, VideoProcAmp_WhiteBalance, 2800, 6500, 10, 4600,
     kAutoFlag | kManualFlag, 5000, kAutoFlag},
};

FakeControl* FindControl(bool is_camera_control, long property) {
  for (FakeControl& control : g_controls) {
    if (control.is_camera_control == is_camera_control &&
        control.property == property) {
      return &control;
    }
  }
  return nullptr;
}

HRESULT GetControlRange(bool is_camera_control, long property, long* minimum,
                        long* maximum, long* step, long* default_value,
                        long* caps) {
  if (!minimum || !maximum || !step || !default_value || !caps) {
    return E_POINTER;
  }
  std::lock_guard<std::mutex> lk(g_controls_mutex);
  const FakeControl* control = FindControl(is_camera_control, property);
  if (!control) return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
  *minimum = control->minimum;
  *maximum = control->maximum;
  *step = control->step;
  *default_value = control->default_value;
  *caps = control->caps;
  return S_OK;
}

HRESULT GetControl(bool is_camera_control, long property, long* value,
                   long* flags) {
  if (!value || !flags) return E_POINTER;
  std::lock_guard<std::mutex> lk(g_controls_mutex);
  const FakeControl* control = FindControl(is_camera_control, property);
  if (!control) return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
  *value = control->value;
  *flags = control->flags;
  return S_OK;
}

// Records "NAME VALUE" or "NAME auto" in the file named by
// CAMERA_DESKTOP_FAKE_CAMERA_CONTROLS_LOG.
HRESULT SetControl(bool is_camera_control, long property, long value,
                   long flags) {
  std::lock_guard<std::mutex> lk(g_controls_mutex);
  FakeControl* control = FindControl(is_camera_control, property);
  if (!control) return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
  if (value < control->minimum || value > control->maximum ||
      (value - control->minimum) % control->step != 0 ||
      (flags != kAutoFlag && flags != kManualFlag) ||
      (flags & control->caps) == 0) {
    return E_INVALIDARG;
  }
  control->flags = flags;
  // The camera chooses the value itself in the automatic mode.
  if (flags == kManualFlag) control->value = value;
  const std::string text =
      std::string(control->name) + " " +
      (flags == kAutoFlag ? "auto" : std::to_string(value));
  DebugLog("FakeCamera: " + text);
  Record(L"CAMERA_DESKTOP_FAKE_CAMERA_CONTROLS_LOG", text);
  return S_OK;
}

// IAMCameraControl or IAMVideoProcAmp of a source. Objects of their own, as
// one class can't tell the two apart: they have the same methods.
template <typename Interface, bool kIsCameraControl>
class FakeControls : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
                                         Interface> {
 public:
  explicit FakeControls(IMFMediaSource* source) : source_(source) {}

  STDMETHODIMP GetRange(long property, long* minimum, long* maximum,
                        long* step, long* default_value,
                        long* caps) override {
    RETURN_IF_FAILED(CheckOpen());
    return GetControlRange(kIsCameraControl, property, minimum, maximum, step,
                           default_value, caps);
  }
  STDMETHODIMP Set(long property, long setting, long flags) override {
    RETURN_IF_FAILED(CheckOpen());
    return SetControl(kIsCameraControl, property, setting, flags);
  }
  STDMETHODIMP Get(long property, long* setting, long* flags) override {
    RETURN_IF_FAILED(CheckOpen());
    return GetControl(kIsCameraControl, property, setting, flags);
  }

 private:
  // MF_E_SHUTDOWN once the source is shut down.
  HRESULT CheckOpen() {
    DWORD characteristics = 0;
    return source_->GetCharacteristics(&characteristics);
  }

  ComPtr<IMFMediaSource> source_;
};

class FakeCameraSource
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
                          ChainInterfaces<IMFMediaSourceEx, IMFMediaSource,
                                          IMFMediaEventGenerator>,
                          IKsControl> {
 public:
  // Adds IAMCameraControl and IAMVideoProcAmp.
  STDMETHODIMP QueryInterface(REFIID riid, void** object) override {
    if (object && IsEqualIID(riid, __uuidof(IAMCameraControl))) {
      return Make<FakeControls<IAMCameraControl, true>>(this).CopyTo(
          reinterpret_cast<IAMCameraControl**>(object));
    }
    if (object && IsEqualIID(riid, __uuidof(IAMVideoProcAmp))) {
      return Make<FakeControls<IAMVideoProcAmp, false>>(this).CopyTo(
          reinterpret_cast<IAMVideoProcAmp**>(object));
    }
    return RuntimeClass::QueryInterface(riid, object);
  }

  HRESULT Init() {
    std::lock_guard<std::mutex> lk(mu_);
    RETURN_IF_FAILED(MFCreateEventQueue(&queue_));

    std::vector<ExtraType> listed;
    for (const auto& size : kSizes) {
      for (UINT32 rate : kRates) {
        listed.push_back({Encoding::kYuy2, size[0], size[1], rate});
      }
    }
    for (const ExtraType& extra : kExtraTypes) listed.push_back(extra);
    if (LargeSizesEnabled()) {
      for (const ExtraType& large : kLargeTypes) listed.push_back(large);
    }
    if (MjpgEnabled()) {
      for (const ExtraType& mjpg : kMjpgTypes) listed.push_back(mjpg);
    }
    std::vector<IMFMediaType*> types(listed.size(), nullptr);
    HRESULT hr = S_OK;
    for (size_t i = 0; i < listed.size() && SUCCEEDED(hr); ++i) {
      const ExtraType& t = listed[i];
      hr = MakeType(t.encoding, t.width, t.height, t.fps, &types[i]);
    }
    ComPtr<IMFStreamDescriptor> descriptor;
    if (SUCCEEDED(hr)) {
      hr = MFCreateStreamDescriptor(0, static_cast<DWORD>(types.size()),
                                    types.data(), &descriptor);
    }
    ComPtr<IMFMediaTypeHandler> handler;
    if (SUCCEEDED(hr)) hr = descriptor->GetMediaTypeHandler(&handler);
    if (SUCCEEDED(hr)) hr = handler->SetCurrentMediaType(types[0]);
    for (IMFMediaType* t : types) {
      if (t) t->Release();
    }
    RETURN_IF_FAILED(hr);
    RETURN_IF_FAILED(SetCameraStreamAttributes(descriptor.Get()));

    RETURN_IF_FAILED(MFCreateAttributes(&stream_attrs_, 2));
    RETURN_IF_FAILED(SetCameraStreamAttributes(stream_attrs_.Get()));
    RETURN_IF_FAILED(MFCreateAttributes(&source_attrs_, 1));
    RETURN_IF_FAILED(
        source_attrs_->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                               MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID));

    IMFStreamDescriptor* descriptors[1] = {descriptor.Get()};
    RETURN_IF_FAILED(
        MFCreatePresentationDescriptor(1, descriptors, &presentation_));
    RETURN_IF_FAILED(presentation_->SelectStream(0));

    stream_ = Make<FakeCameraStream>();
    if (!stream_) return E_OUTOFMEMORY;
    RETURN_IF_FAILED(stream_->Init(this, descriptor.Get()));
    DebugLog("FakeCamera: source created");
    return S_OK;
  }

  // IMFMediaEventGenerator
  STDMETHODIMP BeginGetEvent(IMFAsyncCallback* callback,
                             IUnknown* state) override {
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return queue_->BeginGetEvent(callback, state);
  }
  STDMETHODIMP EndGetEvent(IMFAsyncResult* result,
                           IMFMediaEvent** event) override {
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return queue_->EndGetEvent(result, event);
  }
  STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** event) override {
    ComPtr<IMFMediaEventQueue> queue;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (shutdown_) return MF_E_SHUTDOWN;
      queue = queue_;
    }
    return queue->GetEvent(flags, event);
  }
  STDMETHODIMP QueueEvent(MediaEventType type, REFGUID extended_type,
                          HRESULT status, const PROPVARIANT* event_value) override {
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return queue_->QueueEventParamVar(type, extended_type, status, event_value);
  }

  // IMFMediaSource
  STDMETHODIMP CreatePresentationDescriptor(
      IMFPresentationDescriptor** out) override {
    if (!out) return E_POINTER;
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return presentation_->Clone(out);
  }
  STDMETHODIMP GetCharacteristics(DWORD* characteristics) override {
    if (!characteristics) return E_POINTER;
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    *characteristics = MFMEDIASOURCE_IS_LIVE;
    return S_OK;
  }
  STDMETHODIMP Pause() override { return MF_E_INVALID_STATE_TRANSITION; }
  STDMETHODIMP Start(IMFPresentationDescriptor* presentation,
                     const GUID* time_format,
                     const PROPVARIANT* start_position) override {
    if (!presentation || !start_position) return E_INVALIDARG;
    if (time_format && *time_format != GUID_NULL) {
      return MF_E_UNSUPPORTED_TIME_FORMAT;
    }
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;

    BOOL selected = FALSE;
    ComPtr<IMFStreamDescriptor> descriptor;
    RETURN_IF_FAILED(
        presentation->GetStreamDescriptorByIndex(0, &selected, &descriptor));
    if (selected) {
      ComPtr<IMFMediaTypeHandler> handler;
      ComPtr<IMFMediaType> type;
      RETURN_IF_FAILED(descriptor->GetMediaTypeHandler(&handler));
      RETURN_IF_FAILED(handler->GetCurrentMediaType(&type));
      RETURN_IF_FAILED(presentation_->SelectStream(0));
      RETURN_IF_FAILED(queue_->QueueEventParamUnk(
          started_once_ ? MEUpdatedStream : MENewStream, GUID_NULL, S_OK,
          static_cast<IMFMediaStream*>(stream_.Get())));
      RETURN_IF_FAILED(stream_->Start(type.Get()));
      started_once_ = true;
    } else {
      RETURN_IF_FAILED(stream_->Stop(false));
    }

    const PROPVARIANT start_time = SystemTimeVariant();
    return queue_->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK,
                                      &start_time);
  }
  STDMETHODIMP Stop() override {
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    RETURN_IF_FAILED(stream_->Stop(true));
    const PROPVARIANT stop_time = SystemTimeVariant();
    return queue_->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK,
                                      &stop_time);
  }
  STDMETHODIMP Shutdown() override {
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    shutdown_ = true;
    if (stream_) stream_->Shutdown();
    if (queue_) queue_->Shutdown();
    DebugLog("FakeCamera: source shut down");
    return S_OK;
  }

  // IMFMediaSourceEx
  STDMETHODIMP GetSourceAttributes(IMFAttributes** attributes) override {
    if (!attributes) return E_POINTER;
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return source_attrs_.CopyTo(attributes);
  }
  STDMETHODIMP GetStreamAttributes(DWORD stream_id,
                                   IMFAttributes** attributes) override {
    if (!attributes) return E_POINTER;
    std::lock_guard<std::mutex> lk(mu_);
    if (shutdown_) return MF_E_SHUTDOWN;
    if (stream_id != 0) return MF_E_INVALIDSTREAMNUMBER;
    return stream_attrs_.CopyTo(attributes);
  }
  STDMETHODIMP SetD3DManager(IUnknown*) override {
    // Frames are produced in system memory; no D3D manager needed.
    return S_OK;
  }

  // IKsControl: only the auto exposure priority camera control, as a UVC
  // webcam's driver offers it. Every other property set is unknown.
  STDMETHODIMP KsProperty(PKSPROPERTY property, ULONG property_length,
                          LPVOID data, ULONG data_length,
                          ULONG* bytes_returned) override {
    if (!property || !bytes_returned) return E_POINTER;
    *bytes_returned = 0;
    if (property_length < sizeof(KSPROPERTY)) return E_INVALIDARG;
    if (!IsEqualGUID(property->Set, PROPSETID_VIDCAP_CAMERACONTROL) ||
        property->Id != KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY) {
      return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }
    if (!data || data_length < sizeof(KSPROPERTY_CAMERACONTROL_S)) {
      return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    auto* control = static_cast<KSPROPERTY_CAMERACONTROL_S*>(data);
    if (property->Flags & KSPROPERTY_TYPE_GET) {
      control->Value = g_auto_exposure_priority.load();
      control->Flags = KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL;
      control->Capabilities = KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL;
      *bytes_returned = sizeof(KSPROPERTY_CAMERACONTROL_S);
      return S_OK;
    }
    if (property->Flags & KSPROPERTY_TYPE_SET) {
      if (control->Value != 0 && control->Value != 1) return E_INVALIDARG;
      g_auto_exposure_priority.store(control->Value);
      DebugLog("FakeCamera: auto exposure priority set to " +
               std::to_string(control->Value));
      Record(L"CAMERA_DESKTOP_FAKE_CAMERA_CONTROL_LOG",
             "auto exposure priority set to " +
                 std::to_string(control->Value));
      return S_OK;
    }
    return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
  }
  STDMETHODIMP KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG*) override {
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
  }
  STDMETHODIMP KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG*) override {
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
  }

 private:
  std::mutex mu_;
  ComPtr<IMFMediaEventQueue> queue_;
  ComPtr<IMFPresentationDescriptor> presentation_;
  ComPtr<IMFAttributes> source_attrs_;
  ComPtr<IMFAttributes> stream_attrs_;
  ComPtr<FakeCameraStream> stream_;
  bool started_once_ = false;
  bool shutdown_ = false;
};

}  // namespace

HRESULT CreateFakeCameraSource(IMFMediaSource** out) {
  if (!out) return E_POINTER;
  *out = nullptr;
  ComPtr<FakeCameraSource> source = Make<FakeCameraSource>();
  if (!source) return E_OUTOFMEMORY;
  RETURN_IF_FAILED(source->Init());
  *out = source.Detach();
  return S_OK;
}

#endif  // CAMERA_DESKTOP_FAKE_CAMERA
