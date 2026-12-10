#pragma once
#include <d2d1.h>
#include <dwrite.h>
#include <cstdint>

namespace cr::ui {

inline D2D1_COLOR_F hex_color(uint32_t rgb, float alpha = 1.0f) {
    return D2D1::ColorF(
        ((rgb >> 16) & 0xFF) / 255.0f,
        ((rgb >> 8) & 0xFF) / 255.0f,
        (rgb & 0xFF) / 255.0f,
        alpha
    );
}

namespace colors {
    constexpr uint32_t CanvasBg       = 0xF6F8FB;
    constexpr uint32_t SidebarBg      = 0xEEF2F7;
    constexpr uint32_t Surface        = 0xFFFFFF;
    constexpr uint32_t SurfaceHover   = 0xFAFBFD;
    constexpr uint32_t SurfaceSubtle  = 0xF8FAFC;
    constexpr uint32_t Border         = 0xE2E8F0;
    constexpr uint32_t BorderStrong   = 0xCBD5E1;
    constexpr uint32_t Divider        = 0xEEF2F7;

    constexpr uint32_t TextPrimary    = 0x0F172A;
    constexpr uint32_t TextBody       = 0x1E293B;
    constexpr uint32_t TextSecondary  = 0x475569;
    constexpr uint32_t TextMuted      = 0x64748B;
    constexpr uint32_t TextSubtle     = 0x94A3B8;

    constexpr uint32_t Brand          = 0x0B6BCB;
    constexpr uint32_t BrandHover     = 0x0958A8;
    constexpr uint32_t BrandSoft      = 0xEFF6FF;
    constexpr uint32_t BrandBorder    = 0xBFDBFE;

    constexpr uint32_t Green          = 0x22C55E;
    constexpr uint32_t GreenDark      = 0x15803D;
    constexpr uint32_t GreenSoft      = 0xF0FDF4;
    constexpr uint32_t GreenBadge     = 0xDCFCE7;
    constexpr uint32_t GreenBorder    = 0xBBF7D0;

    constexpr uint32_t Red            = 0xEF4444;
    constexpr uint32_t RedHover       = 0xDC2626;
    constexpr uint32_t RedSoft        = 0xFEF2F2;
    constexpr uint32_t RedBadge       = 0xFEE2E2;
    constexpr uint32_t RedBorder      = 0xFECACA;

    constexpr uint32_t Amber          = 0xD9822B;
    constexpr uint32_t AmberSoft      = 0xFEF3C7;
    constexpr uint32_t AmberDark      = 0xB45309;
    constexpr uint32_t Olive          = 0xB7953B;
    constexpr uint32_t Teal           = 0x2B7A9E;
    constexpr uint32_t Purple         = 0x7C3AED;
    constexpr uint32_t PurpleSoft     = 0xF3E8FF;
    constexpr uint32_t SkyBlue        = 0x2589F5;

    constexpr uint32_t TrackBg        = 0xE8EEF5;
    constexpr uint32_t PillHover      = 0xDDE5F0;
    constexpr uint32_t SortInactive   = 0x94A3B8;
    constexpr uint32_t SortHover      = 0x64748B;
    constexpr uint32_t ToastBg        = 0x1E293B;
}

namespace layout {
    constexpr float SidebarWidth   = 212.0f;
    constexpr float PagePadX       = 32.0f;
    constexpr float PagePadY       = 26.0f;
    constexpr float CardRadius     = 12.0f;
    constexpr float ControlRadius  = 8.0f;
    constexpr float HomeMaxWidth   = 860.0f;
}

} // namespace cr::ui
