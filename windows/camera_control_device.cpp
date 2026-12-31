#include "camera_control_device.h"

#include <mfapi.h>
#include <strmif.h>
#include <wrl/client.h>

#include <map>
#include <utility>
#include <vector>

#include "fake_camera_source.h"
#include "logging.h"

using Microsoft::WRL::ComPtr;

namespace camera_controls {

namespace {

static_assert(kAuto == CameraControl_Flags_Auto &&
              kManual == CameraControl_Flags_Manual &&
              kAuto == VideoProcAmp_Flags_Auto &&
              kManual == VideoProcAmp_Flags_Manual);

constexpr DWORD kRepeatAfterMs = 30;
// A camera that hangs can take seconds for each request. Nothing is repeated
// after this long.
constexpr ULONGLONG kPatienceMs = 2000;

Answer AnswerOf(HRESULT hr) {
  if (SUCCEEDED(hr)) return Answer::kOk;
  if (hr == E_NOTIMPL || hr == E_NOINTERFACE ||
      hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) ||
      hr == HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND)) {
    return Answer::kNone;
  }
  DebugLog("camera control request failed " + HrToString(hr));
  return Answer::kFailed;
}

long ProcAmpProperty(Property property) {
  switch (property) {
    case Property::kGain:         return VideoProcAmp_Gain;
    case Property::kBrightness:   return VideoProcAmp_Brightness;
    case Property::kContrast:     return VideoProcAmp_Contrast;
    case Property::kGamma:        return VideoProcAmp_Gamma;
    case Property::kSharpness:    return VideoProcAmp_Sharpness;
    case Property::kBacklight:    return VideoProcAmp_BacklightCompensation;
    case Property::kWhiteBalance: return VideoProcAmp_WhiteBalance;
    case Property::kExposure:     break;  // IAMCameraControl's
  }
  return -1;
}

class SourceDevice : public Device {
 public:
  // With |lock|, the source is this device's own, and shut down with it.
  SourceDevice(ComPtr<IMFMediaSource> source,
               std::unique_lock<std::mutex> lock)
      : lock_(std::move(lock)), source_(std::move(source)) {
    source_.As(&camera_control_);
    source_.As(&proc_amp_);
  }

  ~SourceDevice() override {
    camera_control_.Reset();
    proc_amp_.Reset();
    if (lock_.owns_lock()) source_->Shutdown();
  }

  bool HasControls() const { return camera_control_ || proc_amp_; }

  Answer GetRange(Property property, Range* range) override {
    long minimum = 0, maximum = 0, step = 0, standard = 0, caps = 0;
    HRESULT hr = E_NOINTERFACE;
    if (property == Property::kExposure) {
      if (camera_control_) {
        hr = camera_control_->GetRange(CameraControl_Exposure, &minimum,
                                       &maximum, &step, &standard, &caps);
      }
    } else if (proc_amp_) {
      hr = proc_amp_->GetRange(ProcAmpProperty(property), &minimum, &maximum,
                               &step, &standard, &caps);
    }
    *range = {minimum, maximum, step, standard, caps};
    return AnswerOf(hr);
  }

  Answer Get(Property property, Setting* setting) override {
    long value = 0, flags = 0;
    HRESULT hr = E_NOINTERFACE;
    if (property == Property::kExposure) {
      if (camera_control_) {
        hr = camera_control_->Get(CameraControl_Exposure, &value, &flags);
      }
    } else if (proc_amp_) {
      hr = proc_amp_->Get(ProcAmpProperty(property), &value, &flags);
    }
    *setting = {value, flags};
    return AnswerOf(hr);
  }

  Answer Set(Property property, const Setting& setting) override {
    HRESULT hr = E_NOINTERFACE;
    if (property == Property::kExposure) {
      if (camera_control_) {
        hr = camera_control_->Set(CameraControl_Exposure, setting.value,
                                  setting.flags);
      }
    } else if (proc_amp_) {
      hr = proc_amp_->Set(ProcAmpProperty(property), setting.value,
                          setting.flags);
    }
    return AnswerOf(hr);
  }

  bool Wait() override {
    if (GetTickCount64() - opened_ >= kPatienceMs) return false;
    Sleep(kRepeatAfterMs);
    return true;
  }

 private:
  std::unique_lock<std::mutex> lock_;
  ComPtr<IMFMediaSource> source_;
  ComPtr<IAMCameraControl> camera_control_;
  ComPtr<IAMVideoProcAmp> proc_amp_;
  const ULONGLONG opened_ = GetTickCount64();
};

struct RunningSource {
  const void* owner;
  std::wstring symbolic_link;
  ComPtr<IMFMediaSource> source;
};

struct Sources {
  std::mutex mutex;
  std::vector<RunningSource> running;
  // One for every camera asked for. References to them stay valid.
  std::map<std::wstring, std::mutex> locks;
};

// Never freed: a camera's threads can outlive the plugin.
Sources& AllSources() {
  static Sources* const sources = new Sources();
  return *sources;
}

// The source of a running camera, unless it is shut down.
ComPtr<IMFMediaSource> FindRunningSource(const std::wstring& symbolic_link) {
  Sources& sources = AllSources();
  std::lock_guard<std::mutex> lock(sources.mutex);
  for (const RunningSource& running : sources.running) {
    DWORD characteristics = 0;
    if (running.symbolic_link == symbolic_link &&
        SUCCEEDED(running.source->GetCharacteristics(&characteristics))) {
      return running.source;
    }
  }
  return nullptr;
}

HRESULT CreateSource(const std::wstring& symbolic_link,
                     IMFMediaSource** source) {
#ifdef CAMERA_DESKTOP_FAKE_CAMERA
  if (symbolic_link == kFakeCameraSymbolicLink) {
    return CreateFakeCameraSource(source);
  }
#endif
  ComPtr<IMFAttributes> attrs;
  HRESULT hr = MFCreateAttributes(&attrs, 2);
  if (FAILED(hr)) return hr;
  hr = attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                      MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
  if (FAILED(hr)) return hr;
  hr = attrs->SetString(
      MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
      symbolic_link.c_str());
  if (FAILED(hr)) return hr;
  return MFCreateDeviceSource(attrs.Get(), source);
}

}  // namespace

std::unique_lock<std::mutex> LockCamera(const std::wstring& symbolic_link) {
  Sources& sources = AllSources();
  std::mutex* camera = nullptr;
  {
    std::lock_guard<std::mutex> lock(sources.mutex);
    camera = &sources.locks[symbolic_link];
  }
  return std::unique_lock<std::mutex>(*camera);
}

void AddRunningSource(const void* owner, const std::wstring& symbolic_link,
                      IMFMediaSource* source) {
  RemoveRunningSource(owner);
  Sources& sources = AllSources();
  std::lock_guard<std::mutex> lock(sources.mutex);
  sources.running.push_back({owner, symbolic_link, source});
}

void RemoveRunningSource(const void* owner) {
  std::vector<RunningSource> removed;  // released without the lock
  Sources& sources = AllSources();
  std::lock_guard<std::mutex> lock(sources.mutex);
  std::vector<RunningSource> kept;
  for (RunningSource& running : sources.running) {
    (running.owner == owner ? removed : kept).push_back(std::move(running));
  }
  sources.running.swap(kept);
}

std::unique_ptr<Device> OpenDevice(const std::wstring& symbolic_link) {
  std::unique_lock<std::mutex> lock = LockCamera(symbolic_link);
  ComPtr<IMFMediaSource> source = FindRunningSource(symbolic_link);
  if (source) {
    lock.unlock();
  } else {
    const HRESULT hr = CreateSource(symbolic_link, &source);
    if (FAILED(hr)) {
      DebugLog("OpenDevice: could not open the camera " + HrToString(hr));
      return nullptr;
    }
  }
  auto device =
      std::make_unique<SourceDevice>(std::move(source), std::move(lock));
  if (!device->HasControls()) return nullptr;
  return device;
}

}  // namespace camera_controls
