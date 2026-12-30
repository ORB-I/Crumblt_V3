// Screen-space anti-aliasing + post-processing pass (all quality tiers).
//
// Dynamic anti-aliasing (see aa_gl.hpp) runs before the Post FX chain:
//   FXAA    - one spatial edge-directed pass (contrast gated).
//   Dynamic - the same spatial FXAA plus temporal accumulation of sub-pixel
//             jittered frames. Static views converge to supersampled quality;
//             history is clamped to the current 3x3 neighbourhood (no trails
//             on moving objects) and resets automatically when the view key
//             changes (camera move / quality tier / viewport resize).
// Post FX (fog via depth, grade, grayscale, vignette, invert) are applied
// afterwards in a second pass so temporal history always stores pre-post
// colour and the effects are never applied twice.
#pragma once
#include "crumblt/core/shader_gl.hpp"
#include "crumblt/core/aa_gl.hpp"
#include <GL/gl.h>
#include <cmath>
#include <cstdio>

namespace crumblt::render {

struct ScreenPostParams {
    bool has_vignette{false}; float vignette{0.0f};
    bool has_grade{false}; float grade{0.0f}; float grade_r{1.0f}, grade_g{1.0f}, grade_b{1.0f};
    bool has_gray{false}; float gray{0.0f};
    bool has_invert{false}; float invert{0.0f};
    bool has_fog{false}; float fog_density{0.0f}; float fog_r{0.55f}, fog_g{0.62f}, fog_b{0.75f};
};
inline bool screen_post_active(const ScreenPostParams& p) {
    return (p.has_vignette && p.vignette > 0.001f) || (p.has_grade && p.grade > 0.001f) ||
           (p.has_gray && p.gray > 0.001f) || (p.has_invert && p.invert > 0.001f) ||
           (p.has_fog && p.fog_density > 0.001f);
}

inline const char* kPostVertexShader =
    "#version 130\n"
    "in vec2 a_pos;\n"
    "out vec2 v_uv;\n"
    "void main() { v_uv = a_pos * 0.5 + 0.5; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
inline const char* kPostFragmentShader =
    "#version 130\n"
    "uniform sampler2D u_color;\n"
    "uniform sampler2D u_depth;\n"
    "uniform sampler2D u_history;\n"
    "uniform float u_use_depth;\n"
    "uniform float u_gray;\n"
    "uniform float u_invert;\n"
    "uniform float u_grade;\n"
    "uniform vec3 u_grade_tint;\n"
    "uniform float u_vignette;\n"
    "uniform vec3 u_fog_color;\n"
    "uniform float u_fog_density;\n"
    "uniform float u_near;\n"
    "uniform float u_far;\n"
    "uniform float u_tan;\n"
    "uniform float u_aspect;\n"
    "uniform float u_aa_mode;\n"
    "uniform float u_use_history;\n"
    "uniform float u_history_alpha;\n"
    "in vec2 v_uv;\n"
    "out vec4 frag_color;\n"
    "float aa_luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
    "vec3 aa_fxaa(vec2 uv, vec2 texel) {\n"
    "  vec3 rgbM = texture(u_color, uv).rgb;\n"
    "  float lM = aa_luma(rgbM);\n"
    "  vec3 rgbNW = texture(u_color, uv + vec2(-1.0, -1.0) * texel).rgb;\n"
    "  vec3 rgbNE = texture(u_color, uv + vec2( 1.0, -1.0) * texel).rgb;\n"
    "  vec3 rgbSW = texture(u_color, uv + vec2(-1.0,  1.0) * texel).rgb;\n"
    "  vec3 rgbSE = texture(u_color, uv + vec2( 1.0,  1.0) * texel).rgb;\n"
    "  float lNW = aa_luma(rgbNW), lNE = aa_luma(rgbNE), lSW = aa_luma(rgbSW), lSE = aa_luma(rgbSE);\n"
    "  float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));\n"
    "  float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));\n"
    "  vec2 dir = vec2(-((lNW + lNE) - (lSW + lSE)), ((lNW + lSW) - (lNE + lSE)));\n"
    "  float dirReduce = max((lNW + lNE + lSW + lSE) * 0.25 * 0.125, 1.0 / 128.0);\n"
    "  float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);\n"
    "  dir = clamp(dir * rcpDirMin, vec2(-8.0), vec2(8.0)) * texel;\n"
    "  vec3 rgbA = 0.5 * (texture(u_color, uv + dir * (1.0 / 3.0 - 0.5)).rgb + texture(u_color, uv + dir * (2.0 / 3.0 - 0.5)).rgb);\n"
    "  vec3 rgbB = rgbA * 0.5 + 0.25 * (texture(u_color, uv + dir * -0.5).rgb + texture(u_color, uv + dir * 0.5).rgb);\n"
    "  float lB = aa_luma(rgbB);\n"
    "  vec3 blended = (lB < lMin || lB > lMax) ? rgbA : rgbB;\n"
    "  float edge = smoothstep(0.02, 0.16, lMax - lMin);\n"
    "  return mix(rgbM, blended, edge);\n"
    "}\n"
    "void main() {\n"
    "  vec4 src = texture(u_color, v_uv);\n"
    "  vec3 col = src.rgb;\n"
    "  vec2 texel = 1.0 / max(vec2(textureSize(u_color, 0)), vec2(1.0));\n"
    "  if (u_aa_mode > 0.5) {\n"
    "    col = aa_fxaa(v_uv, texel);\n"
    "    if (u_use_history > 0.5) {\n"
    "      vec3 mn = col, mx = col;\n"
    "      for (int y = -1; y <= 1; ++y) for (int x = -1; x <= 1; ++x) {\n"
    "        vec3 s = texture(u_color, v_uv + vec2(float(x), float(y)) * texel).rgb;\n"
    "        mn = min(mn, s); mx = max(mx, s);\n"
    "      }\n"
    "      vec3 ext = (mx - mn) * 0.25;\n"
    "      mn = max(mn - ext, vec3(0.0)); mx = min(mx + ext, vec3(1.0));\n"
    "      vec3 hist = clamp(texture(u_history, v_uv).rgb, mn, mx);\n"
    "      col = mix(col, hist, clamp(u_history_alpha, 0.0, 0.95));\n"
    "    }\n"
    "  }\n"
    "  if (u_fog_density > 0.0) {\n"
    "    float d = u_use_depth > 0.5 ? texture(u_depth, v_uv).r : 1.0;\n"
    "    float ndcz = d * 2.0 - 1.0;\n"
    "    float viewz = (2.0 * u_near * u_far) / max(u_far + u_near - ndcz * (u_far - u_near), 1e-4);\n"
    "    vec2 ndc = v_uv * 2.0 - 1.0;\n"
    "    vec3 rd = vec3(ndc.x * u_tan * u_aspect, ndc.y * u_tan, -1.0);\n"
    "    float dist = viewz * length(rd);\n"
    "    float f = 1.0 - exp(-dist * dist * u_fog_density * u_fog_density);\n"
    "    col = mix(col, u_fog_color, clamp(f, 0.0, 1.0));\n"
    "  }\n"
    "  if (u_grade > 0.0) col = mix(col, col * u_grade_tint, clamp(u_grade, 0.0, 1.0));\n"
    "  if (u_gray > 0.0) { float g = dot(col, vec3(0.299, 0.587, 0.114)); col = mix(col, vec3(g), clamp(u_gray, 0.0, 1.0)); }\n"
    "  if (u_vignette > 0.0) { vec2 c = v_uv - 0.5; float v = 1.0 - clamp(u_vignette, 0.0, 2.0) * dot(c, c) * 2.2; col *= clamp(v, 0.0, 1.0); }\n"
    "  if (u_invert > 0.0) col = mix(col, vec3(1.0) - col, clamp(u_invert, 0.0, 1.0));\n"
    "  frag_color = vec4(col, src.a);\n"
    "}\n";

struct ScreenPostProgram {
    unsigned int program{0};
    bool ok{false}, tried{false};
    int u_color{-1}, u_depth{-1}, u_history{-1}, u_use_depth{-1}, u_gray{-1}, u_invert{-1}, u_grade{-1}, u_grade_tint{-1};
    int u_vignette{-1}, u_fog_color{-1}, u_fog_density{-1}, u_near{-1}, u_far{-1}, u_tan{-1}, u_aspect{-1};
    int u_aa_mode{-1}, u_use_history{-1}, u_history_alpha{-1};
    int a_pos{-1};
#ifdef _WIN32
    typedef void (APIENTRY *PFNACTIVETEXTURE)(unsigned int);
    typedef int (APIENTRY *PFNGLGETATTRIBLOCATION)(unsigned int, const char*);
    PFNGLCREATEPROGRAM pCreate{nullptr};
    PFNGLCREATESHADER pCreateShader{nullptr};
    PFNGLSHADERSOURCE pShaderSource{nullptr};
    PFNGLCOMPILESHADER pCompile{nullptr};
    PFNGLATTACHSHADER pAttach{nullptr};
    PFNGLLINKPROGRAM pLink{nullptr};
    PFNGLUSEPROGRAM pUse{nullptr};
    PFNGLGETUNIFORMLOCATION pGetLoc{nullptr};
    PFNGLUNIFORM3F pUniform3{nullptr};
    PFNGLUNIFORM1F pUniform1f{nullptr};
    PFNGLUNIFORM1I pUniform1i{nullptr};
    PFNGLGETPROGRAMIV pGetProgIv{nullptr};
    PFNGLGETSHADERIV pGetShaderIv{nullptr};
    PFNGLGETPROGRAMINFOLOG pGetProgLog{nullptr};
    PFNGLGETSHADERINFOLOG pGetShaderLog{nullptr};
    PFNGLGENVERTEXARRAYS pGenVAO{nullptr};
    PFNGLBINDVERTEXARRAY pBindVAO{nullptr};
    PFNGLENABLEVERTEXATTRIBARRAY pEnableAttrib{nullptr};
    PFNGLDISABLEVERTEXATTRIBARRAY pDisableAttrib{nullptr};
    PFNGLVERTEXATTRIBPOINTER pAttribPointer{nullptr};
    PFNGLDRAWARRAYS pDrawArrays{nullptr};
    PFNGLGENBUFFERS pGenBuffers{nullptr};
    PFNGLBINDBUFFER pBindBuffer{nullptr};
    PFNGLBUFFERDATA pBufferData{nullptr};
    PFNGLGETATTRIBLOCATION pGetAttrib{nullptr};
    PFNACTIVETEXTURE pActiveTexture{nullptr};
    unsigned int vao{0}, vbo{0};
#endif
    bool load() {
#ifdef _WIN32
        auto get = [](const char* n) { return shader_gl_proc(n); };
        pCreate = reinterpret_cast<PFNGLCREATEPROGRAM>(get("glCreateProgram"));
        pCreateShader = reinterpret_cast<PFNGLCREATESHADER>(get("glCreateShader"));
        pShaderSource = reinterpret_cast<PFNGLSHADERSOURCE>(get("glShaderSource"));
        pCompile = reinterpret_cast<PFNGLCOMPILESHADER>(get("glCompileShader"));
        pAttach = reinterpret_cast<PFNGLATTACHSHADER>(get("glAttachShader"));
        pLink = reinterpret_cast<PFNGLLINKPROGRAM>(get("glLinkProgram"));
        pUse = reinterpret_cast<PFNGLUSEPROGRAM>(get("glUseProgram"));
        pGetLoc = reinterpret_cast<PFNGLGETUNIFORMLOCATION>(get("glGetUniformLocation"));
        pUniform3 = reinterpret_cast<PFNGLUNIFORM3F>(get("glUniform3f"));
        pUniform1f = reinterpret_cast<PFNGLUNIFORM1F>(get("glUniform1f"));
        pUniform1i = reinterpret_cast<PFNGLUNIFORM1I>(get("glUniform1i"));
        pGetProgIv = reinterpret_cast<PFNGLGETPROGRAMIV>(get("glGetProgramiv"));
        pGetShaderIv = reinterpret_cast<PFNGLGETSHADERIV>(get("glGetShaderiv"));
        pGetProgLog = reinterpret_cast<PFNGLGETPROGRAMINFOLOG>(get("glGetProgramInfoLog"));
        pGetShaderLog = reinterpret_cast<PFNGLGETSHADERINFOLOG>(get("glGetShaderInfoLog"));
        pGenVAO = reinterpret_cast<PFNGLGENVERTEXARRAYS>(get("glGenVertexArrays"));
        pBindVAO = reinterpret_cast<PFNGLBINDVERTEXARRAY>(get("glBindVertexArray"));
        pEnableAttrib = reinterpret_cast<PFNGLENABLEVERTEXATTRIBARRAY>(get("glEnableVertexAttribArray"));
        pDisableAttrib = reinterpret_cast<PFNGLDISABLEVERTEXATTRIBARRAY>(get("glDisableVertexAttribArray"));
        pAttribPointer = reinterpret_cast<PFNGLVERTEXATTRIBPOINTER>(get("glVertexAttribPointer"));
        pDrawArrays = reinterpret_cast<PFNGLDRAWARRAYS>(get("glDrawArrays"));
        pGenBuffers = reinterpret_cast<PFNGLGENBUFFERS>(get("glGenBuffers"));
        pBindBuffer = reinterpret_cast<PFNGLBINDBUFFER>(get("glBindBuffer"));
        pBufferData = reinterpret_cast<PFNGLBUFFERDATA>(get("glBufferData"));
        pGetAttrib = reinterpret_cast<PFNGLGETATTRIBLOCATION>(get("glGetAttribLocation"));
        pActiveTexture = reinterpret_cast<PFNACTIVETEXTURE>(get("glActiveTexture"));
        if (!pActiveTexture) pActiveTexture = reinterpret_cast<PFNACTIVETEXTURE>(get("glActiveTextureARB"));
        return pCreate && pCreateShader && pShaderSource && pCompile && pAttach && pLink && pUse && pGetLoc &&
               pUniform3 && pUniform1f && pUniform1i && pGetProgIv && pGetShaderIv && pGetProgLog && pGetShaderLog &&
               pGenVAO && pBindVAO && pEnableAttrib && pDisableAttrib && pAttribPointer && pDrawArrays &&
               pGenBuffers && pBindBuffer && pBufferData && pGetAttrib && pActiveTexture;
#else
        return false;
#endif
    }
    bool compile_one(unsigned int type, const char* src, unsigned int& out) {
#ifdef _WIN32
        out = pCreateShader(type);
        if (!out) return false;
        pShaderSource(out, 1, &src, nullptr);
        pCompile(out);
        int status = 0; pGetShaderIv(out, 0x8B81, &status);
        if (!status) {
            char buf[1024]{}; pGetShaderLog(out, 1024, nullptr, buf);
            std::fprintf(stderr, "[Post] compile failed: %s\n", buf);
            return false;
        }
        return true;
#else
        (void)type; (void)src; (void)out; return false;
#endif
    }
    bool ensure() {
        if (tried) return ok;
        tried = true;
#ifdef _WIN32
        if (!load()) { std::fprintf(stderr, "[Post] entry points unavailable\n"); return false; }
        unsigned int vs = 0, fs = 0;
        if (!compile_one(0x8B31, kPostVertexShader, vs)) return false;
        if (!compile_one(0x8B30, kPostFragmentShader, fs)) return false;
        program = pCreate();
        if (!program) return false;
        pAttach(program, vs); pAttach(program, fs);
        pLink(program);
        int status = 0; pGetProgIv(program, 0x8B82, &status);
        if (!status) {
            char buf[1024]{}; pGetProgLog(program, 1024, nullptr, buf);
            std::fprintf(stderr, "[Post] link failed: %s\n", buf);
            return false;
        }
        u_color = pGetLoc(program, "u_color"); u_depth = pGetLoc(program, "u_depth");
        u_history = pGetLoc(program, "u_history");
        u_use_depth = pGetLoc(program, "u_use_depth");
        u_gray = pGetLoc(program, "u_gray"); u_invert = pGetLoc(program, "u_invert");
        u_grade = pGetLoc(program, "u_grade"); u_grade_tint = pGetLoc(program, "u_grade_tint");
        u_vignette = pGetLoc(program, "u_vignette");
        u_fog_color = pGetLoc(program, "u_fog_color"); u_fog_density = pGetLoc(program, "u_fog_density");
        u_near = pGetLoc(program, "u_near"); u_far = pGetLoc(program, "u_far");
        u_tan = pGetLoc(program, "u_tan"); u_aspect = pGetLoc(program, "u_aspect");
        u_aa_mode = pGetLoc(program, "u_aa_mode");
        u_use_history = pGetLoc(program, "u_use_history");
        u_history_alpha = pGetLoc(program, "u_history_alpha");
        a_pos = pGetAttrib(program, "a_pos");
        if (a_pos < 0) { std::fprintf(stderr, "[Post] missing a_pos attribute\n"); return false; }
        pGenVAO(1, &vao);
        if (!vao) { std::fprintf(stderr, "[Post] VAO gen failed\n"); return false; }
        pGenBuffers(1, &vbo);
        if (!vbo) { std::fprintf(stderr, "[Post] VBO gen failed\n"); return false; }
        const float quad[12] = {-1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1};
        pBindBuffer(0x8892, vbo);
        pBufferData(0x8892, sizeof(quad), quad, 0x88E4 /*GL_STATIC_DRAW*/);
        pBindBuffer(0x8892, 0);
        ok = true;
        return true;
#else
        return false;
#endif
    }
};

struct ScreenPostRenderer {
    ScreenPostProgram prog;
    unsigned int color_tex{0}, depth_tex{0}, history_tex{0};
    int tex_w{0}, tex_h{0};
    bool depth_ok{false};
    bool tried_depth{false};
    bool history_ok{false};

    static void alloc_tex(unsigned int& tex, int w, int h, unsigned int internal, unsigned int format) {
        if (!tex) glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, internal, w, h, 0, format, GL_UNSIGNED_BYTE, nullptr);
    }

    bool ensure_textures(int w, int h) {
        if (w <= 0 || h <= 0) return false;
        if (w != tex_w || h != tex_h) {
            alloc_tex(color_tex, w, h, 0x8058 /*GL_RGBA8*/, GL_RGBA);
            alloc_tex(depth_tex, w, h, 0x81A6 /*GL_DEPTH_COMPONENT24*/, GL_DEPTH_COMPONENT);
            alloc_tex(history_tex, w, h, 0x8058 /*GL_RGBA8*/, GL_RGBA);
            glBindTexture(GL_TEXTURE_2D, 0);
            tex_w = w; tex_h = h;
            tried_depth = false;
            depth_ok = false;
            history_ok = false;
            aa_reset();
        }
        return true;
    }

    // vp_x/vp_y/vp_w/vp_h: viewport rect (GL lower-left origin) relative to
    // the bound framebuffer (the window back buffer). Draws over that rect.
    bool draw(const ScreenPostParams& p, int vp_x, int vp_y, int vp_w, int vp_h, float aspect) {
        const AntiAliasingMode aa = aa_mode();
        const bool aa_on = aa != AntiAliasingMode::Off;
        const bool post_on = screen_post_active(p);
        if (!post_on && !aa_on) return false;
        if (!prog.ensure()) return false;
        if (!ensure_textures(vp_w, vp_h)) return false;
#ifdef _WIN32
        const unsigned int kUnit0 = 0x84C0, kUnit1 = 0x84C1, kUnit2 = 0x84C2;
        // Save caller texture state on the units we use (lit uses unit 3;
        // RT uses units 2/3 when tracing, already restored before post).
        GLint prev_active = static_cast<GLint>(kUnit0); glGetIntegerv(0x84E0 /*GL_ACTIVE_TEXTURE*/, &prev_active);
        prog.pActiveTexture(kUnit0);
        GLint prev_bind0 = 0; glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_bind0);
        const GLboolean prev_en0 = glIsEnabled(GL_TEXTURE_2D);
        prog.pActiveTexture(kUnit1);
        GLint prev_bind1 = 0; glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_bind1);
        const GLboolean prev_en1 = glIsEnabled(GL_TEXTURE_2D);
        prog.pActiveTexture(kUnit2);
        GLint prev_bind2 = 0; glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_bind2);
        const GLboolean prev_en2 = glIsEnabled(GL_TEXTURE_2D);

        glFinish();
        while (glGetError() != GL_NO_ERROR) {}
        prog.pActiveTexture(kUnit0);
        glBindTexture(GL_TEXTURE_2D, color_tex);
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, vp_x, vp_y, vp_w, vp_h);
        const bool want_depth = p.has_fog && p.fog_density > 0.001f;
        bool depth_valid = false;
        if (want_depth) {
            if (!tried_depth) {
                tried_depth = true;
                prog.pActiveTexture(kUnit1);
                glBindTexture(GL_TEXTURE_2D, depth_tex);
                glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, vp_x, vp_y, vp_w, vp_h);
                depth_ok = (glGetError() == GL_NO_ERROR);
                if (!depth_ok) std::fprintf(stderr, "[Post] depth copy unavailable; fog falls back to far-plane depth\n");
            }
            depth_valid = depth_ok;
        }

        glPushAttrib(GL_ENABLE_BIT | GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_SCISSOR_BIT | GL_CURRENT_BIT | GL_VIEWPORT_BIT);
        glDisable(GL_LIGHTING);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_BLEND);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_ALPHA_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glViewport(vp_x, vp_y, vp_w, vp_h);

        prog.pUse(prog.program);
        prog.pActiveTexture(kUnit1);
        glBindTexture(GL_TEXTURE_2D, depth_tex);
        prog.pUniform1i(prog.u_depth, 1);
        const float tan_half = std::tan(30.0f * 3.14159265f / 180.0f);
        if (prog.u_use_depth >= 0) prog.pUniform1f(prog.u_use_depth, depth_valid ? 1.0f : 0.0f);
        if (prog.u_near >= 0) prog.pUniform1f(prog.u_near, 0.1f);
        if (prog.u_far >= 0) prog.pUniform1f(prog.u_far, 1000.0f);
        if (prog.u_tan >= 0) prog.pUniform1f(prog.u_tan, tan_half);
        if (prog.u_aspect >= 0) prog.pUniform1f(prog.u_aspect, aspect > 0.0f ? aspect : 1.0f);

        auto draw_quad = [&]() {
            prog.pActiveTexture(kUnit0);
            glBindTexture(GL_TEXTURE_2D, color_tex);
            prog.pUniform1i(prog.u_color, 0);
            prog.pBindVAO(prog.vao);
            prog.pBindBuffer(0x8892, prog.vbo);
            prog.pEnableAttrib(static_cast<unsigned int>(prog.a_pos));
            prog.pAttribPointer(static_cast<unsigned int>(prog.a_pos), 2, 0x1406 /*GL_FLOAT*/, 0, 8, nullptr);
            prog.pDrawArrays(0x0004 /*GL_TRIANGLES*/, 0, 6);
            prog.pDisableAttrib(static_cast<unsigned int>(prog.a_pos));
            prog.pBindBuffer(0x8892, 0);
            prog.pBindVAO(0);
        };
        auto set_post_uniforms = [&](bool enable) {
            if (prog.u_gray >= 0) prog.pUniform1f(prog.u_gray, enable && p.has_gray ? p.gray : 0.0f);
            if (prog.u_invert >= 0) prog.pUniform1f(prog.u_invert, enable && p.has_invert ? p.invert : 0.0f);
            if (prog.u_grade >= 0) prog.pUniform1f(prog.u_grade, enable && p.has_grade ? p.grade : 0.0f);
            if (prog.u_grade_tint >= 0) prog.pUniform3(prog.u_grade_tint, p.grade_r, p.grade_g, p.grade_b);
            if (prog.u_vignette >= 0) prog.pUniform1f(prog.u_vignette, enable && p.has_vignette ? p.vignette : 0.0f);
            if (prog.u_fog_color >= 0) prog.pUniform3(prog.u_fog_color, p.fog_r, p.fog_g, p.fog_b);
            if (prog.u_fog_density >= 0) prog.pUniform1f(prog.u_fog_density, enable && p.has_fog ? p.fog_density * 0.15f : 0.0f);
        };

        bool history_written = false;
        if (aa_on) {
            // --- Pass 1: anti-aliasing (pre-post colour). ---
            const AAState& aas = aa_state();
            const bool dynamic = aa == AntiAliasingMode::Dynamic;
            const bool use_history = dynamic && aas.prepared && aas.accum_frames > 0 && history_ok;
            const int n = aas.accum_frames > kAAMaxAccumFrames ? kAAMaxAccumFrames : aas.accum_frames;
            const float hist_alpha = use_history ? (static_cast<float>(n) / static_cast<float>(n + 1)) : 0.0f;
            prog.pActiveTexture(kUnit2);
            glBindTexture(GL_TEXTURE_2D, history_tex);
            prog.pUniform1i(prog.u_history, 2);
            if (prog.u_aa_mode >= 0) prog.pUniform1f(prog.u_aa_mode, dynamic ? 2.0f : 1.0f);
            if (prog.u_use_history >= 0) prog.pUniform1f(prog.u_use_history, use_history ? 1.0f : 0.0f);
            if (prog.u_history_alpha >= 0) prog.pUniform1f(prog.u_history_alpha, hist_alpha);
            set_post_uniforms(false);
            draw_quad();
            if (dynamic && aas.prepared) {
                // Store pre-post AA colour as history for the next frame.
                prog.pActiveTexture(kUnit2);
                glBindTexture(GL_TEXTURE_2D, history_tex);
                glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, vp_x, vp_y, vp_w, vp_h);
                history_ok = (glGetError() == GL_NO_ERROR);
                if (history_ok) {
                    AAState& mut = aa_state();
                    mut.accum_frames = std::min(mut.accum_frames + 1, kAAMaxAccumFrames + 1);
                }
                history_written = true;
            }
            if (post_on) {
                // Pass 2 input: the AA-resolved colour now in the framebuffer.
                prog.pActiveTexture(kUnit0);
                glBindTexture(GL_TEXTURE_2D, color_tex);
                glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, vp_x, vp_y, vp_w, vp_h);
            }
        }
        (void)history_written;
        if (post_on) {
            // --- Pass 2 (or single pass when AA is off): Post FX. ---
            if (prog.u_aa_mode >= 0) prog.pUniform1f(prog.u_aa_mode, 0.0f);
            if (prog.u_use_history >= 0) prog.pUniform1f(prog.u_use_history, 0.0f);
            if (prog.u_history_alpha >= 0) prog.pUniform1f(prog.u_history_alpha, 0.0f);
            set_post_uniforms(true);
            draw_quad();
        }
        prog.pUse(0);
        glPopAttrib();

        // Restore the caller's texture state.
        prog.pActiveTexture(kUnit2);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_bind2));
        if (prev_en2) glEnable(GL_TEXTURE_2D); else glDisable(GL_TEXTURE_2D);
        prog.pActiveTexture(kUnit1);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_bind1));
        if (prev_en1) glEnable(GL_TEXTURE_2D); else glDisable(GL_TEXTURE_2D);
        prog.pActiveTexture(kUnit0);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_bind0));
        if (prev_en0) glEnable(GL_TEXTURE_2D); else glDisable(GL_TEXTURE_2D);
        if (prev_active != static_cast<GLint>(kUnit0))
            prog.pActiveTexture(static_cast<unsigned int>(prev_active));
        return true;
#else
        (void)p;
        return false;
#endif
    }
};

} // namespace crumblt::render
