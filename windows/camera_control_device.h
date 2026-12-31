#pragma once

#include <mfidl.h>

#include <memory>
#include <mutex>
#include <string>

#include "camera_controls.h"

namespace camera_controls {

// Opens a camera for one request, through the IAMCameraControl and
// IAMVideoProcAmp of its Media Foundation source: the running camera's own
// source, or else a new one that is shut down when the device is destroyed,
// on the same thread. Null when the camera can't be opened or has neither.
std::unique_ptr<Device> OpenDevice(const std::wstring& symbolic_link);

// Held while the source of a camera that is to run is made, so that it doesn't
// meet one that OpenDevice has made for a request.
std::unique_lock<std::mutex> LockCamera(const std::wstring& symbolic_link);

// Tells OpenDevice which source a running camera has, until
// RemoveRunningSource. |owner| has one at a time.
void AddRunningSource(const void* owner, const std::wstring& symbolic_link,
                      IMFMediaSource* source);
void RemoveRunningSource(const void* owner);

}  // namespace camera_controls
