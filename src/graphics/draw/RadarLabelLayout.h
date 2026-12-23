#pragma once

#include <vector>

namespace graphics
{

/** Screen rectangle, half-open: [x0, x1) x [y0, y1). */
struct LabelBox {
    int x0, y0, x1, y1;
};

inline bool boxesOverlap(const LabelBox &a, const LabelBox &b)
{
    return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1;
}

/** Place a w x h label beside the marker at (px, py) of half-size r: right, left, above, then below. */
inline bool placeLabel(int px, int py, int r, int w, int h, const LabelBox &bounds, const std::vector<LabelBox> &taken,
                       LabelBox &out)
{
    const LabelBox candidates[] = {
        {px + r + 2, py - h / 2, px + r + 2 + w, py - h / 2 + h},
        {px - r - 2 - w, py - h / 2, px - r - 2, py - h / 2 + h},
        {px - w / 2, py - r - 1 - h, px - w / 2 + w, py - r - 1},
        {px - w / 2, py + r + 2, px - w / 2 + w, py + r + 2 + h},
    };
    for (const LabelBox &c : candidates) {
        if (c.x0 < bounds.x0 || c.y0 < bounds.y0 || c.x1 > bounds.x1 || c.y1 > bounds.y1)
            continue;
        bool clear = true;
        for (const LabelBox &t : taken) {
            if (boxesOverlap(c, t)) {
                clear = false;
                break;
            }
        }
        if (clear) {
            out = c;
            return true;
        }
    }
    return false;
}

} // namespace graphics
