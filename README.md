# Mullion

[![CI](https://github.com/GetQualified/mullion/actions/workflows/ci.yml/badge.svg)](https://github.com/GetQualified/mullion/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

Windows 11-style window snapping, top-edge **Snap Layouts**, and live-thumbnail **Snap Assist** for [Hyprland](https://hyprland.org/).

Works across any Hyprland Linux distribution (**Omarchy**, **Arch**, **CachyOS**, **NixOS**, **Fedora**) with zero desktop-shell lock-in.

---

## Preview

### Top-Edge Snap Layouts Bar & Translucent Preview
![Mullion Snap Layouts Bar](docs/snap-layouts.jpg)

### Live-Thumbnail Snap Assist
![Mullion Snap Assist](docs/snap-assist.jpg)

---

## Features

- **Edge & Corner Snapping:** Drag any window to the left/right edges (50%), any of the 4 corners (25% quadrants), or the very top edge to maximize.
- **Top-Center Snap Layouts Bar (6 templates):** Drag a window to the top center of any monitor to drop down 6 layout templates:
  `50 / 50` · `66 / 33` · `Thirds` · `Main + Stack` · `Quadrants (2×2)` · `25 / 50 / 25`
- **Live-Thumbnail Snap Assist:** After dropping a window into a multi-pane slot, click live Wayland window thumbnails (powered natively by `hyprland-toplevel-export-v1`) inside the next empty pane to fill the remaining slots automatically. Press `Esc` or click outside to skip.
- **Multi-Monitor & Fractional Scaling Native:** Follows your cursor across monitors with mixed scales and resolutions, moves windows cleanly across monitors/workspaces, and respects bars, notches, and Hyprland gaps.
- **Smart Window Handling:** Pull a snapped or maximized window away to restore its original floating size; dropping a tiled window into a snap zone automatically floats and snaps it.
- **Keyboard Dispatchers:** Optionally bind `hyprctl dispatch mullion <left|right|top-left|top-right|bottom-left|bottom-right|maximize|restore|layout L S>`.
- **Theme Aware:** Automatically reads Omarchy's active theme palette when installed, or falls back to a clean frosted dark theme on any Hyprland distro.

---

## Architecture

Mullion is a clean C++23 / CMake project with two lightweight components sharing a single geometry header ([`shared/layouts.hpp`](shared/layouts.hpp)):

1. **[`plugin/main.cpp`](plugin/main.cpp) (`mullion.so`)** — Native Hyprland plugin hooking Hyprland's drag controller for zero-latency tracking, snapping, and cross-monitor window management.
2. **[`overlay/main.cpp`](overlay/main.cpp) + [`overlay/capture.cpp`](overlay/capture.cpp) (`mullion-overlay`)** — Standalone GTK4 + `gtk4-layer-shell` Wayland daemon (~8 MB RAM) that renders the click-through morphing preview, top Snap Layouts bar, and interactive live-thumbnail Snap Assist picker.

---

## Dependencies

**Arch / Omarchy / CachyOS:**
```bash
sudo pacman -S --needed cmake pkgconf gtk4 gtk4-layer-shell wayland wayland-protocols cairo pango hyprland
```

**Fedora:**
```bash
sudo dnf install cmake pkgconf-pkg-config gtk4-devel gtk4-layer-shell-devel wayland-devel wayland-protocols-devel cairo-devel pango-devel hyprland-devel
```

---

## Install

```bash
git clone https://github.com/GetQualified/mullion.git
cd mullion
./scripts/install.sh
```

This builds both `mullion.so` and `mullion-overlay`, enables the `mullion-overlay.service` systemd user daemon, wires reboot persistence into your Hyprland config (`autostart.lua` or `hyprland.conf`), and loads Mullion immediately.

### Uninstall

```bash
./scripts/uninstall.sh
```

---

## Optional Keyboard Shortcuts

**Standard Hyprland (`~/.config/hypr/hyprland.conf`):**
```ini
bind = SUPER, Left,  mullion, left
bind = SUPER, Right, mullion, right
bind = SUPER, Up,    mullion, maximize
bind = SUPER, Down,  mullion, restore
```

**Omarchy (`~/.config/hypr/bindings.lua`):**
```lua
o.bind("SUPER + ALT + LEFT",  "Snap left",     "hyprctl dispatch mullion left")
o.bind("SUPER + ALT + RIGHT", "Snap right",    "hyprctl dispatch mullion right")
o.bind("SUPER + ALT + UP",    "Snap maximize", "hyprctl dispatch mullion maximize")
o.bind("SUPER + ALT + DOWN",  "Unsnap window", "hyprctl dispatch mullion restore")
```

---

## License

[MIT](LICENSE) © 2026 John Lane
