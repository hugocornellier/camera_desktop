#include "camera.h"

#include <comdef.h>
#include <flutter/standard_method_codec.h>
#include <mferror.h>
#include <mfobjects.h>
#include <mmdeviceapi.h>
#include <objbase.h>
#include <windows.h>

#include <chrono>
#include <cstring>
#include <sstream>
#include <utility>

#include "capture_formats.h"
#include "fake_camera_source.h"
#include "frame_rate_selection.h"
#include "logging.h"
#include "microphones.h"
#include "photo_handler.h"
#include "pixel_utils.h"
#include "square_overlay.h"

// ============================================================================
// COM callbacks
// ============================================================================

// Routes IMFCaptureEngineOnEventCallback::OnEvent → Camera::OnEngineEvent().
// Uses weak_ptr so it is safe to outlive the Camera.
class CaptureEngineCallback final
    : public IMFCaptureEngineOnEventCallback {
 public:
  explicit CaptureEngineCallback(std::weak_ptr<Camera> camera)
      : camera_(std::move(camera)) {}

  STDMETHODIMP_(ULONG) AddRef() override {
    return InterlockedIncrement(&ref_);
  }
  STDMETHODIMP_(ULONG) Release() override {
    ULONG r = InterlockedDecrement(&ref_);
    if (r == 0) delete this;
    return r;
  }
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (riid == IID_IUnknown ||
        riid == __uuidof(IMFCaptureEngineOnEventCallback)) {
      *ppv = static_cast<IMFCaptureEngineOnEventCallback*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  STDMETHODIMP OnEvent(IMFMediaEvent* event) override {
    if (auto cam = camera_.lock()) cam->OnEngineEvent(event);
    return S_OK;
  }

 private:
  std::weak_ptr<Camera> camera_;
  volatile ULONG ref_ = 0;
};

// Routes IMFCaptureEngineOnSampleCallback::OnSample → Camera::OnPreviewSample().
class PreviewSampleCallback final
    : public IMFCaptureEngineOnSampleCallback {
 public:
  explicit PreviewSampleCallback(std::weak_ptr<Camera> camera)
      : camera_(std::move(camera)) {}

  STDMETHODIMP_(ULONG) AddRef() override {
    return InterlockedIncrement(&ref_);
  }
  STDMETHODIMP_(ULONG) Release() override {
    ULONG r = InterlockedDecrement(&ref_);
    if (r == 0) delete this;
    return r;
  }
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (riid == IID_IUnknown ||
        riid == __uuidof(IMFCaptureEngineOnSampleCallback)) {
      *ppv = static_cast<IMFCaptureEngineOnSampleCallback*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  STDMETHODIMP OnSample(IMFSample* sample) override {
    if (auto cam = camera_.lock()) cam->OnPreviewSample(sample);
    return S_OK;
  }

 private:
  std::weak_ptr<Camera> camera_;
  volatile ULONG ref_ = 0;
};

// ============================================================================
// Helpers
// ============================================================================

namespace {

// When false, FindBestMediaType logs only a per-call header and an aggregate
// summary instead of one line per rejected device media type. Some webcams
// expose 100+ modes (every resolution x every integer fps); logging each
// rejection (an OutputDebugString plus a flushed stderr write) dominated camera
// init time, especially under an attached debugger/IDE. Flip to true for full
// per-mode diagnostics.
constexpr bool kVerboseMediaTypeLog = false;

// Finds the device media type to use for the given stream: the size the
// resolution preset selects (the biggest at or below max_height among modes
// at or above min_framerate, else at any rate, else the smallest), at the
// highest rate, or, when requested_fps > 0 (MediaSettings.fps), at the
// supported rate for requested_fps. False only when the stream has no
// media types. See frame_rate_selection::SelectMode.
bool FindBestMediaType(DWORD stream_index, IMFCaptureSource* source,
                       IMFMediaType** out_type, uint32_t max_height,
                       uint32_t* out_width, uint32_t* out_height,
                       float* out_fps = nullptr,
                       float min_framerate = 15.0f,
                       double requested_fps = 0.0) {
  DebugLog("FindBestMediaType: stream=" + std::to_string(stream_index) +
           " max_height=" + std::to_string(max_height) +
           " min_fps=" + std::to_string(static_cast<int>(min_framerate)) +
           " requested_fps=" + std::to_string(requested_fps));

  std::vector<frame_rate_selection::Mode> modes;
  std::vector<ComPtr<IMFMediaType>> types;
  int examined = 0;
  int rej_no_rate = 0, rej_fps = 0, rej_no_size = 0, rej_height = 0;

  for (int i = 0;; ++i) {
    ComPtr<IMFMediaType> type;
    if (FAILED(source->GetAvailableDeviceMediaType(stream_index, i, &type)))
      break;
    ++examined;

    UINT32 num = 0, den = 1;
    if (FAILED(MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &num, &den)) ||
        den == 0) {
      ++rej_no_rate;
      if (kVerboseMediaTypeLog)
        DebugLog("FindBestMediaType: type[" + std::to_string(i) +
                 "] rejected (no frame rate attribute)");
      continue;
    }
    const double fps = static_cast<double>(num) / static_cast<double>(den);

    UINT32 w = 0, h = 0;
    if (FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h))) {
      ++rej_no_size;
      if (kVerboseMediaTypeLog)
        DebugLog("FindBestMediaType: type[" + std::to_string(i) +
                 "] rejected (no frame size attribute)");
      continue;
    }
    // Counted for the log only; SelectMode applies these limits (and falls
    // back past them when no mode is within them).
    if (fps < min_framerate) {
      ++rej_fps;
    } else if (h > max_height) {
      ++rej_height;
    }
    if (kVerboseMediaTypeLog)
      DebugLog("FindBestMediaType: type[" + std::to_string(i) + "] " +
               std::to_string(w) + "x" + std::to_string(h) + "@" +
               std::to_string(fps));
    modes.push_back({w, h, fps});
    types.push_back(type);
  }

  const int best = frame_rate_selection::SelectMode(
      modes, max_height, static_cast<double>(min_framerate), requested_fps);

  DebugLog("FindBestMediaType: examined " + std::to_string(examined) +
           " type(s) (below min fps " + std::to_string(rej_fps) +
           ", above max height " + std::to_string(rej_height) + ", " +
           std::to_string(rej_no_rate) + " no-rate, " +
           std::to_string(rej_no_size) + " no-size), best=" +
           (best >= 0 ? std::to_string(modes[best].width) + "x" +
                            std::to_string(modes[best].height) + "@" +
                            std::to_string(modes[best].fps) + "fps"
                      : "none"));

  if (best < 0) return false;
  types[best].CopyTo(out_type);
  if (out_width)  *out_width  = modes[best].width;
  if (out_height) *out_height = modes[best].height;
  if (out_fps)    *out_fps    = static_cast<float>(modes[best].fps);
  return true;
}

std::string WstrToUtf8(const std::wstring& w) {
  if (w.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
  if (n <= 0) return {};
  std::string s(n - 1, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
  return s;
}

std::string CameraStateStr(CameraState s) {
  switch (s) {
    case CameraState::kCreated:      return "kCreated";
    case CameraState::kInitializing: return "kInitializing";
    case CameraState::kRunning:      return "kRunning";
    case CameraState::kPaused:       return "kPaused";
    case CameraState::kDisposing:    return "kDisposing";
    case CameraState::kDisposed:     return "kDisposed";
    default:                         return "kUnknown";
  }
}

}  // namespace

// ============================================================================
// Construction / destruction
// ============================================================================

Camera::Camera(int camera_id, flutter::TextureRegistrar* texture_registrar,
               flutter::MethodChannel<flutter::EncodableValue>* channel,
               CameraConfig config,
               PlatformTaskPoster platform_task_poster)
    : camera_id_(camera_id),
      texture_registrar_(texture_registrar),
      channel_(channel),
      platform_task_poster_(std::move(platform_task_poster)),
      config_(std::move(config)) {}

Camera::~Camera() {
  Dispose();
}

// ============================================================================
// Texture registration
// ============================================================================

int64_t Camera::RegisterTexture() {
  texture_ = std::make_shared<CameraTexture>(texture_registrar_);
  texture_id_ = texture_->Register();
  return texture_id_;
}

// ============================================================================
// Resolution helpers
// ============================================================================

uint32_t Camera::MaxPreviewHeightForPreset() const {
  return capture_format::PresetMaxHeight(config_.resolution_preset);
}

uint32_t Camera::MaxRecordHeightForPreset() const {
  // Keep recording default behavior aligned with preview preset.
  return MaxPreviewHeightForPreset();
}

int Camera::ComputeDefaultBitrate(int width, int height, int fps) const {
  if (width <= 0 || height <= 0) return 4'000'000;
  if (fps <= 0) fps = config_.target_fps > 0 ? config_.target_fps : 30;

  const int64_t pixels = static_cast<int64_t>(width) * height;
  if (pixels <= static_cast<int64_t>(1280) * 720) {
    return fps > 30 ? 8'000'000 : 6'000'000;
  }
  if (pixels <= static_cast<int64_t>(1920) * 1080) {
    if (fps > 30) return 16'000'000;
    if (fps > 24) return 10'000'000;
    return 8'000'000;
  }
  if (pixels <= static_cast<int64_t>(2560) * 1440) {
    return fps > 30 ? 24'000'000 : 16'000'000;
  }
  return fps > 30 ? 32'000'000 : 20'000'000;
}

// ============================================================================
// Engine creation  (runs on a background thread)
// ============================================================================

int Camera::InitElapsedMs() const {
  return static_cast<int>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - create_start_).count());
}

HRESULT Camera::CreateCaptureEngine() {
  create_start_ = std::chrono::steady_clock::now();

  // CameraDesktopSettings.microphoneId: exactly this microphone, or fail.
  auto microphone_unavailable = [this](HRESULT hr) {
    init_error_code_ = "microphone_unavailable";
    init_error_message_ =
        "Could not open the microphone " + WstrToUtf8(microphone_id_);
    DebugLog("CreateCaptureEngine: " + init_error_message_ + " " +
             HrToString(hr));
    return hr;
  };
  if (!microphone_id_.empty() && !microphones::IsAvailable(microphone_id_)) {
    return microphone_unavailable(MF_E_NOT_FOUND);
  }

  // Create the engine class factory.
  ComPtr<IMFCaptureEngineClassFactory> factory;
  HRESULT hr = CoCreateInstance(CLSID_MFCaptureEngineClassFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
  if (FAILED(hr)) {
    DebugLog("CreateCaptureEngine: CoCreateInstance factory failed " + HrToString(hr));
    return hr;
  }

  hr = factory->CreateInstance(CLSID_MFCaptureEngine,
                               IID_PPV_ARGS(&capture_engine_));
  if (FAILED(hr)) {
    DebugLog("CreateCaptureEngine: CreateInstance engine failed " + HrToString(hr));
    return hr;
  }

  // Build initialisation attributes.
  ComPtr<IMFAttributes> attrs;
  hr = MFCreateAttributes(&attrs, 3);
  if (FAILED(hr)) {
    DebugLog("CreateCaptureEngine: MFCreateAttributes (attrs) failed " + HrToString(hr));
    return hr;
  }

  // D3D11 hardware acceleration, best-effort.
  {
    HRESULT d3d_hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
        &dx11_device_, nullptr, nullptr);
    if (SUCCEEDED(d3d_hr)) {
      ComPtr<ID3D10Multithread> mt;
      if (SUCCEEDED(dx11_device_.As(&mt))) mt->SetMultithreadProtected(TRUE);

      UINT token = 0;
      ComPtr<IMFDXGIDeviceManager> mgr;
      HRESULT mgr_hr = MFCreateDXGIDeviceManager(&token, &mgr);
      if (FAILED(mgr_hr)) {
        DebugLog("CreateCaptureEngine: MFCreateDXGIDeviceManager failed " + HrToString(mgr_hr));
      }
      HRESULT reset_hr = FAILED(mgr_hr) ? mgr_hr : mgr->ResetDevice(dx11_device_.Get(), token);
      if (SUCCEEDED(mgr_hr) && FAILED(reset_hr)) {
        DebugLog("CreateCaptureEngine: ResetDevice failed " + HrToString(reset_hr));
      }
      if (SUCCEEDED(mgr_hr) && SUCCEEDED(reset_hr)) {
        dxgi_device_manager_  = mgr;
        dx_device_reset_token_ = token;
        attrs->SetUnknown(MF_CAPTURE_ENGINE_D3D_MANAGER,
                          dxgi_device_manager_.Get());
        DebugLog("CreateCaptureEngine: D3D11 DXGI manager created");
      }
    } else {
      DebugLog("CreateCaptureEngine: D3D11CreateDevice failed " + HrToString(d3d_hr) + ", using software path");
    }
  }
  DebugLog("init-timing: +" + std::to_string(InitElapsedMs()) +
           "ms after D3D11 device setup");

  // Video-only flag. Square recordings open the microphone themselves.
  const bool engine_audio = config_.enable_audio && square_.size == 0;
  attrs->SetUINT32(MF_CAPTURE_ENGINE_USE_VIDEO_DEVICE_ONLY,
                   engine_audio ? FALSE : TRUE);

  // Video device source.
  ComPtr<IMFAttributes> vid_attrs;
  hr = MFCreateAttributes(&vid_attrs, 2);
  if (FAILED(hr)) {
    DebugLog("CreateCaptureEngine: MFCreateAttributes (vid_attrs) failed " + HrToString(hr));
    return hr;
  }
  hr = vid_attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                          MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
  if (FAILED(hr)) return hr;
  hr = vid_attrs->SetString(
      MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
      config_.symbolic_link.c_str());
  if (FAILED(hr)) return hr;

  ComPtr<IMFMediaSource> video_source;
#ifdef CAMERA_DESKTOP_FAKE_CAMERA
  if (config_.symbolic_link == kFakeCameraSymbolicLink) {
    hr = CreateFakeCameraSource(&video_source);
  } else
#endif
  hr = MFCreateDeviceSource(vid_attrs.Get(), &video_source);
  if (FAILED(hr)) {
    DebugLog("CreateCaptureEngine: MFCreateDeviceSource video failed " + HrToString(hr));
    return hr;
  }
  DebugLog("init-timing: +" + std::to_string(InitElapsedMs()) +
           "ms after MFCreateDeviceSource (camera opened)");

  // Before the engine starts, so the camera streams at the held rate from its
  // first frame.
  HoldFrameRate(video_source.Get());

  // Audio device source, best-effort (non-fatal) unless one was chosen.
  ComPtr<IMFMediaSource> audio_source;
  if (engine_audio) {
    // The default device: the first enumerated one can be a virtual one that records silence.
    // The endpoint ID and role attributes must not be combined.
    ComPtr<IMFAttributes> aud_attrs;
    if (SUCCEEDED(MFCreateAttributes(&aud_attrs, 2)) &&
        SUCCEEDED(aud_attrs->SetGUID(
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_AUDCAP_GUID)) &&
        SUCCEEDED(
            microphone_id_.empty()
                ? aud_attrs->SetUINT32(
                      MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_AUDCAP_ROLE,
                      eMultimedia)
                : aud_attrs->SetString(
                      MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_AUDCAP_ENDPOINT_ID,
                      microphone_id_.c_str()))) {
      HRESULT aud_hr = MFCreateDeviceSource(aud_attrs.Get(), &audio_source);
      if (FAILED(aud_hr)) {
        DebugLog("CreateCaptureEngine: MFCreateDeviceSource audio failed " + HrToString(aud_hr));
      }
    }
    if (audio_source) {
      DebugLog("CreateCaptureEngine: audio source acquired successfully");
    } else if (!microphone_id_.empty()) {
      video_source->Shutdown();
      return microphone_unavailable(MF_E_NOT_FOUND);
    } else {
      DebugLog("CreateCaptureEngine: audio source unavailable, continuing without audio");
    }
  }

  // Create event callback (holds weak_ptr to this Camera).
  ComPtr<IMFCaptureEngineOnEventCallback> event_cb(
      new CaptureEngineCallback(weak_from_this()));

  // Initialize async, MF_CAPTURE_ENGINE_INITIALIZED event fires on completion.
  hr = capture_engine_->Initialize(event_cb.Get(), attrs.Get(),
                                   audio_source.Get(), video_source.Get());
  if (FAILED(hr)) {
    DebugLog("CreateCaptureEngine: Initialize failed " + HrToString(hr));
  } else {
    DebugLog("CreateCaptureEngine: Initialize called successfully (async, awaiting INITIALIZED event)");
  }
  DebugLog("init-timing: +" + std::to_string(InitElapsedMs()) +
           "ms after engine Initialize() issued (async)");
  return hr;
}

// ============================================================================
// Media type negotiation  (called from OnEngineEvent after INITIALIZED)
// ============================================================================

HRESULT Camera::FindBaseMediaTypes() {
  ComPtr<IMFCaptureSource> source;
  HRESULT hr = capture_engine_->GetSource(&source);
  if (FAILED(hr)) {
    DebugLog("FindBaseMediaTypes: GetSource failed " + HrToString(hr));
    return hr;
  }

  uint32_t max_h = MaxPreviewHeightForPreset();
  DebugLog("FindBaseMediaTypes: preset=" + std::to_string(config_.resolution_preset) +
           " max_height=" + std::to_string(max_h) +
           " target_fps=" + std::to_string(config_.target_fps) +
           " requested_fps=" + std::to_string(config_.requested_fps));
  uint32_t pw = 0, ph = 0;

  // The preview stream's formats, for availableCaptureFormats and
  // activeCaptureFormat, and for CameraDesktopSettings.captureFormat.
  std::vector<capture_format::Mode> preview_modes;
  std::vector<ComPtr<IMFMediaType>> preview_types;
  capture_formats::ListSourceModes(
      source.Get(),
      (DWORD)MF_CAPTURE_ENGINE_PREFERRED_SOURCE_STREAM_FOR_VIDEO_PREVIEW,
      &preview_modes, &preview_types);
  const std::vector<capture_format::Format> formats =
      capture_format::GroupModes(preview_modes);
  {
    std::lock_guard<std::mutex> lk(formats_mutex_);
    formats_ = formats;
    active_format_ = -1;
    active_fps_ = 0.0;
  }

  // MediaSettings.fps, when passed, sets the camera's rate within the size the
  // preset selects (see frame_rate_selection::SelectMode). Not passed (0), the
  // preview runs at the highest rate of that size, as it always has.
  const double requested = config_.requested_fps;
  bool found_record = false;
  uint32_t rw = 0, rh = 0;
  float rfps = 0.0f;

  if (has_capture_request_) {
    // CameraDesktopSettings.captureFormat: exactly the requested format,
    // instead of the preset's; its rate falls back as for MediaSettings.fps.
    const capture_format::Request& req = capture_request_;
    const double rate = req.frame_rate > 0.0 ? req.frame_rate : requested;
    const int fi = capture_format::RequestedFormat(formats, req, rate);
    const double fps =
        fi < 0 ? 0.0 : capture_format::RunRate(formats[fi], rate);
    const int mi =
        fi < 0 ? -1 : capture_format::FindMode(preview_modes, formats[fi], fps);
    const std::string asked =
        (req.raw.empty() ? (req.encoding.empty() ? std::string("any")
                                                 : req.encoding)
                         : req.raw) +
        " " + std::to_string(req.width) + "x" + std::to_string(req.height);
    if (mi < 0) {
      DebugLog("FindBaseMediaTypes: no " + asked + " format among " +
               std::to_string(formats.size()));
      init_error_code_ = "capture_format_unavailable";
      init_error_message_ = "The camera has no " + asked + " capture format";
      return E_FAIL;
    }
    base_preview_media_type_ = preview_types[mi];
    pw = formats[fi].width;
    ph = formats[fi].height;
    {
      std::lock_guard<std::mutex> lk(formats_mutex_);
      active_format_ = fi;
      active_fps_ = fps;
    }
    DebugLog("FindBaseMediaTypes: requested " + asked + " at " +
             std::to_string(rate) + " fps: " + formats[fi].raw + " at " +
             std::to_string(fps) + " fps");

    // Record the same media type when the record stream offers it, so a
    // camera with one stream records the format it runs in.
    std::vector<capture_format::Mode> record_modes;
    std::vector<ComPtr<IMFMediaType>> record_types;
    capture_formats::ListSourceModes(
        source.Get(),
        (DWORD)MF_CAPTURE_ENGINE_PREFERRED_SOURCE_STREAM_FOR_VIDEO_RECORD,
        &record_modes, &record_types);
    const int ri = capture_format::FindMode(record_modes, formats[fi], fps);
    if (ri >= 0) {
      base_capture_media_type_ = record_types[ri];
      rw = record_modes[ri].width;
      rh = record_modes[ri].height;
      rfps = static_cast<float>(record_modes[ri].fps);
      found_record = true;
    }
  } else if (!FindBestMediaType(
          (DWORD)MF_CAPTURE_ENGINE_PREFERRED_SOURCE_STREAM_FOR_VIDEO_PREVIEW,
          source.Get(), &base_preview_media_type_, max_h, &pw, &ph, nullptr,
          15.0f, requested)) {
    DebugLog("FindBaseMediaTypes: no suitable preview media type found");
    return E_FAIL;
  }
  preview_width_  = static_cast<int>(pw);
  preview_height_ = static_cast<int>(ph);
  if (!has_capture_request_) SetActiveFormatFromPreviewType();

  const uint32_t max_record_h = MaxRecordHeightForPreset();
  const float encoder_fps = static_cast<float>(
      config_.target_fps > 0 ? config_.target_fps : 30);

  // With MediaSettings.fps, record uses the same rule as the preview, so a
  // camera with one stream records the mode it runs in. Without it, record
  // keeps its old rule: the biggest size at or above the encoder rate.
  if (!found_record && requested > 0.0) {
    found_record = FindBestMediaType(
        (DWORD)MF_CAPTURE_ENGINE_PREFERRED_SOURCE_STREAM_FOR_VIDEO_RECORD,
        source.Get(), &base_capture_media_type_, max_record_h, &rw, &rh,
        &rfps, 15.0f, requested);
  } else if (!found_record) {
    found_record = FindBestMediaType(
        (DWORD)MF_CAPTURE_ENGINE_PREFERRED_SOURCE_STREAM_FOR_VIDEO_RECORD,
        source.Get(), &base_capture_media_type_, max_record_h, &rw, &rh,
        &rfps, encoder_fps);
  }

  if (!found_record) {
    DebugLog("FindBaseMediaTypes: no suitable record media type found for preset");
    return E_FAIL;
  }

  record_width_ = static_cast<int>(rw);
  record_height_ = static_cast<int>(rh);
  record_fps_ = static_cast<int>(rfps + 0.5f);

  DebugLog("FindBaseMediaTypes: preview=" + std::to_string(preview_width_) +
           "x" + std::to_string(preview_height_) +
           ", record=" + std::to_string(record_width_) + "x" +
           std::to_string(record_height_) + "@" +
           std::to_string(record_fps_) + "fps");
  return S_OK;
}

void Camera::SetActiveFormatFromPreviewType() {
  capture_format::Mode mode;
  if (!base_preview_media_type_ ||
      !capture_formats::ModeOfType(base_preview_media_type_.Get(), &mode)) {
    return;
  }
  std::lock_guard<std::mutex> lk(formats_mutex_);
  active_format_ =
      capture_format::FindFormat(formats_, mode.width, mode.height, mode.raw);
  active_fps_ = mode.fps;
}

std::vector<capture_format::Format> Camera::ListedFormats() {
  std::lock_guard<std::mutex> lk(formats_mutex_);
  return formats_;
}

// ============================================================================
// Preview sink setup  (called from OnEngineEvent after FindBaseMediaTypes)
// ============================================================================

HRESULT Camera::StartPreviewInternal() {
  ComPtr<IMFCaptureSink> sink;
  HRESULT hr =
      capture_engine_->GetSink(MF_CAPTURE_ENGINE_SINK_TYPE_PREVIEW, &sink);
  if (FAILED(hr)) {
    DebugLog("StartPreviewInternal: GetSink failed " + HrToString(hr));
    return hr;
  }

  hr = sink.As(&preview_sink_);
  if (FAILED(hr)) {
    DebugLog("StartPreviewInternal: sink.As (preview sink) failed " + HrToString(hr));
    return hr;
  }

  hr = preview_sink_->RemoveAllStreams();
  if (FAILED(hr)) {
    DebugLog("StartPreviewInternal: RemoveAllStreams failed " + HrToString(hr));
    return hr;
  }

  // Build ARGB32 preview output type from negotiated base type.
  ComPtr<IMFMediaType> preview_type;
  hr = MFCreateMediaType(&preview_type);
  if (FAILED(hr)) {
    DebugLog("StartPreviewInternal: MFCreateMediaType failed " + HrToString(hr));
    return hr;
  }

  hr = base_preview_media_type_->CopyAllItems(preview_type.Get());
  if (FAILED(hr)) {
    DebugLog("StartPreviewInternal: CopyAllItems failed " + HrToString(hr));
    return hr;
  }

  hr = preview_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_ARGB32);
  if (FAILED(hr)) {
    DebugLog("StartPreviewInternal: SetGUID (ARGB32 subtype) failed " + HrToString(hr));
    return hr;
  }

  preview_type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);

  // CopyAllItems carried over the camera-native subtype's stride, which does
  // not describe ARGB32. Request a top-down (positive stride) layout instead.
  preview_stride_ = static_cast<LONG>(preview_width_) * 4;
  preview_type->SetUINT32(MF_MT_DEFAULT_STRIDE,
                          static_cast<UINT32>(preview_stride_));
  // And the ARGB32 frame size: the native one (YUY2 2, NV12 1.5 bytes a
  // pixel) does not describe it either.
  preview_type->SetUINT32(
      MF_MT_SAMPLE_SIZE,
      static_cast<UINT32>(preview_stride_) * static_cast<UINT32>(preview_height_));

  // Add stream + attach sample callback.
  ComPtr<IMFCaptureEngineOnSampleCallback> sample_cb(
      new PreviewSampleCallback(weak_from_this()));

  DWORD stream_index = 0;
  hr = preview_sink_->AddStream(
      (DWORD)MF_CAPTURE_ENGINE_PREFERRED_SOURCE_STREAM_FOR_VIDEO_PREVIEW,
      preview_type.Get(), nullptr, &stream_index);
  if (FAILED(hr)) {
    DebugLog("StartPreviewInternal: AddStream failed " + HrToString(hr));
    return hr;
  }

  hr = preview_sink_->SetSampleCallback(stream_index, sample_cb.Get());
  if (FAILED(hr)) {
    DebugLog("StartPreviewInternal: SetSampleCallback failed " + HrToString(hr));
    return hr;
  }

  // Set source device media type, guides resolution selection.
  ComPtr<IMFCaptureSource> source;
  if (SUCCEEDED(capture_engine_->GetSource(&source))) {
    HRESULT set_hr = source->SetCurrentDeviceMediaType(
        (DWORD)MF_CAPTURE_ENGINE_PREFERRED_SOURCE_STREAM_FOR_VIDEO_PREVIEW,
        base_preview_media_type_.Get());
    if (FAILED(set_hr) && has_capture_request_) {
      // A requested format is exact or fails.
      DebugLog("StartPreviewInternal: SetCurrentDeviceMediaType failed for "
               "the requested format " + HrToString(set_hr));
      init_error_code_ = "capture_format_failed";
      init_error_message_ =
          "The camera did not accept the requested capture format (" +
          HrToString(set_hr) + ")";
      return set_hr;
    }
    if (FAILED(set_hr)) {
      DebugLog("StartPreviewInternal: SetCurrentDeviceMediaType failed (non-fatal) " +
               HrToString(set_hr));
    }
    // Mirroring happens in the capture source, before the preview and record
    // sinks, so every output gets the same frames (see mirror_transform.h).
    HRESULT mirror_hr = AddMirrorEffects(source.Get());
    if (FAILED(mirror_hr)) {
      DebugLog("StartPreviewInternal: no mirror effect, frames stay "
               "unmirrored " + HrToString(mirror_hr));
    }
  }

  hr = capture_engine_->StartPreview();
  DebugLog("StartPreviewInternal: StartPreview hr=" + HrToString(hr));
  return hr;
}

HRESULT Camera::AddMirrorEffects(IMFCaptureSource* source) {
  std::vector<ComPtr<MirrorTransform>> effects;
  HRESULT result = S_OK;
  DWORD count = 0;
  HRESULT hr = source->GetDeviceStreamCount(&count);
  if (FAILED(hr)) result = hr;
  const bool mirrored = mirrored_.load();
  for (DWORD i = 0; SUCCEEDED(hr) && i < count; ++i) {
    MF_CAPTURE_ENGINE_STREAM_CATEGORY category =
        MF_CAPTURE_ENGINE_STREAM_CATEGORY_UNSUPPORTED;
    if (FAILED(source->GetDeviceStreamCategory(i, &category))) continue;
    // Preview and record read the video preview / capture streams; stills
    // are taken from preview frames, so photo streams are left alone.
    if (category != MF_CAPTURE_ENGINE_STREAM_CATEGORY_VIDEO_PREVIEW &&
        category != MF_CAPTURE_ENGINE_STREAM_CATEGORY_VIDEO_CAPTURE) {
      continue;
    }
    ComPtr<IMFMediaType> current;
    source->GetCurrentDeviceMediaType(i, &current);
    // No RemoveAllEffects first: a new engine has none, and that call, made
    // while the device media type is being set, now and then made the engine
    // drop what was queued after it, so that the preview or a recording
    // never started.
    ComPtr<MirrorTransform> effect =
        Microsoft::WRL::Make<MirrorTransform>(current.Get(), mirrored);
    if (!effect) {
      result = E_OUTOFMEMORY;
      continue;
    }
    capture_format::Mode mode;
    const std::string type_name =
        current && capture_formats::ModeOfType(current.Get(), &mode)
            ? mode.raw + " " + std::to_string(mode.width) + "x" +
                  std::to_string(mode.height)
            : std::string("unknown type");
    HRESULT add_hr =
        source->AddEffect(i, static_cast<IMFTransform*>(effect.Get()));
    DebugLog("AddMirrorEffects: stream " + std::to_string(i) + " (" +
             type_name + ", category " + std::to_string(static_cast<int>(category)) +
             ") AddEffect " + HrToString(add_hr));
    if (SUCCEEDED(add_hr)) {
      effects.push_back(effect);
    } else {
      result = add_hr;
    }
  }
  std::lock_guard<std::mutex> lk(mirror_mutex_);
  mirror_effects_tried_ = true;
  mirror_effects_ = std::move(effects);
  if (mirror_effects_.empty()) return FAILED(result) ? result : E_FAIL;
  return S_OK;
}

bool Camera::SetMirror(bool mirrored) {
  std::lock_guard<std::mutex> lk(mirror_mutex_);
  // Before the effects exist, Initialize's value is simply replaced.
  if (!mirror_effects_tried_) {
    mirrored_.store(mirrored);
    return true;
  }
  if (mirror_effects_.empty()) return false;
  mirrored_.store(mirrored);
  for (auto& effect : mirror_effects_) effect->SetMirrored(mirrored);
  DebugLog("Camera::SetMirror " + std::string(mirrored ? "on" : "off"));
  return true;
}

// ============================================================================
// Initialize
// ============================================================================

void Camera::Initialize(
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result,
    pixel_utils::StreamFormat stream_format, bool fixed_frame_rate,
    const capture_format::Request* format_request, bool mirror,
    int square_size, std::vector<uint8_t> square_overlay,
    const std::wstring& microphone_id) {
  {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (state_ != CameraState::kCreated) {
      result->Error("already_initialized", "Camera is already initialized");
      return;
    }
    state_ = CameraState::kInitializing;
  }
  has_capture_request_ = format_request != nullptr;
  if (format_request) capture_request_ = *format_request;
  microphone_id_ = config_.enable_audio ? microphone_id : std::wstring();
  init_error_code_.clear();
  init_error_message_.clear();
  stream_format_.store(stream_format);
  fixed_frame_rate_requested_.store(fixed_frame_rate);
  mirrored_.store(mirror);
  square_ = square_crop::Config();
  square_.size = square_size;
  square_overlay_data_ = std::move(square_overlay);

  {
    std::lock_guard<std::mutex> lk(pending_mutex_);
    pending_init_ = std::move(result);
  }

  first_frame_received_ = false;

  std::shared_ptr<Camera> self = shared_from_this();
  std::thread([self]() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    if (!self->square_overlay_data_.empty()) {
      self->square_.overlay =
          DecodeSquareOverlay(self->square_overlay_data_, self->square_.size);
      self->square_overlay_data_.clear();
      if (!self->square_.overlay) {
        self->CompleteInit(false, "squareOverlay is not a picture", 0, 0,
                           "invalid_args");
        CoUninitialize();
        return;
      }
    }

    HRESULT hr = self->CreateCaptureEngine();
    if (FAILED(hr)) {
      if (!self->init_error_code_.empty()) {
        self->CompleteInit(false, self->init_error_message_, 0, 0,
                           self->init_error_code_);
      } else {
        self->CompleteInit(false, "Failed to create capture engine");
      }
      CoUninitialize();
      return;
    }

    // Start 8-second timeout.  The engine fires MF_CAPTURE_ENGINE_INITIALIZED
    // asynchronously; if no first frame arrives within 8 s we give up.
    self->init_timeout_cancelled_ = false;
    self->init_timeout_thread_ = std::thread([self]() {
      CoInitializeEx(nullptr, COINIT_MULTITHREADED);
      {
        std::unique_lock<std::mutex> lk(self->init_timeout_cancel_mutex_);
        bool timed_out = !self->init_timeout_cancel_cv_.wait_for(
            lk, std::chrono::seconds(8),
            [self] { return self->init_timeout_cancelled_; });
        lk.unlock();
        if (timed_out) {
          // initialize() normally returns at StartPreview. What the 8s deadline
          // means depends on how far init actually got:
          //   kInitializing: the engine accepted Initialize() but never fired
          //     INITIALIZED or ERROR (a silent stall, e.g. the device was
          //     unplugged mid-init or the driver deadlocked). pending_init_ is
          //     still outstanding, so fail it rather than let initialize() hang
          //     indefinitely (restores the pre-1.2.0 watchdog behavior).
          //   kRunning with no frame yet: init already succeeded at StartPreview,
          //     so surface a runtime cameraError instead.
          // CompleteInit moves pending_init_ out under pending_mutex_ and no-ops
          // if it is already gone, so a late INITIALIZED racing in here is safe.
          CameraState st;
          {
            std::lock_guard<std::mutex> state_lk(self->state_mutex_);
            st = self->state_;
          }
          if (st == CameraState::kInitializing) {
            DebugLog("Camera::Initialize: timed out in kInitializing, no engine "
                     "event received");
            self->CompleteInit(false, "Camera initialization timed out");
          } else if (st == CameraState::kRunning &&
                     !self->first_frame_received_.load()) {
            DebugLog("Camera::Initialize: started but no frames within 8s, "
                     "signaling cameraError");
            self->SendError("Camera started but no frames were received");
          }
        }
      }
      CoUninitialize();
    });

    CoUninitialize();
  }).detach();
}

// ============================================================================
// Engine event handler  (called from CaptureEngineCallback on MF thread)
// ============================================================================

void Camera::OnEngineEvent(IMFMediaEvent* event) {
  // Guard against callbacks arriving after dispose.
  {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (state_ == CameraState::kDisposing ||
        state_ == CameraState::kDisposed) {
      return;
    }
  }

  GUID event_type = GUID_NULL;
  HRESULT get_type_hr = event->GetExtendedType(&event_type);
  if (FAILED(get_type_hr)) {
    DebugLog("OnEngineEvent: GetExtendedType failed " + HrToString(get_type_hr));
    return;
  }

  HRESULT event_hr = S_OK;
  HRESULT get_status_hr = event->GetStatus(&event_hr);
  if (FAILED(get_status_hr)) {
    DebugLog("OnEngineEvent: GetStatus failed " + HrToString(get_status_hr));
  }

  // ── Engine error ──────────────────────────────────────────────────────
  if (event_type == MF_CAPTURE_ENGINE_ERROR) {
    std::string msg;
    if (FAILED(event_hr)) {
      _com_error ce(event_hr);
      msg = WstrToUtf8(ce.ErrorMessage());
    }
    if (msg.empty()) msg = "Unknown capture engine error";
    DebugLog("Camera::OnEngineEvent ERROR: " + msg);
    FailAllPendingResults(msg);
    SendError("Capture engine error: " + msg);
    return;
  }

  // ── Engine initialised ────────────────────────────────────────────────
  if (event_type == MF_CAPTURE_ENGINE_INITIALIZED) {
    if (FAILED(event_hr)) {
      _com_error ce(event_hr);
      CompleteInit(false, "Engine init failed: " + WstrToUtf8(ce.ErrorMessage()));
      return;
    }
    DebugLog("Camera::OnEngineEvent INITIALIZED");
    DebugLog("init-timing: +" + std::to_string(InitElapsedMs()) +
             "ms engine INITIALIZED event received");

    HRESULT hr = FindBaseMediaTypes();
    if (FAILED(hr)) {
      if (!init_error_code_.empty()) {
        CompleteInit(false, init_error_message_, 0, 0, init_error_code_);
      } else {
        CompleteInit(false, "Failed to enumerate camera media types");
      }
      return;
    }
    DebugLog("init-timing: +" + std::to_string(InitElapsedMs()) +
             "ms media types negotiated");

    hr = StartPreviewInternal();
    if (FAILED(hr)) {
      if (!init_error_code_.empty()) {
        CompleteInit(false, init_error_message_, 0, 0, init_error_code_);
      } else {
        CompleteInit(false, "Failed to start camera preview");
      }
      return;
    }

    // Complete initialization now instead of waiting for the first preview
    // sample. Preview dimensions are already known from negotiation, and
    // blocking on frame #1 added ~1.9s of camera sensor warm-up to initialize().
    // Frames populate the texture as they arrive; the init timeout becomes a
    // watchdog that signals a cameraError if no frames ever show up.
    {
      std::lock_guard<std::mutex> lk(state_mutex_);
      if (state_ == CameraState::kInitializing) state_ = CameraState::kRunning;
    }
    DebugLog("init-timing: +" + std::to_string(InitElapsedMs()) +
             "ms StartPreview issued, init completed (not waiting for frame #1)");
    CompleteInit(true, "", preview_width_, preview_height_);
    return;
  }

  // ── Preview stopped ───────────────────────────────────────────────────
  if (event_type == MF_CAPTURE_ENGINE_PREVIEW_STOPPED) {
    DebugLog("Camera::OnEngineEvent PREVIEW_STOPPED");
    return;
  }

  // ── Record started ────────────────────────────────────────────────────
  if (event_type == MF_CAPTURE_ENGINE_RECORD_STARTED) {
    DebugLog("Camera::OnEngineEvent RECORD_STARTED hr=" + HrToString(event_hr));
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> r;
    {
      std::lock_guard<std::mutex> lk(pending_mutex_);
      r = std::move(pending_start_record_);
    }
    if (FAILED(event_hr)) {
      is_recording_ = false;
      record_handler_.reset();
      if (r) r->Error("recording_failed", "Failed to start recording");
    } else {
      if (record_handler_) record_handler_->OnRecordStarted();
      if (r) r->Success(flutter::EncodableValue(nullptr));
    }
    return;
  }

  // ── Record stopped ────────────────────────────────────────────────────
  if (event_type == MF_CAPTURE_ENGINE_RECORD_STOPPED) {
    DebugLog("Camera::OnEngineEvent RECORD_STOPPED hr=" + HrToString(event_hr));
    is_recording_ = false;

    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> r;
    {
      std::lock_guard<std::mutex> lk(pending_mutex_);
      r = std::move(pending_stop_record_);
    }

    std::wstring path = current_record_path_;
    if (record_handler_) {
      path = record_handler_->GetRecordPath();
      record_handler_->OnRecordStopped();
    }

    if (r) {
      if (FAILED(event_hr)) {
        r->Error("recording_failed", "Failed to stop recording");
      } else {
        r->Success(flutter::EncodableValue(flutter::EncodableMap{
            {flutter::EncodableValue("path"),
             flutter::EncodableValue(WstrToUtf8(path))},
            {flutter::EncodableValue("width"),
             flutter::EncodableValue(record_width_)},
            {flutter::EncodableValue("height"),
             flutter::EncodableValue(record_height_)},
            {flutter::EncodableValue("fps"),
             flutter::EncodableValue(record_fps_)},
            {flutter::EncodableValue("bitrate"),
             flutter::EncodableValue(active_record_bitrate_)},
        }));
      }
    }
    active_record_bitrate_ = 0;
    return;
  }
}

// ============================================================================
// Preview sample handler  (called from PreviewSampleCallback on MF thread)
// ============================================================================

void Camera::OnPreviewSample(IMFSample* sample) {
  if (!sample) return;

  {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (state_ == CameraState::kDisposing ||
        state_ == CameraState::kDisposed) {
      return;
    }
  }

  if (preview_width_ <= 0 || preview_height_ <= 0) return;

  const int cur_w = preview_width_;
  const int cur_h = preview_height_;
  const size_t packed_len = static_cast<size_t>(cur_w) * cur_h * 4;

  // Get a contiguous ARGB32 buffer.
  ComPtr<IMFMediaBuffer> buffer;
  if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) {
    DebugLog("OnPreviewSample: ConvertToContiguousBuffer failed, dropping frame");
    return;
  }

  if (packed_frame_.size() != packed_len) packed_frame_.resize(packed_len);

  bool copied = false;

  // Prefer Lock2D to honour stride.
  ComPtr<IMF2DBuffer> buffer2d;
  BYTE* scan0 = nullptr;
  LONG  pitch  = 0;
  bool has_2d = SUCCEEDED(buffer.As(&buffer2d));
  bool lock2d_ok = has_2d && SUCCEEDED(buffer2d->Lock2D(&scan0, &pitch));
  if (has_2d && !lock2d_ok) {
    DebugLog("OnPreviewSample: Lock2D failed, falling back to Lock");
  }
  if (lock2d_ok) {
    pixel_utils::PackRowsFromScan0(packed_frame_.data(), scan0, pitch, cur_w,
                                   cur_h);
    buffer2d->Unlock2D();
    copied = true;
  }

  if (!copied) {
    BYTE* raw = nullptr;
    DWORD raw_len = 0;
    if (FAILED(buffer->Lock(&raw, nullptr, &raw_len))) {
      DebugLog("OnPreviewSample: Lock failed, dropping frame");
      return;
    }
    // Without IMF2DBuffer the layout comes from the media type's default
    // stride requested in StartPreviewInternal.
    const LONG stride = preview_stride_ != 0 ? preview_stride_ : cur_w * 4;
    copied = pixel_utils::PackRowsFromContiguous(
        packed_frame_.data(), raw, raw_len, stride, cur_w, cur_h);
    if (!copied) {
      DebugLog("OnPreviewSample: Lock buffer smaller than stride * height, "
               "dropping frame");
    }
    buffer->Unlock();
  }

  if (!copied) return;

  BYTE* data = packed_frame_.data();

  // Snapshot for photo capture (BGRA; already mirrored by the capture
  // source effect when mirroring is on, like the preview).
  {
    std::lock_guard<std::mutex> lk(latest_frame_mutex_);
    latest_frame_.resize(packed_len);
    std::memcpy(latest_frame_.data(), data, packed_len);
  }

  // Square recordings are made from these frames.
  if (auto recorder = CurrentSquareRecorder()) {
    LONGLONG sample_time = 0;
    if (FAILED(sample->GetSampleTime(&sample_time))) {
      sample_time = MFGetSystemTime();
    }
    recorder->AddFrame(data, cur_w, cur_h, sample_time);
  }

  // Image stream gets the native ARGB32 bytes (BGRA in memory, matching the
  // reported ImageFormatGroup.bgra8888); the frame is then swapped in place to
  // the RGBA that Flutter's pixel buffer texture expects. PostImageStreamFrame
  // copies synchronously, so the swap cannot race with it.
  pixel_utils::EmitStreamFrameThenSwapToRgba(
      data, cur_w, cur_h, image_streaming_.load(),
      [&](const uint8_t* bgra) { PostImageStreamFrame(bgra, cur_w, cur_h); });

  // Update preview texture. Hold texture_mutex_ so an in-flight sample can't
  // deref a texture_ that DisposeInternal is freeing concurrently (see CRASH.md).
  {
    std::lock_guard<std::mutex> lk(texture_mutex_);
    if (!texture_) {
      DebugLog("OnPreviewSample: texture_ freed during teardown, dropping frame "
               "(dispose race caught)");
    } else if (!preview_paused_.load()) {
      texture_->Update(data, cur_w, cur_h);
      texture_registrar_->MarkTextureFrameAvailable(texture_id_);
    }
  }

  // First frame: complete pending initialization.
  if (!first_frame_received_.exchange(true)) {
    DebugLog("Camera::OnPreviewSample first frame " +
             std::to_string(cur_w) + "x" + std::to_string(cur_h));
    DebugLog("init-timing: +" + std::to_string(InitElapsedMs()) +
             "ms first frame received (init already completed at StartPreview)");

    // Cancel init timeout.
    {
      std::lock_guard<std::mutex> lk(init_timeout_cancel_mutex_);
      init_timeout_cancelled_ = true;
    }
    init_timeout_cancel_cv_.notify_one();

    {
      std::lock_guard<std::mutex> lk(state_mutex_);
      if (state_ == CameraState::kInitializing) state_ = CameraState::kRunning;
    }

    CompleteInit(true, "", cur_w, cur_h);
  }
}

// ============================================================================
// CompleteInit / FailAllPendingResults
// ============================================================================

void Camera::CompleteInit(bool success, const std::string& error,
                          int width, int height,
                          const std::string& error_code) {
  std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> r;
  {
    std::lock_guard<std::mutex> lk(pending_mutex_);
    r = std::move(pending_init_);
  }
  if (!r) return;

  if (success) {
    flutter::EncodableMap map{
        {flutter::EncodableValue("previewWidth"),
         flutter::EncodableValue(static_cast<double>(width))},
        {flutter::EncodableValue("previewHeight"),
         flutter::EncodableValue(static_cast<double>(height))},
        {flutter::EncodableValue("recordWidth"),
         flutter::EncodableValue(record_width_)},
        {flutter::EncodableValue("recordHeight"),
         flutter::EncodableValue(record_height_)},
        {flutter::EncodableValue("recordFps"),
         flutter::EncodableValue(record_fps_)},
        {flutter::EncodableValue("frameRateFixed"),
         flutter::EncodableValue(frame_rate_held_.load())},
    };
    {
      // The format the camera captures in (activeCaptureFormat), whether
      // the preset or CameraDesktopSettings.captureFormat selected it.
      std::lock_guard<std::mutex> lk(formats_mutex_);
      if (active_format_ >= 0 &&
          active_format_ < static_cast<int>(formats_.size())) {
        map[flutter::EncodableValue("captureFormat")] =
            flutter::EncodableValue(capture_formats::FormatToMap(
                formats_[static_cast<size_t>(active_format_)], active_fps_));
      }
    }
    r->Success(flutter::EncodableValue(map));
  } else {
    {
      std::lock_guard<std::mutex> lk(state_mutex_);
      if (state_ == CameraState::kInitializing)
        state_ = CameraState::kCreated;
    }
    r->Error(error_code, error);
  }
}

void Camera::FailAllPendingResults(const std::string& error) {
  std::lock_guard<std::mutex> lk(pending_mutex_);
  if (pending_init_) {
    pending_init_->Error("disposed", error);
    pending_init_.reset();
  }
  if (pending_start_record_) {
    pending_start_record_->Error("disposed", error);
    pending_start_record_.reset();
  }
  if (pending_stop_record_) {
    pending_stop_record_->Error("disposed", error);
    pending_stop_record_.reset();
  }
}

// ============================================================================
// Photo capture
// ============================================================================

void Camera::TakePicture(
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (state_ != CameraState::kRunning && state_ != CameraState::kPaused) {
      DebugLog("TakePicture: rejected, state=" + CameraStateStr(state_));
      result->Error("not_running", "Camera is not running");
      return;
    }
  }

  std::vector<uint8_t> frame_copy;
  int width, height;
  {
    std::lock_guard<std::mutex> lk(latest_frame_mutex_);
    if (latest_frame_.empty()) {
      DebugLog("TakePicture: rejected, no frame available");
      result->Error("no_frame", "No frame available for capture");
      return;
    }
    frame_copy = latest_frame_;
  }
  {
    width  = preview_width_;
    height = preview_height_;
  }

  DebugLog("TakePicture: capturing frame " + std::to_string(width) +
           "x" + std::to_string(height));

  auto* raw_result = result.release();
  const int camera_id = camera_id_;
  std::thread([camera_id, frame_copy = std::move(frame_copy), width, height,
               square = square_, raw_result]() mutable {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>>
        async_result(raw_result);

    if (square.size > 0) {
      frame_copy = square_crop::SquareCrop(square).Crop(
          frame_copy.data(), width, height, static_cast<size_t>(width) * 4);
      width = height = square.size;
    }

    // The frame is a preview frame, so it is mirrored exactly when the
    // preview is (the capture source effect did it).
    std::wstring path = PhotoHandler::GeneratePath(camera_id);
    DebugLog("TakePicture: writing to " + WstrToUtf8(path));
    std::string  write_error;
    if (PhotoHandler::Write(frame_copy.data(), width, height, path,
                            &write_error)) {
      DebugLog("TakePicture: write succeeded");
      async_result->Success(
          flutter::EncodableValue(WstrToUtf8(path)));
    } else {
      DebugLog("TakePicture: write failed: " + write_error);
      async_result->Error("capture_failed", write_error);
    }
    CoUninitialize();
  }).detach();
}

// ============================================================================
// Video recording
// ============================================================================

void Camera::StartVideoRecording(
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  {
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (state_ != CameraState::kRunning && state_ != CameraState::kPaused) {
      DebugLog("StartVideoRecording: rejected, state=" + CameraStateStr(state_));
      result->Error("not_running", "Camera is not running");
      return;
    }
  }

  if (is_recording_.load()) {
    DebugLog("StartVideoRecording: rejected, already recording");
    result->Error("already_recording", "Recording is already in progress");
    return;
  }

  // Unplugged since initialize: fail instead of recording without sound.
  if (!microphone_id_.empty() && !microphones::IsAvailable(microphone_id_)) {
    result->Error("microphone_unavailable",
                  "The microphone " + WstrToUtf8(microphone_id_) + " is gone");
    return;
  }

  if (square_.size > 0) {
    is_recording_ = true;
    {
      std::lock_guard<std::mutex> lk(pending_mutex_);
      pending_start_record_ = std::move(result);
    }
    StartSquareRecording();
    return;
  }

  if (!record_handler_) {
    record_handler_ = std::make_unique<RecordHandler>();
  } else if (!record_handler_->CanStart()) {
    DebugLog("StartVideoRecording: rejected, record_handler cannot start");
    result->Error("already_recording", "Recording cannot be started");
    return;
  }

  if (!capture_engine_ || !base_capture_media_type_) {
    result->Error("not_initialized", "Camera not fully initialized");
    return;
  }

  // Generate temp path.
  WCHAR temp_dir[MAX_PATH];
  GetTempPathW(MAX_PATH, temp_dir);
  auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  std::wostringstream ss;
  ss << temp_dir << L"camera_desktop_video_" << now << L".mp4";
  current_record_path_ = ss.str();

  const int effective_fps =
      (config_.target_fps > 0) ? config_.target_fps : (record_fps_ > 0 ? record_fps_ : 30);
  record_fps_ = effective_fps;
  active_record_bitrate_ = (config_.target_bitrate > 0)
      ? config_.target_bitrate
      : ComputeDefaultBitrate(record_width_, record_height_, effective_fps);

  DebugLog("StartVideoRecording: record=" + std::to_string(record_width_) +
           "x" + std::to_string(record_height_) + "@" +
           std::to_string(effective_fps) + "fps bitrate=" +
           std::to_string(active_record_bitrate_));

  HRESULT hr = record_handler_->InitRecordSink(
      capture_engine_.Get(), base_capture_media_type_.Get(),
      current_record_path_, config_.enable_audio, effective_fps,
      active_record_bitrate_, config_.audio_bitrate, !microphone_id_.empty());
  if (FAILED(hr)) {
    record_handler_.reset();
    result->Error("recording_failed",
                  "Failed to configure record sink: " + std::to_string(hr));
    return;
  }

  record_handler_->SetStarting();
  is_recording_ = true;

  {
    std::lock_guard<std::mutex> lk(pending_mutex_);
    pending_start_record_ = std::move(result);
  }

  hr = capture_engine_->StartRecord();
  if (FAILED(hr)) {
    DebugLog("StartVideoRecording: StartRecord failed " + HrToString(hr));
    is_recording_ = false;
    record_handler_.reset();
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> r;
    {
      std::lock_guard<std::mutex> lk(pending_mutex_);
      r = std::move(pending_start_record_);
    }
    if (r) r->Error("recording_failed", "Failed to start recording");
  }
}

void Camera::StopVideoRecording(
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  DebugLog("Camera::StopVideoRecording called");

  if (!is_recording_.load()) {
    DebugLog("StopVideoRecording: rejected, not currently recording");
    result->Error("not_recording", "No recording in progress");
    return;
  }
  if (square_.size > 0) {
    std::shared_ptr<SquareRecorder> recorder = TakeSquareRecorder();
    if (!recorder) {
      result->Error("not_recording", "Recording cannot be stopped");
      return;
    }
    {
      std::lock_guard<std::mutex> lk(pending_mutex_);
      pending_stop_record_ = std::move(result);
    }
    StopSquareRecording(std::move(recorder));
    return;
  }
  if (record_handler_ && !record_handler_->CanStop()) {
    DebugLog("StopVideoRecording: rejected, record_handler cannot stop");
    result->Error("not_recording", "Recording cannot be stopped");
    return;
  }

  if (record_handler_) record_handler_->SetStopping();

  {
    std::lock_guard<std::mutex> lk(pending_mutex_);
    pending_stop_record_ = std::move(result);
  }

  HRESULT hr = capture_engine_->StopRecord(TRUE, FALSE);
  if (FAILED(hr)) {
    DebugLog("StopVideoRecording: StopRecord failed " + HrToString(hr));
    is_recording_ = false;
    record_handler_.reset();
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> r;
    {
      std::lock_guard<std::mutex> lk(pending_mutex_);
      r = std::move(pending_stop_record_);
    }
    if (r) r->Error("recording_failed", "Failed to stop recording");
  }
}

std::shared_ptr<SquareRecorder> Camera::CurrentSquareRecorder() {
  std::lock_guard<std::mutex> lk(square_recorder_mutex_);
  return square_recorder_;
}

std::shared_ptr<SquareRecorder> Camera::TakeSquareRecorder() {
  std::lock_guard<std::mutex> lk(square_recorder_mutex_);
  return std::exchange(square_recorder_, nullptr);
}

// On its own thread: opening the microphone can take a while.
void Camera::StartSquareRecording() {
  SquareRecorder::Options options;
  WCHAR temp_dir[MAX_PATH];
  GetTempPathW(MAX_PATH, temp_dir);
  std::wostringstream ss;
  ss << temp_dir << L"camera_desktop_video_"
     << std::chrono::steady_clock::now().time_since_epoch().count() << L".mp4";
  options.path = ss.str();
  options.square = square_;
  options.fps = config_.target_fps > 0 ? config_.target_fps
                                       : (record_fps_ > 0 ? record_fps_ : 30);
  options.video_bitrate =
      config_.target_bitrate > 0
          ? config_.target_bitrate
          : ComputeDefaultBitrate(square_.size, square_.size, options.fps);
  options.enable_audio = config_.enable_audio;
  options.microphone_id = microphone_id_;
  options.audio_bitrate = config_.audio_bitrate;
  // Weak: the camera owns the recorder.
  options.on_microphone_lost = [weak = weak_from_this()](HRESULT hr) {
    if (auto camera = weak.lock()) {
      camera->SendError(
          "The microphone stopped, the recording goes on without sound: " +
          HrToString(hr));
    }
  };

  std::shared_ptr<Camera> self = shared_from_this();
  std::thread([self, options = std::move(options)]() mutable {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    auto recorder = std::make_shared<SquareRecorder>(std::move(options));
    const HRESULT hr = recorder->Start();
    DebugLog("StartSquareRecording: " + HrToString(hr));
    if (SUCCEEDED(hr)) {
      std::lock_guard<std::mutex> lk(self->square_recorder_mutex_);
      // DisposeInternal takes it out after leaving the running states, so a
      // recorder is never left behind.
      if (!self->IsDisposedOrDisposing()) self->square_recorder_ = recorder;
    } else {
      self->is_recording_ = false;
    }
    recorder.reset();

    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> r;
    {
      std::lock_guard<std::mutex> lk(self->pending_mutex_);
      r = std::move(self->pending_start_record_);
    }
    if (r && SUCCEEDED(hr)) {
      r->Success(flutter::EncodableValue(nullptr));
    } else if (r) {
      r->Error("recording_failed", "Failed to start recording");
    }
    CoUninitialize();
  }).detach();
}

// On its own thread: finishing the file waits for the encoder.
void Camera::StopSquareRecording(std::shared_ptr<SquareRecorder> recorder) {
  std::shared_ptr<Camera> self = shared_from_this();
  std::thread([self, recorder = std::move(recorder)]() mutable {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const HRESULT hr = recorder->Finish();
    const SquareRecorder::Options options = recorder->options();
    recorder.reset();
    self->is_recording_ = false;

    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> r;
    {
      std::lock_guard<std::mutex> lk(self->pending_mutex_);
      r = std::move(self->pending_stop_record_);
    }
    if (r && FAILED(hr)) {
      r->Error("recording_failed", "Failed to stop recording");
    } else if (r) {
      r->Success(flutter::EncodableValue(flutter::EncodableMap{
          {flutter::EncodableValue("path"),
           flutter::EncodableValue(WstrToUtf8(options.path))},
          {flutter::EncodableValue("width"),
           flutter::EncodableValue(options.square.size)},
          {flutter::EncodableValue("height"),
           flutter::EncodableValue(options.square.size)},
          {flutter::EncodableValue("fps"),
           flutter::EncodableValue(options.fps)},
          {flutter::EncodableValue("bitrate"),
           flutter::EncodableValue(options.video_bitrate)},
      }));
    }
    CoUninitialize();
  }).detach();
}

// ============================================================================
// Image stream
// ============================================================================

void Camera::StartImageStream() {
  DebugLog("Camera::StartImageStream camera_id=" + std::to_string(camera_id_));
  std::lock_guard<std::mutex> lk(image_stream_thread_mutex_);
  if (image_stream_join_thread_.joinable()) image_stream_join_thread_.join();
  if (image_stream_thread_.joinable()) return;
  // Fresh counter per stream session, so a task dropped by a previous session
  // can never leave the in-flight count stuck at its cap.
  image_stream_in_flight_ = std::make_shared<std::atomic<int>>(0);
  image_stream_running_ = true;
  image_streaming_      = true;
  image_stream_thread_  = std::thread(&Camera::ImageStreamLoop, this);
}

void Camera::StopImageStream() {
  DebugLog("Camera::StopImageStream camera_id=" + std::to_string(camera_id_));
  image_streaming_      = false;
  image_stream_running_ = false;
  image_stream_cv_.notify_all();
  std::lock_guard<std::mutex> lk(image_stream_thread_mutex_);
  if (!image_stream_thread_.joinable()) return;
  if (image_stream_join_thread_.joinable()) return;
  image_stream_join_thread_ = std::thread([this]() {
    if (image_stream_thread_.joinable()) image_stream_thread_.join();
    image_stream_thread_ = std::thread{};
  });
}

void* Camera::GetImageStreamBuffer() {
  std::lock_guard<std::mutex> lk(image_stream_ffi_mutex_);
  return image_stream_buffer_;
}

void Camera::RegisterImageStreamCallback(void (*callback)(int32_t)) {
  std::lock_guard<std::mutex> lk(image_stream_ffi_mutex_);
  image_stream_callback_ = callback;
}

void Camera::UnregisterImageStreamCallback() {
  std::lock_guard<std::mutex> lk(image_stream_ffi_mutex_);
  image_stream_callback_ = nullptr;
}

void Camera::PostImageStreamFrame(const uint8_t* data, int width, int height) {
  const size_t bgra_size = static_cast<size_t>(width) * height * 4;
  const pixel_utils::StreamFormat stream_format = stream_format_.load();
  const bool nv12 = pixel_utils::IsNv12(stream_format);
  void (*cb)(int32_t) = nullptr;

  {
    std::lock_guard<std::mutex> lk(image_stream_ffi_mutex_);
    if (image_stream_callback_) {
      // NV12 (ImageFormatGroup.yuv420): a Y plane of width bytes per row,
      // then interleaved CbCr at half resolution, rounded up for odd sizes.
      const size_t frame_size =
          nv12 ? pixel_utils::Nv12FrameSize(width, height) : bgra_size;
      const size_t total_size = offsetof(ImageStreamBuffer, pixels) + frame_size;
      if (image_stream_buffer_size_ < total_size) {
        free(image_stream_buffer_);
        image_stream_buffer_ =
            static_cast<ImageStreamBuffer*>(malloc(total_size));
        image_stream_buffer_size_ = total_size;
      }
      auto* buf     = image_stream_buffer_;
      // Dart reads this buffer without taking the mutex. It re-checks ready
      // and sequence after copying and drops the frame if either changed, so
      // ready=0 must become visible before any pixel write, and every write
      // must be visible before ready=1.
      buf->ready    = 0;
      std::atomic_thread_fence(std::memory_order_release);
      if (nv12) {
        const int y_stride = pixel_utils::Nv12LumaStride(width);
        const int uv_stride = pixel_utils::Nv12ChromaStride(width);
        pixel_utils::ConvertBgraToNv12(
            buf->pixels, y_stride,
            buf->pixels + static_cast<size_t>(y_stride) * height, uv_stride,
            data, width * 4, width, height,
            stream_format == pixel_utils::StreamFormat::kNv12FullRange);
        buf->bytes_per_row        = y_stride;
        buf->plane1_bytes_per_row = uv_stride;
      } else {
        std::memcpy(buf->pixels, data, bgra_size);
        buf->bytes_per_row        = width * 4;
        buf->plane1_bytes_per_row = 0;
      }
      buf->width        = width;
      buf->height       = height;
      buf->format       = pixel_utils::FfiFormatCode(stream_format);
      buf->sequence     = ++image_stream_sequence_;
      std::atomic_thread_fence(std::memory_order_release);
      buf->ready        = 1;
      cb = image_stream_callback_;
    }
  }

  if (cb) {
    cb(camera_id_);
  } else {
    // The capture thread only copies; ImageStreamLoop converts to NV12.
    std::lock_guard<std::mutex> lk(image_stream_mutex_);
    image_stream_slot_.data.assign(data, data + bgra_size);
    image_stream_slot_.width  = width;
    image_stream_slot_.height = height;
    image_stream_slot_.format = stream_format;
    image_stream_slot_.dirty  = true;
    image_stream_cv_.notify_one();
  }
}

namespace {

// The MethodChannel arguments of one fallback frame: `bytes` for BGRA, or
// `formatCode` and two `planes` for NV12, as macOS sends them.
flutter::EncodableMap ImageStreamFrameArgs(int camera_id, int width,
                                           int height,
                                           pixel_utils::StreamFormat format,
                                           std::vector<uint8_t> bgra) {
  using flutter::EncodableValue;
  flutter::EncodableMap args{
      {EncodableValue("cameraId"), EncodableValue(camera_id)},
      {EncodableValue("width"), EncodableValue(width)},
      {EncodableValue("height"), EncodableValue(height)},
  };
  if (!pixel_utils::IsNv12(format)) {
    args[EncodableValue("bytes")] = EncodableValue(std::move(bgra));
    return args;
  }
  const int y_stride = pixel_utils::Nv12LumaStride(width);
  const int uv_stride = pixel_utils::Nv12ChromaStride(width);
  const int uv_height = pixel_utils::Nv12ChromaHeight(height);
  std::vector<uint8_t> y(static_cast<size_t>(y_stride) * height);
  std::vector<uint8_t> uv(static_cast<size_t>(uv_stride) * uv_height);
  pixel_utils::ConvertBgraToNv12(
      y.data(), y_stride, uv.data(), uv_stride, bgra.data(), width * 4, width,
      height, format == pixel_utils::StreamFormat::kNv12FullRange);
  auto plane = [](std::vector<uint8_t> bytes, int bytes_per_row, int w,
                  int h) {
    return EncodableValue(flutter::EncodableMap{
        {EncodableValue("bytes"), EncodableValue(std::move(bytes))},
        {EncodableValue("bytesPerRow"), EncodableValue(bytes_per_row)},
        {EncodableValue("width"), EncodableValue(w)},
        {EncodableValue("height"), EncodableValue(h)},
    });
  };
  args[EncodableValue("formatCode")] =
      EncodableValue(pixel_utils::Nv12FormatCode(format));
  args[EncodableValue("planes")] = EncodableValue(flutter::EncodableList{
      plane(std::move(y), y_stride, width, height),
      plane(std::move(uv), uv_stride, (width + 1) / 2, uv_height),
  });
  return args;
}

}  // namespace

void Camera::ImageStreamLoop() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  auto* channel = channel_;
  const int camera_id = camera_id_;
  auto in_flight = image_stream_in_flight_;
  // Cap on frames posted to the platform thread but not yet delivered. Beyond
  // it frames are dropped, so a stalled UI thread cannot queue unbounded copies.
  constexpr int kMaxInFlightFrames = 2;

  while (image_stream_running_.load()) {
    ImageStreamSlot local;
    {
      std::unique_lock<std::mutex> lk(image_stream_mutex_);
      image_stream_cv_.wait(lk, [this] {
        return image_stream_slot_.dirty || !image_stream_running_.load();
      });
      if (!image_stream_running_.load()) break;
      local = std::move(image_stream_slot_);
      image_stream_slot_.dirty = false;
    }

    if (in_flight->load() >= kMaxInFlightFrames) continue;
    in_flight->fetch_add(1);

    // Converted here, off the capture thread, like the BGRA copy before.
    auto args = std::make_shared<flutter::EncodableMap>(ImageStreamFrameArgs(
        camera_id, local.width, local.height, local.format,
        std::move(local.data)));

    platform_task_poster_(
        [channel, in_flight, args]() mutable {
          in_flight->fetch_sub(1);
          channel->InvokeMethod(
              "imageStreamFrame",
              std::make_unique<flutter::EncodableValue>(std::move(*args)));
        }, "imageStreamFrame");
  }

  CoUninitialize();
}

// ============================================================================
// Preview control
// ============================================================================

void Camera::PausePreview() {
  DebugLog("Camera::PausePreview camera_id=" + std::to_string(camera_id_));
  preview_paused_ = true;
  std::lock_guard<std::mutex> lk(state_mutex_);
  if (state_ == CameraState::kRunning) state_ = CameraState::kPaused;
}

void Camera::ResumePreview() {
  DebugLog("Camera::ResumePreview camera_id=" + std::to_string(camera_id_));
  preview_paused_ = false;
  std::lock_guard<std::mutex> lk(state_mutex_);
  if (state_ == CameraState::kPaused) state_ = CameraState::kRunning;
}

// ============================================================================
// Error
// ============================================================================

void Camera::SendError(const std::string& description) {
  auto* channel = channel_;
  int camera_id = camera_id_;
  platform_task_poster_([channel, camera_id, description]() {
    channel->InvokeMethod(
        "cameraError",
        std::make_unique<flutter::EncodableValue>(flutter::EncodableMap{
            {flutter::EncodableValue("cameraId"),
             flutter::EncodableValue(camera_id)},
            {flutter::EncodableValue("description"),
             flutter::EncodableValue(description)},
        }));
  }, "cameraError");
}

// ============================================================================
// Dispose
// ============================================================================

bool Camera::IsDisposedOrDisposing() const {
  std::lock_guard<std::mutex> lk(state_mutex_);
  return state_ == CameraState::kDisposing ||
         state_ == CameraState::kDisposed;
}

void Camera::DisposeAsync(std::function<void()> on_done) {
  DebugLog("Camera::DisposeAsync camera_id=" + std::to_string(camera_id_));
  std::lock_guard<std::mutex> lk(dispose_mutex_);
  {
    std::lock_guard<std::mutex> state_lk(state_mutex_);
    if (state_ == CameraState::kDisposed) {
      if (on_done) on_done();
      return;
    }
    if (state_ == CameraState::kDisposing) {
      if (on_done) dispose_callbacks_.push_back(std::move(on_done));
      return;
    }
    state_ = CameraState::kDisposing;
  }
  if (on_done) dispose_callbacks_.push_back(std::move(on_done));

  std::shared_ptr<Camera> self = shared_from_this();
  dispose_thread_ = std::thread([self]() { self->DisposeInternal(); });
}

void Camera::HoldFrameRate(IMFMediaSource* source) {
  // A retried Initialize: set back what an earlier attempt changed first, so
  // its original value isn't lost.
  ReleaseFrameRate();
  if (!fixed_frame_rate_requested_.load()) return;
  std::lock_guard<std::mutex> lk(frame_rate_mutex_);
  auto_exposure_priority_ = OpenAutoExposurePriority(source);
  if (!auto_exposure_priority_) {
    DebugLog("HoldFrameRate: fixedFrameRate not held (no IKsControl)");
    return;
  }
  frame_rate_hold_ = frame_rate_hold::Hold(*auto_exposure_priority_);
  frame_rate_held_.store(frame_rate_hold_.held);
  DebugLog(std::string("HoldFrameRate: fixedFrameRate ") +
           (frame_rate_hold_.held ? "held" : "not held") +
           " (auto exposure priority " +
           (frame_rate_hold_.changed  ? "set to 0"
            : frame_rate_hold_.held   ? "already 0"
                                      : "not available") +
           ")");
}

void Camera::ReleaseFrameRate() {
  std::lock_guard<std::mutex> lk(frame_rate_mutex_);
  frame_rate_held_.store(false);
  if (auto_exposure_priority_ && frame_rate_hold_.changed) {
    const bool restored =
        frame_rate_hold::Release(*auto_exposure_priority_, frame_rate_hold_);
    DebugLog(std::string("ReleaseFrameRate: auto exposure priority ") +
             (restored ? "set back to " : "could not be set back to ") +
             std::to_string(frame_rate_hold_.original));
  }
  frame_rate_hold_ = frame_rate_hold::HoldResult();
  auto_exposure_priority_.reset();
}

void Camera::DisposeInternal() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  DebugLog("Camera::DisposeInternal begin");

  // Cancel init timeout so it doesn't fire after we've disposed.
  {
    std::lock_guard<std::mutex> lk(init_timeout_cancel_mutex_);
    init_timeout_cancelled_ = true;
  }
  init_timeout_cancel_cv_.notify_one();
  if (init_timeout_thread_.joinable()) init_timeout_thread_.join();

  // Fail any outstanding pending results.
  FailAllPendingResults("Camera disposed");

  // Stop recording (non-finalizing, we don't care about the output file).
  TakeSquareRecorder().reset();
  if (is_recording_.load() && capture_engine_ && square_.size == 0) {
    is_recording_ = false;
    HRESULT stop_rec_hr = capture_engine_->StopRecord(FALSE, FALSE);
    if (FAILED(stop_rec_hr)) {
      DebugLog("DisposeInternal: StopRecord failed " + HrToString(stop_rec_hr));
    }
    record_handler_.reset();
  }

  // Stop preview and release engine.
  if (capture_engine_) {
    HRESULT stop_prev_hr = capture_engine_->StopPreview();
    if (FAILED(stop_prev_hr)) {
      DebugLog("DisposeInternal: StopPreview failed " + HrToString(stop_prev_hr));
    }
    // While the engine still holds the source open.
    ReleaseFrameRate();
    capture_engine_.Reset();
  }
  ReleaseFrameRate();

  preview_sink_.Reset();
  {
    std::lock_guard<std::mutex> lk(mirror_mutex_);
    mirror_effects_.clear();
  }
  base_preview_media_type_.Reset();
  base_capture_media_type_.Reset();
  dxgi_device_manager_.Reset();
  dx11_device_.Reset();

  // Image stream shutdown.
  StopImageStream();
  {
    std::lock_guard<std::mutex> lk(image_stream_thread_mutex_);
    if (image_stream_join_thread_.joinable())
      image_stream_join_thread_.join();
  }
  {
    std::lock_guard<std::mutex> lk(image_stream_ffi_mutex_);
    image_stream_callback_ = nullptr;
    if (image_stream_buffer_) {
      free(image_stream_buffer_);
      image_stream_buffer_      = nullptr;
      image_stream_buffer_size_ = 0;
    }
  }

  // Texture teardown. Two hazards, both guarded here (see CRASH.md):
  //   1) texture_mutex_ stops an in-flight OnPreviewSample (MF thread) from using
  //      texture_ while we drop it.
  //   2) Flutter's UnregisterTexture is ASYNC: it posts the real removal to the
  //      raster thread, which can still invoke the pixel-buffer callback on the
  //      CameraTexture afterward. So we must NOT destroy it synchronously. Instead
  //      unregister with a completion callback and keep the object alive (via a
  //      captured shared_ptr) until Flutter confirms removal on the raster thread.
  {
    std::lock_guard<std::mutex> lk(texture_mutex_);
    if (texture_) {
      std::shared_ptr<CameraTexture> keepalive = texture_;
      texture_->UnregisterAsync([keepalive]() mutable {
        // Runs on the raster thread once Flutter has removed the texture. Releasing
        // the captured shared_ptr here is what makes destroying CameraTexture safe.
        keepalive.reset();
      });
      texture_.reset();
    }
  }

  {
    auto* channel = channel_;
    int camera_id = camera_id_;
    platform_task_poster_([channel, camera_id]() {
      channel->InvokeMethod(
          "cameraClosing",
          std::make_unique<flutter::EncodableValue>(flutter::EncodableMap{
              {flutter::EncodableValue("cameraId"),
               flutter::EncodableValue(camera_id)},
          }));
    }, "cameraClosing");
  }

  {
    std::lock_guard<std::mutex> lk(state_mutex_);
    state_ = CameraState::kDisposed;
  }

  std::vector<std::function<void()>> callbacks;
  {
    std::lock_guard<std::mutex> lk(dispose_mutex_);
    callbacks.swap(dispose_callbacks_);
  }
  for (auto& cb : callbacks) {
    if (cb) cb();
  }

  DebugLog("Camera::DisposeInternal done");
  CoUninitialize();
}

void Camera::Dispose() {
  DisposeAsync(nullptr);
  std::thread dispose_thread;
  {
    std::lock_guard<std::mutex> lk(dispose_mutex_);
    if (dispose_thread_.joinable()) {
      dispose_thread = std::move(dispose_thread_);
    }
  }
  if (dispose_thread.joinable()) {
    if (dispose_thread.get_id() == std::this_thread::get_id()) {
      dispose_thread.detach();
    } else {
      dispose_thread.join();
    }
  }
}
