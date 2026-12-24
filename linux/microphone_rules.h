#ifndef MICROPHONE_RULES_H_
#define MICROPHONE_RULES_H_

#include <string>

// How the audio sources GStreamer lists become the plugin's microphones.
// No GStreamer here, so test/native can check it on its own.
namespace microphone_rules {

// What a source says about itself: the provider's own name for it, and the
// device properties of the same names. Empty where it has none.
struct Source {
  std::string internal_name;  // pulse: the source name; ALSA: "hw:1,0"
  std::string node_name;      // PipeWire's "node.name"
  std::string device_class;   // "device.class"
  std::string alsa_id;        // ALSA's "alsa.id", the card's name
};

inline bool EndsWith(const std::string& text, const std::string& end) {
  return text.size() >= end.size() &&
         text.compare(text.size() - end.size(), end.size(), end) == 0;
}

// The microphone's id, or empty when it has none that lasts. PulseAudio's
// source name and PipeWire's node name are the same string for a device and
// name its hardware path, unlike the index or serial, which change each time
// it is plugged in. An ALSA card number can change too, so its id names the
// card.
inline std::string Id(const Source& source) {
  const std::string& name = source.internal_name;
  if (name.empty()) return source.node_name;
  if (name.compare(0, 3, "hw:") == 0 && !source.alsa_id.empty()) {
    const size_t comma = name.find(',');
    if (comma != std::string::npos) {
      return "hw:CARD=" + source.alsa_id + ",DEV=" + name.substr(comma + 1);
    }
  }
  return name;
}

// Whether the source records what an output plays instead of a microphone.
inline bool IsOutputMonitor(const Source& source) {
  return source.device_class == "monitor" ||
         EndsWith(source.internal_name, ".monitor");
}

}  // namespace microphone_rules

#endif  // MICROPHONE_RULES_H_
