#include "gfx.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace {

inline uint32_t pixel_value(COLORREF color)
{
    return (static_cast<uint32_t>(GetRValue(color)) << 16) |
           (static_cast<uint32_t>(GetGValue(color)) << 8) |
           static_cast<uint32_t>(GetBValue(color));
}

} // namespace

Canvas::~Canvas()
{
    cleanup();
}

void Canvas::cleanup()
{
    if (text_target_) {
        text_release_render_target(text_target_);
        text_target_ = nullptr;
    }
    if (dc_) {
        if (old_bitmap_)
            SelectObject(dc_, old_bitmap_);
        if (bitmap_)
            DeleteObject(bitmap_);
        DeleteDC(dc_);
    }
    target_ = nullptr;
    dc_ = nullptr;
    bitmap_ = nullptr;
    old_bitmap_ = nullptr;
    pixels_ = nullptr;
    w_ = 0;
    h_ = 0;
}

bool Canvas::begin(HDC target, int width, int height, COLORREF background, int dpi)
{
    if (width <= 0 || height <= 0)
        return false;

    dpi_ = dpi > 0 ? dpi : 96;
    if (!dc_ || w_ != width || h_ != height) {
        cleanup();
        w_ = width;
        h_ = height;

        dc_ = CreateCompatibleDC(target);
        if (!dc_)
            return false;

        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = w_;
        info.bmiHeader.biHeight = -h_;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        bitmap_ = CreateDIBSection(target, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bitmap_) {
            cleanup();
            return false;
        }
        pixels_ = static_cast<uint32_t*>(bits);
        old_bitmap_ = SelectObject(dc_, bitmap_);
        text_target_ = text_create_render_target(dc_, w_, h_);
    }

    target_ = target;
    std::fill(pixels_, pixels_ + static_cast<size_t>(w_) * h_, pixel_value(background));
    return true;
}

void Canvas::end(int x, int y)
{
    if (!dc_) {
        cleanup();
        return;
    }
    GdiFlush();
    BitBlt(target_, x, y, w_, h_, dc_, 0, 0, SRCCOPY);
    target_ = nullptr;
}

void Canvas::discard()
{
    cleanup();
}

void Canvas::fill_rect(int l, int t, int r, int b, COLORREF color)
{
    l = std::max(l, 0);
    t = std::max(t, 0);
    r = std::min(r, w_);
    b = std::min(b, h_);
    if (r <= l || b <= t || !pixels_)
        return;

    GdiFlush();
    const uint32_t value = pixel_value(color);
    for (int y = t; y < b; ++y)
        std::fill(pixels_ + static_cast<size_t>(y) * w_ + l,
                  pixels_ + static_cast<size_t>(y) * w_ + r, value);
}

void Canvas::round_fill(int l, int t, int r, int b, int radius, COLORREF color)
{
    if (r <= l || b <= t || !pixels_)
        return;
    if (radius < 0)
        radius = 0;
    radius = std::min(radius, std::min((r - l) / 2, (b - t) / 2));
    if (radius == 0) {
        fill_rect(l, t, r, b, color);
        return;
    }

    GdiFlush();
    const int cr = GetRValue(color);
    const int cg = GetGValue(color);
    const int cb = GetBValue(color);

    const int y0 = std::max(t, 0);
    const int y1 = std::min(b, h_);
    const int x0 = std::max(l, 0);
    const int x1 = std::min(r, w_);

    const uint32_t solid = (static_cast<uint32_t>(cr) << 16) |
                           (static_cast<uint32_t>(cg) << 8) |
                           static_cast<uint32_t>(cb);
    const int corner_left = l + radius;
    const int corner_right = r - radius;
    const double radius_sq = static_cast<double>(radius) * radius;
    for (int y = y0; y < y1; ++y) {
        uint32_t* row = pixels_ + static_cast<size_t>(y) * w_;
        const int cy = y < t + radius ? t + radius : (y >= b - radius ? b - radius : -1);
        if (cy < 0) {
            std::fill(row + x0, row + x1, solid);
            continue;
        }
        const int mid_l = std::max(x0, std::min(corner_left, x1));
        const int mid_r = std::max(mid_l, std::min(corner_right, x1));
        if (mid_r > mid_l)
            std::fill(row + mid_l, row + mid_r, solid);
        for (int x = x0; x < x1; ++x) {
            if (x >= mid_l && x < mid_r)
                continue;
            const int cx = x < corner_left ? corner_left : corner_right;
            int cover = 0;
            for (int i = 0; i < 4; ++i) {
                for (int j = 0; j < 4; ++j) {
                    const double dx = x + (i + 0.5) / 4.0 - cx;
                    const double dy = y + (j + 0.5) / 4.0 - cy;
                    if (dx * dx + dy * dy <= radius_sq)
                        ++cover;
                }
            }
            if (cover == 16) {
                row[x] = solid;
                continue;
            }
            const uint32_t old = row[x];
            const int nr = (cr * cover + static_cast<int>((old >> 16) & 255) * (16 - cover)) / 16;
            const int ng = (cg * cover + static_cast<int>((old >> 8) & 255) * (16 - cover)) / 16;
            const int nb = (cb * cover + static_cast<int>(old & 255) * (16 - cover)) / 16;
            row[x] = (static_cast<uint32_t>(nr) << 16) |
                     (static_cast<uint32_t>(ng) << 8) |
                     static_cast<uint32_t>(nb);
        }
    }
}

void Canvas::fill_rect_top_right_round(int l, int t, int r, int b, int radius, COLORREF color)
{
    if (r <= l || b <= t || !pixels_)
        return;
    radius = std::max(0, std::min(radius, std::min(r - l, b - t)));
    if (radius == 0) {
        fill_rect(l, t, r, b, color);
        return;
    }
    GdiFlush();
    const int cr = GetRValue(color);
    const int cg = GetGValue(color);
    const int cb = GetBValue(color);
    const int y0 = std::max(t, 0);
    const int y1 = std::min(b, h_);
    const int x0 = std::max(l, 0);
    const int x1 = std::min(r, w_);
    const uint32_t solid = (static_cast<uint32_t>(cr) << 16) |
                           (static_cast<uint32_t>(cg) << 8) |
                           static_cast<uint32_t>(cb);
    const int corner_l = r - radius;
    const int corner_t = t + radius;
    const double radius_sq = static_cast<double>(radius) * radius;
    for (int y = y0; y < y1; ++y) {
        uint32_t* row = pixels_ + static_cast<size_t>(y) * w_;
        if (y >= corner_t || x1 <= x0)
            continue;  // handled by full fill below
        const int mid_r = std::max(x0, std::min(corner_l, x1));
        if (mid_r > x0)
            std::fill(row + x0, row + mid_r, solid);
        for (int x = std::max(x0, corner_l); x < x1; ++x) {
            int cover = 0;
            for (int i = 0; i < 4; ++i) {
                for (int j = 0; j < 4; ++j) {
                    const double dx = x + (i + 0.5) / 4.0 - corner_l;
                    const double dy = y + (j + 0.5) / 4.0 - corner_t;
                    if (dx >= 0.0 && dy <= 0.0 && dx * dx + dy * dy <= radius_sq)
                        ++cover;
                }
            }
            if (cover == 16) {
                row[x] = solid;
                continue;
            }
            const uint32_t old = row[x];
            const int nr = (cr * cover + static_cast<int>((old >> 16) & 255) * (16 - cover)) / 16;
            const int ng = (cg * cover + static_cast<int>((old >> 8) & 255) * (16 - cover)) / 16;
            const int nb = (cb * cover + static_cast<int>(old & 255) * (16 - cover)) / 16;
            row[x] = (static_cast<uint32_t>(nr) << 16) |
                     (static_cast<uint32_t>(ng) << 8) | static_cast<uint32_t>(nb);
        }
    }
    // Rows above the rounded corner band and columns left of the corner are
    // plain full-rect fill; fill_rect clips to the canvas.
    if (t + radius < b)
        fill_rect(l, std::max(t + radius, t), r, b, color);
    if (t < b)
        fill_rect(l, t, std::min(r, r - radius), std::min(b, t + radius), color);
}

void Canvas::boxed(int l, int t, int r, int b, int radius, COLORREF fill, COLORREF edge)
{
    if (r <= l || b <= t)
        return;
    round_fill(l, t, r, b, radius, edge);
    const int inner_radius = radius > 1 ? radius - 1 : 0;
    round_fill(l + 1, t + 1, r - 1, b - 1, inner_radius, fill);
}

void Canvas::ring(int l, int t, int r, int b, int radius, int thickness, COLORREF edge,
                  COLORREF fill)
{
    if (r <= l || b <= t)
        return;
    if (thickness < 1)
        thickness = 1;
    round_fill(l, t, r, b, radius, edge);
    const int inner_radius = radius > thickness ? radius - thickness : 0;
    round_fill(l + thickness, t + thickness, r - thickness, b - thickness, inner_radius, fill);
}

void Canvas::line(int x0, int y0, int x1, int y1, int thickness, COLORREF color)
{
    if (!pixels_ || thickness <= 0)
        return;
    const double half = std::max(0.5, thickness / 2.0);
    const double min_x = std::min(x0, x1) - half - 1.0;
    const double max_x = std::max(x0, x1) + half + 1.0;
    const double min_y = std::min(y0, y1) - half - 1.0;
    const double max_y = std::max(y0, y1) + half + 1.0;
    const int y_start = std::max(0, static_cast<int>(std::floor(min_y)));
    const int y_end = std::min(h_, static_cast<int>(std::ceil(max_y)) + 1);
    const int x_start = std::max(0, static_cast<int>(std::floor(min_x)));
    const int x_end = std::min(w_, static_cast<int>(std::ceil(max_x)) + 1);
    const int cr = GetRValue(color), cg = GetGValue(color), cb = GetBValue(color);
    const double dx = x1 - x0, dy = y1 - y0;
    const double len2 = dx * dx + dy * dy;
    for (int y = y_start; y < y_end; ++y) {
        uint32_t* row = pixels_ + static_cast<size_t>(y) * static_cast<size_t>(w_);
        const double py = y + 0.5;
        for (int x = x_start; x < x_end; ++x) {
            const double px = x + 0.5;
            if (px < std::min(x0, x1) - half || px > std::max(x0, x1) + half ||
                py < std::min(y0, y1) - half || py > std::max(y0, y1) + half)
                continue;
            int cover = 0;
            for (int sy = 0; sy < 4; ++sy) {
                for (int sx = 0; sx < 4; ++sx) {
                    const double qx = px - 0.5 + (sx + 0.5) / 4.0;
                    const double qy = py - 0.5 + (sy + 0.5) / 4.0;
                    double t = len2 > 0.0 ? ((qx - x0) * dx + (qy - y0) * dy) / len2 : 0.0;
                    t = std::clamp(t, 0.0, 1.0);
                    const double cx = x0 + t * dx, cy = y0 + t * dy;
                    const double ddx = qx - cx, ddy = qy - cy;
                    if (ddx * ddx + ddy * ddy <= half * half)
                        ++cover;
                }
            }
            if (cover <= 0)
                continue;
            if (cover >= 16) {
                row[x] = (static_cast<uint32_t>(cr) << 16) | (static_cast<uint32_t>(cg) << 8) |
                         static_cast<uint32_t>(cb);
                continue;
            }
            const uint32_t old = row[x];
            const int inv = 16 - cover;
            const int nr = (cr * cover + static_cast<int>((old >> 16) & 255) * inv) / 16;
            const int ng = (cg * cover + static_cast<int>((old >> 8) & 255) * inv) / 16;
            const int nb = (cb * cover + static_cast<int>(old & 255) * inv) / 16;
            row[x] = (static_cast<uint32_t>(nr) << 16) | (static_cast<uint32_t>(ng) << 8) |
                     static_cast<uint32_t>(nb);
        }
    }
}

void Canvas::text(const UiFont& font, const std::wstring& value, RECT rect, UINT format,
                  COLORREF color)
{
    if (!dc_ || !pixels_ || !text_target_)
        return;
    text_draw(text_target_, dc_, w_, h_, font, value, rect,
              format | DT_VCENTER | DT_SINGLELINE, color);
}

SIZE Canvas::text_size(const UiFont& font, const std::wstring& value)
{
    return text_measure(font, value);
}
