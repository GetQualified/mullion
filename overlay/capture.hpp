#pragma once

// ============================================================================
// mullion/overlay/capture.hpp
//
// Asynchronous Wayland window thumbnail capturer using Hyprland's native
// `hyprland-toplevel-export-v1` protocol + wl_shm (zero external tools).
// ============================================================================

#include <cairo.h>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

namespace mullion {

struct CapturedThumb {
    int                  width  = 0;
    int                  height = 0;
    std::vector<uint8_t> pixels; // Premultiplied ARGB32 (CAIRO_FORMAT_ARGB32), stride = width * 4
};

// Captures live frames for the given Hyprland 32-bit window handles on a
// background thread (using its own wl_display connection so GTK4 never blocks)
// and delivers the resulting downscaled thumbnails back via `onComplete`
// (invoked on the calling/background thread — caller marshals to GTK main loop).
void captureWindowsAsync(
    std::vector<uint32_t> handles,
    int                   maxWidth,
    int                   maxHeight,
    std::function<void(std::unordered_map<uint32_t, CapturedThumb>)> onComplete
);

} // namespace mullion
