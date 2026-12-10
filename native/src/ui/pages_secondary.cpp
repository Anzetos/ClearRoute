#include "d2d_window.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

namespace cr::ui {

namespace {
const std::vector<std::pair<std::string, std::string>> AI_PRESET = {
    {"Codex", "codex.exe"},
    {"ChatGPT", "ChatGPT.exe"},
    {"Claude", "claude.exe"},
    {"Antigravity", "Antigravity.exe"},
};
const std::vector<std::string> RULE_TYPES = {
    "DOMAIN", "DOMAIN-SUFFIX", "DOMAIN-KEYWORD", "DOMAIN-WILDCARD", "GEOSITE", "GEOIP",
    "IP-CIDR", "IP-CIDR6", "IP-ASN", "PROCESS-NAME", "PROCESS-PATH", "RULE-SET", "MATCH"
};

std::string lower_copy(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

bool contains_ci(const std::string& hay, const std::string& needle_lower) {
    if (needle_lower.empty()) return true;
    return lower_copy(hay).find(needle_lower) != std::string::npos;
}

std::string resolve_ai_preset_target(const std::string& label, const std::string& exe,
                                     const std::vector<RunningApp>& running) {
    std::string label_l = lower_copy(label);
    std::string exe_l = lower_copy(exe);
    bool want_dir = (label == "Antigravity" || label == "ChatGPT");

    // 1. Check currently running apps (handles WindowsApps / custom install folders cleanly)
    for (const auto& app : running) {
        if (lower_copy(app.name).find(label_l) != std::string::npos ||
            lower_copy(app.primary_exe).find(exe_l) != std::string::npos) {
            return want_dir ? app.path : (!app.primary_exe.empty() ? app.primary_exe : app.path);
        }
    }

    // 2. Search PATH environment variable for the executable
    wchar_t found[MAX_PATH * 2]{};
    if (SearchPathW(nullptr, utf8_to_wide(exe).c_str(), nullptr,
                    static_cast<DWORD>(sizeof(found) / sizeof(wchar_t)), found, nullptr) > 0) {
        std::string full = wide_to_utf8(found);
        if (want_dir) {
            auto slash = full.find_last_of("\\/");
            if (slash != std::string::npos) return full.substr(0, slash);
        }
        return full;
    }

    // 3. Check standard %LOCALAPPDATA% install directories for desktop clients
    wchar_t local_app[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", local_app, MAX_PATH) > 0) {
        std::string base = wide_to_utf8(local_app);
        if (label == "Antigravity") {
            std::string dir = join_path(base, "Programs\\antigravity");
            if (dir_exists(dir)) return dir;
        } else if (label == "Claude") {
            std::string dir = join_path(base, "AnthropicClaude");
            if (dir_exists(dir)) return dir;
        }
    }

    // 4. Fallback to bare .exe name
    return exe;
}

std::string mode_cn(const std::string& m) {
    if (m == "global") return u8"全局";
    if (m == "direct") return u8"直连";
    return u8"规则";
}

// Lightweight native Win32 modal dialog for selecting from running desktop apps
struct RunningAppsModalState {
    HWND hwnd = nullptr;
    HWND search = nullptr;
    HWND list = nullptr;
    HWND add_btn = nullptr;
    HFONT font = nullptr;
    HFONT font_bold = nullptr;
    HFONT font_small = nullptr;
    float scale = 1.0f;
    std::vector<RunningApp> all_apps;
    std::vector<HICON> all_icons;
    std::vector<size_t> shown_indices;
    std::set<std::string> known;
    RunningApp chosen;
    bool accepted = false;
};

void populate_running_list(RunningAppsModalState* st) {
    SendMessageW(st->list, LB_RESETCONTENT, 0, 0);
    st->shown_indices.clear();
    int len = GetWindowTextLengthW(st->search);
    std::wstring q(len + 1, L'\0');
    GetWindowTextW(st->search, &q[0], len + 1);
    q.resize(len);
    std::string ql = lower_copy(wide_to_utf8(q));

    for (size_t i = 0; i < st->all_apps.size(); ++i) {
        const auto& app = st->all_apps[i];
        if (!ql.empty() && !contains_ci(app.name + " " + app.path, ql)) continue;
        SendMessageW(st->list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(utf8_to_wide(app.name).c_str()));
        st->shown_indices.push_back(i);
    }
    EnableWindow(st->add_btn, FALSE);
}

LRESULT CALLBACK RunningModalProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<RunningAppsModalState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            st = reinterpret_cast<RunningAppsModalState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            st->hwnd = hwnd;
            auto sc = [&](int v) { return static_cast<int>(std::round(v * st->scale)); };
            st->font = CreateFontW(-sc(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                   DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
            st->font_bold = CreateFontW(-sc(14), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                        DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
            st->font_small = CreateFontW(-sc(12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                         OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                         DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
            st->all_icons.resize(st->all_apps.size(), nullptr);
            for (size_t i = 0; i < st->all_apps.size(); ++i) {
                std::string target = !st->all_apps[i].primary_exe.empty() ? st->all_apps[i].primary_exe : st->all_apps[i].path;
                SHFILEINFOW sfi{};
                if (SHGetFileInfoW(utf8_to_wide(target).c_str(), 0, &sfi, sizeof(sfi),
                                   SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
                    st->all_icons[i] = sfi.hIcon;
                }
            }
            HINSTANCE hi = GetModuleHandleW(nullptr);
            st->search = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                         sc(16), sc(14), sc(588), sc(32), hwnd, reinterpret_cast<HMENU>(101), hi, nullptr);
            SendMessageW(st->search, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            SendMessageW(st->search, 0x1501, TRUE,
                         reinterpret_cast<LPARAM>(L"\u641c\u7d22\u8fd0\u884c\u4e2d\u7684\u5e94\u7528\u6216\u8def\u5f84..."));
            st->list = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                                       WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_OWNERDRAWFIXED
                                       | LBS_HASSTRINGS | LBS_NOINTEGRALHEIGHT,
                                       sc(16), sc(56), sc(588), sc(364), hwnd, reinterpret_cast<HMENU>(102), hi, nullptr);
            SendMessageW(st->list, LB_SETITEMHEIGHT, 0, sc(52));
            st->add_btn = CreateWindowExW(0, L"BUTTON", L"\u6dfb\u52a0\u6240\u9009\u5e94\u7528",
                                          WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                                          sc(490), sc(432), sc(114), sc(34), hwnd, reinterpret_cast<HMENU>(IDOK), hi, nullptr);
            SendMessageW(st->add_btn, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            HWND cancel = CreateWindowExW(0, L"BUTTON", L"\u53d6\u6d88",
                                          WS_CHILD | WS_VISIBLE,
                                          sc(392), sc(432), sc(88), sc(34), hwnd, reinterpret_cast<HMENU>(IDCANCEL), hi, nullptr);
            SendMessageW(cancel, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            populate_running_list(st);
            return 0;
        }
        case WM_DRAWITEM: {
            if (!st) break;
            auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
            if (dis->CtlID != 102 || dis->itemID == static_cast<UINT>(-1)
                || dis->itemID >= st->shown_indices.size()) break;
            size_t app_idx = st->shown_indices[dis->itemID];
            const auto& app = st->all_apps[app_idx];
            bool already = st->known.count(lower_copy(app.path)) > 0;
            bool selected = (dis->itemState & ODS_SELECTED) != 0;
            auto sc = [&](int v) { return static_cast<int>(std::round(v * st->scale)); };

            HDC hdc = dis->hDC;
            RECT r = dis->rcItem;
            HBRUSH bg = CreateSolidBrush(selected ? RGB(239, 246, 255) : RGB(255, 255, 255));
            FillRect(hdc, &r, bg);
            DeleteObject(bg);

            // Bottom subtle divider
            HPEN pen = CreatePen(PS_SOLID, 1, RGB(238, 242, 247));
            HGDIOBJ old_pen = SelectObject(hdc, pen);
            MoveToEx(hdc, r.left + sc(10), r.bottom - 1, nullptr);
            LineTo(hdc, r.right - sc(10), r.bottom - 1);
            SelectObject(hdc, old_pen);
            DeleteObject(pen);

            int icon_sz = sc(32);
            int ix = r.left + sc(12);
            int iy = r.top + (r.bottom - r.top - icon_sz) / 2;
            if (st->all_icons[app_idx]) {
                DrawIconEx(hdc, ix, iy, st->all_icons[app_idx], icon_sz, icon_sz, 0, nullptr, DI_NORMAL);
            } else {
                HBRUSH fb = CreateSolidBrush(RGB(71, 85, 105));
                RECT ir{ix, iy, ix + icon_sz, iy + icon_sz};
                FillRect(hdc, &ir, fb);
                DeleteObject(fb);
            }

            SetBkMode(hdc, TRANSPARENT);
            int tx = ix + icon_sz + sc(12);
            RECT r1{tx, r.top + sc(6), r.right - sc(12), r.top + sc(26)};
            RECT r2{tx, r.top + sc(27), r.right - sc(12), r.bottom - sc(4)};

            std::string title = app.name + u8"  ·  " + std::to_string(app.process_count) + u8" 个进程"
                              + (already ? u8"（已在白名单）" : "");
            HGDIOBJ old_font = SelectObject(hdc, st->font_bold);
            SetTextColor(hdc, already ? RGB(148, 163, 184) : RGB(15, 23, 42));
            DrawTextW(hdc, utf8_to_wide(title).c_str(), -1, &r1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            SelectObject(hdc, st->font_small);
            SetTextColor(hdc, RGB(100, 116, 139));
            DrawTextW(hdc, utf8_to_wide(app.path).c_str(), -1, &r2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);
            SelectObject(hdc, old_font);
            return TRUE;
        }
        case WM_COMMAND: {
            if (!st) break;
            int id = LOWORD(wParam), code = HIWORD(wParam);
            if (id == 101 && code == EN_CHANGE) {
                populate_running_list(st);
            } else if (id == 102 && (code == LBN_SELCHANGE || code == LBN_DBLCLK)) {
                int idx = static_cast<int>(SendMessageW(st->list, LB_GETCURSEL, 0, 0));
                bool ok = idx >= 0 && idx < static_cast<int>(st->shown_indices.size())
                          && !st->known.count(lower_copy(st->all_apps[st->shown_indices[idx]].path));
                EnableWindow(st->add_btn, ok ? TRUE : FALSE);
                if (code == LBN_DBLCLK && ok) {
                    st->chosen = st->all_apps[st->shown_indices[idx]];
                    st->accepted = true;
                    DestroyWindow(hwnd);
                }
            } else if (id == IDOK) {
                int idx = static_cast<int>(SendMessageW(st->list, LB_GETCURSEL, 0, 0));
                if (idx >= 0 && idx < static_cast<int>(st->shown_indices.size())
                    && !st->known.count(lower_copy(st->all_apps[st->shown_indices[idx]].path))) {
                    st->chosen = st->all_apps[st->shown_indices[idx]];
                    st->accepted = true;
                    DestroyWindow(hwnd);
                }
            } else if (id == IDCANCEL) {
                DestroyWindow(hwnd);
            }
            return 0;
        }
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (st) {
                for (HICON ic : st->all_icons) if (ic) DestroyIcon(ic);
                st->all_icons.clear();
                if (st->font) { DeleteObject(st->font); st->font = nullptr; }
                if (st->font_bold) { DeleteObject(st->font_bold); st->font_bold = nullptr; }
                if (st->font_small) { DeleteObject(st->font_small); st->font_small = nullptr; }
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
} // namespace

void ClearRouteWindow::open_running_apps_modal() {
    RunningAppsModalState st;
    st.scale = dpi_scale_;
    st.all_apps = scan_grouped_running_apps();
    for (const auto& item : whitelist_) {
        std::string p = item.value("path", std::string{});
        if (!p.empty()) st.known.insert(lower_copy(p));
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &RunningModalProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"ClearRouteRunningAppsDlg";
    RegisterClassExW(&wc);

    RECT pr{};
    GetWindowRect(hwnd_, &pr);
    int w = static_cast<int>(std::round(636 * dpi_scale_));
    int h = static_cast<int>(std::round(516 * dpi_scale_));
    int x = pr.left + (pr.right - pr.left - w) / 2;
    int y = pr.top + (pr.bottom - pr.top - h) / 2;
    HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        w = std::min<int>(w, static_cast<int>(mi.rcWork.right - mi.rcWork.left) - 20);
        h = std::min<int>(h, static_cast<int>(mi.rcWork.bottom - mi.rcWork.top) - 20);
        x = std::max<int>(mi.rcWork.left + 10, std::min<int>(x, mi.rcWork.right - w - 10));
        y = std::max<int>(mi.rcWork.top + 10, std::min<int>(y, mi.rcWork.bottom - h - 10));
    }

    EnableWindow(hwnd_, FALSE);
    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME, wc.lpszClassName, L"\u4ece\u6b63\u5728\u8fd0\u884c\u7684\u5e94\u7528\u9009\u62e9",
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        x, y, w, h, hwnd_, nullptr, wc.hInstance, &st
    );
    MSG msg{};
    BOOL gm = 0;
    while (IsWindow(dlg) && (gm = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) { DestroyWindow(dlg); continue; }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (IsWindow(dlg)) DestroyWindow(dlg);
    if (gm == 0) PostQuitMessage(static_cast<int>(msg.wParam));
    if (IsWindow(hwnd_)) {
        EnableWindow(hwnd_, TRUE);
        SetForegroundWindow(hwnd_);
    }

    if (st.accepted) {
        action_add_whitelist_entries(
            json::array({{{"name", st.chosen.name}, {"path", st.chosen.path}}}),
            u8"已添加 " + st.chosen.name
        );
    }
}

// =========================================================================
// Page 3: Whitelist (Clickable rows + Inline Protocol & Route Drawer)
// =========================================================================

void ClearRouteWindow::draw_whitelist(const D2D1_RECT_F& area) {
    float x0 = area.left + layout::PagePadX;
    float w = (area.right - area.left) - layout::PagePadX * 2.0f;
    float y = layout::PagePadY - scroll_y_[3];

    // Header
    draw_text(u8"应用白名单", D2D1::RectF(x0, y, x0 + 180, y + 36), 23.0f, colors::TextPrimary, true);
    float bw = 0;
    draw_badge(proxifyre_running_ ? u8"ProxiFyre 运行中" : u8"ProxiFyre 未运行",
               x0 + measure_text_width(u8"应用白名单", 23.0f, true) + 14.0f, y + 6.0f, 25.0f,
               proxifyre_running_ ? colors::GreenBadge : colors::TrackBg,
               proxifyre_running_ ? colors::GreenDark : colors::TextMuted, bw, 12.5f, 7.0f);

    D2D1_RECT_F add_btn = D2D1::RectF(x0 + w - 42, y - 2, x0 + w, y + 38);
    draw_icon_button(add_btn, "wl_add_menu", "plus", u8"添加白名单应用", true, false, true, [this, add_btn]() {
        std::vector<std::string> opts = {
            u8"从正在运行的应用选择…",
            u8"手动输入进程名或路径",
            "---",
            u8"选择程序目录…",
            u8"选择 .exe 文件…",
            "---",
            u8"一键导入主流 AI 客户端 / CLI 预设"
        };
        int picked = show_popup_menu(add_btn.left - 160, add_btn.bottom + 4, opts);
        if (picked == 0) {
            open_running_apps_modal();
        } else if (picked == 1) {
            quick_add_open_ = !quick_add_open_;
            request_repaint();
            if (quick_add_open_) SetFocus(edit_qa_path_);
        } else if (picked == 3) {
            auto dir = pick_folder_dialog(L"\u9009\u62e9\u7a0b\u5e8f\u76ee\u5f55");
            if (!dir.empty()) {
                std::string nm = resolve_app_display_name(dir);
                action_add_whitelist_entries(json::array({{{"name", nm}, {"path", dir}}}), u8"已添加 " + nm);
            }
        } else if (picked == 4) {
            auto exe = pick_file_dialog(L"\u9009\u62e9 .exe", L"\u53ef\u6267\u884c\u6587\u4ef6 (*.exe)\0*.exe\0");
            if (!exe.empty()) {
                std::string nm = resolve_app_display_name(exe);
                action_add_whitelist_entries(json::array({{{"name", nm}, {"path", exe}}}), u8"已添加 " + nm);
            }
        } else if (picked == 6) {
            std::set<std::string> known;
            for (const auto& item : whitelist_) known.insert(lower_copy(item.value("path", std::string{})));
            auto running = scan_grouped_running_apps();
            json entries = json::array();
            for (const auto& [label, exe] : AI_PRESET) {
                std::string target = resolve_ai_preset_target(label, exe, running);
                if (!known.count(lower_copy(target))) entries.push_back({{"name", label}, {"path", target}});
            }
            if (entries.empty()) show_toast(u8"AI 预设中的应用已在白名单中");
            else action_add_whitelist_entries(entries, u8"已导入 " + std::to_string(entries.size()) + u8" 个 AI 应用");
        }
    });
    y += 52.0f;

    // Inline Quick-Add Bar
    if (quick_add_open_) {
        D2D1_RECT_F qr = D2D1::RectF(x0, y, x0 + w, y + 62.0f);
        draw_round_rect(qr, 10.0f, colors::Surface, colors::BrandBorder, 1.0f);
        D2D1_RECT_F nbox = D2D1::RectF(x0 + 14, y + 11, x0 + 200, y + 51);
        D2D1_RECT_F pbox = D2D1::RectF(x0 + 210, y + 11, x0 + w - 104, y + 51);
        draw_round_rect(nbox, layout::ControlRadius, colors::Surface, colors::BorderStrong, 1.0f);
        draw_round_rect(pbox, layout::ControlRadius, colors::Surface, colors::BorderStrong, 1.0f);
        place_edit(edit_qa_name_, D2D1::RectF(nbox.left + 8, nbox.top + 9, nbox.right - 8, nbox.bottom - 7));
        place_edit(edit_qa_path_, D2D1::RectF(pbox.left + 8, pbox.top + 9, pbox.right - 8, pbox.bottom - 7));
        draw_icon_button(D2D1::RectF(x0 + w - 94, y + 11, x0 + w - 56, y + 51), "qa_ok", "check",
                         u8"确认添加", true, false, true, [this]() {
            std::string path = get_edit_text(edit_qa_path_);
            if (path.empty()) { show_toast(u8"请输入应用路径或进程名"); return; }
            std::string name = get_edit_text(edit_qa_name_);
            if (name.empty()) name = resolve_app_display_name(path);
            set_edit_text(edit_qa_name_, "");
            set_edit_text(edit_qa_path_, "");
            quick_add_open_ = false;
            action_add_whitelist_entries(json::array({{{"name", name}, {"path", path}}}), u8"已添加 " + name);
        });
        draw_icon_button(D2D1::RectF(x0 + w - 48, y + 11, x0 + w - 10, y + 51), "qa_cancel", "close",
                         u8"收起", false, false, true, [this]() { quick_add_open_ = false; request_repaint(); });
        y += 74.0f;
    }

    if (whitelist_.empty()) {
        draw_round_rect(D2D1::RectF(x0, y, x0 + w, y + 76), layout::CardRadius, colors::Surface, colors::Border, 1.0f);
        draw_text(u8"暂无白名单应用。点击右上角「+」选择程序或导入预设。",
                  D2D1::RectF(x0 + 20, y, x0 + w - 20, y + 76), 14.5f, colors::TextMuted, false,
                  DWRITE_TEXT_ALIGNMENT_CENTER);
        content_h_[3] = y + 110.0f + scroll_y_[3];
        return;
    }

    auto profile_name = [&](const std::string& pid) -> std::string {
        for (const auto& p : profiles_)
            if (p.value("id", std::string{}) == pid) return p.value("name", pid);
        return u8"未找到配置";
    };

    for (const auto& item : whitelist_) {
        std::string id = item.value("id", std::string{});
        std::string name = item.value("name", std::string{});
        std::string path = item.value("path", std::string{});
        bool enabled = item.value("enabled", true);
        auto route = item.value("route", json::object());
        bool custom = route.value("custom", false);
        auto protos = item.value("protocols", std::vector<std::string>{"TCP", "UDP"});
        bool tcp_only = (protos.size() == 1 && protos[0] == "TCP");
        bool expanded = (expanded_whitelist_id_ == id);

        float head_h = 68.0f;
        float drawer_h = expanded ? (drawer_custom_route_ ? 176.0f : 146.0f) : 0.0f;
        float card_h = head_h + drawer_h;

        if (y + card_h >= area.top && y <= area.bottom) {
            std::string cid = "wl_card_" + id;
            bool hov = is_hovered(cid);
            draw_round_rect(D2D1::RectF(x0, y, x0 + w, y + card_h), layout::CardRadius,
                            hov ? colors::SurfaceHover : colors::Surface,
                            hov ? colors::BorderStrong : colors::Border, 1.0f);

            // Header clickable area
            D2D1_RECT_F hdr = D2D1::RectF(x0, y, x0 + w - 104, y + head_h);
            add_hit(hdr, cid, u8"点击展开或收起协议与路由配置", [this, id, tcp_only, custom, route]() {
                if (expanded_whitelist_id_ == id) {
                    expanded_whitelist_id_.clear();
                } else {
                    expanded_whitelist_id_ = id;
                    drawer_tcp_only_ = tcp_only;
                    drawer_custom_route_ = custom;
                    drawer_profile_id_ = route.value("profile_id", settings_.value("active_profile_id", std::string{}));
                    drawer_mode_ = route.value("mode", std::string("rule"));
                    drawer_node_ = route.value("node", std::string{});
                }
                request_repaint();
            });

            // App icon
            draw_app_icon(path, name, D2D1::RectF(x0 + 16, y + 15, x0 + 54, y + 53));

            // Right controls: Switch + Delete + Static Route Badge + optional TCP badge
            float rx = x0 + w - 16.0f;
            D2D1_RECT_F swr = D2D1::RectF(rx - 46, y + 22, rx, y + 46);
            draw_switch(swr, enabled);
            add_hit(swr, "wl_sw_" + id, enabled ? u8"禁用" : u8"启用",
                    [this, id, enabled]() { action_update_whitelist(id, {{"enabled", !enabled}}); });
            rx -= 56.0f;

            D2D1_RECT_F delr = D2D1::RectF(rx - 30, y + 19, rx, y + 49);
            std::string del_id = "wl_del_" + id;
            if (is_hovered(del_id)) draw_round_rect(delr, 7.0f, colors::RedBadge);
            draw_icon("close", D2D1::RectF(delr.left + 7, delr.top + 7, delr.right - 7, delr.bottom - 7),
                      is_hovered(del_id) ? colors::RedHover : colors::TextMuted);
            add_hit(delr, del_id, u8"从白名单移除", [this, id]() { action_delete_whitelist(id); });
            rx -= 38.0f;

            // Static route status badge (no downward chevron, per user request!)
            std::string rsummary = u8"跟随主配置";
            if (custom) {
                rsummary = u8"独立 · " + profile_name(route.value("profile_id", std::string{}))
                         + " / " + mode_cn(route.value("mode", std::string("rule")));
                std::string nd = route.value("node", std::string{});
                if (!nd.empty() && route.value("mode", std::string("rule")) != "direct") rsummary += " / " + nd;
            }
            float rbw = std::min(270.0f, measure_text_width(rsummary, 12.5f, true) + 20.0f);
            float tmp = 0;
            draw_badge(rsummary, rx - rbw, y + 21, 26,
                       custom ? colors::BrandSoft : colors::TrackBg,
                       custom ? colors::Brand : colors::TextSecondary, tmp, 12.5f, 7.0f, 270.0f);
            rx -= (rbw + 8.0f);

            if (tcp_only) {
                float tbw = measure_text_width(u8"仅 TCP", 12.0f, true) + 16.0f;
                draw_badge(u8"仅 TCP", rx - tbw, y + 21, 26,
                           colors::AmberSoft, colors::AmberDark, tmp, 12.0f, 7.0f);
                rx -= (tbw + 8.0f);
            }

            // Title & path
            draw_text(name.empty() ? path : name, D2D1::RectF(x0 + 66, y + 13, rx - 8, y + 37),
                      16.0f, enabled ? colors::TextPrimary : colors::TextMuted, true);
            draw_text(path, D2D1::RectF(x0 + 66, y + 37, rx - 8, y + 57),
                      13.0f, enabled ? colors::TextMuted : colors::TextSubtle);

            // Inline Expandable Drawer
            if (expanded) {
                float dy = y + head_h;
                draw_round_rect(D2D1::RectF(x0 + 1, dy, x0 + w - 1, y + card_h - 1), 10.0f, colors::SurfaceSubtle);
                rt_->DrawLine(D2D1::Point2F(x0 + 1, dy), D2D1::Point2F(x0 + w - 1, dy), brush(colors::Border), 1.0f);

                // Row 1: Protocol toggle
                float py = dy + 14.0f;
                draw_text(u8"接管协议", D2D1::RectF(x0 + 18, py, x0 + 88, py + 30), 13.5f, colors::TextMuted);
                draw_pill_button(D2D1::RectF(x0 + 94, py, x0 + 298, py + 30), "dr_p_all",
                                 u8"全流量（TCP+UDP · 类TUN）", !drawer_tcp_only_,
                                 [this]() { drawer_tcp_only_ = false; request_repaint(); });
                draw_pill_button(D2D1::RectF(x0 + 308, py, x0 + 476, py + 30), "dr_p_tcp",
                                 u8"仅 TCP（类常规代理）", drawer_tcp_only_,
                                 [this]() { drawer_tcp_only_ = true; request_repaint(); });
                if (drawer_tcp_only_) {
                    draw_text(u8"放行 UDP/QUIC，推荐浏览器使用",
                              D2D1::RectF(x0 + 488, py, x0 + w - 18, py + 30), 12.5f, colors::TextMuted);
                }

                // Row 2: Route mode
                float r2y = py + 40.0f;
                draw_text(u8"代理路由", D2D1::RectF(x0 + 18, r2y, x0 + 88, r2y + 30), 13.5f, colors::TextMuted);
                draw_pill_button(D2D1::RectF(x0 + 94, r2y, x0 + 196, r2y + 30), "dr_r_follow",
                                 u8"跟随主配置", !drawer_custom_route_,
                                 [this]() { drawer_custom_route_ = false; request_repaint(); });
                draw_pill_button(D2D1::RectF(x0 + 206, r2y, x0 + 300, r2y + 30), "dr_r_custom",
                                 u8"独立路由", drawer_custom_route_,
                                 [this]() { drawer_custom_route_ = true; request_repaint(); });

                // Row 3: Dropdowns or note + Save/Collapse buttons
                float r3y = r2y + 40.0f;
                if (drawer_custom_route_) {
                    float dd_w = std::min(220.0f, (w - 280.0f) * 0.45f);
                    D2D1_RECT_F pdd = D2D1::RectF(x0 + 18, r3y, x0 + 18 + dd_w, r3y + 36);
                    draw_dropdown_box(pdd, "dr_prof", profile_name(drawer_profile_id_), u8"选择独立订阅",
                                      [this, pdd]() {
                        std::vector<std::string> names, ids;
                        int cur = -1;
                        for (size_t i = 0; i < profiles_.size(); ++i) {
                            std::string pid = profiles_[i].value("id", std::string{});
                            names.push_back(profiles_[i].value("name", pid));
                            ids.push_back(pid);
                            if (pid == drawer_profile_id_) cur = static_cast<int>(i);
                        }
                        if (names.empty()) return;
                        int k = show_popup_menu(pdd.left, pdd.bottom + 4, names, cur);
                        if (k >= 0) { drawer_profile_id_ = ids[k]; drawer_node_.clear(); request_repaint(); }
                    });

                    D2D1_RECT_F mdd = D2D1::RectF(pdd.right + 10, r3y, pdd.right + 114, r3y + 36);
                    draw_dropdown_box(mdd, "dr_mode", mode_cn(drawer_mode_), u8"选择代理模式", [this, mdd]() {
                        std::vector<std::string> labels = {u8"规则", u8"全局", u8"直连"};
                        std::vector<std::string> keys = {"rule", "global", "direct"};
                        int cur = (drawer_mode_ == "global") ? 1 : (drawer_mode_ == "direct") ? 2 : 0;
                        int k = show_popup_menu(mdd.left, mdd.bottom + 4, labels, cur);
                        if (k >= 0) { drawer_mode_ = keys[k]; request_repaint(); }
                    });

                    if (drawer_mode_ != "direct") {
                        D2D1_RECT_F ndd = D2D1::RectF(mdd.right + 10, r3y, x0 + w - 64, r3y + 36);
                        draw_dropdown_box(ndd, "dr_node",
                                          drawer_node_.empty() ? u8"默认节点 / 策略组" : drawer_node_,
                                          u8"选择目标节点或策略组", [this, ndd]() {
                            std::vector<std::string> labels = {u8"默认节点 / 策略组"};
                            std::vector<std::string> vals = {""};
                            std::set<std::string> seen;
                            for (const auto& p : profiles_) {
                                if (p.value("id", std::string{}) == drawer_profile_id_) {
                                    for (const auto& g : p.value("proxy_groups", std::vector<std::string>{}))
                                        if (g != "GLOBAL" && seen.insert(g).second) { labels.push_back(g); vals.push_back(g); }
                                    for (const auto& n : p.value("nodes", std::vector<std::string>{}))
                                        if (n != "GLOBAL" && seen.insert(n).second) { labels.push_back(n); vals.push_back(n); }
                                }
                            }
                            int cur = 0;
                            for (size_t i = 0; i < vals.size(); ++i) if (vals[i] == drawer_node_) cur = static_cast<int>(i);
                            int k = show_popup_menu(ndd.left, ndd.bottom + 4, labels, cur);
                            if (k >= 0) { drawer_node_ = vals[k]; request_repaint(); }
                        });
                    }
                } else {
                    draw_text(u8"此应用将自动跟随当前主订阅、代理模式与节点选择。",
                              D2D1::RectF(x0 + 18, r3y, x0 + w - 64, r3y + 36), 13.0f, colors::TextMuted);
                }

                // Save icon button (clicking the card header collapses the drawer)
                bool can_save = !drawer_custom_route_ || !drawer_profile_id_.empty();
                draw_icon_button(D2D1::RectF(x0 + w - 50, r3y, x0 + w - 12, r3y + 36), "dr_save",
                                 "check", u8"保存路由与协议", true, false, can_save, [this, id]() {
                    json route_payload = drawer_custom_route_
                        ? json{{"custom", true}, {"profile_id", drawer_profile_id_},
                               {"mode", drawer_mode_}, {"node", drawer_mode_ == "direct" ? "" : drawer_node_}}
                        : json{{"custom", false}, {"profile_id", ""}, {"mode", "rule"}, {"node", ""}};
                    json protos_payload = drawer_tcp_only_ ? json::array({"TCP"}) : json::array({"TCP", "UDP"});
                    expanded_whitelist_id_.clear();
                    action_update_whitelist(id, {{"route", route_payload}, {"protocols", protos_payload}});
                });
            }
        }
        y += card_h + 10.0f;
    }

    content_h_[3] = y + scroll_y_[3] + 32.0f;
}

// =========================================================================
// Page 4: Rules (Virtualized 10,000+ rows at 60fps!)
// =========================================================================

void ClearRouteWindow::rebuild_filtered_rules() {
    filtered_rules_.clear();
    std::string q = lower_copy(get_edit_text(edit_rule_search_));
    if (rule_filter_source_ != "subscription") {
        for (const auto& r : custom_rules_) {
            std::string src = r.value("source", std::string("custom"));
            if (rule_filter_source_ == "custom" && src != "custom") continue;
            if (rule_filter_source_ == "mcp" && src != "mcp") continue;
            DisplayRule dr{
                r.value("id", std::string{}),
                src,
                r.value("type", std::string{}),
                r.value("value", std::string{}),
                r.value("target", std::string{})
            };
            if (q.empty() || contains_ci(dr.type + " " + dr.value + " " + dr.target, q))
                filtered_rules_.push_back(std::move(dr));
        }
    }
    if (rule_filter_source_ == "all" || rule_filter_source_ == "subscription") {
        for (const auto& r : subscription_rules_) {
            if (q.empty() || contains_ci(r.type + " " + r.value + " " + r.target, q))
                filtered_rules_.push_back({"", "subscription", r.type, r.value, r.target});
        }
    }
    rules_filter_dirty_ = false;
}

void ClearRouteWindow::draw_rules(const D2D1_RECT_F& area) {
    float x0 = area.left + layout::PagePadX;
    float w = (area.right - area.left) - layout::PagePadX * 2.0f;
    float y = layout::PagePadY;

    draw_text(u8"分流规则", D2D1::RectF(x0, y, x0 + 200, y + 32), 23.0f, colors::TextPrimary, true);
    y += 44.0f;

    // Builder card
    draw_round_rect(D2D1::RectF(x0, y, x0 + w, y + 64), layout::CardRadius, colors::Surface, colors::Border, 1.0f);
    D2D1_RECT_F tdd = D2D1::RectF(x0 + 14, y + 12, x0 + 174, y + 52);
    draw_dropdown_box(tdd, "rule_type_dd", rule_type_, u8"规则类型", [this, tdd]() {
        int cur = 0;
        for (size_t i = 0; i < RULE_TYPES.size(); ++i) if (RULE_TYPES[i] == rule_type_) cur = static_cast<int>(i);
        int k = show_popup_menu(tdd.left, tdd.bottom + 4, RULE_TYPES, cur);
        if (k >= 0) { rule_type_ = RULE_TYPES[k]; request_repaint(); }
    });

    D2D1_RECT_F add_r = D2D1::RectF(x0 + w - 56, y + 12, x0 + w - 14, y + 52);
    draw_icon_button(add_r, "rule_add", "plus", u8"置顶添加规则", true, false, true,
                     [this]() { action_add_custom_rule(); });

    D2D1_RECT_F tgdd = D2D1::RectF(add_r.left - 166, y + 12, add_r.left - 10, y + 52);
    draw_dropdown_box(tgdd, "rule_target_dd", rule_target_, u8"目标出站", [this, tgdd]() {
        std::vector<std::string> targets = {"DIRECT", "REJECT", "REJECT-DROP", "PASS"};
        std::set<std::string> seen(targets.begin(), targets.end());
        std::string aid = settings_.value("active_profile_id", std::string{});
        for (const auto& p : profiles_) {
            if (p.value("id", std::string{}) == aid) {
                for (const auto& g : p.value("proxy_groups", std::vector<std::string>{}))
                    if (seen.insert(g).second) targets.push_back(g);
                for (const auto& n : p.value("nodes", std::vector<std::string>{}))
                    if (seen.insert(n).second) targets.push_back(n);
            }
        }
        int cur = 0;
        for (size_t i = 0; i < targets.size(); ++i) if (targets[i] == rule_target_) cur = static_cast<int>(i);
        int k = show_popup_menu(tgdd.left, tgdd.bottom + 4, targets, cur);
        if (k >= 0) { rule_target_ = targets[k]; request_repaint(); }
    });

    D2D1_RECT_F vbox = D2D1::RectF(tdd.right + 10, y + 12, tgdd.left - 10, y + 52);
    draw_round_rect(vbox, layout::ControlRadius, rule_type_ == "MATCH" ? colors::SurfaceSubtle : colors::Surface,
                    colors::BorderStrong, 1.0f);
    if (rule_type_ != "MATCH") {
        place_edit(edit_rule_value_, D2D1::RectF(vbox.left + 8, vbox.top + 9, vbox.right - 8, vbox.bottom - 7));
    }
    y += 78.0f;

    // Filter pills + search
    float px = x0;
    for (auto [label, key] : std::vector<std::pair<const char*, const char*>>{
             {u8"全部", "all"}, {u8"自定义覆写", "custom"}, {u8"MCP 添加", "mcp"}, {u8"订阅自带", "subscription"}}) {
        float pw = measure_text_width(label, 13.5f, true) + 28.0f;
        std::string k = key;
        draw_pill_button(D2D1::RectF(px, y + 4, px + pw, y + 34), "rf_" + k, label,
                         rule_filter_source_ == k, [this, k]() {
            rule_filter_source_ = k;
            rules_filter_dirty_ = true;
            rebuild_filtered_rules();
            scroll_y_[4] = 0;
            request_repaint();
        });
        px += pw + 8.0f;
    }

    D2D1_RECT_F sbox = D2D1::RectF(x0 + w - 240, y, x0 + w, y + 38);
    draw_round_rect(sbox, layout::ControlRadius, colors::Surface, colors::BorderStrong, 1.0f);
    place_edit(edit_rule_search_, D2D1::RectF(sbox.left + 10, sbox.top + 8, sbox.right - 10, sbox.bottom - 6));
    y += 50.0f;

    // Virtualized Table Card
    float foot_h = 30.0f;
    float tbl_h = std::max(120.0f, area.bottom - y - foot_h - 14.0f);
    D2D1_RECT_F tr = D2D1::RectF(x0, y, x0 + w, y + tbl_h);
    draw_round_rect(tr, layout::CardRadius, colors::Surface, colors::Border, 1.0f);

    // Column layout
    float c0 = 112.0f, c1 = 152.0f, c3 = 196.0f, c4 = 62.0f;
    float c2 = std::max(120.0f, w - c0 - c1 - c3 - c4);
    float hdr_h = 40.0f;
    draw_round_rect(D2D1::RectF(x0 + 1, y + 1, x0 + w - 1, y + hdr_h), 11.0f, colors::SurfaceSubtle);
    rt_->DrawLine(D2D1::Point2F(x0 + 1, y + hdr_h), D2D1::Point2F(x0 + w - 1, y + hdr_h), brush(colors::Border), 1.0f);

    float xs[5] = {x0, x0 + c0, x0 + c0 + c1, x0 + c0 + c1 + c2, x0 + c0 + c1 + c2 + c3};
    float ws[5] = {c0, c1, c2, c3, c4};
    static const char* hdrs[5] = {u8"来源", u8"规则类型", u8"匹配值", u8"目标", u8"操作"};
    for (int i = 0; i < 5; ++i) {
        draw_text(hdrs[i], D2D1::RectF(xs[i] + 12, y, xs[i] + ws[i] - 8, y + hdr_h),
                  13.5f, colors::TextMuted, true,
                  i == 4 ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    // Virtualized body clip
    D2D1_RECT_F body = D2D1::RectF(x0 + 1, y + hdr_h + 1, x0 + w - 1, y + tbl_h - 1);
    rt_->PushAxisAlignedClip(body, D2D1_ANTIALIAS_MODE_ALIASED);

    float row_h = 46.0f;
    size_t total = filtered_rules_.size();
    float body_h = std::max(1.0f, body.bottom - body.top);
    content_h_[4] = total * row_h + (win_h_ - body_h) + 20.0f;
    float max_rule_scroll = std::max(0.0f, total * row_h - body_h);
    if (scroll_y_[4] > max_rule_scroll) scroll_y_[4] = max_rule_scroll;

    auto clip_rect = [&](const D2D1_RECT_F& r) -> D2D1_RECT_F {
        return D2D1::RectF(std::max(r.left, body.left), std::max(r.top, body.top),
                           std::min(r.right, body.right), std::min(r.bottom, body.bottom));
    };

    size_t first = static_cast<size_t>(std::max(0.0f, scroll_y_[4] / row_h));
    size_t visible = static_cast<size_t>(body_h / row_h) + 2;
    size_t last = std::min(total, first + visible);

    for (size_t i = first; i < last; ++i) {
        const auto& r = filtered_rules_[i];
        float ry = body.top + i * row_h - scroll_y_[4];
        rt_->DrawLine(D2D1::Point2F(body.left, ry + row_h), D2D1::Point2F(body.right, ry + row_h),
                      brush(colors::Divider), 1.0f);

        // Col 0: Source badge
        uint32_t sbg = (r.source == "mcp") ? colors::PurpleSoft
                     : (r.source == "subscription") ? colors::TrackBg : colors::BrandSoft;
        uint32_t sfg = (r.source == "mcp") ? colors::Purple
                     : (r.source == "subscription") ? colors::TextSecondary : colors::Brand;
        std::string sname = (r.source == "mcp") ? "MCP"
                          : (r.source == "subscription") ? u8"订阅自带" : u8"自定义覆写";
        float tmp = 0;
        draw_badge(sname, xs[0] + 10, ry + 11, 24, sbg, sfg, tmp, 12.0f, 6.0f, c0 - 18);

        // Col 1 & 2
        draw_text(r.type, D2D1::RectF(xs[1] + 10, ry, xs[1] + c1 - 8, ry + row_h), 14.0f, colors::TextPrimary, true);
        draw_text(r.value, D2D1::RectF(xs[2] + 10, ry, xs[2] + c2 - 10, ry + row_h), 14.5f, colors::TextBody);

        // Col 3: Target badge (elided cleanly!)
        uint32_t tbg = (r.target == "DIRECT") ? colors::GreenBadge
                     : (r.target.rfind("REJECT", 0) == 0) ? colors::RedBadge : colors::BrandSoft;
        uint32_t tfg = (r.target == "DIRECT") ? colors::GreenDark
                     : (r.target.rfind("REJECT", 0) == 0) ? colors::RedHover : colors::Brand;
        draw_badge(r.target, xs[3] + 10, ry + 11, 24, tbg, tfg, tmp, 12.5f, 6.0f, c3 - 18);

        // Col 4: Action icon (hit rect intersected with clip)
        D2D1_RECT_F ab = D2D1::RectF(xs[4] + (c4 - 32) * 0.5f, ry + 7, xs[4] + (c4 + 32) * 0.5f, ry + 39);
        D2D1_RECT_F ab_hit = clip_rect(ab);
        std::string aid = "ra_" + std::to_string(i);
        bool hov = is_hovered(aid);
        if (r.source == "subscription") {
            if (hov) draw_round_rect(ab, 7.0f, colors::BrandSoft);
            draw_icon("edit", D2D1::RectF(ab.left + 8, ab.top + 8, ab.right - 8, ab.bottom - 8), colors::Brand);
            if (ab_hit.right > ab_hit.left && ab_hit.bottom > ab_hit.top) {
                add_hit(ab_hit, aid, u8"覆写此规则", [this, r]() {
                    rule_type_ = r.type;
                    rule_target_ = r.target;
                    set_edit_text(edit_rule_value_, r.value);
                    SetFocus(edit_rule_value_);
                    request_repaint();
                });
            }
        } else {
            if (hov) draw_round_rect(ab, 7.0f, colors::RedBadge);
            draw_icon("trash", D2D1::RectF(ab.left + 8, ab.top + 8, ab.right - 8, ab.bottom - 8),
                      hov ? colors::RedHover : colors::TextMuted);
            if (ab_hit.right > ab_hit.left && ab_hit.bottom > ab_hit.top) {
                std::string rid = r.id;
                add_hit(ab_hit, aid, u8"删除此规则", [this, rid]() { action_delete_custom_rule(rid); });
            }
        }
    }

    rt_->PopAxisAlignedClip();

    draw_text(u8"共 " + std::to_string(total) + u8" 条规则",
              D2D1::RectF(x0 + 4, y + tbl_h + 6, x0 + w, y + tbl_h + 30), 13.0f, colors::TextMuted);
}

// =========================================================================
// Page 5: Connections (CFW-Style Virtualized 2-Line Cards + Process Filter)
// =========================================================================

void ClearRouteWindow::draw_connections(const D2D1_RECT_F& area) {
    float x0 = area.left + layout::PagePadX;
    float w = (area.right - area.left) - layout::PagePadX * 2.0f;
    float y = layout::PagePadY;

    // Row 1: Heading + Search + Prominent Top Totals
    draw_text(u8"连接", D2D1::RectF(x0, y, x0 + 70, y + 40), 23.0f, colors::TextPrimary, true);

    std::string tot_str = u8"总共: ↑ " + format_bytes(static_cast<double>(up_total_))
                        + u8"  ↓ " + format_bytes(static_cast<double>(down_total_));
    std::string rate_str = u8"实时: ↑ " + format_bytes(static_cast<double>(up_speed_))
                         + u8"/s  ↓ " + format_bytes(static_cast<double>(down_speed_)) + "/s";
    float sum_w = std::max(measure_text_width(tot_str, 18.5f, true),
                           measure_text_width(rate_str, 13.0f, true)) + 16.0f;
    draw_text(tot_str, D2D1::RectF(x0 + w - sum_w, y - 2, x0 + w, y + 24),
              18.5f, colors::TextPrimary, true, DWRITE_TEXT_ALIGNMENT_TRAILING);
    draw_text(rate_str, D2D1::RectF(x0 + w - sum_w, y + 23, x0 + w, y + 43),
              13.0f, (up_speed_ > 0 || down_speed_ > 0) ? colors::Brand : colors::TextMuted,
              true, DWRITE_TEXT_ALIGNMENT_TRAILING);

    D2D1_RECT_F sbox = D2D1::RectF(x0 + 68, y + 2, x0 + w - sum_w - 16, y + 40);
    draw_round_rect(sbox, layout::ControlRadius, colors::Surface, colors::BorderStrong, 1.0f);
    place_edit(edit_conn_search_, D2D1::RectF(sbox.left + 10, sbox.top + 8, sbox.right - 10, sbox.bottom - 6));
    y += 52.0f;

    // Collect process counts
    auto get_proc = [](const json& meta) -> std::pair<std::string, std::string> {
        std::string rp = meta.value("resolvedProcess", std::string{});
        std::string rpath = meta.value("resolvedProcessPath", std::string{});
        std::string rawp = meta.value("process", std::string{});
        std::string rawpath = meta.value("processPath", std::string{});
        std::string p = !rp.empty() ? rp : rawp;
        return {p.empty() ? u8"—" : p, !rpath.empty() ? rpath : rawpath};
    };

    std::map<std::string, int> proc_counts;
    for (const auto& c : connections_) {
        auto [p, _] = get_proc(c.value("metadata", json::object()));
        proc_counts[p == u8"—" ? "__unknown__" : p]++;
    }
    if (!conn_process_filter_.empty() && !proc_counts.count(conn_process_filter_))
        conn_process_filter_.clear();

    // Row 2: 6 Sort Buttons + Process Filter Dropdown + Pause/Close All
    float tx = x0;
    struct SortDef { const char* key; const char* icon; const char* tip; };
    static const SortDef sorts[6] = {
        {"upload_speed", "sort_up_speed", u8"按实时上传速度排序"},
        {"download_speed", "sort_down_speed", u8"按实时下载速度排序"},
        {"upload_total", "sort_up_total", u8"按上传总量排序"},
        {"download_total", "sort_down_total", u8"按下载总量排序"},
        {"time", "clock", u8"按连接时长排序"},
        {"host", "monitor", u8"默认 / 按主机排序"},
    };
    for (const auto& s : sorts) {
        D2D1_RECT_F sr = D2D1::RectF(tx, y, tx + 52, y + 34);
        std::string id = std::string("csort_") + s.key;
        bool active = (conn_sort_key_ == s.key);
        uint32_t bg = active ? colors::Brand : (is_hovered(id) ? colors::SortHover : colors::SortInactive);
        draw_round_rect(sr, 7.0f, bg);
        draw_icon(s.icon, D2D1::RectF(sr.left + 17, sr.top + 8, sr.right - 17, sr.bottom - 8), 0xFFFFFF);
        std::string k = s.key;
        add_hit(sr, id, s.tip, [this, k]() { conn_sort_key_ = k; request_repaint(); });
        tx += 58.0f;
    }

    // Process filter dropdown
    std::string pf_label = conn_process_filter_.empty()
        ? (u8"全部进程 (" + std::to_string(connections_.size()) + ")")
        : ((conn_process_filter_ == "__unknown__" ? u8"未识别进程" : conn_process_filter_)
           + " (" + std::to_string(proc_counts[conn_process_filter_]) + ")");
    D2D1_RECT_F pdd = D2D1::RectF(tx + 6, y, tx + 196, y + 34);
    draw_dropdown_box(pdd, "conn_proc_dd", pf_label, u8"按分流进程筛选", [this, pdd, proc_counts]() {
        std::vector<std::string> labels = {u8"全部进程 (" + std::to_string(connections_.size()) + ")"};
        std::vector<std::string> vals = {""};
        std::vector<std::pair<int, std::string>> named;
        for (const auto& kv : proc_counts) if (kv.first != "__unknown__") named.push_back({-kv.second, kv.first});
        std::sort(named.begin(), named.end());
        for (const auto& p : named) {
            labels.push_back(p.second + " (" + std::to_string(-p.first) + ")");
            vals.push_back(p.second);
        }
        auto unk = proc_counts.find("__unknown__");
        if (unk != proc_counts.end()) {
            labels.push_back(u8"未识别进程 (" + std::to_string(unk->second) + ")");
            vals.push_back("__unknown__");
        }
        int cur = 0;
        for (size_t i = 0; i < vals.size(); ++i) if (vals[i] == conn_process_filter_) cur = static_cast<int>(i);
        int k = show_popup_menu(pdd.left, pdd.bottom + 4, labels, cur);
        if (k >= 0) { conn_process_filter_ = vals[k]; scroll_y_[5] = 0; request_repaint(); }
    });

    // Right: Close All + Pause/Resume
    float rx = x0 + w;
    std::string cnt = " " + std::to_string(connections_.size());
    float close_w = std::max(58.0f, 36.0f + measure_text_width(cnt, 13.5f, true));
    D2D1_RECT_F car = D2D1::RectF(rx - close_w, y, rx, y + 34);
    bool has_conns = !connections_.empty();
    draw_round_rect(car, 7.0f, !has_conns ? 0xFCA5A5 : (is_hovered("c_close_all") ? colors::RedHover : colors::Red));
    draw_icon("trash", D2D1::RectF(car.left + 10, car.top + 9, car.left + 26, car.bottom - 9), 0xFFFFFF);
    draw_text(cnt, D2D1::RectF(car.left + 26, car.top, car.right - 8, car.bottom), 13.5f, 0xFFFFFF, true);
    if (has_conns) add_hit(car, "c_close_all", u8"全部关闭活动连接", [this]() { action_close_all_connections(); });
    rx -= (close_w + 8.0f);

    D2D1_RECT_F pr = D2D1::RectF(rx - 42, y, rx, y + 34);
    draw_icon_button(pr, "c_pause", conn_paused_ ? "play" : "pause",
                     conn_paused_ ? u8"继续刷新" : u8"暂停刷新",
                     conn_paused_, !conn_paused_, true, [this]() {
        conn_paused_ = !conn_paused_;
        if (!conn_paused_ && !conn_pending_rows_.empty()) {
            connections_ = std::move(conn_pending_rows_);
            conn_pending_rows_ = json::array();
        }
        request_repaint();
    });
    y += 46.0f;

    // Filter & sort visible connections
    std::string q = lower_copy(get_edit_text(edit_conn_search_));
    struct RowView {
        const json* conn;
        std::string host, target, dest_ip, proto, inbound, outbound, chain_text, rule, proc, proc_path, age;
        double up_rate, down_rate;
        std::uint64_t up, down;
        std::int64_t start_epoch;
        int cport;
        std::string cid;
    };
    std::vector<RowView> rows;
    rows.reserve(connections_.size());
    for (const auto& c : connections_) {
        auto meta = c.value("metadata", json::object());
        auto [proc, ppath] = get_proc(meta);
        std::string pkey = (proc == u8"—") ? "__unknown__" : proc;
        if (!conn_process_filter_.empty() && pkey != conn_process_filter_) continue;

        std::string dip = meta.value("destinationIP", std::string{});
        std::string h = meta.value("host", std::string{});
        if (h.empty()) h = meta.value("sniffHost", std::string{});
        if (h.empty()) h = dip.empty() ? std::string(u8"—") : dip;
        std::string dport = meta.value("destinationPort", std::string{});
        std::string target = dport.empty() ? h : (h + ":" + dport);
        std::string proto = meta.value("network", std::string("TCP"));
        for (char& ch : proto) if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        std::string inbound = meta.value("type", std::string{});
        std::string rule = c.value("rule", std::string{});
        std::string outbound, chain_text;
        auto chains = c.value("chains", std::vector<std::string>{});
        if (!chains.empty()) outbound = chains[0];
        for (size_t i = 0; i < chains.size(); ++i) {
            if (i) chain_text += " / ";
            chain_text += chains[i];
        }
        if (!q.empty() && !contains_ci(proc + " " + ppath + " " + target + " " + dip + " " + rule + " " + chain_text + " " + proto + " " + inbound, q))
            continue;

        int cport = c.value("controller_port", 0);
        std::string cid = c.value("id", std::string{});
        ConnRate rt_val{};
        auto rit = conn_rates_.find({cport, cid});
        if (rit != conn_rates_.end()) rt_val = rit->second;
        std::string start = c.value("start", std::string{});
        rows.push_back({&c, h, target, dip, proto, inbound, outbound, chain_text, rule, proc, ppath,
                        format_relative_age(start), rt_val.up, rt_val.down,
                        c.value("upload", std::uint64_t{0}), c.value("download", std::uint64_t{0}),
                        parse_iso_epoch(start), cport, cid});
    }

    std::sort(rows.begin(), rows.end(), [&](const RowView& a, const RowView& b) {
        if (conn_sort_key_ == "upload_speed") return std::tie(a.up_rate, a.up) > std::tie(b.up_rate, b.up);
        if (conn_sort_key_ == "download_speed") return std::tie(a.down_rate, a.down) > std::tie(b.down_rate, b.down);
        if (conn_sort_key_ == "upload_total") return a.up > b.up;
        if (conn_sort_key_ == "download_total") return a.down > b.down;
        if (conn_sort_key_ == "time") {
            auto ae = a.start_epoch > 0 ? a.start_epoch : INT64_MAX;
            auto be = b.start_epoch > 0 ? b.start_epoch : INT64_MAX;
            return ae < be;
        }
        return lower_copy(a.host) < lower_copy(b.host);
    });

    // Virtualized List Card
    float list_h = std::max(120.0f, area.bottom - y - 18.0f);
    D2D1_RECT_F lr = D2D1::RectF(x0, y, x0 + w, y + list_h);
    draw_round_rect(lr, layout::CardRadius, colors::Surface, colors::Border, 1.0f);

    if (rows.empty()) {
        std::string empty = !engine_running_ ? u8"Mihomo 尚未运行"
                          : (!q.empty() || !conn_process_filter_.empty()) ? u8"没有匹配的连接" : u8"暂无活动连接";
        draw_text(empty, lr, 14.5f, colors::TextMuted, false, DWRITE_TEXT_ALIGNMENT_CENTER);
        content_h_[5] = 0;
        return;
    }

    D2D1_RECT_F clip = D2D1::RectF(lr.left + 1, lr.top + 1, lr.right - 1, lr.bottom - 1);
    rt_->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);

    float row_h = 66.0f;
    float clip_h = std::max(1.0f, clip.bottom - clip.top);
    content_h_[5] = rows.size() * row_h + (win_h_ - list_h) + 20.0f;
    float max_conn_scroll = std::max(0.0f, rows.size() * row_h - clip_h);
    if (scroll_y_[5] > max_conn_scroll) scroll_y_[5] = max_conn_scroll;

    auto clip_hit = [&](const D2D1_RECT_F& r) -> D2D1_RECT_F {
        return D2D1::RectF(std::max(r.left, clip.left), std::max(r.top, clip.top),
                           std::min(r.right, clip.right), std::min(r.bottom, clip.bottom));
    };

    size_t first = static_cast<size_t>(std::max(0.0f, scroll_y_[5] / row_h));
    size_t visible = static_cast<size_t>(list_h / row_h) + 2;
    size_t last = std::min(rows.size(), first + visible);

    for (size_t i = first; i < last; ++i) {
        const auto& rv = rows[i];
        float ry = clip.top + i * row_h - scroll_y_[5];
        D2D1_RECT_F rr = D2D1::RectF(clip.left, ry, clip.right, ry + row_h);
        if (mouse_y_ >= std::max(rr.top, clip.top) && mouse_y_ <= std::min(rr.bottom, clip.bottom)
            && mouse_x_ >= rr.left && mouse_x_ <= rr.right)
            rt_->FillRectangle(rr, brush(colors::SurfaceSubtle));
        rt_->DrawLine(D2D1::Point2F(rr.left, rr.bottom), D2D1::Point2F(rr.right, rr.bottom),
                      brush(colors::Divider), 1.0f);

        // Right: Close icon + Per-connection independent speeds & totals
        D2D1_RECT_F cbtn = D2D1::RectF(rr.right - 40, ry + 19, rr.right - 12, ry + 47);
        D2D1_RECT_F cbtn_hit = clip_hit(cbtn);
        std::string clid = "cc_" + std::to_string(i);
        if (is_hovered(clid)) draw_round_rect(cbtn, 14.0f, colors::RedBadge);
        draw_icon("ban", D2D1::RectF(cbtn.left + 6, cbtn.top + 6, cbtn.right - 6, cbtn.bottom - 6),
                  is_hovered(clid) ? colors::RedHover : colors::TextMuted);
        if (cbtn_hit.right > cbtn_hit.left && cbtn_hit.bottom > cbtn_hit.top) {
            int cp = rv.cport;
            std::string cid = rv.cid;
            add_hit(cbtn_hit, clid, u8"关闭此连接", [this, cp, cid]() { action_close_connection(cp, cid); });
        }

        bool active_speed = (rv.up_rate > 0.0 || rv.down_rate > 0.0);
        std::string sp = u8"↑ " + format_bytes(rv.up_rate) + u8"/s  ↓ " + format_bytes(rv.down_rate) + "/s";
        std::string tt = u8"↑ " + format_bytes(static_cast<double>(rv.up))
                       + u8"  ↓ " + format_bytes(static_cast<double>(rv.down));
        float tr_w = 210.0f;
        draw_text(sp, D2D1::RectF(cbtn.left - tr_w - 10, ry + 10, cbtn.left - 10, ry + 34),
                  13.5f, active_speed ? colors::Brand : colors::TextSubtle, true, DWRITE_TEXT_ALIGNMENT_TRAILING);
        draw_text(tt, D2D1::RectF(cbtn.left - tr_w - 10, ry + 36, cbtn.left - 10, ry + 56),
                  12.0f, colors::TextMuted, false, DWRITE_TEXT_ALIGNMENT_TRAILING);

        // Left Line 1: Target
        draw_text(rv.target, D2D1::RectF(rr.left + 16, ry + 8, cbtn.left - tr_w - 20, ry + 33),
                  15.0f, colors::TextPrimary, true);

        // Left Line 2: Colored tags
        float tx2 = rr.left + 16.0f;
        float ty2 = ry + 37.0f;
        float th = 21.0f;
        auto put_tag = [&](const std::string& label, uint32_t bg, const std::string& click_proc = "") {
            if (label.empty() || tx2 > cbtn.left - tr_w - 30) return;
            float tw = 0;
            draw_badge(label, tx2, ty2, th, bg, 0xFFFFFF, tw, 11.5f, 4.0f, 180.0f);
            if (!click_proc.empty()) {
                D2D1_RECT_F thit = clip_hit(D2D1::RectF(tx2, ty2, tx2 + tw, ty2 + th));
                if (thit.right > thit.left && thit.bottom > thit.top) {
                    add_hit(thit,
                            "ptag_" + std::to_string(i), u8"点击按进程筛选：" + label,
                            [this, click_proc]() {
                        conn_process_filter_ = (conn_process_filter_ == click_proc) ? "" : click_proc;
                        scroll_y_[5] = 0;
                        request_repaint();
                    });
                }
            }
            tx2 += tw + 6.0f;
        };

        put_tag(rv.proto, colors::Amber);
        if (!rv.inbound.empty()) put_tag(rv.inbound, colors::Olive);
        if (!rv.outbound.empty()) {
            uint32_t ob_bg = (rv.outbound == "DIRECT") ? 0x22A055
                           : (rv.outbound.rfind("REJECT", 0) == 0) ? colors::RedHover : colors::Teal;
            put_tag(rv.outbound, ob_bg);
        }
        if (rv.proc != u8"—") {
            bool is_f = (conn_process_filter_ == rv.proc);
            put_tag(rv.proc, is_f ? colors::Brand : colors::TextSecondary, rv.proc);
        }
        if (!rv.age.empty()) put_tag(rv.age, colors::SkyBlue);
    }

    rt_->PopAxisAlignedClip();
}

} // namespace cr::ui
