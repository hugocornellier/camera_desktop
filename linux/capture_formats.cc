#include "capture_formats.h"

#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace capture_formats {

namespace {

int Ioctl(int fd, unsigned long request, void* arg) {
  int r;
  do {
    r = ioctl(fd, request, arg);
  } while (r == -1 && errno == EINTR);
  return r;
}

// The V4L2 pixel formats the capture pipeline can take, as GStreamer names
// them ("image/jpeg" for motion JPEG, which jpegdec decodes).
struct PixelFormat {
  const char* v4l2;
  const char* gst;
};
constexpr PixelFormat kPixelFormats[] = {
    {"YUYV", "YUY2"},  {"UYVY", "UYVY"},  {"YVYU", "YVYU"},
    {"NV12", "NV12"},  {"NV21", "NV21"},  {"YU12", "I420"},
    {"YV12", "YV12"},  {"RGB3", "RGB"},   {"BGR3", "BGR"},
    {"GREY", "GRAY8"}, {"MJPG", "image/jpeg"}, {"JPEG", "image/jpeg"},
};

const char* GstNameOf(const std::string& raw) {
  for (const PixelFormat& p : kPixelFormats) {
    if (raw == p.v4l2) return p.gst;
  }
  return nullptr;
}

// Standard sizes listed for a stepwise or continuous size range, as
// DeviceEnumerator::EnumerateResolutions does.
constexpr uint32_t kStandardSizes[][2] = {
    {320, 240}, {640, 480}, {1280, 720}, {1920, 1080}, {3840, 2160}};

double RateOf(const struct v4l2_fract& interval) {
  if (interval.numerator == 0) return 0.0;
  return static_cast<double>(interval.denominator) /
         static_cast<double>(interval.numerator);
}

std::vector<capture_format::RateRange> RatesOf(int fd, uint32_t pixel_format,
                                               uint32_t width,
                                               uint32_t height) {
  std::vector<capture_format::RateRange> rates;
  struct v4l2_frmivalenum ival;
  memset(&ival, 0, sizeof(ival));
  ival.pixel_format = pixel_format;
  ival.width = width;
  ival.height = height;
  while (Ioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &ival) == 0) {
    if (ival.type == V4L2_FRMIVAL_TYPE_DISCRETE) {
      const double fps = RateOf(ival.discrete);
      bool seen = false;
      for (const auto& r : rates) seen = seen || (r.min == fps && r.max == fps);
      if (fps > 0.0 && !seen) rates.push_back({fps, fps});
    } else {
      // One entry: the longest interval is the lowest rate.
      const double lo = RateOf(ival.stepwise.max);
      const double hi = RateOf(ival.stepwise.min);
      if (hi > 0.0) rates.push_back({lo > 0.0 ? lo : hi, hi});
      break;
    }
    ival.index++;
  }
  return rates;
}

void AddFormat(int fd, uint32_t pixel_format, const std::string& raw,
               uint32_t width, uint32_t height,
               std::vector<capture_format::Format>* out) {
  if (capture_format::FindFormat(*out, width, height, raw) >= 0) return;
  capture_format::Format f;
  f.width = width;
  f.height = height;
  f.raw = raw;
  f.rates = RatesOf(fd, pixel_format, width, height);
  out->push_back(f);
}

FlValue* NumberValue(FlValue* map, const char* key) {
  FlValue* v = fl_value_lookup_string(map, key);
  if (v == nullptr) return nullptr;
  const FlValueType t = fl_value_get_type(v);
  return t == FL_VALUE_TYPE_INT || t == FL_VALUE_TYPE_FLOAT ? v : nullptr;
}

double NumberOf(FlValue* v) {
  return fl_value_get_type(v) == FL_VALUE_TYPE_INT
             ? static_cast<double>(fl_value_get_int(v))
             : fl_value_get_float(v);
}

std::string StringValue(FlValue* map, const char* key) {
  FlValue* v = fl_value_lookup_string(map, key);
  if (v == nullptr || fl_value_get_type(v) != FL_VALUE_TYPE_STRING) return "";
  return fl_value_get_string(v);
}

}  // namespace

bool ListDeviceFormats(const std::string& device_path,
                       std::vector<capture_format::Format>* out) {
  out->clear();
  const int fd = open(device_path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    g_info("[camera_desktop] ListDeviceFormats: can't open %s: %s",
           device_path.c_str(), strerror(errno));
    return false;
  }
  struct v4l2_fmtdesc desc;
  memset(&desc, 0, sizeof(desc));
  desc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  while (Ioctl(fd, VIDIOC_ENUM_FMT, &desc) == 0) {
    const std::string raw = capture_format::FourCC(desc.pixelformat);
    if (GstNameOf(raw) != nullptr) {
      struct v4l2_frmsizeenum size;
      memset(&size, 0, sizeof(size));
      size.pixel_format = desc.pixelformat;
      while (Ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &size) == 0) {
        if (size.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
          AddFormat(fd, desc.pixelformat, raw, size.discrete.width,
                    size.discrete.height, out);
        } else {
          for (const auto& s : kStandardSizes) {
            if (s[0] >= size.stepwise.min_width &&
                s[0] <= size.stepwise.max_width &&
                s[1] >= size.stepwise.min_height &&
                s[1] <= size.stepwise.max_height) {
              AddFormat(fd, desc.pixelformat, raw, s[0], s[1], out);
            }
          }
          break;
        }
        size.index++;
      }
    }
    desc.index++;
  }
  close(fd);
  g_info("[camera_desktop] %s: %zu capture format(s)", device_path.c_str(),
         out->size());
  return true;
}

std::string RateFraction(double fps) {
  gint num = 0, den = 1;
  gst_util_double_to_fraction(fps, &num, &den);
  if (num <= 0 || den <= 0) return "30/1";
  return std::to_string(num) + "/" + std::to_string(den);
}

std::string SourceCaps(const capture_format::Format& format, double fps,
                       bool* jpeg) {
  const char* name = GstNameOf(format.raw);
  if (name == nullptr) return "";
  *jpeg = std::strcmp(name, "image/jpeg") == 0;
  std::string caps =
      *jpeg ? std::string("image/jpeg")
            : std::string("video/x-raw,format=") + name;
  caps += ",width=" + std::to_string(format.width) +
          ",height=" + std::to_string(format.height);
  if (fps > 0.0) caps += ",framerate=" + RateFraction(fps);
  return caps;
}

int FormatOfCaps(GstCaps* caps,
                 const std::vector<capture_format::Format>& formats,
                 double* fps) {
  *fps = 0.0;
  if (caps == nullptr || gst_caps_get_size(caps) == 0) return -1;
  GstStructure* s = gst_caps_get_structure(caps, 0);
  gint width = 0, height = 0;
  if (!gst_structure_get_int(s, "width", &width) ||
      !gst_structure_get_int(s, "height", &height) || width <= 0 ||
      height <= 0) {
    return -1;
  }
  gint num = 0, den = 0;
  if (gst_structure_get_fraction(s, "framerate", &num, &den) && den > 0) {
    *fps = static_cast<double>(num) / static_cast<double>(den);
  }
  const bool jpeg = gst_structure_has_name(s, "image/jpeg");
  const char* format = gst_structure_get_string(s, "format");
  for (size_t i = 0; i < formats.size(); ++i) {
    const capture_format::Format& f = formats[i];
    if (f.width != static_cast<uint32_t>(width) ||
        f.height != static_cast<uint32_t>(height)) {
      continue;
    }
    const char* name = GstNameOf(f.raw);
    if (name == nullptr) continue;
    if (jpeg ? std::strcmp(name, "image/jpeg") == 0
             : format != nullptr && std::strcmp(name, format) == 0) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

FlValue* FormatToValue(const capture_format::Format& format,
                       double frame_rate) {
  FlValue* map = fl_value_new_map();
  fl_value_set_string_take(map, "width", fl_value_new_int(format.width));
  fl_value_set_string_take(map, "height", fl_value_new_int(format.height));
  fl_value_set_string_take(map, "rawEncoding",
                           fl_value_new_string(format.raw.c_str()));
  const std::string encoding = capture_format::EncodingOfRaw(format.raw);
  if (!encoding.empty()) {
    fl_value_set_string_take(map, "encoding",
                             fl_value_new_string(encoding.c_str()));
  }
  FlValue* rates = fl_value_new_list();
  for (const capture_format::RateRange& r : format.rates) {
    FlValue* range = fl_value_new_map();
    fl_value_set_string_take(range, "min", fl_value_new_float(r.min));
    fl_value_set_string_take(range, "max", fl_value_new_float(r.max));
    fl_value_append_take(rates, range);
  }
  fl_value_set_string_take(map, "frameRateRanges", rates);
  if (frame_rate > 0.0) {
    fl_value_set_string_take(map, "frameRate", fl_value_new_float(frame_rate));
  }
  return map;
}

bool ParseRequest(FlValue* value, capture_format::Request* out) {
  if (value == nullptr || fl_value_get_type(value) != FL_VALUE_TYPE_MAP) {
    return false;
  }
  FlValue* w = NumberValue(value, "width");
  FlValue* h = NumberValue(value, "height");
  if (w == nullptr || h == nullptr) return false;
  const double width = NumberOf(w), height = NumberOf(h);
  if (width < 1.0 || height < 1.0 || width > 65535.0 || height > 65535.0) {
    return false;
  }
  out->width = static_cast<uint32_t>(width);
  out->height = static_cast<uint32_t>(height);
  out->encoding = StringValue(value, "encoding");
  out->raw = StringValue(value, "rawEncoding");
  FlValue* rate = NumberValue(value, "frameRate");
  const double fps = rate == nullptr ? 0.0 : NumberOf(rate);
  out->frame_rate = fps > 0.0 ? fps : 0.0;
  return true;
}

}  // namespace capture_formats
