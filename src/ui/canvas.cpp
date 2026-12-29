#include "ui/canvas.h"
#include "common/log.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H

namespace carplay {

namespace {
constexpr const char* kTag = "ui";
constexpr size_t kMaxCachedGlyphs = 1500;

bool ends_with_font_ext(const std::string& n) {
    if (n.size() < 4) return false;
    std::string e = n.substr(n.size() - 4);
    for (char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return e == ".ttc" || e == ".otf" || e == ".ttf";
}

void find_fonts(const std::string& dir, int depth, std::vector<std::string>& out) {
    DIR* d = ::opendir(dir.c_str());
    if (!d) return;
    while (struct dirent* e = ::readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.') continue;
        std::string p = dir + "/" + n;
        struct stat st{};
        if (::stat(p.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth > 0) find_fonts(p, depth - 1, out);
        } else if (ends_with_font_ext(n)) {
            out.push_back(p);
        }
    }
    ::closedir(d);
}

float round_rect_distance(float px, float py, const RectF& r, float radius) {
    const float qx = std::fabs(px - r.cx()) - r.w / 2 + radius;
    const float qy = std::fabs(py - r.cy()) - r.h / 2 + radius;
    const float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
    return std::min(std::max(qx, qy), 0.0f) + std::sqrt(ox * ox + oy * oy) - radius;
}

// Pixels of row y that lie at least `depth` inside the rounded rectangle, as [first, last).
// Conservative: lets callers skip the distance math for the bulk of a shape.
struct Span { int first = 0, last = 0; };
Span inner_span(const RectF& r, float radius, float depth, int y) {
    if (y < r.y + depth || y + 1 > r.bottom() - depth) return {};
    const bool corner_row = y < r.y + radius || y + 1 > r.bottom() - radius;
    const float in = corner_row ? std::max(radius, depth) : depth;
    Span s{static_cast<int>(std::ceil(r.x + in)), static_cast<int>(std::floor(r.right() - in))};
    return s.last > s.first ? s : Span{};
}

float coverage(float distance) {
    const float t = std::clamp(0.5f - distance, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// Cheap per-pixel noise that hides the steps of dark 8-bit gradients.
float dither(int x, int y) {
    const float v = 52.9829189f * std::fmod(0.06711056f * x + 0.00583715f * y, 1.0f);
    return v - std::floor(v) - 0.5f;
}
} // namespace

std::vector<uint32_t> utf8_decode(const std::string& s) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        int n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (n == 0 || i + n > s.size()) { out.push_back(0xFFFD); ++i; continue; }
        uint32_t cp = n == 1 ? c : c & (0xFFu >> (n + 1));
        bool ok = true;
        for (int k = 1; k < n; ++k) {
            const unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!ok) { out.push_back(0xFFFD); ++i; continue; }
        out.push_back(cp);
        i += n;
    }
    return out;
}

Font::Font() {
    if (FT_Init_FreeType(&lib_) != 0) lib_ = nullptr;
}

Font::~Font() {
    if (face_) FT_Done_Face(face_);
    if (lib_) FT_Done_FreeType(lib_);
}

bool Font::try_file(const std::string& path, bool simplified_only) {
    FT_Face best = nullptr;
    FT_Long count = 1;
    for (FT_Long i = 0; i < count; ++i) {
        FT_Face f = nullptr;
        if (FT_New_Face(lib_, path.c_str(), i, &f) != 0) break;
        count = f->num_faces;
        const bool usable = FT_IS_SCALABLE(f) && FT_Get_Char_Index(f, 0x8BBE) != 0 &&
                            FT_Get_Char_Index(f, 0x7F6E) != 0 && FT_Get_Char_Index(f, 'A') != 0;
        const std::string family = f->family_name ? f->family_name : "";
        const bool simplified = family.find(" SC") != std::string::npos || family.find(" CN") != std::string::npos;
        if (usable && (simplified || (!best && !simplified_only))) {
            if (best) FT_Done_Face(best);
            best = f;
            if (simplified) break;
        } else {
            FT_Done_Face(f);
        }
    }
    if (!best) return false;
    face_ = best;
    LOGI(kTag, "font: %s (%s)", path.c_str(), best->family_name ? best->family_name : "?");
    return true;
}

bool Font::load(const std::string& preferred, const std::vector<std::string>& dirs) {
    if (face_) return true;
    if (!lib_) return false;
    if (!preferred.empty()) {
        if (try_file(preferred, false)) return true;
        LOGW(kTag, "font %s not usable, looking for a system font", preferred.c_str());
    }
    std::vector<std::string> files;
    for (const auto& d : dirs) find_fonts(d, 4, files);
    std::sort(files.begin(), files.end());
    // Prefer an upright regular sans face when the system has several.
    std::stable_partition(files.begin(), files.end(), [](const std::string& p) {
        return p.find("Sans") != std::string::npos && p.find("Regular") != std::string::npos;
    });
    for (bool simplified_only : {true, false}) {
        for (const auto& p : files) {
            if (try_file(p, simplified_only)) return true;
        }
    }
    LOGE(kTag, "no font with Chinese glyphs found: UI text will be missing");
    return false;
}

std::string Font::family() const {
    return face_ && face_->family_name ? face_->family_name : "";
}

const Font::Glyph& Font::glyph(uint32_t cp, float size, bool bold) {
    static const Glyph kNone;
    if (!face_) return kNone;
    const auto key = std::make_tuple(cp, static_cast<int>(std::lround(size * 4)), bold);
    auto it = cache_.find(key);
    if (it != cache_.end()) return it->second;
    if (cache_.size() >= kMaxCachedGlyphs) cache_.clear();

    Glyph g;
    FT_Set_Char_Size(face_, 0, static_cast<FT_F26Dot6>(std::lround(size * 4)) * 16, 72, 72);
    if (FT_Load_Char(face_, cp, FT_LOAD_TARGET_LIGHT | FT_LOAD_NO_BITMAP) == 0) {
        FT_GlyphSlot s = face_->glyph;
        if (bold && s->format == FT_GLYPH_FORMAT_OUTLINE) {
            FT_Outline_Embolden(&s->outline, static_cast<FT_Pos>(size * 64 / 30));
        }
        g.advance = s->linearHoriAdvance / 65536.0f;
        if (FT_Render_Glyph(s, FT_RENDER_MODE_NORMAL) == 0) {
            g.w = static_cast<int>(s->bitmap.width);
            g.h = static_cast<int>(s->bitmap.rows);
            g.left = s->bitmap_left;
            g.top = s->bitmap_top;
            g.cov.resize(static_cast<size_t>(g.w) * g.h);
            for (int y = 0; y < g.h; ++y) {
                std::memcpy(g.cov.data() + static_cast<size_t>(y) * g.w,
                            s->bitmap.buffer + static_cast<ptrdiff_t>(y) * s->bitmap.pitch, g.w);
            }
        }
    }
    return cache_.emplace(key, std::move(g)).first->second;
}

float Font::measure(const std::string& utf8, float size, bool bold) {
    float w = 0;
    for (uint32_t cp : utf8_decode(utf8)) w += glyph(cp, size, bold).advance;
    return w;
}

std::string Font::fit(const std::string& utf8, float size, float max_w, bool bold) {
    if (measure(utf8, size, bold) <= max_w) return utf8;
    std::string s = utf8;
    while (!s.empty()) {
        // Drop one whole UTF-8 character from the end.
        while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80) s.pop_back();
        if (!s.empty()) s.pop_back();
        if (measure(s + "…", size, bold) <= max_w) break;
    }
    return s + "…";
}

void Canvas::resize(int w, int h) {
    w_ = std::max(w, 0);
    h_ = std::max(h, 0);
    px_.assign(static_cast<size_t>(w_) * h_ * 4, 0);
    reset_clip();
}

void Canvas::clear() {
    std::fill(px_.begin(), px_.end(), 0);
}

void Canvas::reset_clip() {
    cx0_ = 0; cy0_ = 0; cx1_ = w_; cy1_ = h_;
}

void Canvas::set_clip(const RectF& r) {
    cx0_ = std::clamp(static_cast<int>(std::lround(r.x)), 0, w_);
    cy0_ = std::clamp(static_cast<int>(std::lround(r.y)), 0, h_);
    cx1_ = std::clamp(static_cast<int>(std::lround(r.right())), cx0_, w_);
    cy1_ = std::clamp(static_cast<int>(std::lround(r.bottom())), cy0_, h_);
}

inline void Canvas::blend(int x, int y, const Color& c, float cov) {
    const float a = c.a * cov;
    if (a <= 0.0f) return;
    uint8_t* p = &px_[(static_cast<size_t>(y) * w_ + x) * 4];
    const float k = 1.0f - a;
    p[0] = static_cast<uint8_t>(c.r * a * 255.0f + p[0] * k + 0.5f);
    p[1] = static_cast<uint8_t>(c.g * a * 255.0f + p[1] * k + 0.5f);
    p[2] = static_cast<uint8_t>(c.b * a * 255.0f + p[2] * k + 0.5f);
    p[3] = static_cast<uint8_t>(a * 255.0f + p[3] * k + 0.5f);
}

void Canvas::backdrop(Color top, Color bottom, float cx, float cy, float radius, Color light) {
    for (int y = cy0_; y < cy1_; ++y) {
        const float t = h_ > 1 ? static_cast<float>(y) / (h_ - 1) : 0.0f;
        const float r0 = top.r + (bottom.r - top.r) * t;
        const float g0 = top.g + (bottom.g - top.g) * t;
        const float b0 = top.b + (bottom.b - top.b) * t;
        for (int x = cx0_; x < cx1_; ++x) {
            const float dx = (x - cx) / radius, dy = (y - cy) / radius;
            const float d2 = dx * dx + dy * dy;
            const float f = d2 < 1.0f ? (1.0f - d2) * (1.0f - d2) * light.a : 0.0f;
            // Very light ordered dither: only ~0.25 LSB to soften gradient banding without grain.
            const float n = 0.5f + 0.25f * dither(x, y);
            uint8_t* p = &px_[(static_cast<size_t>(y) * w_ + x) * 4];
            p[0] = static_cast<uint8_t>(std::min(255.0f, (r0 + (light.r - r0) * f) * 255.0f + n));
            p[1] = static_cast<uint8_t>(std::min(255.0f, (g0 + (light.g - g0) * f) * 255.0f + n));
            p[2] = static_cast<uint8_t>(std::min(255.0f, (b0 + (light.b - b0) * f) * 255.0f + n));
            p[3] = 255;
        }
    }
}

void Canvas::round_rect(const RectF& r, float radius, Color left, Color right) {
    radius = std::min({radius, r.w / 2, r.h / 2});
    const int x0 = std::max(cx0_, static_cast<int>(std::floor(r.x - 1)));
    const int x1 = std::min(cx1_, static_cast<int>(std::ceil(r.right() + 1)));
    const int y0 = std::max(cy0_, static_cast<int>(std::floor(r.y - 1)));
    const int y1 = std::min(cy1_, static_cast<int>(std::ceil(r.bottom() + 1)));
    const bool flat = left.r == right.r && left.g == right.g && left.b == right.b && left.a == right.a;
    const bool solid = flat && left.a >= 1.0f;
    const uint8_t fill[4] = {static_cast<uint8_t>(left.r * 255.0f + 0.5f), static_cast<uint8_t>(left.g * 255.0f + 0.5f),
                             static_cast<uint8_t>(left.b * 255.0f + 0.5f), 255};
    for (int y = y0; y < y1; ++y) {
        const Span in = inner_span(r, radius, 1.0f, y);
        const int s0 = std::clamp(in.first, x0, x1), s1 = std::clamp(in.last, s0, x1);
        for (int x = x0; x < x1; ++x) {
            if (x == s0 && s1 > s0) {
                if (solid) {
                    uint8_t* p = &px_[(static_cast<size_t>(y) * w_ + s0) * 4];
                    for (int n = s1 - s0; n > 0; --n, p += 4) std::memcpy(p, fill, 4);
                    x = s1 - 1;
                    continue;
                }
                if (flat) {
                    for (; x < s1; ++x) blend(x, y, left, 1.0f);
                    --x;
                    continue;
                }
            }
            const float cov = x >= s0 && x < s1 ? 1.0f : coverage(round_rect_distance(x + 0.5f, y + 0.5f, r, radius));
            if (cov <= 0.0f) continue;
            const float t = std::clamp((x + 0.5f - r.x) / r.w, 0.0f, 1.0f);
            blend(x, y, {left.r + (right.r - left.r) * t, left.g + (right.g - left.g) * t,
                         left.b + (right.b - left.b) * t, left.a + (right.a - left.a) * t}, cov);
        }
    }
}

void Canvas::round_rect_stroke(const RectF& r, float radius, float width, Color c) {
    // The stroke lies inside the rectangle.
    radius = std::min({radius, r.w / 2, r.h / 2});
    const int x0 = std::max(cx0_, static_cast<int>(std::floor(r.x - 1)));
    const int x1 = std::min(cx1_, static_cast<int>(std::ceil(r.right() + 1)));
    const int y0 = std::max(cy0_, static_cast<int>(std::floor(r.y - 1)));
    const int y1 = std::min(cy1_, static_cast<int>(std::ceil(r.bottom() + 1)));
    for (int y = y0; y < y1; ++y) {
        const Span hollow = inner_span(r, radius, width + 1.0f, y);
        for (int x = x0; x < x1; ++x) {
            if (x == hollow.first && hollow.last > x) x = hollow.last;
            if (x >= x1) break;
            const float d = round_rect_distance(x + 0.5f, y + 0.5f, r, radius);
            blend(x, y, c, coverage(std::fabs(d + width / 2) - width / 2));
        }
    }
}

void Canvas::circle(float cx, float cy, float radius, Color c) {
    round_rect({cx - radius, cy - radius, radius * 2, radius * 2}, radius, c);
}

void Canvas::line(float ax, float ay, float bx, float by, float width, Color c) {
    const float h = width / 2;
    const int x0 = std::max(cx0_, static_cast<int>(std::floor(std::min(ax, bx) - h - 1)));
    const int x1 = std::min(cx1_, static_cast<int>(std::ceil(std::max(ax, bx) + h + 1)));
    const int y0 = std::max(cy0_, static_cast<int>(std::floor(std::min(ay, by) - h - 1)));
    const int y1 = std::min(cy1_, static_cast<int>(std::ceil(std::max(ay, by) + h + 1)));
    const float dx = bx - ax, dy = by - ay;
    const float len2 = dx * dx + dy * dy;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const float px = x + 0.5f - ax, py = y + 0.5f - ay;
            const float t = len2 > 0 ? std::clamp((px * dx + py * dy) / len2, 0.0f, 1.0f) : 0.0f;
            const float ex = px - dx * t, ey = py - dy * t;
            blend(x, y, c, coverage(std::sqrt(ex * ex + ey * ey) - h));
        }
    }
}

void Canvas::text(Font& f, const std::string& utf8, float x, float baseline, float size, Color c,
                  bool bold, Align align) {
    if (align != Align::Left) {
        const float w = f.measure(utf8, size, bold);
        x -= align == Align::Center ? w / 2 : w;
    }
    const int by = static_cast<int>(std::lround(baseline));
    for (uint32_t cp : utf8_decode(utf8)) {
        const Font::Glyph& g = f.glyph(cp, size, bold);
        const int gx = static_cast<int>(std::lround(x)) + g.left;
        const int gy = by - g.top;
        for (int row = std::max(0, cy0_ - gy); row < g.h && gy + row < cy1_; ++row) {
            for (int col = std::max(0, cx0_ - gx); col < g.w && gx + col < cx1_; ++col) {
                const uint8_t v = g.cov[static_cast<size_t>(row) * g.w + col];
                if (v) blend(gx + col, gy + row, c, v / 255.0f);
            }
        }
        x += g.advance;
    }
}

} // namespace carplay
