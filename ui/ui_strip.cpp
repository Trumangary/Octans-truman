#include "ui_strip.h"
#include "ui_theme.h"
#include "ui_glyphs.h"
#include "ui_fonts.h"
#include "ui_panel.h"
#include <stdio.h>

namespace octans_ui {

/* ============================================================================
 * Taskbar text strip
 * ----------------------------------------------------------------------------
 * A WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOPMOST popup docked just left of
 * the Windows notification area (Shell_TrayWnd / TrayNotifyWnd). It renders one
 * segment per active device:  [glyph]  Name  92%  [bolt 充电中]
 * Per-pixel alpha keeps the Win11 taskbar acrylic visible underneath, so the
 * strip reads as a native taskbar element rather than an opaque box.
 * ========================================================================== */

static constexpr wchar_t kStripClass[] = L"OctansTaskbarStripWnd";

static constexpr float kStripH      = 30.0f;  /* logical height at 96 dpi */
static constexpr float kPadX        = 4.0f;   /* pill inner edge inset */
static constexpr float kSegPad      = 8.0f;   /* segment inner padding */
static constexpr float kGlyphHalf   = 6.8f;
static constexpr float kGapGlyph    = 6.5f;
static constexpr float kGapNamePct  = 7.0f;
static constexpr float kGapPctState = 4.5f;
static constexpr float kGapSep      = 9.0f;
static constexpr float kNameMaxW    = 118.0f;
static constexpr float kStripMaxW   = 520.0f;
static constexpr float kCornerR     = 8.0f;
static constexpr float kBoltHalfH   = 4.3f;
static constexpr float kBoltBoxW    = 11.0f;

struct StripSeg {
    wchar_t name[64];
    wchar_t pct_text[8];
    wchar_t state_text[16];
    octans_device_kind_t kind;
    octans_power_state_t pwr;
    int pct;
    bool muted;
    bool low;
    bool charging;
    bool full;
    float x0, x1;
    float name_w, pct_w, state_w;
};

struct StripCtx {
    HWND hwnd = nullptr;
    HWND host = nullptr;
    bool enabled = true;
    bool visible = false;
    bool dark = false;
    bool hovering = false;
    int hover_idx = -1;
    UINT dpi = 96;
    float w_l = 0.0f;
    float h_l = kStripH;
    int px_w = 0;
    int px_h = 0;
    int pos_x = 0;
    int pos_y = 0;
    uint64_t sig = 0;
    size_t count = 0;
    size_t shown = 0;
    StripSeg segs[MAX_DEVICES] = {};

    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<IDWriteTextFormat> fmt_name;
    ComPtr<IDWriteTextFormat> fmt_pct;
    ComPtr<IDWriteTextFormat> fmt_state;
    ComPtr<IDWriteTextLayout> lay_name[MAX_DEVICES];
    ComPtr<IDWriteTextLayout> lay_pct[MAX_DEVICES];
    ComPtr<IDWriteTextLayout> lay_state[MAX_DEVICES];
};

static StripCtx g_strip;

/* ---------------------------------------------------------------- resources */

/* The strip lives on the taskbar, so it must follow the TASKBAR palette
 * (SystemUsesLightTheme), not the app palette (AppsUseLightTheme). */
static bool DetectStripDark() {
    DWORD value = 1;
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
    if (rc == ERROR_SUCCESS) return value == 0;
    return DetectSystemDarkMode();
}

static bool EnsureResources() {
    if (!g_strip.d2d) {
        D2D1_FACTORY_OPTIONS opts = {};
        if (FAILED(D2D1CreateFactory(
                D2D1_FACTORY_TYPE_SINGLE_THREADED,
                __uuidof(ID2D1Factory),
                &opts,
                g_strip.d2d.PutVoid()))) {
            return false;
        }
    }
    if (!g_strip.dwrite) {
        if (FAILED(DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_SHARED,
                __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown **>(g_strip.dwrite.Put())))) {
            return false;
        }
    }
    if (!g_strip.fmt_name) {
        if (!CreateOctansTextFormat(g_strip.dwrite.Get(), DWRITE_FONT_WEIGHT_MEDIUM, 11.6f,
                                    DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_FONT_STRETCH_NORMAL,
                                    true, g_strip.fmt_name)) {
            return false;
        }
        CreateOctansTextFormat(g_strip.dwrite.Get(), DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.6f,
                               DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_FONT_STRETCH_NORMAL,
                               false, g_strip.fmt_pct);
        CreateOctansTextFormat(g_strip.dwrite.Get(), DWRITE_FONT_WEIGHT_MEDIUM, 9.6f,
                               DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_FONT_STRETCH_NORMAL,
                               false, g_strip.fmt_state);
    }
    return true;
}

static void KillLayouts() {
    for (size_t i = 0; i < MAX_DEVICES; ++i) {
        g_strip.lay_name[i].Reset();
        g_strip.lay_pct[i].Reset();
        g_strip.lay_state[i].Reset();
    }
}

static float CreateLayout(ComPtr<IDWriteTextLayout> &out, const wchar_t *text, IDWriteTextFormat *fmt, float max_w) {
    out.Reset();
    if (!text || !text[0] || !fmt) return 0.0f;
    if (FAILED(g_strip.dwrite->CreateTextLayout(
            text, static_cast<UINT32>(wcslen(text)), fmt, max_w, g_strip.h_l, out.Put()))) {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS metrics = {};
    if (FAILED(out->GetMetrics(&metrics))) return 0.0f;
    return ceilf(metrics.widthIncludingTrailingWhitespace);
}

/* ------------------------------------------------------------ content build */

static void PushSeg(const octans_device_view_t &dev) {
    if (g_strip.count >= MAX_DEVICES) return;
    StripSeg &seg = g_strip.segs[g_strip.count];
    memset(&seg, 0, sizeof(seg));

    wcsncpy(seg.name, dev.name, 63);
    seg.name[63] = L'\0';
    if (seg.name[0] == L'\0') wcscpy(seg.name, L"\u672a\u77e5\u8bbe\u5907");

    seg.kind = dev.kind;
    seg.pwr = dev.power_state;
    seg.pct = dev.battery_percent;
    seg.muted = IsDeviceMuted(dev) || dev.battery_percent < 0;
    seg.low = (dev.is_low_battery != 0);
    seg.charging = (dev.power_state == OCTANS_PWR_CHARGING);
    seg.full = (dev.power_state == OCTANS_PWR_FULL);

    if (dev.battery_percent < 0) {
        wcscpy(seg.pct_text, L"--");
    } else {
        _snwprintf(seg.pct_text, 7, L"%d%%", static_cast<int>(dev.battery_percent));
        seg.pct_text[7] = L'\0';
    }

    if (seg.charging) {
        wcscpy(seg.state_text, L"\u5145\u7535\u4e2d"); /* 充电中 */
    } else if (seg.full) {
        wcscpy(seg.state_text, L"\u5df2\u6ee1");       /* 已满 */
    }
    g_strip.count++;
}

static void BuildSegments(
    const octans_device_view_t *devices,
    size_t count,
    const char (*pinned_ids)[64],
    size_t pinned_count
) {
    KillLayouts();
    g_strip.count = 0;
    if (!devices || count == 0) return;
    if (count > MAX_DEVICES) count = MAX_DEVICES;

    const UiState &st = GetState();

    /* 1. Pinned devices first, in pin order. */
    for (size_t p = 0; p < pinned_count && p < MAX_DEVICES; ++p) {
        if (!pinned_ids[p][0]) continue;
        for (size_t i = 0; i < count; ++i) {
            if (devices[i].id[0] && strcmp(devices[i].id, pinned_ids[p]) == 0) {
                if (!IsDeviceHidden(st, devices[i].id)) PushSeg(devices[i]);
                break;
            }
        }
    }

    /* 2. Remaining active devices in discovery order. */
    for (size_t i = 0; i < count; ++i) {
        if (!devices[i].id[0]) continue;
        if (IsDeviceHidden(st, devices[i].id)) continue;
        bool pinned = false;
        for (size_t p = 0; p < pinned_count && p < MAX_DEVICES; ++p) {
            if (pinned_ids[p][0] && strcmp(devices[i].id, pinned_ids[p]) == 0) {
                pinned = true;
                break;
            }
        }
        if (pinned) continue;
        PushSeg(devices[i]);
    }
}

/* --------------------------------------------------------------- measuring */

static float MeasureAndLayout() {
    g_strip.shown = 0;
    g_strip.w_l = 0.0f;
    if (g_strip.count == 0) return 0.0f;
    if (!EnsureResources()) return 0.0f;

    float x = kPadX;
    size_t shown = 0;
    for (size_t i = 0; i < g_strip.count; ++i) {
        StripSeg &seg = g_strip.segs[i];

        seg.name_w = CreateLayout(g_strip.lay_name[i], seg.name, g_strip.fmt_name.Get(), kNameMaxW);
        seg.pct_w = CreateLayout(g_strip.lay_pct[i], seg.pct_text, g_strip.fmt_pct.Get(), 64.0f);
        float state_extra = 0.0f;
        if (seg.state_text[0]) {
            seg.state_w = CreateLayout(g_strip.lay_state[i], seg.state_text, g_strip.fmt_state.Get(), 64.0f);
            state_extra = kGapPctState + kBoltBoxW + 2.0f + seg.state_w;
        }
        if (seg.name_w <= 0.0f) seg.name_w = 8.0f;
        if (seg.pct_w <= 0.0f) seg.pct_w = 8.0f;

        float seg_w = kSegPad * 2.0f + kGlyphHalf * 2.0f + kGapGlyph + seg.name_w + kGapNamePct + seg.pct_w + state_extra;
        float advance = seg_w + (shown ? (kGapSep * 2.0f + 1.0f) : 0.0f);

        if (shown > 0 && x + advance + kPadX > kStripMaxW) {
            g_strip.lay_name[i].Reset();
            g_strip.lay_pct[i].Reset();
            g_strip.lay_state[i].Reset();
            break;
        }
        if (shown > 0) x += kGapSep * 2.0f + 1.0f;
        seg.x0 = x;
        x += seg_w;
        seg.x1 = x;
        shown++;
    }

    g_strip.shown = shown;
    g_strip.w_l = shown ? (x + kPadX) : 0.0f;
    return g_strip.w_l;
}

/* ----------------------------------------------------------------- drawing */

struct SegPalette {
    D2D1_COLOR_F glyph;
    D2D1_COLOR_F name;
    D2D1_COLOR_F pct;
    D2D1_COLOR_F accent;
};

static SegPalette ResolveSegPalette(const StripSeg &seg, const ThemePalette &pal) {
    SegPalette c = {};
    c.glyph = pal.glyph_active;
    c.name = pal.text_primary;
    c.pct = pal.text_primary;
    c.accent = pal.ring_charging;

    if (seg.muted) {
        c.glyph = pal.glyph_muted;
        c.name = pal.text_muted;
        c.pct = pal.text_muted;
        c.accent = pal.text_muted;
        return c;
    }
    if (seg.charging) {
        c.glyph = pal.ring_charging;
        c.pct = pal.ring_charging;
        c.accent = pal.ring_charging;
        return c;
    }
    if (seg.full) {
        c.pct = pal.ring_normal;
        return c;
    }
    if (seg.low || (seg.pct >= 0 && seg.pct <= 20)) {
        c.pct = pal.ring_low;
    } else if (seg.pct > 20 && seg.pct <= 40) {
        c.pct = pal.ring_mid;
    }
    return c;
}

static void Paint() {
    if (!g_strip.hwnd || g_strip.shown == 0 || g_strip.w_l <= 0.0f) return;
    if (!EnsureResources()) return;

    const float scale = static_cast<float>(g_strip.dpi) / 96.0f;
    int px_w = static_cast<int>(ceilf(g_strip.w_l * scale));
    int px_h = static_cast<int>(ceilf(g_strip.h_l * scale));
    if (px_w < 8) px_w = 8;
    if (px_h < 8) px_h = 8;

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = px_w;
    bmi.bmiHeader.biHeight = -px_h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *bits = nullptr;
    HDC screen_dc = GetDC(nullptr);
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    HBITMAP dib = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (screen_dc) ReleaseDC(nullptr, screen_dc);
    if (!mem_dc || !dib || !bits) {
        if (dib) DeleteObject(dib);
        if (mem_dc) DeleteDC(mem_dc);
        return;
    }
    memset(bits, 0, static_cast<size_t>(px_w) * static_cast<size_t>(px_h) * 4u);
    HGDIOBJ old_bmp = SelectObject(mem_dc, dib);

    D2D1_RENDER_TARGET_PROPERTIES rt_props = {};
    rt_props.type = D2D1_RENDER_TARGET_TYPE_SOFTWARE;
    rt_props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    rt_props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    rt_props.dpiX = static_cast<float>(g_strip.dpi);
    rt_props.dpiY = static_cast<float>(g_strip.dpi);
    rt_props.usage = D2D1_RENDER_TARGET_USAGE_NONE;
    rt_props.minLevel = D2D1_FEATURE_LEVEL_DEFAULT;

    ComPtr<ID2D1DCRenderTarget> rt;
    HRESULT hr = g_strip.d2d->CreateDCRenderTarget(&rt_props, rt.Put());
    if (SUCCEEDED(hr)) {
        RECT bound = { 0, 0, px_w, px_h };
        hr = rt->BindDC(mem_dc, &bound);
    }

    if (SUCCEEDED(hr)) {
        ThemePalette pal = GetThemePalette(g_strip.dark);
        rt->BeginDraw();
        rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        rt->Clear(MakeColor(0.0f, 0.0f, 0.0f, 0.0f));

        D2D1_COLOR_F bg = g_strip.dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.075f)
                                       : MakeColor(1.0f, 1.0f, 1.0f, 0.78f);
        D2D1_COLOR_F bd = g_strip.dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.10f)
                                       : MakeColor(0.0f, 0.0f, 0.0f, 0.07f);
        D2D1_COLOR_F hov = g_strip.dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.16f)
                                        : MakeColor(0.0f, 0.0f, 0.0f, 0.085f);

        ComPtr<ID2D1SolidColorBrush> brush;
        if (FAILED(rt->CreateSolidColorBrush(bg, brush.Put()))) {
            rt->EndDraw();
            hr = E_FAIL;
        } else {
            D2D1_ROUNDED_RECT pill = { MakeRect(0.5f, 0.5f, g_strip.w_l - 0.5f, g_strip.h_l - 0.5f), kCornerR, kCornerR };
            brush->SetColor(bg);
            rt->FillRoundedRectangle(pill, brush.Get());
            brush->SetColor(bd);
            rt->DrawRoundedRectangle(
                { MakeRect(0.5f, 0.5f, g_strip.w_l - 0.5f, g_strip.h_l - 0.5f), kCornerR, kCornerR },
                brush.Get(), 1.0f);

            const float cy = g_strip.h_l * 0.5f;
            for (size_t i = 0; i < g_strip.shown; ++i) {
                const StripSeg &seg = g_strip.segs[i];
                SegPalette seg_pal = ResolveSegPalette(seg, pal);

                if (static_cast<int>(i) == g_strip.hover_idx) {
                    brush->SetColor(hov);
                    D2D1_RECT_F hover_rc = MakeRect(seg.x0 + 1.5f, 3.0f, seg.x1 - 1.5f, g_strip.h_l - 3.0f);
                    rt->FillRoundedRectangle({ hover_rc, 6.0f, 6.0f }, brush.Get());
                }

                if (i > 0) {
                    brush->SetColor(bd);
                    float dx = seg.x0 - kGapSep - 0.5f;
                    rt->DrawLine(MakePt(dx, cy - 6.5f), MakePt(dx, cy + 6.5f), brush.Get(), 1.0f);
                }

                float cx_seg = seg.x0 + kSegPad;
                brush->SetColor(seg_pal.glyph);
                DrawDeviceGlyph(g_strip.d2d.Get(), rt.Get(), brush.Get(), seg.kind,
                                cx_seg + kGlyphHalf, cy, kGlyphHalf, true);

                float name_x = cx_seg + kGlyphHalf * 2.0f + kGapGlyph;
                brush->SetColor(seg_pal.name);
                if (g_strip.lay_name[i]) {
                    rt->DrawTextLayout(MakePt(name_x, 0.0f), g_strip.lay_name[i].Get(),
                                       brush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
                }

                float pct_x = name_x + seg.name_w + kGapNamePct;
                brush->SetColor(seg_pal.pct);
                if (g_strip.lay_pct[i]) {
                    rt->DrawTextLayout(MakePt(pct_x, 0.0f), g_strip.lay_pct[i].Get(),
                                       brush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
                }

                if (seg.state_text[0]) {
                    float bolt_cx = pct_x + seg.pct_w + kGapPctState + kBoltBoxW * 0.5f;
                    brush->SetColor(seg_pal.accent);
                    DrawLightningBolt(g_strip.d2d.Get(), rt.Get(), brush.Get(), bolt_cx, cy, kBoltHalfH);
                    float state_x = pct_x + seg.pct_w + kGapPctState + kBoltBoxW + 2.0f;
                    if (g_strip.lay_state[i]) {
                        rt->DrawTextLayout(MakePt(state_x, 0.0f), g_strip.lay_state[i].Get(),
                                           brush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
                    }
                }
            }
            hr = rt->EndDraw();
            if (FAILED(hr)) {
                /* Rendering failed; leave the previous pixels untouched. */
            }
        }
    }

    BOOL ok = FALSE;
    if (SUCCEEDED(hr)) {
        /* The source DC must stay alive until UpdateLayeredWindow has copied it. */
        HDC dst_dc = GetDC(nullptr);
        POINT dst = { g_strip.pos_x, g_strip.pos_y };
        SIZE size = { px_w, px_h };
        POINT src = { 0, 0 };
        BLENDFUNCTION blend = {};
        blend.BlendOp = AC_SRC_OVER;
        blend.SourceConstantAlpha = 255;
        blend.AlphaFormat = AC_SRC_ALPHA;
        ok = UpdateLayeredWindow(g_strip.hwnd, dst_dc, &dst, &size, mem_dc, &src, 0, &blend, ULW_ALPHA);
        if (dst_dc) ReleaseDC(nullptr, dst_dc);
    }

    SelectObject(mem_dc, old_bmp);
    DeleteObject(dib);
    DeleteDC(mem_dc);

    if (!ok) return;

    g_strip.px_w = px_w;
    g_strip.px_h = px_h;
    if (ok && !g_strip.visible) {
        ShowWindow(g_strip.hwnd, SW_SHOWNOACTIVATE);
        g_strip.visible = true;
    }
}

/* ---------------------------------------------------------------- anchoring */

static bool TaskbarUsable(HWND taskbar, RECT *out_rect) {
    if (!taskbar || !IsWindowVisible(taskbar)) return false;
    RECT tb = {};
    if (!GetWindowRect(taskbar, &tb)) return false;
    if (tb.right - tb.left < 40 || tb.bottom - tb.top < 16) return false;

    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    HMONITOR mon = MonitorFromWindow(taskbar, MONITOR_DEFAULTTOPRIMARY);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return false;

    /* Auto-hidden taskbar slides mostly outside the monitor: treat as absent. */
    int vis_h = (tb.bottom < mi.rcMonitor.bottom ? tb.bottom : mi.rcMonitor.bottom) -
                (tb.top > mi.rcMonitor.top ? tb.top : mi.rcMonitor.top);
    if (vis_h < 12) return false;

    if (out_rect) *out_rect = tb;
    return true;
}

static bool IsShellBusyOrFullscreen() {
    typedef HRESULT (WINAPI *QueryStateFn)(int *);
    static QueryStateFn fn = nullptr;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        HMODULE shell = GetModuleHandleW(L"shell32.dll");
        if (!shell) shell = LoadLibraryW(L"shell32.dll");
        if (shell) {
            fn = reinterpret_cast<QueryStateFn>(
                reinterpret_cast<void *>(GetProcAddress(shell, "SHQueryUserNotificationState")));
        }
    }
    if (!fn) return false;
    int state = 0;
    if (FAILED(fn(&state))) return false;
    /* 2 = QUNS_BUSY, 3 = QUNS_RUNNING_D3D_FULL_SCREEN, 4 = QUNS_PRESENTATION_MODE */
    return state == 2 || state == 3 || state == 4;
}

static bool ComputeAnchor(int px_w, int px_h, UINT dpi, int *out_x, int *out_y) {
    RECT tb = {};
    HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!TaskbarUsable(taskbar, &tb)) return false;

    int right = tb.right - MulDiv(2, static_cast<int>(dpi), 96);
    HWND notify = FindWindowExW(taskbar, nullptr, L"TrayNotifyWnd", nullptr);
    if (notify) {
        RECT nr = {};
        if (GetWindowRect(notify, &nr) && nr.left > tb.left + 40 && nr.right > nr.left) {
            right = nr.left - MulDiv(4, static_cast<int>(dpi), 96);
        }
    }

    int x = right - px_w;
    int min_x = tb.left + MulDiv(8, static_cast<int>(dpi), 96);
    if (x < min_x) x = min_x;

    int y = tb.top + (tb.bottom - tb.top - px_h) / 2;
    *out_x = x;
    *out_y = y;
    return true;
}

/* ------------------------------------------------------------------ window */

static void HideStrip() {
    if (g_strip.hwnd && g_strip.visible) {
        ShowWindow(g_strip.hwnd, SW_HIDE);
    }
    g_strip.visible = false;
    g_strip.hovering = false;
    g_strip.hover_idx = -1;
}

static uint64_t BuildSignature() {
    uint64_t h = 1469598103934665603ULL;
    auto mix = [&h](uint64_t v) {
        h ^= v;
        h *= 1099511628211ULL;
    };
    mix(static_cast<uint64_t>(g_strip.shown));
    mix(static_cast<uint64_t>(g_strip.dpi));
    mix(g_strip.dark ? 1u : 0u);
    mix(static_cast<uint64_t>(g_strip.hover_idx + 1));
    for (size_t i = 0; i < g_strip.shown; ++i) {
        const StripSeg &seg = g_strip.segs[i];
        mix(static_cast<uint64_t>(seg.pct));
        mix(static_cast<uint64_t>(seg.pwr));
        mix(static_cast<uint64_t>(seg.kind));
        h ^= 2166136261u;
        for (const wchar_t *p = seg.name; *p; ++p) {
            h ^= static_cast<uint64_t>(*p);
            h *= 1099511628211ULL;
        }
    }
    return h;
}

static LRESULT CALLBACK StripWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_MOUSEMOVE: {
            if (!g_strip.hovering) {
                TRACKMOUSEEVENT tme = {};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                if (TrackMouseEvent(&tme)) g_strip.hovering = true;
            }
            int mx = static_cast<short>(LOWORD(lp));
            float lx = static_cast<float>(mx) * 96.0f / static_cast<float>(g_strip.dpi);
            int idx = -1;
            for (size_t i = 0; i < g_strip.shown; ++i) {
                if (lx >= g_strip.segs[i].x0 && lx <= g_strip.segs[i].x1) {
                    idx = static_cast<int>(i);
                    break;
                }
            }
            if (idx != g_strip.hover_idx) {
                g_strip.hover_idx = idx;
                Paint();
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            g_strip.hovering = false;
            if (g_strip.hover_idx != -1) {
                g_strip.hover_idx = -1;
                Paint();
            }
            return 0;
        case WM_LBUTTONDOWN:
            return 0;
        case WM_LBUTTONUP: {
            if (g_strip.shown == 0) return 0;
            int idx = g_strip.hover_idx;
            if (idx < 0) idx = 0;
            float scale = static_cast<float>(g_strip.dpi) / 96.0f;
            float mid = (g_strip.segs[idx].x0 + g_strip.segs[idx].x1) * 0.5f;
            int ax = g_strip.pos_x + static_cast<int>(mid * scale);
            int ay = g_strip.pos_y;
            PanelShow(ax, ay, true);
            return 0;
        }
        case WM_RBUTTONUP: {
            POINT cur = {};
            GetCursorPos(&cur);
            ActionShowContextMenu(cur.x, cur.y, -1, MENU_MODE_TRAY);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ------------------------------------------------------------------- public */

bool StripInit(HWND host_hwnd) {
    if (g_strip.hwnd) return true;
    g_strip.host = host_hwnd;
    g_strip.dark = DetectStripDark();

    HINSTANCE hinst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = StripWndProc;
    wc.hInstance = hinst;
    wc.lpszClassName = kStripClass;
    RegisterClassExW(&wc);

    g_strip.hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
        kStripClass,
        L"OctansTaskbarStrip",
        WS_POPUP,
        0, 0, 10, 10,
        host_hwnd,
        nullptr,
        hinst,
        nullptr
    );
    if (!g_strip.hwnd) return false;
    DisableWindowIme(g_strip.hwnd);
    return true;
}

void StripShutdown() {
    if (g_strip.hwnd) {
        DestroyWindow(g_strip.hwnd);
        g_strip.hwnd = nullptr;
    }
    KillLayouts();
    g_strip.visible = false;
    g_strip.count = 0;
    g_strip.shown = 0;
    g_strip.fmt_name.Reset();
    g_strip.fmt_pct.Reset();
    g_strip.fmt_state.Reset();
    g_strip.dwrite.Reset();
    g_strip.d2d.Reset();
}

void StripSync(
    const octans_device_view_t *devices,
    size_t count,
    const char (*pinned_ids)[64],
    size_t pinned_count,
    bool enabled
) {
    g_strip.enabled = enabled;
    if (!g_strip.hwnd) return;
    BuildSegments(devices, count, pinned_ids, pinned_count);
    if (!enabled || g_strip.count == 0) {
        HideStrip();
        return;
    }
    StripTick();
}

void StripTick() {
    if (!g_strip.hwnd) return;
    if (!g_strip.enabled || g_strip.count == 0) {
        HideStrip();
        return;
    }

    HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
    RECT tb = {};
    if (!TaskbarUsable(taskbar, &tb) || IsShellBusyOrFullscreen()) {
        HideStrip();
        return;
    }

    UINT dpi = GetWindowDpiSafe(taskbar);
    if (dpi < 72) dpi = 96;
    g_strip.dpi = dpi;

    bool tb_dark = DetectStripDark();
    if (tb_dark != g_strip.dark) {
        g_strip.dark = tb_dark;
        g_strip.sig = 0;
    }

    float w_l = MeasureAndLayout();
    if (w_l <= 0.0f) {
        HideStrip();
        return;
    }

    float scale = static_cast<float>(dpi) / 96.0f;
    int px_w = static_cast<int>(ceilf(w_l * scale));
    int px_h = static_cast<int>(ceilf(kStripH * scale));

    int ax = 0;
    int ay = 0;
    if (!ComputeAnchor(px_w, px_h, dpi, &ax, &ay)) {
        HideStrip();
        return;
    }

    bool moved = (ax != g_strip.pos_x || ay != g_strip.pos_y);
    g_strip.pos_x = ax;
    g_strip.pos_y = ay;

    uint64_t sig = BuildSignature();
    if (moved || sig != g_strip.sig || px_w != g_strip.px_w || px_h != g_strip.px_h) {
        g_strip.sig = sig;
        Paint();
        SetWindowPos(g_strip.hwnd, HWND_TOPMOST, ax, ay, px_w, px_h,
                     SWP_NOACTIVATE | SWP_NOREDRAW | SWP_NOOWNERZORDER);
    }

    if (!g_strip.visible) {
        ShowWindow(g_strip.hwnd, SW_SHOWNOACTIVATE);
        g_strip.visible = true;
    }
}

void StripOnThemeChanged(bool is_dark) {
    (void)is_dark; /* palette is driven by the taskbar theme, re-evaluated in StripTick */
    g_strip.sig = 0;
    StripTick();
}

void StripHandleTaskbarCreated() {
    if (!g_strip.hwnd) return;
    g_strip.sig = 0;
    g_strip.visible = false;
    StripTick();
}

bool StripIsVisible() {
    return g_strip.visible;
}

} /* namespace octans_ui */
