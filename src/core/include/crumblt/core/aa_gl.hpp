// Dynamic anti-aliasing state shared by Studio + client renderers.
//
// Modes:
//   Off      - no AA pass (old behaviour, zero readback cost when no Post FX).
//   FXAA     - spatial edge-directed AA with contrast-gated blending.
//   Dynamic  - FXAA + temporal supersampling: the camera projection is
//              jittered by a sub-pixel sample pattern and consecutive static
//              frames are accumulated (with a 3x3 neighbourhood clamp so
//              moving objects never leave trails). When the view changes the
//              history resets automatically and the frame is FXAA-only.
//
// The state is a header-only singleton per executable (Studio and client are
// separate processes), safe to include from render headers.
#pragma once
#include <cctype>
#include <cmath>
#include <string>
#include "crumblt/core/render_quality.hpp"

namespace crumblt::render {

enum class AntiAliasingMode { Off = 0, FXAA = 1, Dynamic = 2 };

inline const char* aa_mode_name(AntiAliasingMode m) {
    if (m == AntiAliasingMode::FXAA) return "FXAA";
    if (m == AntiAliasingMode::Dynamic) return "Dynamic";
    return "Off";
}

inline bool parse_aa_mode(const std::string& text, AntiAliasingMode& out) {
    std::string s;
    s.reserve(text.size());
    for (char c : text) s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (s == "off" || s == "none" || s == "0") { out = AntiAliasingMode::Off; return true; }
    if (s == "fxaa" || s == "spatial" || s == "1") { out = AntiAliasingMode::FXAA; return true; }
    if (s == "dynamic" || s == "taa" || s == "temporal" || s == "auto" || s == "2") { out = AntiAliasingMode::Dynamic; return true; }
    return false;
}

// Sub-pixel sample offsets in pixels (sample position = pixel centre + offset).
// First entry is the pixel centre (used for the first frame after a reset).
inline const float kAAJitterPixels[8][2] = {
    {0.0f, 0.0f},
    {0.25f, -0.25f},
    {-0.25f, 0.25f},
    {0.5f, 0.25f},
    {-0.5f, -0.25f},
    {0.125f, 0.375f},
    {-0.125f, -0.375f},
    {0.375f, -0.125f},
};
inline constexpr int kAAJitterCount = 8;
inline constexpr int kAAMaxAccumFrames = 16;

struct AAState {
    AntiAliasingMode mode{AntiAliasingMode::Dynamic};
    bool prepared{false};
    float jitter_px[2]{0.0f, 0.0f};
    float jitter_ndc[2]{0.0f, 0.0f};
    int frame_index{0};
    bool have_key{false};
    float key[10]{};
    int key_n{0};
    int vp_w{0}, vp_h{0};
    int accum_frames{0}; // frames currently accumulated in the history buffer
};

inline AAState& aa_state() {
    static AAState s;
    return s;
}

inline AntiAliasingMode aa_mode() { return aa_state().mode; }

inline void set_aa_mode(AntiAliasingMode m) {
    AAState& s = aa_state();
    if (s.mode != m) {
        s.mode = m;
        s.accum_frames = 0;
        s.have_key = false;
        s.frame_index = 0;
    }
}

inline void aa_reset() {
    AAState& s = aa_state();
    s.accum_frames = 0;
    s.have_key = false;
    s.frame_index = 0;
    s.jitter_px[0] = s.jitter_px[1] = 0.0f;
    s.jitter_ndc[0] = s.jitter_ndc[1] = 0.0f;
}

// Call once per frame before rendering the 3D scene. view_key identifies the
// camera/view/tier state; any change resets the temporal accumulation.
inline void aa_begin_frame(const float* view_key, int key_n, int vp_w, int vp_h) {
    AAState& s = aa_state();
    s.prepared = true;
    bool same = s.have_key && s.key_n == key_n && s.vp_w == vp_w && s.vp_h == vp_h;
    if (same) {
        for (int i = 0; i < key_n; ++i) {
            if (s.key[i] != view_key[i]) { same = false; break; }
        }
    }
    if (!same) {
        s.have_key = true;
        s.key_n = key_n > 10 ? 10 : key_n;
        for (int i = 0; i < s.key_n; ++i) s.key[i] = view_key[i];
        s.vp_w = vp_w; s.vp_h = vp_h;
        s.accum_frames = 0;
        s.frame_index = 0;
    } else {
        s.frame_index = (s.frame_index + 1) % kAAJitterCount;
    }
    if (s.mode == AntiAliasingMode::Dynamic) {
        if (s.accum_frames == 0 && s.frame_index == 0) {
            s.jitter_px[0] = 0.0f; s.jitter_px[1] = 0.0f;
        } else {
            const int idx = s.frame_index % kAAJitterCount;
            s.jitter_px[0] = kAAJitterPixels[idx][0];
            s.jitter_px[1] = kAAJitterPixels[idx][1];
        }
    } else {
        s.jitter_px[0] = 0.0f; s.jitter_px[1] = 0.0f;
    }
    const float w = static_cast<float>(vp_w > 0 ? vp_w : 1);
    const float h = static_cast<float>(vp_h > 0 ? vp_h : 1);
    // Shift raster geometry by -jitter so pixel p samples the scene at p+jitter
    // (matches the ray tracer, which offsets the primary ray by +jitter).
    s.jitter_ndc[0] = -2.0f * s.jitter_px[0] / w;
    s.jitter_ndc[1] = -2.0f * s.jitter_px[1] / h;
}

inline bool aa_aa_active() { return aa_state().mode != AntiAliasingMode::Off; }
inline float aa_jitter_px_x() { return aa_state().jitter_px[0]; }
inline float aa_jitter_px_y() { return aa_state().jitter_px[1]; }
inline float aa_jitter_ndc_x() { return aa_state().jitter_ndc[0]; }
inline float aa_jitter_ndc_y() { return aa_state().jitter_ndc[1]; }

// Apply the current sub-pixel projection offset to a clip-space matrix
// (column-major 4x4): clip.x += dx*clip.w, clip.y += dy*clip.w.
inline void aa_apply_jitter_to_mvp(float m[16]) {
    const float dx = aa_jitter_ndc_x();
    const float dy = aa_jitter_ndc_y();
    if (dx == 0.0f && dy == 0.0f) return;
    for (int c = 0; c < 4; ++c) {
        const int col = c * 4;
        m[col + 0] += dx * m[col + 3];
        m[col + 1] += dy * m[col + 3];
    }
}

} // namespace crumblt::render
