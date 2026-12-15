// ============================================================================
// mullion/plugin/main.cpp
//
// Hyprland C++23 plugin for Mullion:
//   - Hooks Hyprland's native drag controller (motion + end)
//   - Tracks edge/corner snap zones & top-center Snap Layouts drop-down bar
//   - Handles multi-monitor workareas, fractional scaling, tiled auto-float,
//     maximized auto-unmaximize, and pull-away un-snap
//   - Streams overlay state & Snap Assist window candidates over a persistent
//     UNIX socket to the standalone `mullion-overlay` daemon
//   - Exposes the `mullion` Hyprland dispatcher for keyboard shortcuts
// ============================================================================

#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/layout/supplementary/DragController.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/state/MonitorQuery.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/config/shared/complex/ComplexDataTypes.hpp>
#include <hyprland/src/event/EventBus.hpp>

#include "shared/layouts.hpp"
#include "shared/protocol.hpp"

#include <wayland-server.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

HANDLE g_pluginHandle = nullptr;

struct SelectedTarget {
    mullion::SlotFrac slot;
    int               layoutIdx = -1; // >= 0 when part of a multi-pane template
    int               slotIdx   = -1;
};

struct SavedGeom {
    CBox originalBox;
    bool snapped = false;
};

struct WorkspaceDropZone {
    int           wsId = 0;
    std::string   label;
    mullion::Rect rect; // monitor-local logical pixels
};

struct OverlayState {
    std::string monitor;
    bool        previewVisible = false;
    int         previewX = 0, previewY = 0, previewW = 0, previewH = 0;
    bool        barVisible = false;
    int         barX = 0, barY = 0, barW = 0, barH = 0;
    int         hoveredLayout = -1;
    int         hoveredSlot   = -1;
    bool        wsDropVisible = false;
    int         wsDropX = 0, wsDropY = 0, wsDropW = 0, wsDropH = 0;
    std::string wsDropLabel;

    bool operator==(const OverlayState&) const = default;
};

std::string windowAddressHex(const Desktop::View::CWindow* win) {
    return std::format("{:x}", reinterpret_cast<uintptr_t>(win));
}

uint32_t windowToplevelHandle(const Desktop::View::CWindow* win) {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(win));
}

std::string normalizeHex(std::string s) {
    if (s.rfind("0x", 0) == 0 || s.rfind("0X", 0) == 0)
        s = s.substr(2);
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool isInternalMonitorName(const std::string& name) {
    return name.rfind("eDP", 0) == 0
        || name.rfind("LVDS", 0) == 0
        || name.rfind("DSI", 0) == 0;
}

std::optional<SelectedTarget> namedZoneTarget(const std::string& arg) {
    const auto& layouts = mullion::snapLayouts();
    if (arg == "left")         return SelectedTarget{layouts[0].slots[0], 0, 0};
    if (arg == "right")        return SelectedTarget{layouts[0].slots[1], 0, 1};
    if (arg == "top-left")     return SelectedTarget{layouts[4].slots[0], 4, 0};
    if (arg == "top-right")    return SelectedTarget{layouts[4].slots[1], 4, 1};
    if (arg == "bottom-left")  return SelectedTarget{layouts[4].slots[2], 4, 2};
    if (arg == "bottom-right") return SelectedTarget{layouts[4].slots[3], 4, 3};
    if (arg == "maximize" || arg == "up" || arg == "full")
        return SelectedTarget{mullion::SlotFrac{0.0, 0.0, 1.0, 1.0}, -1, -1};
    return std::nullopt;
}

// ============================================================================
// CMullionManager — owns Hyprland drag listeners, snap state, and overlay IPC
// ============================================================================
class CMullionManager {
  public:
    CMullionManager() : m_gapsIn("general:gaps_in"), m_gapsOut("general:gaps_out") {
        if (g_layoutManager && g_layoutManager->dragController()) {
            m_dragMotionListener = g_layoutManager->dragController()->m_events.motion.listen([this]() { onDragMotion(); });
            m_dragEndListener    = g_layoutManager->dragController()->m_events.ended.listen([this]() { onDragEnd(); });
        }

        if (Event::bus()) {
            m_windowDestroyListener = Event::bus()->m_events.window.destroy.listen([this](PHLWINDOWREF winRef) {
                if (auto w = winRef.lock())
                    m_savedGeoms.erase(w.get());
                pruneExpiredWindows();
            });
            m_monitorPreAddedListener = Event::bus()->m_events.monitor.preAdded.listen([this](PHLMONITOR mon) {
                onMonitorPreAdded(mon);
            });
            m_monitorAddedListener = Event::bus()->m_events.monitor.added.listen([this](PHLMONITOR mon) {
                onMonitorAdded(mon);
            });
            m_monitorRemovedListener = Event::bus()->m_events.monitor.removed.listen([this](PHLMONITOR mon) {
                onMonitorRemoved(mon);
            });
        }
    }

    ~CMullionManager() {
        cancelTimers();
        m_pendingAction.reset();
        sendOverlay(OverlayState{});
        sendRawLine("{\"type\":\"assist_clear\"}\n");
        closeSocket();
    }

    // ------------------------------------------------------------------------
    // Keyboard dispatcher: `hyprctl dispatch mullion <zone|restore|layout L S>`
    // ------------------------------------------------------------------------
    SDispatchResult handleDispatch(const std::string& arg) {
        auto win = Desktop::focusState() ? Desktop::focusState()->window() : nullptr;
        if (!win || !win->mapped())
            return SDispatchResult{.success = false, .error = "mullion requires a focused window"};

        auto target = win->layoutTarget();
        if (!target)
            return SDispatchResult{.success = false, .error = "window has no layout target"};

        if (arg == "restore" || arg == "down") {
            auto it = m_savedGeoms.find(win.get());
            if (it == m_savedGeoms.end() || !it->second.snapped)
                return SDispatchResult{.success = true, .error = ""};

            CBox restored      = it->second.originalBox;
            it->second.snapped = false;
            sendRawLine("{\"type\":\"assist_clear\"}\n");
            if (target->floating())
                g_layoutManager->setTargetGeom(restored, target);
            return SDispatchResult{.success = true, .error = ""};
        }

        std::optional<SelectedTarget> selOpt = namedZoneTarget(arg);
        if (!selOpt && arg.rfind("layout ", 0) == 0) {
            std::istringstream iss(arg.substr(7));
            int                layoutIdx = -1, slotIdx = -1;
            if (iss >> layoutIdx >> slotIdx) {
                const auto& layouts = mullion::snapLayouts();
                if (layoutIdx >= 0 && layoutIdx < static_cast<int>(layouts.size())) {
                    const auto& slots = layouts[layoutIdx].slots;
                    if (slotIdx >= 0 && slotIdx < static_cast<int>(slots.size()))
                        selOpt = SelectedTarget{slots[slotIdx], layoutIdx, slotIdx};
                }
            }
        }

        if (!selOpt)
            return SDispatchResult{.success = false, .error = "unknown mullion target: " + arg};

        auto mon = win->m_monitor.lock();
        if (!mon && Desktop::focusState())
            mon = Desktop::focusState()->monitor();
        if (!mon)
            return SDispatchResult{.success = false, .error = "no active monitor"};

        // Auto-float tiled windows so keyboard snap works on every workspace.
        if (!target->floating())
            g_layoutManager->changeFloatingMode(target);
        if (!target->floating())
            return SDispatchResult{.success = false, .error = "could not float focused window"};

        auto& saved = m_savedGeoms[win.get()];
        if (!saved.snapped)
            saved.originalBox = win->geometricBox(Desktop::View::IGeometric::GEOMETRIC_GOAL);

        const mullion::Rect slotRect = computeSlotRect(mon, selOpt->slot);
        applySnapToTarget(win, target, slotRect);
        saved.snapped = true;

        if (selOpt->layoutIdx >= 0)
            sendAssistForRemainingPanes(mon, win, selOpt->layoutIdx, selOpt->slotIdx);
        else
            sendRawLine("{\"type\":\"assist_clear\"}\n");

        return SDispatchResult{.success = true, .error = ""};
    }

  private:
    // ------------------------------------------------------------------------
    // Workarea & layout coordinate helpers (logical pixels per monitor)
    // ------------------------------------------------------------------------
    mullion::Rect monitorWorkarea(const PHLMONITOR& mon) const {
        const CBox full{mon->m_position, mon->m_size};
        const CBox work = mon->m_reservedArea.apply(full);
        return mullion::Rect{work.x, work.y, work.w, work.h};
    }

    mullion::Rect computeSlotRect(const PHLMONITOR& mon, const mullion::SlotFrac& slot) const {
        const mullion::Rect work = monitorWorkarea(mon);

        const auto* gapsOut = static_cast<const Config::CCssGapData*>(m_gapsOut.ptr());
        const auto* gapsIn  = static_cast<const Config::CCssGapData*>(m_gapsIn.ptr());

        const double gTop    = gapsOut ? static_cast<double>(gapsOut->m_top) : 10.0;
        const double gRight  = gapsOut ? static_cast<double>(gapsOut->m_right) : 10.0;
        const double gBottom = gapsOut ? static_cast<double>(gapsOut->m_bottom) : 10.0;
        const double gLeft   = gapsOut ? static_cast<double>(gapsOut->m_left) : 10.0;
        const double gIn     = gapsIn  ? static_cast<double>(gapsIn->m_left) : 6.0;

        return mullion::computeSlotRect(work, slot, gTop, gRight, gBottom, gLeft, gIn);
    }

    // Refresh bar-published workspace pill drop zones (TSV per monitor).
    void refreshWorkspaceZones() {
        m_wsZones.clear();
        const std::string dir = mullion::workspaceZonesDir();
        if (dir.empty())
            return;

        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec))
            return;

        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec) || entry.path().extension() != ".tsv")
                continue;
            const std::string monName = entry.path().stem().string();
            if (monName.empty())
                continue;

            std::ifstream f(entry.path());
            if (!f.is_open())
                continue;

            std::vector<WorkspaceDropZone> zones;
            std::string                    line;
            while (std::getline(f, line)) {
                if (line.empty())
                    continue;
                std::istringstream iss(line);
                WorkspaceDropZone  z;
                std::string        wsStr, xStr, yStr, wStr, hStr;
                if (!std::getline(iss, wsStr, '\t')
                    || !std::getline(iss, z.label, '\t')
                    || !std::getline(iss, xStr, '\t')
                    || !std::getline(iss, yStr, '\t')
                    || !std::getline(iss, wStr, '\t')
                    || !std::getline(iss, hStr, '\t'))
                    continue;
                try {
                    z.wsId   = std::stoi(wsStr);
                    z.rect.x = std::stod(xStr);
                    z.rect.y = std::stod(yStr);
                    z.rect.w = std::stod(wStr);
                    z.rect.h = std::stod(hStr);
                } catch (...) {
                    continue;
                }
                if (z.wsId > 0 && z.rect.w > 2.0 && z.rect.h > 2.0)
                    zones.push_back(std::move(z));
            }
            if (!zones.empty())
                m_wsZones[monName] = std::move(zones);
        }
    }

    std::optional<WorkspaceDropZone> detectWorkspaceDropZone(const PHLMONITOR& mon, const Vector2D& cursor) const {
        if (!mon)
            return std::nullopt;
        auto it = m_wsZones.find(mon->m_name);
        if (it == m_wsZones.end())
            return std::nullopt;

        const double lx = cursor.x - mon->m_position.x;
        const double ly = cursor.y - mon->m_position.y;
        constexpr double kPadY = 4.0;

        for (const auto& z : it->second) {
            if (lx >= z.rect.x && lx <= (z.rect.x + z.rect.w)
                && ly >= (z.rect.y - kPadY) && ly <= (z.rect.y + z.rect.h + kPadY)) {
                return z;
            }
        }
        return std::nullopt;
    }

    bool hasNeighborOnEdge(const PHLMONITOR& mon, bool leftEdge, double cursorY) const {
        if (!mon || !State::monitorState())
            return false;
        const double     edgeX    = leftEdge ? mon->m_position.x : (mon->m_position.x + mon->m_size.x);
        constexpr double kSeamTol = 4.0;
        for (const auto& other : State::monitorState()->monitors()) {
            if (!other || other == mon || !other->m_enabled || other->isMirror())
                continue;
            if (cursorY < other->m_position.y - kSeamTol || cursorY > other->m_position.y + other->m_size.y + kSeamTol)
                continue;
            const double otherEdge = leftEdge ? (other->m_position.x + other->m_size.x) : other->m_position.x;
            if (std::abs(otherEdge - edgeX) <= kSeamTol)
                return true;
        }
        return false;
    }

    bool hasNeighborAbove(const PHLMONITOR& mon, double refX) const {
        if (!mon || !State::monitorState())
            return false;
        const double     topY     = mon->m_position.y;
        constexpr double kSeamTol = 4.0;
        for (const auto& other : State::monitorState()->monitors()) {
            if (!other || other == mon || !other->m_enabled || other->isMirror())
                continue;
            if (refX < other->m_position.x - kSeamTol || refX > other->m_position.x + other->m_size.x + kSeamTol)
                continue;
            const double otherBottom = other->m_position.y + other->m_size.y;
            if (std::abs(otherBottom - topY) <= kSeamTol)
                return true;
        }
        return false;
    }

    void cancelSeamDwell() {
        if (m_seamDwellTimer)
            wl_event_source_timer_update(m_seamDwellTimer, 0);
        m_seamDwellPending   = false;
        m_seamDwellActivated = false;
        m_seamDwellMon.reset();
    }

    void armSeamDwellTimer(int delayMs) {
        if (!g_pCompositor || !g_pCompositor->m_wlEventLoop)
            return;
        if (!m_seamDwellTimer) {
            m_seamDwellTimer = wl_event_loop_add_timer(
                g_pCompositor->m_wlEventLoop,
                [](void* data) -> int {
                    if (auto* self = static_cast<CMullionManager*>(data))
                        self->onSeamDwellFired();
                    return 0;
                },
                this
            );
        }
        if (m_seamDwellTimer)
            wl_event_source_timer_update(m_seamDwellTimer, delayMs);
    }

    void onSeamDwellFired() {
        if (!m_dragActive || !m_seamDwellPending)
            return;
        m_seamDwellPending   = false;
        m_seamDwellActivated = true;
        onDragMotion();
    }

    // Edge & corner zone hit-testing (instant on outer edges; ~180ms dwell gate
    // on shared multi-monitor seams so dragging across screens never stalls).
    std::optional<SelectedTarget> detectEdgeCornerTarget(const PHLMONITOR& mon, const Vector2D& cursor) {
        const mullion::Rect work = monitorWorkarea(mon);
        const mullion::Rect monR{mon->m_position.x, mon->m_position.y, mon->m_size.x, mon->m_size.y};

        const bool leftShared  = hasNeighborOnEdge(mon, true, cursor.y);
        const bool rightShared = hasNeighborOnEdge(mon, false, cursor.y);

        constexpr double kSharedSeamPx = 8.0;
        const double     leftThresh    = leftShared ? kSharedSeamPx : mullion::EDGE_THRESHOLD_PX;
        const double     rightThresh   = rightShared ? kSharedSeamPx : mullion::EDGE_THRESHOLD_PX;

        const bool nearLeft    = cursor.x <= monR.x + leftThresh;
        const bool nearRight   = cursor.x >= monR.x + monR.w - rightThresh;
        const bool inTopCorner = cursor.y <= work.y + mullion::CORNER_THRESHOLD_PX;
        const bool inBotCorner = cursor.y >= work.y + work.h - mullion::CORNER_THRESHOLD_PX;

        const auto& layouts = mullion::snapLayouts();

        if (nearLeft || nearRight) {
            const bool isLeft   = nearLeft;
            const bool isShared = isLeft ? leftShared : rightShared;

            SelectedTarget target;
            if (isLeft) {
                if (inTopCorner)      target = SelectedTarget{layouts[4].slots[0], 4, 0};
                else if (inBotCorner) target = SelectedTarget{layouts[4].slots[2], 4, 2};
                else                  target = SelectedTarget{layouts[0].slots[0], 0, 0};
            } else {
                if (inTopCorner)      target = SelectedTarget{layouts[4].slots[1], 4, 1};
                else if (inBotCorner) target = SelectedTarget{layouts[4].slots[3], 4, 3};
                else                  target = SelectedTarget{layouts[0].slots[1], 0, 1};
            }

            if (!isShared) {
                cancelSeamDwell();
                return target;
            }

            // Shared monitor seam: require a brief pause (~180ms) before snapping so
            // normal cross-monitor drags pass smoothly with zero flash or hitch.
            const bool sameSeam = (m_seamDwellMon.lock() == mon && m_seamDwellLeft == isLeft);
            if (sameSeam && m_seamDwellActivated)
                return target;

            if (!sameSeam || !m_seamDwellPending) {
                m_seamDwellMon       = mon;
                m_seamDwellLeft      = isLeft;
                m_seamDwellPending   = true;
                m_seamDwellActivated = false;
                armSeamDwellTimer(180);
            }
            return std::nullopt;
        }

        cancelSeamDwell();

        if (cursor.y <= work.y + mullion::EDGE_THRESHOLD_PX) {
            if (cursor.x <= monR.x + mullion::CORNER_THRESHOLD_PX)
                return SelectedTarget{layouts[4].slots[0], 4, 0};
            if (cursor.x >= monR.x + monR.w - mullion::CORNER_THRESHOLD_PX)
                return SelectedTarget{layouts[4].slots[1], 4, 1};
        }

        return std::nullopt;
    }

    void applySnapToTarget(const PHLWINDOW& win, const SP<Layout::ITarget>& target, const mullion::Rect& visualSlot) const {
        if (Fullscreen::controller()
            && (Fullscreen::controller()->isFullscreen(win, Fullscreen::FSMODE_MAXIMIZED)
                || Fullscreen::controller()->isFullscreen(win, Fullscreen::FSMODE_FULLSCREEN))) {
            Fullscreen::controller()->setFullscreenMode(win, Fullscreen::FSMODE_NONE, Fullscreen::FSMODE_NONE);
        }

        const auto extents = win->getFullWindowReservedArea();
        CBox       clientBox{
            std::round(visualSlot.x + extents.topLeft.x),
            std::round(visualSlot.y + extents.topLeft.y),
            std::max(100.0, std::round(visualSlot.w - extents.topLeft.x - extents.bottomRight.x)),
            std::max(80.0, std::round(visualSlot.h - extents.topLeft.y - extents.bottomRight.y)),
        };
        g_layoutManager->setTargetGeom(clientBox, target);
    }

    // ------------------------------------------------------------------------
    // Snap Assist: send remaining panes + sorted candidate windows to overlay
    // ------------------------------------------------------------------------
    struct AssistCandidate {
        std::string addr;
        uint32_t    handle = 0;
        std::string title;
        std::string appClass;
        std::string wsName;
        int64_t     wsId        = -1;
        bool        isCurrentWs = false;
        bool        minimized   = false;
        int         priority    = 1;
    };

    std::vector<AssistCandidate> collectAssistCandidates(const PHLMONITOR& mon, const PHLWINDOW& placedWin) const {
        std::vector<AssistCandidate> out;
        if (!Desktop::windowState())
            return out;

        const auto activeWs = mon->m_activeWorkspace;

        for (const auto& w : Desktop::windowState()->windows()) {
            if (!w || !w->mapped() || w == placedWin)
                continue;

            const auto        ws        = w->m_workspace;
            const std::string addrName  = ws ? ws->addressableName() : "";
            const std::string dispName  = ws ? ws->displayName() : "";
            const bool        minimized = addrName.rfind("special:minimized", 0) == 0;
            const bool        isSpecial = ws && std::holds_alternative<Workspace::SWorkspaceSpecialID>(ws->id()) && !minimized;
            if (isSpecial)
                continue;

            const auto        numId       = ws ? ws->numberedID() : std::nullopt;
            const int64_t     wsId        = numId ? static_cast<int64_t>(*numId) : -1;
            const bool        isCurrentWs = !minimized && ws && activeWs && (ws == activeWs);
            const std::string appId       = w->metadata().appID();
            const std::string title       = w->metadata().title();

            AssistCandidate c;
            c.addr        = windowAddressHex(w.get());
            c.handle      = windowToplevelHandle(w.get());
            c.title       = title.empty() ? (appId.empty() ? "Window" : appId) : title;
            c.appClass    = appId;
            c.wsName      = dispName.empty() ? addrName : dispName;
            c.wsId        = wsId;
            c.isCurrentWs = isCurrentWs;
            c.minimized   = minimized;
            c.priority    = isCurrentWs ? 0 : (minimized ? 2 : 1);
            out.push_back(std::move(c));
        }

        std::sort(out.begin(), out.end(), [](const AssistCandidate& a, const AssistCandidate& b) {
            if (a.priority != b.priority) return a.priority < b.priority;
            if (a.wsId != b.wsId) return a.wsId < b.wsId;
            return a.title < b.title;
        });

        return out;
    }

    void sendAssistForRemainingPanes(const PHLMONITOR& mon, const PHLWINDOW& placedWin, int layoutIdx, int filledSlotIdx) {
        const auto& layouts = mullion::snapLayouts();
        if (layoutIdx < 0 || layoutIdx >= static_cast<int>(layouts.size()))
            return;

        const auto& slots = layouts[layoutIdx].slots;
        if (slots.size() < 2)
            return;

        const auto candidates = collectAssistCandidates(mon, placedWin);
        if (candidates.empty()) {
            sendRawLine("{\"type\":\"assist_clear\"}\n");
            return;
        }

        std::string panesJson = "[";
        bool        first     = true;
        for (size_t i = 0; i < slots.size(); ++i) {
            if (static_cast<int>(i) == filledSlotIdx)
                continue;
            const mullion::Rect slotR = computeSlotRect(mon, slots[i]);
            if (!first)
                panesJson += ",";
            first = false;
            panesJson += std::format(
                "{{\"x\":{},\"y\":{},\"w\":{},\"h\":{},\"gx\":{},\"gy\":{},\"gw\":{},\"gh\":{}}}",
                static_cast<int>(std::round(slotR.x - mon->m_position.x)),
                static_cast<int>(std::round(slotR.y - mon->m_position.y)),
                static_cast<int>(std::round(slotR.w)),
                static_cast<int>(std::round(slotR.h)),
                static_cast<int>(std::round(slotR.x)),
                static_cast<int>(std::round(slotR.y)),
                static_cast<int>(std::round(slotR.w)),
                static_cast<int>(std::round(slotR.h))
            );
        }
        panesJson += "]";

        std::string candJson = "[";
        for (size_t i = 0; i < candidates.size(); ++i) {
            const auto& c = candidates[i];
            if (i > 0)
                candJson += ",";
            candJson += std::format(
                "{{\"addr\":\"{}\",\"handle\":{},\"title\":\"{}\",\"appClass\":\"{}\","
                "\"wsName\":\"{}\",\"wsId\":{},\"isCurrentWs\":{},\"minimized\":{}}}",
                mullion::jsonEscape(c.addr),
                c.handle,
                mullion::jsonEscape(c.title),
                mullion::jsonEscape(c.appClass),
                mullion::jsonEscape(c.wsName),
                c.wsId,
                c.isCurrentWs ? "true" : "false",
                c.minimized ? "true" : "false"
            );
        }
        candJson += "]";

        const std::string payload = std::format(
            "{{\"type\":\"assist\",\"monitor\":\"{}\",\"placed\":\"{}\",\"panes\":{},\"candidates\":{}}}\n",
            mullion::jsonEscape(mon->m_name),
            windowAddressHex(placedWin.get()),
            panesJson,
            candJson
        );
        sendRawLine(payload);
    }

    // Cleanly un-maximize, float, and transfer a window (including its layout
    // target and monitor ownership) onto `mon`'s active workspace.
    SP<Layout::ITarget> prepareWindowOnMonitor(const PHLWINDOW& win, const PHLMONITOR& mon) const {
        if (!win || !mon)
            return nullptr;

        if (Fullscreen::controller()
            && (Fullscreen::controller()->isFullscreen(win, Fullscreen::FSMODE_MAXIMIZED)
                || Fullscreen::controller()->isFullscreen(win, Fullscreen::FSMODE_FULLSCREEN))) {
            Fullscreen::controller()->setFullscreenMode(win, Fullscreen::FSMODE_NONE, Fullscreen::FSMODE_NONE);
        }

        if (!win->isFloating())
            (void)Config::Actions::floatWindow(Config::Actions::TOGGLE_ACTION_ENABLE, win);

        if (mon->m_activeWorkspace && (win->m_workspace != mon->m_activeWorkspace || win->m_monitor.lock() != mon)) {
            (void)Config::Actions::moveToWorkspace(mon->m_activeWorkspace, /*silent=*/true, win);
        }

        auto target = win->layoutTarget();
        if (!target)
            return nullptr;

        if (!target->floating())
            g_layoutManager->changeFloatingMode(target);
        if (!target->floating())
            return nullptr;

        if (win->m_monitor.lock() != mon) {
            win->m_monitor = mon;
            win->updateSurfaceScaleTransformDetails(true);
        }

        return target;
    }

    // Handle `PLACE <addr> <mon> <gx> <gy> <gw> <gh>` sent back by mullion-overlay.
    void handlePlaceCommand(const std::string& line) {
        std::istringstream iss(line);
        std::string        cmd, addrHex, monName;
        double             gx = 0, gy = 0, gw = 0, gh = 0;
        if (!(iss >> cmd >> addrHex >> monName >> gx >> gy >> gw >> gh))
            return;
        if (cmd != "PLACE" || gw < 50.0 || gh < 50.0)
            return;
        if (!Desktop::windowState())
            return;

        const std::string wanted = normalizeHex(addrHex);
        PHLWINDOW         win;
        for (const auto& candidate : Desktop::windowState()->windows()) {
            if (!candidate || !candidate->mapped())
                continue;
            if (windowAddressHex(candidate.get()) == wanted) {
                win = candidate;
                break;
            }
        }
        if (!win)
            return;

        PHLMONITOR mon;
        if (State::monitorState())
            mon = State::CMonitorQuery(*State::monitorState()).name(monName).run();
        if (!mon && Desktop::focusState())
            mon = Desktop::focusState()->monitor();
        if (!mon)
            mon = win->m_monitor.lock();
        if (!mon)
            return;

        auto& saved = m_savedGeoms[win.get()];
        if (!saved.snapped)
            saved.originalBox = win->geometricBox(Desktop::View::IGeometric::GEOMETRIC_GOAL);

        auto target = prepareWindowOnMonitor(win, mon);
        if (!target)
            return;

        applySnapToTarget(win, target, mullion::Rect{gx, gy, gw, gh});
        saved.snapped = true;

        if (Desktop::focusState())
            Desktop::focusState()->fullWindowFocus(win, Desktop::FOCUS_REASON_CLICK);
        Desktop::windowState()->raise(win);
    }

    // ------------------------------------------------------------------------
    // Drag tracking (motion + release)
    // ------------------------------------------------------------------------
    void onDragMotion() {
        if (!g_layoutManager || !g_layoutManager->dragController() || !g_pInputManager)
            return;

        const auto& dc = g_layoutManager->dragController();
        if (dc->mode() != MBIND_MOVE) {
            clearActiveDrag();
            return;
        }

        auto target = dc->target();
        if (!target || !target->floating()) {
            clearActiveDrag();
            return;
        }

        auto win = target->window();
        if (!win || !win->mapped()) {
            clearActiveDrag();
            return;
        }

        if (Fullscreen::controller() && Fullscreen::controller()->isFullscreen(win, Fullscreen::FSMODE_FULLSCREEN)) {
            clearActiveDrag();
            return;
        }

        const Vector2D cursor = g_pInputManager->getMouseCoordsInternal();

        if (!m_dragActive || m_dragWindow.lock() != win) {
            m_dragActive        = true;
            m_dragTarget        = target;
            m_dragWindow        = win;
            m_dragStartCursor   = cursor;
            m_dragStartBox      = win->geometricBox(Desktop::View::IGeometric::GEOMETRIC_GOAL);
            m_unsnappedThisDrag = false;
            m_barOpen           = false;
            m_activeSelection.reset();
            m_activeWorkspaceDrop.reset();
            m_activeMonitor.reset();
            refreshWorkspaceZones();

            sendRawLine("{\"type\":\"assist_clear\"}\n");

            const bool isMaximized = Fullscreen::controller()
                && Fullscreen::controller()->isFullscreen(win, Fullscreen::FSMODE_MAXIMIZED);

            auto it                 = m_savedGeoms.find(win.get());
            m_wasSnappedAtDragStart = isMaximized || (it != m_savedGeoms.end() && it->second.snapped);
            m_restoreSizeAfterDrag.reset();
        }

        // Pull-away un-snap: once the user drags a snapped/maximized window past
        // UNSNAP_DRAG_PX, mark it ready to restore its original floating size.
        if (m_wasSnappedAtDragStart && !m_unsnappedThisDrag) {
            const double dist = std::hypot(cursor.x - m_dragStartCursor.x, cursor.y - m_dragStartCursor.y);
            if (dist >= mullion::UNSNAP_DRAG_PX) {
                m_unsnappedThisDrag = true;
                if (Fullscreen::controller() && Fullscreen::controller()->isFullscreen(win, Fullscreen::FSMODE_MAXIMIZED))
                    Fullscreen::controller()->setFullscreenMode(win, Fullscreen::FSMODE_NONE, Fullscreen::FSMODE_NONE);

                auto it = m_savedGeoms.find(win.get());
                if (it != m_savedGeoms.end() && it->second.snapped) {
                    it->second.snapped     = false;
                    m_restoreSizeAfterDrag = Vector2D{it->second.originalBox.w, it->second.originalBox.h};
                }
            }
        }

        auto mon = State::monitorState() ? State::CMonitorQuery(*State::monitorState()).vec(cursor).run() : nullptr;
        if (!mon) {
            sendOverlay(OverlayState{});
            return;
        }

        // Switching monitors mid-drag closes any bar open on the previous monitor.
        if (auto prevMon = m_activeMonitor.lock(); prevMon && prevMon != mon)
            m_barOpen = false;
        m_activeMonitor = mon;

        const mullion::Rect work = monitorWorkarea(mon);
        const mullion::Rect bar  = mullion::barRectForWorkarea(work);

        OverlayState st;
        st.monitor = mon->m_name;

        // Top-bar workspace pill drop zone takes priority over edge/bar snapping.
        m_activeWorkspaceDrop = detectWorkspaceDropZone(mon, cursor);
        if (m_activeWorkspaceDrop) {
            cancelSeamDwell();
            m_barOpen = false;
            m_activeSelection.reset();

            const mullion::Rect fullR = computeSlotRect(mon, mullion::SlotFrac{0.0, 0.0, 1.0, 1.0});
            st.previewVisible         = true;
            st.previewX               = static_cast<int>(std::round(fullR.x - mon->m_position.x));
            st.previewY               = static_cast<int>(std::round(fullR.y - mon->m_position.y));
            st.previewW               = static_cast<int>(std::round(fullR.w));
            st.previewH               = static_cast<int>(std::round(fullR.h));

            st.wsDropVisible = true;
            st.wsDropX       = static_cast<int>(std::round(m_activeWorkspaceDrop->rect.x));
            st.wsDropY       = static_cast<int>(std::round(m_activeWorkspaceDrop->rect.y));
            st.wsDropW       = static_cast<int>(std::round(m_activeWorkspaceDrop->rect.w));
            st.wsDropH       = static_cast<int>(std::round(m_activeWorkspaceDrop->rect.h));
            st.wsDropLabel   = m_activeWorkspaceDrop->label.empty()
                                   ? std::to_string(m_activeWorkspaceDrop->wsId)
                                   : m_activeWorkspaceDrop->label;
            sendOverlay(st);
            return;
        }

        // Top-center trigger opens the 6-template Snap Layouts bar.
        const bool inTopCenterStrip =
            cursor.y <= (work.y + mullion::TOP_BAR_TRIGGER_PX)
            && cursor.x >= (bar.x - mullion::BAR_HYSTERESIS_X)
            && cursor.x <= (bar.x + bar.w + mullion::BAR_HYSTERESIS_X);

        if (inTopCenterStrip) {
            m_barOpen = true;
        } else if (m_barOpen) {
            const bool insideHysteresis =
                cursor.x >= (bar.x - mullion::BAR_HYSTERESIS_X)
                && cursor.x <= (bar.x + bar.w + mullion::BAR_HYSTERESIS_X)
                && cursor.y <= (bar.y + bar.h + mullion::BAR_HYSTERESIS_BOTTOM);
            if (!insideHysteresis)
                m_barOpen = false;
        }

        if (m_barOpen) {
            cancelSeamDwell();
            st.barVisible = true;
            st.barX       = static_cast<int>(std::round(bar.x - mon->m_position.x));
            st.barY       = static_cast<int>(std::round(bar.y - mon->m_position.y));
            st.barW       = static_cast<int>(std::round(bar.w));
            st.barH       = static_cast<int>(std::round(bar.h));

            const mullion::BarHit hit = mullion::hitTestBar(bar, cursor.x, cursor.y);
            if (hit.layoutIdx >= 0 && hit.slotIdx >= 0) {
                st.hoveredLayout = hit.layoutIdx;
                st.hoveredSlot   = hit.slotIdx;

                const auto&        slot     = mullion::snapLayouts()[hit.layoutIdx].slots[hit.slotIdx];
                const mullion::Rect slotR   = computeSlotRect(mon, slot);
                st.previewVisible           = true;
                st.previewX                 = static_cast<int>(std::round(slotR.x - mon->m_position.x));
                st.previewY                 = static_cast<int>(std::round(slotR.y - mon->m_position.y));
                st.previewW                 = static_cast<int>(std::round(slotR.w));
                st.previewH                 = static_cast<int>(std::round(slotR.h));
                m_activeSelection           = SelectedTarget{slot, hit.layoutIdx, hit.slotIdx};
            } else if (cursor.y <= work.y + mullion::TOP_MAXIMIZE_EDGE_PX) {
                // Ramming the cursor straight against the very top pixel maximizes.
                const mullion::SlotFrac fullSlot{0.0, 0.0, 1.0, 1.0};
                const mullion::Rect     slotR = computeSlotRect(mon, fullSlot);
                st.previewVisible             = true;
                st.previewX                   = static_cast<int>(std::round(slotR.x - mon->m_position.x));
                st.previewY                   = static_cast<int>(std::round(slotR.y - mon->m_position.y));
                st.previewW                   = static_cast<int>(std::round(slotR.w));
                st.previewH                   = static_cast<int>(std::round(slotR.h));
                m_activeSelection             = SelectedTarget{fullSlot, -1, -1};
            } else {
                m_activeSelection.reset();
            }
        } else {
            m_activeSelection = detectEdgeCornerTarget(mon, cursor);
            if (m_activeSelection) {
                const mullion::Rect slotR = computeSlotRect(mon, m_activeSelection->slot);
                st.previewVisible         = true;
                st.previewX               = static_cast<int>(std::round(slotR.x - mon->m_position.x));
                st.previewY               = static_cast<int>(std::round(slotR.y - mon->m_position.y));
                st.previewW               = static_cast<int>(std::round(slotR.w));
                st.previewH               = static_cast<int>(std::round(slotR.h));
            }
        }

        sendOverlay(st);
    }

    void onDragEnd() {
        if (!m_dragActive)
            return;

        auto     winRef      = m_dragWindow;
        auto     targetRef   = m_dragTarget;
        auto     monRef      = m_activeMonitor;
        auto     selOpt      = m_activeSelection;
        auto     wsDropOpt   = m_activeWorkspaceDrop;
        auto     restoreSize = m_restoreSizeAfterDrag;
        CBox     startBox    = m_dragStartBox;
        bool     wasSnapped  = m_wasSnappedAtDragStart;
        Vector2D releasePos  = g_pInputManager ? g_pInputManager->getMouseCoordsInternal() : Vector2D{};

        clearActiveDrag();

        // Defer geometry mutation to the next compositor tick so Hyprland's own
        // drag-end cleanup completes first (and doesn't overwrite our snap box).
        if (!g_pEventLoopManager)
            return;

        m_pendingAction = g_pEventLoopManager->doLaterLock([this, winRef, targetRef, monRef, selOpt, wsDropOpt, restoreSize, startBox, wasSnapped, releasePos]() {
            auto win = winRef.lock();
            if (!win || !win->mapped())
                return;

            auto target = targetRef.lock();
            if (!target)
                target = win->layoutTarget();
            if (!target)
                return;

            auto mon = monRef.lock();
            if (!mon)
                mon = win->m_monitor.lock();
            if (!mon)
                return;

            if (wsDropOpt) {
                auto& saved = m_savedGeoms[win.get()];
                if (!wasSnapped && !saved.snapped)
                    saved.originalBox = startBox;

                if (Fullscreen::controller()
                    && (Fullscreen::controller()->isFullscreen(win, Fullscreen::FSMODE_MAXIMIZED)
                        || Fullscreen::controller()->isFullscreen(win, Fullscreen::FSMODE_FULLSCREEN))) {
                    Fullscreen::controller()->setFullscreenMode(win, Fullscreen::FSMODE_NONE, Fullscreen::FSMODE_NONE);
                }

                if (!win->isFloating())
                    (void)Config::Actions::floatWindow(Config::Actions::TOGGLE_ACTION_ENABLE, win);

                (void)Config::Actions::moveToWorkspace(std::to_string(wsDropOpt->wsId), /*silent=*/false, win);

                auto placedTarget = win->layoutTarget();
                if (!placedTarget)
                    return;
                if (!placedTarget->floating())
                    g_layoutManager->changeFloatingMode(placedTarget);
                if (!placedTarget->floating())
                    return;

                // Ensure the workspace & window sit on the monitor whose pill was dropped on,
                // and make that workspace active on that monitor so the window pops up right there.
                if (win->m_workspace && win->m_workspace->m_monitor.lock() != mon) {
                    (void)Config::Actions::moveToMonitor(win->m_workspace, mon);
                }
                if (win->m_workspace && mon->m_activeWorkspace != win->m_workspace) {
                    (void)Config::Actions::changeWorkspace(win->m_workspace);
                }
                if (win->m_monitor.lock() != mon) {
                    win->m_monitor = mon;
                    win->updateSurfaceScaleTransformDetails(true);
                }

                const mullion::Rect fullR = computeSlotRect(mon, mullion::SlotFrac{0.0, 0.0, 1.0, 1.0});
                applySnapToTarget(win, placedTarget, fullR);
                saved.snapped = true;

                if (Desktop::focusState())
                    Desktop::focusState()->fullWindowFocus(win, Desktop::FOCUS_REASON_CLICK);
                if (Desktop::windowState())
                    Desktop::windowState()->raise(win);
                sendRawLine("{\"type\":\"assist_clear\"}\n");
                return;
            }

            if (selOpt) {
                auto& saved = m_savedGeoms[win.get()];
                if (!wasSnapped && !saved.snapped)
                    saved.originalBox = startBox;

                auto placedTarget = prepareWindowOnMonitor(win, mon);
                if (!placedTarget)
                    return;

                const mullion::Rect slotR = computeSlotRect(mon, selOpt->slot);
                applySnapToTarget(win, placedTarget, slotR);
                saved.snapped = true;

                if (selOpt->layoutIdx >= 0)
                    sendAssistForRemainingPanes(mon, win, selOpt->layoutIdx, selOpt->slotIdx);
                return;
            }

            if (restoreSize && target->floating()) {
                const mullion::Rect work    = monitorWorkarea(mon);
                const auto          extents = win->getFullWindowReservedArea();
                const double        maxW    = std::max(100.0, work.w - extents.topLeft.x - extents.bottomRight.x);
                const double        maxH    = std::max(80.0, work.h - extents.topLeft.y - extents.bottomRight.y);
                const double        newW    = std::clamp(std::round(restoreSize->x), 100.0, std::round(maxW));
                const double        newH    = std::clamp(std::round(restoreSize->y), 80.0, std::round(maxH));
                const double        minX    = std::round(work.x + extents.topLeft.x);
                const double        minY    = std::round(work.y + extents.topLeft.y);
                const double        maxX    = std::max(minX, std::round(work.x + work.w - extents.bottomRight.x - newW));
                const double        maxY    = std::max(minY, std::round(work.y + work.h - extents.bottomRight.y - newH));
                const double        rawX    = std::round(releasePos.x - newW * 0.5);
                const double        rawY    = extents.topLeft.y > 4.0
                                                  ? std::round(releasePos.y + extents.topLeft.y * 0.5)
                                                  : std::round(releasePos.y - 18.0);
                const double        newX    = std::clamp(rawX, minX, maxX);
                const double        newY    = std::clamp(rawY, minY, maxY);
                g_layoutManager->setTargetGeom(CBox{newX, newY, newW, newH}, target);
                return;
            }

            // Keep floating window titlebars (e.g. hyprbars) below any top bar or
            // top screen edge so they can never get trapped behind the panel.
            if (target->floating()
                && !(Fullscreen::controller()
                     && (Fullscreen::controller()->isFullscreen(win, Fullscreen::FSMODE_MAXIMIZED)
                         || Fullscreen::controller()->isFullscreen(win, Fullscreen::FSMODE_FULLSCREEN)))) {
                auto dropMon = win->m_monitor.lock();
                if (!dropMon)
                    dropMon = mon;
                if (dropMon) {
                    const mullion::Rect work      = monitorWorkarea(dropMon);
                    const auto          extents   = win->getFullWindowReservedArea();
                    const CBox          box       = win->geometricBox(Desktop::View::IGeometric::GEOMETRIC_GOAL);
                    const bool          hasTopBar = work.y > dropMon->m_position.y + 0.5;
                    const double        centerX   = box.x + box.w * 0.5;
                    if (hasTopBar || !hasNeighborAbove(dropMon, centerX)) {
                        const double minY = std::round(work.y + extents.topLeft.y);
                        if (box.y < minY) {
                            g_layoutManager->setTargetGeom(CBox{box.x, minY, box.w, box.h}, target);
                        }
                    }
                }
            }
        });
    }

    void clearActiveDrag() {
        cancelSeamDwell();
        m_dragActive            = false;
        m_barOpen               = false;
        m_wasSnappedAtDragStart = false;
        m_unsnappedThisDrag     = false;
        m_dragTarget.reset();
        m_dragWindow.reset();
        m_activeMonitor.reset();
        m_activeSelection.reset();
        m_activeWorkspaceDrop.reset();
        m_restoreSizeAfterDrag.reset();
        sendOverlay(OverlayState{});
    }

    // ------------------------------------------------------------------------
    // Primary / Dominant Display Guard across 1..N external monitor hotplugs
    // ------------------------------------------------------------------------
    PHLMONITOR findPrimaryMonitor() const {
        if (!State::monitorState())
            return nullptr;

        PHLMONITOR fallback;
        for (const auto& m : State::monitorState()->monitors()) {
            if (!m || !m->m_enabled || m->isMirror())
                continue;
            if (isInternalMonitorName(m->m_name))
                return m;
            if (!fallback || m->m_id < fallback->m_id)
                fallback = m;
        }
        return fallback;
    }

    void fitFloatingWindowToMonitor(const PHLWINDOW& win, const PHLMONITOR& mon) const {
        if (!win || !mon || !win->mapped())
            return;
        auto target = win->layoutTarget();
        if (!target || !target->floating())
            return;

        const mullion::Rect work    = monitorWorkarea(mon);
        const auto          extents = win->getFullWindowReservedArea();
        const double        maxW    = std::max(100.0, work.w - extents.topLeft.x - extents.bottomRight.x);
        const double        maxH    = std::max(80.0, work.h - extents.topLeft.y - extents.bottomRight.y);

        CBox box = win->geometricBox(Desktop::View::IGeometric::GEOMETRIC_GOAL);
        const bool oversized = (box.w > maxW + 2.0) || (box.h > maxH + 2.0);
        const bool outside   = (box.x < work.x + extents.topLeft.x - 2.0)
                            || (box.y < work.y + extents.topLeft.y - 2.0)
                            || (box.x + box.w > work.x + work.w - extents.bottomRight.x + 2.0)
                            || (box.y + box.h > work.y + work.h - extents.bottomRight.y + 2.0);
        if (!oversized && !outside)
            return;

        const double newW = std::clamp(std::round(box.w), 100.0, std::round(maxW));
        const double newH = std::clamp(std::round(box.h), 80.0, std::round(maxH));
        const double minX = std::round(work.x + extents.topLeft.x);
        const double minY = std::round(work.y + extents.topLeft.y);
        const double maxX = std::max(minX, std::round(work.x + work.w - extents.bottomRight.x - newW));
        const double maxY = std::max(minY, std::round(work.y + work.h - extents.bottomRight.y - newH));
        const double newX = std::clamp(std::round(box.x), minX, maxX);
        const double newY = std::clamp(std::round(box.y), minY, maxY);

        g_layoutManager->setTargetGeom(CBox{newX, newY, newW, newH}, target);
    }

    void cancelTimers() {
        if (m_hotplugTimer) {
            wl_event_source_remove(m_hotplugTimer);
            m_hotplugTimer = nullptr;
        }
        if (m_unplugTimer) {
            wl_event_source_remove(m_unplugTimer);
            m_unplugTimer = nullptr;
        }
        if (m_seamDwellTimer) {
            wl_event_source_remove(m_seamDwellTimer);
            m_seamDwellTimer = nullptr;
        }
    }

    void armHotplugTimer(int delayMs) {
        if (!g_pCompositor || !g_pCompositor->m_wlEventLoop)
            return;
        if (!m_hotplugTimer) {
            m_hotplugTimer = wl_event_loop_add_timer(
                g_pCompositor->m_wlEventLoop,
                [](void* data) -> int {
                    if (auto* self = static_cast<CMullionManager*>(data))
                        self->onHotplugSettled();
                    return 0;
                },
                this
            );
        }
        if (m_hotplugTimer)
            wl_event_source_timer_update(m_hotplugTimer, delayMs);
    }

    void armUnplugTimer(int delayMs) {
        if (!g_pCompositor || !g_pCompositor->m_wlEventLoop)
            return;
        if (!m_unplugTimer) {
            m_unplugTimer = wl_event_loop_add_timer(
                g_pCompositor->m_wlEventLoop,
                [](void* data) -> int {
                    if (auto* self = static_cast<CMullionManager*>(data))
                        self->onUnplugSettled();
                    return 0;
                },
                this
            );
        }
        if (m_unplugTimer)
            wl_event_source_timer_update(m_unplugTimer, delayMs);
    }

    void snapshotPrimaryBeforeHotplug(const PHLMONITOR& primaryMon) {
        if (m_hotplugBurstActive || !primaryMon)
            return;
        m_hotplugBurstActive = true;
        m_preHotplugWindows.clear();
        m_preHotplugFocusedWin.reset();
        m_primaryWasFocused = false;

        if (Desktop::focusState()) {
            if (auto fMon = Desktop::focusState()->monitor(); fMon == primaryMon)
                m_primaryWasFocused = true;
            if (auto fWin = Desktop::focusState()->window(); fWin && fWin->m_monitor.lock() == primaryMon)
                m_preHotplugFocusedWin = fWin;
        }

        if (Desktop::windowState()) {
            for (const auto& w : Desktop::windowState()->windows()) {
                if (!w || !w->mapped())
                    continue;
                if (w->m_monitor.lock() == primaryMon)
                    m_preHotplugWindows.push_back(w);
            }
        }
    }

    void onMonitorPreAdded(const PHLMONITOR& mon) {
        if (!mon || isInternalMonitorName(mon->m_name))
            return;
        auto primaryMon = findPrimaryMonitor();
        if (!primaryMon || primaryMon == mon)
            return;

        snapshotPrimaryBeforeHotplug(primaryMon);
        m_newlyAddedMonitors.insert(mon->m_name);
        armHotplugTimer(350);
    }

    void onMonitorAdded(const PHLMONITOR& mon) {
        if (!mon || isInternalMonitorName(mon->m_name))
            return;
        auto primaryMon = findPrimaryMonitor();
        if (!primaryMon || primaryMon == mon)
            return;

        snapshotPrimaryBeforeHotplug(primaryMon);
        m_newlyAddedMonitors.insert(mon->m_name);
        armHotplugTimer(350);
    }

    void onHotplugSettled() {
        auto primaryMon = findPrimaryMonitor();
        if (primaryMon && primaryMon->m_enabled && !primaryMon->isMirror() && primaryMon->m_activeWorkspace) {
            // Pull back any window that was on the primary display before the hub/monitors
            // connected and got yanked onto a newly added display by hotplug reconciliation.
            for (const auto& wRef : m_preHotplugWindows) {
                auto win = wRef.lock();
                if (!win || !win->mapped())
                    continue;
                auto curMon = win->m_monitor.lock();
                if (!curMon || curMon == primaryMon)
                    continue;
                if (m_newlyAddedMonitors.find(curMon->m_name) == m_newlyAddedMonitors.end())
                    continue;

                (void)Config::Actions::moveToWorkspace(primaryMon->m_activeWorkspace, /*silent=*/true, win);
                if (win->m_monitor.lock() != primaryMon) {
                    win->m_monitor = primaryMon;
                    win->updateSurfaceScaleTransformDetails(true);
                }
                fitFloatingWindowToMonitor(win, primaryMon);
            }

            // Keep focus on the dominant primary display if a newly added monitor stole focus
            // or if the primary display was dominant prior to hotplug.
            auto curFocusMon = Desktop::focusState() ? Desktop::focusState()->monitor() : nullptr;
            const bool stolenByNew = !curFocusMon || (m_newlyAddedMonitors.find(curFocusMon->m_name) != m_newlyAddedMonitors.end());
            if (stolenByNew || m_primaryWasFocused) {
                (void)Config::Actions::focusMonitor(primaryMon);
                if (auto fWin = m_preHotplugFocusedWin.lock(); fWin && fWin->mapped() && fWin->m_monitor.lock() == primaryMon) {
                    if (Desktop::focusState())
                        Desktop::focusState()->fullWindowFocus(fWin, Desktop::FOCUS_REASON_OTHER);
                }
            }
        }

        m_hotplugBurstActive = false;
        m_primaryWasFocused  = false;
        m_preHotplugWindows.clear();
        m_preHotplugFocusedWin.reset();
        m_newlyAddedMonitors.clear();
    }

    void onMonitorRemoved(const PHLMONITOR& /*mon*/) {
        armUnplugTimer(150);
    }

    void onUnplugSettled() {
        auto primaryMon = findPrimaryMonitor();
        if (!primaryMon || !primaryMon->m_enabled)
            return;

        if (Desktop::windowState()) {
            for (const auto& w : Desktop::windowState()->windows()) {
                if (!w || !w->mapped())
                    continue;
                if (w->m_monitor.lock() == primaryMon)
                    fitFloatingWindowToMonitor(w, primaryMon);
            }
        }

        auto curFocusMon = Desktop::focusState() ? Desktop::focusState()->monitor() : nullptr;
        if (!curFocusMon || !curFocusMon->m_enabled)
            (void)Config::Actions::focusMonitor(primaryMon);
    }

    void pruneExpiredWindows() {
        if (!Desktop::windowState())
            return;
        for (auto it = m_savedGeoms.begin(); it != m_savedGeoms.end();) {
            bool alive = false;
            for (const auto& w : Desktop::windowState()->windows()) {
                if (w && w.get() == it->first) {
                    alive = true;
                    break;
                }
            }
            if (!alive)
                it = m_savedGeoms.erase(it);
            else
                ++it;
        }
    }

    // ------------------------------------------------------------------------
    // Persistent non-blocking UNIX socket client to `mullion-overlay`
    // ------------------------------------------------------------------------
    static int onSocketReadable(int /*fd*/, uint32_t mask, void* data) {
        auto* self = static_cast<CMullionManager*>(data);
        if (!self)
            return 0;

        if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
            self->closeSocket();
            return 0;
        }

        char buf[1024];
        while (true) {
            ssize_t n = ::recv(self->m_sockFd, buf, sizeof(buf), 0);
            if (n > 0) {
                self->m_rxBuf.append(buf, static_cast<size_t>(n));
                size_t nl = 0;
                while ((nl = self->m_rxBuf.find('\n')) != std::string::npos) {
                    std::string line = self->m_rxBuf.substr(0, nl);
                    self->m_rxBuf.erase(0, nl + 1);
                    if (!line.empty())
                        self->handlePlaceCommand(line);
                }
            } else if (n == 0) {
                self->closeSocket();
                break;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    break;
                self->closeSocket();
                break;
            }
        }
        return 0;
    }

    void closeSocket() {
        if (m_sockEventSource) {
            wl_event_source_remove(m_sockEventSource);
            m_sockEventSource = nullptr;
        }
        if (m_sockFd >= 0) {
            ::close(m_sockFd);
            m_sockFd = -1;
        }
        m_rxBuf.clear();
    }

    bool ensureSocketConnected() {
        if (m_sockFd >= 0)
            return true;

        const std::string path = mullion::socketPath();
        if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path))
            return false;

        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0)
            return false;

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            return false;
        }

        m_sockFd = fd;
        if (g_pCompositor && g_pCompositor->m_wlEventLoop) {
            m_sockEventSource = wl_event_loop_add_fd(
                g_pCompositor->m_wlEventLoop,
                m_sockFd,
                WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
                onSocketReadable,
                this
            );
        }
        return true;
    }

    void sendRawLine(const std::string& payload) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!ensureSocketConnected())
                return;
            ssize_t n = ::send(m_sockFd, payload.data(), payload.size(), MSG_NOSIGNAL);
            if (n == static_cast<ssize_t>(payload.size()))
                return;
            closeSocket();
        }
    }

    void sendOverlay(const OverlayState& state) {
        if (state == m_lastSentState)
            return;
        m_lastSentState = state;

        const std::string payload = std::format(
            "{{\"type\":\"state\",\"monitor\":\"{}\","
            "\"preview\":{{\"visible\":{},\"x\":{},\"y\":{},\"w\":{},\"h\":{}}},"
            "\"bar\":{{\"visible\":{},\"x\":{},\"y\":{},\"w\":{},\"h\":{},\"hoveredLayout\":{},\"hoveredSlot\":{}}},"
            "\"wsDrop\":{{\"visible\":{},\"x\":{},\"y\":{},\"w\":{},\"h\":{},\"label\":\"{}\"}}}}\n",
            mullion::jsonEscape(state.monitor),
            state.previewVisible ? "true" : "false",
            state.previewX, state.previewY, state.previewW, state.previewH,
            state.barVisible ? "true" : "false",
            state.barX, state.barY, state.barW, state.barH,
            state.hoveredLayout, state.hoveredSlot,
            state.wsDropVisible ? "true" : "false",
            state.wsDropX, state.wsDropY, state.wsDropW, state.wsDropH,
            mullion::jsonEscape(state.wsDropLabel)
        );
        sendRawLine(payload);
    }

    CConfigValue<Config::IComplexConfigValue> m_gapsIn;
    CConfigValue<Config::IComplexConfigValue> m_gapsOut;

    CHyprSignalListener m_dragMotionListener;
    CHyprSignalListener m_dragEndListener;
    CHyprSignalListener m_windowDestroyListener;
    CHyprSignalListener m_monitorPreAddedListener;
    CHyprSignalListener m_monitorAddedListener;
    CHyprSignalListener m_monitorRemovedListener;

    UP<SEventLoopDoLaterLock> m_pendingAction;

    wl_event_source*                m_hotplugTimer        = nullptr;
    wl_event_source*                m_unplugTimer         = nullptr;
    wl_event_source*                m_seamDwellTimer      = nullptr;
    bool                            m_seamDwellPending    = false;
    bool                            m_seamDwellActivated  = false;
    bool                            m_seamDwellLeft       = false;
    PHLMONITORREF                   m_seamDwellMon;
    bool                            m_hotplugBurstActive  = false;
    bool                            m_primaryWasFocused   = false;
    std::vector<PHLWINDOWREF>       m_preHotplugWindows;
    PHLWINDOWREF                    m_preHotplugFocusedWin;
    std::unordered_set<std::string> m_newlyAddedMonitors;

    bool                          m_dragActive            = false;
    bool                          m_barOpen               = false;
    WP<Layout::ITarget>           m_dragTarget;
    PHLWINDOWREF                  m_dragWindow;
    PHLMONITORREF                 m_activeMonitor;
    Vector2D                      m_dragStartCursor;
    CBox                          m_dragStartBox;
    std::optional<SelectedTarget>    m_activeSelection;
    std::optional<WorkspaceDropZone> m_activeWorkspaceDrop;
    bool                             m_wasSnappedAtDragStart = false;
    bool                             m_unsnappedThisDrag     = false;
    std::optional<Vector2D>          m_restoreSizeAfterDrag;

    std::unordered_map<std::string, std::vector<WorkspaceDropZone>> m_wsZones;

    int              m_sockFd          = -1;
    wl_event_source* m_sockEventSource = nullptr;
    std::string      m_rxBuf;
    OverlayState     m_lastSentState;

    std::unordered_map<const Desktop::View::CWindow*, SavedGeom> m_savedGeoms;
};

std::unique_ptr<CMullionManager> g_mullion;

} // namespace

// ============================================================================
// Hyprland Plugin Entry Points
// ============================================================================
APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    g_pluginHandle = handle;

    if (std::string(__hyprland_api_get_client_hash()) != std::string(__hyprland_api_get_hash())) {
        HyprlandAPI::addNotification(
            handle,
            "[mullion] Hyprland ABI mismatch — please rebuild mullion.",
            CHyprColor{1.0f, 0.25f, 0.25f, 1.0f},
            5000.0f
        );
        throw std::runtime_error("[mullion] Hyprland ABI mismatch");
    }

    g_mullion = std::make_unique<CMullionManager>();

    HyprlandAPI::addDispatcherV2(handle, "mullion", [](std::string arg) -> SDispatchResult {
        if (!g_mullion)
            return SDispatchResult{.success = false, .error = "mullion not initialized"};
        return g_mullion->handleDispatch(arg);
    });

    return PLUGIN_DESCRIPTION_INFO{
        .name        = "mullion",
        .description = "Windows 11-style window snapping, Snap Layouts bar, and live-thumbnail Snap Assist",
        .author      = "John Lane",
        .version     = "1.1.1",
    };
}

APICALL EXPORT void PLUGIN_EXIT() {
    if (g_pluginHandle)
        HyprlandAPI::removeDispatcher(g_pluginHandle, "mullion");
    g_mullion.reset();
    g_pluginHandle = nullptr;
}
