#include "include/camera_desktop/camera_desktop_plugin.h"

#include <flutter_linux/flutter_linux.h>
#include <gst/gst.h>


#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <cstdint>
#include <utility>
#include <vector>

#include "camera.h"
#include "camera_control_worker.h"
#include "camera_controls.h"
#include "capture_formats.h"
#include "device_enumerator.h"
#include "microphones.h"
#include "pipewire_portal.h"
#include "v4l2_controls.h"

int64_t camera_desktop_ffi_register_stream_handle(Camera* camera);
void camera_desktop_ffi_release_stream_handle(int64_t stream_handle);
void camera_desktop_ffi_release_handles_for_camera(Camera* camera);

// Plugin data stored as an opaque C++ pointer inside the GObject struct.
struct PluginData {
  std::map<int, std::unique_ptr<Camera>> cameras;
  int next_camera_id = 1;
  std::unique_ptr<PipeWirePortal> portal;
  bool use_pipewire = false;
  // The cameras' image controls. Only used on control_worker's thread, which
  // sets back what was changed when it finishes.
  std::shared_ptr<camera_controls::Cameras> controls =
      std::make_shared<camera_controls::Cameras>(
          camera_controls::V4l2System());
  camera_controls::Worker control_worker{
      [controls = controls] { controls->RestoreAll(); }};
};

#define CAMERA_DESKTOP_PLUGIN(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST((obj), camera_desktop_plugin_get_type(), \
                              CameraDesktopPlugin))

struct _CameraDesktopPlugin {
  GObject parent_instance;
  FlMethodChannel* channel;
  FlTextureRegistrar* texture_registrar;
  PluginData* data;
};

G_DEFINE_TYPE(CameraDesktopPlugin, camera_desktop_plugin, g_object_get_type())

// --- Method handlers ---

// Builds the Flutter response list from a vector of DeviceInfo.
static void respond_with_devices(FlMethodCall* method_call,
                                 const std::vector<DeviceInfo>& devices) {
  g_autoptr(FlValue) result = fl_value_new_list();
  for (const auto& device : devices) {
    g_autoptr(FlValue) entry = fl_value_new_map();
    // Format: "Friendly Name (/dev/videoN)" or "Friendly Name (pw:42)"
    std::string display_name =
        device.name + " (" + device.device_path + ")";
    fl_value_set_string_take(entry, "name",
                             fl_value_new_string(display_name.c_str()));
    fl_value_set_string_take(entry, "lensDirection",
                             fl_value_new_int(device.lens_direction));
    fl_value_set_string_take(entry, "sensorOrientation",
                             fl_value_new_int(device.sensor_orientation));
    fl_value_append(result, entry);
  }
  fl_method_call_respond_success(method_call, result, nullptr);
}

static void handle_available_cameras(CameraDesktopPlugin* self,
                                     FlMethodCall* method_call) {
  if (self->data->use_pipewire && self->data->portal) {
    // Async path: request portal permission, enumerate PipeWire nodes.
    g_object_ref(method_call);
    self->data->portal->EnumerateDevicesAsync(
        [method_call](std::vector<DeviceInfo> devices) {
          // If portal returned no devices, fall back to V4L2.
          if (devices.empty()) {
            g_info("[camera_desktop] PipeWire returned no cameras, falling back to V4L2");
            devices = DeviceEnumerator::EnumerateDevices();
          }
          g_info("[camera_desktop] availableCameras returning %zu device(s)",
                 devices.size());
          respond_with_devices(method_call, devices);
          g_object_unref(method_call);
        });
    return;
  }

  // V4L2 path (synchronous, for native Linux installs).
  auto devices = DeviceEnumerator::EnumerateDevices();
  g_info("[camera_desktop] availableCameras returning %zu device(s)",
         devices.size());
  respond_with_devices(method_call, devices);
}

static void handle_get_platform_capabilities(FlMethodCall* method_call) {
  g_autoptr(FlValue) result = fl_value_new_map();
  fl_value_set_string_take(result, "supportsMirrorControl",
                           fl_value_new_bool(true));
  fl_value_set_string_take(result, "supportsVideoFpsControl",
                           fl_value_new_bool(true));
  fl_value_set_string_take(result, "supportsVideoBitrateControl",
                           fl_value_new_bool(true));
  fl_value_set_string_take(result, "supportsAudioBitrateControl",
                           fl_value_new_bool(true));
  fl_value_set_string_take(result, "supportsCameraControls",
                           fl_value_new_bool(true));
  fl_method_call_respond_success(method_call, result, nullptr);
}

// The device path in a camera name: "Friendly Name (/dev/videoN)" or
// "Friendly Name (pw:42)" gives the part in parentheses; a name without
// them is taken as the path itself.
static std::string device_path_of(const char* camera_name) {
  std::string name_str(camera_name);
  size_t paren_start = name_str.rfind('(');
  size_t paren_end = name_str.rfind(')');
  if (paren_start != std::string::npos && paren_end != std::string::npos &&
      paren_end > paren_start) {
    return name_str.substr(paren_start + 1, paren_end - paren_start - 1);
  }
  g_info("[camera_desktop] No parentheses found in camera name '%s',"
         " using full name as device path", camera_name);
  return name_str;
}

// The cameraName argument's V4L2 device path, or empty (responding with an
// error) when it has none. A PipeWire camera has none: its capture path
// can't select formats.
static std::string v4l2_device_of(FlMethodCall* method_call,
                                  bool respond_error) {
  FlValue* args = fl_method_call_get_args(method_call);
  FlValue* name = args != nullptr && fl_value_get_type(args) == FL_VALUE_TYPE_MAP
                      ? fl_value_lookup_string(args, "cameraName")
                      : nullptr;
  if (name == nullptr || fl_value_get_type(name) != FL_VALUE_TYPE_STRING) {
    if (respond_error) {
      g_autoptr(FlValue) details = fl_value_new_null();
      fl_method_call_respond_error(method_call, "invalid_args",
                                   "cameraName is required", details, nullptr);
    }
    return "";
  }
  std::string path = device_path_of(fl_value_get_string(name));
  if (path.rfind("/dev/", 0) != 0) {
    if (respond_error) {
      g_autoptr(FlValue) details = fl_value_new_null();
      fl_method_call_respond_error(
          method_call, "capture_format_unsupported",
          "Only V4L2 cameras can list capture formats", details, nullptr);
    }
    return "";
  }
  return path;
}

static void handle_supports_capture_format_selection(
    FlMethodCall* method_call) {
  const bool v4l2 = !v4l2_device_of(method_call, false).empty();
  g_autoptr(FlValue) result = fl_value_new_bool(v4l2);
  fl_method_call_respond_success(method_call, result, nullptr);
}

static void handle_available_capture_formats(CameraDesktopPlugin* self,
                                             FlMethodCall* method_call) {
  const std::string path = v4l2_device_of(method_call, true);
  if (path.empty()) return;
  // A camera this plugin has open lists what it listed at initialize.
  std::vector<capture_format::Format> formats;
  for (const auto& entry : self->data->cameras) {
    const Camera& camera = *entry.second;
    if (camera.config().device_path == path &&
        !camera.listed_formats().empty()) {
      formats = camera.listed_formats();
      break;
    }
  }
  if (formats.empty() &&
      !capture_formats::ListDeviceFormats(path, &formats)) {
    g_autoptr(FlValue) details = fl_value_new_null();
    fl_method_call_respond_error(method_call, "camera_not_found",
                                 ("Could not open camera " + path).c_str(),
                                 details, nullptr);
    return;
  }
  g_autoptr(FlValue) result = fl_value_new_list();
  for (const auto& f : formats) {
    fl_value_append_take(result, capture_formats::FormatToValue(f));
  }
  fl_method_call_respond_success(method_call, result, nullptr);
}

// Answers |method_call| on the main thread, from any thread, and drops a
// reference to it.
static void respond_on_main_thread(
    FlMethodCall* method_call, std::function<void(FlMethodCall*)> respond) {
  struct Response {
    FlMethodCall* method_call;
    std::function<void(FlMethodCall*)> respond;
  };
  g_idle_add_full(
      G_PRIORITY_DEFAULT,
      [](gpointer data) -> gboolean {
        auto* response = static_cast<Response*>(data);
        response->respond(response->method_call);
        g_object_unref(response->method_call);
        delete response;
        return G_SOURCE_REMOVE;
      },
      new Response{method_call, std::move(respond)}, nullptr);
}

static void respond_control_error(FlMethodCall* method_call,
                                  const camera_controls::Error& error) {
  g_autoptr(FlValue) details = fl_value_new_null();
  fl_method_call_respond_error(method_call, error.code.c_str(),
                               error.message.c_str(), details, nullptr);
}

// The device path in the cameraName argument, of a V4L2 or a PipeWire camera.
// Empty, with an error as response, for anything else.
static std::string control_device_of(FlMethodCall* method_call) {
  FlValue* args = fl_method_call_get_args(method_call);
  FlValue* name = args != nullptr && fl_value_get_type(args) == FL_VALUE_TYPE_MAP
                      ? fl_value_lookup_string(args, "cameraName")
                      : nullptr;
  if (name == nullptr || fl_value_get_type(name) != FL_VALUE_TYPE_STRING) {
    respond_control_error(method_call,
                          {"invalid_args", "cameraName is required"});
    return "";
  }
  const std::string path = device_path_of(fl_value_get_string(name));
  if (path.rfind("/dev/", 0) != 0 && path.rfind("pw:", 0) != 0) {
    respond_control_error(method_call,
                          {"invalid_camera_name",
                           "Could not extract device path from camera name"});
    return "";
  }
  return path;
}

static void handle_camera_controls(CameraDesktopPlugin* self,
                                   FlMethodCall* method_call) {
  const std::string path = control_device_of(method_call);
  if (path.empty()) return;
  g_object_ref(method_call);
  self->data->control_worker.Post([controls = self->data->controls, path,
                                   method_call](const std::atomic<bool>&) {
    const std::vector<camera_controls::Range> ranges = controls->List(path);
    respond_on_main_thread(method_call, [ranges](FlMethodCall* call) {
      g_autoptr(FlValue) result = fl_value_new_list();
      for (const auto& range : ranges) {
        FlValue* entry = fl_value_new_map();
        fl_value_set_string_take(entry, "control",
                                 fl_value_new_string(range.name.c_str()));
        fl_value_set_string_take(entry, "minimum",
                                 fl_value_new_int(range.minimum));
        fl_value_set_string_take(entry, "maximum",
                                 fl_value_new_int(range.maximum));
        fl_value_set_string_take(entry, "step", fl_value_new_int(range.step));
        fl_value_set_string_take(entry, "defaultValue",
                                 fl_value_new_int(range.default_value));
        fl_value_set_string_take(entry, "value",
                                 fl_value_new_int(range.value));
        fl_value_append_take(result, entry);
      }
      fl_method_call_respond_success(call, result, nullptr);
    });
  });
}

// Sets |values| in order. With |read_back|, responds with what the camera made
// of the (only) one.
static void set_camera_controls(
    CameraDesktopPlugin* self, FlMethodCall* method_call,
    std::vector<std::pair<std::string, int64_t>> values, bool read_back) {
  const std::string path = control_device_of(method_call);
  if (path.empty()) return;
  g_object_ref(method_call);
  self->data->control_worker.Post(
      [controls = self->data->controls, path, method_call,
       values = std::move(values),
       read_back](const std::atomic<bool>& closing) {
        int32_t reported = 0;
        camera_controls::Error error;
        const bool done = controls->Set(
            path, values, [&closing] { return closing.load(); },
            read_back ? &reported : nullptr, &error);
        respond_on_main_thread(
            method_call, [done, read_back, reported, error](FlMethodCall* call) {
              if (!done) {
                respond_control_error(call, error);
                return;
              }
              g_autoptr(FlValue) result =
                  read_back ? fl_value_new_int(reported) : fl_value_new_null();
              fl_method_call_respond_success(call, result, nullptr);
            });
      });
}

// The argument |name| when it has |type|, or null.
static FlValue* argument_of(FlMethodCall* method_call, const char* name,
                            FlValueType type) {
  FlValue* args = fl_method_call_get_args(method_call);
  if (args == nullptr || fl_value_get_type(args) != FL_VALUE_TYPE_MAP) {
    return nullptr;
  }
  FlValue* value = fl_value_lookup_string(args, name);
  return value != nullptr && fl_value_get_type(value) == type ? value : nullptr;
}

static void handle_set_camera_control(CameraDesktopPlugin* self,
                                      FlMethodCall* method_call) {
  FlValue* control = argument_of(method_call, "control", FL_VALUE_TYPE_STRING);
  FlValue* value = argument_of(method_call, "value", FL_VALUE_TYPE_INT);
  if (control == nullptr || value == nullptr) {
    respond_control_error(method_call,
                          {"invalid_args", "Missing control or value"});
    return;
  }
  set_camera_controls(
      self, method_call,
      {{fl_value_get_string(control), fl_value_get_int(value)}}, true);
}

static void handle_set_camera_controls(CameraDesktopPlugin* self,
                                       FlMethodCall* method_call) {
  FlValue* names = argument_of(method_call, "controls", FL_VALUE_TYPE_LIST);
  FlValue* values = argument_of(method_call, "values", FL_VALUE_TYPE_LIST);
  bool valid = names != nullptr && values != nullptr &&
               fl_value_get_length(names) == fl_value_get_length(values);
  std::vector<std::pair<std::string, int64_t>> list;
  for (size_t i = 0; valid && i < fl_value_get_length(names); i++) {
    FlValue* name = fl_value_get_list_value(names, i);
    FlValue* value = fl_value_get_list_value(values, i);
    valid = fl_value_get_type(name) == FL_VALUE_TYPE_STRING &&
            fl_value_get_type(value) == FL_VALUE_TYPE_INT;
    if (valid) {
      list.emplace_back(fl_value_get_string(name), fl_value_get_int(value));
    }
  }
  if (!valid) {
    respond_control_error(method_call,
                          {"invalid_args", "Missing controls or values"});
    return;
  }
  set_camera_controls(self, method_call, std::move(list), false);
}

static void handle_available_microphones(FlMethodCall* method_call) {
  g_object_ref(method_call);
  microphones::ListAsync(
      [method_call](std::vector<microphones::Microphone> list) {
        g_autoptr(FlValue) result = fl_value_new_list();
        for (const auto& microphone : list) {
          FlValue* entry = fl_value_new_map();
          fl_value_set_string_take(
              entry, "id", fl_value_new_string(microphone.id.c_str()));
          fl_value_set_string_take(
              entry, "name", fl_value_new_string(microphone.name.c_str()));
          fl_value_set_string_take(entry, "isDefault",
                                   fl_value_new_bool(microphone.is_default));
          fl_value_append_take(result, entry);
        }
        fl_method_call_respond_success(method_call, result, nullptr);
        g_object_unref(method_call);
      });
}

static void handle_create(CameraDesktopPlugin* self,
                          FlMethodCall* method_call) {
  FlValue* args = fl_method_call_get_args(method_call);
  const char* camera_name =
      fl_value_get_string(fl_value_lookup_string(args, "cameraName"));
  int resolution_preset =
      fl_value_get_int(fl_value_lookup_string(args, "resolutionPreset"));
  FlValue* audio_val = fl_value_lookup_string(args, "enableAudio");
  bool enable_audio = audio_val ? fl_value_get_bool(audio_val) : false;

  int target_fps = 30;
  bool fps_passed = false;
  FlValue* fps_val = fl_value_lookup_string(args, "fps");
  if (fps_val && fl_value_get_type(fps_val) == FL_VALUE_TYPE_INT) {
    target_fps = fl_value_get_int(fps_val);
    fps_passed = true;
  } else if (fps_val && fl_value_get_type(fps_val) == FL_VALUE_TYPE_FLOAT) {
    target_fps = static_cast<int>(fl_value_get_float(fps_val));
    fps_passed = true;
  }
  if (target_fps < 5) {
    g_info("[camera_desktop] fps %d clamped to minimum 5", target_fps);
    target_fps = 5;
  }
  if (target_fps > 60) {
    g_info("[camera_desktop] fps %d clamped to maximum 60", target_fps);
    target_fps = 60;
  }

  int target_bitrate = 0;
  FlValue* bitrate_val = fl_value_lookup_string(args, "videoBitrate");
  if (bitrate_val && fl_value_get_type(bitrate_val) == FL_VALUE_TYPE_INT) {
    target_bitrate = fl_value_get_int(bitrate_val);
  } else if (bitrate_val &&
             fl_value_get_type(bitrate_val) == FL_VALUE_TYPE_FLOAT) {
    target_bitrate = static_cast<int>(fl_value_get_float(bitrate_val));
  }
  if (target_bitrate < 0) {
    g_info("[camera_desktop] videoBitrate %d clamped to minimum 0",
           target_bitrate);
    target_bitrate = 0;
  }

  int audio_bitrate = 0;
  FlValue* audio_bitrate_val = fl_value_lookup_string(args, "audioBitrate");
  if (audio_bitrate_val &&
      fl_value_get_type(audio_bitrate_val) == FL_VALUE_TYPE_INT) {
    audio_bitrate = fl_value_get_int(audio_bitrate_val);
  } else if (audio_bitrate_val &&
             fl_value_get_type(audio_bitrate_val) == FL_VALUE_TYPE_FLOAT) {
    audio_bitrate = static_cast<int>(fl_value_get_float(audio_bitrate_val));
  }
  if (audio_bitrate < 0) {
    g_info("[camera_desktop] audioBitrate %d clamped to minimum 0",
           audio_bitrate);
    audio_bitrate = 0;
  }

  // Extract device path from the camera name.
  std::string device_path = device_path_of(camera_name);

  // Detect backend from device path prefix.
  CameraBackend backend = CameraBackend::kV4L2;
  if (device_path.size() > 3 && device_path.substr(0, 3) == "pw:") {
    backend = CameraBackend::kPipeWire;
  } else if (device_path.empty() || device_path.find("/dev/") != 0) {
    g_autoptr(FlValue) details = fl_value_new_null();
    fl_method_call_respond_error(method_call, "invalid_camera_name",
                                 "Could not extract device path from camera name",
                                 details, nullptr);
    return;
  }

  // Enumerate resolutions based on backend.
  std::vector<ResolutionInfo> resolutions;
  if (backend == CameraBackend::kPipeWire) {
    resolutions = PipeWirePortal::GetDefaultResolutions();
  } else {
    resolutions = DeviceEnumerator::EnumerateResolutions(device_path);
  }
  auto selected = DeviceEnumerator::SelectResolution(resolutions,
                                                     resolution_preset);

  CameraConfig config;
  config.device_path = device_path;
  config.resolution_preset = resolution_preset;
  config.enable_audio = enable_audio;
  config.target_width = selected.width;
  config.target_height = selected.height;
  config.target_fps = target_fps > 0 ? target_fps : selected.max_fps;
  config.requested_fps = fps_passed ? config.target_fps : 0.0;
  config.target_bitrate = target_bitrate;
  config.audio_bitrate = audio_bitrate;
  config.backend = backend;
  if (backend == CameraBackend::kPipeWire && self->data->portal) {
    config.pw_fd = self->data->portal->pw_fd();
  }

  g_info("[camera_desktop] Creating camera: device=%s, backend=%s, %dx%d@%dfps",
         config.device_path.c_str(),
         config.backend == CameraBackend::kPipeWire ? "PipeWire" : "V4L2",
         config.target_width, config.target_height, config.target_fps);

  int camera_id = self->data->next_camera_id++;
  auto camera = std::make_unique<Camera>(
      camera_id, self->texture_registrar, self->channel, config);

  int64_t texture_id = camera->RegisterTexture();
  if (texture_id < 0) {
    g_info("[camera_desktop] Camera %d: texture registration failed",
           camera_id);
    g_autoptr(FlValue) details = fl_value_new_null();
    fl_method_call_respond_error(method_call, "texture_registration_failed",
                                 "Failed to register Flutter texture",
                                 details, nullptr);
    return;
  }

  self->data->cameras[camera_id] = std::move(camera);

  g_autoptr(FlValue) result = fl_value_new_map();
  fl_value_set_string_take(result, "cameraId",
                           fl_value_new_int(camera_id));
  fl_value_set_string_take(result, "textureId",
                           fl_value_new_int(texture_id));
  fl_method_call_respond_success(method_call, result, nullptr);
}

static Camera* find_camera(CameraDesktopPlugin* self,
                           FlMethodCall* method_call) {
  FlValue* args = fl_method_call_get_args(method_call);
  int camera_id = fl_value_get_int(fl_value_lookup_string(args, "cameraId"));
  auto it = self->data->cameras.find(camera_id);
  if (it == self->data->cameras.end()) {
    g_info("[camera_desktop] find_camera: camera_id %d not found", camera_id);
    g_autoptr(FlValue) details = fl_value_new_null();
    fl_method_call_respond_error(method_call, "camera_not_found",
                                 "No camera found with the given ID",
                                 details, nullptr);
    return nullptr;
  }
  return it->second.get();
}

// Looks up the microphone with |id|, then calls |then| with it and
// |method_call|'s camera on the main thread, unless one of them is gone:
// |method_call| then fails.
static void with_microphone(
    CameraDesktopPlugin* self, FlMethodCall* method_call,
    const std::string& id,
    std::function<void(Camera*, const microphones::Microphone&)> then) {
  g_object_ref(self);
  g_object_ref(method_call);
  microphones::ListAsync([self, method_call, id,
                          then](std::vector<microphones::Microphone> list) {
    // The plugin or the camera may have been disposed meanwhile.
    Camera* camera = self->data ? find_camera(self, method_call) : nullptr;
    const microphones::Microphone* microphone = microphones::Find(list, id);
    if (camera && microphone) {
      then(camera, *microphone);
    } else if (camera) {
      g_autoptr(FlValue) details = fl_value_new_null();
      fl_method_call_respond_error(method_call, "microphone_unavailable",
                                   ("There is no microphone " + id).c_str(),
                                   details, nullptr);
    }
    g_object_unref(method_call);
    g_object_unref(self);
  });
}

static void handle_initialize(CameraDesktopPlugin* self,
                              FlMethodCall* method_call) {
  Camera* camera = find_camera(self, method_call);
  if (!camera) return;
  const std::string microphone_id = camera->RequestedMicrophoneId(method_call);
  if (!microphone_id.empty() && camera->state() == CameraState::kCreated) {
    with_microphone(self, method_call, microphone_id,
                    [method_call](Camera* found,
                                  const microphones::Microphone&) {
                      found->Initialize(method_call);
                    });
    return;
  }
  // Camera::Initialize responds asynchronously.
  camera->Initialize(method_call);
}

static void handle_take_picture(CameraDesktopPlugin* self,
                                FlMethodCall* method_call) {
  Camera* camera = find_camera(self, method_call);
  if (!camera) return;
  camera->TakePicture(method_call);
}

static void handle_start_video_recording(CameraDesktopPlugin* self,
                                         FlMethodCall* method_call) {
  Camera* camera = find_camera(self, method_call);
  if (!camera) return;
  if (!camera->chosen_microphone_id().empty()) {
    with_microphone(self, method_call, camera->chosen_microphone_id(),
                    [method_call](Camera* found,
                                  const microphones::Microphone& microphone) {
                      found->StartVideoRecording(method_call, &microphone);
                    });
    return;
  }
  camera->StartVideoRecording(method_call, nullptr);
}

static void handle_stop_video_recording(CameraDesktopPlugin* self,
                                        FlMethodCall* method_call) {
  Camera* camera = find_camera(self, method_call);
  if (!camera) return;
  camera->StopVideoRecording(method_call);
}

static void handle_start_image_stream(CameraDesktopPlugin* self,
                                      FlMethodCall* method_call) {
  Camera* camera = find_camera(self, method_call);
  if (!camera) return;
  camera->StartImageStream();
  const int64_t stream_handle = camera_desktop_ffi_register_stream_handle(camera);
  FlValue* args = fl_method_call_get_args(method_call);
  int camera_id = fl_value_get_int(fl_value_lookup_string(args, "cameraId"));
  g_info("[camera_desktop] Camera %d: image stream started, streamHandle=%" G_GINT64_FORMAT,
         camera_id, stream_handle);
  g_autoptr(FlValue) result = fl_value_new_map();
  fl_value_set_string_take(result, "streamHandle",
                           fl_value_new_int(stream_handle));
  fl_method_call_respond_success(method_call, result, nullptr);
}

static void handle_stop_image_stream(CameraDesktopPlugin* self,
                                     FlMethodCall* method_call) {
  Camera* camera = find_camera(self, method_call);
  if (!camera) return;
  FlValue* args = fl_method_call_get_args(method_call);
  int camera_id = fl_value_get_int(fl_value_lookup_string(args, "cameraId"));
  FlValue* handle_val = fl_value_lookup_string(args, "streamHandle");
  if (handle_val && fl_value_get_type(handle_val) == FL_VALUE_TYPE_INT) {
    int64_t stream_handle = fl_value_get_int(handle_val);
    g_info("[camera_desktop] Camera %d: stopping image stream,"
           " streamHandle=%" G_GINT64_FORMAT, camera_id, stream_handle);
    camera_desktop_ffi_release_stream_handle(stream_handle);
  } else {
    g_info("[camera_desktop] Camera %d: stopping image stream (no handle)",
           camera_id);
  }
  camera->StopImageStream();
  fl_method_call_respond_success(method_call, fl_value_new_null(), nullptr);
}

static void handle_pause_preview(CameraDesktopPlugin* self,
                                 FlMethodCall* method_call) {
  Camera* camera = find_camera(self, method_call);
  if (!camera) return;
  camera->PausePreview();
  fl_method_call_respond_success(method_call, fl_value_new_null(), nullptr);
}

static void handle_resume_preview(CameraDesktopPlugin* self,
                                  FlMethodCall* method_call) {
  Camera* camera = find_camera(self, method_call);
  if (!camera) return;
  camera->ResumePreview();
  fl_method_call_respond_success(method_call, fl_value_new_null(), nullptr);
}

static void handle_set_mirror(CameraDesktopPlugin* self,
                              FlMethodCall* method_call) {
  Camera* camera = find_camera(self, method_call);
  if (!camera) return;

  FlValue* args = fl_method_call_get_args(method_call);
  int camera_id = fl_value_get_int(fl_value_lookup_string(args, "cameraId"));
  FlValue* mirrored_val = fl_value_lookup_string(args, "mirrored");
  bool mirrored = mirrored_val ? fl_value_get_bool(mirrored_val) : true;

  g_info("[camera_desktop] Camera %d: setMirror(%s)", camera_id,
         mirrored ? "true" : "false");
  camera->SetMirror(mirrored);
  fl_method_call_respond_success(method_call, fl_value_new_null(), nullptr);
}

static void handle_dispose(CameraDesktopPlugin* self,
                           FlMethodCall* method_call) {
  FlValue* args = fl_method_call_get_args(method_call);
  int camera_id = fl_value_get_int(fl_value_lookup_string(args, "cameraId"));

  g_info("[camera_desktop] handle_dispose: camera_id=%d", camera_id);
  auto it = self->data->cameras.find(camera_id);
  if (it != self->data->cameras.end()) {
    const std::string path = it->second->config().device_path;
    camera_desktop_ffi_release_handles_for_camera(it->second.get());
    it->second->Dispose();
    self->data->cameras.erase(it);
    if (self->data->control_worker.started()) {
      // Responds once the camera's controls are set back.
      g_object_ref(method_call);
      self->data->control_worker.Post(
          [controls = self->data->controls, path,
           method_call](const std::atomic<bool>&) {
            controls->Restore(path);
            respond_on_main_thread(method_call, [](FlMethodCall* call) {
              g_autoptr(FlValue) result = fl_value_new_null();
              fl_method_call_respond_success(call, result, nullptr);
            });
          });
      return;
    }
  }
  fl_method_call_respond_success(method_call, fl_value_new_null(), nullptr);
}

// --- Plugin lifecycle ---

static void camera_desktop_plugin_handle_method_call(
    CameraDesktopPlugin* self,
    FlMethodCall* method_call) {
  const gchar* method = fl_method_call_get_name(method_call);

  if (strcmp(method, "availableCameras") == 0) {
    handle_available_cameras(self, method_call);
  } else if (strcmp(method, "getPlatformCapabilities") == 0) {
    handle_get_platform_capabilities(method_call);
  } else if (strcmp(method, "supportsCaptureFormatSelection") == 0) {
    handle_supports_capture_format_selection(method_call);
  } else if (strcmp(method, "availableCaptureFormats") == 0) {
    handle_available_capture_formats(self, method_call);
  } else if (strcmp(method, "availableMicrophones") == 0) {
    handle_available_microphones(method_call);
  } else if (strcmp(method, "cameraControls") == 0) {
    handle_camera_controls(self, method_call);
  } else if (strcmp(method, "setCameraControl") == 0) {
    handle_set_camera_control(self, method_call);
  } else if (strcmp(method, "setCameraControls") == 0) {
    handle_set_camera_controls(self, method_call);
  } else if (strcmp(method, "create") == 0) {
    handle_create(self, method_call);
  } else if (strcmp(method, "initialize") == 0) {
    handle_initialize(self, method_call);
  } else if (strcmp(method, "takePicture") == 0) {
    handle_take_picture(self, method_call);
  } else if (strcmp(method, "startVideoRecording") == 0) {
    handle_start_video_recording(self, method_call);
  } else if (strcmp(method, "stopVideoRecording") == 0) {
    handle_stop_video_recording(self, method_call);
  } else if (strcmp(method, "startImageStream") == 0) {
    handle_start_image_stream(self, method_call);
  } else if (strcmp(method, "stopImageStream") == 0) {
    handle_stop_image_stream(self, method_call);
  } else if (strcmp(method, "pausePreview") == 0) {
    handle_pause_preview(self, method_call);
  } else if (strcmp(method, "resumePreview") == 0) {
    handle_resume_preview(self, method_call);
  } else if (strcmp(method, "setMirror") == 0) {
    handle_set_mirror(self, method_call);
  } else if (strcmp(method, "dispose") == 0) {
    handle_dispose(self, method_call);
  } else {
    fl_method_call_respond_not_implemented(method_call, nullptr);
  }
}

static void method_call_cb(FlMethodChannel* channel,
                           FlMethodCall* method_call,
                           gpointer user_data) {
  CameraDesktopPlugin* plugin = CAMERA_DESKTOP_PLUGIN(user_data);
  camera_desktop_plugin_handle_method_call(plugin, method_call);
}

static void camera_desktop_plugin_dispose(GObject* object) {
  CameraDesktopPlugin* self = CAMERA_DESKTOP_PLUGIN(object);

  // Dispose all cameras.
  if (self->data) {
    g_info("[camera_desktop] Plugin teardown: disposing %zu camera(s)",
           self->data->cameras.size());
    for (auto& pair : self->data->cameras) {
      camera_desktop_ffi_release_handles_for_camera(pair.second.get());
      pair.second->Dispose();
    }
    // Sets the cameras' controls back. Wait for it, but not forever for a
    // camera that hangs. When the app closes without getting here, the worker's
    // exit handler does this.
    if (!self->data->control_worker.Finish(std::chrono::seconds(5))) {
      g_info("[camera_desktop] A camera did not answer, its controls may not "
             "be set back");
    }
    delete self->data;
    self->data = nullptr;
  }

  g_clear_object(&self->channel);

  G_OBJECT_CLASS(camera_desktop_plugin_parent_class)->dispose(object);
}

static void camera_desktop_plugin_class_init(CameraDesktopPluginClass* klass) {
  G_OBJECT_CLASS(klass)->dispose = camera_desktop_plugin_dispose;
}

static void camera_desktop_plugin_init(CameraDesktopPlugin* self) {
  self->data = new PluginData();
  self->data->use_pipewire = PipeWirePortal::ShouldUsePipeWire();
  if (self->data->use_pipewire) {
    g_info("[camera_desktop] Plugin init: PipeWire mode enabled");
    self->data->portal = std::make_unique<PipeWirePortal>();
  } else {
    g_info("[camera_desktop] Plugin init: V4L2 mode (no PipeWire)");
  }
}

void camera_desktop_plugin_register_with_registrar(
    FlPluginRegistrar* registrar) {
  // Initialize GStreamer (safe to call multiple times).
  gst_init(nullptr, nullptr);
  g_info("[camera_desktop] GStreamer initialized (version %s)",
         gst_version_string());

  CameraDesktopPlugin* plugin = CAMERA_DESKTOP_PLUGIN(
      g_object_new(camera_desktop_plugin_get_type(), nullptr));

  plugin->texture_registrar =
      fl_plugin_registrar_get_texture_registrar(registrar);

  g_autoptr(FlStandardMethodCodec) codec = fl_standard_method_codec_new();
  plugin->channel = fl_method_channel_new(
      fl_plugin_registrar_get_messenger(registrar),
      "plugins.flutter.io/camera_desktop", FL_METHOD_CODEC(codec));
  fl_method_channel_set_method_call_handler(
      plugin->channel, method_call_cb, g_object_ref(plugin), g_object_unref);

  g_object_unref(plugin);
}
