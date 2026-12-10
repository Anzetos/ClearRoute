#include "d2d_window.hpp"

#include <commdlg.h>
#include <imm.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace cr::ui {

namespace {
constexpr UINT_PTR TIMER_POLL  = 1;
constexpr UINT_PTR TIMER_CLOCK = 2;
constexpr UINT_PTR TIMER_ANIM  = 3;

const char* PAGE_NAMES[6] = {u8"主页", u8"代理", u8"配置", u8"白名单", u8"分流规则", u8"连接"};
const char* PAGE_ICONS[6] = {"nav_home", "nav_proxies", "nav_profiles", "nav_whitelist", "nav_rules", "nav_connections"};

float get_hwnd_dpi_scale(HWND hwnd) {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
        auto fn = reinterpret_cast<GetDpiForWindowFn>(reinterpret_cast<void*>(GetProcAddress(user32, "GetDpiForWindow")));
        if (fn && hwnd) {
            UINT dpi = fn(hwnd);
            if (dpi >= 96) return static_cast<float>(dpi) / 96.0f;
        }
    }
    HDC hdc = GetDC(hwnd);
    int dpi = hdc ? GetDeviceCaps(hdc, LOGPIXELSX) : 96;
    if (hdc) ReleaseDC(hwnd, hdc);
    return dpi >= 96 ? static_cast<float>(dpi) / 96.0f : 1.0f;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

uint32_t hash_str(const std::string& s) {
    uint32_t h = 2166136261u;
    for (unsigned char c : s) {
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

bool is_ime_composing(HWND hwnd) {
    if (!hwnd) return false;
    HIMC himc = ImmGetContext(hwnd);
    if (!himc) return false;
    LONG len = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
    ImmReleaseContext(hwnd, himc);
    return len > 0;
}
} // namespace

ClearRouteWindow::ClearRouteWindow(ClearRouteApp& app) : app_(app) {
    settings_ = app_.settings();
    edit_bg_brush_ = CreateSolidBrush(RGB(255, 255, 255));
    worker_thread_ = std::thread([this]() { worker_loop(); });
    delay_thread_ = std::thread([this]() { delay_worker_loop(); });
}

ClearRouteWindow::~ClearRouteWindow() {
    {
        std::lock_guard<std::mutex> lk(ui_mutex_);
        ui_accepting_ = false;
        ui_queue_.clear();
    }
    if (engine_cancel_flag_) engine_cancel_flag_->store(true);
    delay_stop_.store(true);
    {
        std::lock_guard<std::mutex> lk(delay_mutex_);
        delay_queue_.clear();
    }
    delay_cv_.notify_all();
    if (delay_thread_.joinable()) delay_thread_.join();

    {
        std::lock_guard<std::mutex> lk(job_mutex_);
        job_accepting_ = false;
        worker_stop_ = true;
    }
    job_cv_.notify_all();
    if (worker_thread_.joinable()) worker_thread_.join();
    remove_tray();
    discard_d2d();
    if (d2d_factory_) { d2d_factory_->Release(); d2d_factory_ = nullptr; }
    if (dwrite_factory_) { dwrite_factory_->Release(); dwrite_factory_ = nullptr; }
    if (round_stroke_) { round_stroke_->Release(); round_stroke_ = nullptr; }
    if (wic_factory_) { wic_factory_->Release(); wic_factory_ = nullptr; }
    if (edit_font_) { DeleteObject(edit_font_); edit_font_ = nullptr; }
    if (edit_bg_brush_) { DeleteObject(edit_bg_brush_); edit_bg_brush_ = nullptr; }
}

std::string ClearRouteWindow::format_bytes(double amount) {
    static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    int u = 0;
    while (std::abs(amount) >= 1024.0 && u < 4) {
        amount /= 1024.0;
        ++u;
    }
    char buf[64];
    if (u == 0) std::snprintf(buf, sizeof(buf), "%.0f B", amount);
    else std::snprintf(buf, sizeof(buf), "%.1f %s", amount, units[u]);
    return buf;
}

std::int64_t ClearRouteWindow::parse_iso_epoch(const std::string& iso) {
    if (iso.size() < 19) return 0;
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    if (std::sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6) return 0;
    std::tm tm_val{};
    tm_val.tm_year = y - 1900;
    tm_val.tm_mon = mo - 1;
    tm_val.tm_mday = d;
    tm_val.tm_hour = h;
    tm_val.tm_min = mi;
    tm_val.tm_sec = s;
    std::int64_t t = static_cast<std::int64_t>(_mkgmtime(&tm_val));
    if (t <= 0) return 0;
    // Parse timezone offset (+08:00 or -05:00 or Z)
    size_t tz = iso.find_first_of("+-Z", 19);
    if (tz != std::string::npos && iso[tz] != 'Z' && tz + 5 < iso.size()) {
        int oh = 0, om = 0;
        if (std::sscanf(iso.c_str() + tz + 1, "%d:%d", &oh, &om) == 2) {
            int offset = (oh * 3600 + om * 60) * (iso[tz] == '+' ? 1 : -1);
            t -= offset;
        }
    }
    return t;
}

std::string ClearRouteWindow::format_relative_age(const std::string& iso_start) {
    auto epoch = parse_iso_epoch(iso_start);
    if (epoch <= 0) return {};
    auto now = static_cast<std::int64_t>(std::time(nullptr));
    auto sec = now - epoch;
    if (sec < 60) return u8"几秒前";
    if (sec < 3600) return std::to_string(sec / 60) + u8"分钟前";
    if (sec < 86400) return std::to_string(sec / 3600) + u8"小时前";
    return std::to_string(sec / 86400) + u8"天前";
}

std::string ClearRouteWindow::host_from_url(const std::string& url) {
    auto p = url.find("://");
    size_t start = (p == std::string::npos) ? 0 : p + 3;
    auto at = url.find('@', start);
    auto slash = url.find('/', start);
    if (at != std::string::npos && (slash == std::string::npos || at < slash)) start = at + 1;
    size_t end = url.find_first_of(":/?#", start);
    return url.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

bool ClearRouteWindow::create_and_show() {
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d_factory_);
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                        reinterpret_cast<IUnknown**>(&dwrite_factory_));
    if (d2d_factory_) {
        D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
            D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_SOLID, 0.0f
        );
        d2d_factory_->CreateStrokeStyle(&props, nullptr, 0, &round_stroke_);
    }
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                     IID_PPV_ARGS(&wic_factory_));

    HINSTANCE hinst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = &ClearRouteWindow::WndProc;
    wc.hInstance = hinst;
    wc.hIcon = LoadIconW(hinst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"ClearRouteNativeWindow";
    RegisterClassExW(&wc);

    float initial_scale = get_hwnd_dpi_scale(nullptr);
    int w = static_cast<int>(std::round(1200.0f * initial_scale));
    int h = static_cast<int>(std::round(800.0f * initial_scale));
    int sx = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;

    hwnd_ = CreateWindowExW(
        0, wc.lpszClassName, L"ClearRoute",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        std::max(40, sx), std::max(40, sy), w, h,
        nullptr, nullptr, hinst, this
    );
    if (!hwnd_) return false;

    dpi_scale_ = get_hwnd_dpi_scale(hwnd_);
    recreate_edit_font();

    auto make_edit = [&](DWORD extra = 0) -> HWND {
        HWND e = CreateWindowExW(
            0, L"EDIT", L"",
            WS_CHILD | ES_AUTOHSCROLL | extra,
            0, 0, 100, 28, hwnd_, nullptr, hinst, nullptr
        );
        SendMessageW(e, WM_SETFONT, reinterpret_cast<WPARAM>(edit_font_), TRUE);
        return e;
    };
    edit_port_        = make_edit(ES_NUMBER);
    edit_sub_url_     = make_edit();
    edit_qa_name_     = make_edit();
    edit_qa_path_     = make_edit();
    edit_rule_value_  = make_edit();
    edit_rule_search_ = make_edit();
    edit_conn_search_ = make_edit();

    auto set_cue = [](HWND e, const wchar_t* text) {
        SendMessageW(e, 0x1501 /*EM_SETCUEBANNER*/, TRUE, reinterpret_cast<LPARAM>(text));
    };
    set_cue(edit_sub_url_, L"\u8f93\u5165 Clash / v2rayN \u8ba2\u9605\u94fe\u63a5\u4ee5\u4e0b\u8f7d...");
    set_cue(edit_qa_name_, L"\u5e94\u7528\u540d\u79f0\uff08\u53ef\u9009\uff09");
    set_cue(edit_qa_path_, L"\u8f93\u5165\u8fdb\u7a0b\u540d\uff08\u5982 codex.exe\uff09\u3001.exe \u8def\u5f84\u6216\u7a0b\u5e8f\u76ee\u5f55");
    set_cue(edit_rule_value_, L"\u8f93\u5165\u57df\u540d\u3001\u5173\u952e\u5b57\u3001IP \u6216\u7a0b\u5e8f\u8def\u5f84...");
    set_cue(edit_rule_search_, L"\u641c\u7d22\u89c4\u5219...");
    set_cue(edit_conn_search_, L"\u641c\u7d22\u8fdb\u7a0b\u3001\u4e3b\u673a\u6216\u89c4\u5219...");

    set_edit_text(edit_port_, std::to_string(settings_.value("mixed_port", 7890)));

    init_d2d();
    init_tray();

    ShowWindow(hwnd_, SW_SHOW);
    UpdateWindow(hwnd_);

    SetTimer(hwnd_, TIMER_POLL, 1000, nullptr);
    SetTimer(hwnd_, TIMER_CLOCK, 1000, nullptr);
    SetTimer(hwnd_, TIMER_ANIM, 40, nullptr);

    // Startup engine asynchronously
    submit_job([this]() {
        try {
            app_.startup();
            post_ui([this]() {
                startup_error_.clear();
                trigger_refresh(true);
            });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() {
                startup_error_ = err;
                trigger_refresh(false);
            });
        }
    });
    return true;
}

int ClearRouteWindow::run_message_loop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {
            HWND focus = GetFocus();
            if (!is_ime_composing(focus)) {
                if (focus == edit_sub_url_) { action_download_profile(); continue; }
                if (focus == edit_rule_value_) { action_add_custom_rule(); continue; }
                if (focus == edit_port_) {
                    int p = std::atoi(get_edit_text(edit_port_).c_str());
                    if (p >= 1 && p <= 65535 && p != settings_.value("mixed_port", 7890))
                        action_update_setting("mixed_port", p);
                    SetFocus(hwnd_);
                    continue;
                }
                if (focus == edit_qa_path_) {
                    std::string path = get_edit_text(edit_qa_path_);
                    if (!path.empty()) {
                        std::string name = get_edit_text(edit_qa_name_);
                        if (name.empty()) name = resolve_app_display_name(path);
                        set_edit_text(edit_qa_name_, "");
                        set_edit_text(edit_qa_path_, "");
                        quick_add_open_ = false;
                        action_add_whitelist_entries(json::array({{{"name", name}, {"path", path}}}), u8"已添加 " + name);
                    }
                    continue;
                }
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

bool ClearRouteWindow::init_d2d() {
    if (rt_ || !d2d_factory_ || !hwnd_) return rt_ != nullptr;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    D2D1_SIZE_U size = D2D1::SizeU(
        std::max<UINT>(1, rc.right - rc.left),
        std::max<UINT>(1, rc.bottom - rc.top)
    );
    D2D1_RENDER_TARGET_PROPERTIES rt_props = D2D1::RenderTargetProperties();
    rt_props.dpiX = 96.0f * dpi_scale_;
    rt_props.dpiY = 96.0f * dpi_scale_;
    HRESULT hr = d2d_factory_->CreateHwndRenderTarget(
        rt_props, D2D1::HwndRenderTargetProperties(hwnd_, size), &rt_
    );
    if (FAILED(hr)) return false;
    rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    win_w_ = (rc.right - rc.left) / dpi_scale_;
    win_h_ = (rc.bottom - rc.top) / dpi_scale_;
    return true;
}

void ClearRouteWindow::discard_d2d() {
    for (auto& kv : brush_cache_) if (kv.second) kv.second->Release();
    brush_cache_.clear();
    for (auto& kv : app_icon_cache_) if (kv.second) kv.second->Release();
    app_icon_cache_.clear();
    if (brand_bitmap_) { brand_bitmap_->Release(); brand_bitmap_ = nullptr; }
    for (auto& kv : text_cache_) if (kv.second) kv.second->Release();
    text_cache_.clear();
    if (rt_) { rt_->Release(); rt_ = nullptr; }
}

void ClearRouteWindow::recreate_edit_font() {
    if (edit_font_) DeleteObject(edit_font_);
    edit_font_ = CreateFontW(
        -static_cast<int>(std::round(15.0f * dpi_scale_)), 0, 0, 0, FW_NORMAL,
        FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI"
    );
    for (HWND e : {edit_port_, edit_sub_url_, edit_qa_name_, edit_qa_path_,
                   edit_rule_value_, edit_rule_search_, edit_conn_search_}) {
        if (e) SendMessageW(e, WM_SETFONT, reinterpret_cast<WPARAM>(edit_font_), TRUE);
    }
}

ID2D1SolidColorBrush* ClearRouteWindow::brush(uint32_t rgb, float alpha) {
    int a = static_cast<int>(std::round(alpha * 255.0f));
    auto key = std::make_pair(rgb, a);
    auto it = brush_cache_.find(key);
    if (it != brush_cache_.end()) return it->second;
    ID2D1SolidColorBrush* b = nullptr;
    if (rt_) rt_->CreateSolidColorBrush(hex_color(rgb, alpha), &b);
    brush_cache_[key] = b;
    return b;
}

IDWriteTextFormat* ClearRouteWindow::text_format(float size, bool bold,
                                                 DWRITE_TEXT_ALIGNMENT halign,
                                                 DWRITE_PARAGRAPH_ALIGNMENT valign) {
    auto key = std::make_tuple(static_cast<int>(std::round(size * 10)), bold,
                               static_cast<int>(halign), static_cast<int>(valign));
    auto it = text_cache_.find(key);
    if (it != text_cache_.end()) return it->second;
    IDWriteTextFormat* fmt = nullptr;
    if (dwrite_factory_) {
        dwrite_factory_->CreateTextFormat(
            L"Segoe UI", nullptr,
            bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            size, L"zh-CN", &fmt
        );
        if (fmt) {
            fmt->SetTextAlignment(halign);
            fmt->SetParagraphAlignment(valign);
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            IDWriteInlineObject* ellipsis = nullptr;
            if (SUCCEEDED(dwrite_factory_->CreateEllipsisTrimmingSign(fmt, &ellipsis))) {
                fmt->SetTrimming(&trim, ellipsis);
                ellipsis->Release();
            }
        }
    }
    text_cache_[key] = fmt;
    return fmt;
}

void ClearRouteWindow::draw_round_rect(const D2D1_RECT_F& r, float radius, uint32_t fill_rgb,
                                       uint32_t stroke_rgb, float stroke_w, float fill_alpha) {
    if (!rt_) return;
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, radius, radius);
    if (fill_alpha > 0.0f) rt_->FillRoundedRectangle(rr, brush(fill_rgb, fill_alpha));
    if (stroke_rgb != 0 && stroke_w > 0.0f) {
        D2D1_RECT_F inset = D2D1::RectF(r.left + 0.5f, r.top + 0.5f, r.right - 0.5f, r.bottom - 0.5f);
        rt_->DrawRoundedRectangle(D2D1::RoundedRect(inset, radius, radius), brush(stroke_rgb), stroke_w);
    }
}

void ClearRouteWindow::draw_text(const std::string& text, const D2D1_RECT_F& r, float size,
                                 uint32_t color_rgb, bool bold,
                                 DWRITE_TEXT_ALIGNMENT halign, DWRITE_PARAGRAPH_ALIGNMENT valign,
                                 bool elide) {
    if (!rt_ || text.empty()) return;
    auto wide = utf8_to_wide(text);
    auto* fmt = text_format(size, bold, halign, valign);
    if (!fmt) return;
    rt_->DrawText(
        wide.c_str(), static_cast<UINT32>(wide.size()), fmt, r, brush(color_rgb),
        elide ? D2D1_DRAW_TEXT_OPTIONS_CLIP : D2D1_DRAW_TEXT_OPTIONS_NONE
    );
}

float ClearRouteWindow::measure_text_width(const std::string& text, float size, bool bold) {
    if (!dwrite_factory_ || text.empty()) return 0.0f;
    auto wide = utf8_to_wide(text);
    auto* fmt = text_format(size, bold);
    if (!fmt) return 0.0f;
    IDWriteTextLayout* layout = nullptr;
    float w = 0.0f;
    if (SUCCEEDED(dwrite_factory_->CreateTextLayout(wide.c_str(), static_cast<UINT32>(wide.size()),
                                                    fmt, 2000.0f, 100.0f, &layout))) {
        DWRITE_TEXT_METRICS m{};
        if (SUCCEEDED(layout->GetMetrics(&m))) w = m.widthIncludingTrailingWhitespace;
        layout->Release();
    }
    return w;
}

void ClearRouteWindow::draw_badge(const std::string& text, float x, float y, float h,
                                  uint32_t bg_rgb, uint32_t fg_rgb, float& out_w,
                                  float font_size, float radius, float max_w) {
    float tw = measure_text_width(text, font_size, true);
    float w = tw + 16.0f;
    if (max_w > 0.0f && w > max_w) w = max_w;
    D2D1_RECT_F r = D2D1::RectF(x, y, x + w, y + h);
    draw_round_rect(r, radius, bg_rgb);
    draw_text(text, D2D1::RectF(x + 8.0f, y, x + w - 8.0f, y + h), font_size, fg_rgb, true,
              DWRITE_TEXT_ALIGNMENT_CENTER);
    out_w = w;
}

void ClearRouteWindow::draw_icon(const std::string& name, const D2D1_RECT_F& r,
                                 uint32_t color_rgb, float stroke_w) {
    if (!rt_) return;
    draw_vector_icon(rt_, brush(color_rgb), round_stroke_, name, r, stroke_w);
}

void ClearRouteWindow::draw_brand_logo(const D2D1_RECT_F& r) {
    if (!rt_) return;
    if (!brand_bitmap_ && wic_factory_) {
        HICON hicon = static_cast<HICON>(LoadImageW(
            GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, 128, 128, LR_DEFAULTCOLOR));
        if (hicon) {
            IWICBitmap* wic_bmp = nullptr;
            if (SUCCEEDED(wic_factory_->CreateBitmapFromHICON(hicon, &wic_bmp))) {
                IWICFormatConverter* conv = nullptr;
                if (SUCCEEDED(wic_factory_->CreateFormatConverter(&conv))) {
                    if (SUCCEEDED(conv->Initialize(wic_bmp, GUID_WICPixelFormat32bppPBGRA,
                                                   WICBitmapDitherTypeNone, nullptr, 0.0,
                                                   WICBitmapPaletteTypeCustom))) {
                        rt_->CreateBitmapFromWicBitmap(conv, nullptr, &brand_bitmap_);
                    }
                    conv->Release();
                }
                wic_bmp->Release();
            }
            DestroyIcon(hicon);
        }
    }
    if (brand_bitmap_) {
        rt_->DrawBitmap(brand_bitmap_, r, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return;
    }
    float w = r.right - r.left;
    float s = w / 46.0f;
    draw_round_rect(r, 12.0f * s, 0x1D2F5A);
    auto pt = [&](float x, float y) { return D2D1::Point2F(r.left + x * s, r.top + y * s); };
    auto* white = brush(0xFFFFFF);
    rt_->DrawLine(pt(13, 32), pt(24, 14), white, 2.2f * s, round_stroke_);
    rt_->DrawLine(pt(24, 14), pt(33, 31), white, 2.2f * s, round_stroke_);
    rt_->DrawLine(pt(13, 32), pt(33, 31), white, 2.2f * s, round_stroke_);
    for (auto p : {pt(13, 32), pt(24, 14), pt(33, 31)})
        rt_->FillEllipse(D2D1::Ellipse(p, 2.9f * s, 2.9f * s), white);
}

void ClearRouteWindow::draw_switch(const D2D1_RECT_F& r, bool checked, bool enabled) {
    float h = r.bottom - r.top;
    float alpha = enabled ? 1.0f : 0.55f;
    draw_round_rect(r, h * 0.5f, checked ? colors::Green : colors::BorderStrong, 0, 0, alpha);
    float pad = 3.0f;
    float knob = h - pad * 2.0f;
    float cx = checked ? (r.right - pad - knob * 0.5f) : (r.left + pad + knob * 0.5f);
    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, (r.top + r.bottom) * 0.5f), knob * 0.5f, knob * 0.5f),
                     brush(0xFFFFFF, alpha));
}

void ClearRouteWindow::draw_slider(const D2D1_RECT_F& r, const std::string& mode, bool enabled) {
    static const char* keys[4] = {"off", "whitelist", "sysproxy", "tun"};
    static const char* labels[4] = {u8"关闭", u8"白名单", u8"系统代理", u8"TUN"};
    static const uint32_t tones[4] = {0x6B7280, 0x16A34A, 0x2563EB, 0x7C3AED};
    float h = r.bottom - r.top;
    float pad = 3.0f;
    float seg = (r.right - r.left - pad * 2.0f) / 4.0f;
    int active = 0;
    for (int i = 0; i < 4; ++i) if (mode == keys[i]) active = i;

    draw_round_rect(r, h * 0.5f, colors::TrackBg, colors::Border, 1.0f, enabled ? 1.0f : 0.6f);
    D2D1_RECT_F thumb = D2D1::RectF(r.left + pad + active * seg, r.top + pad,
                                    r.left + pad + (active + 1) * seg, r.bottom - pad);
    draw_round_rect(thumb, (h - pad * 2.0f) * 0.5f, tones[active], 0, 0, enabled ? 1.0f : 0.6f);
    for (int i = 0; i < 4; ++i) {
        D2D1_RECT_F sr = D2D1::RectF(r.left + pad + i * seg, r.top, r.left + pad + (i + 1) * seg, r.bottom);
        draw_text(labels[i], sr, 14.0f, i == active ? 0xFFFFFF : colors::TextSecondary, true,
                  DWRITE_TEXT_ALIGNMENT_CENTER);
        if (enabled) {
            std::string m = keys[i];
            add_hit(sr, "takeover_" + m, "", [this, m]() { action_switch_takeover(m); });
        }
    }
}

void ClearRouteWindow::draw_progress_bar(const D2D1_RECT_F& r, float ratio,
                                         uint32_t chunk_rgb, bool indeterminate) {
    float rad = (r.bottom - r.top) * 0.5f;
    draw_round_rect(r, rad, colors::Border);
    float w = r.right - r.left;
    if (indeterminate) {
        float seg = w * 0.35f;
        float pos = std::fmod(anim_phase_, 1.0f) * (w + seg) - seg;
        float l = std::max(r.left, r.left + pos);
        float rr = std::min(r.right, r.left + pos + seg);
        if (rr > l) draw_round_rect(D2D1::RectF(l, r.top, rr, r.bottom), rad, chunk_rgb);
    } else {
        float clamped = std::max(0.0f, std::min(1.0f, ratio));
        if (clamped > 0.005f)
            draw_round_rect(D2D1::RectF(r.left, r.top, r.left + w * clamped, r.bottom), rad, chunk_rgb);
    }
}

void ClearRouteWindow::draw_icon_button(const D2D1_RECT_F& r, const std::string& id,
                                        const std::string& icon_name, const std::string& tooltip,
                                        bool primary, bool danger, bool enabled,
                                        std::function<void()> on_click) {
    bool hov = enabled && is_hovered(id);
    uint32_t bg = colors::Surface, border = colors::BorderStrong, fg = colors::TextSecondary;
    if (primary) {
        bg = !enabled ? 0x93C5FD : (hov ? colors::BrandHover : colors::Brand);
        border = bg;
        fg = 0xFFFFFF;
    } else if (danger) {
        bg = !enabled ? 0xFCA5A5 : (hov ? colors::RedHover : colors::Red);
        border = bg;
        fg = 0xFFFFFF;
    } else {
        bg = hov ? 0xEFF4F9 : colors::Surface;
        border = hov ? colors::TextSubtle : colors::BorderStrong;
        fg = enabled ? colors::TextSecondary : colors::TextSubtle;
    }
    draw_round_rect(r, layout::ControlRadius, bg, border, 1.0f);
    float cx = (r.left + r.right) * 0.5f, cy = (r.top + r.bottom) * 0.5f;
    draw_icon(icon_name, D2D1::RectF(cx - 8.5f, cy - 8.5f, cx + 8.5f, cy + 8.5f), fg);
    if (enabled && on_click) add_hit(r, id, tooltip, std::move(on_click));
}

void ClearRouteWindow::draw_pill_button(const D2D1_RECT_F& r, const std::string& id,
                                        const std::string& text, bool active,
                                        std::function<void()> on_click) {
    bool hov = is_hovered(id);
    uint32_t bg = active ? (hov ? colors::BrandHover : colors::Brand)
                         : (hov ? colors::PillHover : colors::TrackBg);
    uint32_t fg = active ? 0xFFFFFF : colors::TextSecondary;
    draw_round_rect(r, (r.bottom - r.top) * 0.5f, bg);
    draw_text(text, r, 13.5f, fg, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    add_hit(r, id, "", std::move(on_click));
}

void ClearRouteWindow::draw_dropdown_box(const D2D1_RECT_F& r, const std::string& id,
                                         const std::string& text, const std::string& tooltip,
                                         std::function<void()> on_click) {
    bool hov = is_hovered(id);
    draw_round_rect(r, layout::ControlRadius, colors::Surface,
                    hov ? colors::Brand : colors::BorderStrong, 1.0f);
    draw_text(text, D2D1::RectF(r.left + 11.0f, r.top, r.right - 28.0f, r.bottom),
              14.5f, colors::TextPrimary, false);
    float cy = (r.top + r.bottom) * 0.5f;
    draw_icon("chevron_down", D2D1::RectF(r.right - 22.0f, cy - 6.0f, r.right - 10.0f, cy + 6.0f),
              colors::TextMuted, 1.6f);
    add_hit(r, id, tooltip, std::move(on_click));
}

void ClearRouteWindow::draw_app_icon(const std::string& path, const std::string& fallback_name,
                                     const D2D1_RECT_F& r) {
    if (!rt_) return;
    std::string key = to_lower_ascii(path);
    auto it = app_icon_cache_.find(key);
    if (it == app_icon_cache_.end() && wic_factory_ && !path.empty()) {
        ID2D1Bitmap* bmp = nullptr;
        std::string target = path;
        // If directory, find primary .exe inside
        if (dir_exists(target)) {
            WIN32_FIND_DATAW fd{};
            HANDLE h = FindFirstFileW(utf8_to_wide(join_path(target, "*.exe")).c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                target = join_path(target, wide_to_utf8(fd.cFileName));
                FindClose(h);
            }
        }
        if (file_exists(target)) {
            SHFILEINFOW sfi{};
            if (SHGetFileInfoW(utf8_to_wide(target).c_str(), 0, &sfi, sizeof(sfi),
                               SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
                IWICBitmap* wic_bmp = nullptr;
                if (SUCCEEDED(wic_factory_->CreateBitmapFromHICON(sfi.hIcon, &wic_bmp))) {
                    IWICFormatConverter* conv = nullptr;
                    if (SUCCEEDED(wic_factory_->CreateFormatConverter(&conv))) {
                        if (SUCCEEDED(conv->Initialize(wic_bmp, GUID_WICPixelFormat32bppPBGRA,
                                                       WICBitmapDitherTypeNone, nullptr, 0.0,
                                                       WICBitmapPaletteTypeCustom))) {
                            rt_->CreateBitmapFromWicBitmap(conv, nullptr, &bmp);
                        }
                        conv->Release();
                    }
                    wic_bmp->Release();
                }
                DestroyIcon(sfi.hIcon);
            }
        }
        app_icon_cache_[key] = bmp;
        it = app_icon_cache_.find(key);
    }
    if (it != app_icon_cache_.end() && it->second) {
        rt_->DrawBitmap(it->second, r, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return;
    }
    static const uint32_t palette[5] = {0x465C91, 0x7158A6, 0x3E8375, 0xA96555, 0x4879A4};
    std::string label = "?";
    if (!fallback_name.empty()) {
        try {
            std::wstring w = utf8_to_wide(fallback_name);
            if (!w.empty()) {
                size_t take = (w[0] < 128 && w.size() >= 2 && w[1] < 128) ? 2 : 1;
                std::wstring sub = w.substr(0, take);
                for (wchar_t& ch : sub) {
                    if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
                }
                label = wide_to_utf8(sub);
            }
        } catch (...) {
            label = "?";
        }
    }
    draw_round_rect(r, 9.0f, palette[hash_str(fallback_name.empty() ? path : fallback_name) % 5]);
    draw_text(label, r, 14.0f, 0xFFFFFF, true, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void ClearRouteWindow::prune_app_icon_cache() {
    if (app_icon_cache_.empty()) return;
    std::set<std::string> active_keys;
    for (const auto& item : whitelist_) {
        std::string p = item.value("path", std::string{});
        if (!p.empty()) active_keys.insert(to_lower_ascii(p));
    }
    for (auto it = app_icon_cache_.begin(); it != app_icon_cache_.end();) {
        if (!active_keys.count(it->first)) {
            if (it->second) it->second->Release();
            it = app_icon_cache_.erase(it);
        } else {
            ++it;
        }
    }
}

void ClearRouteWindow::add_hit(const D2D1_RECT_F& r, const std::string& id,
                               const std::string& tooltip, std::function<void()> on_click,
                               bool hand, std::function<void()> on_right_click) {
    hits_.push_back({r, id, tooltip, std::move(on_click), hand, std::move(on_right_click)});
}

int ClearRouteWindow::show_popup_menu(float dip_x, float dip_y,
                                      const std::vector<std::string>& labels, int checked_idx) {
    HMENU menu = CreatePopupMenu();
    for (size_t i = 0; i < labels.size(); ++i) {
        if (labels[i] == "---") {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        } else {
            UINT flags = MF_STRING | (static_cast<int>(i) == checked_idx ? MF_CHECKED : 0);
            AppendMenuW(menu, flags, i + 1, utf8_to_wide(labels[i]).c_str());
        }
    }
    POINT pt{static_cast<LONG>(std::round(dip_x * dpi_scale_)),
             static_cast<LONG>(std::round(dip_y * dpi_scale_))};
    ClientToScreen(hwnd_, &pt);
    int cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_NONOTIFY,
                               pt.x, pt.y, hwnd_, nullptr);
    DestroyMenu(menu);
    return cmd > 0 ? cmd - 1 : -1;
}

std::string ClearRouteWindow::pick_file_dialog(const wchar_t* title, const wchar_t* filter) {
    wchar_t buf[MAX_PATH * 4]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrTitle = title;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = buf;
    ofn.nMaxFile = static_cast<DWORD>(sizeof(buf) / sizeof(wchar_t));
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) return wide_to_utf8(buf);
    return {};
}

std::string ClearRouteWindow::pick_folder_dialog(const wchar_t* title) {
    std::string out;
    IFileOpenDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        dlg->SetTitle(title);
        if (SUCCEEDED(dlg->Show(hwnd_))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item))) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                    out = wide_to_utf8(path);
                    CoTaskMemFree(path);
                }
                item->Release();
            }
        }
        dlg->Release();
    }
    return out;
}

namespace {
struct TextPromptState {
    float scale = 1.0f;
    std::string initial;
    std::string result;
    bool accepted = false;
    HWND edit = nullptr;
    HFONT font = nullptr;
};

LRESULT CALLBACK TextPromptProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<TextPromptState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            st = reinterpret_cast<TextPromptState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            return TRUE;
        }
        case WM_CREATE: {
            if (!st) return -1;
            auto sc = [&](int v) { return static_cast<int>(std::round(v * st->scale)); };
            st->font = CreateFontW(-sc(15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
            HINSTANCE hi = GetModuleHandleW(nullptr);
            st->edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", utf8_to_wide(st->initial).c_str(),
                                       WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                       sc(16), sc(18), sc(348), sc(32), hwnd, reinterpret_cast<HMENU>(101), hi, nullptr);
            SendMessageW(st->edit, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            SendMessageW(st->edit, EM_SETSEL, 0, -1);

            HWND cancel = CreateWindowExW(0, L"BUTTON", L"\u53d6\u6d88",
                                          WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                          sc(184), sc(66), sc(84), sc(32), hwnd, reinterpret_cast<HMENU>(IDCANCEL), hi, nullptr);
            SendMessageW(cancel, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            HWND ok = CreateWindowExW(0, L"BUTTON", L"\u786e\u5b9a",
                                      WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                      sc(278), sc(66), sc(86), sc(32), hwnd, reinterpret_cast<HMENU>(IDOK), hi, nullptr);
            SendMessageW(ok, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            SetFocus(st->edit);
            return 0;
        }
        case WM_COMMAND: {
            if (!st) break;
            int id = LOWORD(wParam);
            if (id == IDOK) {
                int len = GetWindowTextLengthW(st->edit);
                std::wstring buf(len + 1, L'\0');
                GetWindowTextW(st->edit, &buf[0], len + 1);
                buf.resize(len);
                std::string text = wide_to_utf8(buf);
                size_t a = text.find_first_not_of(" \t\r\n");
                size_t b = text.find_last_not_of(" \t\r\n");
                if (a != std::string::npos) {
                    st->result = text.substr(a, b - a + 1);
                    st->accepted = true;
                }
                DestroyWindow(hwnd);
            } else if (id == IDCANCEL) {
                DestroyWindow(hwnd);
            }
            return 0;
        }
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (st && st->font) { DeleteObject(st->font); st->font = nullptr; }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
} // namespace

std::string ClearRouteWindow::prompt_text_modal(const std::string& title, const std::string& initial_value) {
    TextPromptState st;
    st.scale = dpi_scale_;
    st.initial = initial_value;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &TextPromptProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"ClearRouteTextPromptDlg";
    RegisterClassExW(&wc);

    RECT pr{};
    GetWindowRect(hwnd_, &pr);
    int w = static_cast<int>(std::round(396 * dpi_scale_));
    int h = static_cast<int>(std::round(152 * dpi_scale_));
    int x = pr.left + (pr.right - pr.left - w) / 2;
    int y = pr.top + (pr.bottom - pr.top - h) / 2;
    HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        x = std::max<int>(mi.rcWork.left + 10, std::min<int>(x, mi.rcWork.right - w - 10));
        y = std::max<int>(mi.rcWork.top + 10, std::min<int>(y, mi.rcWork.bottom - h - 10));
    }

    HWND prev_focus = GetFocus();
    EnableWindow(hwnd_, FALSE);
    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME, wc.lpszClassName, utf8_to_wide(title).c_str(),
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        x, y, w, h, hwnd_, nullptr, wc.hInstance, &st
    );
    MSG msg{};
    BOOL gm = 0;
    while (IsWindow(dlg) && (gm = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE && !is_ime_composing(GetFocus())) {
            DestroyWindow(dlg);
            continue;
        }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN && !is_ime_composing(GetFocus())) {
            HWND f = GetFocus();
            if (f == GetDlgItem(dlg, IDCANCEL)) {
                DestroyWindow(dlg);
            } else {
                SendMessageW(dlg, WM_COMMAND, IDOK, 0);
            }
            continue;
        }
        if (IsDialogMessageW(dlg, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (IsWindow(dlg)) DestroyWindow(dlg);
    if (gm == 0) PostQuitMessage(static_cast<int>(msg.wParam));
    if (IsWindow(hwnd_)) {
        EnableWindow(hwnd_, TRUE);
        SetForegroundWindow(hwnd_);
        if (prev_focus && IsWindow(prev_focus)) SetFocus(prev_focus);
    }
    return st.accepted ? st.result : std::string{};
}

void ClearRouteWindow::place_edit(HWND edit, const D2D1_RECT_F& dip_rect) {
    frame_edits_.push_back({edit, dip_rect, true});
}

std::string ClearRouteWindow::get_edit_text(HWND edit) const {
    if (!edit) return {};
    int len = GetWindowTextLengthW(edit);
    std::wstring buf(len + 1, L'\0');
    GetWindowTextW(edit, &buf[0], len + 1);
    buf.resize(len);
    return wide_to_utf8(buf);
}

void ClearRouteWindow::set_edit_text(HWND edit, const std::string& text) {
    if (!edit) return;
    syncing_edits_ = true;
    SetWindowTextW(edit, utf8_to_wide(text).c_str());
    syncing_edits_ = false;
}

void ClearRouteWindow::sync_edit_placements() {
    HWND all[] = {edit_port_, edit_sub_url_, edit_qa_name_, edit_qa_path_,
                  edit_rule_value_, edit_rule_search_, edit_conn_search_};
    for (HWND e : all) {
        if (!e) continue;
        auto it = std::find_if(frame_edits_.begin(), frame_edits_.end(),
                               [e](const EditPlacement& ep) { return ep.hwnd == e && ep.visible; });
        if (it == frame_edits_.end()) {
            if (IsWindowVisible(e)) ShowWindow(e, SW_HIDE);
        } else {
            int x = static_cast<int>(std::round(it->rect.left * dpi_scale_));
            int y = static_cast<int>(std::round(it->rect.top * dpi_scale_));
            int w = std::max(10, static_cast<int>(std::round((it->rect.right - it->rect.left) * dpi_scale_)));
            int h = std::max(16, static_cast<int>(std::round((it->rect.bottom - it->rect.top) * dpi_scale_)));
            RECT cur{};
            GetWindowRect(e, &cur);
            MapWindowPoints(HWND_DESKTOP, hwnd_, reinterpret_cast<LPPOINT>(&cur), 2);
            if (!IsWindowVisible(e) || cur.left != x || cur.top != y ||
                (cur.right - cur.left) != w || (cur.bottom - cur.top) != h) {
                SetWindowPos(e, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
    }
}

void ClearRouteWindow::init_tray() {
    tray_data_.cbSize = sizeof(tray_data_);
    tray_data_.hWnd = hwnd_;
    tray_data_.uID = 1;
    tray_data_.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    tray_data_.uCallbackMessage = WM_APP_TRAY;
    tray_data_.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    std::wstring tip = utf8_to_wide(std::string("ClearRoute v") + CR_VERSION);
    wcsncpy_s(tray_data_.szTip, sizeof(tray_data_.szTip) / sizeof(wchar_t), tip.c_str(), _TRUNCATE);
    tray_added_ = Shell_NotifyIconW(NIM_ADD, &tray_data_) != FALSE;
}

void ClearRouteWindow::remove_tray() {
    if (tray_added_) {
        Shell_NotifyIconW(NIM_DELETE, &tray_data_);
        tray_added_ = false;
    }
}

void ClearRouteWindow::show_tray_menu() {
    std::string cur = settings_.value("takeover_mode", std::string("off"));
    std::vector<std::string> items = {
        u8"显示主界面", "---",
        u8"关闭接管", u8"白名单模式", u8"系统代理", u8"TUN 模式", "---",
        u8"退出 ClearRoute"
    };
    int checked = (cur == "off") ? 2 : (cur == "whitelist") ? 3 : (cur == "sysproxy") ? 4 : 5;
    HMENU menu = CreatePopupMenu();
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i] == "---") AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        else AppendMenuW(menu, MF_STRING | (static_cast<int>(i) == checked ? MF_CHECKED : 0),
                         i + 1, utf8_to_wide(items[i]).c_str());
    }
    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd_);
    int cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, hwnd_, nullptr);
    DestroyMenu(menu);
    if (cmd == 1) restore_from_tray();
    else if (cmd == 3) action_switch_takeover("off");
    else if (cmd == 4) action_switch_takeover("whitelist");
    else if (cmd == 5) action_switch_takeover("sysproxy");
    else if (cmd == 6) action_switch_takeover("tun");
    else if (cmd == 8) action_quit();
}

void ClearRouteWindow::restore_from_tray() {
    window_visible_ = true;
    ShowWindow(hwnd_, SW_SHOW);
    if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
    SetForegroundWindow(hwnd_);
    SetTimer(hwnd_, TIMER_POLL, 1000, nullptr);
    SetTimer(hwnd_, TIMER_ANIM, 40, nullptr);
    trigger_refresh(current_page_ == 1);
    request_repaint();
}

void ClearRouteWindow::hide_to_tray() {
    window_visible_ = false;
    ShowWindow(hwnd_, SW_HIDE);
    // Hibernate timers & trim working set so tray footprint drops to ~5-10 MB!
    KillTimer(hwnd_, TIMER_POLL);
    KillTimer(hwnd_, TIMER_ANIM);
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

void ClearRouteWindow::post_ui(std::function<void()> fn) {
    HWND target = nullptr;
    {
        std::lock_guard<std::mutex> lk(ui_mutex_);
        if (!ui_accepting_) return;
        ui_queue_.push_back(std::move(fn));
        target = hwnd_;
    }
    if (target) PostMessageW(target, WM_APP_UI_CALLBACK, 0, 0);
}

bool ClearRouteWindow::submit_job_internal(std::function<void()> job, bool force_when_closing) {
    {
        std::lock_guard<std::mutex> lk(job_mutex_);
        if (worker_stop_) return false;
        if (!job_accepting_ && !force_when_closing) return false;
        job_queue_.push_back(std::move(job));
    }
    job_cv_.notify_one();
    return true;
}

void ClearRouteWindow::submit_job(std::function<void()> job) {
    submit_job_internal(std::move(job), false);
}

void ClearRouteWindow::worker_loop() {
    while (true) {
        std::function<void()> job;
        {
            std::unique_lock<std::mutex> lk(job_mutex_);
            job_cv_.wait(lk, [this]() { return worker_stop_ || !job_queue_.empty(); });
            if (worker_stop_ && job_queue_.empty()) break;
            job = std::move(job_queue_.front());
            job_queue_.pop_front();
        }
        if (job) {
            try { job(); } catch (...) {}
        }
    }
}

void ClearRouteWindow::delay_worker_loop() {
    while (true) {
        std::pair<std::string, std::vector<std::string>> task;
        {
            std::unique_lock<std::mutex> lk(delay_mutex_);
            delay_cv_.wait(lk, [this]() { return delay_stop_.load() || !delay_queue_.empty(); });
            if (delay_stop_.load()) break;
            task = std::move(delay_queue_.front());
            delay_queue_.pop_front();
        }
        const std::string& group_name = task.first;
        for (const auto& node : task.second) {
            if (delay_stop_.load()) break;
            int delay = 0;
            try {
                auto r = app_.delay_test_proxy(node);
                delay = r.value("delay", 0);
            } catch (...) { delay = 0; }
            if (delay_stop_.load()) break;
            post_ui([this, group_name, node, delay]() {
                delays_[group_name][node] = delay;
                request_repaint();
            });
        }
        if (!delay_stop_.load()) {
            post_ui([this, group_name]() {
                testing_groups_.erase(group_name);
                show_toast(group_name + u8" 延迟测试已完成");
                request_repaint();
            });
        }
    }
}

void ClearRouteWindow::show_toast(const std::string& message) {
    toast_text_ = message;
    toast_until_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(3400);
    request_repaint();
}

void ClearRouteWindow::request_repaint() {
    if (hwnd_ && window_visible_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void ClearRouteWindow::switch_page(int page) {
    if (page == 4) rules_filter_dirty_ = true;
    current_page_ = page;
    trigger_refresh(page == 1);
    request_repaint();
}

void ClearRouteWindow::trigger_refresh(bool fetch_proxies) {
    if (closing_ || poll_in_flight_.exchange(true)) return;
    int page = current_page_;
    bool visible = window_visible_;
    submit_job([this, page, visible, fetch_proxies]() {
        json dash, profs, wl, crules, prx;
        std::vector<RuleEntry> sub_rules;
        std::string ver, prx_err;
        try {
            dash = app_.get_dashboard(visible && page == 5);
            profs = app_.list_profiles();
            wl = app_.list_whitelist();
            crules = app_.list_custom_rules();
            if (page == 4) {
                try { sub_rules = app_.list_subscription_rules(); } catch (...) {}
            }
            bool running = dash.value("engine", json::object()).value("running", false);
            if (running) {
                try {
                    auto v = MihomoProcessManager::client(dash.at("settings"), 650).get_version();
                    ver = v.value("version", std::string{});
                } catch (...) {}
                if (fetch_proxies || page == 1) {
                    try { prx = app_.get_proxies().value("proxies", json::object()); }
                    catch (const std::exception& e) { prx_err = e.what(); }
                }
            }
        } catch (...) {}

        poll_in_flight_.store(false);
        post_ui([this, dash = std::move(dash), profs = std::move(profs), wl = std::move(wl),
                 crules = std::move(crules), sub_rules = std::move(sub_rules),
                 prx = std::move(prx), ver = std::move(ver), prx_err = std::move(prx_err),
                 page, fetch_proxies]() mutable {
            if (!dash.is_object()) return;
            auto old_active = settings_.value("active_profile_id", std::string{});
            settings_ = dash.value("settings", settings_);
            auto new_active = settings_.value("active_profile_id", std::string{});
            if (old_active != new_active) {
                delays_.clear();
                group_open_.clear();
                proxies_ = json::object();
                rules_filter_dirty_ = true;
            }
            profiles_ = std::move(profs);
            whitelist_ = std::move(wl);
            prune_app_icon_cache();
            if (custom_rules_ != crules) {
                custom_rules_ = std::move(crules);
                rules_filter_dirty_ = true;
            }
            if (page == 4 && sub_rules.size() != subscription_rules_.size()) {
                subscription_rules_ = std::move(sub_rules);
                rules_filter_dirty_ = true;
            } else if (page == 4 && rules_filter_dirty_) {
                subscription_rules_ = std::move(sub_rules);
            }
            if (rules_filter_dirty_) rebuild_filtered_rules();

            auto eng = dash.value("engine", json::object());
            engine_running_ = eng.value("running", false);
            engine_installed_ = eng.value("installed", false);
            engine_started_at_ = eng.contains("started_at") && eng["started_at"].is_number()
                                     ? eng["started_at"].get<std::time_t>() : 0;
            engine_error_ = eng.contains("error") && eng["error"].is_string()
                                ? eng["error"].get<std::string>() : "";
            if (engine_running_) startup_error_.clear();
            if (!ver.empty()) engine_version_str_ = ver;
            else if (!engine_running_) engine_version_str_.clear();

            auto pf = dash.value("proxifyre", json::object());
            proxifyre_running_ = pf.value("process_running", false)
                                 || pf.value("service_state", std::string{}) == "RUNNING";

            auto tr = dash.value("traffic", json::object());
            up_speed_   = tr.value("upload", std::uint64_t{0});
            down_speed_ = tr.value("download", std::uint64_t{0});
            up_total_   = tr.value("upload_total", std::uint64_t{0});
            down_total_ = tr.value("download_total", std::uint64_t{0});

            if (GetFocus() != edit_port_) {
                std::string pstr = std::to_string(settings_.value("mixed_port", 7890));
                if (get_edit_text(edit_port_) != pstr) set_edit_text(edit_port_, pstr);
            }

            if (fetch_proxies || page == 1) {
                if (!prx.empty() || !engine_running_) proxies_ = std::move(prx);
                proxy_error_ = prx_err;
            }

            if (dash.contains("connections") && dash["connections"].is_array()) {
                auto now_sec = std::chrono::duration<double>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                decltype(conn_samples_) next_samples;
                decltype(conn_rates_) next_rates;
                for (const auto& c : dash["connections"]) {
                    std::string cid = c.value("id", std::string{});
                    if (cid.empty()) continue;
                    int cport = c.value("controller_port", 0);
                    auto up = c.value("upload", std::uint64_t{0});
                    auto dn = c.value("download", std::uint64_t{0});
                    auto key = std::make_pair(cport, cid);
                    next_samples[key] = {now_sec, up, dn};
                    auto it = conn_samples_.find(key);
                    if (it != conn_samples_.end()) {
                        double dt = now_sec - std::get<0>(it->second);
                        if (dt > 0.05) {
                            double ur = up > std::get<1>(it->second) ? (up - std::get<1>(it->second)) / dt : 0.0;
                            double dr = dn > std::get<2>(it->second) ? (dn - std::get<2>(it->second)) / dt : 0.0;
                            next_rates[key] = {ur, dr};
                        }
                    }
                }
                conn_samples_ = std::move(next_samples);
                conn_rates_ = std::move(next_rates);
                if (conn_paused_) conn_pending_rows_ = dash["connections"];
                else connections_ = dash["connections"];
            }
            request_repaint();
        });
    });
}

void ClearRouteWindow::draw_sidebar() {
    float sw = layout::SidebarWidth;
    rt_->FillRectangle(D2D1::RectF(0, 0, sw, win_h_), brush(colors::SidebarBg));
    rt_->DrawLine(D2D1::Point2F(sw - 0.5f, 0), D2D1::Point2F(sw - 0.5f, win_h_), brush(colors::Border), 1.0f);

    // Top traffic card
    D2D1_RECT_F tr = D2D1::RectF(12, 14, sw - 12, 82);
    draw_round_rect(tr, 10.0f, colors::Surface, colors::Border, 1.0f);
    draw_icon("arrow_up", D2D1::RectF(24, 24, 39, 39), colors::TextMuted);
    draw_text(format_bytes(static_cast<double>(up_speed_)) + "/s",
              D2D1::RectF(44, 21, sw - 24, 43), 13.5f, colors::TextBody, true, DWRITE_TEXT_ALIGNMENT_TRAILING);
    draw_icon("arrow_down", D2D1::RectF(24, 52, 39, 67), colors::TextMuted);
    draw_text(format_bytes(static_cast<double>(down_speed_)) + "/s",
              D2D1::RectF(44, 49, sw - 24, 71), 13.5f, colors::TextBody, true, DWRITE_TEXT_ALIGNMENT_TRAILING);

    // Nav items
    int enabled_wl = 0;
    for (const auto& item : whitelist_) if (item.value("enabled", true)) ++enabled_wl;

    float y = 96.0f;
    for (int i = 0; i < 6; ++i) {
        D2D1_RECT_F nr = D2D1::RectF(12, y, sw - 12, y + 44);
        std::string id = "nav_" + std::to_string(i);
        bool active = (current_page_ == i);
        bool hov = is_hovered(id);
        if (active) draw_round_rect(nr, 9.0f, colors::Surface, 0xDCE4EE, 1.0f);
        else if (hov) draw_round_rect(nr, 9.0f, 0xE3E9F2);

        uint32_t fg = active ? colors::Brand : (hov ? colors::TextPrimary : colors::TextSecondary);
        draw_icon(PAGE_ICONS[i], D2D1::RectF(26, y + 13, 44, y + 31), active ? colors::Brand : colors::TextMuted);
        draw_text(PAGE_NAMES[i], D2D1::RectF(54, y, sw - 48, y + 44), 15.5f, fg, active);

        if (i == 3) {
            float bw = 0;
            draw_badge(std::to_string(enabled_wl), sw - 46, y + 12, 20,
                       active ? colors::GreenBadge : 0xDDE4EE,
                       active ? colors::GreenDark : colors::TextSecondary, bw, 12.0f, 9.0f);
        }
        add_hit(nr, id, "", [this, i]() { switch_page(i); });
        y += 50.0f;
    }

    // Footer: uptime + connection dot
    float fy = win_h_ - 76.0f;
    rt_->DrawLine(D2D1::Point2F(12, fy), D2D1::Point2F(sw - 12, fy), brush(colors::Border), 1.0f);
    std::int64_t elapsed = (engine_running_ && engine_started_at_ > 0)
                               ? std::max<std::int64_t>(0, std::time(nullptr) - engine_started_at_) : 0;
    char tbuf[32];
    std::snprintf(tbuf, sizeof(tbuf), "%02lld : %02lld : %02lld",
                  static_cast<long long>(elapsed / 3600),
                  static_cast<long long>((elapsed / 60) % 60),
                  static_cast<long long>(elapsed % 60));
    draw_text(tbuf, D2D1::RectF(12, fy + 10, sw - 12, fy + 38), 17.5f, colors::TextPrimary, true,
              DWRITE_TEXT_ALIGNMENT_CENTER);

    std::string mode = settings_.value("takeover_mode", std::string("off"));
    bool connected = engine_running_ && engine_error_.empty() && mode != "off"
                     && (mode != "whitelist" || proxifyre_running_);
    float dot_x = sw * 0.5f - 28.0f;
    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dot_x, fy + 54.0f), 4.5f, 4.5f),
                     brush(connected ? colors::Green : colors::BorderStrong));
    draw_text(connected ? u8"已连接" : u8"已暂停",
              D2D1::RectF(dot_x + 10.0f, fy + 42.0f, sw - 12, fy + 66.0f),
              13.5f, colors::TextMuted, false);
}

void ClearRouteWindow::draw_toast() {
    if (toast_text_.empty() || std::chrono::steady_clock::now() > toast_until_) return;
    float tw = measure_text_width(toast_text_, 14.0f, false);
    float w = std::min(win_w_ - 60.0f, std::max(140.0f, tw + 40.0f));
    float h = 38.0f;
    float x = (win_w_ - w) * 0.5f;
    float y = win_h_ - h - 22.0f;
    draw_round_rect(D2D1::RectF(x, y, x + w, y + h), 19.0f, colors::ToastBg, 0, 0, 0.94f);
    draw_text(toast_text_, D2D1::RectF(x + 14, y, x + w - 14, y + h), 14.0f, 0xFFFFFF, false,
              DWRITE_TEXT_ALIGNMENT_CENTER);
}

void ClearRouteWindow::draw_tooltip() {
    if (hovered_tooltip_.empty() || mouse_x_ < 0) return;
    float tw = measure_text_width(hovered_tooltip_, 12.5f, false);
    float w = std::min(380.0f, tw + 20.0f);
    float h = 28.0f;
    float x = std::min(win_w_ - w - 12.0f, mouse_x_ + 14.0f);
    float y = std::min(win_h_ - h - 12.0f, mouse_y_ + 18.0f);
    draw_round_rect(D2D1::RectF(x, y, x + w, y + h), 6.0f, 0x1E293B, 0, 0, 0.92f);
    draw_text(hovered_tooltip_, D2D1::RectF(x + 10, y, x + w - 10, y + h), 12.5f, 0xFFFFFF, false);
}

void ClearRouteWindow::render() {
    if (!init_d2d()) return;
    hits_.clear();
    frame_edits_.clear();

    rt_->BeginDraw();
    rt_->Clear(hex_color(colors::CanvasBg));

    draw_sidebar();

    D2D1_RECT_F content = D2D1::RectF(layout::SidebarWidth, 0, win_w_, win_h_);
    rt_->PushAxisAlignedClip(content, D2D1_ANTIALIAS_MODE_ALIASED);
    switch (current_page_) {
        case 0: draw_home(content); break;
        case 1: draw_proxies(content); break;
        case 2: draw_profiles(content); break;
        case 3: draw_whitelist(content); break;
        case 4: draw_rules(content); break;
        case 5: draw_connections(content); break;
    }
    rt_->PopAxisAlignedClip();

    draw_toast();
    draw_tooltip();

    HRESULT hr = rt_->EndDraw();
    if (hr == static_cast<HRESULT>(D2DERR_RECREATE_TARGET)) discard_d2d();
    sync_edit_placements();

    // Clamp scroll offset if content shrank or window resized
    float max_scroll = std::max(0.0f, content_h_[current_page_] - (win_h_ - 40.0f));
    if (scroll_y_[current_page_] > max_scroll + 0.5f) {
        scroll_y_[current_page_] = max_scroll;
        request_repaint();
    }
}

LRESULT CALLBACK ClearRouteWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ClearRouteWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<ClearRouteWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<ClearRouteWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->handle_message(msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT ClearRouteWindow::handle_message(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = static_cast<LONG>(std::round(940.0f * dpi_scale_));
            mmi->ptMinTrackSize.y = static_cast<LONG>(std::round(620.0f * dpi_scale_));
            return 0;
        }
        case WM_DPICHANGED: {
            UINT new_dpi = HIWORD(wParam);
            dpi_scale_ = static_cast<float>(new_dpi) / 96.0f;
            auto* suggested = reinterpret_cast<RECT*>(lParam);
            SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            recreate_edit_font();
            discard_d2d();
            request_repaint();
            return 0;
        }
        case WM_SIZE: {
            if (wParam != SIZE_MINIMIZED && rt_) {
                UINT w = std::max<UINT>(1, LOWORD(lParam));
                UINT h = std::max<UINT>(1, HIWORD(lParam));
                rt_->Resize(D2D1::SizeU(w, h));
                win_w_ = w / dpi_scale_;
                win_h_ = h / dpi_scale_;
                request_repaint();
            }
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd_, &ps);
            render();
            EndPaint(hwnd_, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetTextColor(hdc, RGB(15, 23, 42));
            SetBkColor(hdc, RGB(255, 255, 255));
            return reinterpret_cast<LRESULT>(edit_bg_brush_);
        }
        case WM_COMMAND: {
            if (HIWORD(wParam) == EN_CHANGE && !syncing_edits_) {
                HWND src = reinterpret_cast<HWND>(lParam);
                if (src == edit_rule_search_) {
                    rules_filter_dirty_ = true;
                    rebuild_filtered_rules();
                    scroll_y_[4] = 0;
                    request_repaint();
                } else if (src == edit_conn_search_) {
                    scroll_y_[5] = 0;
                    request_repaint();
                }
            } else if (HIWORD(wParam) == EN_KILLFOCUS && reinterpret_cast<HWND>(lParam) == edit_port_) {
                int p = std::atoi(get_edit_text(edit_port_).c_str());
                if (p >= 1 && p <= 65535 && p != settings_.value("mixed_port", 7890))
                    action_update_setting("mixed_port", p);
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            mouse_x_ = GET_X_LPARAM(lParam) / dpi_scale_;
            mouse_y_ = GET_Y_LPARAM(lParam) / dpi_scale_;
            std::string prev = hovered_id_;
            hovered_id_.clear();
            hovered_tooltip_.clear();
            bool hand = false;
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (mouse_x_ >= it->rect.left && mouse_x_ <= it->rect.right &&
                    mouse_y_ >= it->rect.top && mouse_y_ <= it->rect.bottom) {
                    hovered_id_ = it->id;
                    hovered_tooltip_ = it->tooltip;
                    hand = it->hand_cursor;
                    break;
                }
            }
            SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));
            if (hovered_id_ != prev || !hovered_tooltip_.empty()) request_repaint();
            return 0;
        }
        case WM_LBUTTONDOWN: {
            float x = GET_X_LPARAM(lParam) / dpi_scale_;
            float y = GET_Y_LPARAM(lParam) / dpi_scale_;
            SetFocus(hwnd_);
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (x >= it->rect.left && x <= it->rect.right &&
                    y >= it->rect.top && y <= it->rect.bottom) {
                    auto cb = it->on_click;
                    if (cb) cb();
                    return 0;
                }
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            float x = GET_X_LPARAM(lParam) / dpi_scale_;
            float y = GET_Y_LPARAM(lParam) / dpi_scale_;
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (x >= it->rect.left && x <= it->rect.right &&
                    y >= it->rect.top && y <= it->rect.bottom && it->on_right_click) {
                    auto cb = it->on_right_click;
                    cb();
                    return 0;
                }
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            float max_scroll = std::max(0.0f, content_h_[current_page_] - (win_h_ - 40.0f));
            scroll_y_[current_page_] = std::max(0.0f, std::min(max_scroll,
                scroll_y_[current_page_] - (delta / 120.0f) * 56.0f));
            request_repaint();
            return 0;
        }
        case WM_TIMER: {
            if (wParam == TIMER_POLL) trigger_refresh(false);
            else if (wParam == TIMER_CLOCK) {
                if (!toast_text_.empty() && std::chrono::steady_clock::now() > toast_until_)
                    toast_text_.clear();
                request_repaint();
            } else if (wParam == TIMER_ANIM) {
                if (engine_downloading_ || profile_downloading_) {
                    anim_phase_ += 0.035f;
                    request_repaint();
                }
            }
            return 0;
        }
        case WM_APP_UI_CALLBACK: {
            std::deque<std::function<void()>> batch;
            {
                std::lock_guard<std::mutex> lk(ui_mutex_);
                if (!ui_accepting_) {
                    ui_queue_.clear();
                    return 0;
                }
                batch.swap(ui_queue_);
            }
            for (auto& fn : batch) if (fn) fn();
            return 0;
        }
        case WM_APP_TRAY: {
            if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) restore_from_tray();
            else if (lParam == WM_RBUTTONUP) show_tray_menu();
            return 0;
        }
        case WM_CLOSE: {
            if (allow_close_) {
                DestroyWindow(hwnd_);
            } else if (tray_added_ && !closing_) {
                hide_to_tray();
            } else {
                action_quit();
            }
            return 0;
        }
        case WM_DESTROY:
            KillTimer(hwnd_, TIMER_POLL);
            KillTimer(hwnd_, TIMER_CLOCK);
            KillTimer(hwnd_, TIMER_ANIM);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

// =========================================================================
// Backend Actions
// =========================================================================

void ClearRouteWindow::action_update_setting(const std::string& key, const json& value) {
    submit_job([this, key, value]() {
        try {
            app_.update_settings({{key, value}});
            post_ui([this]() { show_toast(u8"设置已保存"); trigger_refresh(false); });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); trigger_refresh(false); });
        }
    });
}

void ClearRouteWindow::action_switch_takeover(const std::string& mode) {
    if (takeover_busy_ || closing_) return;
    takeover_busy_ = true;
    request_repaint();
    submit_job([this, mode]() {
        try {
            app_.set_takeover_mode(mode);
            post_ui([this, mode]() {
                takeover_busy_ = false;
                startup_error_.clear();
                show_toast(u8"接管方式已更新");
                trigger_refresh(false);
            });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() {
                takeover_busy_ = false;
                startup_error_ = err;
                show_toast(err);
                trigger_refresh(false);
            });
        }
    });
}

void ClearRouteWindow::action_set_proxy_mode(const std::string& mode) {
    settings_["proxy_mode"] = mode;
    if (mode == "global") group_open_["GLOBAL"] = true;
    scroll_y_[1] = 0;
    request_repaint();
    submit_job([this, mode]() {
        try {
            app_.set_proxy_mode(mode);
            post_ui([this]() { show_toast(u8"代理模式已更新"); trigger_refresh(true); });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); trigger_refresh(true); });
        }
    });
}

void ClearRouteWindow::action_restart_engine() {
    submit_job([this]() {
        try {
            app_.restart_engine();
            post_ui([this]() { startup_error_.clear(); show_toast(u8"内核已启动"); trigger_refresh(true); });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { startup_error_ = err; show_toast(err); trigger_refresh(false); });
        }
    });
}

void ClearRouteWindow::action_toggle_download_engine() {
    if (engine_downloading_) {
        if (engine_committing_) return;
        if (engine_cancel_flag_) engine_cancel_flag_->store(true);
        engine_dl_text_ = u8"正在取消...";
        request_repaint();
        return;
    }
    engine_downloading_ = true;
    engine_committing_ = false;
    engine_dl_progress_ = -1.0f;
    engine_dl_text_ = engine_installed_ ? u8"正在检查最新版本..." : u8"正在查询最新版本...";
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    engine_cancel_flag_ = cancel;
    bool was_installed = engine_installed_;
    request_repaint();
    submit_job([this, cancel, was_installed]() {
        try {
            auto outcome = app_.download_engine([this](uint64_t done, uint64_t total) {
                post_ui([this, done, total]() {
                    if (!engine_downloading_) return;
                    if (total == UINT64_MAX) {
                        engine_committing_ = true;
                        engine_dl_progress_ = -1.0f;
                        engine_dl_text_ = u8"正在替换并重启内核...";
                    } else if (total > 0) {
                        engine_dl_progress_ = static_cast<float>(done) / static_cast<float>(total);
                        int pct = static_cast<int>(engine_dl_progress_ * 100.0f);
                        engine_dl_text_ = std::to_string(pct) + "% · " + format_bytes(static_cast<double>(done))
                                          + " / " + format_bytes(static_cast<double>(total));
                    } else {
                        engine_dl_progress_ = -1.0f;
                        engine_dl_text_ = u8"下载中 · " + format_bytes(static_cast<double>(done));
                    }
                    request_repaint();
                });
            }, cancel.get());
            post_ui([this, outcome, was_installed]() {
                engine_downloading_ = false;
                engine_committing_ = false;
                engine_cancel_flag_.reset();
                if (outcome == UpdateOutcome::Cancelled) show_toast(u8"已取消下载 / 更新");
                else if (outcome == UpdateOutcome::UpToDate) show_toast(u8"Mihomo 已是最新版本");
                else show_toast(was_installed ? u8"内核已更新并安装" : u8"内核已下载并安装");
                trigger_refresh(false);
            });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() {
                engine_downloading_ = false;
                engine_committing_ = false;
                engine_cancel_flag_.reset();
                startup_error_ = err;
                show_toast(err);
                trigger_refresh(false);
            });
        }
    });
}

void ClearRouteWindow::action_download_profile() {
    if (profile_downloading_) return;
    std::string url = get_edit_text(edit_sub_url_);
    if (url.empty()) { show_toast(u8"请输入订阅链接"); return; }
    profile_downloading_ = true;
    profile_dl_error_ = false;
    profile_dl_progress_ = -1.0f;
    profile_dl_text_ = u8"正在下载订阅...";
    request_repaint();
    submit_job([this, url]() {
        try {
            app_.download_profile(url, [this](uint64_t done, uint64_t total) {
                post_ui([this, done, total]() {
                    if (!profile_downloading_) return;
                    if (total > 0) {
                        profile_dl_progress_ = static_cast<float>(done) / static_cast<float>(total);
                        profile_dl_text_ = u8"正在接收订阅 " + std::to_string(static_cast<int>(profile_dl_progress_ * 100)) + "%";
                    } else {
                        profile_dl_text_ = u8"正在接收订阅 (" + format_bytes(static_cast<double>(done)) + ")...";
                    }
                    request_repaint();
                });
            });
            post_ui([this, url]() {
                profile_downloading_ = false;
                profile_dl_text_.clear();
                if (get_edit_text(edit_sub_url_) == url) set_edit_text(edit_sub_url_, "");
                show_toast(u8"订阅已下载，点击卡片即可启用");
                trigger_refresh(false);
            });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() {
                profile_downloading_ = false;
                profile_dl_error_ = true;
                profile_dl_text_ = u8"下载失败：" + err;
                show_toast(err);
                trigger_refresh(true);
            });
        }
    });
}

void ClearRouteWindow::action_import_profile() {
    auto path = pick_file_dialog(L"\u5bfc\u5165\u914d\u7f6e",
                                 L"\u8ba2\u9605\u914d\u7f6e (*.yaml;*.yml;*.txt)\0*.yaml;*.yml;*.txt\0\u6240\u6709\u6587\u4ef6 (*.*)\0*.*\0");
    if (path.empty()) return;
    submit_job([this, path]() {
        try {
            app_.import_profile(path);
            post_ui([this]() { show_toast(u8"配置已导入"); trigger_refresh(true); });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); });
        }
    });
}

void ClearRouteWindow::action_update_all_profiles() {
    show_toast(u8"正在更新全部订阅...");
    submit_job([this]() {
        try {
            auto res = app_.update_all_profiles();
            size_t ok = res.value("updated", json::array()).size();
            size_t fail = res.value("errors", json::array()).size();
            post_ui([this, ok, fail]() {
                rules_filter_dirty_ = true;
                show_toast(u8"已更新 " + std::to_string(ok) + u8" 个配置，失败 " + std::to_string(fail) + u8" 个");
                trigger_refresh(true);
            });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); });
        }
    });
}

void ClearRouteWindow::action_activate_profile(const std::string& id) {
    if (id == settings_.value("active_profile_id", std::string{})) return;
    confirm_delete_profile_id_.clear();
    show_toast(u8"正在切换订阅并同步节点与规则...");
    submit_job([this, id]() {
        try {
            auto p = app_.activate_profile(id);
            std::string name = p.value("name", id);
            post_ui([this, name]() {
                rules_filter_dirty_ = true;
                show_toast(u8"已启用订阅：" + name);
                trigger_refresh(true);
            });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); });
        }
    });
}

void ClearRouteWindow::action_rename_profile(const std::string& id, const std::string& new_name) {
    submit_job([this, id, new_name]() {
        try {
            app_.rename_profile(id, new_name);
            post_ui([this, new_name]() { show_toast(u8"已重命名为：" + new_name); trigger_refresh(false); });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); });
        }
    });
}

void ClearRouteWindow::action_update_profile(const std::string& id) {
    submit_job([this, id]() {
        try {
            app_.update_profile(id);
            post_ui([this]() {
                rules_filter_dirty_ = true;
                show_toast(u8"订阅已更新");
                trigger_refresh(true);
            });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); });
        }
    });
}

void ClearRouteWindow::action_delete_profile(const std::string& id) {
    confirm_delete_profile_id_.clear();
    submit_job([this, id]() {
        try {
            app_.delete_profile(id);
            post_ui([this]() { show_toast(u8"配置已删除"); trigger_refresh(true); });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); });
        }
    });
}

void ClearRouteWindow::action_delay_group(const std::string& group_name) {
    if (closing_ || testing_groups_.count(group_name)) return;
    if (!proxies_.contains(group_name)) return;
    auto all = proxies_[group_name].value("all", std::vector<std::string>{});
    if (all.empty()) return;
    testing_groups_.insert(group_name);
    show_toast(u8"正在逐个测速 " + group_name + u8"（共 " + std::to_string(all.size()) + u8" 个节点）...");
    {
        std::lock_guard<std::mutex> lk(delay_mutex_);
        delay_queue_.emplace_back(group_name, std::move(all));
    }
    delay_cv_.notify_one();
}

void ClearRouteWindow::action_select_node(const std::string& group, const std::string& node) {
    submit_job([this, group, node]() {
        try {
            app_.select_proxy(group, node);
            post_ui([this]() { show_toast(u8"节点已选择"); trigger_refresh(true); });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); });
        }
    });
}

void ClearRouteWindow::action_add_whitelist_entries(const json& entries, const std::string& label) {
    submit_job([this, entries, label]() {
        try {
            json res = app_.add_whitelist_entries(entries);
            std::string pf_action = res.is_object() ? res.value("proxifyre_action", std::string{}) : std::string{};
            post_ui([this, label, pf_action]() {
                if (pf_action == "restarted") show_toast(label + u8"，已自动重启 ProxiFyre");
                else if (pf_action == "stopped") show_toast(label + u8"，ProxiFyre 已进入待机");
                else show_toast(label);
                trigger_refresh(false);
            });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); });
        }
    });
}

void ClearRouteWindow::action_update_whitelist(const std::string& id, const json& patch) {
    submit_job([this, id, patch]() {
        try {
            json res = app_.update_whitelist_item(id, patch);
            std::string pf_action = res.is_object() ? res.value("proxifyre_action", std::string{}) : std::string{};
            post_ui([this, pf_action]() {
                if (pf_action == "restarted") show_toast(u8"白名单已更新，已自动重启 ProxiFyre");
                else if (pf_action == "stopped") show_toast(u8"白名单已更新，ProxiFyre 已停止（无启用应用）");
                else show_toast(u8"白名单已更新");
                trigger_refresh(false);
            });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); trigger_refresh(false); });
        }
    });
}

void ClearRouteWindow::action_delete_whitelist(const std::string& id) {
    if (expanded_whitelist_id_ == id) expanded_whitelist_id_.clear();
    submit_job([this, id]() {
        try {
            json res = app_.delete_whitelist_item(id);
            std::string pf_action = res.is_object() ? res.value("proxifyre_action", std::string{}) : std::string{};
            post_ui([this, pf_action]() {
                if (pf_action == "restarted") show_toast(u8"已移除应用并重启 ProxiFyre");
                else if (pf_action == "stopped") show_toast(u8"已移除应用，ProxiFyre 已停止（无启用应用）");
                else show_toast(u8"已从白名单移除");
                trigger_refresh(false);
            });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); });
        }
    });
}

void ClearRouteWindow::action_add_custom_rule() {
    std::string val = get_edit_text(edit_rule_value_);
    if (val.empty() && rule_type_ != "MATCH") {
        show_toast(u8"请输入需要匹配的内容");
        SetFocus(edit_rule_value_);
        return;
    }
    json rule = {{"type", rule_type_}, {"value", rule_type_ == "MATCH" ? "" : val}, {"target", rule_target_}};
    submit_job([this, rule, val]() {
        try {
            app_.add_custom_rule(rule);
            post_ui([this, val]() {
                if (get_edit_text(edit_rule_value_) == val) set_edit_text(edit_rule_value_, "");
                show_toast(u8"规则已置顶");
                trigger_refresh(false);
            });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); });
        }
    });
}

void ClearRouteWindow::action_delete_custom_rule(const std::string& id) {
    submit_job([this, id]() {
        try {
            app_.delete_custom_rule(id);
            post_ui([this]() { show_toast(u8"规则已删除"); trigger_refresh(false); });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); });
        }
    });
}

void ClearRouteWindow::action_close_connection(int controller_port, const std::string& id) {
    submit_job([this, controller_port, id]() {
        try {
            app_.close_connection(controller_port, id);
            post_ui([this]() { show_toast(u8"连接已断开"); trigger_refresh(false); });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); });
        }
    });
}

void ClearRouteWindow::action_close_all_connections() {
    submit_job([this]() {
        try {
            app_.close_all_connections();
            post_ui([this]() { show_toast(u8"活动连接已断开"); trigger_refresh(false); });
        } catch (const std::exception& e) {
            std::string err = e.what();
            post_ui([this, err]() { show_toast(err); });
        }
    });
}

void ClearRouteWindow::action_quit() {
    if (closing_) return;
    closing_ = true;
    KillTimer(hwnd_, TIMER_POLL);
    KillTimer(hwnd_, TIMER_CLOCK);
    KillTimer(hwnd_, TIMER_ANIM);

    if (engine_cancel_flag_) engine_cancel_flag_->store(true);
    delay_stop_.store(true);
    {
        std::lock_guard<std::mutex> lk(delay_mutex_);
        delay_queue_.clear();
    }
    delay_cv_.notify_all();

    {
        std::lock_guard<std::mutex> lk(job_mutex_);
        job_accepting_ = false;
    }

    submit_job_internal([this]() {
        std::string err;
        try {
            app_.shutdown();
        } catch (const std::exception& e) {
            err = e.what();
        } catch (...) {
            err = u8"退出清理发生未知错误";
        }
        post_ui([this, err]() {
            if (!err.empty()) {
                std::wstring msg = utf8_to_wide(
                    u8"退出时清理代理/内核资源失败：\n" + err + u8"\n\n点击“重试”再次尝试清理，或点击“取消”保留窗口以便排查。"
                );
                int choice = MessageBoxW(hwnd_, msg.c_str(), L"ClearRoute", MB_RETRYCANCEL | MB_ICONWARNING);
                if (choice == IDRETRY) {
                    closing_ = false;
                    {
                        std::lock_guard<std::mutex> lk(job_mutex_);
                        job_accepting_ = true;
                    }
                    action_quit();
                    return;
                }
                closing_ = false;
                {
                    std::lock_guard<std::mutex> lk(job_mutex_);
                    job_accepting_ = true;
                }
                delay_stop_.store(false);
                if (window_visible_) {
                    SetTimer(hwnd_, TIMER_POLL, 1000, nullptr);
                    SetTimer(hwnd_, TIMER_CLOCK, 1000, nullptr);
                    SetTimer(hwnd_, TIMER_ANIM, 40, nullptr);
                }
                startup_error_ = err;
                show_toast(err);
                return;
            }
            {
                std::lock_guard<std::mutex> lk(ui_mutex_);
                ui_accepting_ = false;
                ui_queue_.clear();
            }
            allow_close_ = true;
            remove_tray();
            DestroyWindow(hwnd_);
        });
    }, true);
}

} // namespace cr::ui
