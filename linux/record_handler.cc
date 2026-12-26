#include "record_handler.h"

#include <glib/gstdio.h>
#include <gst/video/video.h>

#include <algorithm>
#include <cstdio>

// H-5: Maximum recording queue size.
// Bounds RAM consumed by the recording branch if the encoder falls behind
// (e.g., during an antivirus scan or CPU spike). Backpressure will propagate
// upstream rather than silently consuming all available memory.
static const guint64 kRecQueueMaxTimeNs = 3 * GST_SECOND;  // 3 s time limit
static const guint kRecQueueMaxBytes = 256 * 1024 * 1024;  // 256 MB hard cap

// Video encoder candidates in order of preference.
static const char* kEncoderCandidates[] = {
    "x264enc",
    "vah264enc",
    "vaapih264enc",
    "openh264enc",
};
static const int kNumEncoderCandidates = 4;

// Audio encoder candidates in order of preference.
static const char* kAudioEncoderCandidates[] = {
    "opusenc",
    "avenc_aac",
    "voaacenc",
    "lamemp3enc",
};
static const int kNumAudioEncoderCandidates = 4;

// Marks the source of a chosen microphone, to know its errors by.
static const char kMicrophoneKey[] = "camera-desktop-microphone";

static bool HasFactory(const char* name) {
  GstElementFactory* factory = gst_element_factory_find(name);
  if (!factory) return false;
  gst_object_unref(factory);
  return true;
}

struct RecordHandler::StopData {
  FlMethodCall* method_call;  // Ref held.
  std::string output_path;
  std::string container;
  std::string video_codec;
  std::string audio_codec;
};

RecordHandler::RecordHandler() = default;

RecordHandler::~RecordHandler() {
  // The camera's pipeline is stopped before its RecordHandler goes, so no
  // streaming thread can add a new idle source now.
  // Destroying a source that already ran is a no-op.
  GSource* source = stop_source_.exchange(nullptr);
  if (source) {
    g_source_destroy(source);
    g_source_unref(source);
  }
  if (pending_stop_) {
    g_autoptr(FlValue) details = fl_value_new_null();
    fl_method_call_respond_error(pending_stop_->method_call,
                                 "recording_stop_failed",
                                 "Camera closed before the recording was "
                                 "finalized",
                                 details, nullptr);
    g_object_unref(pending_stop_->method_call);
    delete pending_stop_;
    pending_stop_ = nullptr;
  }
  RemoveBranch();
}

std::string RecordHandler::DetectEncoder() {
  for (int i = 0; i < kNumEncoderCandidates; i++) {
    if (HasFactory(kEncoderCandidates[i])) return kEncoderCandidates[i];
  }
  return "";
}

std::string RecordHandler::DetectAudioEncoder() {
  for (int i = 0; i < kNumAudioEncoderCandidates; i++) {
    if (HasFactory(kAudioEncoderCandidates[i])) {
      return kAudioEncoderCandidates[i];
    }
  }
  return "";
}

bool RecordHandler::Setup(GstElement* pipeline, GstElement* tee,
                          int width, int height, int /*fps*/,
                          int video_bitrate, int audio_bitrate,
                          bool enable_audio,
                          const square_crop::Config& square,
                          const microphones::Microphone* microphone,
                          GError** error) {
  encoder_name_ = DetectEncoder();
  if (encoder_name_.empty()) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "No H.264 encoder available. Install gstreamer1.0-plugins-ugly "
                "(x264enc) or gstreamer1.0-vaapi (vaapih264enc).");
    return false;
  }
  if (!HasFactory("h264parse")) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to create recording pipeline elements: h264parse is "
                "missing. Install gstreamer1.0-plugins-bad.");
    return false;
  }
  // H-6: prefer mp4mux so the output file is a genuine MP4 container. Fall
  // back to matroskamux if mp4mux is unavailable; output_extension() follows.
  using_matroskamux_ = !HasFactory("mp4mux");
  if (using_matroskamux_ && !HasFactory("matroskamux")) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to create recording pipeline elements: no muxer "
                "(mp4mux or matroskamux).");
    return false;
  }

  if (square.size > 0 && !HasFactory("videocrop")) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to create recording pipeline elements: videocrop is "
                "missing. Install gstreamer1.0-plugins-good.");
    return false;
  }

  setup_pipeline_ = pipeline;
  setup_tee_ = tee;
  video_bitrate_ = video_bitrate;
  audio_bitrate_ = audio_bitrate;
  enable_audio_ = enable_audio;
  width_ = width;
  height_ = height;
  square_ = square;
  has_microphone_ = microphone != nullptr;
  microphone_ = microphone ? *microphone : microphones::Microphone();
  return true;
}

GstElement* RecordHandler::Add(const char* factory, const char* name) {
  GstElement* element = gst_element_factory_make(factory, name);
  if (!element) return nullptr;
  gst_bin_add(GST_BIN(pipeline_), element);
  elements_.push_back(element);
  return element;
}

GstPadProbeReturn RecordHandler::OnSquareFrame(GstPad* /*pad*/,
                                               GstPadProbeInfo* info,
                                               gpointer user_data) {
  const auto* square = static_cast<const square_crop::Config*>(user_data);
  // A copy when the preview shares the buffer.
  GstBuffer* buffer = gst_buffer_make_writable(GST_PAD_PROBE_INFO_BUFFER(info));
  GST_PAD_PROBE_INFO_DATA(info) = buffer;
  GstVideoInfo video;
  gst_video_info_set_format(&video, GST_VIDEO_FORMAT_RGBA,
                            static_cast<guint>(square->size),
                            static_cast<guint>(square->size));
  GstVideoFrame frame;
  if (!gst_video_frame_map(&frame, &video, buffer, GST_MAP_READWRITE)) {
    // Never record what the overlay should cover.
    return GST_PAD_PROBE_DROP;
  }
  square_crop::DrawOverlay(
      *square->overlay, square->size,
      static_cast<uint8_t*>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 0)),
      static_cast<size_t>(GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0)));
  gst_video_frame_unmap(&frame);
  return GST_PAD_PROBE_OK;
}

GstElement* RecordHandler::AddSquareCrop(GstElement* from) {
  GstElement* crop = Add("videocrop", "rec_crop");
  GstElement* scale = Add("videoscale", "rec_scale");
  GstElement* filter = Add("capsfilter", "rec_square_caps");
  if (!crop || !scale || !filter) return nullptr;

  const int side = std::min(width_, height_);
  const int left = (width_ - side) / 2;
  const int top = (height_ - side) / 2;
  g_object_set(crop, "left", left, "right", width_ - side - left, "top", top,
               "bottom", height_ - side - top, nullptr);
  g_object_set(scale, "method", 3 /* lanczos */, "add-borders", FALSE,
               nullptr);
  GstCaps* caps = gst_caps_new_simple(
      "video/x-raw", "format", G_TYPE_STRING, "RGBA", "width", G_TYPE_INT,
      square_.size, "height", G_TYPE_INT, square_.size, "pixel-aspect-ratio",
      GST_TYPE_FRACTION, 1, 1, nullptr);
  g_object_set(filter, "caps", caps, nullptr);
  gst_caps_unref(caps);

  if (square_.overlay) {
    GstPad* pad = gst_element_get_static_pad(filter, "src");
    gst_pad_add_probe(
        pad, GST_PAD_PROBE_TYPE_BUFFER, RecordHandler::OnSquareFrame,
        new square_crop::Config(square_),
        [](gpointer p) { delete static_cast<square_crop::Config*>(p); });
    gst_object_unref(pad);
  }
  return gst_element_link_many(from, crop, scale, filter, nullptr) ? filter
                                                                   : nullptr;
}

bool RecordHandler::BuildVideoBranch(const std::string& output_path,
                                     GError** error) {
  queue_ = Add("queue", "rec_queue");
  GstElement* convert = Add("videoconvert", "rec_convert");
  encoder_ = Add(encoder_name_.c_str(), "rec_encoder");
  GstElement* parse = Add("h264parse", "rec_h264parse");
  muxer_ = Add(using_matroskamux_ ? "matroskamux" : "mp4mux", "rec_mux");
  filesink_ = Add("filesink", "rec_filesink");
  if (!queue_ || !convert || !encoder_ || !parse || !muxer_ || !filesink_) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to create recording pipeline elements");
    return false;
  }

  // H-5: bound the recording queue so the process cannot OOM if the encoder
  // stalls. leaky=no means backpressure propagates upstream rather than
  // silently dropping frames, preserving recording integrity.
  g_object_set(queue_,
               "max-size-buffers", (guint)0,
               "max-size-time",    kRecQueueMaxTimeNs,
               "max-size-bytes",   kRecQueueMaxBytes,
               "leaky",            (gint)0,  // GST_QUEUE_NO_LEAK
               nullptr);

  if (encoder_name_ == "x264enc") {
    int x264_kbps = 4000;
    if (video_bitrate_ > 0) {
      x264_kbps = video_bitrate_ / 1000;
      if (x264_kbps <= 0) x264_kbps = 1;
    }
    g_object_set(encoder_, "tune", 4 /* zerolatency */, "speed-preset", 2
                 /* superfast */, "bitrate", x264_kbps, nullptr);
  } else if (encoder_name_ == "openh264enc") {
    int openh264_bps = video_bitrate_ > 0 ? video_bitrate_ : 4000000;
    g_object_set(encoder_, "bitrate", openh264_bps, nullptr);
  } else if (encoder_name_ == "vah264enc" || encoder_name_ == "vaapih264enc") {
    if (video_bitrate_ > 0) {
      g_object_set(encoder_, "bitrate", video_bitrate_ / 1000, nullptr);
    }
  }

  // mp4mux/matroskamux expect byte-stream H.264; encoders link only through
  // h264parse (also sets stream-format for MP4).
  g_object_set(parse, "config-interval", 1, nullptr);

  // The file name is set before the sink leaves NULL. async=false: a sink
  // added to a running live pipeline must not wait to preroll.
  g_object_set(filesink_, "location", output_path.c_str(), "async", FALSE,
               nullptr);

  GstElement* frames = square_.size > 0 ? AddSquareCrop(queue_) : queue_;
  if (!frames || !gst_element_link_many(frames, convert, encoder_, parse,
                                        muxer_, filesink_, nullptr)) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to link recording pipeline elements");
    return false;
  }
  return true;
}

bool RecordHandler::BuildAudioBranch(GError** error) {
  audio_encoder_name_ = DetectAudioEncoder();
  if (audio_encoder_name_.empty()) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "No audio encoder available");
    return false;
  }

  if (has_microphone_) {
    audio_source_ = microphones::CreateSource(microphone_, "rec_audio_src");
    if (!audio_source_) {
      g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                  "Could not open the microphone %s", microphone_.id.c_str());
      return false;
    }
    g_object_set_data(G_OBJECT(audio_source_), kMicrophoneKey,
                      GINT_TO_POINTER(1));
    gst_bin_add(GST_BIN(pipeline_), audio_source_);
    elements_.push_back(audio_source_);
  } else {
    audio_source_ = Add("autoaudiosrc", "rec_audio_src");
  }
  GstElement* queue = Add("queue", "rec_audio_queue");
  GstElement* convert = Add("audioconvert", "rec_audio_conv");
  GstElement* resample = Add("audioresample", "rec_audio_resample");
  audio_encoder_ = Add(audio_encoder_name_.c_str(), "rec_audio_enc");
  if (!audio_source_ || !queue || !convert || !resample || !audio_encoder_) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to create audio pipeline elements");
    return false;
  }

  if (audio_bitrate_ > 0) {
    g_object_set(audio_encoder_, "bitrate", audio_bitrate_, nullptr);
  }

  if (!gst_element_link_many(audio_source_, queue, convert, resample,
                             audio_encoder_, nullptr)) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to link audio pipeline elements");
    return false;
  }

  GstPad* audio_src = gst_element_get_static_pad(audio_encoder_, "src");
  #if GST_CHECK_VERSION(1, 20, 0)
    GstPad* mux_audio_sink =
          gst_element_request_pad_simple(muxer_, "audio_%u");
  #else
    GstPad* mux_audio_sink =
          gst_element_get_request_pad(muxer_, "audio_%u");
  #endif
  if (!audio_src || !mux_audio_sink) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to get audio pads for muxer");
    if (audio_src) gst_object_unref(audio_src);
    if (mux_audio_sink) {
      gst_element_release_request_pad(muxer_, mux_audio_sink);
      gst_object_unref(mux_audio_sink);
    }
    return false;
  }

  GstPadLinkReturn ret = gst_pad_link(audio_src, mux_audio_sink);
  gst_object_unref(audio_src);
  mux_audio_pad_ = mux_audio_sink;  // Released by RemoveAudio on failure.

  if (ret != GST_PAD_LINK_OK) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to link audio encoder to muxer");
    return false;
  }
  return true;
}

void RecordHandler::RemoveBranch() {
  if (tee_pad_) {
    GstPad* peer = gst_pad_get_peer(tee_pad_);
    if (peer) {
      gst_pad_unlink(tee_pad_, peer);
      gst_object_unref(peer);
    }
    gst_element_release_request_pad(tee_, tee_pad_);
    gst_object_unref(tee_pad_);
    tee_pad_ = nullptr;
  }
  // Downstream first, so no element pushes into one already stopped.
  for (auto it = elements_.rbegin(); it != elements_.rend(); ++it) {
    gst_element_set_state(*it, GST_STATE_NULL);
  }
  for (GstElement* element : elements_) {
    gst_bin_remove(GST_BIN(pipeline_), element);
  }
  elements_.clear();
  if (mux_audio_pad_) {
    gst_object_unref(mux_audio_pad_);
    mux_audio_pad_ = nullptr;
  }
  video_count_ = 0;
  queue_ = encoder_ = muxer_ = filesink_ = nullptr;
  audio_source_ = audio_encoder_ = nullptr;
  if (tee_) {
    gst_object_unref(tee_);
    tee_ = nullptr;
  }
  if (pipeline_) {
    gst_object_unref(pipeline_);
    pipeline_ = nullptr;
  }
}

void RecordHandler::RemoveAudio() {
  for (size_t i = elements_.size(); i > video_count_; i--) {
    gst_element_set_state(elements_[i - 1], GST_STATE_NULL);
    gst_bin_remove(GST_BIN(pipeline_), elements_[i - 1]);
  }
  elements_.resize(video_count_);
  // The muxer must not wait for audio that never comes.
  if (mux_audio_pad_) {
    gst_element_release_request_pad(muxer_, mux_audio_pad_);
    gst_object_unref(mux_audio_pad_);
    mux_audio_pad_ = nullptr;
  }
  audio_source_ = audio_encoder_ = nullptr;
}

bool RecordHandler::StartRecording(const std::string& output_path,
                                   GError** error) {
  if (is_recording_) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Recording is already in progress");
    return false;
  }
  if (!setup_pipeline_ || !setup_tee_) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Recording pipeline not set up");
    return false;
  }

  pipeline_ = GST_ELEMENT(gst_object_ref(setup_pipeline_));
  tee_ = GST_ELEMENT(gst_object_ref(setup_tee_));
  output_path_ = output_path;

  if (!BuildVideoBranch(output_path, error)) {
    RemoveBranch();
    return false;
  }

  // Start the video branch, sinks first, before any frame can reach it.
  video_count_ = elements_.size();
  for (size_t i = video_count_; i > 0; i--) {
    if (!gst_element_sync_state_with_parent(elements_[i - 1])) {
      g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                  "Failed to start recording pipeline elements");
      RemoveBranch();
      return false;
    }
  }

  has_audio_ = false;
  microphone_lost_ = false;
  if (enable_audio_) {
    GError* audio_error = nullptr;
    bool ok = BuildAudioBranch(&audio_error);
    for (size_t i = elements_.size(); ok && i > video_count_; i--) {
      if (!gst_element_sync_state_with_parent(elements_[i - 1])) {
        const bool microphone_failed =
            has_microphone_ && elements_[i - 1] == audio_source_;
        g_set_error(&audio_error, G_IO_ERROR,
                    microphone_failed ? G_IO_ERROR_NOT_FOUND
                                      : G_IO_ERROR_FAILED,
                    microphone_failed ? "Could not open the chosen microphone"
                                      : "Failed to start the audio elements");
        ok = false;
      }
    }
    if (ok) {
      has_audio_ = true;
    } else if (has_microphone_) {
      g_propagate_error(error, audio_error);
      RemoveBranch();
      g_unlink(output_path.c_str());  // The filesink created it.
      return false;
    } else {
      // Audio setup failed, log warning but continue without audio.
      g_warning("Audio setup failed: %s. Recording without audio.",
                audio_error ? audio_error->message : "unknown error");
      if (audio_error) g_error_free(audio_error);
      RemoveAudio();
    }
  }

  // Attach to the tee last: frames flow from here on.
  #if GST_CHECK_VERSION(1, 20, 0)
    tee_pad_ = gst_element_request_pad_simple(tee_, "src_%u");
  #else
    tee_pad_ = gst_element_get_request_pad(tee_, "src_%u");
  #endif
  GstPad* queue_pad = gst_element_get_static_pad(queue_, "sink");
  GstPadLinkReturn link_ret =
      tee_pad_ ? gst_pad_link(tee_pad_, queue_pad) : GST_PAD_LINK_REFUSED;
  gst_object_unref(queue_pad);
  if (link_ret != GST_PAD_LINK_OK) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to link tee to recording branch");
    RemoveBranch();
    return false;
  }

  is_recording_ = true;
  stopping_ = false;
  return true;
}

GstPadProbeReturn RecordHandler::OnTeePadIdle(GstPad* pad,
                                              GstPadProbeInfo* /*info*/,
                                              gpointer user_data) {
  RecordHandler* self = static_cast<RecordHandler*>(user_data);
  // The tee is not pushing on this pad now: detach the branch, then end it.
  // EOS goes into the branch only and never reaches the tee, so the camera
  // source keeps streaming to the preview.
  GstPad* queue_sink = gst_element_get_static_pad(self->queue_, "sink");
  gst_pad_unlink(pad, queue_sink);
  gst_pad_send_event(queue_sink, gst_event_new_eos());
  gst_object_unref(queue_sink);
  return GST_PAD_PROBE_REMOVE;
}

GstPadProbeReturn RecordHandler::OnEosEvent(GstPad* /*pad*/,
                                            GstPadProbeInfo* info,
                                            gpointer user_data) {
  if (GST_EVENT_TYPE(GST_PAD_PROBE_INFO_EVENT(info)) != GST_EVENT_EOS) {
    return GST_PAD_PROBE_PASS;
  }
  // Streaming thread: finish on the main thread.
  RecordHandler* self = static_cast<RecordHandler*>(user_data);
  GSource* source = g_idle_source_new();
  g_source_set_callback(source, RecordHandler::OnStopped, self, nullptr);
  g_source_attach(source, nullptr);
  // Keep a ref so the destructor can cancel it; drop the last stop's.
  GSource* last = self->stop_source_.exchange(source);
  if (last) g_source_unref(last);
  return GST_PAD_PROBE_REMOVE;
}

gboolean RecordHandler::OnStopped(gpointer user_data) {
  RecordHandler* self = static_cast<RecordHandler*>(user_data);
  StopData* data = self->pending_stop_;
  self->pending_stop_ = nullptr;

  // The file is complete: take the branch out of the running pipeline.
  self->RemoveBranch();
  self->is_recording_ = false;
  self->stopping_ = false;

  if (data) {
    g_autoptr(FlValue) result = fl_value_new_map();
    fl_value_set_string_take(result, "path",
                             fl_value_new_string(data->output_path.c_str()));
    fl_value_set_string_take(result, "container",
                             fl_value_new_string(data->container.c_str()));
    fl_value_set_string_take(result, "videoCodec",
                             fl_value_new_string(data->video_codec.c_str()));
    fl_value_set_string_take(result, "audioCodec",
                             fl_value_new_string(data->audio_codec.c_str()));
    fl_method_call_respond_success(data->method_call, result, nullptr);
    g_object_unref(data->method_call);
    delete data;
  }
  return G_SOURCE_REMOVE;
}

bool RecordHandler::HandleMicrophoneError(GstMessage* message, bool* first) {
  *first = false;
  GstObject* source = GST_MESSAGE_SRC(message);
  if (!source || !g_object_get_data(G_OBJECT(source), kMicrophoneKey)) {
    return false;
  }
  // A lost one posts more errors as it is closed, after its recording.
  if (source == GST_OBJECT(audio_source_) && !microphone_lost_) {
    microphone_lost_ = true;
    *first = true;
    // The muxer must not wait for sound that never comes.
    if (!stopping_) gst_element_send_event(audio_source_, gst_event_new_eos());
  }
  return true;
}

void RecordHandler::StopRecording(FlMethodCall* method_call) {
  if (!is_recording_ || stopping_) {
    g_autoptr(FlValue) details = fl_value_new_null();
    fl_method_call_respond_error(method_call, "not_recording",
                                 stopping_ ? "Recording is already stopping"
                                           : "No recording in progress",
                                 details, nullptr);
    return;
  }
  stopping_ = true;

  StopData* data = new StopData();
  data->method_call = FL_METHOD_CALL(g_object_ref(method_call));
  data->output_path = output_path_;
  data->container = output_extension();
  data->video_codec = encoder_name_;
  data->audio_codec = has_audio_ ? audio_encoder_name_ : "";
  pending_stop_ = data;

  // Watch for EOS at the end of the branch BEFORE ending it, so it is not
  // missed: the file is finalized once EOS reaches the filesink.
  GstPad* filesink_pad = gst_element_get_static_pad(filesink_, "sink");
  gst_pad_add_probe(filesink_pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
                    RecordHandler::OnEosEvent, this, nullptr);
  gst_object_unref(filesink_pad);

  // Audio: the live source sends EOS down its own branch to the muxer.
  if (has_audio_ && audio_source_ && !microphone_lost_) {
    gst_element_send_event(audio_source_, gst_event_new_eos());
  }

  // Video: detach from the tee when its pad is idle (at once if it is idle
  // now, else as soon as the frame being pushed is through), then EOS.
  gst_pad_add_probe(tee_pad_, GST_PAD_PROBE_TYPE_IDLE,
                    RecordHandler::OnTeePadIdle, this, nullptr);
}
