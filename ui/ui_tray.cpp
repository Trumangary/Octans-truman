#include "ui_tray.h"
#include "ui_theme.h"
#include "ui_glyphs.h"
#include "ui_brand.h"
#include "ui_fonts.h"
#include <stdio.h>

namespace octans_ui {

static constexpr UINT kSlotUidBase = 10;

/* Stable per-slot GUIDs so Windows 11 permanently remembers taskbar promotion once dragged out of '^' */
static GUID MakeSlotGuid(uint8_t slot_index) {
    GUID g = {
        0x7A4C9E10u,
        0x3B2Fu,
        0x4E81u,
        { 0x9Du, 0x20u, 0x4Fu, 0x61u, 0x8Cu, 0x10u, 0x01u, slot_index }
    };
    return g;
}

struct TraySlot {
    bool active = false;
    bool use_guid = false;
    UINT uid = 0;
    GUID guid = {};
    char device_id[64] = {};
    HICON hicon = nullptr;
    /* Render signature to avoid redundant GDI/D2D redraws and taskbar flicker */
    int sig_kind = -1;
    int sig_pct = -99;
    int sig_pwr = -1;
    int sig_low = -1;
    int sig_style = -1;
    int sig_size = -1;
    int sig_dark = -1;
    int sig_px = 0;
    wchar_t last_tip[128] = {};
};

struct TrayContext {
    HWND host_hwnd = nullptr;
    /* Slot 0 is the primary/first pinned device (and fallback when 0 devices exist).
     * Slots 1..MAX_DEVICES-1 hold additional simultaneously pinned devices. */
    TraySlot slots[MAX_DEVICES];
    ComPtr<ID2D1Factory> d2d_factory;
    ComPtr<IDWriteFactory> dwrite_factory;
    ComPtr<ID2D1StrokeStyle> round_stroke;
};

static TrayContext g_tray;

static bool DetectTaskbarDarkMode() {
    DWORD value = 0;
    DWORD size = sizeof(value);
    LONG rc = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"SystemUsesLightTheme",
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &size
    );
    if (rc == ERROR_SUCCESS) {
        return value == 0;
    }
    return DetectSystemDarkMode();
}

static UINT GetTaskbarDpi() {
    HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (taskbar) {
        return GetWindowDpiSafe(taskbar);
    }
    return GetWindowDpiSafe(g_tray.host_hwnd);
}

/* Render at high-res 32/40/48px edge-to-edge so Windows 11 notification area scales
 * crisply to fill the maximum tray icon footprint without dead outer margins. */
static int GetTrayIconPx(UINT dpi) {
    if (dpi >= 168) return 48;
    if (dpi >= 132) return 40;
    return 32;
}

static bool EnsureTrayFactories() {
    if (!g_tray.d2d_factory) {
        D2D1_FACTORY_OPTIONS opts = {};
        if (FAILED(D2D1CreateFactory(
                D2D1_FACTORY_TYPE_SINGLE_THREADED,
                __uuidof(ID2D1Factory),
                &opts,
                g_tray.d2d_factory.PutVoid()))) {
            return false;
        }
    }
    if (!g_tray.round_stroke) {
        D2D1_STROKE_STYLE_PROPERTIES props = {};
        props.startCap = D2D1_CAP_STYLE_ROUND;
        props.endCap = D2D1_CAP_STYLE_ROUND;
        props.dashCap = D2D1_CAP_STYLE_ROUND;
        props.lineJoin = D2D1_LINE_JOIN_ROUND;
        props.miterLimit = 10.0f;
        props.dashStyle = D2D1_DASH_STYLE_SOLID;
        g_tray.d2d_factory->CreateStrokeStyle(props, nullptr, 0, g_tray.round_stroke.Put());
    }
    if (!g_tray.dwrite_factory) {
        DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown **>(g_tray.dwrite_factory.Put())
        );
    }
    return true;
}

/* Convert Direct2D premultiplied BGRA pixels -> Win32 HICON straight (un-premultiplied) BGRA.
 * Prevents Explorer's Shell_NotifyIconW from turning semi-transparent light colors into dark grey! */
static void UnpremultiplyBgra(void *bits, int w, int h) {
    auto *px = static_cast<uint8_t *>(bits);
    size_t count = static_cast<size_t>(w) * static_cast<size_t>(h);
    for (size_t i = 0; i < count; ++i) {
        uint8_t a = px[3];
        if (a > 0 && a < 255) {
            uint32_t b = (static_cast<uint32_t>(px[0]) * 255u + (a / 2u)) / a;
            uint32_t g = (static_cast<uint32_t>(px[1]) * 255u + (a / 2u)) / a;
            uint32_t r = (static_cast<uint32_t>(px[2]) * 255u + (a / 2u)) / a;
            px[0] = static_cast<uint8_t>(b > 255u ? 255u : b);
            px[1] = static_cast<uint8_t>(g > 255u ? 255u : g);
            px[2] = static_cast<uint8_t>(r > 255u ? 255u : r);
        }
        px += 4;
    }
}

/* Render maximum-radius transparent-interior crisp anti-aliased D2D tray icon -> HICON.
 * Supports:
 *   - TRAY_STYLE_RING_GLYPH  : Full-bleed circular battery ring + centered panel-style white device icon
 *   - TRAY_STYLE_ICON_NUMBER : Split-stack top device icon (+ charging bolt) + bottom bold colored battery number */
static HICON RenderTrayIcon(
    const octans_device_view_t *dev,
    TrayStyle style,
    float tray_scale,
    int icon_px,
    bool tb_dark
) {
    if (!EnsureTrayFactories()) return nullptr;
    if (icon_px < 16) icon_px = 16;
    if (icon_px > 64) icon_px = 64;
    float s = ClampF(tray_scale, 0.0f, kMaxTrayScale);
    float s01 = ClampF(s, 0.0f, 1.0f);
    float s_extra = ClampF((s - 1.0f) / (kMaxTrayScale - 1.0f), 0.0f, 1.0f);

    ThemePalette pal = GetThemePalette(tb_dark);

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = icon_px;
    bmi.bmiHeader.biHeight = -icon_px; /* top-down DIB */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *bits = nullptr;
    HDC screen_dc = GetDC(nullptr);
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    HBITMAP color_bmp = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (screen_dc) ReleaseDC(nullptr, screen_dc);

    if (!mem_dc || !color_bmp || !bits) {
        if (color_bmp) DeleteObject(color_bmp);
        if (mem_dc) DeleteDC(mem_dc);
        return nullptr;
    }

    memset(bits, 0, static_cast<size_t>(icon_px) * static_cast<size_t>(icon_px) * 4u);
    HGDIOBJ old_bmp = SelectObject(mem_dc, color_bmp);

    D2D1_RENDER_TARGET_PROPERTIES rt_props = {};
    rt_props.type = D2D1_RENDER_TARGET_TYPE_SOFTWARE;
    rt_props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    rt_props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    rt_props.dpiX = 96.0f;
    rt_props.dpiY = 96.0f;
    rt_props.usage = D2D1_RENDER_TARGET_USAGE_NONE;
    rt_props.minLevel = D2D1_FEATURE_LEVEL_DEFAULT;

    ComPtr<ID2D1DCRenderTarget> rt;
    HRESULT hr = g_tray.d2d_factory->CreateDCRenderTarget(&rt_props, rt.Put());
    if (SUCCEEDED(hr)) {
        RECT rc = { 0, 0, icon_px, icon_px };
        hr = rt->BindDC(mem_dc, &rc);
        if (SUCCEEDED(hr)) {
            rt->BeginDraw();
            rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
            /* Pure 100% transparent background — ZERO grey circle! */
            rt->Clear(MakeColor(0.0f, 0.0f, 0.0f, 0.0f));

            float sz = static_cast<float>(icon_px);
            float cx = sz * 0.5f;
            float cy = sz * 0.5f;

            if (!dev) {
                /* 0 pinned devices or no device detected: standalone transparent Octans Logo. */
                float logo_r = (s <= 1.0f)
                    ? (sz * LerpF(0.38f, 0.48f, s01))
                    : (sz * LerpF(0.48f, 0.50f, s_extra));
                DrawOctansLogo(
                    g_tray.d2d_factory.Get(),
                    rt.Get(),
                    cx, cy,
                    logo_r,
                    tb_dark,
                    true,
                    1.0f,
                    1.0f
                );
            } else if (style == TRAY_STYLE_GAUGE) {
                /* =====================================================================
                 * SCHEME 4 (Gauge, Default): Outline device glyph on top + a horizontal
                 * battery bar gauge underneath. The bar length *is* the charge level and
                 * the fill follows the familiar green / amber / red severity ramp, so the
                 * state is readable at tray-icon size without any text.
                 * ===================================================================== */
                bool offline = (dev->power_state == OCTANS_PWR_OFFLINE || dev->battery_percent < 0);
                bool charging = (dev->power_state == OCTANS_PWR_CHARGING);
                bool full = (dev->power_state == OCTANS_PWR_FULL);
                float pct = offline
                    ? 0.0f
                    : ClampF(static_cast<float>(dev->battery_percent) / 100.0f, 0.0f, 1.0f);

                /* --- bar geometry: bottom band, inset from the icon edges --- */
                float bar_h = sz * LerpF(0.160f, 0.190f, s01);
                if (s_extra > 0.0f) bar_h = sz * LerpF(0.190f, 0.210f, s_extra);
                if (bar_h < 3.4f) bar_h = 3.4f;
                float bar_w = sz * LerpF(0.80f, 0.92f, s01);
                if (s_extra > 0.0f) bar_w = sz * LerpF(0.92f, 0.97f, s_extra);
                float bar_l = (sz - bar_w) * 0.5f;
                float bar_b = sz - sz * LerpF(0.100f, 0.030f, s01);
                if (s_extra > 0.0f) bar_b = sz;
                float bar_t = bar_b - bar_h;
                float bar_r = bar_h * 0.5f;

                /* --- glyph area: everything above the bar, vertically centred --- */
                float glyph_top = sz * 0.010f;
                float glyph_bot = bar_t - sz * LerpF(0.080f, 0.055f, s01);
                if (glyph_bot - glyph_top < sz * 0.34f) glyph_bot = glyph_top + sz * 0.34f;
                float glyph_cy = (glyph_top + glyph_bot) * 0.5f;
                float avail_h = glyph_bot - glyph_top;

                /* Height of each glyph in the 48-unit viewBox expressed in units of half_size,
                 * so the drawing never collides with the bar underneath. */
                float v_ratio = 1.55f;
                switch (dev->kind) {
                    case OCTANS_DEV_MOUSE:    v_ratio = 1.60f; break;
                    case OCTANS_DEV_KEYBOARD: v_ratio = 1.00f; break;
                    case OCTANS_DEV_HEADSET:  v_ratio = 1.35f; break;
                    case OCTANS_DEV_EARBUDS:  v_ratio = 1.40f; break;
                    case OCTANS_DEV_GAMEPAD:  v_ratio = 1.15f; break;
                    case OCTANS_DEV_SPEAKER:  v_ratio = 1.45f; break;
                    case OCTANS_DEV_STYLUS:   v_ratio = 1.55f; break;
                    default:                  v_ratio = 1.55f; break;
                }
                float glyph_half = sz * LerpF(0.360f, 0.430f, s01);
                if (s_extra > 0.0f) glyph_half = sz * LerpF(0.430f, 0.470f, s_extra);
                float h_limited = avail_h / v_ratio;
                if (h_limited < glyph_half) glyph_half = h_limited;

                D2D1_COLOR_F ink = IsDeviceMuted(*dev)
                    ? (tb_dark ? HexColor(0xAEAEB2, 0.78f) : HexColor(0x636366, 0.85f))
                    : (tb_dark ? HexColor(0xFFFFFF, 0.97f) : HexColor(0x1C1C1E, 0.94f));
                ComPtr<ID2D1SolidColorBrush> ink_brush;
                rt->CreateSolidColorBrush(ink, ink_brush.Put());
                if (ink_brush) {
                    DrawDeviceGlyph(
                        g_tray.d2d_factory.Get(),
                        rt.Get(),
                        ink_brush.Get(),
                        dev->kind,
                        cx, glyph_cy,
                        glyph_half,
                        true
                    );
                }

                /* --- track + fill --- */
                D2D1_COLOR_F track_col = tb_dark
                    ? MakeColor(1.0f, 1.0f, 1.0f, 0.32f)
                    : MakeColor(0.0f, 0.0f, 0.0f, 0.28f);
                ComPtr<ID2D1SolidColorBrush> track_brush;
                rt->CreateSolidColorBrush(track_col, track_brush.Put());
                if (track_brush) {
                    rt->FillRoundedRectangle(
                        MakeRoundedRect(MakeRect(bar_l, bar_t, bar_l + bar_w, bar_b), bar_r, bar_r),
                        track_brush.Get()
                    );
                }

                D2D1_COLOR_F fill_col;
                if (offline) {
                    fill_col = tb_dark ? HexColor(0x8E8E93, 0.55f) : HexColor(0x8E8E93, 0.65f);
                } else if (charging || full) {
                    fill_col = HexColor(0x30D158, 1.0f);
                } else if (dev->battery_percent <= 20) {
                    fill_col = HexColor(0xFF3B30, 1.0f);
                } else if (dev->battery_percent <= 40) {
                    fill_col = HexColor(0xFF9F0A, 1.0f);
                } else {
                    fill_col = tb_dark ? HexColor(0x64D2FF, 1.0f) : HexColor(0x0A84FF, 1.0f);
                }
                ComPtr<ID2D1SolidColorBrush> fill_brush;
                rt->CreateSolidColorBrush(fill_col, fill_brush.Put());
                if (fill_brush && pct > 0.0f) {
                    float fill_w = bar_w * pct;
                    /* Guarantee a legible stub at 1..5% instead of a hairline sliver */
                    float min_w = bar_h * 1.5f;
                    if (fill_w < min_w) fill_w = min_w;
                    rt->FillRoundedRectangle(
                        MakeRoundedRect(MakeRect(bar_l, bar_t, bar_l + fill_w, bar_b), bar_r, bar_r),
                        fill_brush.Get()
                    );
                }

                /* --- charging bolt, stamped inside the right end of the bar. Drawn twice (a light
                 * halo underneath, the ink stroke on top) so it stays legible both over the green
                 * fill and over the empty track — a single flat glyph disappears at 16px. --- */
                if (charging) {
                    float bh = bar_h * 1.15f;
                    float bx = bar_l + bar_w - bar_h * 1.30f;
                    float by = (bar_t + bar_b) * 0.5f;
                    ComPtr<ID2D1SolidColorBrush> halo_b, core_b;
                    rt->CreateSolidColorBrush(
                        tb_dark ? HexColor(0x000000, 0.55f) : HexColor(0xFFFFFF, 0.90f),
                        halo_b.Put()
                    );
                    rt->CreateSolidColorBrush(
                        tb_dark ? HexColor(0xFFFFFF, 1.0f) : HexColor(0x101012, 0.95f),
                        core_b.Put()
                    );
                    if (halo_b) DrawLightningBolt(g_tray.d2d_factory.Get(), rt.Get(), halo_b.Get(), bx, by, bh);
                    if (core_b) DrawLightningBolt(g_tray.d2d_factory.Get(), rt.Get(), core_b.Get(), bx, by, bh * 0.70f);
                }
            } else if (style == TRAY_STYLE_OCTANS) {
                /* =====================================================================
                 * SCHEME 1 (Octans, Default): Full-bleed Liquid Silhouette Fill
                 * Static smooth 3-stop translucent gradient matching octans_liquid_battery_kit.
                 * ===================================================================== */
                float pct = (dev->battery_percent >= 0)
                    ? ClampF(static_cast<float>(dev->battery_percent) / 100.0f, 0.0f, 1.0f)
                    : 0.0f;
                LiquidGradientColors lc = GetDeviceLiquidColors(*dev, pal);
                D2D1_COLOR_F trk_col  = tb_dark
                    ? MakeColor(1.0f, 1.0f, 1.0f, 0.28f)
                    : MakeColor(0.08f, 0.12f, 0.18f, 0.24f);
                D2D1_COLOR_F det_col  = tb_dark
                    ? HexColor(0x18181A, 0.96f)
                    : HexColor(0xFFFFFF, 0.96f);

                /* 48x48 viewBox has ~5px..12px inner padding depending on peripheral kind;
                 * boost sil_sz cleanly so at s=0.50 the actual device silhouette spans ~90% of sz! */
                bool is_wide_sil = (dev->kind == OCTANS_DEV_KEYBOARD || dev->kind == OCTANS_DEV_GAMEPAD);
                float base_50 = is_wide_sil ? 1.12f : 1.22f;
                float sil_ratio = (s01 <= 0.50f)
                    ? LerpF(base_50 * 0.78f, base_50, s01 * 2.0f)
                    : LerpF(base_50, base_50 * 1.08f, (s01 - 0.50f) * 2.0f);
                if (s_extra > 0.0f) {
                    float sil_max = is_wide_sil ? 1.28f : 1.36f;
                    sil_ratio = LerpF(base_50 * 1.08f, sil_max, s_extra);
                }
                float sil_sz = sz * sil_ratio;
                DrawLiquidSilhouetteGlyph(
                    g_tray.d2d_factory.Get(),
                    rt.Get(),
                    g_tray.round_stroke.Get(),
                    dev->kind,
                    cx, cy,
                    sil_sz,
                    pct,
                    lc.top, lc.mid, lc.bot, lc.wave_back,
                    trk_col,
                    det_col,
                    -1.0f,
                    1.0f
                );

                if (dev->power_state == OCTANS_PWR_CHARGING) {
                    float br = sz * 0.20f;
                    float bx = sz - br - 0.5f;
                    float by = sz - br - 0.5f;
                    ComPtr<ID2D1SolidColorBrush> bg_b, bolt_b;
                    rt->CreateSolidColorBrush(
                        tb_dark ? HexColor(0x18181A, 0.98f) : HexColor(0xFFFFFF, 0.98f),
                        bg_b.Put()
                    );
                    rt->CreateSolidColorBrush(lc.mid, bolt_b.Put());
                    if (bg_b) rt->FillEllipse(MakeEllipse(bx, by, br, br), bg_b.Get());
                    if (bolt_b) DrawLightningBolt(g_tray.d2d_factory.Get(), rt.Get(), bolt_b.Get(), bx, by, br * 0.88f);
                }
            } else if (style == TRAY_STYLE_PULSAR && g_tray.dwrite_factory) {
                /* =====================================================================
                 * SCHEME 3 (Pulsar): High-impact full-bleed device icon + large bold digits
                 * Scale calibrated so previous 100% becomes new 0%; 50% (default) & 100%
                 * fill the taskbar slot boldly with exact IDWriteTextLayout cap-height
                 * placement guaranteeing >= 1px clean separator (ZERO overlap!).
                 * ===================================================================== */
                D2D1_COLOR_F glyph_ink = IsDeviceMuted(*dev)
                    ? (tb_dark ? HexColor(0xAEAEB2, 0.72f) : HexColor(0x636366, 0.78f))
                    : (tb_dark ? HexColor(0xFFFFFF, 0.99f) : HexColor(0x141416, 0.98f));
                D2D1_COLOR_F num_col = GetDeviceAccentColor(*dev, pal, TRAY_STYLE_PULSAR);
                if (!tb_dark && !IsDeviceMuted(*dev) && dev->battery_percent >= 0) {
                    if (dev->power_state == OCTANS_PWR_CHARGING || dev->power_state == OCTANS_PWR_FULL || dev->battery_percent > 40) {
                        num_col = HexColor(0x149B38, 1.0f);
                    } else if (dev->is_low_battery || dev->battery_percent <= 10) {
                        num_col = HexColor(0xDC2620, 1.0f);
                    } else {
                        num_col = HexColor(0xD97706, 1.0f);
                    }
                }

                ComPtr<ID2D1SolidColorBrush> ink_brush, num_brush;
                rt->CreateSolidColorBrush(glyph_ink, ink_brush.Put());
                rt->CreateSolidColorBrush(num_col, num_brush.Put());

                bool is_tall = (dev->kind == OCTANS_DEV_MOUSE ||
                                dev->kind == OCTANS_DEV_SPEAKER ||
                                dev->kind == OCTANS_DEV_STYLUS ||
                                dev->kind == OCTANS_DEV_EARBUDS);
                bool is_headset = (dev->kind == OCTANS_DEV_HEADSET);

                float top_pad = LerpF(sz * 0.020f, 0.0f, ClampF(s01 * 1.6f, 0.0f, 1.0f));
                float target_icon_h = is_tall
                    ? LerpF(sz * 0.485f, sz * 0.496f, s01)
                    : (is_headset ? LerpF(sz * 0.480f, sz * 0.494f, s01)
                                  : LerpF(sz * 0.470f, sz * 0.496f, s01));
                if (s_extra > 0.0f) {
                    target_icon_h += 0.018f * sz * s_extra;
                }

                float g_half = 0.0f;
                float visual_half_h = 0.0f;
                float sx_icon = 1.0f;
                if (is_tall) {
                    g_half = target_icon_h / 2.10f;
                    visual_half_h = target_icon_h * 0.5f;
                    sx_icon = (dev->kind == OCTANS_DEV_MOUSE)
                        ? ((s01 <= 0.50f) ? LerpF(1.26f, 1.40f, s01 * 2.0f) : LerpF(1.40f, 1.52f, (s01 - 0.50f) * 2.0f))
                        : LerpF(1.06f, 1.24f, s01);
                    if (s_extra > 0.0f) {
                        sx_icon = (dev->kind == OCTANS_DEV_MOUSE)
                            ? LerpF(1.52f, 1.72f, s_extra)
                            : LerpF(1.24f, 1.38f, s_extra);
                    }
                } else if (is_headset) {
                    g_half = target_icon_h / 1.78f;
                    visual_half_h = target_icon_h * 0.5f;
                    sx_icon = (s01 <= 0.50f) ? LerpF(1.08f, 1.24f, s01 * 2.0f) : LerpF(1.24f, 1.38f, (s01 - 0.50f) * 2.0f);
                    if (s_extra > 0.0f) {
                        sx_icon = LerpF(1.38f, 1.54f, s_extra);
                    }
                } else {
                    float h_fac = (dev->kind == OCTANS_DEV_GAMEPAD) ? 1.52f : 1.38f;
                    g_half = target_icon_h / h_fac;
                    float max_g_half = sz * LerpF(0.395f, 0.480f, s01);
                    if (s_extra > 0.0f) {
                        max_g_half = sz * LerpF(0.480f, 0.498f, s_extra);
                    }
                    if (g_half > max_g_half) g_half = max_g_half;
                    visual_half_h = (g_half * h_fac) * 0.5f;
                    sx_icon = (s01 <= 0.50f) ? LerpF(1.02f, 1.12f, s01 * 2.0f) : LerpF(1.12f, 1.20f, (s01 - 0.50f) * 2.0f);
                    if (s_extra > 0.0f) {
                        sx_icon = LerpF(1.20f, 1.34f, s_extra);
                    }
                }

                float g_cy = top_pad + visual_half_h;
                float icon_bottom = g_cy + visual_half_h;

                if (ink_brush) {
                    D2D1_MATRIX_3X2_F prev_xf = {};
                    rt->GetTransform(&prev_xf);
                    float eff_half_w = g_half * sx_icon;
                    float max_half_w = sz * LerpF(0.485f, 0.498f, s_extra);
                    if (eff_half_w > max_half_w && g_half > 0.1f) {
                        sx_icon = max_half_w / g_half;
                    }
                    rt->SetTransform(MatrixScaleTranslate(sx_icon, 1.0f, cx, g_cy, 0.0f, 0.0f));
                    DrawDeviceGlyph(g_tray.d2d_factory.Get(), rt.Get(), ink_brush.Get(), dev->kind, cx, g_cy, g_half, true);
                    rt->SetTransform(prev_xf);
                }

                if (dev->power_state == OCTANS_PWR_CHARGING && num_brush) {
                    float br = sz * LerpF(0.135f, 0.160f, s01);
                    if (s_extra > 0.0f) {
                        br = sz * LerpF(0.160f, 0.172f, s_extra);
                    }
                    float bx = sz - br - 0.25f;
                    float by = g_cy + visual_half_h * 0.08f;
                    if (by + br > icon_bottom) by = icon_bottom - br;
                    ComPtr<ID2D1SolidColorBrush> bg_b;
                    rt->CreateSolidColorBrush(
                        tb_dark ? HexColor(0x18181A, 0.96f) : HexColor(0xFFFFFF, 0.96f),
                        bg_b.Put()
                    );
                    if (bg_b) rt->FillEllipse(MakeEllipse(bx, by, br, br), bg_b.Get());
                    DrawLightningBolt(g_tray.d2d_factory.Get(), rt.Get(), num_brush.Get(), bx, by, br * 0.88f);
                }

                wchar_t num_buf[8] = {};
                if (dev->power_state == OCTANS_PWR_OFFLINE || dev->battery_percent < 0) {
                    wcscpy(num_buf, L"--");
                } else {
                    _snwprintf(num_buf, 7, L"%d", static_cast<int>(dev->battery_percent));
                }
                UINT32 nlen = static_cast<UINT32>(wcslen(num_buf));

                /* Exact baseline-aligned digit band below icon_bottom with guaranteed >= 1.35px blank separator */
                float gap_px = (s_extra > 0.0f)
                    ? LerpF(sz * 0.062f, sz * 0.044f, s_extra)
                    : LerpF(sz * 0.095f, sz * 0.062f, s01);
                float min_gap = (s_extra > 0.0f) ? 1.35f : 1.95f;
                if (gap_px < min_gap) gap_px = min_gap;
                float want_top = icon_bottom + gap_px;
                float want_bot = sz - LerpF(sz * 0.025f, 0.25f, s01);
                if (s_extra > 0.0f) {
                    want_bot = sz - LerpF(0.25f, 0.0f, s_extra);
                }
                float want_h = want_bot - want_top;
                if (want_h < 8.0f) want_h = 8.0f;

                float font_sz = want_h / 0.725f;
                if (font_sz < 11.0f) font_sz = 11.0f;

                ComPtr<IDWriteTextFormat> fmt;
                if (num_brush && CreateOctansDigitFormat(g_tray.dwrite_factory.Get(), DWRITE_FONT_WEIGHT_BLACK, font_sz, fmt)) {
                    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                    fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

                    ComPtr<IDWriteTextLayout> layout;
                    if (SUCCEEDED(g_tray.dwrite_factory->CreateTextLayout(num_buf, nlen, fmt.Get(), sz * 3.0f, sz * 2.0f, layout.Put()))) {
                        DWRITE_TEXT_METRICS tm = {};
                        DWRITE_LINE_METRICS lm = {};
                        UINT32 lc = 0;
                        layout->GetMetrics(&tm);
                        layout->GetLineMetrics(&lm, 1, &lc);

                        float nat_w = (tm.width > 1.0f) ? tm.width : (font_sz * 0.9f);
                        float baseline = (lc > 0 && lm.baseline > 1.0f) ? lm.baseline : (font_sz * 0.85f);

                        float target_w_frac = 0.74f;
                        if (nlen >= 3) {
                            target_w_frac = (s01 <= 0.50f) ? LerpF(0.78f, 0.90f, s01 * 2.0f) : LerpF(0.90f, 0.96f, (s01 - 0.50f) * 2.0f);
                            if (s_extra > 0.0f) target_w_frac = LerpF(0.96f, 0.99f, s_extra);
                        } else if (nlen == 2) {
                            target_w_frac = (s01 <= 0.50f) ? LerpF(0.64f, 0.77f, s01 * 2.0f) : LerpF(0.77f, 0.88f, (s01 - 0.50f) * 2.0f);
                            if (s_extra > 0.0f) target_w_frac = LerpF(0.88f, 0.98f, s_extra);
                        } else {
                            target_w_frac = (s01 <= 0.50f) ? LerpF(0.36f, 0.45f, s01 * 2.0f) : LerpF(0.45f, 0.54f, (s01 - 0.50f) * 2.0f);
                            if (s_extra > 0.0f) target_w_frac = LerpF(0.54f, 0.66f, s_extra);
                        }
                        float max_sx_num = LerpF(1.24f, 1.48f, s_extra);
                        float sx_num = ClampF((sz * target_w_frac) / nat_w, 0.62f, max_sx_num);
                        float sy_num = LerpF(1.0f, 1.06f, s_extra);
                        float draw_x = cx - nat_w * 0.5f - tm.left;
                        float draw_y = want_bot - baseline;

                        D2D1_MATRIX_3X2_F prev_xf = {};
                        rt->GetTransform(&prev_xf);
                        rt->SetTransform(MatrixScaleTranslate(sx_num, sy_num, cx, want_bot, 0.0f, 0.0f));
                        rt->DrawTextLayout(MakePt(draw_x, draw_y), layout.Get(), num_brush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);

                        /* Purely horizontal micro-bolding (+0.0px vertical height -> zero overlap!) */
                        float bold_dx = (s_extra > 0.0f)
                            ? (LerpF(0.46f, 0.72f, s_extra) * (sz / 32.0f))
                            : (LerpF(0.16f, 0.46f, s01) * (sz / 32.0f));
                        if (bold_dx >= 0.18f) {
                            rt->DrawTextLayout(MakePt(draw_x - bold_dx, draw_y), layout.Get(), num_brush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
                            rt->DrawTextLayout(MakePt(draw_x + bold_dx, draw_y), layout.Get(), num_brush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
                        }
                        rt->SetTransform(prev_xf);
                    }
                }
            } else {
                /* =====================================================================
                 * SCHEME 2 (Nebula): Classic Circular Battery Ring + Sleek Outline Icon
                 * Outer ring pushed cleanly outward + inner glyph ratio tuned so there
                 * is a crisp hairline clearance with ZERO ring-to-icon overlap!
                 * ===================================================================== */
                float radius_ratio = (s01 <= 0.50f)
                    ? LerpF(0.435f, 0.500f, s01 * 2.0f)
                    : 0.500f;
                float stroke_ratio = (s01 <= 0.50f)
                    ? LerpF(0.072f, 0.086f, s01 * 2.0f)
                    : LerpF(0.086f, 0.104f, (s01 - 0.50f) * 2.0f);
                if (s_extra > 0.0f) {
                    stroke_ratio = LerpF(0.104f, 0.126f, s_extra);
                }
                float stroke = sz * stroke_ratio;
                if (stroke < 2.1f) stroke = 2.1f;
                float edge_inset = (s01 <= 0.50f)
                    ? LerpF(0.48f, 0.42f, s01 * 2.0f)
                    : LerpF(0.42f, 0.36f, (s01 - 0.50f) * 2.0f);
                if (s_extra > 0.0f) {
                    edge_inset = LerpF(0.36f, 0.28f, s_extra);
                }
                float radius = (sz * radius_ratio) - (stroke * edge_inset);
                float inner_r = radius - (stroke * 0.5f);

                D2D1_COLOR_F track_col = tb_dark
                    ? MakeColor(1.0f, 1.0f, 1.0f, 0.24f)
                    : MakeColor(0.0f, 0.0f, 0.0f, 0.16f);
                ComPtr<ID2D1SolidColorBrush> track_brush;
                rt->CreateSolidColorBrush(track_col, track_brush.Put());
                if (track_brush) {
                    rt->DrawEllipse(MakeEllipse(cx, cy, radius, radius), track_brush.Get(), stroke);
                }

                float pct = (dev->battery_percent >= 0)
                    ? ClampF(static_cast<float>(dev->battery_percent) / 100.0f, 0.0f, 1.0f)
                    : 0.0f;
                D2D1_COLOR_F ring_col = GetDeviceAccentColor(*dev, pal, TRAY_STYLE_OCTANS);
                ComPtr<ID2D1SolidColorBrush> ring_brush;
                rt->CreateSolidColorBrush(ring_col, ring_brush.Put());
                if (ring_brush && pct > 0.0f) {
                    DrawBatteryRingArc(
                        g_tray.d2d_factory.Get(),
                        rt.Get(),
                        ring_brush.Get(),
                        g_tray.round_stroke.Get(),
                        cx, cy,
                        radius,
                        stroke,
                        pct,
                        false
                    );
                }

                D2D1_COLOR_F glyph_ink = IsDeviceMuted(*dev)
                    ? (tb_dark ? HexColor(0xAEAEB2, 0.72f) : HexColor(0x636366, 0.78f))
                    : (tb_dark ? HexColor(0xFFFFFF, 0.98f) : HexColor(0x2C2C2E, 0.92f));
                ComPtr<ID2D1SolidColorBrush> ink_brush;
                rt->CreateSolidColorBrush(glyph_ink, ink_brush.Put());

                if (ink_brush) {
                    bool wide_diag = (dev->kind == OCTANS_DEV_KEYBOARD ||
                                      dev->kind == OCTANS_DEV_GAMEPAD  ||
                                      dev->kind == OCTANS_DEV_HEADSET);
                    /* Clean non-overlapping ratio inside inner_r */
                    float glyph_ratio;
                    if (wide_diag) {
                        glyph_ratio = (s01 <= 0.50f)
                            ? LerpF(0.62f, 0.67f, s01 * 2.0f)
                            : LerpF(0.67f, 0.71f, (s01 - 0.50f) * 2.0f);
                        if (s_extra > 0.0f) glyph_ratio = LerpF(0.71f, 0.78f, s_extra);
                    } else {
                        glyph_ratio = (s01 <= 0.50f)
                            ? LerpF(0.64f, 0.70f, s01 * 2.0f)
                            : LerpF(0.70f, 0.74f, (s01 - 0.50f) * 2.0f);
                        if (s_extra > 0.0f) glyph_ratio = LerpF(0.74f, 0.82f, s_extra);
                    }
                    float glyph_half = inner_r * glyph_ratio;
                    DrawDeviceGlyph(
                        g_tray.d2d_factory.Get(),
                        rt.Get(),
                        ink_brush.Get(),
                        dev->kind,
                        cx, cy,
                        glyph_half,
                        true
                    );
                }

                if (dev->power_state == OCTANS_PWR_CHARGING) {
                    float bx = sz - sz * 0.19f;
                    float by = sz - sz * 0.19f;
                    float br = sz * 0.21f;
                    ComPtr<ID2D1SolidColorBrush> bg_b;
                    rt->CreateSolidColorBrush(
                        tb_dark ? HexColor(0x18181A, 0.98f) : HexColor(0xFFFFFF, 0.98f),
                        bg_b.Put()
                    );
                    if (bg_b) {
                        rt->FillEllipse(MakeEllipse(bx, by, br, br), bg_b.Get());
                    }
                    if (ring_brush) {
                        DrawLightningBolt(g_tray.d2d_factory.Get(), rt.Get(), ring_brush.Get(), bx, by, br * 0.88f);
                    }
                }
            }

            rt->EndDraw();
        }
    }

    SelectObject(mem_dc, old_bmp);
    DeleteDC(mem_dc);

    UnpremultiplyBgra(bits, icon_px, icon_px);

    HBITMAP mask_bmp = CreateBitmap(icon_px, icon_px, 1, 1, nullptr);
    ICONINFO ii = {};
    ii.fIcon = TRUE;
    ii.hbmMask = mask_bmp;
    ii.hbmColor = color_bmp;
    HICON icon = CreateIconIndirect(&ii);

    if (mask_bmp) DeleteObject(mask_bmp);
    DeleteObject(color_bmp);
    return icon;
}

static void FormatSingleDeviceLine(const octans_device_view_t &d, wchar_t *line, size_t cap, bool prefix_newline) {
    const wchar_t *nl = prefix_newline ? L"\n" : L"";
    const wchar_t *nm = d.name[0] ? d.name : L"Device";
    const wchar_t *est = d.is_estimated ? L"~" : L"";
    if (d.power_state == OCTANS_PWR_OFFLINE) {
        _snwprintf(line, cap - 1, L"%ls%ls: \u79bb\u7ebf", nl, nm);
    } else if (d.power_state == OCTANS_PWR_SLEEPING) {
        if (d.battery_percent >= 0) {
            _snwprintf(line, cap - 1, L"%ls%ls: %ls%d%% (\u4f11\u7720)", nl, nm, est, static_cast<int>(d.battery_percent));
        } else {
            _snwprintf(line, cap - 1, L"%ls%ls: \u4f11\u7720", nl, nm);
        }
    } else if (d.power_state == OCTANS_PWR_CHARGING) {
        _snwprintf(line, cap - 1, L"%ls%ls: %ls%d%% (\u5145\u7535\u4e2d)", nl, nm, est, static_cast<int>(d.battery_percent));
    } else if (d.battery_percent >= 0) {
        _snwprintf(line, cap - 1, L"%ls%ls: %ls%d%%", nl, nm, est, static_cast<int>(d.battery_percent));
    } else {
        _snwprintf(line, cap - 1, L"%ls%ls: --", nl, nm);
    }
    line[cap - 1] = L'\0';
}

static void BuildPinnedDeviceTooltip(wchar_t *out, size_t out_cap, const octans_device_view_t &d) {
    FormatSingleDeviceLine(d, out, out_cap, false);
    if (d.voltage_mv > 0) {
        wchar_t extra[32] = {};
        _snwprintf(extra, 31, L"\n%.2fV", static_cast<double>(d.voltage_mv) / 1000.0);
        size_t pos = wcslen(out);
        size_t elen = wcslen(extra);
        if (pos + elen < out_cap) {
            wmemcpy(out + pos, extra, elen);
            out[pos + elen] = L'\0';
        }
    }
}

static void RemoveTraySlot(TraySlot &slot) {
    if (slot.active && g_tray.host_hwnd) {
        NOTIFYICONDATAW nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd = g_tray.host_hwnd;
        nid.uID = slot.uid;
        if (slot.use_guid) {
            nid.uFlags = NIF_GUID;
            nid.guidItem = slot.guid;
        }
        Shell_NotifyIconW(NIM_DELETE, &nid);
    }
    if (slot.hicon) {
        DestroyIcon(slot.hicon);
        slot.hicon = nullptr;
    }
    slot.active = false;
    slot.use_guid = false;
    slot.device_id[0] = '\0';
    slot.sig_px = 0;
    slot.last_tip[0] = L'\0';
}

static void UpsertTraySlot(
    size_t slot_index,
    const char *device_id,
    const octans_device_view_t *dev,
    const wchar_t *tooltip,
    TrayStyle style,
    float tray_scale,
    int icon_px,
    bool tb_dark
) {
    if (!g_tray.host_hwnd || slot_index >= MAX_DEVICES) return;
    TraySlot &slot = g_tray.slots[slot_index];
    UINT uid = kSlotUidBase + static_cast<UINT>(slot_index);
    GUID guid = MakeSlotGuid(static_cast<uint8_t>(slot_index));

    int k_kind  = dev ? static_cast<int>(dev->kind) : -1;
    int k_pct   = dev ? static_cast<int>(dev->battery_percent) : -99;
    int k_pwr   = dev ? static_cast<int>(dev->power_state) : -1;
    int k_low   = dev ? static_cast<int>(dev->is_low_battery) : -1;
    int k_style = static_cast<int>(style);
    int k_size  = static_cast<int>(roundf(ClampF(tray_scale, 0.0f, kMaxTrayScale) * 100.0f));
    int k_dark  = tb_dark ? 1 : 0;

    bool icon_dirty = (!slot.active || !slot.hicon ||
                       slot.sig_kind != k_kind || slot.sig_pct != k_pct ||
                       slot.sig_pwr != k_pwr || slot.sig_low != k_low ||
                       slot.sig_style != k_style || slot.sig_size != k_size ||
                       slot.sig_dark != k_dark || slot.sig_px != icon_px);
    bool tip_dirty  = (!slot.active || wcscmp(slot.last_tip, tooltip) != 0);

    if (!icon_dirty && !tip_dirty) {
        if (device_id) {
            strncpy(slot.device_id, device_id, sizeof(slot.device_id) - 1);
            slot.device_id[sizeof(slot.device_id) - 1] = '\0';
        } else {
            slot.device_id[0] = '\0';
        }
        return;
    }

    HICON new_icon = nullptr;
    if (icon_dirty) {
        new_icon = RenderTrayIcon(dev, style, tray_scale, icon_px, tb_dark);
    }

    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_tray.host_hwnd;
    nid.uID = uid;
    nid.uFlags = NIF_TIP | NIF_SHOWTIP;
    if (icon_dirty || !slot.active) {
        nid.uFlags |= NIF_ICON;
        nid.hIcon = new_icon ? new_icon : (slot.hicon ? slot.hicon : LoadIconW(nullptr, IDI_APPLICATION));
    }
    wcsncpy(nid.szTip, tooltip ? tooltip : L"Octans", 127);
    nid.szTip[127] = L'\0';

    if (!slot.active) {
        nid.uFlags |= NIF_MESSAGE | NIF_GUID;
        nid.uCallbackMessage = WM_APP_TRAY_CALLBACK;
        nid.guidItem = guid;
        BOOL ok = Shell_NotifyIconW(NIM_ADD, &nid);
        bool used_guid = true;
        if (!ok) {
            /* Fallback without NIF_GUID if GUID was previously bound to another exe path */
            nid.uFlags &= ~static_cast<UINT>(NIF_GUID);
            ok = Shell_NotifyIconW(NIM_ADD, &nid);
            used_guid = false;
        }
        if (ok) {
            NOTIFYICONDATAW vn = {};
            vn.cbSize = sizeof(vn);
            vn.hWnd = g_tray.host_hwnd;
            vn.uID = uid;
            vn.uVersion = NOTIFYICON_VERSION_4;
            if (used_guid) {
                vn.uFlags = NIF_GUID;
                vn.guidItem = guid;
            }
            Shell_NotifyIconW(NIM_SETVERSION, &vn);
            slot.active = true;
            slot.use_guid = used_guid;
            slot.uid = uid;
            slot.guid = guid;
        }
    } else {
        if (slot.use_guid) {
            nid.uFlags |= NIF_GUID;
            nid.guidItem = slot.guid;
        }
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    if (device_id) {
        strncpy(slot.device_id, device_id, sizeof(slot.device_id) - 1);
        slot.device_id[sizeof(slot.device_id) - 1] = '\0';
    } else {
        slot.device_id[0] = '\0';
    }

    if (new_icon) {
        if (slot.hicon) DestroyIcon(slot.hicon);
        slot.hicon = new_icon;
    }

    slot.sig_kind = k_kind;
    slot.sig_pct = k_pct;
    slot.sig_pwr = k_pwr;
    slot.sig_low = k_low;
    slot.sig_style = k_style;
    slot.sig_size = k_size;
    slot.sig_dark = k_dark;
    slot.sig_px = icon_px;
    wcsncpy(slot.last_tip, nid.szTip, 127);
    slot.last_tip[127] = L'\0';
}

bool TrayInit(HWND host_hwnd) {
    g_tray.host_hwnd = host_hwnd;
    for (size_t i = 0; i < MAX_DEVICES; ++i) {
        g_tray.slots[i] = {};
    }

    UINT dpi = GetTaskbarDpi();
    int icon_px = GetTrayIconPx(dpi);
    bool tb_dark = DetectTaskbarDarkMode();
    const UiState &st = GetState();
    /* Initialize Slot 0 immediately so our primary taskbar slot stays stable from launch! */
    UpsertTraySlot(0, nullptr, nullptr, L"Octans", st.tray_style, st.tray_scale, icon_px, tb_dark);
    return g_tray.slots[0].active;
}

void TrayShutdown() {
    for (size_t i = 0; i < MAX_DEVICES; ++i) {
        RemoveTraySlot(g_tray.slots[i]);
    }
    g_tray.round_stroke.Reset();
    g_tray.dwrite_factory.Reset();
    g_tray.d2d_factory.Reset();
    g_tray.host_hwnd = nullptr;
}

void TraySyncAll(
    const octans_device_view_t *devices,
    size_t count,
    const char (*pinned_ids)[64],
    size_t pinned_count,
    TrayStyle style,
    float tray_scale
) {
    if (!g_tray.host_hwnd) return;
    if (count > MAX_DEVICES) count = MAX_DEVICES;
    if (pinned_count > MAX_DEVICES) pinned_count = MAX_DEVICES;

    UINT dpi = GetTaskbarDpi();
    int icon_px = GetTrayIconPx(dpi);
    bool tb_dark = DetectTaskbarDarkMode();

    /* Resolve active pinned devices in user-pinned order */
    int matched[MAX_DEVICES];
    size_t matched_count = 0;
    for (size_t p = 0; p < pinned_count; ++p) {
        if (!pinned_ids[p][0]) continue;
        for (size_t i = 0; i < count; ++i) {
            if (strcmp(devices[i].id, pinned_ids[p]) == 0) {
                matched[matched_count++] = static_cast<int>(i);
                break;
            }
        }
    }

    if (matched_count == 0) {
        /* Zero pinned devices -> ALWAYS show standalone transparent Octans Logo on Slot 0,
         * with hover tooltip listing detected device names and battery percentages. */
        wchar_t tip[128] = {};
        if (count > 0) {
            size_t pos = 0;
            size_t shown = 0;
            for (size_t i = 0; i < count; ++i) {
                wchar_t line[96] = {};
                FormatSingleDeviceLine(devices[i], line, 96, shown > 0);
                size_t llen = wcslen(line);
                size_t reserve = (i + 1 < count) ? 16u : 0u;
                if (pos + llen + reserve >= 127u) {
                    if (shown == 0) {
                        size_t take = (127u > pos + reserve) ? (127u - pos - reserve) : 0u;
                        if (take > llen) take = llen;
                        if (take > 0) {
                            wmemcpy(tip + pos, line, take);
                            pos += take;
                            tip[pos] = L'\0';
                            shown++;
                        }
                    }
                    break;
                }
                wmemcpy(tip + pos, line, llen);
                pos += llen;
                tip[pos] = L'\0';
                shown++;
            }
            if (shown < count && pos + 10u < 127u) {
                _snwprintf(tip + pos, 127u - pos, L"\n...\u7b49 %u \u53f0", static_cast<unsigned>(count));
                tip[127] = L'\0';
            }
        } else {
            wcsncpy(tip, L"Octans \u00b7 \u672a\u68c0\u6d4b\u5230\u65e0\u7ebf\u5916\u8bbe", 127);
            tip[127] = L'\0';
        }
        UpsertTraySlot(0, nullptr, nullptr, tip, style, tray_scale, icon_px, tb_dark);
        for (size_t s = 1; s < MAX_DEVICES; ++s) {
            if (g_tray.slots[s].active) RemoveTraySlot(g_tray.slots[s]);
        }
        return;
    }

    const UiState &st = GetState();
    for (size_t s = 0; s < matched_count; ++s) {
        const octans_device_view_t &dev = devices[matched[s]];
        wchar_t tip[128] = {};
        BuildPinnedDeviceTooltip(tip, 128, dev);
        TrayStyle dev_style = GetEffectiveDeviceStyle(st, dev.id);
        float dev_scale = GetEffectiveDeviceScale(st, dev.id);
        UpsertTraySlot(s, dev.id, &dev, tip, dev_style, dev_scale, icon_px, tb_dark);
    }

    for (size_t s = matched_count; s < MAX_DEVICES; ++s) {
        if (g_tray.slots[s].active) {
            RemoveTraySlot(g_tray.slots[s]);
        }
    }
}

void TrayHandleTaskbarCreated() {
    for (size_t i = 0; i < MAX_DEVICES; ++i) {
        g_tray.slots[i].active = false;
        g_tray.slots[i].sig_px = 0;
    }
    UiState &st = GetState();
    TraySyncAll(st.devices, st.device_count, st.pinned_ids, st.pinned_count, st.tray_style, st.tray_scale);
}

static int FindSlotAtCursor() {
    POINT cur = {};
    if (!GetCursorPos(&cur) || !g_tray.host_hwnd) return -1;
    int best = -1;
    long best_dist = 0x7FFFFFFF;
    for (size_t i = 0; i < MAX_DEVICES; ++i) {
        const TraySlot &slot = g_tray.slots[i];
        if (!slot.active) continue;
        NOTIFYICONIDENTIFIER nii = {};
        nii.cbSize = sizeof(nii);
        nii.hWnd = g_tray.host_hwnd;
        if (slot.use_guid) nii.guidItem = slot.guid;
        else nii.uID = slot.uid;
        RECT rc = {};
        if (SUCCEEDED(Shell_NotifyIconGetRect(&nii, &rc))) {
            if (PtInRect(&rc, cur)) return static_cast<int>(i);
            long cx = (rc.left + rc.right) / 2;
            long cy = (rc.top + rc.bottom) / 2;
            long d = abs(cur.x - cx) + abs(cur.y - cy);
            if (d < best_dist && d < 64) {
                best_dist = d;
                best = static_cast<int>(i);
            }
        }
    }
    return best;
}

POINT TrayGetAnchorPoint(UINT tray_uid) {
    int slot_idx = -1;
    if (tray_uid >= kSlotUidBase && (tray_uid - kSlotUidBase) < MAX_DEVICES) {
        size_t idx = static_cast<size_t>(tray_uid - kSlotUidBase);
        if (g_tray.slots[idx].active) slot_idx = static_cast<int>(idx);
    }
    if (slot_idx < 0) {
        slot_idx = FindSlotAtCursor();
    }
    if (slot_idx < 0) {
        for (size_t i = 0; i < MAX_DEVICES; ++i) {
            if (g_tray.slots[i].active) {
                slot_idx = static_cast<int>(i);
                break;
            }
        }
    }

    if (slot_idx >= 0 && g_tray.host_hwnd) {
        const TraySlot &slot = g_tray.slots[slot_idx];
        NOTIFYICONIDENTIFIER nii = {};
        nii.cbSize = sizeof(nii);
        nii.hWnd = g_tray.host_hwnd;
        if (slot.use_guid) {
            nii.guidItem = slot.guid;
        } else {
            nii.uID = slot.uid;
        }
        RECT rc = {};
        if (SUCCEEDED(Shell_NotifyIconGetRect(&nii, &rc))) {
            POINT pt = { (rc.left + rc.right) / 2, rc.top };
            return pt;
        }
    }
    POINT cur = {};
    GetCursorPos(&cur);
    return cur;
}

int TrayFindDeviceIndexForUid(UINT tray_uid) {
    int slot_idx = -1;
    if (tray_uid >= kSlotUidBase && (tray_uid - kSlotUidBase) < MAX_DEVICES) {
        slot_idx = static_cast<int>(tray_uid - kSlotUidBase);
    } else {
        slot_idx = FindSlotAtCursor();
    }
    if (slot_idx < 0 || static_cast<size_t>(slot_idx) >= MAX_DEVICES) return -1;
    const TraySlot &slot = g_tray.slots[slot_idx];
    if (!slot.active || !slot.device_id[0]) return -1;
    const UiState &st = GetState();
    for (size_t i = 0; i < st.device_count; ++i) {
        if (strcmp(st.devices[i].id, slot.device_id) == 0) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void TrayReleaseRenderCache() {
    g_tray.round_stroke.Reset();
    g_tray.dwrite_factory.Reset();
    g_tray.d2d_factory.Reset();
}

void TrayShowWarningBalloon(const char *preferred_device_id, const wchar_t *title, const wchar_t *body) {
    if (!g_tray.host_hwnd || !title || !body || !body[0]) return;

    int slot_idx = -1;
    if (preferred_device_id && preferred_device_id[0]) {
        for (size_t i = 0; i < MAX_DEVICES; ++i) {
            if (g_tray.slots[i].active && strcmp(g_tray.slots[i].device_id, preferred_device_id) == 0) {
                slot_idx = static_cast<int>(i);
                break;
            }
        }
    }
    if (slot_idx < 0) {
        for (size_t i = 0; i < MAX_DEVICES; ++i) {
            if (g_tray.slots[i].active) {
                slot_idx = static_cast<int>(i);
                break;
            }
        }
    }
    if (slot_idx < 0) return;

    const TraySlot &slot = g_tray.slots[slot_idx];
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_tray.host_hwnd;
    nid.uID = slot.uid;
    nid.uFlags = NIF_INFO;
    if (slot.use_guid) {
        nid.uFlags |= NIF_GUID;
        nid.guidItem = slot.guid;
    }
    nid.dwInfoFlags = NIIF_WARNING | NIIF_RESPECT_QUIET_TIME;
    wcsncpy(nid.szInfoTitle, title, 63);
    nid.szInfoTitle[63] = L'\0';
    wcsncpy(nid.szInfo, body, 255);
    nid.szInfo[255] = L'\0';
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

} /* namespace octans_ui */
