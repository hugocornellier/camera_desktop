#pragma once

#include <flutter/method_channel.h>
#include <flutter/plugin_registrar_windows.h>
#include <windows.h>

#include <functional>
#include <map>
#include <memory>
#include <mutex>

#include "camera.h"
#include "camera_control_worker.h"

// Marshals arbitrary work to the Win32 message-loop thread (the Flutter
// platform thread) via a hidden message-only HWND.  Must be constructed on
// the platform thread; Post() is thread-safe. Close(), on the platform thread,
// drops the tasks that have not run yet and all later ones.
class TaskDispatcher {
 public:
  TaskDispatcher();
  ~TaskDispatcher();
  void Post(std::function<void()> task, const char* tag = nullptr);
  void Close();

 private:
  static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg,
                                   WPARAM wparam, LPARAM lparam);
  std::mutex mutex_;
  HWND hwnd_ = nullptr;
  DWORD platform_thread_id_ = 0;
};

class CameraDesktopPlugin : public flutter::Plugin {
 public:
  static void RegisterWithRegistrar(flutter::PluginRegistrarWindows* registrar);

  CameraDesktopPlugin(
      flutter::PluginRegistrarWindows* registrar,
      std::unique_ptr<flutter::MethodChannel<flutter::EncodableValue>> channel);

  ~CameraDesktopPlugin() override;

  void EraseCameraAfterDispose(int camera_id);

  // Global instance for FFI access.
  static CameraDesktopPlugin* instance() { return instance_; }

 private:
  void HandleMethodCall(
      const flutter::MethodCall<flutter::EncodableValue>& call,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);

  // Helpers for individual methods.
  void HandleAvailableCameras(
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleAvailableMicrophones(
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleGetPlatformCapabilities(
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleAvailableCaptureFormats(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleCameraControls(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleSetCameraControl(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleSetCameraControls(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleCreate(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleInitialize(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleTakePicture(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleStartVideoRecording(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleStopVideoRecording(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleStartImageStream(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleStopImageStream(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandlePausePreview(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleResumePreview(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleSetMirror(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void HandleDispose(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);

  // Runs |work| with the controls of the camera |args["cameraName"]| on their
  // thread, and responds with what it returns (null) or its error.
  using ControlWork = std::function<camera_controls::Error(
      camera_controls::CameraControls& controls,
      camera_controls::Device* device, flutter::EncodableValue* reply)>;
  void RunControlWork(
      const flutter::EncodableMap& args,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result,
      ControlWork work);

  // Returns the camera for |args["cameraId"]| or responds with an error.
  std::shared_ptr<Camera> FindCamera(
      const flutter::EncodableMap& args,
      flutter::MethodResult<flutter::EncodableValue>* result);

  flutter::PluginRegistrarWindows* registrar_;
  std::unique_ptr<flutter::MethodChannel<flutter::EncodableValue>> channel_;
  // Shared with the threads that post to it, which can outlive the plugin.
  std::shared_ptr<TaskDispatcher> task_dispatcher_;
  std::unique_ptr<camera_controls::Worker> control_worker_;
  mutable std::mutex cameras_mutex_;
  std::map<int, std::shared_ptr<Camera>> cameras_;
  int next_camera_id_ = 1;
  bool should_co_uninitialize_ = false;

  static CameraDesktopPlugin* instance_;
};
