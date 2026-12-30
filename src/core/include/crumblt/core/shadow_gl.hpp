#pragma once
// Depth shadow map (GL 2.1 fixed-function). Included ONLY by the two app
// renderers (client_render.cpp / studio_render.cpp), which link OpenGL.
// Core library, server and tests never compile this header.
//
// Technique: render shadow casters into a depth texture attached to a
// framebuffer object from the key light's point of view (fixed orthographic
// frustum around the camera target). Receiving surfaces sample that depth
// texture projectively (GL_EYE_LINEAR texgen planes encoding
// bias * ortho * viewLight * inverse(viewCamera)) with fixed-function depth
// compare (LEQUAL, border 1.0 = lit outside the frustum) and a COMBINE /
// INTERPOLATE stage that replaces shadowed fragments with a floor grey.
// No shaders required.
//
// NOTE: MinGW's <GL/gl.h> is bare GL 1.1, so the extension constants below are
// hand-declared. Get them right: GL_COLOR_ATTACHMENT0 is 0x8CE0 and
// GL_FRAMEBUFFER_COMPLETE is 0x8CD5 (a previous version had wrong values,
// which made every attachment fail with GL_INVALID_ENUM).
#include <GL/gl.h>
#ifndef GL_TEXTURE0
#define GL_TEXTURE0 0x84C0
#endif
#ifndef GL_MAX_TEXTURE_UNITS
#define GL_MAX_TEXTURE_UNITS 0x84E2
#endif
#ifndef GL_TEXTURE_ENV_MODE
#define GL_TEXTURE_ENV_MODE 0x2200
#endif
#ifndef GL_TEXTURE_ENV_COLOR
#define GL_TEXTURE_ENV_COLOR 0x2201
#endif
#ifndef GL_COMBINE
#define GL_COMBINE 0x8570
#endif
#ifndef GL_COMBINE_RGB
#define GL_COMBINE_RGB 0x8571
#endif
#ifndef GL_INTERPOLATE
#define GL_INTERPOLATE 0x8575
#endif
#ifndef GL_SRC0_RGB
#define GL_SRC0_RGB 0x8580
#endif
#ifndef GL_SRC1_RGB
#define GL_SRC1_RGB 0x8581
#endif
#ifndef GL_SRC2_RGB
#define GL_SRC2_RGB 0x8582
#endif
#ifndef GL_CONSTANT
#define GL_CONSTANT 0x8576
#endif
#ifndef GL_PREVIOUS
#define GL_PREVIOUS 0x8578
#endif
#ifndef GL_OPERAND0_RGB
#define GL_OPERAND0_RGB 0x8590
#endif
#ifndef GL_OPERAND1_RGB
#define GL_OPERAND1_RGB 0x8591
#endif
#ifndef GL_OPERAND2_RGB
#define GL_OPERAND2_RGB 0x8592
#endif
#ifndef GL_SRC_COLOR
#define GL_SRC_COLOR 0x0300
#endif
#ifndef GL_TEXTURE_GEN_S
#define GL_TEXTURE_GEN_S 0x0C60
#endif
#ifndef GL_TEXTURE_GEN_T
#define GL_TEXTURE_GEN_T 0x0C61
#endif
#ifndef GL_TEXTURE_GEN_R
#define GL_TEXTURE_GEN_R 0x0C62
#endif
#ifndef GL_TEXTURE_GEN_MODE
#define GL_TEXTURE_GEN_MODE 0x2500
#endif
#ifndef GL_EYE_LINEAR
#define GL_EYE_LINEAR 0x2400
#endif
#ifndef GL_EYE_PLANE
#define GL_EYE_PLANE 0x2502
#endif
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
#ifndef GL_FRAMEBUFFER_BINDING
#define GL_FRAMEBUFFER_BINDING 0x8CA6
#endif
#ifndef GL_DEPTH_ATTACHMENT
#define GL_DEPTH_ATTACHMENT 0x8D00
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_DEPTH_COMPONENT
#define GL_DEPTH_COMPONENT 0x1902
#endif
#ifndef GL_TEXTURE_COMPARE_MODE
#define GL_TEXTURE_COMPARE_MODE 0x884C
#endif
#ifndef GL_TEXTURE_COMPARE_FUNC
#define GL_TEXTURE_COMPARE_FUNC 0x884D
#endif
#ifndef GL_COMPARE_R_TO_TEXTURE
#define GL_COMPARE_R_TO_TEXTURE 0x884E
#endif
#ifndef GL_DEPTH_TEXTURE_MODE
#define GL_DEPTH_TEXTURE_MODE 0x884B
#endif
#ifndef GL_TEXTURE_BORDER_COLOR
#define GL_TEXTURE_BORDER_COLOR 0x1004
#endif
#ifndef GL_CLAMP_TO_BORDER
#define GL_CLAMP_TO_BORDER 0x812D
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef void (APIENTRY *PFNGLACTIVETEXTUREPROC2)(GLenum);
typedef void (APIENTRY *PFNGLGENFRAMEBUFFERSPROC)(GLsizei, GLuint*);
typedef void (APIENTRY *PFNGLBINDFRAMEBUFFERPROC)(GLenum, GLuint);
typedef void (APIENTRY *PFNGLFRAMEBUFFERTEXTURE2DPROC)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (APIENTRY *PFNGLCHECKFRAMEBUFFERSTATUSPROC)(GLenum);
typedef void (APIENTRY *PFNGLDELETEFRAMEBUFFERSPROC)(GLsizei, const GLuint*);
#endif
#include <cmath>
#include <cstdio>
#include "crumblt/core/render_quality.hpp"
namespace crumblt::render {
inline void* shadow_gl_proc(const char* name) {
#ifdef _WIN32
    // wglGetProcAddress can return a non-null stub on some drivers; go through
    // the current SDL GL context first, then fall back to wgl / opengl32.
    typedef void* (WINAPI *PFNSDLGETPROC)(const char*);
    static PFNSDLGETPROC sdl_get = nullptr;
    static bool sdl_tried = false;
    if (!sdl_tried) {
        sdl_tried = true;
        HMODULE sdl = GetModuleHandleA("SDL3.dll");
        if (sdl) sdl_get = reinterpret_cast<PFNSDLGETPROC>(GetProcAddress(sdl, "SDL_GL_GetProcAddress"));
    }
    if (sdl_get) { void* p = sdl_get(name); if (p) return p; }
    void* wp = reinterpret_cast<void*>(wglGetProcAddress(name));
    if (wp) return wp;
    HMODULE opengl = GetModuleHandleA("opengl32.dll");
    if (opengl) { void* p = reinterpret_cast<void*>(GetProcAddress(opengl, name)); if (p) return p; }
    return nullptr;
#else
    (void)name; return nullptr;
#endif
}
inline void shadow_active_texture(GLenum unit) {
#ifdef _WIN32
    static PFNGLACTIVETEXTUREPROC2 active_fn = nullptr;
    static bool active_tried = false;
    if (!active_tried) {
        active_tried = true;
        active_fn = reinterpret_cast<PFNGLACTIVETEXTUREPROC2>(shadow_gl_proc("glActiveTexture"));
        if (!active_fn) active_fn = reinterpret_cast<PFNGLACTIVETEXTUREPROC2>(shadow_gl_proc("glActiveTextureARB"));
    }
    if (active_fn) active_fn(unit);
#else
    (void)unit;
#endif
}
struct ShadowMap {
    unsigned int fbo{0}, depth_tex{0};
    int size{0};
    unsigned int unit{0};
    // GL draw framebuffer that was bound before begin_depth_pass(). Qt's
    // QOpenGLWidget renders into an FBO, so the shadow pass must restore this
    // instead of assuming the window's default framebuffer (0).
    unsigned int saved_fbo{0};
    bool ok{false}, tried{false};
#ifdef _WIN32
    PFNGLGENFRAMEBUFFERSPROC pGenFBO{nullptr};
    PFNGLBINDFRAMEBUFFERPROC pBindFBO{nullptr};
    PFNGLFRAMEBUFFERTEXTURE2DPROC pFBOTex{nullptr};
    PFNGLCHECKFRAMEBUFFERSTATUSPROC pCheckFBO{nullptr};
    PFNGLDELETEFRAMEBUFFERSPROC pDelFBO{nullptr};
#endif
    bool load_procs() {
#ifdef _WIN32
        pGenFBO = reinterpret_cast<PFNGLGENFRAMEBUFFERSPROC>(shadow_gl_proc("glGenFramebuffers"));
        pBindFBO = reinterpret_cast<PFNGLBINDFRAMEBUFFERPROC>(shadow_gl_proc("glBindFramebuffer"));
        pFBOTex = reinterpret_cast<PFNGLFRAMEBUFFERTEXTURE2DPROC>(shadow_gl_proc("glFramebufferTexture2D"));
        pCheckFBO = reinterpret_cast<PFNGLCHECKFRAMEBUFFERSTATUSPROC>(shadow_gl_proc("glCheckFramebufferStatus"));
        pDelFBO = reinterpret_cast<PFNGLDELETEFRAMEBUFFERSPROC>(shadow_gl_proc("glDeleteFramebuffers"));
        return pGenFBO && pBindFBO && pFBOTex && pCheckFBO && pDelFBO;
#else
        return false;
#endif
    }
    bool ensure() {
        if (tried) return ok;
        tried = true;
        if (!load_procs()) { std::fprintf(stderr, "[Renderer] shadow map: FBO entry points unavailable, shadows disabled\n"); return false; }
        GLint max_tex_units = 0, max_tex_size = 0;
        glGetIntegerv(GL_MAX_TEXTURE_UNITS, &max_tex_units);
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex_size);
        if (max_tex_units < 2) { std::fprintf(stderr, "[Renderer] shadow map: <2 texture units, shadows disabled\n"); return false; }
        unit = static_cast<unsigned int>(max_tex_units - 1);
        size = static_cast<int>(kShadowMapSize);
        while (size > 64 && max_tex_size > 0 && size > max_tex_size) size /= 2;
        glGenTextures(1, &depth_tex);
        glBindTexture(GL_TEXTURE_2D, depth_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
        const GLfloat border[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, size, size, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
        glBindTexture(GL_TEXTURE_2D, 0);
        pGenFBO(1, &fbo);
        GLint previous_fbo = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous_fbo);
        pBindFBO(GL_FRAMEBUFFER, fbo);
        pFBOTex(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth_tex, 0);
        const GLenum status = pCheckFBO(GL_FRAMEBUFFER);
        pBindFBO(GL_FRAMEBUFFER, static_cast<GLuint>(previous_fbo));
        glGetError();
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            std::fprintf(stderr, "[Renderer] shadow map: FBO incomplete (0x%x), shadows disabled\n", status);
            if (depth_tex) glDeleteTextures(1, &depth_tex);
            if (pDelFBO && fbo) pDelFBO(1, &fbo);
            depth_tex = fbo = 0;
            return false;
        }
        ok = true;
        return true;
    }
    // Depth pass: identity projection -> ortho * lookAt(light) (world space).
    // Caller draws casters between begin_depth_pass and end_depth_pass.
    // half_extent sizes the ortho frustum (and near/far with it); the texgen
    // builder uses the same value, so pass shadow_half_extent_for_distance(...)
    // through both or shadows will sample the wrong part of the map.
    float half_extent{kShadowHalfExtent};
    bool begin_depth_pass(const crumblt::math::Vec3& target_center, const crumblt::math::Vec3& light_dir,
                          float half_extent_arg = kShadowHalfExtent) {
        if (!ensure()) return false;
        half_extent = std::clamp(half_extent_arg, 1.0f, kShadowHalfExtent);
        const float he = half_extent;
        const ShadowBasis b = shadow_light_basis(light_dir);
        const float texel = (2.0f * he) / static_cast<float>(size);
        crumblt::math::Vec3 center = target_center;
        {
            const float lx = b.right.x * center.x + b.right.y * center.y + b.right.z * center.z;
            const float ly = b.up.x * center.x + b.up.y * center.y + b.up.z * center.z;
            const float slx = std::round(lx / texel) * texel;
            const float sly = std::round(ly / texel) * texel;
            center = center + b.right * (slx - lx) + b.up * (sly - ly);
        }
        const crumblt::math::Vec3 eye = center + light_dir * shadow_eye_distance_for_half_extent(he);
        glPushAttrib(GL_VIEWPORT_BIT | GL_COLOR_BUFFER_BIT | GL_ENABLE_BIT | GL_TEXTURE_BIT |
                     GL_DEPTH_BUFFER_BIT | GL_FOG_BIT | GL_LIGHTING_BIT | GL_POLYGON_BIT | GL_SCISSOR_BIT);
        GLint previous_fbo = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous_fbo);
        saved_fbo = static_cast<unsigned int>(previous_fbo);
        pBindFBO(GL_FRAMEBUFFER, fbo);
        glViewport(0, 0, size, size);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        glDisable(GL_LIGHTING); glDisable(GL_COLOR_MATERIAL);
        glDisable(GL_TEXTURE_2D); glDisable(GL_BLEND); glDisable(GL_FOG);
        glDisable(GL_ALPHA_TEST); glDisable(GL_CULL_FACE);
        glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL); glDepthMask(GL_TRUE);
        glClearDepth(1.0);
        glClear(GL_DEPTH_BUFFER_BIT);
        glMatrixMode(GL_PROJECTION); glPushMatrix(); glLoadIdentity();
        float ortho[16]; mat4_ortho(-he, he, -he, he,
                                     shadow_near_for_half_extent(he), shadow_far_for_half_extent(he), ortho);
        glMultMatrixf(ortho);
        glMatrixMode(GL_MODELVIEW); glPushMatrix(); glLoadIdentity();
        float view[16]; mat4_look_at_view(b.right, b.up, b.back, eye, view);
        glMultMatrixf(view);
        return true;
    }
    void end_depth_pass() {
        glMatrixMode(GL_MODELVIEW); glPopMatrix();
        glMatrixMode(GL_PROJECTION); glPopMatrix();
        pBindFBO(GL_FRAMEBUFFER, saved_fbo);
        glPopAttrib();
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDepthMask(GL_TRUE);
        glGetError();
    }
    // Receiver stage on the last texture unit (models use unit 0):
    //   result = mix(CONSTANT floor grey, PREVIOUS lit color, compare)
    // compare is 0 in shadow / 1 lit (depth compare returns luminance). Lit
    // fragments pass through unchanged; shadowed fragments become floor grey.
    void apply_receiver(const float texgen_matrix[16]) {
        if (!ok) return;
        crumblt::render::shadow_active_texture(GL_TEXTURE0 + unit);
        glBindTexture(GL_TEXTURE_2D, depth_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_R_TO_TEXTURE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
        const GLfloat border[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border);
        glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_TEXTURE_MODE, GL_LUMINANCE);
        // GL_EYE_PLANE coefficients are one row of the column-major matrix:
        // s = m[0]*x + m[4]*y + m[8]*z + m[12], etc.
        const GLfloat plane_s[4] = {texgen_matrix[0], texgen_matrix[4], texgen_matrix[8], texgen_matrix[12]};
        const GLfloat plane_t[4] = {texgen_matrix[1], texgen_matrix[5], texgen_matrix[9], texgen_matrix[13]};
        const GLfloat plane_r[4] = {texgen_matrix[2], texgen_matrix[6], texgen_matrix[10], texgen_matrix[14]};
        glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
        glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
        glTexGeni(GL_R, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
        // GL_EYE_LINEAR planes are multiplied by the inverse of the modelview
        // matrix in effect at the glTexGen call. Our planes map EYE coordinates
        // to light clip space, so specify them under an identity modelview.
        glMatrixMode(GL_MODELVIEW);
        glPushMatrix();
        glLoadIdentity();
        glTexGenfv(GL_S, GL_EYE_PLANE, plane_s);
        glTexGenfv(GL_T, GL_EYE_PLANE, plane_t);
        glTexGenfv(GL_R, GL_EYE_PLANE, plane_r);
        glPopMatrix();
        glDisable(GL_TEXTURE_GEN_Q);
        glEnable(GL_TEXTURE_GEN_S); glEnable(GL_TEXTURE_GEN_T); glEnable(GL_TEXTURE_GEN_R);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
        // INTERPOLATE = Arg0*Arg2 + Arg1*(1-Arg2); Arg2 is the compare
        // result (1 = lit, 0 = shadowed), so keep PREVIOUS when lit and fall
        // back to the constant shadow colour when shadowed.
        glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_INTERPOLATE);
        glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, GL_PREVIOUS);
        glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, GL_CONSTANT);
        glTexEnvi(GL_TEXTURE_ENV, GL_SRC2_RGB, GL_TEXTURE);
        const GLfloat shadow_color[4] = {0.32f, 0.33f, 0.36f, 1.0f};
        glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, shadow_color);
        glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, GL_SRC_COLOR);
        glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB, GL_SRC_COLOR);
        glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND2_RGB, GL_SRC_COLOR);
        glEnable(GL_TEXTURE_2D);
        crumblt::render::shadow_active_texture(GL_TEXTURE0);
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(2.0f, 4.0f);
    }
    void remove_receiver() {
        crumblt::render::shadow_active_texture(GL_TEXTURE0 + unit);
        glDisable(GL_TEXTURE_2D);
        glDisable(GL_TEXTURE_GEN_S); glDisable(GL_TEXTURE_GEN_T); glDisable(GL_TEXTURE_GEN_R);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glBindTexture(GL_TEXTURE_2D, 0);
        crumblt::render::shadow_active_texture(GL_TEXTURE0);
        glDisable(GL_POLYGON_OFFSET_FILL);
    }
};
} // namespace crumblt::render
