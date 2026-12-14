#pragma once

// ============================================================================
// mullion/shared/layouts.hpp
//
// Single source of truth for Snap Layout templates, top-edge drop-down bar
// dimensions, and pixel-exact hit testing. Included by both the Hyprland
// plugin (plugin/main.cpp) and the GTK4 overlay daemon (overlay/main.cpp)
// so visuals and hit boxes can never drift out of sync.
// ============================================================================

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

namespace mullion {

// Fractional rectangle inside a monitor's usable workarea (0.0 .. 1.0).
struct SlotFrac {
    double fx = 0.0;
    double fy = 0.0;
    double fw = 1.0;
    double fh = 1.0;

    bool operator==(const SlotFrac& o) const {
        return std::abs(fx - o.fx) < 1e-4 && std::abs(fy - o.fy) < 1e-4
            && std::abs(fw - o.fw) < 1e-4 && std::abs(fh - o.fh) < 1e-4;
    }
};

struct LayoutDef {
    const char*           id;
    const char*           label;
    std::vector<SlotFrac> slots;
};

struct Rect {
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;

    bool contains(double px, double py) const {
        return px >= x && px <= (x + w) && py >= y && py <= (y + h);
    }
};

struct BarHit {
    int layoutIdx = -1;
    int slotIdx   = -1;
};

// Tuning constants (in logical compositor pixels).
constexpr double EDGE_THRESHOLD_PX      = 16.0;
constexpr double CORNER_THRESHOLD_PX    = 96.0;
constexpr double TOP_BAR_TRIGGER_PX     = 22.0;
constexpr double TOP_MAXIMIZE_EDGE_PX   = 4.0;
constexpr double UNSNAP_DRAG_PX         = 12.0;

// Top-edge Snap Layouts drop-down bar dimensions.
constexpr double BAR_TOP_OFFSET_PX      = 8.0;
constexpr double BAR_PAD_X              = 16.0;
constexpr double BAR_PAD_Y              = 12.0;
constexpr double CARD_W                 = 84.0;
constexpr double CARD_H                 = 52.0;
constexpr double CARD_GAP               = 12.0;
constexpr double CARD_INNER_PAD         = 4.0;
constexpr double SLOT_VISUAL_GAP        = 4.0;
constexpr double BAR_HYSTERESIS_X       = 56.0;
constexpr double BAR_HYSTERESIS_BOTTOM  = 40.0;

inline const std::vector<LayoutDef>& snapLayouts() {
    static const std::vector<LayoutDef> kLayouts = {
        // 0: 50 / 50
        {"split-50-50", "50 / 50", {
            {0.0, 0.0, 0.5, 1.0},
            {0.5, 0.0, 0.5, 1.0},
        }},
        // 1: 66 / 33
        {"split-66-33", "66 / 33", {
            {0.0,       0.0, 2.0 / 3.0, 1.0},
            {2.0 / 3.0, 0.0, 1.0 / 3.0, 1.0},
        }},
        // 2: 3 equal columns
        {"thirds", "Thirds", {
            {0.0,       0.0, 1.0 / 3.0, 1.0},
            {1.0 / 3.0, 0.0, 1.0 / 3.0, 1.0},
            {2.0 / 3.0, 0.0, 1.0 / 3.0, 1.0},
        }},
        // 3: Left half + two stacked right quarters
        {"main-stack", "Main + Stack", {
            {0.0, 0.0, 0.5, 1.0},
            {0.5, 0.0, 0.5, 0.5},
            {0.5, 0.5, 0.5, 0.5},
        }},
        // 4: 4 quadrants (2x2)
        {"quadrants", "Quadrants", {
            {0.0, 0.0, 0.5, 0.5},
            {0.5, 0.0, 0.5, 0.5},
            {0.0, 0.5, 0.5, 0.5},
            {0.5, 0.5, 0.5, 0.5},
        }},
        // 5: 25 / 50 / 25 center focus
        {"center-focus", "25 / 50 / 25", {
            {0.0,  0.0, 0.25, 1.0},
            {0.25, 0.0, 0.50, 1.0},
            {0.75, 0.0, 0.25, 1.0},
        }},
    };
    return kLayouts;
}

// Compute the Snap Layouts bar rectangle inside a monitor's workarea.
inline Rect barRectForWorkarea(const Rect& work) {
    const auto&  layouts = snapLayouts();
    const double count   = static_cast<double>(layouts.size());
    const double totalW  = BAR_PAD_X * 2.0 + count * CARD_W + (count - 1.0) * CARD_GAP;
    const double totalH  = BAR_PAD_Y * 2.0 + CARD_H;
    return Rect{
        work.x + std::round((work.w - totalW) * 0.5),
        work.y + BAR_TOP_OFFSET_PX,
        totalW,
        totalH,
    };
}

// Hit-test a cursor point against the 6 layout cards and their individual slots.
inline BarHit hitTestBar(const Rect& bar, double cx, double cy) {
    if (!bar.contains(cx, cy))
        return {};

    const auto& layouts = snapLayouts();
    for (size_t li = 0; li < layouts.size(); ++li) {
        const double cardX = bar.x + BAR_PAD_X + static_cast<double>(li) * (CARD_W + CARD_GAP);
        const double cardY = bar.y + BAR_PAD_Y;
        const Rect   card{cardX, cardY, CARD_W, CARD_H};
        if (!card.contains(cx, cy))
            continue;

        const double innerX = cardX + CARD_INNER_PAD;
        const double innerY = cardY + CARD_INNER_PAD;
        const double innerW = CARD_W - CARD_INNER_PAD * 2.0;
        const double innerH = CARD_H - CARD_INNER_PAD * 2.0;

        // Clamp pointer inside inner card area so hovering the card border
        // smoothly selects the nearest slot instead of flickering.
        const double rx = std::clamp((cx - innerX) / innerW, 0.0, 0.9999);
        const double ry = std::clamp((cy - innerY) / innerH, 0.0, 0.9999);

        const auto& slots = layouts[li].slots;
        for (size_t si = 0; si < slots.size(); ++si) {
            const auto& s = slots[si];
            if (rx >= s.fx && rx <= (s.fx + s.fw) && ry >= s.fy && ry <= (s.fy + s.fh)) {
                return BarHit{static_cast<int>(li), static_cast<int>(si)};
            }
        }
        return BarHit{static_cast<int>(li), 0};
    }

    return {};
}

// Compute the pixel rectangle for a slot within a monitor workarea, honoring
// outer and inner Hyprland gaps cleanly.
inline Rect computeSlotRect(const Rect& work, const SlotFrac& slot,
                            double gapTop, double gapRight, double gapBottom, double gapLeft,
                            double gapIn) {
    const double usableX = work.x + gapLeft;
    const double usableY = work.y + gapTop;
    const double usableW = std::max(100.0, work.w - gapLeft - gapRight);
    const double usableH = std::max(100.0, work.h - gapTop - gapBottom);

    const double halfIn = gapIn * 0.5;
    const double padL   = slot.fx > 1e-4 ? halfIn : 0.0;
    const double padR   = (slot.fx + slot.fw) < (1.0 - 1e-4) ? halfIn : 0.0;
    const double padT   = slot.fy > 1e-4 ? halfIn : 0.0;
    const double padB   = (slot.fy + slot.fh) < (1.0 - 1e-4) ? halfIn : 0.0;

    return Rect{
        std::round(usableX + slot.fx * usableW + padL),
        std::round(usableY + slot.fy * usableH + padT),
        std::max(100.0, std::round(slot.fw * usableW - padL - padR)),
        std::max(80.0, std::round(slot.fh * usableH - padT - padB)),
    };
}

} // namespace mullion
