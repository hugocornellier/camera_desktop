#ifndef PHOTO_HANDLER_H_
#define PHOTO_HANDLER_H_

#include <gst/gst.h>
#include <string>

#include "square_crop.h"

class PhotoHandler {
 public:
  // Captures a still image from the appsink's last-sample property (read-only,
  // no consumer conflict with the preview stream). Converts the RGBA frame to
  // JPEG via gst_video_convert_sample and writes it to |output_path|, as a
  // square picture when |square| has a size.
  // Returns true on success; sets |error| on failure.
  static bool TakePicture(GstElement* appsink,
                          const std::string& output_path,
                          const square_crop::Config& square,
                          GError** error);
};

#endif  // PHOTO_HANDLER_H_
