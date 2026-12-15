#pragma once

// ============================================================================
// mullion/shared/protocol.hpp
//
// Shared IPC socket path and lightweight JSON string escaping used between
// the Hyprland plugin and the standalone GTK4 overlay daemon.
// ============================================================================

#include <cstdlib>
#include <format>
#include <string>

namespace mullion {

inline std::string socketPath() {
    const char* runtimeDir = std::getenv("XDG_RUNTIME_DIR");
    const char* hyprSig    = std::getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!runtimeDir || !*runtimeDir || !hyprSig || !*hyprSig)
        return {};
    return std::format("{}/hypr/{}/mullion.sock", runtimeDir, hyprSig);
}

inline std::string workspaceZonesDir() {
    const char* runtimeDir = std::getenv("XDG_RUNTIME_DIR");
    const char* hyprSig    = std::getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!runtimeDir || !*runtimeDir || !hyprSig || !*hyprSig)
        return {};
    return std::format("{}/hypr/{}/mullion-ws", runtimeDir, hyprSig);
}

inline std::string jsonEscape(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (unsigned char c : input) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20)
                    out += std::format("\\u{:04x}", static_cast<unsigned>(c));
                else
                    out.push_back(static_cast<char>(c));
                break;
        }
    }
    return out;
}

} // namespace mullion
