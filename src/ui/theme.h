#pragma once

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

class Canvas;

// Centralized Windows 11 Explorer/Fluent palette. Every literal lives in theme.cpp and is
// derived from the live Windows theme (AppsUseLightTheme), the user's system accent and a
// cached wallpaper tint for the Mica-like title strip. Paint code uses these tokens and
// blend_color only; raw RGB literals belong in theme.cpp and icon artwork.
struct Theme {
    bool dark = false;

    // Window / title strip / chrome bands.
    COLORREF title_left = 0;
    COLORREF title_mid = 0;
    COLORREF title_right = 0;
    COLORREF title_edge = 0;
    COLORREF bg = 0;            // window base / content surface
    COLORREF card = 0;          // cards
    COLORREF card_hover = 0;
    COLORREF border = 0;        // generic hairline border
    COLORREF card_border = 0;
    COLORREF chrome = 0;        // tinted navigation band
    COLORREF command_bar = 0;   // command bar band
    COLORREF status_bg = 0;     // status bar band
    COLORREF separator = 0;     // inner dividers

    // Controls, fields and segments.
    COLORREF control = 0;             // neutral control fill
    COLORREF control_border = 0;
    COLORREF control_focus_border = 0;
    COLORREF field_fill = 0;
    COLORREF field_focus_fill = 0;
    COLORREF field_underline = 0;
    COLORREF seg_bg = 0;
    COLORREF seg_selected = 0;
    COLORREF seg_selected_border = 0;

    // Text roles.
    COLORREF text = 0;
    COLORREF text2 = 0;
    COLORREF text3 = 0;
    COLORREF text_disabled = 0;
    COLORREF on_accent = 0;
    COLORREF title_text_active = 0;
    COLORREF title_text_inactive = 0;
    COLORREF cmd_text = 0;
    COLORREF cmd_icon = 0;
    COLORREF cmd_disabled_icon = 0;

    // Accent and interaction states.
    COLORREF accent = 0;
    COLORREF accent_hover = 0;
    COLORREF accent_pressed = 0;
    COLORREF hover = 0;
    COLORREF pressed = 0;
    COLORREF hover_strong = 0;
    COLORREF cmd_hover = 0;
    COLORREF cmd_sep = 0;
    COLORREF cmd_divider = 0;
    COLORREF focus_ring = 0;

    // Selection (accent-tinted fill + border derived from the system accent).
    COLORREF sel_fill = 0;
    COLORREF sel_border = 0;
    COLORREF sel_inactive_fill = 0;
    COLORREF sel_inactive_border = 0;

    // Menus (flat near-white / #2C2C2C surface, 1 px hairline border, accent checks/chevrons).
    COLORREF menu_bg = 0;
    COLORREF menu_border = 0;
    COLORREF menu_hover = 0;
    COLORREF menu_sep = 0;
    COLORREF menu_text = 0;
    COLORREF menu_disabled = 0;
    COLORREF menu_shortcut = 0;
    COLORREF menu_check = 0;
    COLORREF dialog_bg = 0;
    COLORREF dialog_border = 0;

    // Progress, status and misc.
    COLORREF track = 0;
    COLORREF thumb = 0;
    COLORREF good = 0;
    COLORREF warn = 0;
    COLORREF bad = 0;
    COLORREF scrollbar = 0;
    COLORREF scrollbar_hover = 0;

    // Win11 caption buttons.
    COLORREF caption_hover = 0;
    COLORREF caption_pressed = 0;
    COLORREF caption_close_hover = 0;
    COLORREF caption_close_pressed = 0;
    COLORREF caption_close_glyph = 0;
};

// Cached desktop wallpaper / system colorization samples (left/center/right thirds) that tint
// the title strip like Windows 11 Mica. Invalid = neutral accent-derived chrome only.
struct TitleTint {
    COLORREF left = 0;
    COLORREF mid = 0;
    COLORREF right = 0;
    bool valid = false;
};

// Pure palette derivation from the resolved dark/light mode, system accent color and optional
// cached wallpaper tint.
Theme make_theme(bool dark, COLORREF accent, const TitleTint& tint = TitleTint{});
// Reads the user's Windows accent/colorization color at runtime (registry -> DWM ->
// system highlight -> Win11 default fallback).
COLORREF system_accent_color();
// Samples the desktop wallpaper (WIC 3x1 downsample of SPI_GETDESKWALLPAPER ->
// TranscodedWallpaper -> DwmGetColorizationColor fallback). Cached; refresh only on system
// theme/colorization/wallpaper change notifications, never per paint.
TitleTint system_title_tint(bool refresh = false);
// theme_mode: 0 = follow system, 1 = light, 2 = dark.
Theme load_theme(int theme_mode = 0, bool refresh_system = false);
void apply_window_theme(HWND hwnd, const Theme& theme);

// Linear mix: t = 0 returns a, t = 1 returns b.
COLORREF blend_color(COLORREF a, COLORREF b, double t);

// Shared Win11 chrome painters (logical metrics scaled by dpi internally).
void paint_mica_strip(Canvas& canvas, const Theme& theme, int l, int t, int r, int b, int dpi);
// kind: 0 = minimize, 1 = maximize/restore, 2 = close.
void paint_caption_button(Canvas& canvas, const Theme& theme, const RECT& r, int kind,
                          bool hovered, bool pressed, bool maximized, int dpi);
