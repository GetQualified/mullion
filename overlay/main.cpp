// ============================================================================
// mullion/overlay/main.cpp
//
// Standalone GTK4 + gtk4-layer-shell Wayland overlay daemon for Mullion:
//   1. Translucent morphing snap target preview (click-through)
//   2. Windows 11-style top-edge 6-layout Snap Layouts bar (click-through)
//   3. Interactive Snap Assist picker with live Wayland window thumbnails
//      via `hyprland-toplevel-export-v1` (overlay/capture.cpp)
//
// Works on any Hyprland Linux distro (Omarchy, Arch, CachyOS, NixOS, Fedora)
// with zero dependency on Quickshell or a specific desktop shell.
// ============================================================================

#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <pango/pangocairo.h>

#include "shared/layouts.hpp"
#include "shared/protocol.hpp"
#include "overlay/capture.hpp"

#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace {

// ============================================================================
// Minimal zero-dependency JSON value & parser
// ============================================================================
struct JsonValue;
using JsonObject = std::map<std::string, JsonValue>;
using JsonArray  = std::vector<JsonValue>;

struct JsonValue {
    std::variant<std::nullptr_t, bool, double, std::string, JsonArray, JsonObject> data = nullptr;

    bool isObject() const { return std::holds_alternative<JsonObject>(data); }
    bool isArray()  const { return std::holds_alternative<JsonArray>(data); }
    bool isString() const { return std::holds_alternative<std::string>(data); }
    bool isNumber() const { return std::holds_alternative<double>(data); }
    bool isBool()   const { return std::holds_alternative<bool>(data); }

    const JsonObject& asObject() const {
        static const JsonObject kEmpty;
        return isObject() ? std::get<JsonObject>(data) : kEmpty;
    }
    const JsonArray& asArray() const {
        static const JsonArray kEmpty;
        return isArray() ? std::get<JsonArray>(data) : kEmpty;
    }
    std::string asString(const std::string& fallback = "") const {
        return isString() ? std::get<std::string>(data) : fallback;
    }
    double asDouble(double fallback = 0.0) const {
        return isNumber() ? std::get<double>(data) : fallback;
    }
    int asInt(int fallback = 0) const {
        return isNumber() ? static_cast<int>(std::llround(std::get<double>(data))) : fallback;
    }
    uint32_t asUint32(uint32_t fallback = 0) const {
        return isNumber() ? static_cast<uint32_t>(std::llround(std::get<double>(data))) : fallback;
    }
    bool asBool(bool fallback = false) const {
        return isBool() ? std::get<bool>(data) : fallback;
    }
    const JsonValue& get(const std::string& key) const {
        static const JsonValue kNull;
        if (!isObject()) return kNull;
        const auto& obj = std::get<JsonObject>(data);
        auto        it  = obj.find(key);
        return it != obj.end() ? it->second : kNull;
    }
};

class JsonParser {
  public:
    explicit JsonParser(const std::string& s) : m_s(s) {}

    bool parse(JsonValue& out) {
        skipWs();
        if (!parseValue(out)) return false;
        skipWs();
        return m_pos == m_s.size();
    }

  private:
    void skipWs() {
        while (m_pos < m_s.size() && std::isspace(static_cast<unsigned char>(m_s[m_pos])))
            ++m_pos;
    }

    bool consume(char c) {
        skipWs();
        if (m_pos < m_s.size() && m_s[m_pos] == c) {
            ++m_pos;
            return true;
        }
        return false;
    }

    bool parseValue(JsonValue& out) {
        skipWs();
        if (m_pos >= m_s.size()) return false;
        const char c = m_s[m_pos];
        if (c == '{') return parseObject(out);
        if (c == '[') return parseArray(out);
        if (c == '"') {
            std::string str;
            if (!parseString(str)) return false;
            out.data = std::move(str);
            return true;
        }
        if (c == 't' && m_s.compare(m_pos, 4, "true") == 0) {
            m_pos += 4;
            out.data = true;
            return true;
        }
        if (c == 'f' && m_s.compare(m_pos, 5, "false") == 0) {
            m_pos += 5;
            out.data = false;
            return true;
        }
        if (c == 'n' && m_s.compare(m_pos, 4, "null") == 0) {
            m_pos += 4;
            out.data = nullptr;
            return true;
        }
        return parseNumber(out);
    }

    bool parseObject(JsonValue& out) {
        if (!consume('{')) return false;
        JsonObject obj;
        if (consume('}')) {
            out.data = std::move(obj);
            return true;
        }
        while (true) {
            skipWs();
            std::string key;
            if (!parseString(key)) return false;
            if (!consume(':')) return false;
            JsonValue val;
            if (!parseValue(val)) return false;
            obj[std::move(key)] = std::move(val);
            if (consume('}')) break;
            if (!consume(',')) return false;
        }
        out.data = std::move(obj);
        return true;
    }

    bool parseArray(JsonValue& out) {
        if (!consume('[')) return false;
        JsonArray arr;
        if (consume(']')) {
            out.data = std::move(arr);
            return true;
        }
        while (true) {
            JsonValue val;
            if (!parseValue(val)) return false;
            arr.push_back(std::move(val));
            if (consume(']')) break;
            if (!consume(',')) return false;
        }
        out.data = std::move(arr);
        return true;
    }

    bool parseString(std::string& out) {
        if (!consume('"')) return false;
        out.clear();
        while (m_pos < m_s.size()) {
            char c = m_s[m_pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (m_pos >= m_s.size()) return false;
                char e = m_s[m_pos++];
                switch (e) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u':
                        if (m_pos + 4 > m_s.size()) return false;
                        // Emit space for control escapes; keep simple & safe.
                        m_pos += 4;
                        out.push_back(' ');
                        break;
                    default:
                        out.push_back(e);
                        break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parseNumber(JsonValue& out) {
        skipWs();
        const char* start = m_s.c_str() + m_pos;
        char*       end   = nullptr;
        double      val   = std::strtod(start, &end);
        if (end == start) return false;
        m_pos = static_cast<size_t>(end - m_s.c_str());
        out.data = val;
        return true;
    }

    const std::string& m_s;
    size_t             m_pos = 0;
};

// ============================================================================
// Theme Colors (auto-adapts to Omarchy theme or clean frosted dark default)
// ============================================================================
struct RGBA {
    double r = 0.0, g = 0.0, b = 0.0, a = 1.0;
};

struct ThemeColors {
    RGBA bg     = {0.10, 0.11, 0.15, 1.0}; // #1a1b26
    RGBA fg     = {0.90, 0.91, 0.94, 1.0}; // #e5e9f0
    RGBA accent = {0.48, 0.64, 0.97, 1.0}; // #7aa2f7
    RGBA border = {0.34, 0.37, 0.48, 1.0};
};

bool parseHexColor(const std::string& raw, RGBA& out) {
    std::string s = raw;
    if (!s.empty() && s[0] == '#') s.erase(0, 1);
    if (s.size() != 6) return false;
    unsigned int v = 0;
    if (std::sscanf(s.c_str(), "%x", &v) != 1) return false;
    out.r = ((v >> 16) & 0xFF) / 255.0;
    out.g = ((v >> 8)  & 0xFF) / 255.0;
    out.b = (v         & 0xFF) / 255.0;
    out.a = 1.0;
    return true;
}

ThemeColors loadThemeColors() {
    ThemeColors theme;
    const char* home = std::getenv("HOME");
    if (!home || !*home) return theme;

    // Check Omarchy live theme palette if present; otherwise keep sleek defaults.
    const std::string paths[] = {
        std::string(home) + "/.config/omarchy/current/theme/colors.toml",
        std::string(home) + "/.local/state/omarchy/current/theme/colors.toml",
    };

    for (const auto& path : paths) {
        std::ifstream f(path);
        if (!f.is_open()) continue;

        std::string line;
        while (std::getline(f, line)) {
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string key = line.substr(0, eq);
            std::string val = line.substr(eq + 1);
            auto trim = [](std::string& str) {
                while (!str.empty() && (std::isspace(static_cast<unsigned char>(str.front())) || str.front() == '"' || str.front() == '\''))
                    str.erase(str.begin());
                while (!str.empty() && (std::isspace(static_cast<unsigned char>(str.back())) || str.back() == '"' || str.back() == '\''))
                    str.pop_back();
            };
            trim(key);
            trim(val);
            if (key == "background")      parseHexColor(val, theme.bg);
            else if (key == "foreground") parseHexColor(val, theme.fg);
            else if (key == "accent")     parseHexColor(val, theme.accent);
            else if (key == "color8")     parseHexColor(val, theme.border);
        }
        break;
    }
    return theme;
}

// ============================================================================
// Cairo Rounded-Rect & Text Drawing Helpers
// ============================================================================
void roundedRectPath(cairo_t* cr, double x, double y, double w, double h, double r) {
    r = std::clamp(r, 0.0, std::min(w, h) * 0.5);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r,     r, -M_PI * 0.5, 0.0);
    cairo_arc(cr, x + w - r, y + h - r, r,  0.0,        M_PI * 0.5);
    cairo_arc(cr, x + r,     y + h - r, r,  M_PI * 0.5, M_PI);
    cairo_arc(cr, x + r,     y + r,     r,  M_PI,       M_PI * 1.5);
    cairo_close_path(cr);
}

void drawText(cairo_t* cr, const std::string& text, double x, double y, double maxW,
              double fontSizePx, bool bold, const RGBA& color, double alpha,
              double* outWidth = nullptr, double* outHeight = nullptr) {
    PangoLayout*          layout = pango_cairo_create_layout(cr);
    PangoFontDescription* desc   = pango_font_description_new();
    pango_font_description_set_family(desc, "Sans");
    pango_font_description_set_absolute_size(desc, fontSizePx * PANGO_SCALE);
    pango_font_description_set_weight(desc, bold ? PANGO_WEIGHT_SEMIBOLD : PANGO_WEIGHT_NORMAL);
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, text.c_str(), -1);
    pango_layout_set_single_paragraph_mode(layout, TRUE);
    if (maxW > 0.0) {
        pango_layout_set_width(layout, static_cast<int>(maxW * PANGO_SCALE));
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
    }

    int pw = 0, ph = 0;
    pango_layout_get_pixel_size(layout, &pw, &ph);
    if (outWidth)  *outWidth  = static_cast<double>(pw);
    if (outHeight) *outHeight = static_cast<double>(ph);

    cairo_save(cr);
    cairo_set_source_rgba(cr, color.r, color.g, color.b, alpha);
    cairo_move_to(cr, x, y);
    pango_cairo_show_layout(cr, layout);
    cairo_restore(cr);

    pango_font_description_free(desc);
    g_object_unref(layout);
}

double lerp(double a, double b, double t) {
    return a + (b - a) * std::clamp(t, 0.0, 1.0);
}

// ============================================================================
// Overlay Application State
// ============================================================================
struct AssistPane {
    double x = 0, y = 0, w = 0, h = 0;
    double gx = 0, gy = 0, gw = 0, gh = 0;
};

struct AssistCandidate {
    std::string addr;
    uint32_t    handle = 0;
    std::string title;
    std::string appClass;
    std::string wsName;
    int         wsId        = -1;
    bool        isCurrentWs = false;
    bool        minimized   = false;
    std::string badge;

    // Populated asynchronously via hyprland-toplevel-export-v1
    mullion::CapturedThumb thumb;
    cairo_surface_t*       thumbSurface = nullptr;

    ~AssistCandidate() {
        if (thumbSurface) {
            cairo_surface_destroy(thumbSurface);
            thumbSurface = nullptr;
        }
    }
    AssistCandidate() = default;
    AssistCandidate(const AssistCandidate&) = delete;
    AssistCandidate& operator=(const AssistCandidate&) = delete;
    AssistCandidate(AssistCandidate&& o) noexcept
        : addr(std::move(o.addr)), handle(o.handle), title(std::move(o.title)),
          appClass(std::move(o.appClass)), wsName(std::move(o.wsName)),
          wsId(o.wsId), isCurrentWs(o.isCurrentWs), minimized(o.minimized),
          badge(std::move(o.badge)), thumb(std::move(o.thumb)),
          thumbSurface(o.thumbSurface) {
        o.thumbSurface = nullptr;
    }
    AssistCandidate& operator=(AssistCandidate&& o) noexcept {
        if (this != &o) {
            if (thumbSurface) cairo_surface_destroy(thumbSurface);
            addr         = std::move(o.addr);
            handle       = o.handle;
            title        = std::move(o.title);
            appClass     = std::move(o.appClass);
            wsName       = std::move(o.wsName);
            wsId         = o.wsId;
            isCurrentWs  = o.isCurrentWs;
            minimized    = o.minimized;
            badge        = std::move(o.badge);
            thumb        = std::move(o.thumb);
            thumbSurface = o.thumbSurface;
            o.thumbSurface = nullptr;
        }
        return *this;
    }

    void attachThumb(mullion::CapturedThumb&& t) {
        if (thumbSurface) {
            cairo_surface_destroy(thumbSurface);
            thumbSurface = nullptr;
        }
        thumb = std::move(t);
        if (thumb.width > 0 && thumb.height > 0 && thumb.pixels.size() == static_cast<size_t>(thumb.width * thumb.height * 4)) {
            thumbSurface = cairo_image_surface_create_for_data(
                thumb.pixels.data(), CAIRO_FORMAT_ARGB32, thumb.width, thumb.height, thumb.width * 4
            );
        }
    }
};

struct OverlayApp;
void syncMonitors(OverlayApp* app);

struct MonitorOverlay {
    OverlayApp*  app       = nullptr;
    GdkMonitor*  monitor   = nullptr;
    std::string  connector;
    GtkWidget*   window    = nullptr;
    GtkWidget*   drawArea  = nullptr;
    guint        tickId    = 0;
    bool         interactive = false;
    bool         mapped      = false;

    ~MonitorOverlay() {
        if (monitor) {
            g_object_unref(monitor);
            monitor = nullptr;
        }
    }

    // Animated render values (per-monitor so fade-outs finish cleanly)
    double prevOpacity = 0.0;
    double prevX = 0, prevY = 0, prevW = 0, prevH = 0;
    bool   prevHasInit = false;

    double barOpacity  = 0.0;
    double barSlide    = 0.0; // 0 = hidden above top edge, 1 = resting at barY

    double wsDropOpacity = 0.0;
    double wsDropX = 0, wsDropY = 0, wsDropW = 0, wsDropH = 0;
    std::string wsDropLabel;

    double assistOpacity = 0.0;
    double assistX = 0, assistY = 0, assistW = 0, assistH = 0;
    bool   assistHasInit = false;

    // Snap Assist interaction state
    double hoverX = -1, hoverY = -1;
    double scrollY = 0.0;
    double maxScrollY = 0.0;
    mullion::Rect escBtnRect{};
    struct CardHit {
        mullion::Rect rect;
        std::string   addr;
    };
    std::vector<CardHit> cardHits;
    mullion::Rect        assistBoxRect{};
};

struct OverlayApp {
    GtkApplication* gtkApp = nullptr;
    ThemeColors     theme;

    // Target state pushed by the Hyprland plugin
    std::string activeMonitor;

    bool   previewVisible = false;
    double previewX = 0, previewY = 0, previewW = 0, previewH = 0;

    bool   barVisible = false;
    double barX = 0, barY = 0, barW = 596, barH = 76;
    int    hoveredLayout = -1;
    int    hoveredSlot   = -1;

    bool        wsDropVisible = false;
    double      wsDropX = 0, wsDropY = 0, wsDropW = 0, wsDropH = 0;
    std::string wsDropLabel;

    bool                         assistVisible    = false;
    int                          assistTotalPanes = 0;
    uint64_t                     assistGeneration = 0;
    std::vector<AssistPane>      assistPanes;
    std::vector<AssistCandidate> assistCandidates;

    // Per-monitor overlay windows keyed by connector name
    std::map<std::string, std::unique_ptr<MonitorOverlay>> overlays;
    bool                                                   syncingMonitors = false;

    // UNIX socket server state
    int         listenFd       = -1;
    int         clientFd       = -1;
    guint       listenWatchId  = 0;
    guint       clientWatchId  = 0;
    std::string rxBuf;
    std::string sockPath;

    void dismissAssist() {
        assistVisible = false;
        assistPanes.clear();
        assistCandidates.clear();
        assistTotalPanes = 0;
        ++assistGeneration;
        syncAllWindows();
    }

    void chooseCandidate(const std::string& addr) {
        if (!assistVisible || assistPanes.empty())
            return;

        const AssistPane pane = assistPanes.front();
        if (clientFd >= 0) {
            const std::string cmd = std::format(
                "PLACE {} {} {} {} {} {}\n",
                addr,
                activeMonitor,
                static_cast<int>(std::llround(pane.gx)),
                static_cast<int>(std::llround(pane.gy)),
                static_cast<int>(std::llround(pane.gw)),
                static_cast<int>(std::llround(pane.gh))
            );
            ssize_t ignored = ::send(clientFd, cmd.data(), cmd.size(), MSG_NOSIGNAL);
            (void)ignored;
        }

        // Remove chosen window from remaining candidates.
        assistCandidates.erase(
            std::remove_if(assistCandidates.begin(), assistCandidates.end(),
                           [&](const AssistCandidate& c) { return c.addr == addr; }),
            assistCandidates.end()
        );

        assistPanes.erase(assistPanes.begin());

        // Reset scroll on active monitor.
        if (auto it = overlays.find(activeMonitor); it != overlays.end())
            it->second->scrollY = 0.0;

        if (assistPanes.empty() || assistCandidates.empty())
            dismissAssist();
        else
            syncAllWindows();
    }

    void requestLiveThumbnails(uint64_t generation) {
        std::vector<uint32_t> handles;
        handles.reserve(assistCandidates.size());
        for (const auto& c : assistCandidates) {
            if (c.handle != 0 && !c.minimized)
                handles.push_back(c.handle);
        }
        if (handles.empty())
            return;

        struct Delivery {
            OverlayApp*                                       app;
            uint64_t                                          gen;
            std::unordered_map<uint32_t, mullion::CapturedThumb> thumbs;
        };

        mullion::captureWindowsAsync(std::move(handles), 460, 300, [this, generation](auto thumbs) {
            auto* d   = new Delivery{this, generation, std::move(thumbs)};
            g_idle_add([](gpointer ptr) -> gboolean {
                std::unique_ptr<Delivery> del(static_cast<Delivery*>(ptr));
                if (del->app->assistGeneration != del->gen || !del->app->assistVisible)
                    return G_SOURCE_REMOVE;
                for (auto& c : del->app->assistCandidates) {
                    auto it = del->thumbs.find(c.handle);
                    if (it != del->thumbs.end())
                        c.attachThumb(std::move(it->second));
                }
                del->app->queueRedrawAll();
                return G_SOURCE_REMOVE;
            }, d);
        });
    }

    void handleMessage(const std::string& rawLine) {
        JsonValue msg;
        JsonParser parser(rawLine);
        if (!parser.parse(msg) || !msg.isObject())
            return;

        const std::string type = msg.get("type").asString();
        if (type == "assist_clear") {
            dismissAssist();
            return;
        }

        if (type == "assist") {
            theme = loadThemeColors();
            const std::string mon = msg.get("monitor").asString();
            const auto&       panesArr = msg.get("panes").asArray();
            const auto&       candsArr = msg.get("candidates").asArray();
            if (mon.empty() || panesArr.empty() || candsArr.empty()) {
                dismissAssist();
                return;
            }

            activeMonitor  = mon;
            previewVisible = false;
            barVisible     = false;
            wsDropVisible  = false;

            assistPanes.clear();
            for (const auto& p : panesArr) {
                AssistPane ap;
                ap.x  = p.get("x").asDouble();
                ap.y  = p.get("y").asDouble();
                ap.w  = p.get("w").asDouble();
                ap.h  = p.get("h").asDouble();
                ap.gx = p.get("gx").asDouble();
                ap.gy = p.get("gy").asDouble();
                ap.gw = p.get("gw").asDouble();
                ap.gh = p.get("gh").asDouble();
                assistPanes.push_back(ap);
            }

            assistCandidates.clear();
            for (const auto& cv : candsArr) {
                AssistCandidate c;
                c.addr        = cv.get("addr").asString();
                c.handle      = cv.get("handle").asUint32();
                c.title       = cv.get("title").asString("Window");
                c.appClass    = cv.get("appClass").asString();
                c.wsName      = cv.get("wsName").asString();
                c.wsId        = cv.get("wsId").asInt(-1);
                c.isCurrentWs = cv.get("isCurrentWs").asBool(false);
                c.minimized   = cv.get("minimized").asBool(false);
                if (!c.isCurrentWs) {
                    if (c.minimized)       c.badge = "Minimized";
                    else if (!c.wsName.empty()) c.badge = "WS " + c.wsName;
                }
                if (!c.addr.empty())
                    assistCandidates.push_back(std::move(c));
            }

            if (assistCandidates.empty()) {
                dismissAssist();
                return;
            }

            assistTotalPanes = static_cast<int>(assistPanes.size());
            assistVisible    = true;
            ++assistGeneration;

            if (auto it = overlays.find(activeMonitor); it != overlays.end()) {
                it->second->scrollY       = 0.0;
                it->second->assistHasInit = false;
            }

            syncAllWindows();
            requestLiveThumbnails(assistGeneration);
            return;
        }

        if (type == "state") {
            const bool wasIdle = !previewVisible && !barVisible && !assistVisible;
            if (wasIdle)
                theme = loadThemeColors();

            const std::string mon = msg.get("monitor").asString();
            if (!mon.empty())
                activeMonitor = mon;

            const auto& prev = msg.get("preview");
            previewVisible   = prev.get("visible").asBool(false);
            if (previewVisible) {
                previewX = prev.get("x").asDouble();
                previewY = prev.get("y").asDouble();
                previewW = std::max(0.0, prev.get("w").asDouble());
                previewH = std::max(0.0, prev.get("h").asDouble());
            }

            const auto& bar = msg.get("bar");
            barVisible      = bar.get("visible").asBool(false);
            if (barVisible) {
                barX          = bar.get("x").asDouble();
                barY          = bar.get("y").asDouble();
                barW          = std::max(0.0, bar.get("w").asDouble(barW));
                barH          = std::max(0.0, bar.get("h").asDouble(barH));
                hoveredLayout = bar.get("hoveredLayout").asInt(-1);
                hoveredSlot   = bar.get("hoveredSlot").asInt(-1);
            } else {
                hoveredLayout = -1;
                hoveredSlot   = -1;
            }

            const auto& wsDrop = msg.get("wsDrop");
            wsDropVisible      = wsDrop.get("visible").asBool(false);
            if (wsDropVisible) {
                wsDropX     = wsDrop.get("x").asDouble();
                wsDropY     = wsDrop.get("y").asDouble();
                wsDropW     = std::max(0.0, wsDrop.get("w").asDouble());
                wsDropH     = std::max(0.0, wsDrop.get("h").asDouble());
                wsDropLabel = wsDrop.get("label").asString();
            }

            syncAllWindows();
        }
    }

    void updateWindowInputMode(MonitorOverlay& ov, bool wantInteractive) {
        if (!ov.window) return;
        ov.interactive = wantInteractive;
        gtk_layer_set_keyboard_mode(
            GTK_WINDOW(ov.window),
            wantInteractive ? GTK_LAYER_SHELL_KEYBOARD_MODE_ON_DEMAND : GTK_LAYER_SHELL_KEYBOARD_MODE_NONE
        );
        GdkSurface* surf = gtk_native_get_surface(GTK_NATIVE(ov.window));
        if (!surf) return;
        if (wantInteractive) {
            gdk_surface_set_input_region(surf, nullptr);
        } else {
            cairo_region_t* empty = cairo_region_create();
            gdk_surface_set_input_region(surf, empty);
            cairo_region_destroy(empty);
        }
    }

    void syncAllWindows() {
        if (!activeMonitor.empty()) {
            auto it = overlays.find(activeMonitor);
            if (it == overlays.end() || !it->second->monitor || !gdk_monitor_is_valid(it->second->monitor)) {
                syncMonitors(this);
            }
        }

        for (auto& [conn, ovPtr] : overlays) {
            auto&      ov          = *ovPtr;
            const bool isTarget    = !activeMonitor.empty() && conn == activeMonitor;
            const bool wantPreview = isTarget && previewVisible;
            const bool wantBar     = isTarget && barVisible;
            const bool wantWsDrop  = isTarget && wsDropVisible;
            const bool wantAssist  = isTarget && assistVisible && !assistPanes.empty();
            const bool needVisible = wantPreview || wantBar || wantWsDrop || wantAssist
                                     || ov.prevOpacity > 0.01
                                     || ov.barOpacity > 0.01
                                     || ov.wsDropOpacity > 0.01
                                     || ov.assistOpacity > 0.01;

            if (needVisible && !gtk_widget_get_visible(ov.window)) {
                gtk_widget_set_visible(ov.window, TRUE);
                updateWindowInputMode(ov, wantAssist);
            } else if (needVisible && ov.interactive != wantAssist) {
                updateWindowInputMode(ov, wantAssist);
            }

            if (ov.drawArea)
                gtk_widget_queue_draw(ov.drawArea);
        }
    }

    void queueRedrawAll() {
        for (auto& [conn, ovPtr] : overlays) {
            if (ovPtr->drawArea && gtk_widget_get_visible(ovPtr->window))
                gtk_widget_queue_draw(ovPtr->drawArea);
        }
    }
};

OverlayApp* g_app = nullptr;

// ============================================================================
// Cairo Draw Routine (Preview + Top Snap Layouts Bar + Snap Assist)
// ============================================================================
void onDrawOverlay(GtkDrawingArea* /*area*/, cairo_t* cr, int width, int height, gpointer userData) {
    auto* ov  = static_cast<MonitorOverlay*>(userData);
    auto* app = ov ? ov->app : nullptr;
    if (!app) return;

    // Clear transparent canvas.
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_restore(cr);

    const auto& th = app->theme;

    // ------------------------------------------------------------------------
    // 1. Translucent snap target preview box
    // ------------------------------------------------------------------------
    if (ov->prevOpacity > 0.01 && ov->prevW > 2.0 && ov->prevH > 2.0) {
        const double inset  = 6.0;
        const double scale  = lerp(0.97, 1.0, ov->prevOpacity);
        const double rawW   = std::max(0.0, ov->prevW - inset * 2.0);
        const double rawH   = std::max(0.0, ov->prevH - inset * 2.0);
        const double cx     = ov->prevX + inset + rawW * 0.5;
        const double cy     = ov->prevY + inset + rawH * 0.5;
        const double drawW  = rawW * scale;
        const double drawH  = rawH * scale;
        const double drawX  = cx - drawW * 0.5;
        const double drawY  = cy - drawH * 0.5;

        roundedRectPath(cr, drawX, drawY, drawW, drawH, 10.0);
        cairo_set_source_rgba(cr, th.accent.r, th.accent.g, th.accent.b, 0.16 * ov->prevOpacity);
        cairo_fill_preserve(cr);
        cairo_set_line_width(cr, 2.0);
        cairo_set_source_rgba(cr, th.accent.r, th.accent.g, th.accent.b, 0.88 * ov->prevOpacity);
        cairo_stroke(cr);

        roundedRectPath(cr, drawX + 2.0, drawY + 2.0, std::max(0.0, drawW - 4.0), std::max(0.0, drawH - 4.0), 8.0);
        cairo_set_line_width(cr, 1.0);
        cairo_set_source_rgba(cr, th.fg.r, th.fg.g, th.fg.b, 0.16 * ov->prevOpacity);
        cairo_stroke(cr);
    }

    // ------------------------------------------------------------------------
    // 2. Windows 11-style top-edge Snap Layouts drop-down bar
    // ------------------------------------------------------------------------
    if (ov->barOpacity > 0.01 && app->barW > 10.0 && app->barH > 10.0) {
        const double bx = app->barX;
        const double by = lerp(app->barY - 22.0, app->barY, ov->barSlide);
        const double bw = app->barW;
        const double bh = app->barH;
        const double a  = ov->barOpacity;

        // Soft drop shadow
        roundedRectPath(cr, bx + 2.0, by + 4.0, bw, bh, 12.0);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.32 * a);
        cairo_fill(cr);

        // Bar body
        roundedRectPath(cr, bx, by, bw, bh, 12.0);
        cairo_set_source_rgba(cr, th.bg.r, th.bg.g, th.bg.b, 0.94 * a);
        cairo_fill_preserve(cr);
        cairo_set_line_width(cr, 1.0);
        cairo_set_source_rgba(cr, th.border.r, th.border.g, th.border.b, 0.70 * a);
        cairo_stroke(cr);

        // Draw the 6 layout cards using the exact shared geometry
        const auto& layouts = mullion::snapLayouts();
        for (size_t li = 0; li < layouts.size(); ++li) {
            const bool   isLayoutHov = (app->hoveredLayout == static_cast<int>(li));
            const double cardX       = bx + mullion::BAR_PAD_X + static_cast<double>(li) * (mullion::CARD_W + mullion::CARD_GAP);
            const double cardY       = by + mullion::BAR_PAD_Y;

            roundedRectPath(cr, cardX, cardY, mullion::CARD_W, mullion::CARD_H, 7.0);
            cairo_set_source_rgba(cr, th.fg.r, th.fg.g, th.fg.b, (isLayoutHov ? 0.09 : 0.03) * a);
            cairo_fill_preserve(cr);
            cairo_set_line_width(cr, 1.0);
            if (isLayoutHov)
                cairo_set_source_rgba(cr, th.accent.r, th.accent.g, th.accent.b, 0.65 * a);
            else
                cairo_set_source_rgba(cr, th.fg.r, th.fg.g, th.fg.b, 0.16 * a);
            cairo_stroke(cr);

            const double innerX  = cardX + mullion::CARD_INNER_PAD;
            const double innerY  = cardY + mullion::CARD_INNER_PAD;
            const double innerW  = mullion::CARD_W - mullion::CARD_INNER_PAD * 2.0;
            const double innerH  = mullion::CARD_H - mullion::CARD_INNER_PAD * 2.0;
            const double halfGap = mullion::SLOT_VISUAL_GAP * 0.5;

            const auto& slots = layouts[li].slots;
            for (size_t si = 0; si < slots.size(); ++si) {
                const auto&  s       = slots[si];
                const bool   slotHov = isLayoutHov && (app->hoveredSlot == static_cast<int>(si));
                const double padL    = s.fx > 1e-3 ? halfGap : 0.0;
                const double padR    = (s.fx + s.fw) < 0.999 ? halfGap : 0.0;
                const double padT    = s.fy > 1e-3 ? halfGap : 0.0;
                const double padB    = (s.fy + s.fh) < 0.999 ? halfGap : 0.0;

                const double sx = std::round(innerX + s.fx * innerW + padL);
                const double sy = std::round(innerY + s.fy * innerH + padT);
                const double sw = std::max(4.0, std::round(s.fw * innerW - padL - padR));
                const double sh = std::max(4.0, std::round(s.fh * innerH - padT - padB));

                roundedRectPath(cr, sx, sy, sw, sh, 4.0);
                if (slotHov) {
                    cairo_set_source_rgba(cr, th.accent.r, th.accent.g, th.accent.b, 0.88 * a);
                    cairo_fill_preserve(cr);
                    cairo_set_line_width(cr, 1.0);
                    cairo_set_source_rgba(cr, th.accent.r, th.accent.g, th.accent.b, 1.0 * a);
                    cairo_stroke(cr);
                } else {
                    cairo_set_source_rgba(cr, th.fg.r, th.fg.g, th.fg.b, (isLayoutHov ? 0.24 : 0.14) * a);
                    cairo_fill_preserve(cr);
                    cairo_set_line_width(cr, 1.0);
                    cairo_set_source_rgba(cr, th.fg.r, th.fg.g, th.fg.b, (isLayoutHov ? 0.44 : 0.28) * a);
                    cairo_stroke(cr);
                }
            }
        }
    }

    // ------------------------------------------------------------------------
    // 2b. Workspace pill drop-target highlight & badge
    // ------------------------------------------------------------------------
    if (ov->wsDropOpacity > 0.01 && ov->wsDropW > 4.0 && ov->wsDropH > 4.0) {
        const double a = ov->wsDropOpacity;
        roundedRectPath(cr, ov->wsDropX + 1.0, ov->wsDropY + 1.0,
                        std::max(2.0, ov->wsDropW - 2.0), std::max(2.0, ov->wsDropH - 2.0), 6.0);
        cairo_set_source_rgba(cr, th.accent.r, th.accent.g, th.accent.b, 0.30 * a);
        cairo_fill_preserve(cr);
        cairo_set_line_width(cr, 2.0);
        cairo_set_source_rgba(cr, th.accent.r, th.accent.g, th.accent.b, 0.96 * a);
        cairo_stroke(cr);

        const std::string tip = ov->wsDropLabel.empty()
                                    ? "Move & Maximize"
                                    : std::format("Workspace {} · Maximize", ov->wsDropLabel);
        const double pillW = std::clamp(24.0 + static_cast<double>(tip.size()) * 6.8, 120.0, 240.0);
        const double pillH = 26.0;
        const double pillX = std::clamp(ov->wsDropX + ov->wsDropW * 0.5 - pillW * 0.5,
                                        8.0, std::max(8.0, static_cast<double>(width) - pillW - 8.0));
        const double pillY = ov->wsDropY + ov->wsDropH + 8.0;

        roundedRectPath(cr, pillX + 1.0, pillY + 3.0, pillW, pillH, 7.0);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.30 * a);
        cairo_fill(cr);

        roundedRectPath(cr, pillX, pillY, pillW, pillH, 7.0);
        cairo_set_source_rgba(cr, th.bg.r, th.bg.g, th.bg.b, 0.94 * a);
        cairo_fill_preserve(cr);
        cairo_set_line_width(cr, 1.5);
        cairo_set_source_rgba(cr, th.accent.r, th.accent.g, th.accent.b, 0.85 * a);
        cairo_stroke(cr);

        drawText(cr, tip, pillX + 10.0, pillY + 6.0, pillW - 20.0, 11.5, true, th.fg, 0.96 * a);
    }

    // ------------------------------------------------------------------------
    // 3. Snap Assist live-thumbnail picker inside the next empty pane
    // ------------------------------------------------------------------------
    ov->cardHits.clear();
    ov->escBtnRect    = {};
    ov->assistBoxRect = {};

    if (ov->assistOpacity > 0.01 && ov->assistW > 40.0 && ov->assistH > 40.0) {
        const double a     = ov->assistOpacity;
        const double pad   = 10.0;
        const double boxX  = ov->assistX + pad;
        const double boxY  = ov->assistY + pad;
        const double boxW  = std::max(200.0, ov->assistW - pad * 2.0);
        const double boxH  = std::max(160.0, ov->assistH - pad * 2.0);
        ov->assistBoxRect  = mullion::Rect{boxX, boxY, boxW, boxH};

        // Backdrop shadow + translucent card
        roundedRectPath(cr, boxX + 2.0, boxY + 5.0, boxW, boxH, 12.0);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.35 * a);
        cairo_fill(cr);

        roundedRectPath(cr, boxX, boxY, boxW, boxH, 12.0);
        cairo_set_source_rgba(cr, th.bg.r, th.bg.g, th.bg.b, 0.90 * a);
        cairo_fill_preserve(cr);
        cairo_set_line_width(cr, 2.0);
        cairo_set_source_rgba(cr, th.accent.r, th.accent.g, th.accent.b, 0.78 * a);
        cairo_stroke(cr);

        // Header strip
        const double hdrPad   = 14.0;
        const double hdrY     = boxY + 12.0;
        const int    curIdx   = std::max(1, app->assistTotalPanes - static_cast<int>(app->assistPanes.size()) + 1);
        const std::string hdr = app->assistTotalPanes > 1
            ? std::format("Choose a window ({}/{})", curIdx, app->assistTotalPanes)
            : "Choose a window to snap here";

        const double escW = 76.0;
        const double escH = 24.0;
        const double escX = boxX + boxW - hdrPad - escW;
        const double escY = hdrY;
        ov->escBtnRect    = mullion::Rect{escX, escY, escW, escH};
        const bool escHov = ov->escBtnRect.contains(ov->hoverX, ov->hoverY);

        drawText(cr, hdr, boxX + hdrPad, hdrY + 3.0, boxW - hdrPad * 2.0 - escW - 10.0, 13.5, true, th.fg, 0.95 * a);

        roundedRectPath(cr, escX, escY, escW, escH, 6.0);
        cairo_set_source_rgba(cr, th.fg.r, th.fg.g, th.fg.b, (escHov ? 0.18 : 0.09) * a);
        cairo_fill(cr);
        drawText(cr, "Esc · Skip", escX + 10.0, escY + 5.0, escW - 16.0, 11.0, false, th.fg, 0.85 * a);

        // Scrollable live-thumbnail grid area
        const double gridX = boxX + hdrPad;
        const double gridY = hdrY + escH + 12.0;
        const double gridW = std::max(80.0, boxW - hdrPad * 2.0);
        const double gridH = std::max(60.0, (boxY + boxH - hdrPad) - gridY);

        const double gap  = 12.0;
        const int    cols = std::clamp(static_cast<int>(std::floor((gridW + gap) / 220.0)), 1, 3);
        const double cardW = std::floor((gridW - gap * (cols - 1)) / cols);
        const double cardH = std::clamp(std::round(cardW * 0.66), 124.0, 210.0);

        const int    count    = static_cast<int>(app->assistCandidates.size());
        const int    rows     = (count + cols - 1) / cols;
        const double totalH   = rows > 0 ? (rows * cardH + (rows - 1) * gap) : 0.0;
        ov->maxScrollY        = std::max(0.0, totalH - gridH);
        ov->scrollY           = std::clamp(ov->scrollY, 0.0, ov->maxScrollY);

        cairo_save(cr);
        cairo_rectangle(cr, gridX, gridY, gridW, gridH);
        cairo_clip(cr);

        for (int i = 0; i < count; ++i) {
            const auto&  cand = app->assistCandidates[i];
            const int    col  = i % cols;
            const int    row  = i / cols;
            const double cx   = gridX + col * (cardW + gap);
            const double cy   = gridY + row * (cardH + gap) - ov->scrollY;

            if (cy + cardH < gridY || cy > gridY + gridH)
                continue;

            const mullion::Rect cardRect{cx, cy, cardW, cardH};
            ov->cardHits.push_back(MonitorOverlay::CardHit{cardRect, cand.addr});
            const bool hovered = cardRect.contains(ov->hoverX, ov->hoverY)
                                 && ov->hoverY >= gridY && ov->hoverY <= gridY + gridH;

            roundedRectPath(cr, cx, cy, cardW, cardH, 8.0);
            if (hovered) {
                cairo_set_source_rgba(cr, th.accent.r, th.accent.g, th.accent.b, 0.18 * a);
                cairo_fill_preserve(cr);
                cairo_set_line_width(cr, 2.0);
                cairo_set_source_rgba(cr, th.accent.r, th.accent.g, th.accent.b, 0.95 * a);
                cairo_stroke(cr);
            } else {
                cairo_set_source_rgba(cr, th.fg.r, th.fg.g, th.fg.b, 0.06 * a);
                cairo_fill_preserve(cr);
                cairo_set_line_width(cr, 1.0);
                cairo_set_source_rgba(cr, th.fg.r, th.fg.g, th.fg.b, 0.20 * a);
                cairo_stroke(cr);
            }

            // Card title & workspace badge
            const double innerPad = 8.0;
            double       badgeW   = 0.0;
            if (!cand.badge.empty()) {
                badgeW = std::min(78.0, 14.0 + cand.badge.size() * 6.2);
                const double bxBadge = cx + cardW - innerPad - badgeW;
                const double byBadge = cy + 7.0;
                roundedRectPath(cr, bxBadge, byBadge, badgeW, 18.0, 4.0);
                cairo_set_source_rgba(cr, th.accent.r, th.accent.g, th.accent.b, 0.24 * a);
                cairo_fill_preserve(cr);
                cairo_set_line_width(cr, 1.0);
                cairo_set_source_rgba(cr, th.accent.r, th.accent.g, th.accent.b, 0.55 * a);
                cairo_stroke(cr);
                drawText(cr, cand.badge, bxBadge + 6.0, byBadge + 3.0, badgeW - 10.0, 9.5, true, th.fg, 0.92 * a);
            }

            const double titleMaxW = std::max(24.0, cardW - innerPad * 2.0 - (badgeW > 0 ? badgeW + 6.0 : 0.0));
            drawText(cr, cand.title, cx + innerPad, cy + 8.0, titleMaxW, 11.5, false, th.fg, 0.94 * a);

            // Live thumbnail viewport
            const double vx = cx + innerPad;
            const double vy = cy + 30.0;
            const double vw = std::max(20.0, cardW - innerPad * 2.0);
            const double vh = std::max(20.0, cardH - 30.0 - innerPad);

            roundedRectPath(cr, vx, vy, vw, vh, 6.0);
            cairo_set_source_rgba(cr, th.bg.r, th.bg.g, th.bg.b, 0.78 * a);
            cairo_fill(cr);

            if (cand.thumbSurface && cand.thumb.width > 0 && cand.thumb.height > 0) {
                cairo_save(cr);
                roundedRectPath(cr, vx, vy, vw, vh, 6.0);
                cairo_clip(cr);

                const double scale = std::min(vw / cand.thumb.width, vh / cand.thumb.height);
                const double dw    = cand.thumb.width  * scale;
                const double dh    = cand.thumb.height * scale;
                const double dx    = vx + (vw - dw) * 0.5;
                const double dy    = vy + (vh - dh) * 0.5;

                cairo_translate(cr, dx, dy);
                cairo_scale(cr, scale, scale);
                cairo_set_source_surface(cr, cand.thumbSurface, 0, 0);
                cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
                cairo_paint_with_alpha(cr, a);
                cairo_restore(cr);
            } else {
                // Clean fallback emblem when a window is minimized or has no live buffer
                const std::string label = cand.appClass.empty() ? "Window" : cand.appClass;
                double tw = 0, thPx = 0;
                drawText(cr, label, vx + 12.0, vy + vh * 0.5 - 8.0, vw - 24.0, 12.0, false, th.fg, 0.45 * a, &tw, &thPx);
            }
        }

        cairo_restore(cr);
    }
    (void)width;
    (void)height;
}

// ============================================================================
// 60fps Tick Animation Callback
// ============================================================================
gboolean onAnimationTick(GtkWidget* /*widget*/, GdkFrameClock* /*clock*/, gpointer userData) {
    auto* ov  = static_cast<MonitorOverlay*>(userData);
    auto* app = ov ? ov->app : nullptr;
    if (!app) return G_SOURCE_CONTINUE;

    const bool isTarget    = !app->activeMonitor.empty() && ov->connector == app->activeMonitor;
    const bool wantPreview = isTarget && app->previewVisible;
    const bool wantBar     = isTarget && app->barVisible;
    const bool wantWsDrop  = isTarget && app->wsDropVisible;
    const bool wantAssist  = isTarget && app->assistVisible && !app->assistPanes.empty();

    const double prevTarget   = wantPreview ? 1.0 : 0.0;
    const double barTarget    = wantBar ? 1.0 : 0.0;
    const double wsDropTarget = wantWsDrop ? 1.0 : 0.0;
    const double assistTarget = wantAssist ? 1.0 : 0.0;

    bool changed = false;

    auto step = [&](double& cur, double target, double speed) {
        if (std::abs(cur - target) < 0.004) {
            if (cur != target) {
                cur     = target;
                changed = true;
            }
            return;
        }
        cur     = lerp(cur, target, speed);
        changed = true;
    };

    step(ov->prevOpacity, prevTarget, 0.34);
    if (wantPreview) {
        if (!ov->prevHasInit || ov->prevOpacity < 0.15) {
            ov->prevX       = app->previewX;
            ov->prevY       = app->previewY;
            ov->prevW       = app->previewW;
            ov->prevH       = app->previewH;
            ov->prevHasInit = true;
            changed         = true;
        } else {
            step(ov->prevX, app->previewX, 0.36);
            step(ov->prevY, app->previewY, 0.36);
            step(ov->prevW, app->previewW, 0.36);
            step(ov->prevH, app->previewH, 0.36);
        }
    } else if (ov->prevOpacity <= 0.01) {
        ov->prevHasInit = false;
    }

    step(ov->barOpacity, barTarget, 0.32);
    step(ov->barSlide, barTarget, 0.30);

    step(ov->wsDropOpacity, wsDropTarget, 0.38);
    if (wantWsDrop) {
        if (ov->wsDropX != app->wsDropX || ov->wsDropY != app->wsDropY
            || ov->wsDropW != app->wsDropW || ov->wsDropH != app->wsDropH
            || ov->wsDropLabel != app->wsDropLabel) {
            ov->wsDropX     = app->wsDropX;
            ov->wsDropY     = app->wsDropY;
            ov->wsDropW     = app->wsDropW;
            ov->wsDropH     = app->wsDropH;
            ov->wsDropLabel = app->wsDropLabel;
            changed         = true;
        }
    }

    step(ov->assistOpacity, assistTarget, 0.32);
    if (wantAssist) {
        const auto& pane = app->assistPanes.front();
        if (!ov->assistHasInit || ov->assistOpacity < 0.15) {
            ov->assistX       = pane.x;
            ov->assistY       = pane.y;
            ov->assistW       = pane.w;
            ov->assistH       = pane.h;
            ov->assistHasInit = true;
            changed           = true;
        } else {
            step(ov->assistX, pane.x, 0.32);
            step(ov->assistY, pane.y, 0.32);
            step(ov->assistW, pane.w, 0.32);
            step(ov->assistH, pane.h, 0.32);
        }
    } else if (ov->assistOpacity <= 0.01) {
        ov->assistHasInit = false;
    }

    if (changed && ov->drawArea)
        gtk_widget_queue_draw(ov->drawArea);

    // Hide layer surface completely once all fade-outs finish so idle cost is zero.
    const bool idle = !wantPreview && !wantBar && !wantWsDrop && !wantAssist
                      && ov->prevOpacity <= 0.005
                      && ov->barOpacity <= 0.005
                      && ov->wsDropOpacity <= 0.005
                      && ov->assistOpacity <= 0.005;
    if (idle && gtk_widget_get_visible(ov->window))
        gtk_widget_set_visible(ov->window, FALSE);

    return G_SOURCE_CONTINUE;
}

// ============================================================================
// Monitor Window Creation & Hotplug Sync
// ============================================================================
std::unique_ptr<MonitorOverlay> createMonitorOverlay(OverlayApp* app, GdkMonitor* mon) {
    const char* conn = gdk_monitor_get_connector(mon);
    if (!conn || !*conn)
        return nullptr;

    auto ov       = std::make_unique<MonitorOverlay>();
    ov->app       = app;
    ov->monitor   = GDK_MONITOR(g_object_ref(mon));
    ov->connector = conn;

    GtkWidget* win = gtk_application_window_new(app->gtkApp);
    gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
    gtk_widget_add_css_class(win, "mullion-overlay-window");

    gtk_layer_init_for_window(GTK_WINDOW(win));
    gtk_layer_set_monitor(GTK_WINDOW(win), mon);
    gtk_layer_set_layer(GTK_WINDOW(win), GTK_LAYER_SHELL_LAYER_OVERLAY);
    gtk_layer_set_namespace(GTK_WINDOW(win), "mullion-overlay");
    gtk_layer_set_exclusive_zone(GTK_WINDOW(win), -1);
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_set_keyboard_mode(GTK_WINDOW(win), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);

    GtkWidget* area = gtk_drawing_area_new();
    gtk_widget_set_hexpand(area, TRUE);
    gtk_widget_set_vexpand(area, TRUE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area), onDrawOverlay, ov.get(), nullptr);
    gtk_window_set_child(GTK_WINDOW(win), area);

    // Apply click-through mask on realize (before first Wayland commit) and on
    // map so newly shown preview surfaces never briefly intercept pointer drags.
    g_signal_connect(win, "realize", G_CALLBACK(+[](GtkWidget* /*w*/, gpointer data) {
        auto* o = static_cast<MonitorOverlay*>(data);
        o->app->updateWindowInputMode(*o, o->interactive);
    }), ov.get());
    g_signal_connect(win, "map", G_CALLBACK(+[](GtkWidget* /*w*/, gpointer data) {
        auto* o = static_cast<MonitorOverlay*>(data);
        o->mapped = true;
        o->app->updateWindowInputMode(*o, o->interactive);
    }), ov.get());

    // Hover tracking for Snap Assist cards & Esc pill.
    GtkEventController* motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "motion", G_CALLBACK(+[](GtkEventControllerMotion*, double x, double y, gpointer data) {
        auto* o = static_cast<MonitorOverlay*>(data);
        o->hoverX = x;
        o->hoverY = y;
        if (o->app->assistVisible && o->drawArea)
            gtk_widget_queue_draw(o->drawArea);
    }), ov.get());
    g_signal_connect(motion, "leave", G_CALLBACK(+[](GtkEventControllerMotion*, gpointer data) {
        auto* o = static_cast<MonitorOverlay*>(data);
        o->hoverX = -1;
        o->hoverY = -1;
        if (o->app->assistVisible && o->drawArea)
            gtk_widget_queue_draw(o->drawArea);
    }), ov.get());
    gtk_widget_add_controller(area, motion);

    // Click handling for Snap Assist cards, Esc pill, and outside-click dismiss.
    GtkGesture* click = gtk_gesture_click_new();
    g_signal_connect(click, "pressed", G_CALLBACK(+[](GtkGestureClick*, int /*nPress*/, double x, double y, gpointer data) {
        auto* o = static_cast<MonitorOverlay*>(data);
        if (!o->app->assistVisible) return;

        if (o->escBtnRect.contains(x, y)) {
            o->app->dismissAssist();
            return;
        }
        for (const auto& hit : o->cardHits) {
            if (hit.rect.contains(x, y)) {
                o->app->chooseCandidate(hit.addr);
                return;
            }
        }
        if (!o->assistBoxRect.contains(x, y)) {
            o->app->dismissAssist();
        }
    }), ov.get());
    gtk_widget_add_controller(area, GTK_EVENT_CONTROLLER(click));

    // Wheel scrolling inside Snap Assist grid.
    GtkEventController* scroll = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    g_signal_connect(scroll, "scroll", G_CALLBACK(+[](GtkEventControllerScroll*, double /*dx*/, double dy, gpointer data) -> gboolean {
        auto* o = static_cast<MonitorOverlay*>(data);
        if (!o->app->assistVisible) return FALSE;
        o->scrollY = std::clamp(o->scrollY + dy * 42.0, 0.0, o->maxScrollY);
        if (o->drawArea) gtk_widget_queue_draw(o->drawArea);
        return TRUE;
    }), ov.get());
    gtk_widget_add_controller(area, scroll);

    // Escape key dismisses Snap Assist.
    GtkEventController* keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-pressed", G_CALLBACK(+[](GtkEventControllerKey*, guint keyval, guint, GdkModifierType, gpointer data) -> gboolean {
        auto* o = static_cast<MonitorOverlay*>(data);
        if (o->app->assistVisible && keyval == GDK_KEY_Escape) {
            o->app->dismissAssist();
            return TRUE;
        }
        return FALSE;
    }), ov.get());
    gtk_widget_add_controller(win, keys);

    ov->window   = win;
    ov->drawArea = area;
    ov->tickId   = gtk_widget_add_tick_callback(area, onAnimationTick, ov.get(), nullptr);

    // Keep hidden until first drag or Snap Assist arrives.
    gtk_widget_set_visible(win, FALSE);
    return ov;
}

constexpr const char* kMonitorHookedKey = "mullion-monitor-hooked";

void destroyMonitorOverlay(MonitorOverlay& ov) {
    if (ov.tickId && ov.drawArea) {
        gtk_widget_remove_tick_callback(ov.drawArea, ov.tickId);
        ov.tickId = 0;
    }
    if (ov.window) {
        gtk_window_destroy(GTK_WINDOW(ov.window));
        ov.window   = nullptr;
        ov.drawArea = nullptr;
    }
    if (ov.monitor) {
        g_object_unref(ov.monitor);
        ov.monitor = nullptr;
    }
}

void onMonitorConnectorNotify(GdkMonitor* /*mon*/, GParamSpec* /*pspec*/, gpointer userData) {
    syncMonitors(static_cast<OverlayApp*>(userData));
}

void onMonitorInvalidated(GdkMonitor* mon, gpointer userData) {
    g_signal_handlers_disconnect_by_data(mon, userData);
    g_object_set_data(G_OBJECT(mon), kMonitorHookedKey, nullptr);
    syncMonitors(static_cast<OverlayApp*>(userData));
}

void watchMonitor(OverlayApp* app, GdkMonitor* mon) {
    if (!mon || g_object_get_data(G_OBJECT(mon), kMonitorHookedKey))
        return;
    g_object_set_data(G_OBJECT(mon), kMonitorHookedKey, GINT_TO_POINTER(1));
    g_signal_connect(mon, "notify::connector", G_CALLBACK(onMonitorConnectorNotify), app);
    g_signal_connect(mon, "invalidate", G_CALLBACK(onMonitorInvalidated), app);
}

void onMonitorsChanged(GListModel* /*list*/, guint /*pos*/, guint /*removed*/, guint /*added*/, gpointer userData) {
    syncMonitors(static_cast<OverlayApp*>(userData));
}

void syncMonitors(OverlayApp* app) {
    if (!app || app->syncingMonitors) return;
    GdkDisplay* display = gdk_display_get_default();
    if (!display) return;
    GListModel* monitors = gdk_display_get_monitors(display);
    if (!monitors) return;

    app->syncingMonitors = true;

    std::map<std::string, GdkMonitor*> present;
    const guint n = g_list_model_get_n_items(monitors);
    for (guint i = 0; i < n; ++i) {
        GdkMonitor* m = GDK_MONITOR(g_list_model_get_item(monitors, i));
        if (!m) continue;
        if (gdk_monitor_is_valid(m)) {
            watchMonitor(app, m);
            const char* conn = gdk_monitor_get_connector(m);
            if (conn && *conn)
                present[conn] = m;
        }
        g_object_unref(m);
    }

    // Remove disconnected monitors and recreate any whose GdkMonitor* was replaced.
    bool activeDisconnected = false;
    for (auto it = app->overlays.begin(); it != app->overlays.end();) {
        auto       pit      = present.find(it->first);
        const bool gone     = (pit == present.end());
        const bool replaced = !gone && (it->second->monitor != pit->second || !gdk_monitor_is_valid(it->second->monitor));
        if (gone || replaced) {
            std::fprintf(stderr, "mullion-overlay: %s monitor %s\n",
                         gone ? "removed" : "recreating", it->first.c_str());
            std::fflush(stderr);
            if (gone && it->first == app->activeMonitor)
                activeDisconnected = true;
            destroyMonitorOverlay(*it->second);
            it = app->overlays.erase(it);
        } else {
            ++it;
        }
    }

    // Add newly connected (or recreated) monitors.
    for (const auto& [conn, mon] : present) {
        if (app->overlays.find(conn) == app->overlays.end()) {
            if (auto ov = createMonitorOverlay(app, mon)) {
                std::fprintf(stderr, "mullion-overlay: added monitor %s\n", conn.c_str());
                std::fflush(stderr);
                app->overlays[conn] = std::move(ov);
            }
        }
    }

    app->syncingMonitors = false;

    if (activeDisconnected && app->assistVisible)
        app->dismissAssist();
}

// ============================================================================
// UNIX Socket Server integrated into GLib's Main Loop
// ============================================================================
void closeClient(OverlayApp* app) {
    if (app->clientWatchId) {
        g_source_remove(app->clientWatchId);
        app->clientWatchId = 0;
    }
    if (app->clientFd >= 0) {
        ::close(app->clientFd);
        app->clientFd = -1;
    }
    app->rxBuf.clear();
}

gboolean onClientReadable(GIOChannel* /*ch*/, GIOCondition cond, gpointer data) {
    auto* app = static_cast<OverlayApp*>(data);
    if (cond & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)) {
        closeClient(app);
        return G_SOURCE_REMOVE;
    }

    char buf[4096];
    while (true) {
        ssize_t n = ::recv(app->clientFd, buf, sizeof(buf), 0);
        if (n > 0) {
            app->rxBuf.append(buf, static_cast<size_t>(n));
            size_t nl = 0;
            while ((nl = app->rxBuf.find('\n')) != std::string::npos) {
                std::string line = app->rxBuf.substr(0, nl);
                app->rxBuf.erase(0, nl + 1);
                if (!line.empty())
                    app->handleMessage(line);
            }
        } else if (n == 0) {
            closeClient(app);
            return G_SOURCE_REMOVE;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            closeClient(app);
            return G_SOURCE_REMOVE;
        }
    }
    return G_SOURCE_CONTINUE;
}

gboolean onListenAcceptable(GIOChannel* /*ch*/, GIOCondition cond, gpointer data) {
    auto* app = static_cast<OverlayApp*>(data);
    if (cond & (G_IO_ERR | G_IO_HUP | G_IO_NVAL))
        return G_SOURCE_REMOVE;

    int fd = ::accept4(app->listenFd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        return G_SOURCE_CONTINUE;

    closeClient(app);
    app->clientFd = fd;
    GIOChannel* ch = g_io_channel_unix_new(fd);
    app->clientWatchId = g_io_add_watch(
        ch,
        static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR),
        onClientReadable,
        app
    );
    g_io_channel_unref(ch);
    return G_SOURCE_CONTINUE;
}

bool startSocketServer(OverlayApp* app) {
    app->sockPath = mullion::socketPath();
    if (app->sockPath.empty() || app->sockPath.size() >= sizeof(sockaddr_un::sun_path)) {
        std::fprintf(stderr, "mullion-overlay: HYPRLAND_INSTANCE_SIGNATURE / XDG_RUNTIME_DIR not set.\n");
        return false;
    }

    ::unlink(app->sockPath.c_str());

    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        std::perror("mullion-overlay: socket");
        return false;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, app->sockPath.c_str(), sizeof(addr.sun_path) - 1);

    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::perror("mullion-overlay: bind");
        ::close(fd);
        return false;
    }

    if (::listen(fd, 4) != 0) {
        std::perror("mullion-overlay: listen");
        ::close(fd);
        return false;
    }

    app->listenFd  = fd;
    GIOChannel* ch = g_io_channel_unix_new(fd);
    app->listenWatchId = g_io_add_watch(
        ch,
        static_cast<GIOCondition>(G_IO_IN | G_IO_ERR | G_IO_HUP),
        onListenAcceptable,
        app
    );
    g_io_channel_unref(ch);
    return true;
}

void onSignalQuit(int /*sig*/) {
    if (g_app && g_app->gtkApp)
        g_application_quit(G_APPLICATION(g_app->gtkApp));
}

void onActivate(GtkApplication* gtkApp, gpointer userData) {
    auto* app   = static_cast<OverlayApp*>(userData);
    app->gtkApp = gtkApp;
    app->theme  = loadThemeColors();

    // Keep the daemon running even while all overlay windows are hidden.
    g_application_hold(G_APPLICATION(gtkApp));

    // Transparent CSS for overlay windows.
    GtkCssProvider* css = gtk_css_provider_new();
    gtk_css_provider_load_from_string(css, "window.mullion-overlay-window { background: transparent; }");
    gtk_style_context_add_provider_for_display(
        gdk_display_get_default(),
        GTK_STYLE_PROVIDER(css),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION
    );
    g_object_unref(css);

    syncMonitors(app);

    if (GdkDisplay* display = gdk_display_get_default()) {
        if (GListModel* monitors = gdk_display_get_monitors(display)) {
            g_signal_connect(monitors, "items-changed", G_CALLBACK(onMonitorsChanged), app);
        }
    }

    if (!startSocketServer(app)) {
        g_application_quit(G_APPLICATION(gtkApp));
    }
}

} // namespace

int main(int argc, char** argv) {
    OverlayApp app;
    g_app = &app;

    std::signal(SIGINT, onSignalQuit);
    std::signal(SIGTERM, onSignalQuit);

    GtkApplication* gtkApp = gtk_application_new("io.github.getqualified.mullion", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(gtkApp, "activate", G_CALLBACK(onActivate), &app);

    int status = g_application_run(G_APPLICATION(gtkApp), argc, argv);

    closeClient(&app);
    if (app.listenWatchId) g_source_remove(app.listenWatchId);
    if (app.listenFd >= 0) ::close(app.listenFd);
    if (!app.sockPath.empty()) ::unlink(app.sockPath.c_str());

    g_object_unref(gtkApp);
    return status;
}
