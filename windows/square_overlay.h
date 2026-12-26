#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "square_crop.h"

// Decodes an encoded picture (CameraDesktopSettings.squareOverlay) to a
// |size| x |size| BGRA overlay. Null when it is not a picture. Needs COM.
std::shared_ptr<const square_crop::Overlay> DecodeSquareOverlay(
    const std::vector<uint8_t>& data, int size);
