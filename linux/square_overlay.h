#ifndef SQUARE_OVERLAY_H_
#define SQUARE_OVERLAY_H_

#include <cstddef>
#include <cstdint>
#include <memory>

#include "square_crop.h"

// Decodes an encoded picture (CameraDesktopSettings.squareOverlay) to a
// |size| x |size| RGBA overlay. Null when it is not a picture.
std::shared_ptr<const square_crop::Overlay> DecodeSquareOverlay(
    const uint8_t* data, size_t length, int size);

#endif  // SQUARE_OVERLAY_H_
