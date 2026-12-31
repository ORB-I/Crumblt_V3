#include "crumblt/core/gui_render.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <GL/gl.h>
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#else
#include <GL/gl.h>
#endif
#include "stb_image.h"

namespace crumblt::gui {

// ---- M6 world-space FBO support -------------------------------------------

namespace {

#ifdef _WIN32
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
#ifndef GL_FRAMEBUFFER_BINDING
#define GL_FRAMEBUFFER_BINDING 0x8CA6
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
typedef void (APIENTRY *GuiPFNGenFramebuffers)(GLsizei, GLuint*);
typedef void (APIENTRY *GuiPFNBindFramebuffer)(GLenum, GLuint);
typedef void (APIENTRY *GuiPFNFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (APIENTRY *GuiPFNCheckFramebufferStatus)(GLenum);
typedef void (APIENTRY *GuiPFNDeleteFramebuffers)(GLsizei, const GLuint*);

void* gui_gl_proc(const char* name) {
    typedef void* (WINAPI *PFNSDLGETPROC)(const char*);
    static PFNSDLGETPROC sdl_get = nullptr;
    static bool sdl_tried = false;
    if (!sdl_tried) {
        sdl_tried = true;
        HMODULE sdl = GetModuleHandleA("SDL3.dll");
        if (sdl) sdl_get = reinterpret_cast<PFNSDLGETPROC>(GetProcAddress(sdl, "SDL_GL_GetProcAddress"));
    }
    if (sdl_get) {
        void* p = sdl_get(name);
        if (p) return p;
    }
    void* wp = reinterpret_cast<void*>(wglGetProcAddress(name));
    if (wp) return wp;
    HMODULE opengl = GetModuleHandleA("opengl32.dll");
    if (!opengl) opengl = LoadLibraryA("opengl32.dll");
    if (opengl) return reinterpret_cast<void*>(GetProcAddress(opengl, name));
    return nullptr;
}

struct GuiFboApi {
    GuiPFNGenFramebuffers gen_fbo{nullptr};
    GuiPFNBindFramebuffer bind_fbo{nullptr};
    GuiPFNFramebufferTexture2D fbo_tex{nullptr};
    GuiPFNCheckFramebufferStatus check_fbo{nullptr};
    GuiPFNDeleteFramebuffers del_fbo{nullptr};
    bool ok{false};
    GuiFboApi() {
        gen_fbo = reinterpret_cast<GuiPFNGenFramebuffers>(gui_gl_proc("glGenFramebuffers"));
        bind_fbo = reinterpret_cast<GuiPFNBindFramebuffer>(gui_gl_proc("glBindFramebuffer"));
        fbo_tex = reinterpret_cast<GuiPFNFramebufferTexture2D>(gui_gl_proc("glFramebufferTexture2D"));
        check_fbo = reinterpret_cast<GuiPFNCheckFramebufferStatus>(gui_gl_proc("glCheckFramebufferStatus"));
        del_fbo = reinterpret_cast<GuiPFNDeleteFramebuffers>(gui_gl_proc("glDeleteFramebuffers"));
        ok = gen_fbo && bind_fbo && fbo_tex && check_fbo && del_fbo;
    }
};

GuiFboApi& gui_fbo_api() {
    static GuiFboApi api;
    return api;
}
#endif

struct GWVec3 {
    float x{0.0f}, y{0.0f}, z{0.0f};
};
GWVec3 gw_add(GWVec3 a, GWVec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
GWVec3 gw_sub(GWVec3 a, GWVec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
GWVec3 gw_mul(GWVec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float gw_dot(GWVec3 a, GWVec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
// Rotate vector v by quaternion (w,x,y,z).
GWVec3 gw_rot(float w, float x, float y, float z, GWVec3 v) {
    // t = 2 * cross(q.xyz, v); v' = v + w*t + cross(q.xyz, t)
    const GWVec3 q{x, y, z};
    const GWVec3 t{2.0f * (q.y * v.z - q.z * v.y), 2.0f * (q.z * v.x - q.x * v.z), 2.0f * (q.x * v.y - q.y * v.x)};
    return {v.x + w * t.x + (q.y * t.z - q.z * t.y), v.y + w * t.y + (q.z * t.x - q.x * t.z),
            v.z + w * t.z + (q.x * t.y - q.y * t.x)};
}
GWVec3 gw_norm(GWVec3 v) {
    const float l = std::sqrt(gw_dot(v, v));
    return l > 1e-6f ? GWVec3{v.x / l, v.y / l, v.z / l} : GWVec3{0.0f, 0.0f, -1.0f};
}

std::string gw_lower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

struct GWQuad {
    GLuint tex{0};
    GLuint fbo{0};
    GWVec3 center{};
    GWVec3 right{};
    GWVec3 up{};
    float half_w{0.5f};
    float half_h{0.5f};
    float alpha{1.0f};
    bool always_on_top{false};
    int display_order{0};
};

} // namespace

// ---- Bitmap font ---------------------------------------------------------

namespace {

// Original 3x5 pixel font, one 15-character string per printable ASCII
// codepoint (32..126): five rows of three columns, '#' = ink. Lowercase
// letters reuse the uppercase glyphs (gui_font_codepoint folds them), so the
// lowercase slots below are intentionally blank and never rasterised.
const char* const kGlyphBits[95] = {
    /* 32 sp */ "   " "   " "   " "   " "   ",
    /* 33 !  */ ".#." ".#." ".#." "..." ".#.",
    /* 34 "  */ "#.#" "#.#" "..." "..." "...",
    /* 35 #  */ "#.#" "###" "#.#" "###" "#.#",
    /* 36 $  */ ".##" "#.#" ".#." "#.#" "##.",
    /* 37 pct*/ "#.#" "..#" ".#." "#.." "#.#",
    /* 38 &  */ ".#." "#.#" ".#." "#.#" ".##",
    /* 39 apo*/ ".#." ".#." "..." "..." "...",
    /* 40 (  */ "..#" ".#." ".#." ".#." "..#",
    /* 41 )  */ "#.." ".#." ".#." ".#." "#..",
    /* 42 *  */ "..." "#.#" ".#." "#.#" "...",
    /* 43 +  */ "..." ".#." "###" ".#." "...",
    /* 44 ,  */ "..." "..." "..." ".#." "#..",
    /* 45 -  */ "..." "..." "###" "..." "...",
    /* 46 .  */ "..." "..." "..." "..." ".#.",
    /* 47 /  */ "..#" "..#" ".#." "#.." "#..",
    /* 48 0  */ "###" "#.#" "#.#" "#.#" "###",
    /* 49 1  */ ".#." "##." ".#." ".#." "###",
    /* 50 2  */ "###" "..#" "###" "#.." "###",
    /* 51 3  */ "###" "..#" ".##" "..#" "###",
    /* 52 4  */ "#.#" "#.#" "###" "..#" "..#",
    /* 53 5  */ "###" "#.." "###" "..#" "###",
    /* 54 6  */ "###" "#.." "###" "#.#" "###",
    /* 55 7  */ "###" "..#" ".#." ".#." ".#.",
    /* 56 8  */ "###" "#.#" "###" "#.#" "###",
    /* 57 9  */ "###" "#.#" "###" "..#" "###",
    /* 58 :  */ "..." ".#." "..." ".#." "...",
    /* 59 ;  */ "..." ".#." "..." ".#." "#..",
    /* 60 <  */ "..#" ".#." "#.." ".#." "..#",
    /* 61 =  */ "..." "###" "..." "###" "...",
    /* 62 >  */ "#.." ".#." "..#" ".#." "#..",
    /* 63 ?  */ "###" "..#" ".#." "..." ".#.",
    /* 64 @  */ "###" "#.#" "###" "#.." "###",
    /* 65 A  */ ".#." "#.#" "###" "#.#" "#.#",
    /* 66 B  */ "##." "#.#" "##." "#.#" "##.",
    /* 67 C  */ ".##" "#.." "#.." "#.." ".##",
    /* 68 D  */ "##." "#.#" "#.#" "#.#" "##.",
    /* 69 E  */ "###" "#.." "##." "#.." "###",
    /* 70 F  */ "###" "#.." "##." "#.." "#..",
    /* 71 G  */ ".##" "#.." "#.#" "#.#" ".##",
    /* 72 H  */ "#.#" "#.#" "###" "#.#" "#.#",
    /* 73 I  */ "###" ".#." ".#." ".#." "###",
    /* 74 J  */ "..#" "..#" "..#" "#.#" ".#.",
    /* 75 K  */ "#.#" "#.#" "##." "#.#" "#.#",
    /* 76 L  */ "#.." "#.." "#.." "#.." "###",
    /* 77 M  */ "#.#" "###" "###" "#.#" "#.#",
    /* 78 N  */ "##." "#.#" "#.#" "#.#" "#.#",
    /* 79 O  */ ".#." "#.#" "#.#" "#.#" ".#.",
    /* 80 P  */ "##." "#.#" "##." "#.." "#..",
    /* 81 Q  */ ".#." "#.#" "#.#" "###" ".##",
    /* 82 R  */ "##." "#.#" "##." "#.#" "#.#",
    /* 83 S  */ ".##" "#.." ".#." "..#" "##.",
    /* 84 T  */ "###" ".#." ".#." ".#." ".#.",
    /* 85 U  */ "#.#" "#.#" "#.#" "#.#" "###",
    /* 86 V  */ "#.#" "#.#" "#.#" "#.#" ".#.",
    /* 87 W  */ "#.#" "#.#" "###" "###" "#.#",
    /* 88 X  */ "#.#" "#.#" ".#." "#.#" "#.#",
    /* 89 Y  */ "#.#" "#.#" ".#." ".#." ".#.",
    /* 90 Z  */ "###" "..#" ".#." "#.." "###",
    /* 91 [  */ ".##" ".#." ".#." ".#." ".##",
    /* 92 bsl*/ "#.." "#.." ".#." "..#" "..#",
    /* 93 ]  */ "##." ".#." ".#." ".#." "##.",
    /* 94 ^  */ ".#." "#.#" "..." "..." "...",
    /* 95 _  */ "..." "..." "..." "..." "###",
    /* 96 tic*/ "#.." ".#." "..." "..." "...",
    /* 97 a  */ "   " "   " "   " "   " "   ",
    /* 98 b  */ "   " "   " "   " "   " "   ",
    /* 99 c  */ "   " "   " "   " "   " "   ",
    /*100 d  */ "   " "   " "   " "   " "   ",
    /*101 e  */ "   " "   " "   " "   " "   ",
    /*102 f  */ "   " "   " "   " "   " "   ",
    /*103 g  */ "   " "   " "   " "   " "   ",
    /*104 h  */ "   " "   " "   " "   " "   ",
    /*105 i  */ "   " "   " "   " "   " "   ",
    /*106 j  */ "   " "   " "   " "   " "   ",
    /*107 k  */ "   " "   " "   " "   " "   ",
    /*108 l  */ "   " "   " "   " "   " "   ",
    /*109 m  */ "   " "   " "   " "   " "   ",
    /*110 n  */ "   " "   " "   " "   " "   ",
    /*111 o  */ "   " "   " "   " "   " "   ",
    /*112 p  */ "   " "   " "   " "   " "   ",
    /*113 q  */ "   " "   " "   " "   " "   ",
    /*114 r  */ "   " "   " "   " "   " "   ",
    /*115 s  */ "   " "   " "   " "   " "   ",
    /*116 t  */ "   " "   " "   " "   " "   ",
    /*117 u  */ "   " "   " "   " "   " "   ",
    /*118 v  */ "   " "   " "   " "   " "   ",
    /*119 w  */ "   " "   " "   " "   " "   ",
    /*120 x  */ "   " "   " "   " "   " "   ",
    /*121 y  */ "   " "   " "   " "   " "   ",
    /*122 z  */ "   " "   " "   " "   " "   ",
    /*123 {  */ "..#" ".#." "##." ".#." "..#",
    /*124 |  */ ".#." ".#." ".#." ".#." ".#.",
    /*125 }  */ "#.." ".#." ".##" ".#." "#..",
    /*126 ~  */ "..." ".##" "##." "..." "...",
};

} // namespace

uint32_t gui_font_codepoint(uint32_t cp) {
    if (cp >= 'a' && cp <= 'z') cp = cp - 'a' + 'A';
    if (cp < 32 || cp > 126) return '?';
    return cp;
}

int gui_font_atlas_index(uint32_t cp) {
    const uint32_t mapped = gui_font_codepoint(cp);
    if (mapped < 32 || mapped > 126) return '?' - 32;
    return static_cast<int>(mapped - 32);
}

const char* gui_font_glyph_rows(uint32_t mapped_codepoint) {
    const int idx = gui_font_atlas_index(mapped_codepoint);
    if (idx < 0 || idx >= 95) return kGlyphBits['?' - 32];
    return kGlyphBits[idx];
}

std::vector<uint8_t> build_gui_font_atlas() {
    const int aw = kGuiFontAtlasCols * kGuiFontCellW;
    const int ah = kGuiFontAtlasRows * kGuiFontCellH;
    std::vector<uint8_t> px(static_cast<size_t>(aw) * static_cast<size_t>(ah), 0);
    // Glyph pixels: 3x5 font scaled 2x -> 6x10, centred in the 11x20 cell so
    // the ink box has a 2px horizontal and 5px vertical margin.
    const int scale = 2;
    const int gx0 = (kGuiFontCellW - 3 * scale) / 2;
    const int gy0 = (kGuiFontCellH - 5 * scale) / 2;
    for (uint32_t cp = 32; cp <= 126; ++cp) {
        const int idx = gui_font_atlas_index(cp);
        if (idx < 0 || idx >= 95) continue;
        const int cx = (idx % kGuiFontAtlasCols) * kGuiFontCellW;
        const int cy = (idx / kGuiFontAtlasCols) * kGuiFontCellH;
        const char* bits = (cp >= 'a' && cp <= 'z') ? kGlyphBits[gui_font_codepoint(cp) - 32] : kGlyphBits[idx];
        for (int r = 0; r < 5; ++r) {
            for (int c = 0; c < 3; ++c) {
                if (bits[r * 3 + c] != '#') continue;
                for (int sy = 0; sy < scale; ++sy) {
                    for (int sx = 0; sx < scale; ++sx) {
                        const int x = cx + gx0 + c * scale + sx;
                        const int y = cy + gy0 + r * scale + sy;
                        px[static_cast<size_t>(y) * aw + x] = 255;
                    }
                }
            }
        }
    }
    // White cell (index kGuiFontWhiteCell = 95): every texel opaque.
    {
        const int cx = (kGuiFontWhiteCell % kGuiFontAtlasCols) * kGuiFontCellW;
        const int cy = (kGuiFontWhiteCell / kGuiFontAtlasCols) * kGuiFontCellH;
        for (int y = 0; y < kGuiFontCellH; ++y)
            for (int x = 0; x < kGuiFontCellW; ++x)
                px[static_cast<size_t>(cy + y) * aw + (cx + x)] = 255;
    }
    return px;
}

// ---- Display list ---------------------------------------------------------

namespace {

struct StyleCp {
    uint32_t cp{0};
    bool bold{false};
    bool italic{false};
    bool underline{false};
    bool has_color{false};
    GuiColor3 color{1.0f, 1.0f, 1.0f};
};
struct StyledLine {
    std::vector<StyleCp> cps;
    std::vector<float> xs; // x offset relative to line start
    float width{0.0f};
};
struct StyledTextLayout {
    std::vector<StyledLine> lines;
    float width{0.0f};
    float height{0.0f};
    float line_h{0.0f};
};

float text_advance(uint32_t cp, float em) {
    return cp < 0x80 ? 0.55f * em : 1.0f * em;
}

std::vector<std::vector<StyleCp>> split_paragraphs(const std::string& text, bool rich, GuiColor3 base) {
    std::vector<std::vector<StyleCp>> paras(1);
    auto push_run = [&](const std::string& seg, bool bold, bool italic, bool underline, bool has_color,
                        GuiColor3 color) {
        for (uint32_t cp : utf8_codepoints(seg)) {
            if (cp == '\n') {
                paras.emplace_back();
                continue;
            }
            StyleCp s;
            s.cp = cp;
            s.bold = bold;
            s.italic = italic;
            s.underline = underline;
            s.has_color = has_color;
            s.color = color;
            paras.back().push_back(s);
        }
    };
    if (rich) {
        const RichTextResult rt = parse_rich_text(text, false);
        for (const auto& run : rt.runs) {
            push_run(run.text, run.bold, run.italic, run.underline, run.has_color, run.color);
        }
    } else {
        push_run(text, false, false, false, false, base);
    }
    return paras;
}

// Mirrors measure_text_size() tokenisation exactly so line count and widths
// agree with layout / AutomaticSize.
StyledTextLayout build_styled_text_layout(const std::vector<std::vector<StyleCp>>& paras, float em, bool wrapped,
                                          float wrap_width, float line_h) {
    StyledTextLayout out;
    out.line_h = line_h;
    const bool do_wrap = wrapped && std::isfinite(wrap_width) && wrap_width > 0.0f;
    out.lines.emplace_back();
    auto place = [&](const StyleCp& s, float& line_w) {
        StyledLine& ln = out.lines.back();
        ln.xs.push_back(line_w);
        ln.cps.push_back(s);
        line_w += text_advance(s.cp, em);
    };
    for (size_t pi = 0; pi < paras.size(); ++pi) {
        const auto& para = paras[pi];
        if (pi > 0) out.lines.emplace_back();
        float line_w = 0.0f;
        if (!do_wrap) {
            for (const auto& s : para) place(s, line_w);
            out.lines.back().width = line_w;
            continue;
        }
        size_t idx = 0;
        const float space_w = text_advance(' ', em);
        while (idx < para.size()) {
            if (para[idx].cp == ' ') {
                if (line_w + space_w > wrap_width && line_w > 0.0f) {
                    out.lines.back().width = line_w;
                    out.lines.emplace_back();
                    line_w = 0.0f;
                } else {
                    place(para[idx], line_w);
                }
                ++idx;
                continue;
            }
            size_t end = idx;
            float word_w = 0.0f;
            while (end < para.size() && para[end].cp != ' ') {
                word_w += text_advance(para[end].cp, em);
                ++end;
            }
            if (line_w > 0.0f && line_w + word_w > wrap_width) {
                out.lines.back().width = line_w;
                out.lines.emplace_back();
                line_w = 0.0f;
            }
            if (word_w <= wrap_width) {
                for (size_t k = idx; k < end; ++k) place(para[k], line_w);
            } else {
                for (size_t k = idx; k < end; ++k) {
                    const float cw = text_advance(para[k].cp, em);
                    if (line_w > 0.0f && line_w + cw > wrap_width) {
                        out.lines.back().width = line_w;
                        out.lines.emplace_back();
                        line_w = 0.0f;
                    }
                    place(para[k], line_w);
                }
            }
            idx = end;
        }
        out.lines.back().width = line_w;
    }
    if (out.lines.empty()) out.lines.emplace_back();
    float max_w = 0.0f;
    for (const auto& ln : out.lines) max_w = std::max(max_w, ln.width);
    out.width = do_wrap ? std::min(max_w, wrap_width) : max_w;
    out.height = static_cast<float>(out.lines.size()) * line_h;
    return out;
}

std::string lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
            out += buf;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string num3(float v) {
    if (!std::isfinite(v)) v = 0.0f;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.3f", static_cast<double>(v));
    std::string s(buf);
    if (s == "-0.000") s = "0.000";
    return s;
}

const char* primitive_kind_name(GuiPrimitiveKind k) {
    switch (k) {
        case GuiPrimitiveKind::Rect: return "rect";
        case GuiPrimitiveKind::RoundedRect: return "rounded_rect";
        case GuiPrimitiveKind::Border: return "border";
        case GuiPrimitiveKind::Glyph: return "glyph";
        case GuiPrimitiveKind::TextRule: return "text_rule";
        case GuiPrimitiveKind::Image: return "image";
    }
    return "rect";
}

bool parse_slice_center(const std::string& s, float& x0, float& y0, float& x1, float& y1) {
    std::vector<float> vals;
    const char* p = s.c_str();
    while (*p) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        char* end = nullptr;
        const double v = std::strtod(p, &end);
        if (end == p || !std::isfinite(v)) return false;
        vals.push_back(static_cast<float>(v));
        p = end;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == ',') ++p;
        else if (*p) return false;
        if (vals.size() > 4) return false;
    }
    if (vals.size() != 4) return false;
    x0 = vals[0]; y0 = vals[1]; x1 = vals[2]; y1 = vals[3];
    return true;
}

} // namespace

namespace {

GuiDisplayList build_display_list_from_layout(const GuiDocument& doc, const GuiLayout& layout, uint32_t pressed,
                                              uint32_t focused, const GuiRenderOptions& options) {
    GuiDisplayList list;
    list.viewport = layout.viewport;
    GuiDisplayListStats& st = list.stats;
    std::unordered_set<std::string> seen_images;
    std::unordered_set<std::string> seen_missing;

    auto base_alpha = [](double transparency) -> float {
        if (!std::isfinite(transparency)) return 1.0f;
        return 1.0f - static_cast<float>(std::clamp(transparency, 0.0, 1.0));
    };

    for (uint32_t id : layout.draw_order) {
        const GuiLayoutEntry* e = layout.find(id);
        if (!e) continue;
        ++st.elements_visited;
        if (!e->visible) {
            ++st.elements_skipped_hidden;
            continue;
        }
        if (e->clip_active && gui_rect_empty(e->clip_rect)) {
            ++st.elements_skipped_hidden;
            continue;
        }
        const GuiNode* node = doc.find(id);
        if (!node) continue;
        ++st.elements_drawn;
        if (e->clip_active) ++st.clipped;

        const bool has_rotation = std::isfinite(e->rotation) && std::fmod(e->rotation, 360.0f) != 0.0f;
        auto make_prim = [&](GuiPrimitiveKind kind) {
            GuiPrimitive p;
            p.kind = kind;
            p.node_id = id;
            p.rotation = has_rotation ? e->rotation : 0.0f;
            p.pivot = e->pivot;
            p.clip_active = e->clip_active;
            p.clip_rect = e->clip_rect;
            return p;
        };

        const GuiRect r = e->rect;
        const GuiColor3 bg = doc.get_color(id, "BackgroundColor3");
        float bg_alpha = base_alpha(doc.get_number(id, "BackgroundTransparency", 0.0));
        if (node->cls == GuiClass::CanvasGroup) {
            bg_alpha *= base_alpha(doc.get_number(id, "Transparency", 0.0));
        }
        GuiColor3 bg_color = bg;
        if (gui_class_is_button(node->cls) && doc.get_bool(id, "AutoButtonColor", true) &&
            pressed == id) {
            bg_color.r *= 0.8f;
            bg_color.g *= 0.8f;
            bg_color.b *= 0.8f;
        }

        // Corner radius (UDim resolved against the shorter side).
        GuiValue crv = doc.get_property(id, "CornerRadius");
        float radius = 0.0f;
        if (crv.kind == PropKind::UDim) {
            const float s = crv.u.scale * std::min(r.w, r.h) + crv.u.offset;
            if (std::isfinite(s) && s > 0.0f) radius = std::min(s, 0.5f * std::min(r.w, r.h));
        }

        // Background.
        if (bg_alpha > 0.0f && r.w > 0.0f && r.h > 0.0f) {
            if (radius >= 0.5f) {
                GuiPrimitive p = make_prim(GuiPrimitiveKind::RoundedRect);
                p.rect = r;
                p.color = bg_color;
                p.alpha = bg_alpha;
                p.radius = radius;
                list.primitives.push_back(p);
                ++st.rounded;
            } else {
                GuiPrimitive p = make_prim(GuiPrimitiveKind::Rect);
                p.rect = r;
                p.color = bg_color;
                p.alpha = bg_alpha;
                list.primitives.push_back(p);
            }
        }

        // Border.
        const double bw_raw = doc.get_number(id, "BorderSizePixel", 1.0);
        const float bw = std::isfinite(bw_raw)
            ? static_cast<float>(std::clamp(bw_raw, 0.0, static_cast<double>(std::min(r.w, r.h)) * 0.5))
            : 0.0f;
        if (bw > 0.0f && r.w > 0.0f && r.h > 0.0f) {
            GuiPrimitive p = make_prim(GuiPrimitiveKind::Border);
            p.rect = r;
            p.color = doc.get_color(id, "BorderColor3");
            p.alpha = 1.0f;
            p.border_width = bw;
            p.radius = radius;
            list.primitives.push_back(p);
            ++st.borders;
        }

        // Image contents (ImageLabel / ImageButton).
        if (gui_class_is_image(node->cls) && options.draw_images) {
            const std::string path = doc.get_string(id, "Image", "");
            if (!path.empty()) {
                ++st.images;
                GuiPrimitive p = make_prim(GuiPrimitiveKind::Image);
                p.rect = r;
                p.color = doc.get_color(id, "ImageColor3");
                p.alpha = base_alpha(doc.get_number(id, "ImageTransparency", 0.0));
                p.image_path = path;
                const GuiVec2 off = doc.get_vec2(id, "ImageRectOffset");
                const GuiVec2 sz = doc.get_vec2(id, "ImageRectSize");
                p.image_rect_offset_x = std::isfinite(off.x) ? off.x : 0.0f;
                p.image_rect_offset_y = std::isfinite(off.y) ? off.y : 0.0f;
                p.image_rect_w = std::isfinite(sz.x) && sz.x > 0.0f ? sz.x : 0.0f;
                p.image_rect_h = std::isfinite(sz.y) && sz.y > 0.0f ? sz.y : 0.0f;
                p.scale_type = static_cast<int>(doc.get_number(id, "ScaleType", 0.0));
                float sx0 = 0, sy0 = 0, sx1 = 0, sy1 = 0;
                if (parse_slice_center(doc.get_string(id, "SliceCenter", "0,0,0,0"), sx0, sy0, sx1, sy1)) {
                    p.slice_l = std::max(0.0f, sx0);
                    p.slice_t = std::max(0.0f, sy0);
                    p.slice_r = std::max(0.0f, sx1);
                    p.slice_b = std::max(0.0f, sy1);
                }
                const double ss = doc.get_number(id, "SliceScale", 1.0);
                p.slice_scale =
                    std::isfinite(ss) && ss > 0.0 ? static_cast<float>(std::clamp(ss, 0.01, 100.0)) : 1.0f;

                bool missing = false;
                if (!gui_validate_image_path(path, nullptr)) missing = true;
                const size_t dot = path.find_last_of('.');
                const std::string ext = dot == std::string::npos ? std::string() : lower_ascii(path.substr(dot + 1));
                if (ext != "png" && ext != "jpg" && ext != "jpeg" && ext != "bmp") missing = true;
                if (!missing && seen_images.find(path) == seen_images.end()) {
                    if (seen_images.size() >= doc.limits.max_image_assets) missing = true;
                }
                if (!missing) {
                    if (seen_images.insert(path).second) {
                        ++st.images_unique;
                        st.image_paths.push_back(path);
                    }
                } else {
                    p.image_missing = true;
                    ++st.images_missing;
                    if (seen_missing.insert(path).second) st.missing_image_paths.push_back(path);
                }
                list.primitives.push_back(p);
            }
        }

        // Text contents (TextLabel / TextButton / TextBox).
        if (gui_class_is_text(node->cls) && options.draw_text) {
            ++st.text_elements;
            const GuiRect tr = e->content_rect;
            int fs = static_cast<int>(doc.get_number(id, "FontSize", 14.0));
            if (!std::isfinite(static_cast<double>(fs))) fs = 14;
            fs = std::clamp(fs, 1, 512);
            const float lh = static_cast<float>(std::clamp(doc.get_number(id, "LineHeight", 1.0), 0.1, 10.0));
            const bool rich = doc.get_bool(id, "RichText", false);
            const bool wrapped = doc.get_bool(id, "TextWrapped", false);
            const int align_x = static_cast<int>(doc.get_number(id, "TextXAlignment", 2.0));
            const int align_y = static_cast<int>(doc.get_number(id, "TextYAlignment", 1.0));
            const bool text_scaled = doc.get_bool(id, "TextScaled", false);
            const GuiColor3 base_color = doc.get_color(id, "TextColor3");
            const float text_alpha_base = base_alpha(doc.get_number(id, "TextTransparency", 0.0));
            std::string text = doc.get_string(id, "Text", "");
            bool use_placeholder = false;
            if (node->cls == GuiClass::TextBox && text.empty() && options.draw_placeholders) {
                const std::string ph = doc.get_string(id, "PlaceholderText", "");
                if (!ph.empty()) {
                    text = ph;
                    use_placeholder = true;
                }
            }
            const float text_alpha = text_alpha_base * (use_placeholder ? 0.5f : 1.0f);
            // MaxVisibleGraphemes: cut to the first N code points (no ellipsis).
            const double mvg_raw = doc.get_number(id, "MaxVisibleGraphemes", -1.0);
            if (std::isfinite(mvg_raw) && mvg_raw >= 0.0 && !text.empty()) {
                const std::vector<uint32_t> cps = utf8_codepoints(text);
                const size_t keep = std::min(cps.size(), static_cast<size_t>(mvg_raw));
                if (keep < cps.size()) {
                    std::string cut;
                    for (size_t i = 0; i < keep; ++i) {
                        const uint32_t cp = cps[i];
                        if (cp < 0x80) cut.push_back(static_cast<char>(cp));
                        else cut.push_back('?');
                    }
                    text = cut;
                }
            }
            auto make_layout = [&](int use_fs, const std::string& txt, bool do_wrap, float wrap_w) {
                auto paras = split_paragraphs(txt, rich, base_color);
                const float em = static_cast<float>(std::clamp(use_fs, 1, 512));
                return build_styled_text_layout(paras, em, do_wrap, wrap_w, 1.2f * em * lh);
            };
            const bool can_wrap = wrapped && tr.w > 0.0f;
            if (text_scaled && !text.empty()) {
                for (int iter = 0; iter < 12 && fs > 1; ++iter) {
                    const GuiVec2 measured = measure_text_size(text, fs, can_wrap, tr.w, lh);
                    const float sx = tr.w > 0.0f && measured.x > 0.0f ? tr.w / measured.x : 1.0f;
                    const float sy = tr.h > 0.0f && measured.y > 0.0f ? tr.h / measured.y : 1.0f;
                    const float f = std::min({1.0f, sx, sy});
                    if (f >= 0.999f) break;
                    const int next_fs = std::max(1, static_cast<int>(std::floor(static_cast<float>(fs) * f)));
                    if (next_fs >= fs) break;
                    fs = next_fs;
                }
            }
            // TextTruncate AtEnd (=1): trim until the single line plus "..."
            // fits the content width.
            if (!wrapped && static_cast<int>(doc.get_number(id, "TextTruncate", 0.0)) == 1 && tr.w > 0.0f &&
                !text.empty()) {
                const std::vector<uint32_t> cps = utf8_codepoints(text);
                auto build_n = [&](size_t n) {
                    std::string t;
                    for (size_t i = 0; i < n; ++i) {
                        const uint32_t cp = cps[i];
                        if (cp < 0x80) t.push_back(static_cast<char>(cp));
                        else t.push_back('?');
                    }
                    return t;
                };
                const float ell = measure_text_size("...", fs, false, 0.0f, lh).x;
                size_t n = cps.size();
                while (n > 0 && measure_text_size(build_n(n), fs, false, 0.0f, lh).x + ell > tr.w) --n;
                text = build_n(n) + "...";
            }

            StyledTextLayout block;
            const float em = static_cast<float>(std::clamp(fs, 1, 512));
            block.line_h = 1.2f * em * lh;
            if (!text.empty()) {
                block = make_layout(fs, text, can_wrap, tr.w);
            } else {
                block.lines.emplace_back();
                block.width = 0.0f;
                block.height = block.line_h;
            }
            float block_x = tr.x;
            if (align_x == enums::TextXAlignment_Center) block_x = tr.x + (tr.w - block.width) * 0.5f;
            else if (align_x == enums::TextXAlignment_Right) block_x = tr.x + tr.w - block.width;
            float block_y = tr.y;
            if (align_y == enums::TextYAlignment_Center) block_y = tr.y + (tr.h - block.height) * 0.5f;
            else if (align_y == enums::TextYAlignment_Bottom) block_y = tr.y + tr.h - block.height;

            const double stroke_t = doc.get_number(id, "TextStrokeThickness", 0.0);
            const float stroke_w = std::isfinite(stroke_t) ? static_cast<float>(std::clamp(stroke_t, 0.0, 4.0)) : 0.0f;
            const float stroke_alpha = base_alpha(doc.get_number(id, "TextStrokeTransparency", 1.0));
            const bool stroke_on = stroke_w > 0.0f && stroke_alpha > 0.0f;
            const GuiColor3 stroke_color = doc.get_color(id, "TextStrokeColor3");
            const float glyph_h = em;
            const float line_pad = (block.line_h - glyph_h) * 0.5f;

            for (size_t li = 0; li < block.lines.size(); ++li) {
                const StyledLine& line = block.lines[li];
                const float line_top = block_y + static_cast<float>(li) * block.line_h;
                const float glyph_top = line_top + line_pad;
                for (size_t ci = 0; ci < line.cps.size(); ++ci) {
                    const StyleCp& s = line.cps[ci];
                    if (s.cp == ' ') continue;
                    const float gx = block_x + line.xs[ci];
                    const float adv = text_advance(s.cp, em);
                    const GuiColor3 run_color = s.has_color ? s.color : base_color;
                    if (stroke_on) {
                        const float offs[4][2] = {{-stroke_w, 0.0f}, {stroke_w, 0.0f}, {0.0f, -stroke_w}, {0.0f, stroke_w}};
                        for (const auto& o : offs) {
                            GuiPrimitive gp = make_prim(GuiPrimitiveKind::Glyph);
                            gp.rect = GuiRect{gx + o[0], glyph_top + o[1], adv, glyph_h};
                            gp.codepoint = gui_font_codepoint(s.cp);
                            gp.font_size = em;
                            gp.color = stroke_color;
                            gp.alpha = stroke_alpha;
                            gp.bold = s.bold;
                            gp.italic = s.italic;
                            gp.underline = false;
                            list.primitives.push_back(gp);
                            ++st.glyphs;
                        }
                    }
                    if (s.underline) {
                        GuiPrimitive rule = make_prim(GuiPrimitiveKind::TextRule);
                        const float uy = glyph_top + glyph_h * 0.86f;
                        rule.rect = GuiRect{gx, uy, adv, std::max(1.0f, em * 0.08f)};
                        rule.color = run_color;
                        rule.alpha = text_alpha;
                        rule.font_size = em;
                        list.primitives.push_back(rule);
                    }
                    GuiPrimitive gp = make_prim(GuiPrimitiveKind::Glyph);
                    gp.rect = GuiRect{gx, glyph_top, adv, glyph_h};
                    gp.codepoint = gui_font_codepoint(s.cp);
                    gp.font_size = em;
                    gp.color = run_color;
                    gp.alpha = text_alpha;
                    gp.bold = s.bold;
                    gp.italic = s.italic;
                    gp.underline = s.underline;
                    list.primitives.push_back(gp);
                    ++st.glyphs;
                }
            }

            // TextBox caret at the end of the text (no selection model yet).
            if (node->cls == GuiClass::TextBox && options.draw_carets && focused == id &&
                doc.get_bool(id, "TextEditable", true)) {
                float caret_x = block_x;
                float caret_line = 0.0f;
                if (!use_placeholder && !block.lines.empty()) {
                    caret_x = block_x + block.lines.back().width;
                    caret_line = static_cast<float>(block.lines.size() - 1);
                }
                const float caret_top = block_y + caret_line * block.line_h + line_pad;
                GuiPrimitive caret = make_prim(GuiPrimitiveKind::TextRule);
                caret.rect = GuiRect{caret_x + 0.5f, caret_top, std::max(1.0f, em * 0.08f), glyph_h};
                caret.color = base_color;
                caret.alpha = text_alpha_base;
                caret.font_size = em;
                list.primitives.push_back(caret);
                (void)options.caret_blink_seconds;
            }
        }
    }
    return list;
}

} // namespace

GuiDisplayList build_gui_display_list(const GuiRuntime& runtime, const GuiRenderOptions& options) {
    return build_display_list_from_layout(runtime.document(), runtime.layout(), runtime.pressed(), runtime.focused(),
                                          options);
}

GuiDisplayList build_world_gui_display_list(const GuiDocument& doc, uint32_t world_id, float canvas_w,
                                            float canvas_h, const GuiRenderOptions& options) {
    const GuiLayout layout = compute_world_layout(doc, world_id, canvas_w, canvas_h);
    return build_display_list_from_layout(doc, layout, 0, 0, options);
}

size_t count_gui_draw_calls(const GuiDisplayList& list) {
    std::string current_key;
    size_t calls = 0;
    for (const auto& p : list.primitives) {
        if (p.clip_active && gui_rect_empty(p.clip_rect)) continue;
        std::string clip_key;
        if (p.clip_active) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "c:%d,%d,%d,%d", static_cast<int>(std::lround(p.clip_rect.x)),
                          static_cast<int>(std::lround(p.clip_rect.y)), static_cast<int>(std::lround(p.clip_rect.w)),
                          static_cast<int>(std::lround(p.clip_rect.h)));
            clip_key = buf;
        } else {
            clip_key = "full";
        }
        // Solid shapes sample the atlas white cell, so everything that is
        // not a loaded image shares the font atlas batch.
        const char* tex = "atlas";
        std::string image_key;
        if (p.kind == GuiPrimitiveKind::Image && !p.image_missing) {
            tex = "image";
            image_key = p.image_path;
        }
        std::string key = clip_key + "|" + tex + "|" + image_key;
        if (calls == 0 || key != current_key) {
            ++calls;
            current_key = key;
        }
    }
    return calls;
}

std::string GuiDisplayList::to_json() const {
    std::string out;
    out.reserve(256 + primitives.size() * 120);
    out += "{\"viewport\":{\"scale\":" + num3(viewport.scale) + ",\"offset_x\":" + num3(viewport.offset_x) +
           ",\"offset_y\":" + num3(viewport.offset_y) + ",\"virtual_w\":" + num3(viewport.virtual_w) +
           ",\"virtual_h\":" + num3(viewport.virtual_h) + "},\"stats\":{";
    auto field = [&](const char* name, size_t v, bool comma) {
        out += ",";
        (void)comma;
        out += "\"";
        out += name;
        out += "\":";
        out += std::to_string(v);
    };
    out += "\"elements_visited\":" + std::to_string(stats.elements_visited);
    field("elements_drawn", stats.elements_drawn, true);
    field("elements_skipped_hidden", stats.elements_skipped_hidden, true);
    field("text_elements", stats.text_elements, true);
    field("glyphs", stats.glyphs, true);
    field("images", stats.images, true);
    field("images_unique", stats.images_unique, true);
    field("images_missing", stats.images_missing, true);
    field("rounded", stats.rounded, true);
    field("borders", stats.borders, true);
    field("clipped", stats.clipped, true);
    field("primitive_count", primitives.size(), true);
    out += ",\"image_paths\":[";
    for (size_t i = 0; i < stats.image_paths.size(); ++i) {
        if (i) out += ",";
        out += "\"" + json_escape(stats.image_paths[i]) + "\"";
    }
    out += "],\"missing_image_paths\":[";
    for (size_t i = 0; i < stats.missing_image_paths.size(); ++i) {
        if (i) out += ",";
        out += "\"" + json_escape(stats.missing_image_paths[i]) + "\"";
    }
    out += "]},\"primitives\":[";
    for (size_t i = 0; i < primitives.size(); ++i) {
        const GuiPrimitive& p = primitives[i];
        if (i) out += ",";
        out += "{\"kind\":\"";
        out += primitive_kind_name(p.kind);
        out += "\",\"node\":" + std::to_string(p.node_id);
        out += ",\"rect\":[" + num3(p.rect.x) + "," + num3(p.rect.y) + "," + num3(p.rect.w) + "," + num3(p.rect.h) + "]";
        out += ",\"rotation\":" + num3(p.rotation);
        out += ",\"pivot\":[" + num3(p.pivot.x) + "," + num3(p.pivot.y) + "]";
        out += ",\"color\":[" + num3(p.color.r) + "," + num3(p.color.g) + "," + num3(p.color.b) + "]";
        out += ",\"alpha\":" + num3(p.alpha);
        if (p.kind == GuiPrimitiveKind::RoundedRect || p.kind == GuiPrimitiveKind::Border) {
            out += ",\"radius\":" + num3(p.radius);
        }
        if (p.kind == GuiPrimitiveKind::Border) out += ",\"border_width\":" + num3(p.border_width);
        if (p.kind == GuiPrimitiveKind::Glyph) {
            out += ",\"cp\":" + std::to_string(p.codepoint);
            out += ",\"font_size\":" + num3(p.font_size);
            std::string style;
            if (p.bold) style += "b";
            if (p.italic) style += "i";
            if (p.underline) style += "u";
            out += ",\"style\":\"" + style + "\"";
        }
        if (p.kind == GuiPrimitiveKind::Image) {
            out += ",\"path\":\"" + json_escape(p.image_path) + "\"";
            out += ",\"missing\":";
            out += p.image_missing ? "true" : "false";
            out += ",\"scale_type\":" + std::to_string(p.scale_type);
        }
        if (p.clip_active) {
            out += ",\"clip\":[" + num3(p.clip_rect.x) + "," + num3(p.clip_rect.y) + "," + num3(p.clip_rect.w) + "," +
                   num3(p.clip_rect.h) + "]";
        }
        out += "}";
    }
    out += "]}";
    return out;
}

// ---- GL painter -----------------------------------------------------------

namespace {

constexpr int kGuiMaxImageDim = 2048;

bool image_ext_allowed(const std::string& path) {
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) return false;
    const std::string ext = lower_ascii(path.substr(dot + 1));
    return ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "bmp";
}

struct VertexXf {
    float ox{0.0f}, oy{0.0f}, sc{1.0f};
    float rot{0.0f};
    float cs{1.0f}, sn{0.0f};
    float px{0.0f}, py{0.0f};
};

} // namespace

struct GuiRenderer::Impl {
    std::string asset_root;
    GLuint font_tex{0};
    struct CachedImage {
        GLuint tex{0};
        int w{0};
        int h{0};
        bool missing{false};
    };
    std::unordered_map<std::string, CachedImage> images;

    void release() {
        if (font_tex != 0) {
            glDeleteTextures(1, &font_tex);
            font_tex = 0;
        }
        for (auto& kv : images) {
            if (kv.second.tex != 0) glDeleteTextures(1, &kv.second.tex);
        }
        images.clear();
    }

    bool ensure_font() {
        if (font_tex != 0) return true;
        const std::vector<uint8_t> atlas = build_gui_font_atlas();
        const int aw = kGuiFontAtlasCols * kGuiFontCellW;
        const int ah = kGuiFontAtlasRows * kGuiFontCellH;
        glGenTextures(1, &font_tex);
        if (font_tex == 0) return false;
        glBindTexture(GL_TEXTURE_2D, font_tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, aw, ah, 0, GL_ALPHA, GL_UNSIGNED_BYTE, atlas.data());
        return true;
    }

    const CachedImage& image_for(const std::string& path) {
        auto it = images.find(path);
        if (it != images.end()) return it->second;
        CachedImage img;
        if (!gui_validate_image_path(path, nullptr) || !image_ext_allowed(path)) {
            img.missing = true;
            return images.emplace(path, img).first->second;
        }
        std::string full = path;
        if (!asset_root.empty()) {
            const char last = asset_root.back();
            if (last == '/' || last == '\\') full = asset_root + path;
            else full = asset_root + "/" + path;
        }
        int w = 0, h = 0, n = 0;
        stbi_uc* data = stbi_load(full.c_str(), &w, &h, &n, 4);
        if (!data || w <= 0 || h <= 0 || w > kGuiMaxImageDim || h > kGuiMaxImageDim) {
            if (data) stbi_image_free(data);
            img.missing = true;
            return images.emplace(path, img).first->second;
        }
        glGenTextures(1, &img.tex);
        if (img.tex != 0) {
            glBindTexture(GL_TEXTURE_2D, img.tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
            img.w = w;
            img.h = h;
        } else {
            img.missing = true;
        }
        stbi_image_free(data);
        return images.emplace(path, img).first->second;
    }

    size_t missing_count() const {
        size_t n = 0;
        for (const auto& kv : images) if (kv.second.missing) ++n;
        return n;
    }
};

GuiRenderer::GuiRenderer() : impl_(std::make_unique<Impl>()) {}
GuiRenderer::~GuiRenderer() { release(); }

void GuiRenderer::set_asset_root(const std::string& root) { impl_->asset_root = root; }
const std::string& GuiRenderer::asset_root() const { return impl_->asset_root; }
void GuiRenderer::release() { impl_->release(); }
size_t GuiRenderer::cached_image_count() const { return impl_->images.size(); }
size_t GuiRenderer::missing_image_count() const { return impl_->missing_count(); }

size_t GuiRenderer::draw(const GuiDisplayList& list, int width, int height) {
    return draw_in_rect(list, width, height, 0, 0, width, height);
}

size_t GuiRenderer::draw_in_rect(const GuiDisplayList& list, int width, int height,
                                 int offset_x, int offset_y, int target_width, int target_height) {
    if (width <= 0 || height <= 0 || list.primitives.empty()) return 0;
    if (target_width <= 0) target_width = width;
    if (target_height <= 0) target_height = height;
    if (offset_x < 0) offset_x = 0;
    if (offset_y < 0) offset_y = 0;
    Impl& im = *impl_;
    if (!im.ensure_font()) return 0;

    const GuiVirtualViewport& vp = list.viewport;
    const float ox = vp.offset_x;
    const float oy = vp.offset_y;
    const float sc = vp.scale;

    glPushAttrib(GL_ENABLE_BIT | GL_COLOR_BUFFER_BIT | GL_CURRENT_BIT | GL_TEXTURE_BIT | GL_SCISSOR_BIT |
                 GL_DEPTH_BUFFER_BIT | GL_LINE_BIT | GL_POLYGON_BIT | GL_TRANSFORM_BIT | GL_VIEWPORT_BIT);
    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadIdentity();
    glOrtho(0.0, static_cast<double>(width), static_cast<double>(height), 0.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadIdentity();

    glViewport(offset_x, target_height - offset_y - height, width, height);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_LIGHTING);
    glDisable(GL_FOG);
    glDisable(GL_ALPHA_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_SCISSOR_TEST);
    glDepthMask(GL_FALSE);
    glDisable(GL_TEXTURE_2D);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);

    bool batch_open = false;
    size_t batches = 0;
    GLuint cur_tex = 0;
    int cur_sc[4] = {-1, -1, -1, -1};

    auto flush = [&]() {
        if (batch_open) {
            glEnd();
            batch_open = false;
            ++batches;
        }
    };
    auto begin_batch = [&](GLuint tex, const int scissor[4]) {
        if (batch_open && tex == cur_tex && scissor[0] == cur_sc[0] && scissor[1] == cur_sc[1] &&
            scissor[2] == cur_sc[2] && scissor[3] == cur_sc[3]) {
            return;
        }
        flush();
        glScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
        if (tex != 0) {
            glEnable(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, tex);
        } else {
            glDisable(GL_TEXTURE_2D);
        }
        glBegin(GL_QUADS);
        batch_open = true;
        cur_tex = tex;
        cur_sc[0] = scissor[0];
        cur_sc[1] = scissor[1];
        cur_sc[2] = scissor[2];
        cur_sc[3] = scissor[3];
    };

    auto scissor_for = [&](const GuiPrimitive& p, int out[4]) -> bool {
        float x0 = 0.0f, y0 = 0.0f, x1 = vp.virtual_w, y1 = vp.virtual_h;
        if (p.clip_active) {
            const GuiRect& c = p.clip_rect;
            if (gui_rect_empty(c)) return false;
            x0 = std::max(x0, c.x);
            y0 = std::max(y0, c.y);
            x1 = std::min(x1, c.x + c.w);
            y1 = std::min(y1, c.y + c.h);
        }
        if (!(x1 > x0) || !(y1 > y0)) return false;
        const float dx0 = ox + x0 * sc;
        const float dx1 = ox + x1 * sc;
        const float dy0 = oy + y0 * sc;
        const float dy1 = oy + y1 * sc;
        int ix0 = static_cast<int>(std::floor(dx0 + 0.0001f));
        int ix1 = static_cast<int>(std::ceil(dx1 - 0.0001f));
        int iyt = static_cast<int>(std::floor(dy0 + 0.0001f));
        int iyb = static_cast<int>(std::ceil(dy1 - 0.0001f));
        ix0 = std::clamp(ix0, 0, width);
        ix1 = std::clamp(ix1, 0, width);
        iyt = std::clamp(iyt, 0, height);
        iyb = std::clamp(iyb, 0, height);
        if (ix1 <= ix0 || iyb <= iyt) return false;
        out[0] = offset_x + ix0;
        out[1] = target_height - (offset_y + iyb);
        out[2] = ix1 - ix0;
        out[3] = iyb - iyt;
        return true;
    };

    for (const GuiPrimitive& p : list.primitives) {
        int scissor[4];
        if (!scissor_for(p, scissor)) continue;

        // Resolve texture first (missing images fall back to solid placeholder).
        GLuint tex = 0;
        const Impl::CachedImage* img = nullptr;
        bool placeholder = false;
        if (p.kind == GuiPrimitiveKind::Image) {
            if (p.image_missing) {
                placeholder = true;
            } else {
                img = &im.image_for(p.image_path);
                if (img->missing || img->tex == 0) {
                    placeholder = true;
                    img = nullptr;
                } else {
                    tex = img->tex;
                }
            }
        }
        // Everything except loaded images samples the font atlas (glyphs use
        // their cell, solids the white cell), keeping the common UI in one batch.
        if (tex == 0) tex = im.font_tex;
        begin_batch(tex, scissor);

        VertexXf xf;
        xf.ox = ox;
        xf.oy = oy;
        xf.sc = sc;
        xf.rot = p.rotation;
        if (std::isfinite(xf.rot) && std::fmod(xf.rot, 360.0f) != 0.0f) {
            const float rad = xf.rot * 3.14159265358979323846f / 180.0f;
            xf.cs = std::cos(rad);
            xf.sn = std::sin(rad);
            xf.px = p.pivot.x;
            xf.py = p.pivot.y;
        } else {
            xf.rot = 0.0f;
        }
        auto vert = [&](float vx, float vy, float u, float v) {
            float rx = vx, ry = vy;
            if (xf.rot != 0.0f) {
                const float dx = vx - xf.px;
                const float dy = vy - xf.py;
                rx = xf.px + dx * xf.cs - dy * xf.sn;
                ry = xf.py + dx * xf.sn + dy * xf.cs;
            }
            glTexCoord2f(u, v);
            glVertex2f(xf.ox + rx * xf.sc, xf.oy + ry * xf.sc);
        };
        auto set_color = [&](const GuiColor3& c, float a) {
            glColor4f(std::clamp(c.r, 0.0f, 1.0f), std::clamp(c.g, 0.0f, 1.0f), std::clamp(c.b, 0.0f, 1.0f),
                      std::clamp(a, 0.0f, 1.0f));
        };
        // White atlas cell UVs for solid geometry.
        const float faw = static_cast<float>(kGuiFontAtlasCols * kGuiFontCellW);
        const float fah = static_cast<float>(kGuiFontAtlasRows * kGuiFontCellH);
        const float fcx = static_cast<float>((kGuiFontWhiteCell % kGuiFontAtlasCols) * kGuiFontCellW);
        const float fcy = static_cast<float>((kGuiFontWhiteCell / kGuiFontAtlasCols) * kGuiFontCellH);
        const float wu0 = (fcx + 2.0f) / faw;
        const float wv0 = (fcy + 2.0f) / fah;
        const float wu1 = (fcx + static_cast<float>(kGuiFontCellW) - 2.0f) / faw;
        const float wv1 = (fcy + static_cast<float>(kGuiFontCellH) - 2.0f) / fah;
        auto solid_quad = [&](float x, float y, float w, float h) {
            if (w <= 0.0f || h <= 0.0f) return;
            vert(x, y, wu0, wv0);
            vert(x + w, y, wu1, wv0);
            vert(x + w, y + h, wu1, wv1);
            vert(x, y + h, wu0, wv1);
        };
        auto tex_quad = [&](float x, float y, float w, float h, float u0, float v0, float u1, float v1) {
            if (w <= 0.0f || h <= 0.0f) return;
            vert(x, y, u0, v0);
            vert(x + w, y, u1, v0);
            vert(x + w, y + h, u1, v1);
            vert(x, y + h, u0, v1);
        };

        if (p.kind == GuiPrimitiveKind::Rect) {
            set_color(p.color, p.alpha);
            solid_quad(p.rect.x, p.rect.y, p.rect.w, p.rect.h);
        } else if (p.kind == GuiPrimitiveKind::RoundedRect) {
            const GuiRect& r = p.rect;
            const float rad = std::clamp(p.radius, 0.0f, 0.5f * std::min(r.w, r.h));
            set_color(p.color, p.alpha);
            if (rad < 0.5f) {
                solid_quad(r.x, r.y, r.w, r.h);
            } else {
                solid_quad(r.x + rad, r.y, r.w - 2.0f * rad, r.h);
                solid_quad(r.x, r.y + rad, rad, r.h - 2.0f * rad);
                solid_quad(r.x + r.w - rad, r.y + rad, rad, r.h - 2.0f * rad);
                const int K = 4;
                const float step = rad / static_cast<float>(K);
                for (int j = 0; j < K; ++j) {
                    const float depth = static_cast<float>(j + 1) * step;
                    const float inset = rad - std::sqrt(std::max(0.0f, 2.0f * rad * depth - depth * depth));
                    const float band = rad - inset;
                    const float y_top = r.y + static_cast<float>(j) * step;
                    const float y_bot = r.y + r.h - static_cast<float>(j + 1) * step;
                    // Top-left, top-right, bottom-left, bottom-right strips.
                    solid_quad(r.x + inset, y_top, band, step);
                    solid_quad(r.x + r.w - rad, y_top, band, step);
                    solid_quad(r.x + inset, y_bot, band, step);
                    solid_quad(r.x + r.w - rad, y_bot, band, step);
                }
            }
        } else if (p.kind == GuiPrimitiveKind::Border) {
            const GuiRect& r = p.rect;
            const float bw = std::clamp(p.border_width, 0.0f, 0.5f * std::min(r.w, r.h));
            if (bw > 0.0f) {
                set_color(p.color, p.alpha);
                solid_quad(r.x, r.y, r.w, bw);
                solid_quad(r.x, r.y + r.h - bw, r.w, bw);
                const float inner_h = r.h - 2.0f * bw;
                solid_quad(r.x, r.y + bw, bw, inner_h);
                solid_quad(r.x + r.w - bw, r.y + bw, bw, inner_h);
            }
        } else if (p.kind == GuiPrimitiveKind::Glyph) {
            const int idx = gui_font_atlas_index(p.codepoint);
            const float aw = static_cast<float>(kGuiFontAtlasCols * kGuiFontCellW);
            const float ah = static_cast<float>(kGuiFontAtlasRows * kGuiFontCellH);
            const float cx = static_cast<float>((idx % kGuiFontAtlasCols) * kGuiFontCellW);
            const float cy = static_cast<float>((idx / kGuiFontAtlasCols) * kGuiFontCellH);
            const float u0 = cx / aw;
            const float v0 = cy / ah;
            const float u1 = (cx + kGuiFontCellW) / aw;
            const float v1 = (cy + kGuiFontCellH) / ah;
            set_color(p.color, p.alpha);
            const GuiRect& r = p.rect;
            const float skew = p.italic ? p.font_size * 0.22f : 0.0f;
            auto glyph_quad = [&](float dx) {
                // Top edge sheared to the right for italics.
                vert(r.x + dx + skew, r.y, u0, v0);
                vert(r.x + r.w + dx + skew, r.y, u1, v0);
                vert(r.x + r.w + dx, r.y + r.h, u1, v1);
                vert(r.x + dx, r.y + r.h, u0, v1);
            };
            glyph_quad(0.0f);
            if (p.bold) glyph_quad(std::max(0.5f, p.font_size * 0.045f));
        } else if (p.kind == GuiPrimitiveKind::TextRule) {
            const float aw = static_cast<float>(kGuiFontAtlasCols * kGuiFontCellW);
            const float ah = static_cast<float>(kGuiFontAtlasRows * kGuiFontCellH);
            const float cx = static_cast<float>((kGuiFontWhiteCell % kGuiFontAtlasCols) * kGuiFontCellW);
            const float cy = static_cast<float>((kGuiFontWhiteCell / kGuiFontAtlasCols) * kGuiFontCellH);
            const float u0 = (cx + 2.0f) / aw;
            const float v0 = (cy + 2.0f) / ah;
            const float u1 = (cx + static_cast<float>(kGuiFontCellW) - 2.0f) / aw;
            const float v1 = (cy + static_cast<float>(kGuiFontCellH) - 2.0f) / ah;
            set_color(p.color, p.alpha);
            tex_quad(p.rect.x, p.rect.y, p.rect.w, p.rect.h, u0, v0, u1, v1);
        } else if (p.kind == GuiPrimitiveKind::Image) {
            if (placeholder) {
                // Missing/broken image: opaque placeholder box on the atlas batch.
                set_color(GuiColor3{0.42f, 0.42f, 0.48f}, 0.85f);
                solid_quad(p.rect.x, p.rect.y, p.rect.w, p.rect.h);
                set_color(GuiColor3{0.28f, 0.28f, 0.32f}, 0.85f);
                const float bw = std::max(1.0f, std::min(p.rect.w, p.rect.h) * 0.04f);
                solid_quad(p.rect.x, p.rect.y, p.rect.w, bw);
                solid_quad(p.rect.x, p.rect.y + p.rect.h - bw, p.rect.w, bw);
                solid_quad(p.rect.x, p.rect.y + bw, bw, p.rect.h - 2.0f * bw);
                solid_quad(p.rect.x + p.rect.w - bw, p.rect.y + bw, bw, p.rect.h - 2.0f * bw);
            } else if (img) {
                // Source sub-rect (ImageRectOffset/Size), normalised.
                const float iw = static_cast<float>(img->w);
                const float ih = static_cast<float>(img->h);
                float sx = p.image_rect_offset_x;
                float sy = p.image_rect_offset_y;
                float sw = p.image_rect_w > 0.0f ? p.image_rect_w : iw;
                float sh = p.image_rect_h > 0.0f ? p.image_rect_h : ih;
                sx = std::clamp(sx, 0.0f, iw);
                sy = std::clamp(sy, 0.0f, ih);
                sw = std::clamp(sw, 1.0f, iw - sx);
                sh = std::clamp(sh, 1.0f, ih - sy);
                const float u0 = sx / iw;
                const float v0 = sy / ih;
                const float u1 = (sx + sw) / iw;
                const float v1 = (sy + sh) / ih;
                set_color(p.color, p.alpha);
                const GuiRect& r = p.rect;
                if (p.scale_type == enums::ScaleType_Fit && r.w > 0.0f && r.h > 0.0f) {
                    const float fit = std::min(r.w / sw, r.h / sh);
                    const float dw = sw * fit;
                    const float dh = sh * fit;
                    tex_quad(r.x + (r.w - dw) * 0.5f, r.y + (r.h - dh) * 0.5f, dw, dh, u0, v0, u1, v1);
                } else if (p.scale_type == enums::ScaleType_Tile && r.w > 0.0f && r.h > 0.0f) {
                    // UV beyond [0,1] relies on GL_REPEAT set at upload time.
                    const float du = r.w / (sw * p.slice_scale);
                    const float dv = r.h / (sh * p.slice_scale);
                    tex_quad(r.x, r.y, r.w, r.h, u0, v0, u0 + (u1 - u0) * du, v0 + (v1 - v0) * dv);
                } else if (p.scale_type == enums::ScaleType_Slice && p.slice_r > p.slice_l && p.slice_b > p.slice_t &&
                           r.w > 0.0f && r.h > 0.0f) {
                    const float ss = p.slice_scale;
                    const float left_d = std::min(p.slice_l * ss, r.w * 0.5f);
                    const float right_d = std::min((iw - p.slice_r) * ss, r.w * 0.5f);
                    const float top_d = std::min(p.slice_t * ss, r.h * 0.5f);
                    const float bot_d = std::min((ih - p.slice_b) * ss, r.h * 0.5f);
                    const float xs[4] = {r.x, r.x + left_d, r.x + r.w - right_d, r.x + r.w};
                    const float ys[4] = {r.y, r.y + top_d, r.y + r.h - bot_d, r.y + r.h};
                    const float uc[4] = {u0, u0 + (p.slice_l / sw) * (u1 - u0), u0 + (p.slice_r / sw) * (u1 - u0), u1};
                    const float vc[4] = {v0, v0 + (p.slice_t / sh) * (v1 - v0), v0 + (p.slice_b / sh) * (v1 - v0), v1};
                    for (int row = 0; row < 3; ++row) {
                        for (int col = 0; col < 3; ++col) {
                            tex_quad(xs[col], ys[row], xs[col + 1] - xs[col], ys[row + 1] - ys[row], uc[col],
                                     vc[row], uc[col + 1], vc[row + 1]);
                        }
                    }
                } else {
                    tex_quad(r.x, r.y, r.w, r.h, u0, v0, u1, v1);
                }
            }
        }
    }
    flush();

    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(GL_MODELVIEW);
    glPopMatrix();
    glPopAttrib();
    return batches;
}

size_t GuiRenderer::draw_runtime(const GuiRuntime& runtime, int width, int height,
                                 const GuiRenderOptions& options) {
    const GuiDisplayList list = build_gui_display_list(runtime, options);
    return draw(list, width, height);
}

size_t GuiRenderer::draw_runtime_in_rect(const GuiRuntime& runtime, int width, int height,
                                         int offset_x, int offset_y, int target_width,
                                         int target_height, const GuiRenderOptions& options) {
    const GuiDisplayList list = build_gui_display_list(runtime, options);
    return draw_in_rect(list, width, height, offset_x, offset_y, target_width, target_height);
}

size_t GuiRenderer::draw_world(const GuiDocument& doc, const std::vector<GuiWorldEntity>& entities,
                               const GuiWorldCamera& camera, int target_width, int target_height,
                               const GuiRenderOptions& options, GuiWorldStats* stats) {
#ifndef _WIN32
    (void)doc; (void)entities; (void)camera; (void)target_width; (void)target_height; (void)options;
    if (stats) *stats = GuiWorldStats{};
    return 0;
#else
    GuiWorldStats st;
    if (stats) *stats = GuiWorldStats{};
    if (target_width <= 0 || target_height <= 0) return 0;
    GuiFboApi& api = gui_fbo_api();
    if (!api.ok) return 0;
    Impl& im = *impl_;
    if (!im.ensure_font()) return 0;

    const GWVec3 cam_pos{camera.pos[0], camera.pos[1], camera.pos[2]};
    const GWVec3 cam_r{camera.right[0], camera.right[1], camera.right[2]};
    const GWVec3 cam_u{camera.up[0], camera.up[1], camera.up[2]};
    const GWVec3 cam_f{camera.forward[0], camera.forward[1], camera.forward[2]};

    auto find_entity = [&](const std::string& ref) -> const GuiWorldEntity* {
        if (ref.empty()) return nullptr;
        if (ref[0] == '#') {
            const unsigned long id = std::strtoul(ref.c_str() + 1, nullptr, 10);
            for (const auto& e : entities) {
                if (e.id == static_cast<uint32_t>(id) && id > 0) return &e;
            }
            return nullptr;
        }
        for (const auto& e : entities) {
            if (!e.name.empty() && e.name == ref) return &e;
        }
        char* end = nullptr;
        const unsigned long id = std::strtoul(ref.c_str(), &end, 10);
        if (end && end != ref.c_str() && *end == '\0' && id > 0) {
            for (const auto& e : entities) {
                if (e.id == static_cast<uint32_t>(id)) return &e;
            }
        }
        return nullptr;
    };

    std::vector<GWQuad> quads;
    GLint prev_fbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    GLint prev_vp[4] = {0, 0, target_width, target_height};
    glGetIntegerv(GL_VIEWPORT, prev_vp);

    for (uint32_t wid : doc.children_of(doc.root())) {
        const GuiNode* wn = doc.find(wid);
        if (!wn || !gui_class_is_world(wn->cls)) continue;
        ++st.world_guis;
        if (!doc.get_bool(wid, "Enabled", true)) {
            ++st.skipped_disabled;
            continue;
        }
        std::string adornee = doc.get_string(wid, "Adornee", "");
        std::string bone = doc.get_string(wid, "AdorneeBone", "");
        const size_t colon = adornee.find(':');
        if (colon != std::string::npos) {
            if (bone.empty()) bone = adornee.substr(colon + 1);
            adornee = adornee.substr(0, colon);
        }
        const GuiWorldEntity* ent = find_entity(adornee);
        if (!ent) {
            ++st.skipped_no_adornee;
            continue;
        }
        GWVec3 base{ent->pos[0], ent->pos[1], ent->pos[2]};
        const float qw = ent->rot[0], qx = ent->rot[1], qy = ent->rot[2], qz = ent->rot[3];
        GWVec3 size{std::fabs(ent->size[0]), std::fabs(ent->size[1]), std::fabs(ent->size[2])};
        const float av_h = ent->avatar_height > 0.0f ? ent->avatar_height : 5.0f;
        if (ent->is_avatar) {
            // Entity transforms are capsule centres: the "Head" bone anchor is
            // approximated 0.35 * height above the centre; torso/root part anchors
            // at the transform itself.
            const std::string b = gw_lower(bone);
            if (b == "head") base.y += av_h * 0.35f;
            if (size.y <= 0.01f) size = {2.0f, av_h, 2.0f};
        }
        bool always_on_top = doc.get_bool(wid, "AlwaysOnTop", false);
        const double maxd_raw = doc.get_number(wid, "MaxDistance", 1000.0);
        float alpha = 1.0f;
        GWQuad quad;
        quad.always_on_top = always_on_top;
        quad.display_order = static_cast<int>(doc.get_number(wid, "DisplayOrder", 0.0));

        float cw = 0.0f, ch = 0.0f;
        if (wn->cls == GuiClass::BillboardGui) {
            gui_world_canvas_size(doc, wid, 0.0f, 0.0f, cw, ch);
            const GuiVec2 so = doc.get_vec2(wid, "StudsOffset");
            const GuiVec2 eo = doc.get_vec2(wid, "ExtentsOffsetWorldSpace");
            GWVec3 center = base;
            center = gw_add(center, gw_mul(cam_r, so.x));
            center = gw_add(center, gw_mul(cam_u, so.y));
            center = gw_add(center, GWVec3{eo.x, 0.0f, eo.y});
            if (maxd_raw > 0.0 && std::isfinite(maxd_raw) && !always_on_top) {
                const float maxd = static_cast<float>(std::min(maxd_raw, 1.0e7));
                const float dist = std::sqrt(gw_dot(gw_sub(center, cam_pos), gw_sub(center, cam_pos)));
                if (dist > maxd) {
                    ++st.skipped_too_far;
                    continue;
                }
                if (dist > maxd * 0.9f) alpha = std::clamp((maxd - dist) / (maxd * 0.1f), 0.0f, 1.0f);
            }
            quad.center = center;
            quad.right = cam_r;
            quad.up = cam_u;
            quad.half_w = cw / 64.0f * 0.5f;
            quad.half_h = ch / 64.0f * 0.5f;
        } else {
            // SurfaceGui face frame (see Specifications/Scripting_API.md).
            int face = static_cast<int>(doc.get_number(wid, "Face", 0.0));
            face = std::clamp(face, 0, 5);
            GWVec3 ln{0, 0, 1}, lr{1, 0, 0}, lu{0, 1, 0};
            switch (face) {
                case enums::Face_Front: ln = {0, 0, 1}; lr = {1, 0, 0}; lu = {0, 1, 0}; break;
                case enums::Face_Back: ln = {0, 0, -1}; lr = {-1, 0, 0}; lu = {0, 1, 0}; break;
                case enums::Face_Left: ln = {-1, 0, 0}; lr = {0, 0, 1}; lu = {0, 1, 0}; break;
                case enums::Face_Right: ln = {1, 0, 0}; lr = {0, 0, -1}; lu = {0, 1, 0}; break;
                case enums::Face_Top: ln = {0, 1, 0}; lr = {1, 0, 0}; lu = {0, 0, -1}; break;
                default: ln = {0, -1, 0}; lr = {1, 0, 0}; lu = {0, 0, 1}; break;
            }
            auto comp = [](GWVec3 a, GWVec3 b) { return std::fabs(a.x * b.x + a.y * b.y + a.z * b.z); };
            const float half = 0.5f * comp(size, ln);
            const float face_w = comp(size, lr);
            const float face_h = comp(size, lu);
            gui_world_canvas_size(doc, wid, face_w, face_h, cw, ch);
            const GWVec3 rw = gw_norm(gw_rot(qw, qx, qy, qz, lr));
            const GWVec3 uw = gw_norm(gw_rot(qw, qx, qy, qz, lu));
            const GWVec3 nw = gw_norm(gw_rot(qw, qx, qy, qz, ln));
            GWVec3 center = gw_add(base, gw_rot(qw, qx, qy, qz, gw_mul(ln, half)));
            center = gw_add(center, gw_mul(nw, 0.002f));
            if (maxd_raw > 0.0 && std::isfinite(maxd_raw)) {
                const float maxd = static_cast<float>(std::min(maxd_raw, 1.0e7));
                const float dist = std::sqrt(gw_dot(gw_sub(center, cam_pos), gw_sub(center, cam_pos)));
                if (dist > maxd) {
                    ++st.skipped_too_far;
                    continue;
                }
                if (dist > maxd * 0.9f) alpha = std::clamp((maxd - dist) / (maxd * 0.1f), 0.0f, 1.0f);
            }
            quad.center = center;
            quad.right = rw;
            quad.up = uw;
            quad.half_w = face_w * 0.5f;
            quad.half_h = face_h * 0.5f;
        }
        if (!(cw >= 1.0f) || !(ch >= 1.0f) || quad.half_w <= 1e-6f || quad.half_h <= 1e-6f) continue;
        const GLsizei tw = static_cast<GLsizei>(std::min(cw, 2048.0f));
        const GLsizei th = static_cast<GLsizei>(std::min(ch, 2048.0f));

        GLuint fbo = 0, tex = 0;
        api.gen_fbo(1, &fbo);
        glGenTextures(1, &tex);
        if (fbo == 0 || tex == 0) {
            if (fbo) api.del_fbo(1, &fbo);
            if (tex) glDeleteTextures(1, &tex);
            continue;
        }
        glBindTexture(GL_TEXTURE_2D, tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        api.bind_fbo(GL_FRAMEBUFFER, fbo);
        api.fbo_tex(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        if (api.check_fbo(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            api.bind_fbo(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));
            api.del_fbo(1, &fbo);
            glDeleteTextures(1, &tex);
            continue;
        }
        glViewport(0, 0, tw, th);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        const GuiDisplayList list = build_world_gui_display_list(doc, wid, static_cast<float>(tw),
                                                                 static_cast<float>(th), options);
        st.display_primitives += list.primitives.size();
        ++st.canvases;
        if (!list.primitives.empty()) draw_in_rect(list, tw, th, 0, 0, tw, th);
        api.bind_fbo(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));
        glBindTexture(GL_TEXTURE_2D, 0);
        quad.tex = tex;
        quad.fbo = fbo;
        quad.alpha = alpha;
        quads.push_back(quad);
    }
    st.drawn = quads.size();
    if (stats) *stats = st;
    // Restore the caller's viewport after the offscreen canvas passes.
    glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    if (quads.empty()) return 0;

    // Phase 2: map the offscreen canvases onto billboard/face quads in 3D.
    glPushAttrib(GL_ALL_ATTRIB_BITS);
    glViewport(0, 0, target_width, target_height);
    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadIdentity();
    const float aspect = static_cast<float>(target_width) / static_cast<float>(std::max(1, target_height));
    float fov = camera.fov_y_deg;
    if (!std::isfinite(fov) || fov < 5.0f || fov > 170.0f) fov = 60.0f;
    const float nearz = camera.near_z > 0.0f ? camera.near_z : 0.1f;
    const float farz = camera.far_z > nearz ? camera.far_z : nearz + 1000.0f;
    const float topv = nearz * std::tan(fov * 0.5f * 3.14159265358979323846f / 180.0f);
    const float rightv = topv * aspect;
    glFrustum(-rightv, rightv, -topv, topv, nearz, farz);
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadIdentity();
    const GWVec3 vr = gw_norm(cam_r);
    const GWVec3 vu = gw_norm(cam_u);
    const GWVec3 vf = gw_norm(cam_f);
    const float mv[16] = {vr.x, vu.x, -vf.x, 0.0f, vr.y, vu.y, -vf.y, 0.0f, vr.z, vu.z, -vf.z, 0.0f,
                          -gw_dot(vr, cam_pos), -gw_dot(vu, cam_pos), gw_dot(vf, cam_pos), 1.0f};
    glMultMatrixf(mv);

    glDisable(GL_LIGHTING);
    glDisable(GL_FOG);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA); // FBO output is premultiplied
    glEnable(GL_TEXTURE_2D);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glDepthMask(GL_FALSE);

    size_t batches = 0;
    auto draw_quad = [&](const GWQuad& q) {
        glBindTexture(GL_TEXTURE_2D, q.tex);
        glColor4f(1.0f, 1.0f, 1.0f, q.alpha);
        const GWVec3 tl = gw_add(q.center, gw_add(gw_mul(q.right, -q.half_w), gw_mul(q.up, q.half_h)));
        const GWVec3 tr = gw_add(q.center, gw_add(gw_mul(q.right, q.half_w), gw_mul(q.up, q.half_h)));
        const GWVec3 br = gw_add(q.center, gw_sub(gw_mul(q.right, q.half_w), gw_mul(q.up, q.half_h)));
        const GWVec3 bl = gw_add(q.center, gw_sub(gw_mul(q.right, -q.half_w), gw_mul(q.up, q.half_h)));
        glBegin(GL_QUADS);
        glTexCoord2f(0.0f, 1.0f); glVertex3f(tl.x, tl.y, tl.z);
        glTexCoord2f(1.0f, 1.0f); glVertex3f(tr.x, tr.y, tr.z);
        glTexCoord2f(1.0f, 0.0f); glVertex3f(br.x, br.y, br.z);
        glTexCoord2f(0.0f, 0.0f); glVertex3f(bl.x, bl.y, bl.z);
        glEnd();
        ++batches;
    };

    std::vector<size_t> normal_idx, top_idx;
    for (size_t i = 0; i < quads.size(); ++i) {
        if (quads[i].always_on_top) top_idx.push_back(i);
        else normal_idx.push_back(i);
    }
    auto dist2 = [&](const GWQuad& q) {
        const GWVec3 d = gw_sub(q.center, cam_pos);
        return gw_dot(d, d);
    };
    std::stable_sort(normal_idx.begin(), normal_idx.end(), [&](size_t a, size_t b) {
        return dist2(quads[a]) > dist2(quads[b]);
    });
    std::stable_sort(top_idx.begin(), top_idx.end(), [&](size_t a, size_t b) {
        if (quads[a].display_order != quads[b].display_order) {
            return quads[a].display_order < quads[b].display_order;
        }
        return a < b;
    });
    if (!normal_idx.empty()) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
        for (size_t i : normal_idx) draw_quad(quads[i]);
    }
    if (!top_idx.empty()) {
        glDisable(GL_DEPTH_TEST);
        for (size_t i : top_idx) draw_quad(quads[i]);
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(GL_MODELVIEW);
    glPopMatrix();
    glPopAttrib();

    for (const auto& q : quads) {
        if (q.tex) glDeleteTextures(1, &q.tex);
        if (q.fbo) api.del_fbo(1, &q.fbo);
    }
    return batches;
#endif
}

} // namespace crumblt::gui
