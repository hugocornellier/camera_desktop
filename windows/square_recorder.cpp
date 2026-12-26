#include "square_recorder.h"

#include <mferror.h>
#include <mmdeviceapi.h>
#include <objbase.h>
#include <wrl/implements.h>

#include <utility>

#include "logging.h"
#include "pixel_utils.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr LONGLONG kSecond = 10'000'000;  // In 100 ns units.
constexpr UINT32 kAudioRate = 48000;
constexpr UINT32 kAudioChannels = 2;

// The AAC encoder takes only these rates, in bytes a second.
UINT32 AacBytesPerSecond(int bitrate) {
  if (bitrate <= 0) return 16000;
  for (UINT32 bytes : {12000u, 16000u, 20000u}) {
    if (static_cast<UINT32>(bitrate) / 8 <= bytes) return bytes;
  }
  return 24000;
}

HRESULT CreateVideoType(const GUID& subtype, int size, int fps,
                        IMFMediaType** out) {
  ComPtr<IMFMediaType> type;
  HRESULT hr = MFCreateMediaType(&type);
  if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_SUBTYPE, subtype);
  if (SUCCEEDED(hr)) {
    hr = type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  }
  if (SUCCEEDED(hr)) {
    hr = MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE,
                            static_cast<UINT32>(size),
                            static_cast<UINT32>(size));
  }
  if (SUCCEEDED(hr)) {
    hr = MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE,
                             static_cast<UINT32>(fps), 1);
  }
  if (SUCCEEDED(hr)) {
    hr = MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
  }
  // What pixel_utils::ConvertBgraToNv12 writes.
  if (SUCCEEDED(hr)) {
    hr = type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
  }
  if (SUCCEEDED(hr)) {
    hr = type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
  }
  if (SUCCEEDED(hr)) *out = type.Detach();
  return hr;
}

HRESULT CreateAudioType(const GUID& subtype, UINT32 bytes_per_second,
                        IMFMediaType** out) {
  ComPtr<IMFMediaType> type;
  HRESULT hr = MFCreateMediaType(&type);
  if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
  if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_SUBTYPE, subtype);
  if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
  if (SUCCEEDED(hr)) {
    hr = type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioRate);
  }
  if (SUCCEEDED(hr)) {
    hr = type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kAudioChannels);
  }
  if (SUCCEEDED(hr)) {
    hr = type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, bytes_per_second);
  }
  if (SUCCEEDED(hr)) *out = type.Detach();
  return hr;
}

}  // namespace

// Asynchronous: a blocking ReadSample may never return after a shutdown.
class SquareRecorder::MicrophoneCallback
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
          IMFSourceReaderCallback> {
 public:
  explicit MicrophoneCallback(SquareRecorder* recorder)
      : recorder_(recorder) {}

  // Waits for a sample being handled; later ones are ignored.
  void Detach() {
    std::lock_guard<std::mutex> lk(mutex_);
    recorder_ = nullptr;
  }

  IFACEMETHODIMP OnReadSample(HRESULT status, DWORD, DWORD flags,
                              LONGLONG sample_time,
                              IMFSample* sample) override {
    std::lock_guard<std::mutex> lk(mutex_);
    if (recorder_) {
      recorder_->OnMicrophoneSample(status, flags, sample_time, sample);
    }
    return S_OK;
  }
  IFACEMETHODIMP OnFlush(DWORD) override { return S_OK; }
  IFACEMETHODIMP OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }

 private:
  std::mutex mutex_;
  SquareRecorder* recorder_;
};

SquareRecorder::SquareRecorder(Options options)
    : options_(std::move(options)), crop_(options_.square) {}

SquareRecorder::~SquareRecorder() { CloseMicrophone(); }

HRESULT SquareRecorder::Start() {
  HRESULT hr = E_FAIL;
  if (options_.enable_audio) {
    hr = OpenMicrophone();
    if (SUCCEEDED(hr)) hr = CreateWriter(true);
    if (FAILED(hr)) {
      DebugLog("SquareRecorder: no audio " + HrToString(hr));
      CloseMicrophone();
      if (!options_.microphone_id.empty()) return hr;
    }
  }
  // A writer keeps the streams it was given: start over without audio.
  if (FAILED(hr)) hr = CreateWriter(false);
  if (FAILED(hr)) return hr;
  if (microphone_reader_) {
    hr = ReadMicrophone();
    if (FAILED(hr)) {
      DebugLog("SquareRecorder: cannot read the microphone " +
               HrToString(hr));
      if (!options_.microphone_id.empty()) return hr;
    }
  }
  return S_OK;
}

HRESULT SquareRecorder::OpenMicrophone() {
  ComPtr<IMFAttributes> attrs;
  HRESULT hr = MFCreateAttributes(&attrs, 2);
  if (SUCCEEDED(hr)) {
    hr = attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_AUDCAP_GUID);
  }
  // The default device: the first enumerated one can be a virtual one that
  // records silence. The endpoint ID and role attributes must not be combined.
  if (SUCCEEDED(hr)) {
    hr = options_.microphone_id.empty()
             ? attrs->SetUINT32(
                   MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_AUDCAP_ROLE, eMultimedia)
             : attrs->SetString(
                   MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_AUDCAP_ENDPOINT_ID,
                   options_.microphone_id.c_str());
  }
  if (SUCCEEDED(hr)) hr = MFCreateDeviceSource(attrs.Get(), &microphone_);
  ComPtr<IMFAttributes> reader_attrs;
  if (SUCCEEDED(hr)) hr = MFCreateAttributes(&reader_attrs, 1);
  if (SUCCEEDED(hr)) {
    microphone_callback_ = Microsoft::WRL::Make<MicrophoneCallback>(this);
    hr = microphone_callback_
             ? reader_attrs->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK,
                                        microphone_callback_.Get())
             : E_OUTOFMEMORY;
  }
  if (SUCCEEDED(hr)) {
    hr = MFCreateSourceReaderFromMediaSource(
        microphone_.Get(), reader_attrs.Get(), &microphone_reader_);
  }
  if (FAILED(hr)) return hr;

  // Best effort: otherwise the writer converts the microphone's own format.
  ComPtr<IMFMediaType> pcm;
  if (SUCCEEDED(CreateAudioType(MFAudioFormat_PCM,
                                kAudioRate * kAudioChannels * 2, &pcm)) &&
      SUCCEEDED(pcm->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT,
                               kAudioChannels * 2))) {
    microphone_reader_->SetCurrentMediaType(
        static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr,
        pcm.Get());
  }
  return S_OK;
}

void SquareRecorder::CloseMicrophone() {
  // Detach first: a sample being handled still uses the reader.
  if (microphone_callback_) microphone_callback_->Detach();
  if (microphone_) microphone_->Shutdown();
  microphone_reader_.Reset();
  microphone_callback_.Reset();
  microphone_.Reset();
}

HRESULT SquareRecorder::CreateWriter(bool audio) {
  ComPtr<IMFAttributes> attrs;
  HRESULT hr = MFCreateAttributes(&attrs, 1);
  // Frames come from a live camera: writing must not wait.
  if (SUCCEEDED(hr)) {
    hr = attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
  }
  ComPtr<IMFSinkWriter> writer;
  if (SUCCEEDED(hr)) {
    hr = MFCreateSinkWriterFromURL(options_.path.c_str(), nullptr, attrs.Get(),
                                   &writer);
  }
  if (SUCCEEDED(hr)) hr = AddVideoStream(writer.Get());
  if (SUCCEEDED(hr) && audio) hr = AddAudioStream(writer.Get());
  if (SUCCEEDED(hr)) hr = writer->BeginWriting();
  if (FAILED(hr)) {
    DebugLog("SquareRecorder: CreateWriter audio=" + std::to_string(audio) +
             " failed " + HrToString(hr));
    return hr;
  }
  std::lock_guard<std::mutex> lk(mutex_);
  writer_ = writer;
  return S_OK;
}

HRESULT SquareRecorder::AddVideoStream(IMFSinkWriter* writer) {
  const int size = options_.square.size;
  ComPtr<IMFMediaType> output;
  ComPtr<IMFMediaType> input;
  HRESULT hr =
      CreateVideoType(MFVideoFormat_H264, size, options_.fps, &output);
  if (SUCCEEDED(hr)) {
    hr = output->SetUINT32(MF_MT_AVG_BITRATE,
                           static_cast<UINT32>(options_.video_bitrate));
  }
  if (SUCCEEDED(hr)) hr = writer->AddStream(output.Get(), &video_stream_);
  if (SUCCEEDED(hr)) {
    hr = CreateVideoType(MFVideoFormat_NV12, size, options_.fps, &input);
  }
  if (SUCCEEDED(hr)) {
    hr = input->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(size));
  }
  if (SUCCEEDED(hr)) {
    hr = writer->SetInputMediaType(video_stream_, input.Get(), nullptr);
  }
  return hr;
}

HRESULT SquareRecorder::AddAudioStream(IMFSinkWriter* writer) {
  ComPtr<IMFMediaType> output;
  ComPtr<IMFMediaType> input;
  HRESULT hr =
      CreateAudioType(MFAudioFormat_AAC,
                      AacBytesPerSecond(options_.audio_bitrate), &output);
  if (SUCCEEDED(hr)) hr = writer->AddStream(output.Get(), &audio_stream_);
  if (SUCCEEDED(hr)) {
    hr = microphone_reader_->GetCurrentMediaType(
        static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &input);
  }
  if (SUCCEEDED(hr)) {
    hr = writer->SetInputMediaType(audio_stream_, input.Get(), nullptr);
  }
  return hr;
}

LONGLONG SquareRecorder::RecordingTime(Timeline* timeline,
                                       LONGLONG sample_time) {
  if (!timeline->started) {
    // The camera and the microphone may count from different moments: line
    // them up by when their first samples arrive.
    const auto elapsed = std::chrono::steady_clock::now() - origin_;
    timeline->started = true;
    timeline->offset =
        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() /
            100 -
        sample_time;
  }
  return sample_time + timeline->offset;
}

void SquareRecorder::AddFrame(const uint8_t* bgra, int width, int height,
                              LONGLONG sample_time) {
  std::lock_guard<std::mutex> lk(mutex_);
  if (!writer_) return;

  if (!has_video_) origin_ = std::chrono::steady_clock::now();
  LONGLONG time = has_video_ ? RecordingTime(&video_time_, sample_time) : 0;
  if (!has_video_) video_time_ = {true, -sample_time};
  if (time <= last_video_time_) return;

  const int size = options_.square.size;
  const size_t luma = static_cast<size_t>(size) * static_cast<size_t>(size);
  const DWORD length = static_cast<DWORD>(luma + luma / 2);
  ComPtr<IMFMediaBuffer> buffer;
  ComPtr<IMFSample> sample;
  BYTE* data = nullptr;
  HRESULT hr = MFCreateMemoryBuffer(length, &buffer);
  if (SUCCEEDED(hr)) hr = buffer->Lock(&data, nullptr, nullptr);
  if (SUCCEEDED(hr)) {
    const std::vector<uint8_t>& square =
        crop_.Crop(bgra, width, height, static_cast<size_t>(width) * 4);
    pixel_utils::ConvertBgraToNv12(data, size, data + luma, size,
                                   square.data(), size * 4, size, size,
                                   /*full_range=*/false);
    buffer->Unlock();
    hr = buffer->SetCurrentLength(length);
  }
  if (SUCCEEDED(hr)) hr = MFCreateSample(&sample);
  if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
  if (SUCCEEDED(hr)) hr = sample->SetSampleTime(time);
  if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(kSecond / options_.fps);
  if (SUCCEEDED(hr)) hr = writer_->WriteSample(video_stream_, sample.Get());
  if (FAILED(hr)) {
    DebugLog("SquareRecorder: dropped a frame " + HrToString(hr));
    return;
  }
  has_video_ = true;
  last_video_time_ = time;
}

HRESULT SquareRecorder::ReadMicrophone() {
  return microphone_reader_->ReadSample(
      static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0, nullptr,
      nullptr, nullptr, nullptr);
}

void SquareRecorder::OnMicrophoneSample(HRESULT status, DWORD flags,
                                        LONGLONG sample_time,
                                        IMFSample* sample) {
  if (FAILED(status) ||
      (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))) {
    MicrophoneLost(status);
    return;
  }
  if (sample) {
    std::lock_guard<std::mutex> lk(mutex_);
    // The recording starts with the first video frame.
    if (writer_ && has_video_) {
      const LONGLONG time = RecordingTime(&audio_time_, sample_time);
      if (SUCCEEDED(sample->SetSampleTime(time))) {
        writer_->WriteSample(audio_stream_, sample);
      }
    }
  }
  const HRESULT hr = ReadMicrophone();
  if (FAILED(hr)) MicrophoneLost(hr);
}

void SquareRecorder::MicrophoneLost(HRESULT hr) {
  DebugLog("SquareRecorder: microphone ended " + HrToString(hr));
  if (options_.on_microphone_lost) options_.on_microphone_lost(hr);
}

HRESULT SquareRecorder::Finish() {
  CloseMicrophone();
  ComPtr<IMFSinkWriter> writer;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    writer = std::move(writer_);
    writer_.Reset();
  }
  const HRESULT hr = writer ? writer->Finalize() : E_UNEXPECTED;
  DebugLog("SquareRecorder: Finalize " + HrToString(hr));
  return hr;
}
