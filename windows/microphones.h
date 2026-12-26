#pragma once

#include <string>
#include <vector>

// The microphones for CameraDesktopPlugin.availableMicrophones and
// CameraDesktopSettings.microphoneId. COM must be initialized on the calling
// thread.
namespace microphones {

struct Microphone {
  // IMMDevice::GetId's string, which is also what
  // MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_AUDCAP_ENDPOINT_ID takes.
  std::wstring id;
  std::wstring name;
  bool is_default = false;
};

// The microphones that can record now; empty when there are none.
std::vector<Microphone> List();

// Whether |id| is a microphone that can record now.
bool IsAvailable(const std::wstring& id);

}  // namespace microphones
