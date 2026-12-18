#pragma once

// Capture formats on Windows (CameraDesktopSettings.captureFormat): a
// camera's device media types as the formats Dart lists, and the maps the
// method channel carries. The choice itself is in capture_format_chooser.h,
// which is plain C++ and unit tested.

#include <flutter/encodable_value.h>
#include <mfidl.h>
#include <mfcaptureengine.h>
#include <wrl/client.h>

#include <string>
#include <vector>

#include "capture_format_chooser.h"

namespace capture_formats {

// The four-character code of a Media Foundation video subtype (YUY2, NV12,
// MJPG, ...), or a name for the subtypes that are not one (RGB32, ...).
std::string SubtypeCode(const GUID& subtype);

// The size, encoding and rate of a device media type. False when it is not
// a video type with a size; fps is 0 when it has no rate.
bool ModeOfType(IMFMediaType* type, capture_format::Mode* out);

// The device media types of |stream| of the engine's source, in its order,
// with their modes. Types without a size are left out.
void ListSourceModes(IMFCaptureSource* source, DWORD stream,
                     std::vector<capture_format::Mode>* modes,
                     std::vector<Microsoft::WRL::ComPtr<IMFMediaType>>* types);

// The formats of the camera at |symbolic_link|, opening it without an
// engine: the media types of its preview stream when it has one, else its
// capture stream, else its first stream.
HRESULT ListCameraFormats(const std::wstring& symbolic_link,
                          std::vector<capture_format::Format>* out);

// A format as Dart reads it (CameraDesktopCaptureFormat.fromMap), plus
// frameRate when |frame_rate| > 0 (CameraDesktopActiveCaptureFormat).
flutter::EncodableMap FormatToMap(const capture_format::Format& format,
                                  double frame_rate = 0.0);

// Reads the map CameraDesktopCaptureFormatRequest.toMap sends. False when it
// is malformed (no positive width and height).
bool ParseRequest(const flutter::EncodableValue& value,
                  capture_format::Request* out);

}  // namespace capture_formats
