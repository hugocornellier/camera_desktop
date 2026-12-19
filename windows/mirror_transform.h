#pragma once

// A capture source effect (IMFCaptureSource::AddEffect) that mirrors camera
// frames horizontally. The capture engine applies source effects
// before frames reach any capture sink, so the preview, the image stream,
// still photos (taken from preview frames) and recordings all see the same
// mirrored frames, like AVCaptureConnection.isVideoMirrored on macOS and the
// videoflip element on Linux.
//
// The effect keeps the camera's own uncompressed format (input type ==
// output type), so it never changes the media type, size or frame rate.
// Every frame is copied into a system memory buffer, mirrored or not, so
// both states cost the same. Turning mirroring off or on (SetMirrored) only
// changes how ProcessOutput copies the next frame: no restart, no
// renegotiation.

#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <windows.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <atomic>
#include <mutex>

#include "mirror_utils.h"

class MirrorTransform
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
          IMFTransform> {
 public:
  // |device_type| is the camera's current media type on the stream the
  // effect is added to. It is offered first as the effect's input type.
  MirrorTransform(IMFMediaType* device_type, bool mirrored);

  void SetMirrored(bool mirrored) { mirrored_.store(mirrored); }
  bool mirrored() const { return mirrored_.load(); }
  // Frames the effect has mirrored, and frames it could not copy (e.g. a
  // layout it does not know) and passed through; for diagnostics.
  long long frames_mirrored() const { return frames_mirrored_.load(); }
  long long frames_refused() const { return frames_refused_.load(); }

  // The layout of |type|'s subtype, or kUnsupported (compressed or unknown).
  static mirror_utils::Layout LayoutOf(IMFMediaType* type);

  // IMFTransform
  STDMETHODIMP GetStreamLimits(DWORD* input_min, DWORD* input_max,
                               DWORD* output_min, DWORD* output_max) override;
  STDMETHODIMP GetStreamCount(DWORD* inputs, DWORD* outputs) override;
  STDMETHODIMP GetStreamIDs(DWORD input_size, DWORD* input_ids,
                            DWORD output_size, DWORD* output_ids) override;
  STDMETHODIMP GetInputStreamInfo(DWORD id,
                                  MFT_INPUT_STREAM_INFO* info) override;
  STDMETHODIMP GetOutputStreamInfo(DWORD id,
                                   MFT_OUTPUT_STREAM_INFO* info) override;
  STDMETHODIMP GetAttributes(IMFAttributes** attributes) override;
  STDMETHODIMP GetInputStreamAttributes(DWORD id,
                                        IMFAttributes** attributes) override;
  STDMETHODIMP GetOutputStreamAttributes(DWORD id,
                                         IMFAttributes** attributes) override;
  STDMETHODIMP DeleteInputStream(DWORD id) override;
  STDMETHODIMP AddInputStreams(DWORD count, DWORD* ids) override;
  STDMETHODIMP GetInputAvailableType(DWORD id, DWORD index,
                                     IMFMediaType** type) override;
  STDMETHODIMP GetOutputAvailableType(DWORD id, DWORD index,
                                      IMFMediaType** type) override;
  STDMETHODIMP SetInputType(DWORD id, IMFMediaType* type,
                            DWORD flags) override;
  STDMETHODIMP SetOutputType(DWORD id, IMFMediaType* type,
                             DWORD flags) override;
  STDMETHODIMP GetInputCurrentType(DWORD id, IMFMediaType** type) override;
  STDMETHODIMP GetOutputCurrentType(DWORD id, IMFMediaType** type) override;
  STDMETHODIMP GetInputStatus(DWORD id, DWORD* flags) override;
  STDMETHODIMP GetOutputStatus(DWORD* flags) override;
  STDMETHODIMP SetOutputBounds(LONGLONG lower, LONGLONG upper) override;
  STDMETHODIMP ProcessEvent(DWORD id, IMFMediaEvent* event) override;
  STDMETHODIMP ProcessMessage(MFT_MESSAGE_TYPE message,
                              ULONG_PTR param) override;
  STDMETHODIMP ProcessInput(DWORD id, IMFSample* sample, DWORD flags) override;
  STDMETHODIMP ProcessOutput(DWORD flags, DWORD count,
                             MFT_OUTPUT_DATA_BUFFER* samples,
                             DWORD* status) override;

 private:
  // A new system memory buffer holding |sample|'s frame, mirrored when
  // |mirror| is true, laid out as the media type says (its default stride).
  // Null when it could not.
  Microsoft::WRL::ComPtr<IMFMediaBuffer> CopiedBuffer(IMFSample* sample,
                                                      bool mirror);
  HRESULT CheckType(IMFMediaType* type) const;

  std::mutex mutex_;
  Microsoft::WRL::ComPtr<IMFMediaType> device_type_;
  Microsoft::WRL::ComPtr<IMFMediaType> input_type_;
  Microsoft::WRL::ComPtr<IMFMediaType> output_type_;
  Microsoft::WRL::ComPtr<IMFSample> pending_;
  Microsoft::WRL::ComPtr<IMFAttributes> attributes_;
  mirror_utils::Layout layout_ = mirror_utils::Layout::kUnsupported;
  UINT32 width_ = 0;
  UINT32 height_ = 0;
  LONG default_stride_ = 0;

  std::atomic<bool> mirrored_;
  std::atomic<long long> frames_mirrored_{0};
  std::atomic<long long> frames_refused_{0};
};
