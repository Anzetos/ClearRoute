#pragma once

#include "../core/app.hpp"
#include "theme.hpp"
#include "d2d_icons.hpp"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <shellapi.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace cr::ui {

constexpr UINT WM_APP_UI_CALLBACK = WM_APP + 1;
constexpr UINT WM_APP_TRAY        = WM_APP + 2;

struct HitRegion {
    D2D1_RECT_F rect{};
    std::string id;
    std::string tooltip;
    std::function<void()> on_click;
    bool hand_cursor = true;
    std::function<void()> on_right_click;
};

struct EditPlacement {
    HWND hwnd = nullptr;
    D2D1_RECT_F rect{};
    bool visible = false;
};

struct DisplayRule {
    std::string id;
    std::string source; // "custom", "mcp", "subscription"
    std::string type;
    std::string value;
    std::string target;
};

struct ConnRate {
    double up = 0.0;
    double down = 0.0;
};

class ClearRouteWindow {
public:
    explicit ClearRouteWindow(ClearRouteApp& app);
    ~ClearRouteWindow();

    bool create_and_show();
    int run_message_loop();

    // Formatting & helpers used across pages
    static std::string format_bytes(double amount);
    static std::string format_relative_age(const std::string& iso_start);
    static std::int64_t parse_iso_epoch(const std::string& iso_start);
    static std::string host_from_url(const std::string& url);

    // Drawing primitives (DIP coordinates)
    ID2D1SolidColorBrush* brush(uint32_t rgb, float alpha = 1.0f);
    IDWriteTextFormat* text_format(float size, bool bold = false,
                                   DWRITE_TEXT_ALIGNMENT halign = DWRITE_TEXT_ALIGNMENT_LEADING,
                                   DWRITE_PARAGRAPH_ALIGNMENT valign = DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    void draw_round_rect(const D2D1_RECT_F& r, float radius, uint32_t fill_rgb,
                         uint32_t stroke_rgb = 0, float stroke_w = 1.0f, float fill_alpha = 1.0f);
    void draw_text(const std::string& text, const D2D1_RECT_F& r, float size, uint32_t color_rgb,
                   bool bold = false, DWRITE_TEXT_ALIGNMENT halign = DWRITE_TEXT_ALIGNMENT_LEADING,
                   DWRITE_PARAGRAPH_ALIGNMENT valign = DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                   bool elide = true);
    float measure_text_width(const std::string& text, float size, bool bold = false);
    void draw_badge(const std::string& text, float x, float y, float h, uint32_t bg_rgb,
                    uint32_t fg_rgb, float& out_w, float font_size = 12.5f, float radius = 6.0f,
                    float max_w = 0.0f);
    void draw_icon(const std::string& name, const D2D1_RECT_F& r, uint32_t color_rgb, float stroke_w = 1.65f);
    void draw_brand_logo(const D2D1_RECT_F& r);
    void draw_switch(const D2D1_RECT_F& r, bool checked, bool enabled = true);
    void draw_slider(const D2D1_RECT_F& r, const std::string& mode, bool enabled = true);
    void draw_progress_bar(const D2D1_RECT_F& r, float ratio, uint32_t chunk_rgb, bool indeterminate = false);
    void draw_icon_button(const D2D1_RECT_F& r, const std::string& id, const std::string& icon_name,
                          const std::string& tooltip, bool primary, bool danger, bool enabled,
                          std::function<void()> on_click);
    void draw_pill_button(const D2D1_RECT_F& r, const std::string& id, const std::string& text,
                          bool active, std::function<void()> on_click);
    void draw_dropdown_box(const D2D1_RECT_F& r, const std::string& id, const std::string& text,
                           const std::string& tooltip, std::function<void()> on_click);
    void draw_app_icon(const std::string& path, const std::string& fallback_name, const D2D1_RECT_F& r);

    void add_hit(const D2D1_RECT_F& r, const std::string& id, const std::string& tooltip,
                 std::function<void()> on_click, bool hand = true,
                 std::function<void()> on_right_click = {});
    bool is_hovered(const std::string& id) const { return hovered_id_ == id; }

    // Native popup menu & file pickers
    int show_popup_menu(float dip_x, float dip_y, const std::vector<std::string>& labels, int checked_idx = -1);
    std::string pick_file_dialog(const wchar_t* title, const wchar_t* filter);
    std::string pick_folder_dialog(const wchar_t* title);
    std::string prompt_text_modal(const std::string& title, const std::string& initial_value);
    void open_running_apps_modal();

    // Native Edit overlays (DIP rects)
    void place_edit(HWND edit, const D2D1_RECT_F& dip_rect);
    std::string get_edit_text(HWND edit) const;
    void set_edit_text(HWND edit, const std::string& text);

    // Async execution & UI updates
    void post_ui(std::function<void()> fn);
    void submit_job(std::function<void()> job);
    void show_toast(const std::string& message);
    void request_repaint();
    void switch_page(int page);
    void trigger_refresh(bool fetch_proxies = false);

    // Page painters (implemented in pages_primary.cpp & pages_secondary.cpp)
    void draw_home(const D2D1_RECT_F& area);
    void draw_proxies(const D2D1_RECT_F& area);
    void draw_profiles(const D2D1_RECT_F& area);
    void draw_whitelist(const D2D1_RECT_F& area);
    void draw_rules(const D2D1_RECT_F& area);
    void draw_connections(const D2D1_RECT_F& area);

    // Actions
    void action_update_setting(const std::string& key, const json& value);
    void action_switch_takeover(const std::string& mode);
    void action_set_proxy_mode(const std::string& mode);
    void action_restart_engine();
    void action_toggle_download_engine();
    void action_download_profile();
    void action_import_profile();
    void action_update_all_profiles();
    void action_activate_profile(const std::string& id);
    void action_rename_profile(const std::string& id, const std::string& new_name);
    void action_update_profile(const std::string& id);
    void action_delete_profile(const std::string& id);
    void action_delay_group(const std::string& group_name);
    void action_select_node(const std::string& group, const std::string& node);
    void action_add_whitelist_entries(const json& entries, const std::string& label);
    void action_update_whitelist(const std::string& id, const json& patch);
    void action_delete_whitelist(const std::string& id);
    void action_add_custom_rule();
    void action_delete_custom_rule(const std::string& id);
    void action_close_connection(int controller_port, const std::string& id);
    void action_close_all_connections();
    void action_quit();

    // Shared state (accessed on UI thread only)
    ClearRouteApp& app_;
    HWND hwnd_ = nullptr;
    float dpi_scale_ = 1.0f;
    float win_w_ = 1200.0f;
    float win_h_ = 800.0f;

    int current_page_ = 0;
    float scroll_y_[6] = {0, 0, 0, 0, 0, 0};
    float content_h_[6] = {0, 0, 0, 0, 0, 0};

    // Cached backend snapshot
    json settings_ = json::object();
    json profiles_ = json::array();
    json whitelist_ = json::array();
    json custom_rules_ = json::array();
    std::vector<RuleEntry> subscription_rules_;
    json proxies_ = json::object();
    json connections_ = json::array();
    std::map<std::string, std::map<std::string, int>> delays_;
    std::set<std::string> testing_groups_;

    bool engine_running_ = false;
    bool engine_installed_ = false;
    std::time_t engine_started_at_ = 0;
    std::string engine_version_str_;
    std::string engine_error_;
    std::string startup_error_;
    bool proxifyre_running_ = false;
    std::uint64_t up_speed_ = 0, down_speed_ = 0, up_total_ = 0, down_total_ = 0;

    // Home state
    bool mcp_drawer_open_ = false;
    bool engine_downloading_ = false;
    bool engine_committing_ = false;
    std::shared_ptr<std::atomic<bool>> engine_cancel_flag_;
    float engine_dl_progress_ = -1.0f; // <0 = indeterminate
    std::string engine_dl_text_;
    bool takeover_busy_ = false;

    // Proxies state
    std::map<std::string, bool> group_open_;
    std::string proxy_error_;

    // Profiles state
    bool profile_downloading_ = false;
    float profile_dl_progress_ = -1.0f;
    std::string profile_dl_text_;
    bool profile_dl_error_ = false;
    std::string confirm_delete_profile_id_;

    // Whitelist state
    bool quick_add_open_ = false;
    std::string expanded_whitelist_id_;
    // Inline drawer draft state for currently expanded whitelist item
    bool drawer_tcp_only_ = false;
    bool drawer_custom_route_ = false;
    std::string drawer_profile_id_;
    std::string drawer_mode_ = "rule";
    std::string drawer_node_;

    // Rules state
    std::string rule_type_ = "DOMAIN";
    std::string rule_target_ = "DIRECT";
    std::string rule_filter_source_ = "all"; // "all", "custom", "mcp", "subscription"
    std::vector<DisplayRule> filtered_rules_;
    bool rules_filter_dirty_ = true;
    void rebuild_filtered_rules();

    // Connections state
    std::string conn_sort_key_ = "host";
    std::string conn_process_filter_;
    bool conn_paused_ = false;
    json conn_pending_rows_ = json::array();
    std::map<std::pair<int, std::string>, std::tuple<double, std::uint64_t, std::uint64_t>> conn_samples_;
    std::map<std::pair<int, std::string>, ConnRate> conn_rates_;
    std::string conn_warning_;

    // Native Edit controls
    HWND edit_port_ = nullptr;
    HWND edit_sub_url_ = nullptr;
    HWND edit_qa_name_ = nullptr;
    HWND edit_qa_path_ = nullptr;
    HWND edit_rule_value_ = nullptr;
    HWND edit_rule_search_ = nullptr;
    HWND edit_conn_search_ = nullptr;
    HFONT edit_font_ = nullptr;
    HBRUSH edit_bg_brush_ = nullptr;
    std::vector<EditPlacement> frame_edits_;
    bool syncing_edits_ = false;

    // Toast & tooltip
    std::string toast_text_;
    std::chrono::steady_clock::time_point toast_until_{};
    std::string hovered_id_;
    std::string hovered_tooltip_;
    float mouse_x_ = -1.0f, mouse_y_ = -1.0f;
    std::vector<HitRegion> hits_;
    float anim_phase_ = 0.0f;

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT handle_message(UINT msg, WPARAM wParam, LPARAM lParam);

    bool init_d2d();
    void discard_d2d();
    void recreate_edit_font();
    void init_tray();
    void remove_tray();
    void show_tray_menu();
    void restore_from_tray();
    void hide_to_tray();
    void render();
    void draw_sidebar();
    void draw_toast();
    void draw_tooltip();
    void sync_edit_placements();
    void prune_app_icon_cache();
    void poll_snapshot(bool fetch_proxies);
    void worker_loop();
    void delay_worker_loop();
    bool submit_job_internal(std::function<void()> job, bool force_when_closing);

    ID2D1Factory* d2d_factory_ = nullptr;
    ID2D1HwndRenderTarget* rt_ = nullptr;
    IDWriteFactory* dwrite_factory_ = nullptr;
    ID2D1StrokeStyle* round_stroke_ = nullptr;
    IWICImagingFactory* wic_factory_ = nullptr;
    ID2D1Bitmap* brand_bitmap_ = nullptr;
    std::map<std::pair<uint32_t, int>, ID2D1SolidColorBrush*> brush_cache_;
    std::map<std::tuple<int, bool, int, int>, IDWriteTextFormat*> text_cache_;
    std::map<std::string, ID2D1Bitmap*> app_icon_cache_;

    NOTIFYICONDATAW tray_data_{};
    bool tray_added_ = false;
    bool allow_close_ = false;
    bool closing_ = false;
    bool window_visible_ = true;

    std::thread worker_thread_;
    std::mutex job_mutex_;
    std::condition_variable job_cv_;
    std::deque<std::function<void()>> job_queue_;
    bool job_accepting_ = true;
    bool worker_stop_ = false;
    std::atomic<bool> poll_in_flight_{false};

    std::thread delay_thread_;
    std::mutex delay_mutex_;
    std::condition_variable delay_cv_;
    std::deque<std::pair<std::string, std::vector<std::string>>> delay_queue_;
    std::atomic<bool> delay_stop_{false};

    std::mutex ui_mutex_;
    std::deque<std::function<void()>> ui_queue_;
    bool ui_accepting_ = true;
};

} // namespace cr::ui
