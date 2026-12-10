#include "d2d_window.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>

namespace cr::ui {

void ClearRouteWindow::draw_home(const D2D1_RECT_F& area) {
    float avail_w = (area.right - area.left) - layout::PagePadX * 2.0f;
    float col_w = std::min(layout::HomeMaxWidth, avail_w);
    float x0 = area.left + (area.right - area.left - col_w) * 0.5f;
    float y = layout::PagePadY - scroll_y_[0];

    // Brand Hero
    draw_brand_logo(D2D1::RectF(x0 + 2, y, x0 + 46, y + 44));
    draw_text("ClearRoute", D2D1::RectF(x0 + 60, y, x0 + 240, y + 44), 27.0f, colors::TextPrimary, true);
    std::string ver = engine_version_str_.empty()
        ? (std::string("v") + CR_VERSION)
        : (std::string("v") + CR_VERSION + " · Mihomo " + engine_version_str_);
    float vw = 0;
    draw_badge(ver, x0 + 60 + measure_text_width("ClearRoute", 27.0f, true) + 14.0f,
               y + 10.0f, 25.0f, colors::TrackBg, colors::TextSecondary, vw, 12.5f, 10.0f);
    y += 62.0f;

    // Persistent error banner
    std::string err_msg = !startup_error_.empty() ? startup_error_
                        : !engine_error_.empty() ? engine_error_
                        : (!engine_installed_ ? u8"未找到 Mihomo 内核，可点击下方下载按钮安装。" : "");
    if (!err_msg.empty()) {
        D2D1_RECT_F br = D2D1::RectF(x0, y, x0 + col_w, y + 44.0f);
        draw_round_rect(br, 10.0f, colors::RedSoft, colors::RedBorder, 1.0f);
        draw_text(err_msg, D2D1::RectF(br.left + 16, br.top, br.right - 16, br.bottom),
                  14.0f, 0xB91C1C, false);
        y += 58.0f;
    }

    auto section_header = [&](const std::string& title) {
        draw_text(title, D2D1::RectF(x0 + 4, y, x0 + col_w, y + 22), 13.5f, colors::TextMuted, true);
        y += 28.0f;
    };

    // ===== Card 1: 代理接管与内核 =====
    section_header(u8"代理接管与内核");
    float c1_h = 120.0f;
    draw_round_rect(D2D1::RectF(x0, y, x0 + col_w, y + c1_h), layout::CardRadius, colors::Surface, colors::Border, 1.0f);

    // Row 1: Takeover 4-state slider
    float r1y = y + 8.0f;
    draw_text(u8"接管方式", D2D1::RectF(x0 + 20, r1y, x0 + 140, r1y + 48), 15.5f, colors::TextBody, false);
    std::string mode = settings_.value("takeover_mode", std::string("off"));
    int enabled_wl = 0;
    for (const auto& item : whitelist_) if (item.value("enabled", true)) ++enabled_wl;
    if (mode == "whitelist") {
        std::string hint = enabled_wl > 0 ? (std::to_string(enabled_wl) + u8" 个应用接管")
                                          : u8"待机中：请先添加应用";
        draw_text(hint, D2D1::RectF(x0 + 130, r1y, x0 + col_w - 404, r1y + 48), 13.5f,
                  colors::TextMuted, false, DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
    draw_slider(D2D1::RectF(x0 + col_w - 392, r1y + 3, x0 + col_w - 16, r1y + 45), mode, !takeover_busy_);

    // Divider
    rt_->DrawLine(D2D1::Point2F(x0 + 16, y + 60), D2D1::Point2F(x0 + col_w - 16, y + 60), brush(colors::Divider), 1.0f);

    // Row 2: Engine status + middle progress + auto download/update/cancel + start/restart
    float r2y = y + 64.0f;
    draw_text(u8"代理内核", D2D1::RectF(x0 + 20, r2y, x0 + 120, r2y + 48), 15.5f, colors::TextBody, false);

    float right_edge = x0 + col_w - 16.0f;
    bool can_start = engine_installed_ || engine_running_;
    if (can_start) {
        D2D1_RECT_F sbtn = D2D1::RectF(right_edge - 38, r2y + 5, right_edge, r2y + 43);
        draw_icon_button(sbtn, "engine_start", engine_running_ ? "refresh" : "play",
                         engine_running_ ? u8"重启内核" : u8"启动内核", true, false, !engine_downloading_,
                         [this]() { action_restart_engine(); });
        right_edge -= 48.0f;
    }
    {
        D2D1_RECT_F dbtn = D2D1::RectF(right_edge - 38, r2y + 5, right_edge, r2y + 43);
        std::string ic = engine_downloading_ ? "close" : (engine_installed_ ? "update" : "download");
        std::string tip = engine_committing_ ? u8"正在替换并重启内核，请稍候..."
                        : engine_downloading_ ? u8"取消下载 / 更新"
                        : (engine_installed_ ? u8"检查并更新 Mihomo 内核" : u8"下载 Mihomo 内核");
        draw_icon_button(dbtn, "engine_dl", ic, tip, false, engine_downloading_, !engine_committing_,
                         [this]() { action_toggle_download_engine(); });
        right_edge -= 48.0f;
    }
    std::string eng_state = engine_running_ ? u8"Mihomo 运行中"
                          : engine_installed_ ? u8"Mihomo 未启动" : u8"Mihomo 未安装";
    float ew = measure_text_width(eng_state, 14.5f, false) + 12.0f;
    draw_text(eng_state, D2D1::RectF(right_edge - ew, r2y, right_edge, r2y + 48),
              14.5f, colors::TextSecondary, false, DWRITE_TEXT_ALIGNMENT_TRAILING);
    right_edge -= (ew + 12.0f);

    if (engine_downloading_) {
        float px = x0 + 124.0f;
        float bar_w = std::min(120.0f, std::max(60.0f, (right_edge - px) * 0.35f));
        draw_progress_bar(D2D1::RectF(px, r2y + 21, px + bar_w, r2y + 27),
                          engine_dl_progress_, colors::Brand, engine_dl_progress_ < 0.0f);
        draw_text(engine_dl_text_, D2D1::RectF(px + bar_w + 10, r2y, right_edge, r2y + 48),
                  13.0f, colors::TextMuted, false);
    }

    y += c1_h + 20.0f;

    // ===== Card 2: 网络与常规 =====
    section_header(u8"网络与常规");
    float row_h = 54.0f;
    float c2_h = row_h * 5 + 16.0f;
    draw_round_rect(D2D1::RectF(x0, y, x0 + col_w, y + c2_h), layout::CardRadius, colors::Surface, colors::Border, 1.0f);

    float ry = y + 8.0f;
    auto divider_at = [&](float dy) {
        rt_->DrawLine(D2D1::Point2F(x0 + 16, dy), D2D1::Point2F(x0 + col_w - 16, dy), brush(colors::Divider), 1.0f);
    };

    // Mixed Port
    draw_text(u8"混合端口", D2D1::RectF(x0 + 20, ry, x0 + 200, ry + row_h), 15.5f, colors::TextBody);
    D2D1_RECT_F port_box = D2D1::RectF(x0 + col_w - 116, ry + 8, x0 + col_w - 16, ry + 46);
    draw_round_rect(port_box, layout::ControlRadius, colors::Surface, colors::BorderStrong, 1.0f);
    place_edit(edit_port_, D2D1::RectF(port_box.left + 8, port_box.top + 8, port_box.right - 8, port_box.bottom - 6));
    ry += row_h; divider_at(ry);

    // Allow LAN
    auto draw_toggle_row = [&](const std::string& label, const std::string& key, const std::string& hint = "") {
        draw_text(label, D2D1::RectF(x0 + 20, ry, x0 + 260, ry + row_h), 15.5f, colors::TextBody);
        if (!hint.empty()) {
            draw_text(hint, D2D1::RectF(x0 + 220, ry, x0 + col_w - 76, ry + row_h),
                      13.5f, colors::TextMuted, false, DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
        bool val = settings_.value(key, false);
        D2D1_RECT_F sr = D2D1::RectF(x0 + col_w - 62, ry + 15, x0 + col_w - 16, ry + 39);
        draw_switch(sr, val);
        add_hit(sr, "sw_" + key, "", [this, key, val]() { action_update_setting(key, !val); });
        ry += row_h;
    };

    draw_toggle_row(u8"允许局域网", "allow_lan"); divider_at(ry);
    draw_toggle_row("IPv6", "ipv6"); divider_at(ry);

    // Log level dropdown
    draw_text(u8"日志级别", D2D1::RectF(x0 + 20, ry, x0 + 200, ry + row_h), 15.5f, colors::TextBody);
    std::string lvl = settings_.value("log_level", std::string("info"));
    D2D1_RECT_F lbox = D2D1::RectF(x0 + col_w - 136, ry + 8, x0 + col_w - 16, ry + 46);
    draw_dropdown_box(lbox, "log_level_dd", lvl, u8"选择 Mihomo 日志级别", [this, lbox, lvl]() {
        std::vector<std::string> opts = {"info", "warning", "error", "silent"};
        int cur = 0;
        for (int i = 0; i < 4; ++i) if (opts[i] == lvl) cur = i;
        int picked = show_popup_menu(lbox.left, lbox.bottom + 4, opts, cur);
        if (picked >= 0 && opts[picked] != lvl) action_update_setting("log_level", opts[picked]);
    });
    ry += row_h; divider_at(ry);

    // Data dir
    draw_text(u8"主目录", D2D1::RectF(x0 + 20, ry, x0 + 200, ry + row_h), 15.5f, colors::TextBody);
    draw_icon_button(D2D1::RectF(x0 + col_w - 54, ry + 8, x0 + col_w - 16, ry + 46),
                     "open_dir", "folder", u8"打开数据目录：" + app_.paths().data_dir,
                     false, false, true, [this]() { open_directory_in_explorer(app_.paths().data_dir); });
    y += c2_h + 20.0f;

    // ===== Card 3: 高级设置 =====
    section_header(u8"高级设置");
    float c3_rows = mcp_drawer_open_ ? 5.0f : 3.0f;
    float c3_h = row_h * c3_rows + 16.0f;
    draw_round_rect(D2D1::RectF(x0, y, x0 + col_w, y + c3_h), layout::CardRadius, colors::Surface, colors::Border, 1.0f);
    ry = y + 8.0f;

    std::string rc_hint = settings_.value("custom_rules_enabled", true)
                              ? (std::to_string(custom_rules_.size()) + u8" 条前置规则") : "";
    draw_toggle_row(u8"自定义分流覆写", "custom_rules_enabled", rc_hint); divider_at(ry);
    draw_toggle_row(u8"开机自启动", "auto_start"); divider_at(ry);

    // Collapsible MCP drawer header
    D2D1_RECT_F mcp_hdr = D2D1::RectF(x0 + 8, ry + 4, x0 + col_w - 8, ry + row_h - 4);
    if (is_hovered("mcp_toggle")) draw_round_rect(mcp_hdr, 8.0f, colors::SurfaceSubtle);
    draw_icon(mcp_drawer_open_ ? "chevron_down" : "chevron_right",
              D2D1::RectF(x0 + 20, ry + 20, x0 + 34, ry + 34), colors::TextMuted);
    draw_text(u8"MCP 接口权限", D2D1::RectF(x0 + 42, ry, x0 + 260, ry + row_h), 14.5f, colors::TextSecondary, true);
    add_hit(mcp_hdr, "mcp_toggle", "", [this]() { mcp_drawer_open_ = !mcp_drawer_open_; request_repaint(); });
    ry += row_h;

    if (mcp_drawer_open_) {
        divider_at(ry);
        draw_toggle_row(u8"允许 MCP 增量修复", "mcp_allow_write"); divider_at(ry);
        draw_toggle_row(u8"允许 MCP 重启 ProxiFyre", "mcp_allow_reload");
    }

    y += c3_h + 32.0f;
    content_h_[0] = y + scroll_y_[0];
}

void ClearRouteWindow::draw_proxies(const D2D1_RECT_F& area) {
    float x0 = area.left + layout::PagePadX;
    float w = (area.right - area.left) - layout::PagePadX * 2.0f;
    float y = layout::PagePadY;

    // Mode segmented track (fixed top)
    float track_w = 384.0f;
    float tx = area.left + (area.right - area.left - track_w) * 0.5f;
    draw_round_rect(D2D1::RectF(tx, y, tx + track_w, y + 48), 11.0f, colors::TrackBg);

    static const char* mkeys[3] = {"global", "rule", "direct"};
    static const char* mlabels[3] = {u8"全局", u8"规则", u8"直连"};
    static const char* micons[3] = {"mode_global", "mode_rule", "mode_direct"};
    std::string pmode = settings_.value("proxy_mode", std::string("rule"));

    float mw = (track_w - 16.0f) / 3.0f;
    for (int i = 0; i < 3; ++i) {
        D2D1_RECT_F mr = D2D1::RectF(tx + 5.0f + i * (mw + 3.0f), y + 4.0f,
                                     tx + 5.0f + i * (mw + 3.0f) + mw, y + 44.0f);
        std::string id = std::string("pmode_") + mkeys[i];
        bool active = (pmode == mkeys[i]);
        if (active) draw_round_rect(mr, 9.0f, colors::Brand);
        else if (is_hovered(id)) draw_round_rect(mr, 9.0f, colors::PillHover);
        uint32_t fg = active ? 0xFFFFFF : colors::TextSecondary;
        float cx = (mr.left + mr.right) * 0.5f;
        draw_icon(micons[i], D2D1::RectF(cx - 30, mr.top + 12, cx - 14, mr.top + 28), fg);
        draw_text(mlabels[i], D2D1::RectF(cx - 8, mr.top, mr.right - 6, mr.bottom), 15.0f, fg, true);
        std::string m = mkeys[i];
        add_hit(mr, id, "", [this, m]() { action_set_proxy_mode(m); });
    }

    float list_top = y + 64.0f;
    D2D1_RECT_F clip = D2D1::RectF(area.left, list_top, area.right, area.bottom);
    rt_->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);

    if (pmode == "direct") {
        float cw = 440.0f, ch = 112.0f;
        float cx = area.left + (area.right - area.left - cw) * 0.5f;
        float cy = list_top + 80.0f;
        draw_round_rect(D2D1::RectF(cx, cy, cx + cw, cy + ch), 12.0f, colors::Surface, colors::Border, 1.0f);
        draw_text(u8"当前为直连模式", D2D1::RectF(cx + 20, cy + 24, cx + cw - 20, cy + 52),
                  17.0f, colors::TextPrimary, true, DWRITE_TEXT_ALIGNMENT_CENTER);
        draw_text(u8"所有进入 Mihomo 的连接均直接出站，不经过代理节点",
                  D2D1::RectF(cx + 20, cy + 58, cx + cw - 20, cy + 86),
                  13.5f, colors::TextMuted, false, DWRITE_TEXT_ALIGNMENT_CENTER);
        rt_->PopAxisAlignedClip();
        content_h_[1] = 0;
        return;
    }

    // Collect groups in subscription order (hiding GLOBAL in rule mode)
    std::vector<std::string> group_names;
    if (pmode == "global") {
        if (proxies_.contains("GLOBAL") && proxies_["GLOBAL"].contains("all")) group_names.push_back("GLOBAL");
    } else {
        std::set<std::string> seen;
        std::string active_id = settings_.value("active_profile_id", std::string{});
        for (const auto& p : profiles_) {
            if (p.value("id", std::string{}) == active_id && p.contains("proxy_groups")) {
                for (const auto& g : p["proxy_groups"]) {
                    std::string gn = g.get<std::string>();
                    if (gn != "GLOBAL" && proxies_.contains(gn) && proxies_[gn].contains("all") && seen.insert(gn).second)
                        group_names.push_back(gn);
                }
            }
        }
        for (auto it = proxies_.begin(); it != proxies_.end(); ++it) {
            if (it.key() != "GLOBAL" && it.value().is_object() && it.value().contains("all") &&
                it.value()["all"].is_array() && seen.insert(it.key()).second) {
                group_names.push_back(it.key());
            }
        }
    }

    float cy = list_top - scroll_y_[1];
    if (group_names.empty()) {
        draw_text(proxy_error_.empty() ? u8"Mihomo 尚未提供代理组" : proxy_error_,
                  D2D1::RectF(x0, cy + 16, x0 + w, cy + 48), 14.5f, colors::TextMuted);
        rt_->PopAxisAlignedClip();
        content_h_[1] = 0;
        return;
    }

    int cols = std::max(2, std::min(4, static_cast<int>(w / 255.0f)));
    float gap = 10.0f;
    float card_w = (w - 28.0f - gap * (cols - 1)) / cols;
    float node_h = 68.0f;

    for (size_t gi = 0; gi < group_names.size(); ++gi) {
        const auto& gname = group_names[gi];
        const auto& gdata = proxies_[gname];
        if (group_open_.find(gname) == group_open_.end())
            group_open_[gname] = (pmode == "global" || gi == 0);
        bool open = group_open_[gname];
        auto nodes = gdata.value("all", std::vector<std::string>{});
        int rows = open ? static_cast<int>((nodes.size() + cols - 1) / cols) : 0;
        float block_h = 52.0f + (open ? (rows * (node_h + gap) + 14.0f) : 0.0f);

        if (cy + block_h >= list_top && cy <= area.bottom) {
            draw_round_rect(D2D1::RectF(x0, cy, x0 + w, cy + block_h), layout::CardRadius,
                            colors::Surface, colors::Border, 1.0f);

            // Header
            D2D1_RECT_F hdr = D2D1::RectF(x0 + 1, cy + 1, x0 + w - 1, cy + 51);
            std::string hid = "ghdr_" + gname;
            if (is_hovered(hid)) draw_round_rect(hdr, 11.0f, colors::SurfaceSubtle);

            std::string gtype = gdata.value("type", std::string{});
            bool automatic = !(gtype == "Selector" || gtype == "Select" || gtype.empty());
            float title_w = std::min(260.0f, measure_text_width(gname, 16.0f, true) + 6.0f);
            draw_text(gname, D2D1::RectF(x0 + 16, cy, x0 + 16 + title_w, cy + 52), 16.0f, colors::TextPrimary, true);

            float bx = x0 + 22 + title_w;
            draw_round_rect(D2D1::RectF(bx, cy + 16, bx + 20, cy + 36), 5.0f,
                            automatic ? colors::Brand : colors::Green);
            draw_text(automatic ? "U" : "S", D2D1::RectF(bx, cy + 16, bx + 20, cy + 36),
                      12.0f, 0xFFFFFF, true, DWRITE_TEXT_ALIGNMENT_CENTER);

            std::string now_node = gdata.value("now", std::string{});
            if (!now_node.empty()) {
                draw_text(u8"● " + now_node, D2D1::RectF(bx + 30, cy, x0 + w - 84, cy + 52),
                          13.5f, colors::TextMuted);
            }

            // Delay test button
            D2D1_RECT_F dbtn = D2D1::RectF(x0 + w - 72, cy + 11, x0 + w - 42, cy + 41);
            std::string did = "gdelay_" + gname;
            if (is_hovered(did)) draw_round_rect(dbtn, 7.0f, colors::TrackBg);
            draw_icon("delay", D2D1::RectF(dbtn.left + 7, dbtn.top + 7, dbtn.right - 7, dbtn.bottom - 7),
                      testing_groups_.count(gname) ? colors::Brand : colors::TextSecondary);
            add_hit(hdr, hid, "", [this, gname]() { group_open_[gname] = !group_open_[gname]; request_repaint(); });
            add_hit(dbtn, did, u8"逐个延迟测试", [this, gname]() { action_delay_group(gname); });

            draw_icon(open ? "chevron_down" : "chevron_right",
                      D2D1::RectF(x0 + w - 32, cy + 19, x0 + w - 18, cy + 33), colors::TextMuted);

            // Nodes grid
            if (open) {
                float ny = cy + 56.0f;
                for (size_t ni = 0; ni < nodes.size(); ++ni) {
                    int r = static_cast<int>(ni) / cols;
                    int c = static_cast<int>(ni) % cols;
                    float nx = x0 + 14.0f + c * (card_w + gap);
                    float top = ny + r * (node_h + gap);
                    if (top + node_h < list_top || top > area.bottom) continue;

                    const auto& nname = nodes[ni];
                    bool active = (nname == now_node);
                    std::string nid = "node_" + gname + "_" + nname;
                    bool hov = !automatic && is_hovered(nid);
                    D2D1_RECT_F nr = D2D1::RectF(nx, top, nx + card_w, top + node_h);
                    draw_round_rect(nr, 10.0f,
                                    active ? colors::GreenSoft : (hov ? colors::SurfaceHover : colors::Surface),
                                    active ? (hov ? 0x16A34A : colors::Green) : (hov ? colors::TextSubtle : colors::Border),
                                    1.5f);

                    draw_text(nname, D2D1::RectF(nx + 13, top + 10, nx + card_w - 13, top + 34),
                              14.5f, colors::TextPrimary, true);

                    std::string proto = u8"—";
                    int delay = -1;
                    if (proxies_.contains(nname) && proxies_[nname].is_object()) {
                        proto = proxies_[nname].value("type", std::string(u8"—"));
                        auto hist = proxies_[nname].value("history", json::array());
                        if (!hist.empty() && hist.back().is_object()) delay = hist.back().value("delay", -1);
                    }
                    auto dg = delays_.find(gname);
                    if (dg != delays_.end()) {
                        auto dn = dg->second.find(nname);
                        if (dn != dg->second.end()) delay = dn->second;
                    }
                    draw_text(proto, D2D1::RectF(nx + 13, top + 38, nx + card_w * 0.6f, top + 58),
                              12.5f, colors::TextSubtle);

                    std::string dstr = delay < 0 ? u8"—" : (delay == 0 ? u8"超时" : (std::to_string(delay) + " ms"));
                    uint32_t dcol = delay <= 0 ? colors::TextMuted
                                  : delay < 100 ? 0x16A34A : delay <= 250 ? 0xD97706 : colors::RedHover;
                    draw_text(dstr, D2D1::RectF(nx + card_w * 0.55f, top + 38, nx + card_w - 13, top + 58),
                              12.5f, dcol, delay > 0, DWRITE_TEXT_ALIGNMENT_TRAILING);

                    if (!automatic) {
                        add_hit(nr, nid, nname, [this, gname, nname]() { action_select_node(gname, nname); });
                    }
                }
            }
        }
        cy += block_h + 12.0f;
    }

    rt_->PopAxisAlignedClip();
    content_h_[1] = (cy + scroll_y_[1] - list_top) + 90.0f;
}

void ClearRouteWindow::draw_profiles(const D2D1_RECT_F& area) {
    float x0 = area.left + layout::PagePadX;
    float w = (area.right - area.left) - layout::PagePadX * 2.0f;
    float y = layout::PagePadY - scroll_y_[2];

    draw_text(u8"配置档案", D2D1::RectF(x0, y, x0 + 300, y + 32), 23.0f, colors::TextPrimary, true);
    y += 46.0f;

    // Top URL Card
    bool show_status = profile_downloading_ || !profile_dl_text_.empty();
    float bar_h = show_status ? 104.0f : 72.0f;
    draw_round_rect(D2D1::RectF(x0, y, x0 + w, y + bar_h), layout::CardRadius, colors::Surface, colors::Border, 1.0f);

    float bx = x0 + 16.0f, by = y + 14.0f;
    float right = x0 + w - 16.0f;
    draw_icon_button(D2D1::RectF(right - 44, by, right, by + 44), "prof_import", "import_file",
                     u8"导入本地配置", false, false, true, [this]() { action_import_profile(); });
    right -= 54.0f;
    draw_icon_button(D2D1::RectF(right - 44, by, right, by + 44), "prof_upd_all", "refresh",
                     u8"更新全部订阅", false, false, true, [this]() { action_update_all_profiles(); });
    right -= 54.0f;
    draw_icon_button(D2D1::RectF(right - 44, by, right, by + 44), "prof_dl", "download",
                     profile_downloading_ ? u8"下载中..." : u8"下载订阅", true, false, !profile_downloading_,
                     [this]() { action_download_profile(); });
    right -= 54.0f;
    draw_icon_button(D2D1::RectF(right - 42, by, right, by + 44), "prof_paste", "paste",
                     u8"粘贴剪贴板链接", false, false, true, [this]() {
        if (OpenClipboard(hwnd_)) {
            HANDLE h = GetClipboardData(CF_UNICODETEXT);
            if (h) {
                auto* txt = static_cast<const wchar_t*>(GlobalLock(h));
                if (txt) { set_edit_text(edit_sub_url_, wide_to_utf8(txt)); GlobalUnlock(h); }
            }
            CloseClipboard();
        }
    });
    right -= 50.0f;

    D2D1_RECT_F url_box = D2D1::RectF(bx, by, right, by + 44);
    draw_round_rect(url_box, layout::ControlRadius, colors::Surface, colors::BorderStrong, 1.0f);
    place_edit(edit_sub_url_, D2D1::RectF(url_box.left + 10, url_box.top + 10, url_box.right - 10, url_box.bottom - 8));

    if (show_status) {
        float sy = y + 68.0f;
        if (profile_downloading_) {
            draw_progress_bar(D2D1::RectF(bx, sy + 8, bx + 130, sy + 14),
                              profile_dl_progress_, colors::Brand, profile_dl_progress_ < 0.0f);
            draw_text(profile_dl_text_, D2D1::RectF(bx + 142, sy, x0 + w - 16, sy + 22),
                      13.0f, colors::TextMuted);
        } else {
            draw_text(profile_dl_text_, D2D1::RectF(bx, sy, x0 + w - 16, sy + 22),
                      13.0f, profile_dl_error_ ? 0xB91C1C : colors::TextMuted);
        }
    }
    y += bar_h + 18.0f;

    // 2-column profile cards
    if (profiles_.empty()) {
        draw_text(u8"暂无配置。可输入链接下载订阅或导入本地配置。",
                  D2D1::RectF(x0, y + 8, x0 + w, y + 36), 14.5f, colors::TextMuted);
        content_h_[2] = y + 80.0f + scroll_y_[2];
        return;
    }

    std::string active_id = settings_.value("active_profile_id", std::string{});
    float gap = 16.0f;
    float cw = (w - gap) * 0.5f;
    float ch = 108.0f;

    for (size_t i = 0; i < profiles_.size(); ++i) {
        const auto& p = profiles_[i];
        std::string pid = p.value("id", std::string{});
        std::string pname = p.value("name", pid);
        std::string purl = p.value("url", std::string{});
        std::string src = !purl.empty() ? host_from_url(purl) : p.value("filename", std::string{});
        bool active = (pid == active_id);

        float cx = x0 + (i % 2) * (cw + gap);
        float cy = y + (i / 2) * (ch + gap);
        D2D1_RECT_F cr = D2D1::RectF(cx, cy, cx + cw, cy + ch);
        std::string cid = "pcard_" + pid;
        bool hov = is_hovered(cid);

        draw_round_rect(cr, layout::CardRadius,
                        active ? (hov ? 0xEAF8EF : 0xF2FBF5) : (hov ? colors::SurfaceHover : colors::Surface),
                        active ? colors::GreenBorder : (hov ? colors::TextSubtle : colors::Border), 1.0f);
        // Left accent stripe
        draw_round_rect(D2D1::RectF(cx, cy + 1, cx + 4.5f, cy + ch - 1), 2.0f,
                        active ? colors::Green : colors::BorderStrong);

        // Action buttons top-right
        float ar = cx + cw - 12.0f;
        float ay = cy + 12.0f;
        bool confirming = (confirm_delete_profile_id_ == pid);
        std::string yaml_path = p.value("file_path", join_path(app_.paths().profiles_dir, pid + ".yaml"));
        add_hit(cr, cid, "", [this, pid]() { action_activate_profile(pid); }, true,
                [this, pid, pname, purl, yaml_path]() {
            std::vector<std::string> items;
            std::vector<int> actions;
            if (!purl.empty()) {
                items.push_back(u8"更新订阅"); actions.push_back(1);
                items.push_back(u8"复制订阅链接"); actions.push_back(2);
                items.push_back("---"); actions.push_back(0);
            }
            items.push_back(u8"重命名"); actions.push_back(8);
            items.push_back(u8"在外部编辑器中打开"); actions.push_back(5);
            items.push_back(u8"打开文件所在位置"); actions.push_back(6);
            items.push_back("---"); actions.push_back(0);
            items.push_back(u8"删除配置"); actions.push_back(7);

            int k = show_popup_menu(mouse_x_, mouse_y_, items);
            if (k < 0 || k >= static_cast<int>(actions.size())) return;
            switch (actions[k]) {
                case 1: action_update_profile(pid); break;
                case 2: {
                    bool copied = false;
                    if (OpenClipboard(hwnd_)) {
                        if (EmptyClipboard()) {
                            auto wurl = utf8_to_wide(purl);
                            HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, (wurl.size() + 1) * sizeof(wchar_t));
                            if (hg) {
                                auto* dst = static_cast<wchar_t*>(GlobalLock(hg));
                                if (dst) {
                                    memcpy(dst, wurl.c_str(), (wurl.size() + 1) * sizeof(wchar_t));
                                    GlobalUnlock(hg);
                                    if (SetClipboardData(CF_UNICODETEXT, hg)) {
                                        copied = true;
                                    } else {
                                        GlobalFree(hg);
                                    }
                                } else {
                                    GlobalFree(hg);
                                }
                            }
                        }
                        CloseClipboard();
                    }
                    show_toast(copied ? u8"已复制订阅链接" : u8"复制订阅链接失败");
                    break;
                }
                case 8: {
                    std::string next = prompt_text_modal(u8"重命名订阅", pname);
                    if (!next.empty() && next != pname) action_rename_profile(pid, next);
                    break;
                }
                case 5: {
                    if (!file_exists(yaml_path)) { show_toast(u8"配置文件不存在，可尝试重新更新订阅"); break; }
                    auto r = reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd_, L"open", utf8_to_wide(yaml_path).c_str(), nullptr, nullptr, SW_SHOWNORMAL));
                    if (r <= 32) show_toast(u8"无法在外部编辑器中打开该文件");
                    break;
                }
                case 6: {
                    if (!file_exists(yaml_path)) { show_toast(u8"配置文件不存在，可尝试重新更新订阅"); break; }
                    std::wstring arg = L"/select,\"" + utf8_to_wide(yaml_path) + L"\"";
                    auto r = reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd_, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL));
                    if (r <= 32) show_toast(u8"无法打开资源管理器");
                    break;
                }
                case 7:
                    confirm_delete_profile_id_ = pid;
                    request_repaint();
                    break;
            }
        });

        if (confirming) {
            draw_icon_button(D2D1::RectF(ar - 32, ay, ar, ay + 32), "pcancel_" + pid, "close",
                             u8"取消", false, false, true, [this]() { confirm_delete_profile_id_.clear(); request_repaint(); });
            ar -= 38.0f;
            draw_icon_button(D2D1::RectF(ar - 32, ay, ar, ay + 32), "pconfirm_" + pid, "check",
                             u8"确认删除", false, true, true, [this, pid]() { action_delete_profile(pid); });
            ar -= 38.0f;
        } else if (!purl.empty()) {
            D2D1_RECT_F r = D2D1::RectF(ar - 30, ay, ar, ay + 30);
            std::string uid = "pupd_" + pid;
            if (is_hovered(uid)) draw_round_rect(r, 7.0f, colors::TrackBg);
            draw_icon("refresh", D2D1::RectF(r.left + 7, r.top + 7, r.right - 7, r.bottom - 7), colors::TextSecondary);
            add_hit(r, uid, u8"更新订阅", [this, pid]() { action_update_profile(pid); });
            ar -= 34.0f;
        }

        // Title (green left bar + soft green card tint already clearly indicate active)
        float title_max = ar - (cx + 18.0f) - 4.0f;
        draw_text(pname, D2D1::RectF(cx + 18, cy + 12, cx + 18 + std::max(40.0f, title_max), cy + 38),
                  16.0f, colors::TextPrimary, true);
        if (!src.empty()) {
            draw_text(src, D2D1::RectF(cx + 18, cy + 40, cx + cw - 18, cy + 60), 13.0f, colors::TextMuted);
        }

        // Quota
        auto ui = p.value("userinfo", json::object());
        auto total = ui.value("total_bytes", std::uint64_t{0});
        auto used = ui.value("used_bytes", std::uint64_t{0});
        auto exp = ui.value("expire_ts", std::int64_t{0});
        if (total > 0 || exp > 0) {
            std::string qtext = total > 0 ? (format_bytes(static_cast<double>(used)) + " / " + format_bytes(static_cast<double>(total))) : "";
            if (exp > 0) {
                std::time_t t = static_cast<std::time_t>(exp);
                std::tm local_tm{};
                localtime_s(&local_tm, &t);
                char dbuf[32];
                std::snprintf(dbuf, sizeof(dbuf), "%04d-%02d-%02d", local_tm.tm_year + 1900,
                              local_tm.tm_mon + 1, local_tm.tm_mday);
                if (!qtext.empty()) qtext += "    ";
                qtext += u8"到期 ";
                qtext += dbuf;
            }
            draw_text(qtext, D2D1::RectF(cx + 18, cy + 64, cx + cw - 18, cy + 84), 12.5f, colors::TextMuted);
            if (total > 0) {
                draw_progress_bar(D2D1::RectF(cx + 18, cy + 90, cx + cw - 18, cy + 94),
                                  static_cast<float>(used) / static_cast<float>(total), 0xF87171);
            }
        }
    }

    size_t rows = (profiles_.size() + 1) / 2;
    content_h_[2] = (y + rows * (ch + gap) + 32.0f) + scroll_y_[2];
}

} // namespace cr::ui
