#include "capture_formats.h"

#include <mfapi.h>

#include <cstdio>
#include <cstdint>

#include "fake_camera_source.h"
#include "logging.h"

using Microsoft::WRL::ComPtr;

namespace capture_formats {

namespace {

// KS pin categories (PINNAME_VIDEO_PREVIEW, PINNAME_VIDEO_CAPTURE) as plain
// GUID values, to avoid pulling in ksmedia.h.
constexpr GUID kPinCategoryPreview = {
    0xfb6c4282, 0x0353, 0x11d1, {0x90, 0x5f, 0x00, 0x00, 0xc0, 0xcc, 0x16, 0xba}};
constexpr GUID kPinCategoryCapture = {
    0xfb6c4281, 0x0353, 0x11d1, {0x90, 0x5f, 0x00, 0x00, 0xc0, 0xcc, 0x16, 0xba}};

// Media Foundation's FOURCC subtypes are {XXXXXXXX-0000-0010-8000-00AA00389B71}.
bool IsFourCCSubtype(const GUID& g) {
  static const BYTE kTail[8] = {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
  if (g.Data2 != 0x0000 || g.Data3 != 0x0010) return false;
  for (int i = 0; i < 8; ++i) {
    if (g.Data4[i] != kTail[i]) return false;
  }
  for (int i = 0; i < 4; ++i) {
    const unsigned c = (g.Data1 >> (8 * i)) & 0xFF;
    if (c < 0x20 || c > 0x7E) return false;
  }
  return true;
}

flutter::EncodableValue Str(const char* s) { return flutter::EncodableValue(s); }

// The value of |key| in |map| as a number, or false.
bool NumberArg(const flutter::EncodableMap& map, const char* key, double* out) {
  auto it = map.find(Str(key));
  if (it == map.end()) return false;
  if (const int32_t* i = std::get_if<int32_t>(&it->second)) {
    *out = static_cast<double>(*i);
    return true;
  }
  if (const int64_t* l = std::get_if<int64_t>(&it->second)) {
    *out = static_cast<double>(*l);
    return true;
  }
  if (const double* d = std::get_if<double>(&it->second)) {
    *out = *d;
    return true;
  }
  return false;
}

// The value of |key| in |map| as a string, or empty.
std::string StringArg(const flutter::EncodableMap& map, const char* key) {
  auto it = map.find(Str(key));
  if (it == map.end()) return {};
  const std::string* s = std::get_if<std::string>(&it->second);
  return s ? *s : std::string();
}

}  // namespace

std::string SubtypeCode(const GUID& subtype) {
  if (subtype == MFVideoFormat_RGB32) return "RGB32";
  if (subtype == MFVideoFormat_ARGB32) return "ARGB32";
  if (subtype == MFVideoFormat_RGB24) return "RGB24";
  if (subtype == MFVideoFormat_RGB555) return "RGB555";
  if (subtype == MFVideoFormat_RGB565) return "RGB565";
  if (subtype == MFVideoFormat_RGB8) return "RGB8";
  if (IsFourCCSubtype(subtype)) {
    return capture_format::FourCC(static_cast<uint32_t>(subtype.Data1));
  }
  char buf[16];
  std::snprintf(buf, sizeof(buf), "0x%08lX",
                static_cast<unsigned long>(subtype.Data1));
  return buf;
}

bool ModeOfType(IMFMediaType* type, capture_format::Mode* out) {
  GUID major = GUID_NULL;
  if (FAILED(type->GetGUID(MF_MT_MAJOR_TYPE, &major)) ||
      major != MFMediaType_Video) {
    return false;
  }
  UINT32 w = 0, h = 0;
  if (FAILED(MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &w, &h)) || w == 0 ||
      h == 0) {
    return false;
  }
  GUID subtype = GUID_NULL;
  type->GetGUID(MF_MT_SUBTYPE, &subtype);
  UINT32 num = 0, den = 0;
  double fps = 0.0;
  if (SUCCEEDED(MFGetAttributeRatio(type, MF_MT_FRAME_RATE, &num, &den)) &&
      den != 0) {
    fps = static_cast<double>(num) / static_cast<double>(den);
  }
  out->width = w;
  out->height = h;
  out->raw = SubtypeCode(subtype);
  out->fps = fps;
  return true;
}

void ListSourceModes(IMFCaptureSource* source, DWORD stream,
                     std::vector<capture_format::Mode>* modes,
                     std::vector<ComPtr<IMFMediaType>>* types) {
  for (DWORD i = 0;; ++i) {
    ComPtr<IMFMediaType> type;
    if (FAILED(source->GetAvailableDeviceMediaType(stream, i, &type))) break;
    capture_format::Mode mode;
    if (!ModeOfType(type.Get(), &mode)) continue;
    modes->push_back(mode);
    if (types) types->push_back(type);
  }
}

HRESULT ListCameraFormats(const std::wstring& symbolic_link,
                          std::vector<capture_format::Format>* out) {
  ComPtr<IMFMediaSource> source;
  HRESULT hr = S_OK;
#ifdef CAMERA_DESKTOP_FAKE_CAMERA
  if (symbolic_link == kFakeCameraSymbolicLink) {
    hr = CreateFakeCameraSource(&source);
  } else
#endif
  {
    ComPtr<IMFAttributes> attrs;
    hr = MFCreateAttributes(&attrs, 2);
    if (SUCCEEDED(hr)) {
      hr = attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                          MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    }
    if (SUCCEEDED(hr)) {
      hr = attrs->SetString(
          MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
          symbolic_link.c_str());
    }
    if (SUCCEEDED(hr)) hr = MFCreateDeviceSource(attrs.Get(), &source);
  }
  if (FAILED(hr)) {
    DebugLog("ListCameraFormats: opening the camera failed " + HrToString(hr));
    return hr;
  }

  ComPtr<IMFPresentationDescriptor> presentation;
  hr = source->CreatePresentationDescriptor(&presentation);
  DWORD count = 0;
  if (SUCCEEDED(hr)) hr = presentation->GetStreamDescriptorCount(&count);

  // The stream the capture engine previews from: the preview pin, else the
  // capture pin, else the first video stream.
  ComPtr<IMFStreamDescriptor> chosen;
  int chosen_rank = 0;
  for (DWORD i = 0; SUCCEEDED(hr) && i < count; ++i) {
    BOOL selected = FALSE;
    ComPtr<IMFStreamDescriptor> descriptor;
    if (FAILED(presentation->GetStreamDescriptorByIndex(i, &selected,
                                                        &descriptor))) {
      continue;
    }
    ComPtr<IMFMediaTypeHandler> handler;
    GUID major = GUID_NULL;
    if (FAILED(descriptor->GetMediaTypeHandler(&handler)) ||
        FAILED(handler->GetMajorType(&major)) || major != MFMediaType_Video) {
      continue;
    }
    GUID category = GUID_NULL;
    descriptor->GetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, &category);
    const int rank = category == kPinCategoryPreview   ? 3
                     : category == kPinCategoryCapture ? 2
                                                       : 1;
    if (rank > chosen_rank) {
      chosen = descriptor;
      chosen_rank = rank;
    }
  }

  std::vector<capture_format::Mode> modes;
  if (SUCCEEDED(hr) && chosen) {
    ComPtr<IMFMediaTypeHandler> handler;
    hr = chosen->GetMediaTypeHandler(&handler);
    DWORD types = 0;
    if (SUCCEEDED(hr)) hr = handler->GetMediaTypeCount(&types);
    for (DWORD i = 0; SUCCEEDED(hr) && i < types; ++i) {
      ComPtr<IMFMediaType> type;
      if (FAILED(handler->GetMediaTypeByIndex(i, &type))) continue;
      capture_format::Mode mode;
      if (ModeOfType(type.Get(), &mode)) modes.push_back(mode);
    }
  }
  source->Shutdown();
  if (FAILED(hr)) {
    DebugLog("ListCameraFormats: listing media types failed " + HrToString(hr));
    return hr;
  }
  *out = capture_format::GroupModes(modes);
  DebugLog("ListCameraFormats: " + std::to_string(modes.size()) +
           " media type(s), " + std::to_string(out->size()) + " format(s)");
  return S_OK;
}

flutter::EncodableMap FormatToMap(const capture_format::Format& format,
                                  double frame_rate) {
  flutter::EncodableList rates;
  for (const capture_format::RateRange& r : format.rates) {
    rates.push_back(flutter::EncodableValue(flutter::EncodableMap{
        {Str("min"), flutter::EncodableValue(r.min)},
        {Str("max"), flutter::EncodableValue(r.max)},
    }));
  }
  flutter::EncodableMap map{
      {Str("width"), flutter::EncodableValue(static_cast<int32_t>(format.width))},
      {Str("height"),
       flutter::EncodableValue(static_cast<int32_t>(format.height))},
      {Str("rawEncoding"), flutter::EncodableValue(format.raw)},
      {Str("frameRateRanges"), flutter::EncodableValue(rates)},
  };
  const std::string encoding = capture_format::EncodingOfRaw(format.raw);
  if (!encoding.empty()) map[Str("encoding")] = flutter::EncodableValue(encoding);
  if (frame_rate > 0.0) map[Str("frameRate")] = flutter::EncodableValue(frame_rate);
  return map;
}

bool ParseRequest(const flutter::EncodableValue& value,
                  capture_format::Request* out) {
  const auto* map = std::get_if<flutter::EncodableMap>(&value);
  if (!map) return false;
  double width = 0.0, height = 0.0, rate = 0.0;
  if (!NumberArg(*map, "width", &width) || !NumberArg(*map, "height", &height) ||
      width < 1.0 || height < 1.0 || width > 65535.0 || height > 65535.0) {
    return false;
  }
  out->width = static_cast<uint32_t>(width);
  out->height = static_cast<uint32_t>(height);
  out->encoding = StringArg(*map, "encoding");
  out->raw = StringArg(*map, "rawEncoding");
  out->frame_rate = NumberArg(*map, "frameRate", &rate) && rate > 0.0 ? rate : 0.0;
  return true;
}

}  // namespace capture_formats
