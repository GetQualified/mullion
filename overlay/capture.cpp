// ============================================================================
// mullion/overlay/capture.cpp
//
// Captures live window frames over `hyprland-toplevel-export-v1` + `wl_shm`
// and downscales them into crisp ARGB32 thumbnails for Cairo rendering.
// ============================================================================

#include "overlay/capture.hpp"

#include <wayland-client.h>
#include "hyprland-toplevel-export-v1-client-protocol.h"

#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>

namespace mullion {

namespace {

struct CaptureSession {
    wl_display*                        display = nullptr;
    wl_registry*                       registry = nullptr;
    wl_shm*                            shm      = nullptr;
    hyprland_toplevel_export_manager_v1* manager = nullptr;
};

struct FrameState {
    uint32_t handle = 0;

    bool     hasShmInfo = false;
    uint32_t format     = 0;
    uint32_t width      = 0;
    uint32_t height     = 0;
    uint32_t stride     = 0;
    uint32_t flags      = 0;

    bool     ready      = false;
    bool     failed     = false;

    int         shmFd   = -1;
    void*       shmData = MAP_FAILED;
    size_t      shmSize = 0;
    wl_shm_pool* pool   = nullptr;
    wl_buffer*   buffer = nullptr;

    hyprland_toplevel_export_frame_v1* frame = nullptr;
    wl_shm*                            shm   = nullptr;

    void cleanupBuffer() {
        if (buffer) {
            wl_buffer_destroy(buffer);
            buffer = nullptr;
        }
        if (pool) {
            wl_shm_pool_destroy(pool);
            pool = nullptr;
        }
        if (shmData != MAP_FAILED && shmData != nullptr) {
            munmap(shmData, shmSize);
            shmData = MAP_FAILED;
            shmSize = 0;
        }
        if (shmFd >= 0) {
            close(shmFd);
            shmFd = -1;
        }
    }

    ~FrameState() {
        if (frame) {
            hyprland_toplevel_export_frame_v1_destroy(frame);
            frame = nullptr;
        }
        cleanupBuffer();
    }
};

bool isSupportedShmFormat(uint32_t fmt) {
    return fmt == WL_SHM_FORMAT_ARGB8888
        || fmt == WL_SHM_FORMAT_XRGB8888
        || fmt == WL_SHM_FORMAT_ABGR8888
        || fmt == WL_SHM_FORMAT_XBGR8888;
}

void onRegistryGlobal(void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t ver) {
    auto* s = static_cast<CaptureSession*>(data);
    if (std::strcmp(iface, wl_shm_interface.name) == 0) {
        s->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
    } else if (std::strcmp(iface, hyprland_toplevel_export_manager_v1_interface.name) == 0) {
        s->manager = static_cast<hyprland_toplevel_export_manager_v1*>(
            wl_registry_bind(reg, name, &hyprland_toplevel_export_manager_v1_interface, std::min(ver, 2u))
        );
    }
}

void onRegistryRemove(void*, wl_registry*, uint32_t) {}

const wl_registry_listener kRegistryListener = {
    .global        = onRegistryGlobal,
    .global_remove = onRegistryRemove,
};

void onFrameBuffer(void* data, hyprland_toplevel_export_frame_v1*,
                   uint32_t format, uint32_t width, uint32_t height, uint32_t stride) {
    auto* f = static_cast<FrameState*>(data);
    if (!isSupportedShmFormat(format) || width == 0 || height == 0 || stride < width * 4)
        return;

    // Prefer ARGB8888/XRGB8888 if multiple formats are offered.
    if (f->hasShmInfo && (f->format == WL_SHM_FORMAT_ARGB8888 || f->format == WL_SHM_FORMAT_XRGB8888))
        return;

    f->hasShmInfo = true;
    f->format     = format;
    f->width      = width;
    f->height     = height;
    f->stride     = stride;
}

void onFrameDamage(void*, hyprland_toplevel_export_frame_v1*, uint32_t, uint32_t, uint32_t, uint32_t) {}

void onFrameFlags(void* data, hyprland_toplevel_export_frame_v1*, uint32_t flags) {
    static_cast<FrameState*>(data)->flags = flags;
}

void onFrameReady(void* data, hyprland_toplevel_export_frame_v1*, uint32_t, uint32_t, uint32_t) {
    static_cast<FrameState*>(data)->ready = true;
}

void onFrameFailed(void* data, hyprland_toplevel_export_frame_v1*) {
    static_cast<FrameState*>(data)->failed = true;
}

void onFrameLinuxDmabuf(void*, hyprland_toplevel_export_frame_v1*, uint32_t, uint32_t, uint32_t) {}

void onFrameBufferDone(void* data, hyprland_toplevel_export_frame_v1* frame) {
    auto* f = static_cast<FrameState*>(data);
    if (!f->hasShmInfo || !f->shm) {
        f->failed = true;
        return;
    }

    const size_t size = static_cast<size_t>(f->stride) * static_cast<size_t>(f->height);
    int          fd   = memfd_create("mullion-thumb", MFD_CLOEXEC);
    if (fd < 0) {
        f->failed = true;
        return;
    }
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        f->failed = true;
        return;
    }

    void* ptr = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        f->failed = true;
        return;
    }

    f->shmFd   = fd;
    f->shmData = ptr;
    f->shmSize = size;
    f->pool    = wl_shm_create_pool(f->shm, fd, static_cast<int32_t>(size));
    f->buffer  = wl_shm_pool_create_buffer(
        f->pool, 0,
        static_cast<int32_t>(f->width),
        static_cast<int32_t>(f->height),
        static_cast<int32_t>(f->stride),
        f->format
    );

    // ignore_damage = 1 so we get an immediate frame even if the window is idle.
    hyprland_toplevel_export_frame_v1_copy(frame, f->buffer, 1);
}

const hyprland_toplevel_export_frame_v1_listener kFrameListener = {
    .buffer       = onFrameBuffer,
    .damage       = onFrameDamage,
    .flags        = onFrameFlags,
    .ready        = onFrameReady,
    .failed       = onFrameFailed,
    .linux_dmabuf = onFrameLinuxDmabuf,
    .buffer_done  = onFrameBufferDone,
};

CapturedThumb buildDownscaledThumb(const FrameState& f, int maxW, int maxH) {
    CapturedThumb out;
    if (!f.ready || f.shmData == MAP_FAILED || f.width == 0 || f.height == 0)
        return out;

    const int srcW = static_cast<int>(f.width);
    const int srcH = static_cast<int>(f.height);

    // Normalize into premultiplied ARGB32 (little-endian bytes: B, G, R, A).
    std::vector<uint8_t> srcRgba(static_cast<size_t>(srcW) * static_cast<size_t>(srcH) * 4);
    const bool           yInvert  = (f.flags & HYPRLAND_TOPLEVEL_EXPORT_FRAME_V1_FLAGS_Y_INVERT) != 0;
    const bool           swapRB   = (f.format == WL_SHM_FORMAT_ABGR8888 || f.format == WL_SHM_FORMAT_XBGR8888);
    const bool           opaque   = (f.format == WL_SHM_FORMAT_XRGB8888 || f.format == WL_SHM_FORMAT_XBGR8888);
    const auto*          rawBytes = static_cast<const uint8_t*>(f.shmData);

    for (int y = 0; y < srcH; ++y) {
        const int    sy  = yInvert ? (srcH - 1 - y) : y;
        const auto*  src = rawBytes + static_cast<size_t>(sy) * f.stride;
        uint8_t*     dst = srcRgba.data() + static_cast<size_t>(y) * static_cast<size_t>(srcW) * 4;

        for (int x = 0; x < srcW; ++x) {
            uint8_t b = src[x * 4 + 0];
            uint8_t g = src[x * 4 + 1];
            uint8_t r = src[x * 4 + 2];
            uint8_t a = opaque ? 255 : src[x * 4 + 3];
            if (swapRB)
                std::swap(r, b);
            dst[x * 4 + 0] = b;
            dst[x * 4 + 1] = g;
            dst[x * 4 + 2] = r;
            dst[x * 4 + 3] = a;
        }
    }

    const double scale = std::min({1.0, static_cast<double>(maxW) / srcW, static_cast<double>(maxH) / srcH});
    const int    dstW  = std::max(1, static_cast<int>(std::round(srcW * scale)));
    const int    dstH  = std::max(1, static_cast<int>(std::round(srcH * scale)));

    out.width  = dstW;
    out.height = dstH;
    out.pixels.resize(static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4, 0);

    cairo_surface_t* srcSurf = cairo_image_surface_create_for_data(
        srcRgba.data(), CAIRO_FORMAT_ARGB32, srcW, srcH, srcW * 4
    );
    cairo_surface_t* dstSurf = cairo_image_surface_create_for_data(
        out.pixels.data(), CAIRO_FORMAT_ARGB32, dstW, dstH, dstW * 4
    );

    cairo_t* cr = cairo_create(dstSurf);
    cairo_scale(cr, static_cast<double>(dstW) / srcW, static_cast<double>(dstH) / srcH);
    cairo_set_source_surface(cr, srcSurf, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_paint(cr);
    cairo_destroy(cr);

    cairo_surface_flush(dstSurf);
    cairo_surface_destroy(dstSurf);
    cairo_surface_destroy(srcSurf);

    return out;
}

} // namespace

void captureWindowsAsync(
    std::vector<uint32_t> handles,
    int                   maxWidth,
    int                   maxHeight,
    std::function<void(std::unordered_map<uint32_t, CapturedThumb>)> onComplete
) {
    std::thread([handles = std::move(handles), maxWidth, maxHeight, onComplete = std::move(onComplete)]() {
        std::unordered_map<uint32_t, CapturedThumb> results;

        CaptureSession s;
        s.display = wl_display_connect(nullptr);
        if (!s.display) {
            onComplete(std::move(results));
            return;
        }

        s.registry = wl_display_get_registry(s.display);
        wl_registry_add_listener(s.registry, &kRegistryListener, &s);
        wl_display_roundtrip(s.display);

        if (s.shm && s.manager) {
            std::vector<std::unique_ptr<FrameState>> frames;
            frames.reserve(handles.size());

            for (uint32_t h : handles) {
                if (h == 0)
                    continue;
                auto fs    = std::make_unique<FrameState>();
                fs->handle = h;
                fs->shm    = s.shm;
                fs->frame  = hyprland_toplevel_export_manager_v1_capture_toplevel(s.manager, 0, h);
                if (!fs->frame)
                    continue;
                hyprland_toplevel_export_frame_v1_add_listener(fs->frame, &kFrameListener, fs.get());
                frames.push_back(std::move(fs));
            }

            wl_display_flush(s.display);

            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(450);
            const int  wlFd     = wl_display_get_fd(s.display);

            while (std::chrono::steady_clock::now() < deadline) {
                bool allDone = true;
                for (const auto& f : frames) {
                    if (!f->ready && !f->failed) {
                        allDone = false;
                        break;
                    }
                }
                if (allDone)
                    break;

                while (wl_display_prepare_read(s.display) != 0)
                    wl_display_dispatch_pending(s.display);

                wl_display_flush(s.display);

                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now()
                ).count();
                if (remaining <= 0) {
                    wl_display_cancel_read(s.display);
                    break;
                }

                pollfd pfd{};
                pfd.fd     = wlFd;
                pfd.events = POLLIN;
                int pr     = poll(&pfd, 1, static_cast<int>(std::min<long long>(remaining, 40)));
                if (pr > 0) {
                    wl_display_read_events(s.display);
                    wl_display_dispatch_pending(s.display);
                } else {
                    wl_display_cancel_read(s.display);
                }
            }

            for (const auto& f : frames) {
                if (f->ready) {
                    auto thumb = buildDownscaledThumb(*f, maxWidth, maxHeight);
                    if (thumb.width > 0 && thumb.height > 0)
                        results[f->handle] = std::move(thumb);
                }
            }
        }

        if (s.manager) hyprland_toplevel_export_manager_v1_destroy(s.manager);
        if (s.shm)     wl_shm_destroy(s.shm);
        if (s.registry) wl_registry_destroy(s.registry);
        wl_display_disconnect(s.display);

        onComplete(std::move(results));
    }).detach();
}

} // namespace mullion
