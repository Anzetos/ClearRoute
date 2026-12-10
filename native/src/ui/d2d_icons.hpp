#pragma once
#include <d2d1.h>
#include <string>
#include <vector>
#include <cmath>

namespace cr::ui {

struct Vec2 { float x, y; };

inline void draw_polyline(
    ID2D1RenderTarget* rt, ID2D1Brush* brush, ID2D1StrokeStyle* style,
    const D2D1_RECT_F& rect, const std::vector<Vec2>& pts, float stroke_w
) {
    if (pts.size() < 2) return;
    float w = rect.right - rect.left;
    float h = rect.bottom - rect.top;
    float s = (w < h ? w : h) / 16.0f;
    float ox = rect.left + (w - 16.0f * s) * 0.5f;
    float oy = rect.top + (h - 16.0f * s) * 0.5f;
    for (size_t i = 1; i < pts.size(); ++i) {
        rt->DrawLine(
            D2D1::Point2F(ox + pts[i - 1].x * s, oy + pts[i - 1].y * s),
            D2D1::Point2F(ox + pts[i].x * s, oy + pts[i].y * s),
            brush, stroke_w, style
        );
    }
}

inline void draw_ellipse_16(
    ID2D1RenderTarget* rt, ID2D1Brush* brush, ID2D1StrokeStyle* style,
    const D2D1_RECT_F& rect, float cx, float cy, float rx, float ry, float stroke_w
) {
    float w = rect.right - rect.left;
    float h = rect.bottom - rect.top;
    float s = (w < h ? w : h) / 16.0f;
    float ox = rect.left + (w - 16.0f * s) * 0.5f;
    float oy = rect.top + (h - 16.0f * s) * 0.5f;
    rt->DrawEllipse(
        D2D1::Ellipse(D2D1::Point2F(ox + cx * s, oy + cy * s), rx * s, ry * s),
        brush, stroke_w, style
    );
}

inline void draw_vector_icon(
    ID2D1RenderTarget* rt, ID2D1Brush* brush, ID2D1StrokeStyle* style,
    const std::string& name, const D2D1_RECT_F& rect, float stroke_w = 1.65f
) {
    auto line = [&](std::initializer_list<Vec2> pts) {
        draw_polyline(rt, brush, style, rect, std::vector<Vec2>(pts), stroke_w);
    };
    auto circle = [&](float cx, float cy, float r) {
        draw_ellipse_16(rt, brush, style, rect, cx, cy, r, r, stroke_w);
    };

    if (name == "nav_home") {
        line({{2.5f, 7.5f}, {8.0f, 2.5f}, {13.5f, 7.5f}});
        line({{4.0f, 6.5f}, {4.0f, 13.5f}, {12.0f, 13.5f}, {12.0f, 6.5f}});
    } else if (name == "nav_proxies" || name == "mode_global") {
        line({{2.5f, 8.0f}, {13.5f, 8.0f}});
        circle(8.0f, 8.0f, 5.5f);
        draw_ellipse_16(rt, brush, style, rect, 8.0f, 8.0f, 2.3f, 5.5f, stroke_w);
    } else if (name == "nav_profiles") {
        line({{4.0f, 2.5f}, {10.0f, 2.5f}, {12.5f, 5.0f}, {12.5f, 13.5f}, {4.0f, 13.5f}, {4.0f, 2.5f}});
        line({{6.0f, 8.0f}, {10.5f, 8.0f}});
        line({{6.0f, 10.75f}, {9.5f, 10.75f}});
    } else if (name == "nav_whitelist") {
        line({{8.0f, 2.2f}, {13.0f, 4.2f}, {13.0f, 8.2f}, {11.2f, 11.8f}, {8.0f, 13.8f},
              {4.8f, 11.8f}, {3.0f, 8.2f}, {3.0f, 4.2f}, {8.0f, 2.2f}});
        line({{5.8f, 8.2f}, {7.4f, 9.8f}, {10.6f, 6.4f}});
    } else if (name == "nav_rules") {
        line({{3.0f, 4.5f}, {7.5f, 4.5f}, {10.5f, 8.0f}, {13.5f, 8.0f}});
        line({{3.0f, 11.5f}, {7.5f, 11.5f}, {10.5f, 8.0f}});
        line({{11.2f, 5.8f}, {13.5f, 8.0f}, {11.2f, 10.2f}});
    } else if (name == "nav_connections") {
        line({{2.0f, 8.5f}, {5.0f, 8.5f}, {6.8f, 4.0f}, {9.2f, 12.0f}, {11.0f, 8.5f}, {14.0f, 8.5f}});
    } else if (name == "mode_rule") {
        line({{2.5f, 4.0f}, {4.0f, 5.5f}, {6.0f, 3.0f}});
        line({{8.5f, 4.5f}, {13.5f, 4.5f}});
        line({{2.5f, 11.0f}, {4.0f, 12.5f}, {6.0f, 10.0f}});
        line({{8.5f, 11.5f}, {13.5f, 11.5f}});
    } else if (name == "mode_direct") {
        line({{2.5f, 8.0f}, {13.5f, 8.0f}});
        line({{9.0f, 3.5f}, {13.5f, 8.0f}, {9.0f, 12.5f}});
    } else if (name == "arrow_up") {
        line({{4.0f, 7.0f}, {8.0f, 3.0f}, {12.0f, 7.0f}});
        line({{8.0f, 3.0f}, {8.0f, 13.0f}});
    } else if (name == "arrow_down") {
        line({{4.0f, 9.0f}, {8.0f, 13.0f}, {12.0f, 9.0f}});
        line({{8.0f, 3.0f}, {8.0f, 13.0f}});
    } else if (name == "download") {
        line({{8.0f, 2.5f}, {8.0f, 10.5f}});
        line({{5.0f, 7.5f}, {8.0f, 10.5f}, {11.0f, 7.5f}});
        line({{3.0f, 11.5f}, {3.0f, 13.5f}, {13.0f, 13.5f}, {13.0f, 11.5f}});
    } else if (name == "update") {
        circle(8.0f, 8.0f, 5.5f);
        line({{8.0f, 11.5f}, {8.0f, 4.5f}});
        line({{5.2f, 7.3f}, {8.0f, 4.5f}, {10.8f, 7.3f}});
    } else if (name == "refresh") {
        // Approximate 300-deg arc with polyline + arrowhead
        std::vector<Vec2> arc;
        for (int a = 30; a <= 335; a += 15) {
            float rad = a * 3.14159265f / 180.0f;
            arc.push_back({8.0f + 5.5f * std::cos(rad), 8.0f - 5.5f * std::sin(rad)});
        }
        draw_polyline(rt, brush, style, rect, arc, stroke_w);
        line({{13.5f, 2.5f}, {13.5f, 6.0f}, {10.0f, 6.0f}});
    } else if (name == "play") {
        line({{5.0f, 3.0f}, {13.0f, 8.0f}, {5.0f, 13.0f}, {5.0f, 3.0f}});
    } else if (name == "pause") {
        line({{5.5f, 3.5f}, {5.5f, 12.5f}});
        line({{10.5f, 3.5f}, {10.5f, 12.5f}});
    } else if (name == "close") {
        line({{4.0f, 4.0f}, {12.0f, 12.0f}});
        line({{12.0f, 4.0f}, {4.0f, 12.0f}});
    } else if (name == "check") {
        line({{3.5f, 8.5f}, {6.5f, 11.5f}, {12.5f, 4.5f}});
    } else if (name == "plus") {
        line({{3.5f, 8.0f}, {12.5f, 8.0f}});
        line({{8.0f, 3.5f}, {8.0f, 12.5f}});
    } else if (name == "folder") {
        line({{2.0f, 4.0f}, {6.5f, 4.0f}, {8.0f, 5.5f}, {14.0f, 5.5f}, {14.0f, 12.5f}, {2.0f, 12.5f}, {2.0f, 4.0f}});
    } else if (name == "import_file") {
        line({{2.5f, 4.5f}, {6.5f, 4.5f}, {8.0f, 6.0f}, {13.5f, 6.0f}, {13.5f, 12.5f}, {2.5f, 12.5f}, {2.5f, 4.5f}});
        line({{8.0f, 7.2f}, {8.0f, 11.0f}});
        line({{6.2f, 9.2f}, {8.0f, 11.0f}, {9.8f, 9.2f}});
    } else if (name == "paste") {
        line({{6.0f, 3.5f}, {3.5f, 3.5f}, {3.5f, 14.0f}, {12.5f, 14.0f}, {12.5f, 3.5f}, {10.0f, 3.5f}});
        line({{6.0f, 2.0f}, {10.0f, 2.0f}, {10.0f, 5.0f}, {6.0f, 5.0f}, {6.0f, 2.0f}});
    } else if (name == "settings") {
        line({{3.0f, 4.0f}, {13.0f, 4.0f}}); line({{6.0f, 2.5f}, {6.0f, 5.5f}});
        line({{3.0f, 8.0f}, {13.0f, 8.0f}}); line({{10.0f, 6.5f}, {10.0f, 9.5f}});
        line({{3.0f, 12.0f}, {13.0f, 12.0f}}); line({{6.0f, 10.5f}, {6.0f, 13.5f}});
    } else if (name == "delay") {
        line({{9.0f, 2.0f}, {4.0f, 9.0f}, {7.5f, 9.0f}, {7.0f, 14.0f}, {12.0f, 7.0f}, {8.5f, 7.0f}, {9.0f, 2.0f}});
    } else if (name == "edit") {
        line({{3.0f, 13.0f}, {5.8f, 12.4f}, {12.8f, 5.4f}, {10.6f, 3.2f}, {3.6f, 10.2f}, {3.0f, 13.0f}});
        line({{9.0f, 4.8f}, {11.2f, 7.0f}});
    } else if (name == "trash") {
        line({{3.0f, 4.5f}, {13.0f, 4.5f}});
        line({{6.0f, 4.5f}, {6.0f, 3.0f}, {10.0f, 3.0f}, {10.0f, 4.5f}});
        line({{4.5f, 4.5f}, {5.2f, 13.2f}, {10.8f, 13.2f}, {11.5f, 4.5f}});
        line({{7.0f, 7.0f}, {7.0f, 11.0f}});
        line({{9.0f, 7.0f}, {9.0f, 11.0f}});
    } else if (name == "ban") {
        circle(8.0f, 8.0f, 5.5f);
        line({{4.1f, 11.9f}, {11.9f, 4.1f}});
    } else if (name == "clock") {
        circle(8.0f, 8.0f, 5.5f);
        line({{8.0f, 4.5f}, {8.0f, 8.0f}, {10.5f, 9.5f}});
    } else if (name == "monitor") {
        line({{2.0f, 3.0f}, {14.0f, 3.0f}, {14.0f, 11.0f}, {2.0f, 11.0f}, {2.0f, 3.0f}});
        line({{8.0f, 11.0f}, {8.0f, 14.0f}});
        line({{5.0f, 14.0f}, {11.0f, 14.0f}});
    } else if (name == "chevron_down") {
        line({{4.0f, 6.0f}, {8.0f, 10.0f}, {12.0f, 6.0f}});
    } else if (name == "chevron_up") {
        line({{4.0f, 10.0f}, {8.0f, 6.0f}, {12.0f, 10.0f}});
    } else if (name == "chevron_right") {
        line({{6.0f, 4.0f}, {10.0f, 8.0f}, {6.0f, 12.0f}});
    } else if (name == "sort_up_speed" || name == "sort_down_speed") {
        if (name == "sort_up_speed") {
            line({{1.5f, 6.0f}, {4.5f, 3.0f}, {7.5f, 6.0f}});
        } else {
            line({{1.5f, 10.0f}, {4.5f, 13.0f}, {7.5f, 10.0f}});
        }
        line({{4.5f, 3.0f}, {4.5f, 13.0f}});
        std::vector<Vec2> gauge;
        for (int a = 0; a <= 180; a += 20) {
            float rad = a * 3.14159265f / 180.0f;
            gauge.push_back({11.5f + 3.0f * std::cos(rad), 10.5f - 3.5f * std::sin(rad)});
        }
        draw_polyline(rt, brush, style, rect, gauge, stroke_w);
        line({{11.5f, 10.5f}, {13.0f, 8.0f}});
    } else if (name == "sort_up_total" || name == "sort_down_total") {
        if (name == "sort_up_total") {
            line({{1.5f, 6.0f}, {4.5f, 3.0f}, {7.5f, 6.0f}});
        } else {
            line({{1.5f, 10.0f}, {4.5f, 13.0f}, {7.5f, 10.0f}});
        }
        line({{4.5f, 3.0f}, {4.5f, 13.0f}});
        line({{8.5f, 12.0f}, {8.5f, 10.0f}});
        line({{11.5f, 12.0f}, {11.5f, 8.0f}});
        line({{14.5f, 12.0f}, {14.5f, 5.0f}});
    }
}

} // namespace cr::ui
