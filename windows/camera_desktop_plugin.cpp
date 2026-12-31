#include "camera_desktop_plugin.h"

#include "include/camera_desktop/camera_desktop_plugin.h"

#include <flutter/method_channel.h>
#include <flutter/plugin_registrar_windows.h>
#include <flutter/standard_method_codec.h>
#include <mfapi.h>
#include <objbase.h>

#include <memory>
#include <string>
#include <thread>
#include <cstdint>
#include <utility>
#include <vector>

#include "camera_control_device.h"
#include "capture_formats.h"
#include "device_enumerator.h"
#include "logging.h"
#include "microphones.h"

CameraDesktopPlugin* CameraDesktopPlugin::instance_ = nullptr;

// ---------------------------------------------------------------------------
// TaskDispatcher
// ---------------------------------------------------------------------------

static const UINT kWmTask = WM_APP + 100;
static const wchar_t kTaskWndClass[] = L"CameraDesktopTaskDispatcher";

TaskDispatcher::TaskDispatcher() {
  WNDCLASSEX wc = {};
  wc.cbSize        = sizeof(wc);
  wc.lpfnWndProc   = &TaskDispatcher::WndProc;
  wc.hInstance     = GetModuleHandle(nullptr);
  wc.lpszClassName = kTaskWndClass;
  RegisterClassEx(&wc);  // Ignore failure; already-registered is fine.

  hwnd_ = CreateWindowEx(0, kTaskWndClass, nullptr, 0,
                         0, 0, 0, 0, HWND_MESSAGE, nullptr,
                         GetModuleHandle(nullptr), nullptr);
  platform_thread_id_ = GetCurrentThreadId();
  DebugLog("TaskDispatcher: created on platform thread=" +
           std::to_string(platform_thread_id_) +
           " hwnd=" + (hwnd_ ? "ok" : "FAILED"));
}

struct TaskDispatcherItem {
  std::function<void()> task;
  std::string tag;
  DWORD caller_thread_id;
};

TaskDispatcher::~TaskDispatcher() = default;

void TaskDispatcher::Close() {
  HWND hwnd = nullptr;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    std::swap(hwnd, hwnd_);
  }
  if (!hwnd) return;
  MSG msg;
  bool quit = false;
  int exit_code = 0;
  while (PeekMessage(&msg, hwnd, kWmTask, kWmTask, PM_REMOVE)) {
    if (msg.message == WM_QUIT) {  // The app's: comes whatever is asked for.
      quit = true;
      exit_code = static_cast<int>(msg.wParam);
      continue;
    }
    delete reinterpret_cast<TaskDispatcherItem*>(msg.lParam);
  }
  if (quit) PostQuitMessage(exit_code);
  DestroyWindow(hwnd);
}

void TaskDispatcher::Post(std::function<void()> task, const char* tag) {
  std::lock_guard<std::mutex> lk(mutex_);
  if (!hwnd_) {
    DebugLog("TaskDispatcher::Post DROPPED (no hwnd) tag=" +
             std::string(tag ? tag : "?") +
             " thread=" + std::to_string(GetCurrentThreadId()));
    return;
  }
  auto* item = new TaskDispatcherItem{
      std::move(task),
      tag ? tag : "?",
      GetCurrentThreadId()};
  if (!PostMessage(hwnd_, kWmTask, 0, reinterpret_cast<LPARAM>(item))) {
    DebugLog("TaskDispatcher::Post PostMessage FAILED tag=" + item->tag +
             " thread=" + std::to_string(item->caller_thread_id));
    delete item;
  }
}

LRESULT CALLBACK TaskDispatcher::WndProc(HWND hwnd, UINT msg,
                                          WPARAM wparam, LPARAM lparam) {
  if (msg == kWmTask) {
    auto* item = reinterpret_cast<TaskDispatcherItem*>(lparam);
    DWORD exec_thread = GetCurrentThreadId();
    // Only log non-imageStreamFrame to avoid 30fps spam.
    if (item->tag != std::string("imageStreamFrame")) {
      DebugLog("TaskDispatcher dispatch tag=" + item->tag +
               " posted-from-thread=" + std::to_string(item->caller_thread_id) +
               " executing-on-thread=" + std::to_string(exec_thread));
    }
    item->task();
    delete item;
    return 0;
  }
  return DefWindowProc(hwnd, msg, wparam, lparam);
}

int64_t camera_desktop_ffi_register_stream_handle(Camera* camera);
void camera_desktop_ffi_release_stream_handle(int64_t stream_handle);
void camera_desktop_ffi_release_handles_for_camera(Camera* camera);

// ---------------------------------------------------------------------------
// C export, called by generated_plugin_registrant.cc
// ---------------------------------------------------------------------------

void CameraDesktopPluginRegisterWithRegistrar(
    FlutterDesktopPluginRegistrarRef registrar) {
  CameraDesktopPlugin::RegisterWithRegistrar(
      flutter::PluginRegistrarManager::GetInstance()
          ->GetRegistrar<flutter::PluginRegistrarWindows>(registrar));
}

// ---------------------------------------------------------------------------
// Plugin registration
// ---------------------------------------------------------------------------

// static
void CameraDesktopPlugin::RegisterWithRegistrar(
    flutter::PluginRegistrarWindows* registrar) {
  // One-time Media Foundation startup (reference-counted internally).
  MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
  const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

  auto channel = std::make_unique<flutter::MethodChannel<flutter::EncodableValue>>(
      registrar->messenger(), "plugins.flutter.io/camera_desktop",
      &flutter::StandardMethodCodec::GetInstance());

  auto plugin = std::make_unique<CameraDesktopPlugin>(registrar,
                                                       std::move(channel));
  plugin->should_co_uninitialize_ = (co_hr == S_OK || co_hr == S_FALSE);
  instance_ = plugin.get();

  plugin->channel_->SetMethodCallHandler(
      [plugin_ptr = plugin.get()](const auto& call, auto result) {
        plugin_ptr->HandleMethodCall(call, std::move(result));
      });

  registrar->AddPlugin(std::move(plugin));
}

CameraDesktopPlugin::CameraDesktopPlugin(
    flutter::PluginRegistrarWindows* registrar,
    std::unique_ptr<flutter::MethodChannel<flutter::EncodableValue>> channel)
    : registrar_(registrar),
      channel_(std::move(channel)),
      task_dispatcher_(std::make_shared<TaskDispatcher>()),
      control_worker_(std::make_unique<camera_controls::Worker>(
          camera_controls::Worker::System{
              &camera_controls::OpenDevice,
              [] { CoInitializeEx(nullptr, COINIT_MULTITHREADED); },
              [] { CoUninitialize(); }})) {}

CameraDesktopPlugin::~CameraDesktopPlugin() {
  instance_ = nullptr;
  // The engine is gone already: nothing may be answered from here on.
  control_worker_->CancelRequests();
  {
    std::lock_guard<std::mutex> lk(cameras_mutex_);
    for (auto& [id, camera] : cameras_) {
      camera_desktop_ffi_release_handles_for_camera(camera.get());
      camera->Dispose();
    }
    cameras_.clear();
  }
  // Waits until every camera control the app changed is set back.
  control_worker_->Close();
  task_dispatcher_->Close();
  MFShutdown();
  if (should_co_uninitialize_) {
    CoUninitialize();
  }
}

// ---------------------------------------------------------------------------
// Method dispatch
// ---------------------------------------------------------------------------

void CameraDesktopPlugin::HandleMethodCall(
    const flutter::MethodCall<flutter::EncodableValue>& call,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  const std::string& method = call.method_name();
  const flutter::EncodableMap* args =
      std::get_if<flutter::EncodableMap>(call.arguments());
  const flutter::EncodableMap empty_args;
  const flutter::EncodableMap& safe_args = args ? *args : empty_args;

  if (method == "availableCameras") {
    HandleAvailableCameras(std::move(result));
  } else if (method == "availableMicrophones") {
    HandleAvailableMicrophones(std::move(result));
  } else if (method == "getPlatformCapabilities") {
    HandleGetPlatformCapabilities(std::move(result));
  } else if (method == "supportsCaptureFormatSelection") {
    // Every Media Foundation camera lists its device media types.
    result->Success(flutter::EncodableValue(true));
  } else if (method == "availableCaptureFormats") {
    HandleAvailableCaptureFormats(safe_args, std::move(result));
  } else if (method == "cameraControls") {
    HandleCameraControls(safe_args, std::move(result));
  } else if (method == "setCameraControl") {
    HandleSetCameraControl(safe_args, std::move(result));
  } else if (method == "setCameraControls") {
    HandleSetCameraControls(safe_args, std::move(result));
  } else if (method == "create") {
    HandleCreate(safe_args, std::move(result));
  } else if (method == "initialize") {
    HandleInitialize(safe_args, std::move(result));
  } else if (method == "takePicture") {
    HandleTakePicture(safe_args, std::move(result));
  } else if (method == "startVideoRecording") {
    HandleStartVideoRecording(safe_args, std::move(result));
  } else if (method == "stopVideoRecording") {
    HandleStopVideoRecording(safe_args, std::move(result));
  } else if (method == "startImageStream") {
    HandleStartImageStream(safe_args, std::move(result));
  } else if (method == "stopImageStream") {
    HandleStopImageStream(safe_args, std::move(result));
  } else if (method == "pausePreview") {
    HandlePausePreview(safe_args, std::move(result));
  } else if (method == "resumePreview") {
    HandleResumePreview(safe_args, std::move(result));
  } else if (method == "setMirror") {
    HandleSetMirror(safe_args, std::move(result));
  } else if (method == "dispose") {
    HandleDispose(safe_args, std::move(result));
  } else {
    result->NotImplemented();
  }
}

// ---------------------------------------------------------------------------
// Individual handlers
// ---------------------------------------------------------------------------

void CameraDesktopPlugin::HandleAvailableCameras(
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  DebugLog("HandleAvailableCameras: enumerating video devices");
  auto* raw_result = result.release();
  std::thread([raw_result]() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> async_result(
        raw_result);

    auto devices = DeviceEnumerator::EnumerateVideoDevices();
    DebugLog("HandleAvailableCameras: returning " +
             std::to_string(devices.size()) + " camera(s)");

    flutter::EncodableList list;
    for (const auto& device : devices) {
      auto to_utf8 = [](const std::wstring& w) -> std::string {
        if (w.empty()) return {};
        int size = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                                       nullptr, 0, nullptr, nullptr);
        std::string s(size, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), size,
                            nullptr, nullptr);
        return s;
      };

      std::string display_name = to_utf8(device.friendly_name) + " (" +
                                 to_utf8(device.symbolic_link) + ")";

      list.push_back(flutter::EncodableValue(flutter::EncodableMap{
          {flutter::EncodableValue("name"),
           flutter::EncodableValue(display_name)},
          {flutter::EncodableValue("lensDirection"),
           flutter::EncodableValue(0)},
          {flutter::EncodableValue("sensorOrientation"),
           flutter::EncodableValue(0)},
      }));
    }

    async_result->Success(flutter::EncodableValue(list));
    CoUninitialize();
  }).detach();
}

void CameraDesktopPlugin::HandleAvailableMicrophones(
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  auto* raw_result = result.release();
  std::thread([raw_result]() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> async_result(
        raw_result);
    flutter::EncodableList list;
    for (const auto& microphone : microphones::List()) {
      list.push_back(flutter::EncodableValue(flutter::EncodableMap{
          {flutter::EncodableValue("id"),
           flutter::EncodableValue(WideToUtf8(microphone.id))},
          {flutter::EncodableValue("name"),
           flutter::EncodableValue(WideToUtf8(microphone.name))},
          {flutter::EncodableValue("isDefault"),
           flutter::EncodableValue(microphone.is_default)},
      }));
    }
    async_result->Success(flutter::EncodableValue(list));
    CoUninitialize();
  }).detach();
}

void CameraDesktopPlugin::HandleGetPlatformCapabilities(
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  result->Success(flutter::EncodableValue(flutter::EncodableMap{
      {flutter::EncodableValue("supportsMirrorControl"),
       flutter::EncodableValue(true)},
      {flutter::EncodableValue("supportsVideoFpsControl"),
       flutter::EncodableValue(true)},
      {flutter::EncodableValue("supportsVideoBitrateControl"),
       flutter::EncodableValue(true)},
      {flutter::EncodableValue("supportsAudioBitrateControl"),
       flutter::EncodableValue(true)},
      {flutter::EncodableValue("supportsCameraControls"),
       flutter::EncodableValue(true)},
  }));
}

void CameraDesktopPlugin::HandleAvailableCaptureFormats(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  auto name_it = args.find(flutter::EncodableValue("cameraName"));
  const std::string* camera_name =
      name_it == args.end() ? nullptr
                            : std::get_if<std::string>(&name_it->second);
  if (!camera_name) {
    result->Error("invalid_args", "cameraName is required");
    return;
  }
  std::wstring symbolic_link = DeviceEnumerator::FindSymbolicLink(*camera_name);
  if (symbolic_link.empty()) {
    result->Error("camera_not_found", "Could not find camera: " + *camera_name);
    return;
  }

  // A camera this plugin has open lists what it listed at initialize, since
  // opening it a second time may fail while it streams.
  std::vector<capture_format::Format> formats;
  {
    std::lock_guard<std::mutex> lk(cameras_mutex_);
    for (const auto& [id, camera] : cameras_) {
      if (camera->symbolic_link() != symbolic_link ||
          camera->IsDisposedOrDisposing()) {
        continue;
      }
      formats = camera->ListedFormats();
      if (!formats.empty()) break;
    }
  }
  auto respond = [](flutter::MethodResult<flutter::EncodableValue>* r,
                    const std::vector<capture_format::Format>& list) {
    flutter::EncodableList out;
    for (const auto& f : list) {
      out.push_back(flutter::EncodableValue(capture_formats::FormatToMap(f)));
    }
    r->Success(flutter::EncodableValue(out));
  };
  if (!formats.empty()) {
    respond(result.get(), formats);
    return;
  }

  auto* raw_result = result.release();
  std::thread([raw_result, symbolic_link, respond]() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> r(
        raw_result);
    std::vector<capture_format::Format> listed;
    const HRESULT hr = capture_formats::ListCameraFormats(symbolic_link, &listed);
    if (FAILED(hr)) {
      r->Error("capture_format_failed",
               "Could not list the camera's formats (" + HrToString(hr) + ")");
    } else {
      respond(r.get(), listed);
    }
    CoUninitialize();
  }).detach();
}

namespace {

// An integer from Dart, or false.
bool IntegerValue(const flutter::EncodableValue& value, int64_t* out) {
  if (const int32_t* small_value = std::get_if<int32_t>(&value)) {
    *out = *small_value;
    return true;
  }
  if (const int64_t* large_value = std::get_if<int64_t>(&value)) {
    *out = *large_value;
    return true;
  }
  return false;
}

}  // namespace

void CameraDesktopPlugin::RunControlWork(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result,
    ControlWork work) {
  auto name_it = args.find(flutter::EncodableValue("cameraName"));
  const std::string* camera_name =
      name_it == args.end() ? nullptr
                            : std::get_if<std::string>(&name_it->second);
  if (!camera_name) {
    result->Error("invalid_args", "cameraName is required");
    return;
  }
  const std::wstring symbolic_link =
      DeviceEnumerator::FindSymbolicLink(*camera_name);
  if (symbolic_link.empty()) {
    result->Error("camera_not_found", "Could not find camera: " + *camera_name);
    return;
  }
  std::shared_ptr<flutter::MethodResult<flutter::EncodableValue>>
      shared_result = std::move(result);
  control_worker_->Run(
      symbolic_link,
      [shared_result, work = std::move(work), dispatcher = task_dispatcher_](
          camera_controls::CameraControls& controls,
          camera_controls::Device* device) {
        flutter::EncodableValue reply;
        const camera_controls::Error error = work(controls, device, &reply);
        dispatcher->Post([shared_result, reply, error]() {
          if (error.code.empty()) {
            shared_result->Success(reply);
          } else {
            shared_result->Error(error.code, error.message);
          }
        }, "cameraControls");
      });
}

void CameraDesktopPlugin::HandleCameraControls(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  RunControlWork(
      args, std::move(result),
      [](camera_controls::CameraControls&, camera_controls::Device* device,
         flutter::EncodableValue* reply) -> camera_controls::Error {
        flutter::EncodableList list;
        if (device) {
          for (const auto& control :
               camera_controls::CameraControls::List(*device)) {
            list.push_back(flutter::EncodableValue(flutter::EncodableMap{
                {flutter::EncodableValue("control"),
                 flutter::EncodableValue(control.name)},
                {flutter::EncodableValue("minimum"),
                 flutter::EncodableValue(control.minimum)},
                {flutter::EncodableValue("maximum"),
                 flutter::EncodableValue(control.maximum)},
                {flutter::EncodableValue("step"),
                 flutter::EncodableValue(control.step)},
                {flutter::EncodableValue("defaultValue"),
                 flutter::EncodableValue(control.default_value)},
                {flutter::EncodableValue("value"),
                 flutter::EncodableValue(control.value)},
            }));
          }
        }
        *reply = flutter::EncodableValue(list);
        return {};
      });
}

void CameraDesktopPlugin::HandleSetCameraControl(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  const auto control_it = args.find(flutter::EncodableValue("control"));
  const auto value_it = args.find(flutter::EncodableValue("value"));
  const std::string* control =
      control_it == args.end() ? nullptr
                               : std::get_if<std::string>(&control_it->second);
  int64_t value = 0;
  if (!control || value_it == args.end() ||
      !IntegerValue(value_it->second, &value)) {
    result->Error("invalid_args", "Missing control or value");
    return;
  }
  RunControlWork(
      args, std::move(result),
      [name = *control, value](camera_controls::CameraControls& controls,
                               camera_controls::Device* device,
                               flutter::EncodableValue* reply) {
        int32_t reported = 0;
        camera_controls::Error error =
            controls.Set(device, name, value, &reported);
        *reply = flutter::EncodableValue(reported);
        return error;
      });
}

void CameraDesktopPlugin::HandleSetCameraControls(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  const auto names_it = args.find(flutter::EncodableValue("controls"));
  const auto values_it = args.find(flutter::EncodableValue("values"));
  const flutter::EncodableList* names =
      names_it == args.end()
          ? nullptr
          : std::get_if<flutter::EncodableList>(&names_it->second);
  const flutter::EncodableList* values =
      values_it == args.end()
          ? nullptr
          : std::get_if<flutter::EncodableList>(&values_it->second);
  std::vector<std::pair<std::string, int64_t>> settings;
  bool valid = names && values && names->size() == values->size();
  for (size_t i = 0; valid && i < names->size(); ++i) {
    const std::string* name = std::get_if<std::string>(&(*names)[i]);
    int64_t value = 0;
    valid = name && IntegerValue((*values)[i], &value);
    if (valid) settings.emplace_back(*name, value);
  }
  if (!valid) {
    result->Error("invalid_args", "Missing controls or values");
    return;
  }
  RunControlWork(
      args, std::move(result),
      [settings](camera_controls::CameraControls& controls,
                 camera_controls::Device* device,
                 flutter::EncodableValue*) -> camera_controls::Error {
        for (const auto& [name, value] : settings) {
          const camera_controls::Error error =
              controls.Set(device, name, value, nullptr);
          if (!error.code.empty()) return error;
        }
        return {};
      });
}

void CameraDesktopPlugin::HandleCreate(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  const std::string* camera_name =
      std::get_if<std::string>(&args.at(flutter::EncodableValue("cameraName")));
  if (!camera_name) {
    result->Error("invalid_args", "cameraName is required");
    return;
  }

  const int* resolution_preset_ptr =
      std::get_if<int>(&args.at(flutter::EncodableValue("resolutionPreset")));
  int resolution_preset = resolution_preset_ptr ? *resolution_preset_ptr : 5;

  const bool* enable_audio_ptr = nullptr;
  auto audio_it = args.find(flutter::EncodableValue("enableAudio"));
  if (audio_it != args.end()) {
    enable_audio_ptr = std::get_if<bool>(&audio_it->second);
  }
  bool enable_audio = enable_audio_ptr ? *enable_audio_ptr : false;

  // target_fps is the recording encoder's rate (30 when fps is not passed).
  // requested_fps is the camera's rate, only when the app passed one
  // (unclamped: the camera falls back to a rate it supports).
  int target_fps = 30;
  double requested_fps = 0.0;
  auto fps_it = args.find(flutter::EncodableValue("fps"));
  if (fps_it != args.end()) {
    if (const int* fps_int = std::get_if<int>(&fps_it->second)) {
      target_fps = *fps_int;
      requested_fps = static_cast<double>(*fps_int);
    } else if (const double* fps_double = std::get_if<double>(&fps_it->second)) {
      target_fps = static_cast<int>(*fps_double);
      requested_fps = *fps_double;
    }
  }
  if (requested_fps < 0.0) requested_fps = 0.0;
  if (target_fps < 5) target_fps = 5;
  if (target_fps > 60) target_fps = 60;

  int target_bitrate = 0;
  auto bitrate_it = args.find(flutter::EncodableValue("videoBitrate"));
  if (bitrate_it != args.end()) {
    if (const int* bitrate_int = std::get_if<int>(&bitrate_it->second)) {
      target_bitrate = *bitrate_int;
    } else if (const int64_t* bitrate_i64 =
                   std::get_if<int64_t>(&bitrate_it->second)) {
      target_bitrate = static_cast<int>(*bitrate_i64);
    } else if (const double* bitrate_double =
                   std::get_if<double>(&bitrate_it->second)) {
      target_bitrate = static_cast<int>(*bitrate_double);
    }
  }
  if (target_bitrate < 0) target_bitrate = 0;

  int audio_bitrate = 0;
  auto audio_bitrate_it = args.find(flutter::EncodableValue("audioBitrate"));
  if (audio_bitrate_it != args.end()) {
    if (const int* vi = std::get_if<int>(&audio_bitrate_it->second)) {
      audio_bitrate = *vi;
    } else if (const int64_t* vi64 =
                   std::get_if<int64_t>(&audio_bitrate_it->second)) {
      audio_bitrate = static_cast<int>(*vi64);
    } else if (const double* vd =
                   std::get_if<double>(&audio_bitrate_it->second)) {
      audio_bitrate = static_cast<int>(*vd);
    }
  }
  if (audio_bitrate < 0) audio_bitrate = 0;

  DebugLog("HandleCreate: camera_name=" + *camera_name +
           " preset=" + std::to_string(resolution_preset) +
           " audio=" + std::string(enable_audio ? "yes" : "no") +
           " fps=" + std::to_string(target_fps) +
           " requested_fps=" + std::to_string(requested_fps) +
           " bitrate=" + std::to_string(target_bitrate));

  std::wstring symbolic_link = DeviceEnumerator::FindSymbolicLink(*camera_name);
  if (symbolic_link.empty()) {
    DebugLog("HandleCreate: symbolic link not found for camera: " + *camera_name);
    result->Error("camera_not_found",
                  "Could not find camera: " + *camera_name);
    return;
  }

  CameraConfig config;
  config.symbolic_link = symbolic_link;
  config.resolution_preset = resolution_preset;
  config.enable_audio = enable_audio;
  config.target_fps = target_fps;
  config.requested_fps = requested_fps;
  config.target_bitrate = target_bitrate;
  config.audio_bitrate = audio_bitrate;

  int camera_id = next_camera_id_++;
  DebugLog("HandleCreate: assigning camera_id=" + std::to_string(camera_id));
  Camera::PlatformTaskPoster poster = [dispatcher = task_dispatcher_](
                                          std::function<void()> task,
                                          const char* tag) {
    dispatcher->Post(std::move(task), tag);
  };
  // The plugin waits for every camera's dispose before it frees the worker.
  auto restore_controls = [worker = control_worker_.get(), symbolic_link]() {
    worker->Restore(symbolic_link);
  };
  auto camera = std::make_shared<Camera>(
      camera_id,
      registrar_->texture_registrar(),
      channel_.get(),
      config,
      std::move(poster),
      std::move(restore_controls));

  int64_t texture_id = camera->RegisterTexture();
  if (texture_id < 0) {
    DebugLog("HandleCreate: texture registration failed for camera_id=" +
             std::to_string(camera_id));
    result->Error("texture_registration_failed",
                  "Failed to register Flutter texture");
    return;
  }
  DebugLog("HandleCreate: texture_id=" + std::to_string(texture_id) +
           " registered for camera_id=" + std::to_string(camera_id));

  {
    std::lock_guard<std::mutex> lk(cameras_mutex_);
    cameras_[camera_id] = std::move(camera);
  }

  result->Success(flutter::EncodableValue(flutter::EncodableMap{
      {flutter::EncodableValue("cameraId"),
       flutter::EncodableValue(camera_id)},
      {flutter::EncodableValue("textureId"),
       flutter::EncodableValue(static_cast<int64_t>(texture_id))},
  }));
}

std::shared_ptr<Camera> CameraDesktopPlugin::FindCamera(
    const flutter::EncodableMap& args,
    flutter::MethodResult<flutter::EncodableValue>* result) {
  auto it = args.find(flutter::EncodableValue("cameraId"));
  if (it == args.end()) {
    result->Error("invalid_args", "cameraId is required");
    return nullptr;
  }
  int camera_id = std::get<int>(it->second);
  std::lock_guard<std::mutex> lk(cameras_mutex_);
  auto cam_it = cameras_.find(camera_id);
  if (cam_it == cameras_.end() || cam_it->second->IsDisposedOrDisposing()) {
    result->Error("camera_not_found", "No camera with id " +
                                          std::to_string(camera_id));
    return {};
  }
  return cam_it->second;
}

void CameraDesktopPlugin::EraseCameraAfterDispose(int camera_id) {
  std::lock_guard<std::mutex> lk(cameras_mutex_);
  auto it = cameras_.find(camera_id);
  if (it != cameras_.end() && it->second->IsDisposedOrDisposing()) {
    cameras_.erase(it);
  }
}

void CameraDesktopPlugin::HandleInitialize(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  auto camera = FindCamera(args, result.get());
  if (!camera) return;
  auto string_arg = [&args](const char* key) -> const char* {
    auto it = args.find(flutter::EncodableValue(key));
    if (it == args.end()) return nullptr;
    const auto* value = std::get_if<std::string>(&it->second);
    return value ? value->c_str() : nullptr;
  };
  auto fixed_it = args.find(flutter::EncodableValue("fixedFrameRate"));
  const bool* fixed_frame_rate =
      fixed_it == args.end() ? nullptr : std::get_if<bool>(&fixed_it->second);
  // CameraDesktopSettings.mirror: Dart sends it only when it is false.
  auto mirror_it = args.find(flutter::EncodableValue("mirror"));
  const bool* mirror =
      mirror_it == args.end() ? nullptr : std::get_if<bool>(&mirror_it->second);
  // CameraDesktopSettings.microphoneId: exactly this microphone, or fail.
  const char* microphone_id = string_arg("microphoneId");
  // CameraDesktopSettings.captureFormat: exactly this format, or fail.
  capture_format::Request format_request;
  auto format_it = args.find(flutter::EncodableValue("captureFormat"));
  const bool has_format = format_it != args.end() &&
                          !format_it->second.IsNull();
  if (has_format &&
      !capture_formats::ParseRequest(format_it->second, &format_request)) {
    result->Error("invalid_args", "captureFormat needs a width and height");
    return;
  }
  camera->Initialize(std::move(result),
                     pixel_utils::SelectStreamFormat(
                         string_arg("imageFormatGroup"),
                         string_arg("yuv420Range")),
                     fixed_frame_rate != nullptr && *fixed_frame_rate,
                     has_format ? &format_request : nullptr,
                     mirror == nullptr || *mirror,
                     microphone_id ? Utf8ToWide(microphone_id)
                                   : std::wstring());
}

void CameraDesktopPlugin::HandleTakePicture(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  auto camera = FindCamera(args, result.get());
  if (!camera) return;
  camera->TakePicture(std::move(result));
}

void CameraDesktopPlugin::HandleStartVideoRecording(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  auto camera = FindCamera(args, result.get());
  if (!camera) return;
  camera->StartVideoRecording(std::move(result));
}

void CameraDesktopPlugin::HandleStopVideoRecording(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  auto camera = FindCamera(args, result.get());
  if (!camera) return;
  camera->StopVideoRecording(std::move(result));
}

void CameraDesktopPlugin::HandleStartImageStream(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  auto camera = FindCamera(args, result.get());
  if (!camera) return;
  camera->StartImageStream();
  const int64_t stream_handle =
      camera_desktop_ffi_register_stream_handle(camera.get());
  result->Success(flutter::EncodableValue(flutter::EncodableMap{
      {flutter::EncodableValue("streamHandle"),
       flutter::EncodableValue(stream_handle)},
  }));
}

void CameraDesktopPlugin::HandleStopImageStream(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  auto camera = FindCamera(args, result.get());
  if (!camera) return;
  auto handle_it = args.find(flutter::EncodableValue("streamHandle"));
  if (handle_it != args.end()) {
    if (const int64_t* h64 = std::get_if<int64_t>(&handle_it->second)) {
      camera_desktop_ffi_release_stream_handle(*h64);
    } else if (const int* h32 = std::get_if<int>(&handle_it->second)) {
      camera_desktop_ffi_release_stream_handle(static_cast<int64_t>(*h32));
    } else if (const double* hd = std::get_if<double>(&handle_it->second)) {
      camera_desktop_ffi_release_stream_handle(static_cast<int64_t>(*hd));
    }
  }
  camera->StopImageStream();
  result->Success(flutter::EncodableValue(nullptr));
}

void CameraDesktopPlugin::HandlePausePreview(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  auto camera = FindCamera(args, result.get());
  if (!camera) return;
  camera->PausePreview();
  result->Success(flutter::EncodableValue(nullptr));
}

void CameraDesktopPlugin::HandleResumePreview(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  auto camera = FindCamera(args, result.get());
  if (!camera) return;
  camera->ResumePreview();
  result->Success(flutter::EncodableValue(nullptr));
}

void CameraDesktopPlugin::HandleSetMirror(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  auto camera = FindCamera(args, result.get());
  if (!camera) return;

  auto it = args.find(flutter::EncodableValue("mirrored"));
  const bool* mirrored = (it == args.end())
      ? nullptr
      : std::get_if<bool>(&it->second);
  if (!mirrored) {
    result->Error("invalid_args", "mirrored is required");
    return;
  }
  if (!camera->SetMirror(*mirrored)) {
    result->Error("mirror_failed",
                  "This camera's frames could not be mirrored.");
    return;
  }
  result->Success(flutter::EncodableValue(nullptr));
}

void CameraDesktopPlugin::HandleDispose(
    const flutter::EncodableMap& args,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  auto it = args.find(flutter::EncodableValue("cameraId"));
  if (it != args.end()) {
    int camera_id = std::get<int>(it->second);
    DebugLog("HandleDispose: dispose requested for camera_id=" +
             std::to_string(camera_id));
    std::shared_ptr<Camera> camera;
    {
      std::lock_guard<std::mutex> lk(cameras_mutex_);
      auto cam_it = cameras_.find(camera_id);
      if (cam_it != cameras_.end()) {
        camera = cam_it->second;
      }
    }
    if (camera) {
      camera_desktop_ffi_release_handles_for_camera(camera.get());
      // Answers when the camera is closed and its controls are set back. The
      // dispatcher runs nothing once the plugin is gone.
      std::shared_ptr<flutter::MethodResult<flutter::EncodableValue>>
          shared_result = std::move(result);
      camera->DisposeAsync(
          [this, camera_id, shared_result, dispatcher = task_dispatcher_]() {
            dispatcher->Post([this, camera_id, shared_result]() {
              DebugLog("HandleDispose: async dispose complete for camera_id=" +
                       std::to_string(camera_id));
              EraseCameraAfterDispose(camera_id);
              shared_result->Success(flutter::EncodableValue(nullptr));
            }, "disposed");
          });
      return;
    } else {
      DebugLog("HandleDispose: camera_id=" + std::to_string(camera_id) +
               " not found (already disposed?)");
    }
  }
  result->Success(flutter::EncodableValue(nullptr));
}
