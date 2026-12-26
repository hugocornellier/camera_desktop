#include "photo_handler.h"

#include <gio/gio.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>

#include <cstdio>
#include <vector>

// The square picture of an RGBA |sample|, or null.
static GstSample* CropToSquare(GstSample* sample,
                               const square_crop::Config& square) {
  GstVideoInfo info;
  GstVideoFrame frame;
  GstCaps* caps = gst_sample_get_caps(sample);
  if (!caps || !gst_video_info_from_caps(&info, caps) ||
      !gst_video_frame_map(&frame, &info, gst_sample_get_buffer(sample),
                           GST_MAP_READ)) {
    return nullptr;
  }
  square_crop::SquareCrop crop(square);
  const std::vector<uint8_t>& pixels = crop.Crop(
      static_cast<const uint8_t*>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 0)),
      GST_VIDEO_FRAME_WIDTH(&frame), GST_VIDEO_FRAME_HEIGHT(&frame),
      static_cast<size_t>(GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0)));
  GstBuffer* buffer = gst_buffer_new_allocate(nullptr, pixels.size(), nullptr);
  gst_buffer_fill(buffer, 0, pixels.data(), pixels.size());
  gst_video_frame_unmap(&frame);

  GstCaps* square_caps = gst_caps_copy(caps);
  gst_caps_set_simple(square_caps, "width", G_TYPE_INT, square.size, "height",
                      G_TYPE_INT, square.size, nullptr);
  GstSample* cropped = gst_sample_new(buffer, square_caps, nullptr, nullptr);
  gst_caps_unref(square_caps);
  gst_buffer_unref(buffer);
  return cropped;
}

bool PhotoHandler::TakePicture(GstElement* appsink,
                               const std::string& output_path,
                               const square_crop::Config& square,
                               GError** error) {
  if (!appsink) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Appsink is null, camera not initialized");
    return false;
  }

  // Use the last-sample property (read-only) to avoid consumer conflicts
  // with the preview stream.
  GstSample* sample = nullptr;
  g_object_get(appsink, "last-sample", &sample, nullptr);
  if (!sample) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "No frame available for capture");
    return false;
  }

  if (square.size > 0) {
    GstSample* cropped = CropToSquare(sample, square);
    gst_sample_unref(sample);
    if (!cropped) {
      g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                  "Failed to crop the frame to a square");
      return false;
    }
    sample = cropped;
  }

  // Convert the RGBA sample to JPEG.
  GstCaps* jpeg_caps = gst_caps_from_string("image/jpeg");
  GError* convert_error = nullptr;
  GstSample* converted = gst_video_convert_sample(
      sample, jpeg_caps, GST_SECOND * 5, &convert_error);
  gst_caps_unref(jpeg_caps);
  gst_sample_unref(sample);

  if (!converted) {
    g_propagate_error(error, convert_error);
    return false;
  }

  // Extract the JPEG buffer and write to file.
  GstBuffer* buffer = gst_sample_get_buffer(converted);
  GstMapInfo map;
  if (!gst_buffer_map(buffer, &map, GST_MAP_READ)) {
    gst_sample_unref(converted);
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to map JPEG buffer");
    return false;
  }

  FILE* file = fopen(output_path.c_str(), "wb");
  if (!file) {
    gst_buffer_unmap(buffer, &map);
    gst_sample_unref(converted);
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to open output file: %s", output_path.c_str());
    return false;
  }

  size_t written = fwrite(map.data, 1, map.size, file);
  fclose(file);
  gst_buffer_unmap(buffer, &map);
  gst_sample_unref(converted);

  if (written != map.size) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Incomplete write to output file");
    return false;
  }

  return true;
}
