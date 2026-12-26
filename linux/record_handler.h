#ifndef RECORD_HANDLER_H_
#define RECORD_HANDLER_H_

#include <gst/gst.h>
#include <flutter_linux/flutter_linux.h>

#include <atomic>
#include <string>
#include <vector>

#include "microphones.h"
#include "square_crop.h"

// Records the camera pipeline's tee to a file. Each recording gets its own
// branch, built when it starts and removed when its file is done:
//
// Video:
//   tee → queue → videoconvert → encoder → h264parse → mux → filesink
//
// Square recordings (CameraDesktopSettings.squareSize) add, after the queue:
//   videocrop → videoscale → capsfilter (its frames get the overlay)
//
// Audio (optional, when enable_audio is true):
//   autoaudiosrc → queue → audioconvert → audioresample → encoder → mux
//   (the chosen microphone's own source instead of autoaudiosrc, with
//   CameraDesktopSettings.microphoneId)
//
// To stop, the branch is unlinked from the tee while the tee pad is idle and
// EOS is sent into the branch only. The file is finalized while the camera's
// stream keeps running: EOS never reaches the tee, so it cannot travel back
// up to the camera source and end the stream. The next recording starts from
// fresh elements, so no element is left in EOS.
class RecordHandler {
 public:
  RecordHandler();
  ~RecordHandler();

  // Detects the best available H.264 encoder at runtime.
  // Returns the GStreamer element factory name, or empty string if none found.
  static std::string DetectEncoder();

  // Detects the best available audio encoder at runtime.
  static std::string DetectAudioEncoder();

  // Sets what the next recording uses, and checks an H.264 encoder exists.
  // |tee| is the pipeline tee element to branch from. |width|, |height| and
  // |fps| describe the video (the branch takes whatever the tee delivers).
  // |square| makes the recording square when it has a size.
  // |enable_audio| adds an audio source and encoder to the recording: the
  // system's default microphone, or |microphone| when it isn't null. With a
  // |microphone|, StartRecording fails instead of recording without sound.
  // Returns true on success; sets |error| on failure.
  bool Setup(GstElement* pipeline, GstElement* tee,
             int width, int height, int fps, int video_bitrate,
             int audio_bitrate, bool enable_audio,
             const square_crop::Config& square,
             const microphones::Microphone* microphone, GError** error);

  // Builds the recording branch, writing to |output_path|, and attaches it
  // to the tee. Returns true on success; sets |error| on failure:
  // G_IO_ERROR_NOT_FOUND when the chosen microphone can't be opened.
  bool StartRecording(const std::string& output_path, GError** error);

  // Stops recording: detaches the branch from the tee and sends EOS through
  // it. |method_call| is responded to asynchronously when the file is ready.
  void StopRecording(FlMethodCall* method_call);

  // Ends the recording's sound, and goes on with the video, when |message| is
  // an error from the chosen microphone. Returns whether it was, and sets
  // |first| for the first one of a recording.
  bool HandleMicrophoneError(GstMessage* message, bool* first);

  // True from StartRecording until the stopped recording's file is done.
  bool is_recording() const { return is_recording_; }
  bool has_audio() const { return has_audio_; }
  const std::string& encoder_name() const { return encoder_name_; }
  const std::string& audio_encoder_name() const { return audio_encoder_name_; }

  // H-6: returns the correct file extension for the muxer that is used.
  // "mp4" if mp4mux is available, "mkv" if matroskamux is the fallback.
  const char* output_extension() const {
    return using_matroskamux_ ? "mkv" : "mp4";
  }

 private:
  struct StopData;

  static GstPadProbeReturn OnEosEvent(GstPad* pad, GstPadProbeInfo* info,
                                      gpointer user_data);
  static GstPadProbeReturn OnTeePadIdle(GstPad* pad, GstPadProbeInfo* info,
                                        gpointer user_data);
  static gboolean OnStopped(gpointer user_data);
  static GstPadProbeReturn OnSquareFrame(GstPad* pad, GstPadProbeInfo* info,
                                         gpointer user_data);

  // Creates |factory| as |name| and adds it to the pipeline and the branch.
  GstElement* Add(const char* factory, const char* name);
  bool BuildVideoBranch(const std::string& output_path, GError** error);
  // Adds the elements that make frames square after |from|. Returns the last
  // one, or null on failure.
  GstElement* AddSquareCrop(GstElement* from);
  bool BuildAudioBranch(GError** error);
  // Sets the branch's elements to NULL, removes them from the pipeline and
  // releases the tee pad. Safe on a partly built branch.
  void RemoveBranch();
  // Takes the audio elements (those after the first video_count_) out again.
  void RemoveAudio();

  // Set by Setup. Not owned.
  GstElement* setup_pipeline_ = nullptr;
  GstElement* setup_tee_ = nullptr;
  int video_bitrate_ = 0;
  int audio_bitrate_ = 0;
  bool enable_audio_ = false;
  int width_ = 0;
  int height_ = 0;
  square_crop::Config square_;
  bool has_microphone_ = false;  // A microphone was chosen: microphone_.
  microphones::Microphone microphone_;

  // The current branch. pipeline_ and tee_ hold a ref while it exists.
  GstElement* pipeline_ = nullptr;
  GstElement* tee_ = nullptr;
  GstPad* tee_pad_ = nullptr;           // Requested from tee_, owned.
  GstElement* queue_ = nullptr;         // Owned by pipeline.
  GstElement* encoder_ = nullptr;       // Owned by pipeline.
  GstElement* muxer_ = nullptr;         // Owned by pipeline.
  GstElement* filesink_ = nullptr;      // Owned by pipeline.
  GstElement* audio_source_ = nullptr;  // Owned by pipeline.
  GstElement* audio_encoder_ = nullptr; // Owned by pipeline.
  // Every element of the branch, in the order they were added.
  std::vector<GstElement*> elements_;
  size_t video_count_ = 0;          // The video elements come first.
  GstPad* mux_audio_pad_ = nullptr; // The muxer's audio pad, ref held.

  std::string encoder_name_;
  std::string audio_encoder_name_;
  std::string output_path_;
  bool is_recording_ = false;
  bool stopping_ = false;
  bool has_audio_ = false;
  bool microphone_lost_ = false;
  bool using_matroskamux_ = false;  // H-6: true when mp4mux is unavailable

  // The stop waiting for its file, and the idle source that finishes it
  // (added from the streaming thread that sees EOS at the filesink; ref
  // held, so the destructor can cancel it).
  StopData* pending_stop_ = nullptr;
  std::atomic<GSource*> stop_source_{nullptr};
};

#endif  // RECORD_HANDLER_H_
