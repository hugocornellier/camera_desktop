#pragma once

#include <mfidl.h>

#include <memory>

#include "frame_rate_hold.h"

// The camera's auto exposure priority control
// (KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY), reached through the
// IKsControl of its Media Foundation source. Returns nullptr when the source
// has no IKsControl; a camera that has one but not this control fails Get.
std::unique_ptr<frame_rate_hold::AutoExposurePriority> OpenAutoExposurePriority(
    IMFMediaSource* source);
