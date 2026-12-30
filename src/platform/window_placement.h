// SPDX-License-Identifier: MIT
// Pure persisted window placement validation (logical 96-DPI px).
#pragma once

#include <algorithm>

namespace lc::placement {

struct WindowPlacement {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    bool position_set = false;
    bool maximized = false;
};

inline int& clamp_int_ref(int& v, int lo, int hi)
{
    if (v < lo)
        v = lo;
    else if (v > hi)
        v = hi;
    return v;
}

inline WindowPlacement clamp_window_placement(WindowPlacement p, int work_left, int work_top,
                                              int work_right, int work_bottom, int min_w = 940,
                                              int min_h = 600)
{
    const int work_w = std::max(1, work_right - work_left);
    const int work_h = std::max(1, work_bottom - work_top);
    clamp_int_ref(p.w, min_w, 6000);
    clamp_int_ref(p.h, min_h, 4000);
    if (p.w > work_w)
        p.w = work_w;
    if (p.h > work_h)
        p.h = work_h;
    if (!p.position_set) {
        p.x = work_left + (work_w - p.w) / 2;
        p.y = work_top + (work_h - p.h) / 2;
        p.position_set = true;
    } else {
        p.x = std::clamp(p.x, work_left, std::max(work_left, work_right - p.w));
        p.y = std::clamp(p.y, work_top, std::max(work_top, work_bottom - p.h));
    }
    return p;
}

}  // namespace lc::placement
