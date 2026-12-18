#ifndef CAMERA_DESKTOP_LINUX_CAPTURE_FORMATS_H_
#define CAMERA_DESKTOP_LINUX_CAPTURE_FORMATS_H_

// Capture formats on Linux (CameraDesktopSettings.captureFormat): a V4L2
// camera's formats as the formats Dart lists, the GStreamer caps that select
// one, and the maps the method channel carries. The choice itself is in
// capture_format_chooser.h, which is plain C++ and unit tested.

#include <flutter_linux/flutter_linux.h>
#include <gst/gst.h>

#include <string>
#include <vector>

#include "capture_format_chooser.h"

namespace capture_formats {

// The formats of the V4L2 camera at |device_path|, in its order: each pixel
// format the capture pipeline can take (YUYV, UYVY, NV12, MJPG, ...) at each
// of its sizes, with its rates. Discrete rates are listed one by one, a
// stepwise interval as one range. Stepwise sizes list the standard sizes
// within them, as the resolution presets do. False when the device can't be
// opened.
bool ListDeviceFormats(const std::string& device_path,
                       std::vector<capture_format::Format>* out);

// The GStreamer caps that make v4l2src capture |format| at |fps| (> 0), such
// as "video/x-raw,format=YUY2,width=640,height=480,framerate=30/1". Empty
// when the pipeline can't take the format. |*jpeg| tells whether it needs
// jpegdec.
std::string SourceCaps(const capture_format::Format& format, double fps,
                       bool* jpeg);

// |fps| as a GStreamer fraction ("30/1", "30000/1001").
std::string RateFraction(double fps);

// The format v4l2src negotiated (its src pad's |caps|) among |formats|, or
// -1, with its rate in |*fps| (0 when the caps have none).
int FormatOfCaps(GstCaps* caps, const std::vector<capture_format::Format>& formats,
                 double* fps);

// A format as Dart reads it (CameraDesktopCaptureFormat.fromMap), plus
// frameRate when |frame_rate| > 0 (CameraDesktopActiveCaptureFormat).
FlValue* FormatToValue(const capture_format::Format& format,
                       double frame_rate = 0.0);

// Reads the map CameraDesktopCaptureFormatRequest.toMap sends. False when it
// is malformed (no positive width and height).
bool ParseRequest(FlValue* value, capture_format::Request* out);

}  // namespace capture_formats

#endif  // CAMERA_DESKTOP_LINUX_CAPTURE_FORMATS_H_
