#pragma once

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

#include "square_crop.h"

// Records square videos (CameraDesktopSettings.squareSize) to an MP4 file.
//
// The capture engine's record sink writes the camera's whole frames and has
// no place to change them, so these recordings are made from the preview's
// frames instead, with a sink writer and a microphone of their own.
class SquareRecorder {
 public:
  struct Options {
    std::wstring path;
    square_crop::Config square;
    int fps = 30;
    int video_bitrate = 0;
    bool enable_audio = false;
    std::wstring microphone_id;  // Empty for the system's default.
    int audio_bitrate = 0;  // <= 0 for the default.
    // Called at most once, on a Media Foundation thread, when the microphone
    // stops during the recording. The video goes on without sound.
    std::function<void(HRESULT)> on_microphone_lost;
  };

  explicit SquareRecorder(Options options);
  // Stops without finishing the file, unless Finish was called.
  ~SquareRecorder();

  SquareRecorder(const SquareRecorder&) = delete;
  SquareRecorder& operator=(const SquareRecorder&) = delete;

  // Opens the file, and the microphone if asked. Without a usable microphone
  // it records without audio, or fails when |microphone_id| chose one. Needs
  // COM, like Finish.
  HRESULT Start();

  // Records a tightly packed BGRA frame captured at |sample_time| (100 ns
  // units). Does nothing after Finish.
  void AddFrame(const uint8_t* bgra, int width, int height,
                LONGLONG sample_time);

  // Finishes the file. Blocks until it is written.
  HRESULT Finish();

  const Options& options() const { return options_; }

 private:
  class MicrophoneCallback;

  // Maps a stream's own sample times to the recording's, which start at 0
  // with the first video frame.
  struct Timeline {
    bool started = false;
    LONGLONG offset = 0;
  };

  HRESULT OpenMicrophone();
  void CloseMicrophone();
  HRESULT CreateWriter(bool audio);
  HRESULT AddVideoStream(IMFSinkWriter* writer);
  HRESULT AddAudioStream(IMFSinkWriter* writer);
  // Also requests the next sample.
  void OnMicrophoneSample(HRESULT status, DWORD flags, LONGLONG sample_time,
                          IMFSample* sample);
  HRESULT ReadMicrophone();
  void MicrophoneLost(HRESULT hr);
  LONGLONG RecordingTime(Timeline* timeline, LONGLONG sample_time);

  const Options options_;
  square_crop::SquareCrop crop_;

  // Guards everything below: frames, audio and Finish come from different
  // threads.
  std::mutex mutex_;
  Microsoft::WRL::ComPtr<IMFSinkWriter> writer_;
  DWORD video_stream_ = 0;
  DWORD audio_stream_ = 0;
  bool has_video_ = false;
  std::chrono::steady_clock::time_point origin_;
  Timeline video_time_;
  Timeline audio_time_;
  LONGLONG last_video_time_ = -1;

  // Not guarded by mutex_: set before the first read, reset after Detach.
  Microsoft::WRL::ComPtr<IMFMediaSource> microphone_;
  Microsoft::WRL::ComPtr<IMFSourceReader> microphone_reader_;
  Microsoft::WRL::ComPtr<MicrophoneCallback> microphone_callback_;
};
