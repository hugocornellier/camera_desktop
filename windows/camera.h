#pragma once

#include <flutter/encodable_value.h>
#include <flutter/method_channel.h>
#include <flutter/method_result.h>
#include <flutter/texture_registrar.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfcaptureengine.h>
#include <mfidl.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "auto_exposure_priority.h"
#include "camera_texture.h"
#include "capture_format_chooser.h"
#include "frame_rate_hold.h"
#include "mirror_transform.h"
#include "pixel_utils.h"
#include "record_handler.h"
#include "square_recorder.h"

using Microsoft::WRL::ComPtr;

enum class CameraState {
  kCreated,
  kInitializing,
  kRunning,
  kPaused,
  kDisposing,
  kDisposed,
};

struct CameraConfig {
  std::wstring symbolic_link;
  int  resolution_preset = 5;  // ResolutionPreset index: 0=low … 5=max
  bool enable_audio      = false;
  int  target_fps        = 30;   // Recording encoder rate (5 to 60).
  // MediaSettings.fps, the camera's rate; 0 when the app did not pass one.
  double requested_fps   = 0.0;
  int  target_bitrate    = 0;  // <=0 means use dynamic default ladder.
  int  audio_bitrate     = 0;
};

class Camera : public std::enable_shared_from_this<Camera> {
 public:
  using PlatformTaskPoster =
      std::function<void(std::function<void()>, const char* tag)>;

  Camera(int camera_id, flutter::TextureRegistrar* texture_registrar,
         flutter::MethodChannel<flutter::EncodableValue>* channel,
         CameraConfig config,
         PlatformTaskPoster platform_task_poster);
  ~Camera();

  int64_t RegisterTexture();

  // |stream_format| is the image stream's frame format for the camera's
  // lifetime (see pixel_utils::SelectStreamFormat), like the macOS capture
  // session's pixel format. |fixed_frame_rate| asks the camera to hold its
  // frame rate in dim light (see HoldFrameRate). |mirror| is
  // CameraDesktopSettings.mirror: whether frames start out mirrored.
  // |square_size| and |square_overlay| (an encoded picture, or empty) are
  // CameraDesktopSettings.squareSize and squareOverlay; 0 keeps whole frames.
  // |microphone_id| is CameraDesktopSettings.microphoneId, or empty for the
  // system's default microphone.
  void Initialize(
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result,
      pixel_utils::StreamFormat stream_format =
          pixel_utils::StreamFormat::kBgra,
      bool fixed_frame_rate = false,
      const capture_format::Request* format_request = nullptr,
      bool mirror = true, int square_size = 0,
      std::vector<uint8_t> square_overlay = {},
      const std::wstring& microphone_id = std::wstring());

  // Turns horizontal mirroring of the camera's frames on or off while it
  // runs: the preview, image stream, photos and recordings all follow, and
  // the media type, size and frame rate stay as they are. False when the
  // camera has no mirror effect (see AddMirrorEffects).
  bool SetMirror(bool mirrored);

  // The formats the camera listed when it was initialized (empty before),
  // so availableCaptureFormats need not open a camera that is in use.
  std::vector<capture_format::Format> ListedFormats();
  const std::wstring& symbolic_link() const { return config_.symbolic_link; }

  void TakePicture(
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);

  void StartVideoRecording(
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);
  void StopVideoRecording(
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);

  void StartImageStream();
  void StopImageStream();

  // FFI image stream access.
  void* GetImageStreamBuffer();
  void  RegisterImageStreamCallback(void (*callback)(int32_t));
  void  UnregisterImageStreamCallback();

  void PausePreview();
  void ResumePreview();
  void DisposeAsync(std::function<void()> on_done);
  void Dispose();
  bool IsDisposedOrDisposing() const;

  // Called from COM callbacks, must be public.
  void OnEngineEvent(IMFMediaEvent* event);
  void OnPreviewSample(IMFSample* sample);

 private:
  uint32_t MaxPreviewHeightForPreset() const;
  uint32_t MaxRecordHeightForPreset() const;
  int ComputeDefaultBitrate(int width, int height, int fps) const;

  HRESULT CreateCaptureEngine();
  HRESULT FindBaseMediaTypes();
  HRESULT StartPreviewInternal();
  // Adds a MirrorTransform capture source effect to every video stream the
  // preview and record sinks read, so all of them get mirrored frames.
  HRESULT AddMirrorEffects(IMFCaptureSource* source);

  // Square recordings (see SquareRecorder).
  void StartSquareRecording();
  void StopSquareRecording(std::shared_ptr<SquareRecorder> recorder);
  std::shared_ptr<SquareRecorder> CurrentSquareRecorder();
  std::shared_ptr<SquareRecorder> TakeSquareRecorder();

  void CompleteInit(bool success, const std::string& error,
                    int width = 0, int height = 0,
                    const std::string& error_code = "initialization_failed");
  // The format |base_preview_media_type_| is, among |formats_|, at its rate.
  void SetActiveFormatFromPreviewType();
  void FailAllPendingResults(const std::string& error);

  // fixedFrameRate: turns off the camera's auto exposure priority so auto
  // exposure can't lower the frame rate, and records whether it holds. A
  // camera without the control is not held. ReleaseFrameRate sets the
  // control back. Both run on COM (MTA) threads.
  void HoldFrameRate(IMFMediaSource* source);
  void ReleaseFrameRate();

  void DisposeInternal();
  void SendError(const std::string& description);
  int  InitElapsedMs() const;

  void PostImageStreamFrame(const uint8_t* data, int width, int height);
  void ImageStreamLoop();

  // ── Identity ────────────────────────────────────────────────────────────
  int        camera_id_;
  int64_t    texture_id_ = -1;
  CameraConfig config_;

  flutter::TextureRegistrar*                           texture_registrar_;
  flutter::MethodChannel<flutter::EncodableValue>*     channel_;
  PlatformTaskPoster                                   platform_task_poster_;
  std::shared_ptr<CameraTexture>                       texture_;
  // Guards texture_ against concurrent teardown: preview samples arrive on an
  // MF callback thread and touch texture_, while DisposeInternal frees it on
  // the dispose thread. See CRASH.md.
  std::mutex                                           texture_mutex_;

  // ── Capture engine + D3D11 ─────────────────────────────────────────────
  ComPtr<IMFCaptureEngine>      capture_engine_;
  ComPtr<IMFCapturePreviewSink> preview_sink_;
  ComPtr<ID3D11Device>          dx11_device_;
  ComPtr<IMFDXGIDeviceManager>  dxgi_device_manager_;
  UINT                          dx_device_reset_token_ = 0;

  // Negotiated media types (set in FindBaseMediaTypes before preview starts).
  ComPtr<IMFMediaType> base_preview_media_type_;
  ComPtr<IMFMediaType> base_capture_media_type_;
  int preview_width_  = 0;
  int preview_height_ = 0;
  // Signed default stride requested for the ARGB32 preview stream (negative
  // means bottom-up). Used when a sample buffer exposes no IMF2DBuffer.
  LONG preview_stride_ = 0;
  int record_width_   = 0;
  int record_height_  = 0;
  int record_fps_     = 0;

  // CameraDesktopSettings.captureFormat (set in Initialize, before the
  // engine starts), the preview stream's formats, and the one in use with
  // its rate (-1 when unknown), for the initialize result.
  bool has_capture_request_ = false;
  capture_format::Request capture_request_;
  std::mutex formats_mutex_;
  std::vector<capture_format::Format> formats_;
  int active_format_ = -1;
  double active_fps_ = 0.0;
  // CameraDesktopSettings.microphoneId (set in Initialize, before the engine
  // starts), or empty for the system's default. Always empty without
  // enableAudio.
  std::wstring microphone_id_;
  // Set by CreateCaptureEngine, FindBaseMediaTypes and StartPreviewInternal
  // when a request fails:
  // the initialize error to report instead of the generic one.
  std::string init_error_code_;
  std::string init_error_message_;

  // ── Mirroring (CameraDesktopSettings.mirror, setMirror) ─────────────────
  std::atomic<bool> mirrored_{true};
  std::mutex mirror_mutex_;
  std::vector<Microsoft::WRL::ComPtr<MirrorTransform>> mirror_effects_;
  // Set once StartPreviewInternal has tried to add the effects.
  bool mirror_effects_tried_ = false;

  // ── Recording ──────────────────────────────────────────────────────────
  std::unique_ptr<RecordHandler> record_handler_;
  std::wstring                   current_record_path_;
  std::atomic<bool>              is_recording_{false};
  int                            active_record_bitrate_ = 0;

  // ── Square pictures and recordings ──────────────────────────────────────
  // Set by Initialize before the engine is created.
  square_crop::Config             square_;
  std::vector<uint8_t>            square_overlay_data_;
  std::mutex                      square_recorder_mutex_;
  std::shared_ptr<SquareRecorder> square_recorder_;

  // ── Preview / frame state ───────────────────────────────────────────────
  std::atomic<bool> first_frame_received_{false};
  std::atomic<bool> preview_paused_{false};
  std::atomic<bool> image_streaming_{false};

  // ── Latest frame for photo capture (BGRA, mirrored like the preview) ──
  std::vector<uint8_t> latest_frame_;
  std::mutex           latest_frame_mutex_;

  // ── Per-frame working buffer ────────────────────────────────────────────
  std::vector<uint8_t> packed_frame_;

  // ── Camera state ────────────────────────────────────────────────────────
  CameraState        state_ = CameraState::kCreated;
  mutable std::mutex state_mutex_;

  // ── Pending async MethodResults ─────────────────────────────────────────
  mutable std::mutex pending_mutex_;
  std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>>
      pending_init_;
  std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>>
      pending_start_record_;
  std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>>
      pending_stop_record_;

  // ── Init timing (diagnostics) ───────────────────────────────────────────
  std::chrono::steady_clock::time_point create_start_{};

  // ── Initialisation timeout ──────────────────────────────────────────────
  std::thread             init_timeout_thread_;
  std::mutex              init_timeout_cancel_mutex_;
  std::condition_variable init_timeout_cancel_cv_;
  bool                    init_timeout_cancelled_ = false;

  // ── Image stream delivery ───────────────────────────────────────────────
  struct ImageStreamBuffer {
    int64_t  sequence;
    int32_t  width;
    int32_t  height;
    int32_t  bytes_per_row;
    int32_t  format;   // 0=BGRA, 1=RGBA, 2=NV12 video, 3=NV12 full
    int32_t  ready;    // 1=Dart may read, 0=native writing
    int32_t  plane1_bytes_per_row;  // NV12 CbCr plane, else 0
    // BGRA: bytes_per_row * height. NV12: the Y plane (bytes_per_row *
    // height) followed by the CbCr plane (plane1_bytes_per_row *
    // ((height + 1) / 2)), as on macOS.
    uint8_t  pixels[1];
  };

  ImageStreamBuffer* image_stream_buffer_      = nullptr;
  size_t             image_stream_buffer_size_ = 0;
  void (*image_stream_callback_)(int32_t)      = nullptr;
  int64_t            image_stream_sequence_    = 0;
  std::mutex         image_stream_ffi_mutex_;
  // Set by Initialize before capture starts; read on the capture thread.
  std::atomic<pixel_utils::StreamFormat> stream_format_{
      pixel_utils::StreamFormat::kBgra};

  // fixedFrameRate. The request is set by Initialize before the engine is
  // created; the hold is made while creating it and released at dispose.
  std::atomic<bool> fixed_frame_rate_requested_{false};
  std::atomic<bool> frame_rate_held_{false};
  std::mutex frame_rate_mutex_;
  std::unique_ptr<frame_rate_hold::AutoExposurePriority> auto_exposure_priority_;
  frame_rate_hold::HoldResult frame_rate_hold_;

  struct ImageStreamSlot {
    std::vector<uint8_t> data;  // BGRA; ImageStreamLoop converts to NV12
    int  width  = 0;
    int  height = 0;
    bool dirty  = false;
    pixel_utils::StreamFormat format = pixel_utils::StreamFormat::kBgra;
  };
  std::mutex              image_stream_mutex_;
  std::condition_variable image_stream_cv_;
  ImageStreamSlot         image_stream_slot_;
  std::thread             image_stream_thread_;
  std::atomic<bool>       image_stream_running_{false};
  std::thread             image_stream_join_thread_;
  std::mutex              image_stream_thread_mutex_;
  // MethodChannel fallback frames posted to the platform thread but not yet
  // delivered. Shared with the posted tasks so it outlives the camera.
  std::shared_ptr<std::atomic<int>> image_stream_in_flight_ =
      std::make_shared<std::atomic<int>>(0);

  // ── Async dispose ───────────────────────────────────────────────────────
  std::thread                         dispose_thread_;
  std::mutex                          dispose_mutex_;
  std::vector<std::function<void()>>  dispose_callbacks_;
};



