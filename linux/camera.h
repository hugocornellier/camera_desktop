#ifndef CAMERA_H_
#define CAMERA_H_

#include <flutter_linux/flutter_linux.h>
#include <gst/gst.h>
#include <gst/app/gstappsink.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "camera_texture.h"
#include "capture_format_chooser.h"
#include "device_enumerator.h"
#include "frame_rate_hold.h"
#include "microphones.h"
#include "pixel_utils.h"
#include "record_handler.h"
#include "square_crop.h"

enum class CameraBackend {
  kV4L2,       // Traditional /dev/video* + v4l2src
  kPipeWire,   // Portal-authorized pipewiresrc
};

enum class CameraState {
  kCreated,
  kInitializing,
  kRunning,
  kPaused,
  kDisposing,
  kDisposed,
};

// Alias for the image-stream callback function pointer type.
using ImageStreamCallback = void (*)(int32_t);

struct CameraConfig {
  std::string device_path;
  int resolution_preset;
  bool enable_audio;
  int target_width;
  int target_height;
  int target_fps;
  // MediaSettings.fps as passed, or 0 when it wasn't (target_fps is then 30).
  double requested_fps = 0.0;
  int target_bitrate;
  int audio_bitrate = 0;
  CameraBackend backend = CameraBackend::kV4L2;
  int pw_fd = -1;  // PipeWire remote fd (only used when backend == kPipeWire)
};

class Camera {
 public:
  Camera(int camera_id,
         FlTextureRegistrar* texture_registrar,
         FlMethodChannel* method_channel,
         const CameraConfig& config);
  ~Camera();

  int camera_id() const { return camera_id_; }
  int64_t texture_id() const { return texture_id_; }
  CameraState state() const { return state_; }
  const CameraConfig& config() const { return config_; }

  // The formats Initialize listed (availableCaptureFormats), empty before
  // it or for a PipeWire camera. Main thread only.
  const std::vector<capture_format::Format>& listed_formats() const {
    return formats_;
  }

  // Allocates the texture and registers it. Must be called before Initialize.
  // Returns the texture_id on success, -1 on failure.
  int64_t RegisterTexture();

  // Builds and starts the GStreamer pipeline. Responds to |method_call|
  // asynchronously once the first frame arrives or an error/timeout occurs.
  // Its `imageFormatGroup` and `yuv420Range` arguments choose the image
  // stream's format (see pixel_utils::SelectStreamFormat), and
  // `fixedFrameRate` asks the camera to hold its frame rate in dim light
  // (see HoldFrameRate). `captureFormat` (CameraDesktopSettings.captureFormat)
  // captures in exactly that format instead of the preset's. `squareSize` and
  // `squareOverlay` make pictures and recordings square. `microphoneId`
  // (CameraDesktopSettings.microphoneId) is what chosen_microphone_id then
  // returns; the caller has checked that it is there.
  void Initialize(FlMethodCall* method_call);

  // The microphone recordings use, or empty for the system's default (always
  // without enableAudio). Main thread only.
  const std::string& chosen_microphone_id() const { return microphone_id_; }
  // The microphone |method_call|, an initialize call, asks for, or empty when
  // it asks for none or this camera doesn't record sound.
  std::string RequestedMicrophoneId(FlMethodCall* method_call) const;

  // Captures a still image and saves it to a temporary JPEG file.
  // Responds to |method_call| with the file path or an error.
  void TakePicture(FlMethodCall* method_call);

  // Pauses/resumes the live preview.
  void PausePreview();
  void ResumePreview();

  // Starts video recording, with sound when the camera was created with
  // enableAudio: from |microphone|, the one chosen_microphone_id names, or
  // from the system's default when it is null.
  void StartVideoRecording(FlMethodCall* method_call,
                           const microphones::Microphone* microphone);

  // Stops video recording and returns the file path.
  void StopVideoRecording(FlMethodCall* method_call);

  // Starts/stops sending raw frame data to Dart via method channel.
  void StartImageStream();
  void StopImageStream();

  // FFI image stream access.
  void* GetImageStreamBuffer() const { return image_stream_buffer_; }
  void RegisterImageStreamCallback(void (*callback)(int32_t));
  void UnregisterImageStreamCallback();

  // Toggles horizontal mirroring on the live video feed.
  void SetMirror(bool mirrored);

  // Tears down the pipeline and releases all resources.
  void Dispose();

 private:
  bool BuildPipeline(GError** error);
  void RespondToPendingInit(bool success, const char* error_message,
                            const char* error_code = "initialization_failed");

  // The format v4l2src negotiated, as the response's captureFormat, or null.
  FlValue* ActiveCaptureFormat();

  // fixedFrameRate: turns off the V4L2 camera's auto exposure priority
  // (V4L2_CID_EXPOSURE_AUTO_PRIORITY) so auto exposure can't lower the frame
  // rate, and records whether it holds. A PipeWire camera, or one without
  // the control, is not held. ReleaseFrameRate sets the control back.
  void HoldFrameRate();
  void ReleaseFrameRate();

  // GStreamer callbacks (static with user_data = Camera*).
  static GstFlowReturn OnNewSample(GstAppSink* sink, gpointer user_data);
  static gboolean OnBusMessage(GstBus* bus, GstMessage* msg,
                               gpointer user_data);
  static gboolean OnInitTimeout(gpointer user_data);

  // Sends an error event to Dart via the method channel.
  void SendError(const std::string& description);

  int camera_id_;
  int64_t texture_id_;
  // state_ is written from the GStreamer streaming thread (OnNewSample) and
  // read/written from the main thread. Must be atomic. (C-2)
  std::atomic<CameraState> state_;
  CameraConfig config_;

  FlTextureRegistrar* texture_registrar_;  // Not owned.
  FlMethodChannel* method_channel_;        // Not owned.
  CameraTexture* texture_;                 // Owned (GObject ref).

  GstElement* pipeline_;
  GstElement* tee_;       // For branching preview + recording.
  GstElement* appsink_;
  GstElement* videoflip_;  // Named element in pipeline for mirror toggle.
  guint bus_watch_id_;
  guint init_timeout_id_;

  std::unique_ptr<RecordHandler> record_handler_;

  // Pending async initialization, stores the FlMethodCall until first frame.
  // Only accessed from the main thread (set in Initialize, cleared in
  // RespondToPendingInit which is always dispatched via g_idle_add to main).
  FlMethodCall* pending_init_call_;

  // Written from the GStreamer streaming thread; read from main thread. (C-2)
  std::atomic<bool> first_frame_received_;

  // Read from GStreamer streaming thread, written from main thread. (C-3)
  std::atomic<bool> preview_paused_;

  std::atomic<bool> image_streaming_;

  // Image stream frame format, set by Initialize before the pipeline starts
  // and read on the GStreamer streaming thread.
  std::atomic<pixel_utils::StreamFormat> stream_format_{
      pixel_utils::StreamFormat::kBgra};

  // CameraDesktopSettings.captureFormat and the camera's formats, set by
  // Initialize; main thread only. The pipeline delivers run_width_ x
  // run_height_ at run_fps_: the preset's target, or the requested format's
  // size at the rate chosen for it.
  bool has_capture_request_ = false;
  capture_format::Request capture_request_;
  std::vector<capture_format::Format> formats_;
  int requested_format_ = -1;
  int run_width_ = 0;
  int run_height_ = 0;
  double run_fps_ = 0.0;

  // CameraDesktopSettings.microphoneId, set by Initialize; main thread only.
  std::string microphone_id_;

  // fixedFrameRate, set by Initialize; main thread only.
  bool frame_rate_fixed_requested_ = false;
  // CameraDesktopSettings.mirror, then the last setMirror: the videoflip
  // method a (re)built pipeline starts with.
  std::atomic<bool> mirrored_{true};
  frame_rate_hold::HoldResult frame_rate_hold_;
  // CameraDesktopSettings.squareSize and squareOverlay, set by Initialize;
  // main thread only.
  square_crop::Config square_;

  // FFI image stream shared buffer.
  // NOTE: The |ready| field acts as a release/acquire flag between the
  // GStreamer thread (writer) and Dart (reader). The native side MUST issue a
  // std::atomic_thread_fence(release) before writing ready=1, ensuring all
  // pixel writes are visible before Dart observes ready==1. (C-5)
  struct ImageStreamBuffer {
    int64_t  sequence;
    int32_t  width;
    int32_t  height;
    int32_t  bytes_per_row;
    int32_t  format;       // 0=BGRA, 1=RGBA, 2=NV12 video, 3=NV12 full
    int32_t  ready;        // 1=Dart may read, 0=native writing
    int32_t  plane1_bytes_per_row;  // NV12 CbCr plane, else 0
    // BGRA: bytes_per_row * height. NV12: the Y plane (bytes_per_row *
    // height) followed by the CbCr plane (plane1_bytes_per_row *
    // ((height + 1) / 2)), as on macOS.
    uint8_t  pixels[];     // flexible array member
  };

  ImageStreamBuffer* image_stream_buffer_ = nullptr;
  size_t image_stream_buffer_size_ = 0;

  // Written from the main thread, read from the GStreamer streaming thread.
  // Must be atomic to avoid data races and torn reads. (C-4)
  std::atomic<ImageStreamCallback> image_stream_callback_{nullptr};

  int64_t image_stream_sequence_ = 0;

  // MethodChannel fallback frames queued on the main loop but not yet
  // delivered. Shared with the queued callbacks so it outlives the camera.
  std::shared_ptr<std::atomic<int>> image_stream_in_flight_ =
      std::make_shared<std::atomic<int>>(0);

  // Written from the GStreamer streaming thread on first frame, read from the
  // main thread in StartVideoRecording. Must be atomic. (H-2)
  std::atomic<int> actual_width_;
  std::atomic<int> actual_height_;
};

#endif  // CAMERA_H_
