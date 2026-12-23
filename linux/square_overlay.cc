#include "square_overlay.h"

#include <gdk-pixbuf/gdk-pixbuf.h>

#include <cstring>
#include <utility>
#include <vector>

std::shared_ptr<const square_crop::Overlay> DecodeSquareOverlay(
    const uint8_t* data, size_t length, int size) {
  g_autoptr(GdkPixbufLoader) loader = gdk_pixbuf_loader_new();
  // The loader must be closed even when writing fails.
  const bool written = gdk_pixbuf_loader_write(loader, data, length, nullptr);
  const bool closed = gdk_pixbuf_loader_close(loader, nullptr);
  GdkPixbuf* loaded =
      written && closed ? gdk_pixbuf_loader_get_pixbuf(loader) : nullptr;
  if (!loaded) return nullptr;

  g_autoptr(GdkPixbuf) rgba =
      gdk_pixbuf_get_has_alpha(loaded)
          ? GDK_PIXBUF(g_object_ref(loaded))
          : gdk_pixbuf_add_alpha(loaded, FALSE, 0, 0, 0);
  if (!rgba) return nullptr;
  const int width = gdk_pixbuf_get_width(rgba);
  const int height = gdk_pixbuf_get_height(rgba);
  const size_t stride = static_cast<size_t>(gdk_pixbuf_get_rowstride(rgba));
  const uint8_t* pixels = gdk_pixbuf_read_pixels(rgba);
  const size_t row = static_cast<size_t>(width) * 4;
  std::vector<uint8_t> packed(row * static_cast<size_t>(height));
  for (size_t y = 0; y < static_cast<size_t>(height); ++y) {
    std::memcpy(packed.data() + y * row, pixels + y * stride, row);
  }
  return std::make_shared<const square_crop::Overlay>(
      square_crop::MakeOverlay(std::move(packed), width, height, size));
}
