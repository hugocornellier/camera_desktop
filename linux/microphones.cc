#include "microphones.h"

#include <gio/gio.h>

#include <atomic>
#include <utility>

#include "microphone_rules.h"

namespace microphones {
namespace {

std::string PropertyOf(const GstStructure* properties, const char* key) {
  const gchar* value =
      properties ? gst_structure_get_string(properties, key) : nullptr;
  return value ? value : "";
}

// Adds the |devices| that are microphones to |list|, and frees |devices|.
void AddMicrophones(GList* devices, std::vector<Microphone>* list) {
  for (GList* item = devices; item != nullptr; item = item->next) {
    GstDevice* device = GST_DEVICE(item->data);
    if (!gst_device_has_classes(device, "Audio/Source")) continue;

    microphone_rules::Source source;
    // Only the pulse and ALSA devices have this property.
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(device),
                                     "internal-name")) {
      g_autofree gchar* internal_name = nullptr;
      g_object_get(device, "internal-name", &internal_name, nullptr);
      if (internal_name) source.internal_name = internal_name;
    }
    GstStructure* properties = gst_device_get_properties(device);
    source.node_name = PropertyOf(properties, "node.name");
    source.device_class = PropertyOf(properties, "device.class");
    source.alsa_id = PropertyOf(properties, "alsa.id");
    gboolean is_default = FALSE;
    if (properties) {
      gst_structure_get_boolean(properties, "is-default", &is_default);
      gst_structure_free(properties);
    }

    Microphone microphone;
    microphone.id = microphone_rules::Id(source);
    if (microphone.id.empty() || microphone_rules::IsOutputMonitor(source) ||
        Find(*list, microphone.id)) {
      continue;
    }
    g_autofree gchar* name = gst_device_get_display_name(device);
    microphone.name = name && *name ? name : microphone.id;
    microphone.is_default = is_default;
    microphone.device = std::shared_ptr<GstDevice>(
        GST_DEVICE(gst_object_ref(device)), gst_object_unref);
    list->push_back(std::move(microphone));
  }
  g_list_free_full(devices, gst_object_unref);
}

// Lists from the PulseAudio server, or PipeWire's stand-in for it. False when
// there is none.
bool ListFromPulse(std::vector<Microphone>* list) {
  GstDeviceProvider* provider =
      gst_device_provider_factory_get_by_name("pulsedeviceprovider");
  if (!provider) return false;
  // Started, not just probed: a probe doesn't know the default.
  const bool started = gst_device_provider_start(provider);
  if (started) {
    AddMicrophones(gst_device_provider_get_devices(provider), list);
    gst_device_provider_stop(provider);
  }
  gst_object_unref(provider);
  return started;
}

// Lists what every GStreamer device provider finds: PipeWire without its
// pulse server, or ALSA alone. Neither has to say which is the default.
void ListFromMonitor(std::vector<Microphone>* list) {
  GstDeviceMonitor* monitor = gst_device_monitor_new();
  gst_device_monitor_add_filter(monitor, "Audio/Source", nullptr);
  if (gst_device_monitor_start(monitor)) {
    AddMicrophones(gst_device_monitor_get_devices(monitor), list);
    gst_device_monitor_stop(monitor);
  }
  gst_object_unref(monitor);
}

std::vector<Microphone> List() {
  std::vector<Microphone> list;
  // autoaudiosrc, which records when no microphone is chosen, prefers
  // pulsesrc: the pulse server's default is the one it uses.
  if (!ListFromPulse(&list)) ListFromMonitor(&list);
  return list;
}

struct ListTask {
  std::function<void(std::vector<Microphone>)> done;
  std::vector<Microphone> list;
};

// What the source element's callbacks share. They run on its thread.
struct Watch {
  explicit Watch(const std::string& microphone_id) : id(microphone_id) {}
  const std::string id;
  std::atomic<bool> lost{false};
};
using WatchRef = std::shared_ptr<Watch>;

// PulseAudio moves a recording to another source when its own goes away.
void OnCurrentDevice(GstElement* element, GParamSpec* /*spec*/,
                     gpointer user_data) {
  Watch* watch = static_cast<WatchRef*>(user_data)->get();
  g_autofree gchar* current = nullptr;
  g_object_get(element, "current-device", &current, nullptr);
  if (!current || watch->id == current || watch->lost.exchange(true)) return;
  GST_ELEMENT_ERROR(element, RESOURCE, NOT_FOUND,
                    ("The microphone %s is gone", watch->id.c_str()),
                    ("the stream was moved to %s", current));
}

GstPadProbeReturn DropWhenLost(GstPad* /*pad*/, GstPadProbeInfo* /*info*/,
                               gpointer user_data) {
  return static_cast<WatchRef*>(user_data)->get()->lost.load()
             ? GST_PAD_PROBE_DROP
             : GST_PAD_PROBE_OK;
}

void FreeWatchRef(gpointer user_data) {
  delete static_cast<WatchRef*>(user_data);
}

}  // namespace

void ListAsync(std::function<void(std::vector<Microphone>)> done) {
  GTask* task = g_task_new(
      nullptr, nullptr,
      [](GObject* /*source*/, GAsyncResult* result, gpointer /*data*/) {
        auto* data = static_cast<ListTask*>(
            g_task_get_task_data(G_TASK(result)));
        data->done(std::move(data->list));
      },
      nullptr);
  g_task_set_task_data(task, new ListTask{std::move(done), {}},
                       [](gpointer data) {
                         delete static_cast<ListTask*>(data);
                       });
  g_task_run_in_thread(
      task, [](GTask* task, gpointer /*source*/, gpointer data,
               GCancellable* /*cancellable*/) {
        static_cast<ListTask*>(data)->list = List();
        g_task_return_boolean(task, TRUE);
      });
  g_object_unref(task);
}

const Microphone* Find(const std::vector<Microphone>& list,
                       const std::string& id) {
  for (const Microphone& microphone : list) {
    if (microphone.id == id) return &microphone;
  }
  return nullptr;
}

GstElement* CreateSource(const Microphone& microphone, const char* name) {
  GstElement* source =
      gst_device_create_element(microphone.device.get(), name);
  if (!source) return nullptr;
  GObjectClass* source_class = G_OBJECT_GET_CLASS(source);

  // Asks PipeWire, also through its pulse server, to end the stream when the
  // microphone goes away. PulseAudio has no such property: see
  // OnCurrentDevice.
  if (g_object_class_find_property(source_class, "stream-properties")) {
    GstStructure* properties = gst_structure_new(
        "properties", "node.dont-reconnect", G_TYPE_STRING, "true",
        "node.dont-fallback", G_TYPE_STRING, "true", "node.dont-move",
        G_TYPE_STRING, "true", nullptr);
    g_object_set(source, "stream-properties", properties, nullptr);
    gst_structure_free(properties);
  }

  if (g_object_class_find_property(source_class, "current-device")) {
    WatchRef watch = std::make_shared<Watch>(microphone.id);
    g_signal_connect_data(
        source, "notify::current-device", G_CALLBACK(OnCurrentDevice),
        new WatchRef(watch),
        [](gpointer data, GClosure* /*closure*/) { FreeWatchRef(data); },
        static_cast<GConnectFlags>(0));
    GstPad* pad = gst_element_get_static_pad(source, "src");
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, DropWhenLost,
                      new WatchRef(watch), FreeWatchRef);
    gst_object_unref(pad);
  }
  return source;
}

}  // namespace microphones
