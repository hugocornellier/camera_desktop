// Unit tests for linux/microphone_rules.h: which GStreamer audio sources are
// microphones, and their ids. From the repo root (CI does this in the
// test-native-linux job):
//   c++ -std=c++17 -Wall -Wextra -Werror -Wconversion -Ilinux -Itest/native
//       test/native/linux_microphone_rules_test.cc

#include "check.h"
#include "microphone_rules.h"

using microphone_rules::Id;
using microphone_rules::IsOutputMonitor;
using microphone_rules::Source;

int main() {
  // {internal_name, node_name, device_class, alsa_id}, as each server and
  // provider gives them.
  const Source pulse{"alsa_input.usb-Mic-00.mono-fallback", "", "sound", "Mic"};
  const Source pipewire_pulse{"alsa_input.usb-Mic-00.mono-fallback",
                              "alsa_input.usb-Mic-00.mono-fallback", "sound",
                              "Mic"};
  const Source pipewire{"", "alsa_input.usb-Mic-00.mono-fallback", "", ""};
  CHECK(Id(pulse) == "alsa_input.usb-Mic-00.mono-fallback");
  CHECK(Id(pipewire_pulse) == Id(pulse));
  CHECK(Id(pipewire) == Id(pulse));

  // ALSA: the card by name, not by number.
  CHECK(Id({"hw:1,0", "", "sound", "Mic"}) == "hw:CARD=Mic,DEV=0");
  CHECK(Id({"hw:2,3", "", "sound", "Mic"}) == "hw:CARD=Mic,DEV=3");
  CHECK(Id({"hw:1,0", "", "sound", ""}) == "hw:1,0");
  CHECK(Id({"hw:1", "", "sound", "Mic"}) == "hw:1");

  CHECK(Id({"", "", "", ""}).empty());

  CHECK(!IsOutputMonitor(pulse));
  CHECK(!IsOutputMonitor(pipewire));
  CHECK(IsOutputMonitor({"alsa_output.pci.analog-stereo.monitor", "",
                         "monitor", ""}));
  CHECK(IsOutputMonitor({"speakers", "", "monitor", ""}));
  CHECK(IsOutputMonitor({"speakers.monitor", "", "", ""}));
  CHECK(!IsOutputMonitor({"monitor", "", "", ""}));

  return FinishTests("linux_microphone_rules_test");
}
