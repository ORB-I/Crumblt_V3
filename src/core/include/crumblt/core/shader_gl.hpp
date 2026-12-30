// Shader shadow receiver (GLSL 130 under a 2.1-requested compat
// context; works on the same GL drivers as ImGui #version 130). Phased
// migration step 1: primitives + ground slab only; models/textures stay
// on the fixed-function path until they move over in later steps.
//
// The depth pass is UNCHANGED (shadow_gl.hpp renders casters into the
// same 2048 depth texture with texture compare left OFF during capture,
// so stored depths are raw). The receiver does a real 3x3 PCF kernel
// with a normal-offset bias (slope-scaled), which is the part the
// fixed-function path could never do.
#pragma once
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef unsigned int GLuint_alias;
// GL function pointer types (MinGW gl.h is 1.1-only; resolve at runtime).
typedef unsigned int (APIENTRY *PFNGLCREATEPROGRAM)(void);
typedef unsigned int (APIENTRY *PFNGLCREATESHADER)(unsigned int);
typedef void (APIENTRY *PFNGLSHADERSOURCE)(unsigned int, int, const char* const*, const int*);
typedef void (APIENTRY *PFNGLCOMPILESHADER)(unsigned int);
typedef void (APIENTRY *PFNGLATTACHSHADER)(unsigned int, unsigned int);
typedef void (APIENTRY *PFNGLLINKPROGRAM)(unsigned int);
typedef void (APIENTRY *PFNGLUSEPROGRAM)(unsigned int);
typedef void (APIENTRY *PFNGLDETACHSHADER)(unsigned int, unsigned int);
typedef void (APIENTRY *PFNGLDELETESHADER)(unsigned int);
typedef void (APIENTRY *PFNGLDELETEPROGRAM)(unsigned int);
typedef int (APIENTRY *PFNGLGETUNIFORMLOCATION)(unsigned int, const char*);
typedef void (APIENTRY *PFNGLUNIFORMMATRIX4FV)(int, int, unsigned char, const float*);
typedef void (APIENTRY *PFNGLUNIFORM3F)(int, float, float, float);
typedef void (APIENTRY *PFNGLUNIFORM1F)(int, float);
typedef void (APIENTRY *PFNGLUNIFORM1I)(int, int);
typedef void (APIENTRY *PFNGLUNIFORM3FV)(int, int, const float*);
typedef void (APIENTRY *PFNGLGETPROGRAMIV)(unsigned int, unsigned int, int*);
typedef void (APIENTRY *PFNGLGETSHADERIV)(unsigned int, unsigned int, int*);
typedef void (APIENTRY *PFNGLGETPROGRAMINFOLOG)(unsigned int, int, int*, char*);
typedef void (APIENTRY *PFNGLGETSHADERINFOLOG)(unsigned int, int, int*, char*);
typedef void (APIENTRY *PFNGLGENVERTEXARRAYS)(int, unsigned int*);
typedef void (APIENTRY *PFNGLBINDVERTEXARRAY)(unsigned int);
typedef void (APIENTRY *PFNGLDELETEVERTEXARRAYS)(int, const unsigned int*);
typedef void (APIENTRY *PFNGLENABLEVERTEXATTRIBARRAY)(unsigned int);
typedef void (APIENTRY *PFNGLDISABLEVERTEXATTRIBARRAY)(unsigned int);
typedef void (APIENTRY *PFNGLVERTEXATTRIBPOINTER)(unsigned int, int, unsigned int, unsigned char, int, const void*);
typedef void (APIENTRY *PFNGLDRAWARRAYS)(unsigned int, int, int);
typedef void (APIENTRY *PFNGLGENBUFFERS)(int, unsigned int*);
typedef void (APIENTRY *PFNGLBINDBUFFER)(unsigned int, unsigned int);
typedef void (APIENTRY *PFNGLBUFFERDATA)(unsigned int, int, const void*, unsigned int);
typedef void (APIENTRY *PFNGLDELETEBUFFERS)(int, const unsigned int*);
#endif
#include <GL/gl.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include "crumblt/core/render_quality.hpp"
namespace crumblt::render {
// Minimal proc-address resolver shared with shadow_gl (SDL first, then
// wgl, then opengl32). Duplicated small helper: shader_gl is included
// only by the two app renderers, same as shadow_gl.
inline void* shader_gl_proc(const char* name) {
#ifdef _WIN32
    typedef void* (WINAPI *PFNSDLGETPROC)(const char*);
    static PFNSDLGETPROC sdl_get = nullptr;
    static bool sdl_tried = false;
    if (!sdl_tried) {
        sdl_tried = true;
        HMODULE sdl = GetModuleHandleA("SDL3.dll");
        if (sdl) sdl_get = reinterpret_cast<PFNSDLGETPROC>(GetProcAddress(sdl, "SDL_GL_GetProcAddress"));
    }
    void* wp = reinterpret_cast<void*>(wglGetProcAddress(name));
    if (wp) return wp;
    if (sdl_get) { void* p = sdl_get(name); if (p) return p; }
    HMODULE opengl = GetModuleHandleA("opengl32.dll");
    if (opengl) { void* p = reinterpret_cast<void*>(GetProcAddress(opengl, name)); if (p) return p; }
    return nullptr;
#else
    (void)name; return nullptr;
#endif
}
inline const char* kLitVertexShader =
    "#version 130\n"
    "uniform mat4 u_mvp;\n"
    "uniform mat4 u_light_mvp;\n"
    "in vec3 a_pos;\n"
    "uniform mat4 u_model;\n"
    "in vec3 a_normal;\n"
    "out vec3 v_normal;\n"
    "out vec4 v_light_pos;\n"    "out vec3 v_world;\n"
    "void main() {\n"
    "  vec4 world = u_model * vec4(a_pos, 1.0);\n"
    "  v_normal = mat3(u_model) * a_normal;\n"
    "  v_light_pos = u_light_mvp * world;\n"    "  v_world = world.xyz;\n"
    "  gl_Position = u_mvp * world;\n"
    "}\n";
inline const char* kLitFragmentShader =
    "#version 130\n"
    "uniform vec3 u_base_color;\n"
    "uniform vec3 u_emissive;\n"
    "uniform float u_metallic;\n"
    "uniform float u_roughness;\n"
    "uniform vec3 u_key_color;\n"
    "uniform vec3 u_light_dir;\n"
    "uniform vec3 u_light_ambient;\n"
    "uniform vec3 u_fill_dir;\n"
    "uniform vec3 u_fill_color;\n"
    "uniform int u_local_count;\n"
    "uniform vec3 u_local_pos[8];\n"
    "uniform vec3 u_local_dir[8];\n"
    "uniform vec3 u_local_color[8];\n"
    "uniform vec3 u_local_params[8];\n"
    "uniform sampler2D u_shadow_map;\n"
    "uniform float u_shadow_texel;\n"
    "uniform float u_use_shadow;\n"
    "uniform vec3 u_camera_pos;\n"
    "uniform float u_fog_density;\n"
    "uniform vec3 u_fog_color;\n"
    "uniform float u_gray;\n"
    "uniform float u_invert;\n"
    "uniform float u_grade;\n"
    "uniform vec3 u_grade_tint;\n"
    "uniform float u_vignette;\n"
    "uniform vec2 u_viewport;\n"
    "in vec3 v_world;\n"
    "in vec3 v_normal;\n"
    "in vec4 v_light_pos;\n"
    "out vec4 frag_color;\n"
    "const float PI = 3.14159265359;\n"
    "float d_ggx(float NoH, float a) { float a2 = a * a; float d = NoH * NoH * (a2 - 1.0) + 1.0; return a2 / max(PI * d * d, 1e-7); }\n"
    "float g_smith(float NoV, float NoL, float r) { float k = (r + 1.0); k = k * k / 8.0; return (NoV / (NoV * (1.0 - k) + k)) * (NoL / (NoL * (1.0 - k) + k)); }\n"
    "vec3 f_schlick(float ct, vec3 F0) { return F0 + (vec3(1.0) - F0) * pow(clamp(1.0 - ct, 0.0, 1.0), 5.0); }\n"
    "vec3 pbr_direct(vec3 N, vec3 V, vec3 L, vec3 radiance, vec3 albedo, float metallic, float roughness, vec3 F0) {\n"
    "  float NoL = max(dot(N, L), 0.0);\n"
    "  if (NoL <= 0.0) return vec3(0.0);\n"
    "  vec3 H = normalize(V + L);\n"
    "  float NoV = max(dot(N, V), 0.001);\n"
    "  float NoH = max(dot(N, H), 0.0);\n"
    "  float VoH = max(dot(V, H), 0.0);\n"
    "  float a = max(roughness * roughness, 0.002);\n"
    "  float D = d_ggx(NoH, a);\n"
    "  float G = g_smith(NoV, NoL, roughness);\n"
    "  vec3 F = f_schlick(VoH, F0);\n"
    "  vec3 spec = (D * G * F) / max(4.0 * NoV * NoL, 1e-4);\n"
    "  vec3 kd = (vec3(1.0) - F) * (1.0 - metallic);\n"
    "  return (kd * albedo + spec) * radiance * NoL;\n"
    "}\n"
    "float shadow_factor(vec3 n) {\n"
    "  vec3 proj = v_light_pos.xyz / max(v_light_pos.w, 1e-5);\n"
    "  if (proj.x < 0.0 || proj.x > 1.0 || proj.y < 0.0 || proj.y > 1.0 || proj.z < 0.0 || proj.z > 1.0) return 1.0;\n"
    "  float ndotl = clamp(dot(n, u_light_dir), 0.0, 1.0);\n"
    "  float bias = 0.0015 + 0.0045 * (1.0 - ndotl);\n"
    "  float lit = 0.0;\n"
    "  for (int x = -1; x <= 1; ++x) for (int y = -1; y <= 1; ++y) {\n"
    "    float d = texture(u_shadow_map, proj.xy + vec2(float(x), float(y)) * u_shadow_texel).r;\n"
    "    lit += (proj.z - bias <= d) ? 1.0 : 0.0;\n"
    "  }\n"
    "  return lit / 9.0;\n"
    "}\n"
    "void main() {\n"
    "  vec3 n = normalize(v_normal);\n"
    "  vec3 V = normalize(u_camera_pos - v_world);\n"
    "  float metallic = clamp(u_metallic, 0.0, 1.0);\n"
    "  float roughness = clamp(u_roughness, 0.03, 1.0);\n"
    "  vec3 albedo = u_base_color;\n"
    "  vec3 F0 = mix(vec3(0.04), albedo, metallic);\n"
    "  float sh = u_use_shadow > 0.5 ? shadow_factor(n) : 1.0;\n"
    "  vec3 col = pbr_direct(n, V, u_light_dir, u_key_color * sh, albedo, metallic, roughness, F0);\n"
    "  col += pbr_direct(n, V, u_fill_dir, u_fill_color, albedo, metallic, roughness, F0);\n"
    "  for (int li = 0; li < 8; ++li) {\n"
    "    if (li >= u_local_count) break;\n"
    "    vec3 ld = u_local_pos[li] - v_world;\n"
    "    float ldist = length(ld);\n"
    "    vec3 L = ld / max(ldist, 1e-4);\n"
    "    float lr = max(u_local_params[li].x, 1e-4);\n"
    "    float att = clamp(1.0 - pow(ldist / lr, 4.0), 0.0, 1.0);\n"
    "    att = att * att / (ldist * ldist + 1.0);\n"
    "    float spot = 1.0;\n"
    "    if (u_local_params[li].y > -1.0) spot = smoothstep(u_local_params[li].y, u_local_params[li].z, dot(-L, u_local_dir[li]));\n"
    "    col += pbr_direct(n, V, L, u_local_color[li] * att * spot, albedo, metallic, roughness, F0);\n"
    "  }\n"
    "  col += albedo * (1.0 - metallic) * u_light_ambient;\n"
    "  col += F0 * u_light_ambient * (1.0 - roughness * 0.75);\n"
    "  col += u_emissive;\n"
    "  if (u_fog_density > 0.0) { float d = length(v_world - u_camera_pos); float f = 1.0 - exp(-d * d * u_fog_density * u_fog_density); col = mix(col, u_fog_color, clamp(f, 0.0, 1.0)); }\n"
    "  if (u_grade > 0.0) col = mix(col, col * u_grade_tint, clamp(u_grade, 0.0, 1.0));\n"
    "  if (u_gray > 0.0) { float g = dot(col, vec3(0.299, 0.587, 0.114)); col = mix(col, vec3(g), clamp(u_gray, 0.0, 1.0)); }\n"
    "  if (u_vignette > 0.0) { vec2 uv = gl_FragCoord.xy / max(u_viewport, vec2(1.0)); vec2 c = uv - 0.5; float v = 1.0 - clamp(u_vignette, 0.0, 2.0) * dot(c, c) * 2.2; col *= clamp(v, 0.0, 1.0); }\n"
    "  if (u_invert > 0.0) col = mix(col, vec3(1.0) - col, clamp(u_invert, 0.0, 1.0));\n"
    "  frag_color = vec4(col, 1.0);\n"
    "}\n";
struct LitProgram {
    unsigned int program{0};
    bool ok{false}, tried{false};
    int u_mvp{-1}, u_model{-1}, u_light_mvp{-1}, u_base{-1}, u_light_dir{-1}, u_light_amb{-1};
    int u_metallic{-1}, u_roughness{-1}, u_emissive{-1};
    int a_pos_loc{0}, a_normal_loc{1};
    int u_fill_dir{-1}, u_fill_color{-1}, u_shadow{-1}, u_texel{-1}, u_use{-1}, u_key_color{-1};
    int u_cam{-1}, u_fogd{-1}, u_fogc{-1}, u_gray{-1}, u_inv{-1}, u_grade{-1}, u_gtint{-1}, u_vig{-1}, u_vport{-1};
    int u_local_count{-1}, u_local_pos{-1}, u_local_dir{-1}, u_local_color{-1}, u_local_params{-1};
#ifdef _WIN32
    PFNGLCREATEPROGRAM pCreate{nullptr};
    PFNGLCREATESHADER pCreateShader{nullptr};
    PFNGLSHADERSOURCE pShaderSource{nullptr};
    PFNGLCOMPILESHADER pCompile{nullptr};
    PFNGLATTACHSHADER pAttach{nullptr};
    PFNGLLINKPROGRAM pLink{nullptr};
    PFNGLUSEPROGRAM pUse{nullptr};
    PFNGLDETACHSHADER pDetach{nullptr};
    PFNGLDELETESHADER pDeleteShader{nullptr};
    PFNGLDELETEPROGRAM pDeleteProgram{nullptr};
    PFNGLGETUNIFORMLOCATION pGetLoc{nullptr};
    PFNGLUNIFORMMATRIX4FV pUniformM4{nullptr};
    PFNGLUNIFORM3F pUniform3{nullptr};
    PFNGLUNIFORM1F pUniform1f{nullptr};
    PFNGLUNIFORM1I pUniform1i{nullptr};
    PFNGLUNIFORM3FV pUniform3v{nullptr};
    typedef void (APIENTRY *PFNGLUNIFORM2F)(int, float, float);
    PFNGLUNIFORM2F pUniform2f{nullptr};
    PFNGLGETPROGRAMIV pGetProgIv{nullptr};
    PFNGLGETSHADERIV pGetShaderIv{nullptr};
    PFNGLGETPROGRAMINFOLOG pGetProgLog{nullptr};
    PFNGLGETSHADERINFOLOG pGetShaderLog{nullptr};
    PFNGLGENVERTEXARRAYS pGenVAO{nullptr};
    PFNGLBINDVERTEXARRAY pBindVAO{nullptr};
    PFNGLDELETEVERTEXARRAYS pDeleteVAO{nullptr};
    PFNGLENABLEVERTEXATTRIBARRAY pEnableAttrib{nullptr};
    PFNGLDISABLEVERTEXATTRIBARRAY pDisableAttrib{nullptr};
    PFNGLVERTEXATTRIBPOINTER pAttribPointer{nullptr};
    PFNGLDRAWARRAYS pDrawArrays{nullptr};
    PFNGLGENBUFFERS pGenBuffers{nullptr};
    PFNGLBINDBUFFER pBindBuffer{nullptr};
    PFNGLBUFFERDATA pBufferData{nullptr};
    PFNGLDELETEBUFFERS pDeleteBuffers{nullptr};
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
        pUniformM4 = reinterpret_cast<PFNGLUNIFORMMATRIX4FV>(get("glUniformMatrix4fv"));
        pUniform3 = reinterpret_cast<PFNGLUNIFORM3F>(get("glUniform3f"));
        pUniform1f = reinterpret_cast<PFNGLUNIFORM1F>(get("glUniform1f"));
        pUniform1i = reinterpret_cast<PFNGLUNIFORM1I>(get("glUniform1i"));
        pUniform3v = reinterpret_cast<PFNGLUNIFORM3FV>(get("glUniform3fv"));
        pUniform2f = reinterpret_cast<PFNGLUNIFORM2F>(get("glUniform2f"));
        pDetach = reinterpret_cast<PFNGLDETACHSHADER>(get("glDetachShader"));
        pDeleteShader = reinterpret_cast<PFNGLDELETESHADER>(get("glDeleteShader"));
        pDeleteProgram = reinterpret_cast<PFNGLDELETEPROGRAM>(get("glDeleteProgram"));
        pGetProgIv = reinterpret_cast<PFNGLGETPROGRAMIV>(get("glGetProgramiv"));
        pGetShaderIv = reinterpret_cast<PFNGLGETSHADERIV>(get("glGetShaderiv"));
        pGetProgLog = reinterpret_cast<PFNGLGETPROGRAMINFOLOG>(get("glGetProgramInfoLog"));
        pGetShaderLog = reinterpret_cast<PFNGLGETSHADERINFOLOG>(get("glGetShaderInfoLog"));
        pGenVAO = reinterpret_cast<PFNGLGENVERTEXARRAYS>(get("glGenVertexArrays"));
        pBindVAO = reinterpret_cast<PFNGLBINDVERTEXARRAY>(get("glBindVertexArray"));
        pDeleteVAO = reinterpret_cast<PFNGLDELETEVERTEXARRAYS>(get("glDeleteVertexArrays"));
        pEnableAttrib = reinterpret_cast<PFNGLENABLEVERTEXATTRIBARRAY>(get("glEnableVertexAttribArray"));
        pDisableAttrib = reinterpret_cast<PFNGLDISABLEVERTEXATTRIBARRAY>(get("glDisableVertexAttribArray"));
        pAttribPointer = reinterpret_cast<PFNGLVERTEXATTRIBPOINTER>(get("glVertexAttribPointer"));
        pDrawArrays = reinterpret_cast<PFNGLDRAWARRAYS>(get("glDrawArrays"));
        pGenBuffers = reinterpret_cast<PFNGLGENBUFFERS>(get("glGenBuffers"));
        pBindBuffer = reinterpret_cast<PFNGLBINDBUFFER>(get("glBindBuffer"));
        pBufferData = reinterpret_cast<PFNGLBUFFERDATA>(get("glBufferData"));
        pDeleteBuffers = reinterpret_cast<PFNGLDELETEBUFFERS>(get("glDeleteBuffers"));
        return pCreate && pCreateShader && pShaderSource && pCompile && pAttach && pLink && pUse && pGetLoc && pUniformM4 && pUniform3 && pUniform1f && pUniform1i && pGenVAO && pBindVAO && pEnableAttrib && pDisableAttrib && pAttribPointer && pDrawArrays;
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
        int status = 0; pGetShaderIv(out, 0x8B81 /*GL_COMPILE_STATUS*/, &status);
        if (!status) {
            char buf[1024]{}; pGetShaderLog(out, 1024, nullptr, buf);
            std::fprintf(stderr, "[Shader] compile failed: %s\n", buf);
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
        unsigned int vs = 0, fs = 0;
        if (!load()) { std::fprintf(stderr, "[Shader] shader entry points unavailable, falling back to fixed-function\n"); return false; }
        if (!compile_one(0x8B31 /*GL_VERTEX_SHADER*/, kLitVertexShader, vs)) return false;
        if (!compile_one(0x8B30 /*GL_FRAGMENT_SHADER*/, kLitFragmentShader, fs)) return false;
        program = pCreate();
        // Attribute locations resolved after link via glGetAttribLocation (stored below).
        pAttach(program, vs); pAttach(program, fs);
        pLink(program);
        int status = 0; pGetProgIv(program, 0x8B82 /*GL_LINK_STATUS*/, &status);

        if (!status) {
            char buf[1024]{}; pGetProgLog(program, 1024, nullptr, buf);
            std::fprintf(stderr, "[Shader] link failed: %s\n", buf);
            return false;
        }
        pDetach(program, vs); pDetach(program, fs);
        pDeleteShader(vs); pDeleteShader(fs);
        u_mvp = pGetLoc(program, "u_mvp");
        u_model = pGetLoc(program, "u_model");
        u_light_mvp = pGetLoc(program, "u_light_mvp");
        u_base = pGetLoc(program, "u_base_color");
        u_metallic = pGetLoc(program, "u_metallic");
        u_roughness = pGetLoc(program, "u_roughness");
        u_emissive = pGetLoc(program, "u_emissive");
        u_light_dir = pGetLoc(program, "u_light_dir");
        u_light_amb = pGetLoc(program, "u_light_ambient");
        u_fill_dir = pGetLoc(program, "u_fill_dir");
        u_fill_color = pGetLoc(program, "u_fill_color");
        u_shadow = pGetLoc(program, "u_shadow_map");
        u_texel = pGetLoc(program, "u_shadow_texel");
        u_use = pGetLoc(program, "u_use_shadow");
        u_key_color = pGetLoc(program, "u_key_color");
        u_cam = pGetLoc(program, "u_camera_pos"); u_fogd = pGetLoc(program, "u_fog_density"); u_fogc = pGetLoc(program, "u_fog_color");
        u_gray = pGetLoc(program, "u_gray"); u_inv = pGetLoc(program, "u_invert"); u_grade = pGetLoc(program, "u_grade");
        u_gtint = pGetLoc(program, "u_grade_tint"); u_vig = pGetLoc(program, "u_vignette"); u_vport = pGetLoc(program, "u_viewport");
        u_local_count = pGetLoc(program, "u_local_count");
        u_local_pos = pGetLoc(program, "u_local_pos[0]");
        u_local_dir = pGetLoc(program, "u_local_dir[0]");
        u_local_color = pGetLoc(program, "u_local_color[0]");
        u_local_params = pGetLoc(program, "u_local_params[0]");
        { void* gp = shader_gl_proc("glGetAttribLocation"); if (gp) { typedef int (APIENTRY *PFN)(unsigned int, const char*); auto f = reinterpret_cast<PFN>(gp); int lp = f(program, "a_pos"); int ln = f(program, "a_normal"); if (lp >= 0) a_pos_loc = lp; if (ln >= 0) a_normal_loc = ln; } }
        pGenVAO(1, &vao);
        if (!vao) { std::fprintf(stderr, "[Shader] VAO gen failed, fixed fallback\n"); return false; }
        if (pGenBuffers) { pGenBuffers(1, &vbo); pBindBuffer(0x8892 /*GL_ARRAY_BUFFER*/, vbo); pBindBuffer(0x8892, 0); }
        ok = true;
        return true;
#else
        return false;
#endif
    }
    void bind() { if (ok && pUse) pUse(program); }
    void unbind() { if (ok && pUse) pUse(0); }
    void set_m4(int loc, const float* m) { if (ok && loc >= 0 && pUniformM4) pUniformM4(loc, 1, 0, m); }
    void set_3(int loc, float x, float y, float z) { if (ok && loc >= 0 && pUniform3) pUniform3(loc, x, y, z); }
    void set_1f(int loc, float v) { if (ok && loc >= 0 && pUniform1f) pUniform1f(loc, v); }
    void set_1i(int loc, int v) { if (ok && loc >= 0 && pUniform1i) pUniform1i(loc, v); }
    void set_3v(int loc, int count, const float* v) { if (ok && loc >= 0 && pUniform3v && count > 0) pUniform3v(loc, count, v); }
    void set_2f(int loc, float x, float y) { if (ok && loc >= 0 && pUniform2f) pUniform2f(loc, x, y); }
    // Draw interleaved [pos(3), normal(3)] vertices. Uploads into the
    // scratch VBO each call (primitives are tiny; simplicity first).
    void draw_interleaved(const float* verts, int count, int stride_bytes, int pos_off, int norm_off) {
        if (!ok || !vao || count <= 0 || !pBindVAO || !pDrawArrays || !pAttribPointer) return;
        pBindVAO(vao);
        if (vbo && pBufferData) { pBindBuffer(0x8892, vbo); pBufferData(0x8892, stride_bytes * count, verts, 0x88E0 /*GL_STREAM_DRAW*/); }
        pEnableAttrib(static_cast<unsigned int>(a_pos_loc)); pEnableAttrib(static_cast<unsigned int>(a_normal_loc));
        const void* base = vbo ? nullptr : verts;
        pAttribPointer(static_cast<unsigned int>(a_pos_loc), 3, 0x1406 /*GL_FLOAT*/, 0, stride_bytes, reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(base) + pos_off));
        pAttribPointer(static_cast<unsigned int>(a_normal_loc), 3, 0x1406, 0, stride_bytes, reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(base) + norm_off));
        pDrawArrays(0x0004 /*GL_TRIANGLES*/, 0, count);
        pDisableAttrib(static_cast<unsigned int>(a_pos_loc)); pDisableAttrib(static_cast<unsigned int>(a_normal_loc));
        pBindVAO(0);
    }
};
} // namespace crumblt::render
