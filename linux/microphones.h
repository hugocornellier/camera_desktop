#ifndef MICROPHONES_H_
#define MICROPHONES_H_

#include <gst/gst.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

// The microphones the system has, for availableMicrophones and
// CameraDesktopSettings.microphoneId.
namespace microphones {

struct Microphone {
  std::string id;  // See microphone_rules::Id.
  std::string name;
  bool is_default = false;
  std::shared_ptr<GstDevice> device;
};

// Lists the microphones on a worker thread (it waits for the sound server)
// and calls |done| on the main thread. Empty when there are none, or no sound
// server.
void ListAsync(std::function<void(std::vector<Microphone>)> done);

// The microphone with |id|, or null.
const Microphone* Find(const std::vector<Microphone>& list,
                       const std::string& id);

// Creates the element, named |name|, that records from |microphone| and from
// nothing else: when the microphone goes away it posts an error on the bus
// and delivers no more sound, where the sound server would move the recording
// to another microphone. Returns a floating reference, or null.
GstElement* CreateSource(const Microphone& microphone, const char* name);

}  // namespace microphones

#endif  // MICROPHONES_H_
