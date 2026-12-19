#include "mirror_transform.h"

#include <mferror.h>
#include <mfobjects.h>

#include <cstdlib>
#include <string>

#include "capture_formats.h"
#include "logging.h"

using Microsoft::WRL::ComPtr;

namespace {

// {00000000-0000-0010-8000-00AA00389B71}: MFVideoFormat_Base, whose first
// field each FOURCC / D3DFORMAT video subtype replaces.
bool IsVideoFormatSubtype(const GUID& subtype) {
  GUID base = subtype;
  base.Data1 = 0;
  return base == MFVideoFormat_Base;
}

HRESULT CopyType(IMFMediaType* from, IMFMediaType** out) {
  ComPtr<IMFMediaType> type;
  HRESULT hr = MFCreateMediaType(&type);
  if (FAILED(hr)) return hr;
  hr = from->CopyAllItems(type.Get());
  if (FAILED(hr)) return hr;
  *out = type.Detach();
  return S_OK;
}

// The signed stride of |type| in a plain (not 2D) buffer: its
// MF_MT_DEFAULT_STRIDE, else the minimum stride for the subtype (negative
// for bottom-up RGB), else the bytes of one row.
LONG DefaultStride(IMFMediaType* type, mirror_utils::Layout layout,
                   UINT32 width) {
  UINT32 stored = 0;
  if (SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &stored)) &&
      stored != 0) {
    return static_cast<LONG>(stored);
  }
  GUID subtype = GUID_NULL;
  LONG stride = 0;
  if (SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) &&
      SUCCEEDED(MFGetStrideForBitmapInfoHeader(subtype.Data1, width,
                                               &stride)) &&
      stride != 0) {
    return stride;
  }
  return static_cast<LONG>(mirror_utils::RowBytes(layout,
                                                  static_cast<int>(width)));
}

}  // namespace

MirrorTransform::MirrorTransform(IMFMediaType* device_type, bool mirrored)
    : device_type_(device_type), mirrored_(mirrored) {
  MFCreateAttributes(&attributes_, 1);
}

mirror_utils::Layout MirrorTransform::LayoutOf(IMFMediaType* type) {
  if (!type) return mirror_utils::Layout::kUnsupported;
  GUID major = GUID_NULL, subtype = GUID_NULL;
  if (FAILED(type->GetGUID(MF_MT_MAJOR_TYPE, &major)) ||
      major != MFMediaType_Video ||
      FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) ||
      !IsVideoFormatSubtype(subtype)) {
    return mirror_utils::Layout::kUnsupported;
  }
  return mirror_utils::LayoutForSubtype(static_cast<uint32_t>(subtype.Data1));
}

HRESULT MirrorTransform::CheckType(IMFMediaType* type) const {
  if (LayoutOf(type) == mirror_utils::Layout::kUnsupported)
    return MF_E_INVALIDMEDIATYPE;
  UINT32 w = 0, h = 0;
  if (FAILED(MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &w, &h)) || w == 0 ||
      h == 0) {
    return MF_E_INVALIDMEDIATYPE;
  }
  return S_OK;
}

// ---------------------------------------------------------------------------
// Streams: one input, one output, fixed.

STDMETHODIMP MirrorTransform::GetStreamLimits(DWORD* input_min,
                                              DWORD* input_max,
                                              DWORD* output_min,
                                              DWORD* output_max) {
  if (!input_min || !input_max || !output_min || !output_max) return E_POINTER;
  *input_min = *input_max = *output_min = *output_max = 1;
  return S_OK;
}

STDMETHODIMP MirrorTransform::GetStreamCount(DWORD* inputs, DWORD* outputs) {
  if (!inputs || !outputs) return E_POINTER;
  *inputs = *outputs = 1;
  return S_OK;
}

STDMETHODIMP MirrorTransform::GetStreamIDs(DWORD, DWORD*, DWORD, DWORD*) {
  return E_NOTIMPL;  // Fixed streams, numbered from 0.
}

STDMETHODIMP MirrorTransform::GetInputStreamInfo(DWORD id,
                                                 MFT_INPUT_STREAM_INFO* info) {
  if (!info) return E_POINTER;
  if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
  info->hnsMaxLatency = 0;
  info->dwFlags =
      MFT_INPUT_STREAM_WHOLE_SAMPLES | MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER;
  info->cbSize = 0;
  info->cbMaxLookahead = 0;
  info->cbAlignment = 0;
  return S_OK;
}

STDMETHODIMP MirrorTransform::GetOutputStreamInfo(
    DWORD id, MFT_OUTPUT_STREAM_INFO* info) {
  if (!info) return E_POINTER;
  if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
  // The effect allocates its own output samples (a mirrored copy, so the
  // camera's buffers, which may be shared or read only, are never written).
  info->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES |
                  MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER |
                  MFT_OUTPUT_STREAM_FIXED_SAMPLE_SIZE |
                  MFT_OUTPUT_STREAM_PROVIDES_SAMPLES;
  info->cbSize = 0;
  info->cbAlignment = 0;
  return S_OK;
}

STDMETHODIMP MirrorTransform::GetAttributes(IMFAttributes** attributes) {
  if (!attributes) return E_POINTER;
  if (!attributes_) return E_NOTIMPL;
  return attributes_.CopyTo(attributes);
}

STDMETHODIMP MirrorTransform::GetInputStreamAttributes(DWORD, IMFAttributes**) {
  return E_NOTIMPL;
}

STDMETHODIMP MirrorTransform::GetOutputStreamAttributes(DWORD,
                                                        IMFAttributes**) {
  return E_NOTIMPL;
}

STDMETHODIMP MirrorTransform::DeleteInputStream(DWORD) { return E_NOTIMPL; }

STDMETHODIMP MirrorTransform::AddInputStreams(DWORD, DWORD*) {
  return E_NOTIMPL;
}

// ---------------------------------------------------------------------------
// Media types: the output is always the input type.

STDMETHODIMP MirrorTransform::GetInputAvailableType(DWORD id, DWORD index,
                                                    IMFMediaType** type) {
  if (!type) return E_POINTER;
  if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
  std::lock_guard<std::mutex> lk(mutex_);
  // The camera's own type when the effect can mirror it. For a compressed
  // one (MJPG) offer the same size and rate uncompressed, so a decoder can
  // be put in front of the effect.
  if (!device_type_) return MF_E_NO_MORE_TYPES;
  if (LayoutOf(device_type_.Get()) != mirror_utils::Layout::kUnsupported) {
    if (index > 0) return MF_E_NO_MORE_TYPES;
    return CopyType(device_type_.Get(), type);
  }
  static const GUID* const kUncompressed[] = {
      &MFVideoFormat_NV12, &MFVideoFormat_YUY2, &MFVideoFormat_RGB32};
  if (index >= sizeof(kUncompressed) / sizeof(kUncompressed[0]))
    return MF_E_NO_MORE_TYPES;
  UINT32 w = 0, h = 0, num = 0, den = 0;
  MFGetAttributeSize(device_type_.Get(), MF_MT_FRAME_SIZE, &w, &h);
  MFGetAttributeRatio(device_type_.Get(), MF_MT_FRAME_RATE, &num, &den);
  ComPtr<IMFMediaType> out;
  HRESULT hr = MFCreateMediaType(&out);
  if (FAILED(hr)) return hr;
  out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  out->SetGUID(MF_MT_SUBTYPE, *kUncompressed[index]);
  out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  out->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
  MFSetAttributeSize(out.Get(), MF_MT_FRAME_SIZE, w, h);
  if (num && den) MFSetAttributeRatio(out.Get(), MF_MT_FRAME_RATE, num, den);
  MFSetAttributeRatio(out.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
  *type = out.Detach();
  return S_OK;
}

STDMETHODIMP MirrorTransform::GetOutputAvailableType(DWORD id, DWORD index,
                                                     IMFMediaType** type) {
  if (!type) return E_POINTER;
  if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
  std::lock_guard<std::mutex> lk(mutex_);
  if (!input_type_) return MF_E_TRANSFORM_TYPE_NOT_SET;
  if (index > 0) return MF_E_NO_MORE_TYPES;
  return CopyType(input_type_.Get(), type);
}

STDMETHODIMP MirrorTransform::SetInputType(DWORD id, IMFMediaType* type,
                                           DWORD flags) {
  if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
  std::lock_guard<std::mutex> lk(mutex_);
  if (pending_) return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
  if (!type) {
    if (flags & MFT_SET_TYPE_TEST_ONLY) return S_OK;
    input_type_.Reset();
    output_type_.Reset();
    return S_OK;
  }
  HRESULT hr = CheckType(type);
  if (FAILED(hr)) {
    DebugLog("MirrorTransform: input type refused (not an uncompressed "
             "format the effect can mirror)");
    return hr;
  }
  if (flags & MFT_SET_TYPE_TEST_ONLY) return S_OK;
  input_type_ = type;
  layout_ = LayoutOf(type);
  MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &width_, &height_);
  default_stride_ = DefaultStride(type, layout_, width_);
  // The output follows the input.
  if (output_type_) {
    DWORD eq_flags = 0;
    if (output_type_->IsEqual(type, &eq_flags) != S_OK) output_type_.Reset();
  }
  GUID subtype = GUID_NULL;
  type->GetGUID(MF_MT_SUBTYPE, &subtype);
  DebugLog("MirrorTransform: input type " +
           capture_formats::SubtypeCode(subtype) +
           " " + std::to_string(width_) + "x" + std::to_string(height_) +
           " stride " + std::to_string(default_stride_));
  return S_OK;
}

STDMETHODIMP MirrorTransform::SetOutputType(DWORD id, IMFMediaType* type,
                                            DWORD flags) {
  if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
  std::lock_guard<std::mutex> lk(mutex_);
  if (pending_) return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
  if (!type) {
    if (!(flags & MFT_SET_TYPE_TEST_ONLY)) output_type_.Reset();
    return S_OK;
  }
  HRESULT hr = CheckType(type);
  if (FAILED(hr)) return hr;
  if (input_type_) {
    // Same subtype and frame size as the input: the effect never converts.
    GUID in_sub = GUID_NULL, out_sub = GUID_NULL;
    UINT32 iw = 0, ih = 0, ow = 0, oh = 0;
    input_type_->GetGUID(MF_MT_SUBTYPE, &in_sub);
    type->GetGUID(MF_MT_SUBTYPE, &out_sub);
    MFGetAttributeSize(input_type_.Get(), MF_MT_FRAME_SIZE, &iw, &ih);
    MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &ow, &oh);
    if (in_sub != out_sub || iw != ow || ih != oh) return MF_E_INVALIDMEDIATYPE;
  }
  if (flags & MFT_SET_TYPE_TEST_ONLY) return S_OK;
  output_type_ = type;
  return S_OK;
}

STDMETHODIMP MirrorTransform::GetInputCurrentType(DWORD id,
                                                  IMFMediaType** type) {
  if (!type) return E_POINTER;
  if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
  std::lock_guard<std::mutex> lk(mutex_);
  if (!input_type_) return MF_E_TRANSFORM_TYPE_NOT_SET;
  return input_type_.CopyTo(type);
}

STDMETHODIMP MirrorTransform::GetOutputCurrentType(DWORD id,
                                                   IMFMediaType** type) {
  if (!type) return E_POINTER;
  if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
  std::lock_guard<std::mutex> lk(mutex_);
  if (output_type_) return output_type_.CopyTo(type);
  if (input_type_) return input_type_.CopyTo(type);
  return MF_E_TRANSFORM_TYPE_NOT_SET;
}

// ---------------------------------------------------------------------------
// Processing: hold one input sample, hand out its mirrored copy.

STDMETHODIMP MirrorTransform::GetInputStatus(DWORD id, DWORD* flags) {
  if (!flags) return E_POINTER;
  if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
  std::lock_guard<std::mutex> lk(mutex_);
  *flags = pending_ ? 0 : MFT_INPUT_STATUS_ACCEPT_DATA;
  return S_OK;
}

STDMETHODIMP MirrorTransform::GetOutputStatus(DWORD* flags) {
  if (!flags) return E_POINTER;
  std::lock_guard<std::mutex> lk(mutex_);
  *flags = pending_ ? MFT_OUTPUT_STATUS_SAMPLE_READY : 0;
  return S_OK;
}

STDMETHODIMP MirrorTransform::SetOutputBounds(LONGLONG, LONGLONG) {
  return E_NOTIMPL;
}

STDMETHODIMP MirrorTransform::ProcessEvent(DWORD, IMFMediaEvent*) {
  return E_NOTIMPL;
}

STDMETHODIMP MirrorTransform::ProcessMessage(MFT_MESSAGE_TYPE message,
                                             ULONG_PTR) {
  switch (message) {
    case MFT_MESSAGE_COMMAND_FLUSH: {
      std::lock_guard<std::mutex> lk(mutex_);
      pending_.Reset();
      return S_OK;
    }
    case MFT_MESSAGE_SET_D3D_MANAGER:
      // Not Direct3D aware: frames arrive in (or are mapped to) system
      // memory, and the mirrored copy is a system memory buffer.
      return E_NOTIMPL;
    default:
      return S_OK;
  }
}

STDMETHODIMP MirrorTransform::ProcessInput(DWORD id, IMFSample* sample,
                                           DWORD) {
  if (!sample) return E_POINTER;
  if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
  std::lock_guard<std::mutex> lk(mutex_);
  if (!input_type_) return MF_E_TRANSFORM_TYPE_NOT_SET;
  if (pending_) return MF_E_NOTACCEPTING;
  pending_ = sample;
  return S_OK;
}

STDMETHODIMP MirrorTransform::ProcessOutput(DWORD, DWORD count,
                                            MFT_OUTPUT_DATA_BUFFER* samples,
                                            DWORD* status) {
  if (!samples || !status) return E_POINTER;
  if (count != 1) return E_INVALIDARG;
  *status = 0;
  samples[0].dwStatus = 0;
  samples[0].pEvents = nullptr;
  ComPtr<IMFSample> in;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!pending_) return MF_E_TRANSFORM_NEED_MORE_INPUT;
    in.Swap(pending_);
  }
  // Unmirrored frames are copied too, so both states hand the sinks the same
  // kind of buffer (system memory, never the decoder's own samples, which
  // may be Direct3D surfaces) and run at the same rate. Passing samples
  // through made a motion JPEG stream slower unmirrored than mirrored.
  const bool mirror = mirrored_.load();
  ComPtr<IMFMediaBuffer> copied = CopiedBuffer(in.Get(), mirror);
  ComPtr<IMFSample> out;
  if (!copied || FAILED(MFCreateSample(&out))) {
    // Could not copy this frame (unexpected layout or a short buffer):
    // pass it through rather than drop it.
    if (frames_refused_.fetch_add(1) == 0) {
      DebugLog("MirrorTransform: a frame could not be mirrored, passing it "
               "through");
    }
    samples[0].pSample = in.Detach();
    return S_OK;
  }
  // Sample time, duration, flags and any other attributes carry over.
  in->CopyAllItems(out.Get());
  LONGLONG t = 0;
  if (SUCCEEDED(in->GetSampleTime(&t))) out->SetSampleTime(t);
  if (SUCCEEDED(in->GetSampleDuration(&t))) out->SetSampleDuration(t);
  DWORD sample_flags = 0;
  if (SUCCEEDED(in->GetSampleFlags(&sample_flags)))
    out->SetSampleFlags(sample_flags);
  out->AddBuffer(copied.Get());
  if (mirror && frames_mirrored_.fetch_add(1) == 0) {
    DebugLog("MirrorTransform: first frame mirrored");
  }
  samples[0].pSample = out.Detach();
  return S_OK;
}

ComPtr<IMFMediaBuffer> MirrorTransform::CopiedBuffer(IMFSample* sample,
                                                     bool mirror) {
  mirror_utils::Layout layout;
  UINT32 width = 0, height = 0;
  LONG default_stride = 0;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    layout = layout_;
    width = width_;
    height = height_;
    default_stride = default_stride_;
  }
  if (layout == mirror_utils::Layout::kUnsupported || !width || !height)
    return nullptr;
  const int w = static_cast<int>(width);
  const int h = static_cast<int>(height);
  const size_t dst_abs =
      static_cast<size_t>(default_stride < 0 ? -default_stride
                                             : default_stride);
  const size_t dst_bytes =
      mirror_utils::RequiredBytes(layout, dst_abs, w, h, height);
  if (dst_bytes == 0) return nullptr;

  DWORD count = 0;
  if (FAILED(sample->GetBufferCount(&count)) || count == 0) return nullptr;
  ComPtr<IMFMediaBuffer> src;
  if (count == 1) {
    if (FAILED(sample->GetBufferByIndex(0, &src))) return nullptr;
  } else if (FAILED(sample->ConvertToContiguousBuffer(&src))) {
    return nullptr;
  }

  ComPtr<IMFMediaBuffer> dst;
  if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(dst_bytes), &dst)))
    return nullptr;
  BYTE* dst_data = nullptr;
  if (FAILED(dst->Lock(&dst_data, nullptr, nullptr))) return nullptr;

  bool ok = false;
  ComPtr<IMF2DBuffer2> src2d;
  if (SUCCEEDED(src.As(&src2d))) {
    // A 2D buffer (e.g. a Direct3D surface): its real pitch, and for planar
    // formats where the chroma planes start.
    BYTE* scan0 = nullptr;
    BYTE* start = nullptr;
    LONG pitch = 0;
    DWORD length = 0;
    if (SUCCEEDED(src2d->Lock2DSize(MF2DBuffer_LockFlags_Read, &scan0, &pitch,
                                    &start, &length))) {
      const size_t abs_pitch = static_cast<size_t>(pitch < 0 ? -pitch : pitch);
      const size_t luma_rows =
          mirror_utils::PlanarLumaRows(length, abs_pitch, h);
      const bool planar = layout == mirror_utils::Layout::kNv12 ||
                          layout == mirror_utils::Layout::kPlanar420;
      const size_t need = mirror_utils::RequiredBytes(
          layout, abs_pitch, w, h, planar ? luma_rows : height);
      if (need <= length) {
        ok = mirror_utils::MirrorCopy(layout, scan0, pitch,
                                      planar ? luma_rows : 0, dst_data,
                                      default_stride, w, h, mirror);
      }
      src2d->Unlock2D();
    }
  } else {
    BYTE* data = nullptr;
    DWORD length = 0;
    if (SUCCEEDED(src->Lock(&data, nullptr, &length))) {
      // A plain buffer is laid out with the media type's default stride.
      if (length >= dst_bytes) {
        const BYTE* top =
            default_stride < 0 ? data + dst_abs * (height - 1) : data;
        ok = mirror_utils::MirrorCopy(layout, top, default_stride, 0, dst_data,
                                      default_stride, w, h, mirror);
      }
      src->Unlock();
    }
  }
  dst->Unlock();
  if (!ok) return nullptr;
  dst->SetCurrentLength(static_cast<DWORD>(dst_bytes));
  return dst;
}
