#include <iostream>
#include <string>
#include <chrono>
#include <thread>
#include <csignal>
#include <atomic>
#include <optional>
#include <sstream>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <cctype>
#include <cstdlib>
#include <mutex>

#include <SDL3/SDL.h>
#include <SDL3/SDL_opengl.h>
#include <GL/gl.h>
#include <GL/glu.h>
#include <enet/enet.h>

#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_opengl3.h"
#include "misc/cpp/imgui_stdlib.h"
#include "ImGuizmo.h"

#include "crumblt/core/ecs.hpp"
#include "crumblt/core/room_state.hpp"
#include "crumblt/core/assets.hpp"
#include "crumblt/core/wasm_sandbox.hpp"
#include "crumblt/core/physics.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#endif

namespace {
    std::atomic<bool> g_running{true};
    bool g_enet_ready = false;
    int g_last_draw_calls = 0;

    struct EnetScope {
        bool initialized{false};
        EnetScope() { initialized = (enet_initialize() == 0); }
        ~EnetScope() { if (initialized) enet_deinitialize(); }
        EnetScope(const EnetScope&) = delete;
        EnetScope& operator=(const EnetScope&) = delete;
    };

    void signal_handler(int signal) {
        if (signal == SIGINT || signal == SIGTERM) {
            std::cout << "\n[Studio] Shutting down...\n";
            g_running = false;
        }
    }

    void setup_perspective(float fov_deg, float aspect, float near_z, float far_z) {
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        float fov_rad = fov_deg * (3.1415926535f / 180.0f);
        float top = near_z * std::tan(fov_rad * 0.5f);
        float bottom = -top;
        float right = top * aspect;
        float left = -right;
        glFrustum(left, right, bottom, top, near_z, far_z);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
    }

    void draw_grid(float size = 15.0f, float step = 1.0f) {
        glBegin(GL_LINES);
        glColor3f(0.22f, 0.25f, 0.32f);
        for (float i = -size; i <= size; i += step) {
            glVertex3f(i, 0.0f, -size);
            glVertex3f(i, 0.0f, size);
            glVertex3f(-size, 0.0f, i);
            glVertex3f(size, 0.0f, i);
        }
        glEnd();
    }

    // --- Transform math helpers (column-major, OpenGL convention) -----------

    struct Mat4 {
        float m[16]{};

        static Mat4 identity() {
            Mat4 result;
            result.m[0] = result.m[5] = result.m[10] = result.m[15] = 1.0f;
            return result;
        }
    };

    Mat4 mat4_multiply(const Mat4& a, const Mat4& b) {
        Mat4 out;
        for (int col = 0; col < 4; ++col) {
            for (int row = 0; row < 4; ++row) {
                float sum = 0.0f;
                for (int k = 0; k < 4; ++k) {
                    sum += a.m[k * 4 + row] * b.m[col * 4 + k];
                }
                out.m[col * 4 + row] = sum;
            }
        }
        return out;
    }

    // Mirrors setup_perspective() so gizmos line up with the fixed-function render.
    Mat4 mat4_perspective(float fov_deg, float aspect, float near_z, float far_z) {
        Mat4 out;
        const float fov_rad = fov_deg * (3.1415926535f / 180.0f);
        const float top = near_z * std::tan(fov_rad * 0.5f);
        const float bottom = -top;
        const float right = top * aspect;
        const float left = -right;

        out.m[0] = 2.0f * near_z / (right - left);
        out.m[5] = 2.0f * near_z / (top - bottom);
        out.m[8] = (right + left) / (right - left);
        out.m[9] = (top + bottom) / (top - bottom);
        out.m[10] = -(far_z + near_z) / (far_z - near_z);
        out.m[11] = -1.0f;
        out.m[14] = -(2.0f * far_z * near_z) / (far_z - near_z);
        return out;
    }

    // Mirrors gluLookAt() used by render_scene_3d().
    Mat4 mat4_look_at(const crumblt::math::Vec3& eye, const crumblt::math::Vec3& target,
                      const crumblt::math::Vec3& up) {
        const crumblt::math::Vec3 forward = (target - eye).normalized();
        const crumblt::math::Vec3 side(
            forward.y * up.z - forward.z * up.y,
            forward.z * up.x - forward.x * up.z,
            forward.x * up.y - forward.y * up.x);
        const crumblt::math::Vec3 s = side.normalized();
        const crumblt::math::Vec3 u(
            s.y * forward.z - s.z * forward.y,
            s.z * forward.x - s.x * forward.z,
            s.x * forward.y - s.y * forward.x);

        Mat4 out = Mat4::identity();
        out.m[0] = s.x;        out.m[4] = s.y;        out.m[8] = s.z;        out.m[12] = -s.dot(eye);
        out.m[1] = u.x;        out.m[5] = u.y;        out.m[9] = u.z;        out.m[13] = -u.dot(eye);
        out.m[2] = -forward.x; out.m[6] = -forward.y; out.m[10] = -forward.z; out.m[14] = forward.dot(eye);
        return out;
    }

    Mat4 mat4_from_trs(const crumblt::math::Vec3& position, const crumblt::math::Quat& rotation,
                       const crumblt::math::Vec3& scale) {
        const float x = rotation.x, y = rotation.y, z = rotation.z, w = rotation.w;
        Mat4 out;
        out.m[0] = (1.0f - 2.0f * (y * y + z * z)) * scale.x;
        out.m[1] = (2.0f * (x * y + w * z)) * scale.x;
        out.m[2] = (2.0f * (x * z - w * y)) * scale.x;
        out.m[4] = (2.0f * (x * y - w * z)) * scale.y;
        out.m[5] = (1.0f - 2.0f * (x * x + z * z)) * scale.y;
        out.m[6] = (2.0f * (y * z + w * x)) * scale.y;
        out.m[8] = (2.0f * (x * z + w * y)) * scale.z;
        out.m[9] = (2.0f * (y * z - w * x)) * scale.z;
        out.m[10] = (1.0f - 2.0f * (x * x + y * y)) * scale.z;
        out.m[12] = position.x;
        out.m[13] = position.y;
        out.m[14] = position.z;
        out.m[15] = 1.0f;
        return out;
    }

    crumblt::math::Quat quat_from_matrix(const Mat4& matrix) {
        // Rows of the (possibly scaled) rotation basis, column-major storage.
        const float r00 = matrix.m[0], r10 = matrix.m[1], r20 = matrix.m[2];
        const float r01 = matrix.m[4], r11 = matrix.m[5], r21 = matrix.m[6];
        const float r02 = matrix.m[8], r12 = matrix.m[9], r22 = matrix.m[10];

        crumblt::math::Quat q;
        const float trace = r00 + r11 + r22;
        if (trace > 0.0f) {
            const float s = std::sqrt(trace + 1.0f) * 2.0f;
            q.w = 0.25f * s;
            q.x = (r21 - r12) / s;
            q.y = (r02 - r20) / s;
            q.z = (r10 - r01) / s;
        } else if (r00 > r11 && r00 > r22) {
            const float s = std::sqrt(1.0f + r00 - r11 - r22) * 2.0f;
            q.w = (r21 - r12) / s;
            q.x = 0.25f * s;
            q.y = (r01 + r10) / s;
            q.z = (r02 + r20) / s;
        } else if (r11 > r22) {
            const float s = std::sqrt(1.0f + r11 - r00 - r22) * 2.0f;
            q.w = (r02 - r20) / s;
            q.x = (r01 + r10) / s;
            q.y = 0.25f * s;
            q.z = (r12 + r21) / s;
        } else {
            const float s = std::sqrt(1.0f + r22 - r00 - r11) * 2.0f;
            q.w = (r10 - r01) / s;
            q.x = (r02 + r20) / s;
            q.y = (r12 + r21) / s;
            q.z = 0.25f * s;
        }

        const float len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
        if (len > 0.00001f) {
            q.x /= len; q.y /= len; q.z /= len; q.w /= len;
        } else {
            q = crumblt::math::Quat::identity();
        }
        return q;
    }

    void mat4_to_trs(const Mat4& matrix, crumblt::math::Vec3& position,
                     crumblt::math::Quat& rotation, crumblt::math::Vec3& scale) {
        position = crumblt::math::Vec3(matrix.m[12], matrix.m[13], matrix.m[14]);

        scale.x = std::sqrt(matrix.m[0] * matrix.m[0] + matrix.m[1] * matrix.m[1] + matrix.m[2] * matrix.m[2]);
        scale.y = std::sqrt(matrix.m[4] * matrix.m[4] + matrix.m[5] * matrix.m[5] + matrix.m[6] * matrix.m[6]);
        scale.z = std::sqrt(matrix.m[8] * matrix.m[8] + matrix.m[9] * matrix.m[9] + matrix.m[10] * matrix.m[10]);

        Mat4 rotation_only = matrix;
        rotation_only.m[12] = rotation_only.m[13] = rotation_only.m[14] = 0.0f;
        rotation_only.m[15] = 1.0f;

        // Detect mirrored bases (negative determinant) and fold the flip into X scale.
        const float det =
            matrix.m[0] * (matrix.m[5] * matrix.m[10] - matrix.m[6] * matrix.m[9]) -
            matrix.m[4] * (matrix.m[1] * matrix.m[10] - matrix.m[2] * matrix.m[9]) +
            matrix.m[8] * (matrix.m[1] * matrix.m[6] - matrix.m[2] * matrix.m[5]);
        if (det < 0.0f) {
            scale.x = -scale.x;
        }

        const float ix = (std::fabs(scale.x) > 0.00001f) ? 1.0f / std::fabs(scale.x) : 0.0f;
        const float iy = (std::fabs(scale.y) > 0.00001f) ? 1.0f / std::fabs(scale.y) : 0.0f;
        const float iz = (std::fabs(scale.z) > 0.00001f) ? 1.0f / std::fabs(scale.z) : 0.0f;
        for (int row = 0; row < 3; ++row) {
            rotation_only.m[0 * 4 + row] *= ix;
            rotation_only.m[1 * 4 + row] *= iy;
            rotation_only.m[2 * 4 + row] *= iz;
        }

        rotation = quat_from_matrix(rotation_only);
    }

    // Intrinsic Z-Y-X (yaw, pitch, roll) Euler angles in degrees.
    crumblt::math::Vec3 quat_to_euler_deg(const crumblt::math::Quat& q) {
        const float sin_pitch = std::max(-1.0f, std::min(1.0f, 2.0f * (q.w * q.y - q.z * q.x)));
        const float pitch = std::asin(sin_pitch);
        const float roll = std::atan2(2.0f * (q.w * q.x + q.y * q.z),
                                      1.0f - 2.0f * (q.x * q.x + q.y * q.y));
        const float yaw = std::atan2(2.0f * (q.w * q.z + q.x * q.y),
                                     1.0f - 2.0f * (q.y * q.y + q.z * q.z));
        constexpr float kRadToDeg = 57.29577951308232f;
        return crumblt::math::Vec3(roll * kRadToDeg, pitch * kRadToDeg, yaw * kRadToDeg);
    }

    crumblt::math::Quat euler_deg_to_quat(const crumblt::math::Vec3& euler_deg) {
        constexpr float kDegToRad = 0.017453292519943295f;
        const float cr = std::cos(euler_deg.x * 0.5f * kDegToRad);
        const float sr = std::sin(euler_deg.x * 0.5f * kDegToRad);
        const float cp = std::cos(euler_deg.y * 0.5f * kDegToRad);
        const float sp = std::sin(euler_deg.y * 0.5f * kDegToRad);
        const float cy = std::cos(euler_deg.z * 0.5f * kDegToRad);
        const float sy = std::sin(euler_deg.z * 0.5f * kDegToRad);

        crumblt::math::Quat q;
        q.w = cr * cp * cy + sr * sp * sy;
        q.x = sr * cp * cy - cr * sp * sy;
        q.y = cr * sp * cy + sr * cp * sy;
        q.z = cr * cp * sy - sr * sp * cy;
        return q;
    }

    void draw_cube(float s = 1.0f, float r = 0.85f, float g = 0.55f, float b = 0.25f) {
        float h = s * 0.5f;
        glBegin(GL_QUADS);
        glColor3f(r, g, b);
        glVertex3f(-h, -h,  h); glVertex3f( h, -h,  h); glVertex3f( h,  h,  h); glVertex3f(-h,  h,  h);
        glColor3f(r * 0.7f, g * 0.7f, b * 0.7f);
        glVertex3f(-h, -h, -h); glVertex3f(-h,  h, -h); glVertex3f( h,  h, -h); glVertex3f( h, -h, -h);
        glColor3f(r * 1.15f, g * 1.15f, b * 1.15f);
        glVertex3f(-h,  h, -h); glVertex3f(-h,  h,  h); glVertex3f( h,  h,  h); glVertex3f( h,  h, -h);
        glColor3f(r * 0.5f, g * 0.5f, b * 0.5f);
        glVertex3f(-h, -h, -h); glVertex3f( h, -h, -h); glVertex3f( h, -h,  h); glVertex3f(-h, -h,  h);
        glColor3f(r * 0.9f, g * 0.9f, b * 0.9f);
        glVertex3f( h, -h, -h); glVertex3f( h,  h, -h); glVertex3f( h,  h,  h); glVertex3f( h, -h,  h);
        glColor3f(r * 0.8f, g * 0.8f, b * 0.8f);
        glVertex3f(-h, -h, -h); glVertex3f(-h, -h,  h); glVertex3f(-h,  h,  h); glVertex3f(-h,  h, -h);
        glEnd();
    }

    // Unit cube with per-face UVs, used when a creator assigns an imported
    // texture to a primitive entity.
    void draw_textured_cube(float s = 1.0f, float r = 1.0f, float g = 1.0f, float b = 1.0f) {
        const float h = s * 0.5f;
        glColor3f(r, g, b);
        glBegin(GL_QUADS);
        // +Z
        glNormal3f(0.0f, 0.0f, 1.0f);
        glTexCoord2f(0.0f, 1.0f); glVertex3f(-h, -h, h);
        glTexCoord2f(1.0f, 1.0f); glVertex3f(h, -h, h);
        glTexCoord2f(1.0f, 0.0f); glVertex3f(h, h, h);
        glTexCoord2f(0.0f, 0.0f); glVertex3f(-h, h, h);
        // -Z
        glNormal3f(0.0f, 0.0f, -1.0f);
        glTexCoord2f(1.0f, 1.0f); glVertex3f(-h, -h, -h);
        glTexCoord2f(0.0f, 1.0f); glVertex3f(-h, h, -h);
        glTexCoord2f(0.0f, 0.0f); glVertex3f(h, h, -h);
        glTexCoord2f(1.0f, 0.0f); glVertex3f(h, -h, -h);
        // +Y
        glNormal3f(0.0f, 1.0f, 0.0f);
        glTexCoord2f(0.0f, 0.0f); glVertex3f(-h, h, -h);
        glTexCoord2f(0.0f, 1.0f); glVertex3f(-h, h, h);
        glTexCoord2f(1.0f, 1.0f); glVertex3f(h, h, h);
        glTexCoord2f(1.0f, 0.0f); glVertex3f(h, h, -h);
        // -Y
        glNormal3f(0.0f, -1.0f, 0.0f);
        glTexCoord2f(0.0f, 1.0f); glVertex3f(-h, -h, -h);
        glTexCoord2f(1.0f, 1.0f); glVertex3f(h, -h, -h);
        glTexCoord2f(1.0f, 0.0f); glVertex3f(h, -h, h);
        glTexCoord2f(0.0f, 0.0f); glVertex3f(-h, -h, h);
        // +X
        glNormal3f(1.0f, 0.0f, 0.0f);
        glTexCoord2f(0.0f, 1.0f); glVertex3f(h, -h, -h);
        glTexCoord2f(1.0f, 1.0f); glVertex3f(h, h, -h);
        glTexCoord2f(1.0f, 0.0f); glVertex3f(h, h, h);
        glTexCoord2f(0.0f, 0.0f); glVertex3f(h, -h, h);
        // -X
        glNormal3f(-1.0f, 0.0f, 0.0f);
        glTexCoord2f(1.0f, 1.0f); glVertex3f(-h, -h, -h);
        glTexCoord2f(0.0f, 1.0f); glVertex3f(-h, -h, h);
        glTexCoord2f(0.0f, 0.0f); glVertex3f(-h, h, h);
        glTexCoord2f(1.0f, 0.0f); glVertex3f(-h, h, -h);
        glEnd();
    }

    // Draws a vertical capsule centered on the entity transform. The height is
    // tip-to-tip (capsule total height), matching crumblt::physics::kCapsuleHeight.
    void draw_capsule(float radius = crumblt::physics::kCapsuleRadius,
                      float height = crumblt::physics::kCapsuleHeight,
                      float r = 0.2f, float g = 0.85f, float b = 0.45f) {
        int segments = 16;
        const float half_h = std::max(0.0f, height * 0.5f - radius);
        glBegin(GL_QUAD_STRIP);
        for (int i = 0; i <= segments; ++i) {
            float theta = static_cast<float>(i) * 2.0f * 3.14159265f / static_cast<float>(segments);
            float cx = std::cos(theta) * radius;
            float cz = std::sin(theta) * radius;
            float shade = 0.7f + 0.3f * std::cos(theta);
            glColor3f(r * shade, g * shade, b * shade);
            glVertex3f(cx, half_h, cz);
            glVertex3f(cx, -half_h, cz);
        }
        glEnd();

        glBegin(GL_TRIANGLE_FAN);
        glColor3f(r * 1.15f, g * 1.15f, b * 1.15f);
        glVertex3f(0.0f, half_h + radius, 0.0f);
        for (int i = 0; i <= segments; ++i) {
            float theta = static_cast<float>(i) * 2.0f * 3.14159265f / static_cast<float>(segments);
            glVertex3f(std::cos(theta) * radius, half_h, std::sin(theta) * radius);
        }
        glEnd();

        glBegin(GL_TRIANGLE_FAN);
        glColor3f(r * 0.5f, g * 0.5f, b * 0.5f);
        glVertex3f(0.0f, -half_h - radius, 0.0f);
        for (int i = segments; i >= 0; --i) {
            float theta = static_cast<float>(i) * 2.0f * 3.14159265f / static_cast<float>(segments);
            glVertex3f(std::cos(theta) * radius, -half_h, std::sin(theta) * radius);
        }
        glEnd();
    }

    void draw_orb(float radius = 0.45f, float r = 0.2f, float g = 0.75f, float b = 0.95f) {
        int slices = 12, stacks = 8;
        for (int i = 0; i < stacks; ++i) {
            float lat0 = 3.14159265f * (-0.5f + static_cast<float>(i) / stacks);
            float z0 = std::sin(lat0), zr0 = std::cos(lat0);
            float lat1 = 3.14159265f * (-0.5f + static_cast<float>(i + 1) / stacks);
            float z1 = std::sin(lat1), zr1 = std::cos(lat1);
            glBegin(GL_QUAD_STRIP);
            for (int j = 0; j <= slices; ++j) {
                float lng = 2.0f * 3.14159265f * static_cast<float>(j) / slices;
                float x = std::cos(lng), y = std::sin(lng);
                float shade = 0.7f + 0.3f * x;
                glColor3f(r * shade, g * shade, b * shade);
                glVertex3f(radius * x * zr0, radius * y * zr0, radius * z0);
                glVertex3f(radius * x * zr1, radius * y * zr1, radius * z1);
            }
            glEnd();
        }
    }

    void draw_pyramid(float size = 1.0f, float r = 0.85f, float g = 0.25f, float b = 0.85f) {
        float h = size * 0.5f;
        float top_y = size * 0.7f;
        glBegin(GL_TRIANGLES);
        glColor3f(r, g, b); glVertex3f(0.0f, top_y, 0.0f); glVertex3f(-h, -h, h); glVertex3f(h, -h, h);
        glColor3f(r * 0.85f, g * 0.85f, b * 0.85f); glVertex3f(0.0f, top_y, 0.0f); glVertex3f(h, -h, h); glVertex3f(h, -h, -h);
        glColor3f(r * 0.7f, g * 0.7f, b * 0.7f); glVertex3f(0.0f, top_y, 0.0f); glVertex3f(h, -h, -h); glVertex3f(-h, -h, -h);
        glColor3f(r * 0.9f, g * 0.9f, b * 0.9f); glVertex3f(0.0f, top_y, 0.0f); glVertex3f(-h, -h, -h); glVertex3f(-h, -h, h);
        glEnd();
    }

    // Fixed-function lights for imported glTF/GLB meshes. Positions are given
    // in eye space while modelview is identity, so the lighting keeps visible
    // faces readable while the camera looks around.
    void setup_model_lighting() {
        const GLfloat model_ambient[4] = {0.14f, 0.15f, 0.17f, 1.0f};
        glLightModelfv(GL_LIGHT_MODEL_AMBIENT, model_ambient);

        const GLfloat zero[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        const GLfloat key_pos[4] = {-0.45f, 0.65f, 1.0f, 0.0f};
        const GLfloat key_ambient[4] = {0.16f, 0.17f, 0.19f, 1.0f};
        const GLfloat key_diffuse[4] = {0.82f, 0.82f, 0.80f, 1.0f};
        glLightfv(GL_LIGHT0, GL_POSITION, key_pos);
        glLightfv(GL_LIGHT0, GL_AMBIENT, key_ambient);
        glLightfv(GL_LIGHT0, GL_DIFFUSE, key_diffuse);
        glLightfv(GL_LIGHT0, GL_SPECULAR, zero);

        const GLfloat fill_pos[4] = {0.75f, -0.10f, 0.45f, 0.0f};
        const GLfloat fill_diffuse[4] = {0.22f, 0.24f, 0.28f, 1.0f};
        glLightfv(GL_LIGHT1, GL_POSITION, fill_pos);
        glLightfv(GL_LIGHT1, GL_AMBIENT, zero);
        glLightfv(GL_LIGHT1, GL_DIFFUSE, fill_diffuse);
        glLightfv(GL_LIGHT1, GL_SPECULAR, zero);

        glEnable(GL_LIGHT0);
        glEnable(GL_LIGHT1);
        glEnable(GL_NORMALIZE);
        glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
        glShadeModel(GL_SMOOTH);
    }

    void apply_rotation(const crumblt::math::Quat& q) {
        float w = std::max(-1.0f, std::min(1.0f, q.w));
        float angle_rad = 2.0f * std::acos(w);
        float s = std::sqrt(std::max(0.0f, 1.0f - w * w));
        if (s > 0.0001f && angle_rad > 0.0001f) {
            glRotatef(angle_rad * (180.0f / 3.1415926535f), q.x / s, q.y / s, q.z / s);
        }
    }

    struct Camera {
        crumblt::math::Vec3 pos{0.0f, 7.0f, 14.0f};
        crumblt::math::Vec3 target{0.0f, 1.5f, 0.0f};
        float speed{8.0f};
    };

    // Rotates the editor camera in place (free look). The camera position is
    // unchanged; only the look direction rotates while preserving the current
    // look distance so picking and gizmo matrices remain consistent.
    void camera_free_look(Camera& camera, float delta_x, float delta_y) {
        const crumblt::math::Vec3 offset = camera.target - camera.pos;
        const float distance = std::max(0.5f, offset.length());
        const crumblt::math::Vec3 forward = offset.length() > 1e-5f
            ? offset.normalized() : crumblt::math::Vec3(0.0f, 0.0f, -1.0f);
        float yaw = std::atan2(-forward.x, -forward.z);
        float pitch = std::asin(std::max(-1.0f, std::min(1.0f, forward.y)));
        constexpr float kLookSensitivity = 0.0045f;
        yaw -= delta_x * kLookSensitivity;
        pitch = std::max(-1.5f, std::min(1.5f, pitch - delta_y * kLookSensitivity));
        const float cos_pitch = std::cos(pitch);
        const crumblt::math::Vec3 look_dir(
            -cos_pitch * std::sin(yaw),
            std::sin(pitch),
            -cos_pitch * std::cos(yaw));
        camera.target = camera.pos + look_dir * distance;
    }

    struct ViewportRect {
        float x{0.0f};
        float y{0.0f};
        float width{0.0f};
        float height{0.0f};
        bool valid{false};
    };

    // --- Imported asset cache (glTF/GLB models + textures) -------------------

    struct AssetCache {
        struct ModelEntry {
            bool loaded{false};
            crumblt::assets::ModelData data;
            std::vector<unsigned int> gl_textures;
            std::string error;
        };
        struct TextureEntry {
            bool loaded{false};
            crumblt::assets::TextureData data;
            unsigned int gl_texture{0};
            std::string error;
        };

        std::unordered_map<std::string, ModelEntry> models;
        std::unordered_map<std::string, TextureEntry> textures;

        ModelEntry* get_model(const std::string& path) {
            auto it = models.find(path);
            if (it != models.end()) return &it->second;
            ModelEntry entry;
            entry.loaded = crumblt::assets::load_gltf(path, entry.data, entry.error);
            if (entry.loaded) {
                entry.gl_textures.assign(entry.data.textures.size(), 0);
            } else {
                std::cerr << "[Studio] Failed to load model '" << path << "': " << entry.error << "\n";
            }
            auto result = models.emplace(path, std::move(entry));
            return &result.first->second;
        }

        TextureEntry* get_texture(const std::string& path) {
            auto it = textures.find(path);
            if (it != textures.end()) return &it->second;
            TextureEntry entry;
            entry.loaded = crumblt::assets::load_texture(path, entry.data, entry.error);
            if (!entry.loaded) {
                std::cerr << "[Studio] Failed to load texture '" << path << "': " << entry.error << "\n";
            }
            auto result = textures.emplace(path, std::move(entry));
            return &result.first->second;
        }

        void forget_model(const std::string& path) {
            auto it = models.find(path);
            if (it == models.end()) return;
            for (unsigned int id : it->second.gl_textures) {
                if (id != 0) glDeleteTextures(1, &id);
            }
            models.erase(it);
        }

        void forget_texture(const std::string& path) {
            auto it = textures.find(path);
            if (it == textures.end()) return;
            if (it->second.gl_texture != 0) glDeleteTextures(1, &it->second.gl_texture);
            textures.erase(it);
        }
    };

    // Uploads a decoded RGBA texture to OpenGL (call only with an active GL context).
    unsigned int upload_texture_gl(const crumblt::assets::TextureData& texture) {
        if (texture.width <= 0 || texture.height <= 0 || texture.rgba.empty()) return 0;
        GLuint id = 0;
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, texture.width, texture.height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, texture.rgba.data());
        glBindTexture(GL_TEXTURE_2D, 0);
        return static_cast<unsigned int>(id);
    }

    // Local-space bounds used for picking and selection outlines. Imported
    // models use their real AABB; built-in primitives keep the unit cube.
    void entity_local_bounds(const crumblt::Registry& registry, entt::entity entity,
                             AssetCache& assets, crumblt::math::Vec3& out_min,
                             crumblt::math::Vec3& out_max) {
        out_min = crumblt::math::Vec3(-0.5f, -0.5f, -0.5f);
        out_max = crumblt::math::Vec3(0.5f, 0.5f, 0.5f);
        const auto* avatar = registry.try_get<crumblt::ecs::Avatar>(entity);
        const auto* mesh = registry.try_get<crumblt::ecs::Mesh>(entity);
        if (avatar || !mesh || mesh->mesh_asset.empty()) return;
        if (!crumblt::assets::is_model_path(mesh->mesh_asset)) return;
        AssetCache::ModelEntry* entry = assets.get_model(mesh->mesh_asset);
        if (!entry || !entry->loaded || !entry->data.has_geometry) return;
        out_min = entry->data.bounds_min;
        out_max = entry->data.bounds_max;
        // Guard against flat/empty bounds along an axis so the entity stays pickable.
        for (int axis = 0; axis < 3; ++axis) {
            float* mn = axis == 0 ? &out_min.x : (axis == 1 ? &out_min.y : &out_min.z);
            float* mx = axis == 0 ? &out_max.x : (axis == 1 ? &out_max.y : &out_max.z);
            if (*mx - *mn < 0.01f) {
                const float c = (*mn + *mx) * 0.5f;
                *mn = c - 0.005f;
                *mx = c + 0.005f;
            }
        }
    }

    // --- Viewport camera + mouse picking helpers ----------------------------

    crumblt::math::Vec3 cross3(const crumblt::math::Vec3& a, const crumblt::math::Vec3& b) {
        return crumblt::math::Vec3(
            a.y * b.z - a.z * b.y,
            a.z * b.x - a.x * b.z,
            a.x * b.y - a.y * b.x);
    }

    crumblt::math::Vec3 rotate_by_quat(const crumblt::math::Quat& q, const crumblt::math::Vec3& v) {
        const crumblt::math::Vec3 u(q.x, q.y, q.z);
        const crumblt::math::Vec3 t = cross3(u, v) * 2.0f;
        return v + t * q.w + cross3(u, t);
    }

    crumblt::math::Quat quat_conjugate_normalized(const crumblt::math::Quat& q) {
        const float len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
        if (len < 1e-8f) return crumblt::math::Quat::identity();
        return crumblt::math::Quat(-q.x / len, -q.y / len, -q.z / len, q.w / len);
    }

    struct Ray {
        crumblt::math::Vec3 origin;
        crumblt::math::Vec3 direction;
    };

    // Builds a world-space picking ray from the mouse position, matching the
    // 60 degree perspective projection used by render_scene_3d().
    Ray camera_mouse_ray(const Camera& camera, const ViewportRect& viewport, const ImVec2& mouse) {
        const crumblt::math::Vec3 forward = (camera.target - camera.pos).normalized();
        crumblt::math::Vec3 right = cross3(forward, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
        if (right.length() < 1e-5f) right = crumblt::math::Vec3(1.0f, 0.0f, 0.0f);
        right = right.normalized();
        const crumblt::math::Vec3 up = cross3(right, forward).normalized();

        const float ndc_x = ((mouse.x - viewport.x) / std::max(1.0f, viewport.width)) * 2.0f - 1.0f;
        const float ndc_y = 1.0f - ((mouse.y - viewport.y) / std::max(1.0f, viewport.height)) * 2.0f;
        const float aspect = viewport.width / std::max(1.0f, viewport.height);
        const float tan_half_fov = std::tan(60.0f * 0.5f * 0.017453292519943295f);

        Ray ray;
        ray.origin = camera.pos;
        ray.direction = (forward + right * (ndc_x * aspect * tan_half_fov) +
                         up * (ndc_y * tan_half_fov)).normalized();
        return ray;
    }

    // Intersects a world-space ray with an entity's oriented local-space bounds.
    bool ray_intersects_bounds(const Ray& ray, const crumblt::ecs::Transform& tf,
                               const crumblt::math::Vec3& bounds_min,
                               const crumblt::math::Vec3& bounds_max, float& out_t) {
        const crumblt::math::Quat inv_rotation = quat_conjugate_normalized(tf.rotation);
        const crumblt::math::Vec3 local_origin =
            rotate_by_quat(inv_rotation, ray.origin - tf.position);
        const crumblt::math::Vec3 local_dir = rotate_by_quat(inv_rotation, ray.direction);

        const float origin[3] = { local_origin.x, local_origin.y, local_origin.z };
        const float dir[3] = { local_dir.x, local_dir.y, local_dir.z };
        const float scale[3] = { tf.scale.x, tf.scale.y, tf.scale.z };
        const float bmin[3] = { bounds_min.x, bounds_min.y, bounds_min.z };
        const float bmax[3] = { bounds_max.x, bounds_max.y, bounds_max.z };

        float tmin = 0.0f;
        float tmax = 1e30f;
        for (int axis = 0; axis < 3; ++axis) {
            float axis_scale = scale[axis];
            if (std::fabs(axis_scale) < 1e-6f) {
                axis_scale = (axis_scale < 0.0f) ? -1e-6f : 1e-6f;
            }
            const float lo = std::min(bmin[axis], bmax[axis]);
            const float hi = std::max(bmin[axis], bmax[axis]);
            const float o = origin[axis] / axis_scale;
            const float d = dir[axis] / axis_scale;
            if (std::fabs(d) < 1e-8f) {
                if (o < lo || o > hi) return false;
            } else {
                float t1 = (lo - o) / d;
                float t2 = (hi - o) / d;
                if (t1 > t2) std::swap(t1, t2);
                tmin = std::max(tmin, t1);
                tmax = std::min(tmax, t2);
                if (tmin > tmax) return false;
            }
        }
        if (tmax < 0.0f) return false;
        out_t = (tmin > 0.0f) ? tmin : tmax;
        return true;
    }

    entt::entity pick_entity_under_mouse(const crumblt::Registry& registry, AssetCache& assets,
                                         const Camera& camera, const ViewportRect& viewport,
                                         const ImVec2& mouse) {
        if (!viewport.valid || viewport.width < 1.0f || viewport.height < 1.0f) return entt::null;
        const Ray ray = camera_mouse_ray(camera, viewport, mouse);

        entt::entity best = entt::null;
        float best_t = 1e30f;
        auto view = registry.view<crumblt::ecs::Transform>();
        for (auto entity : view) {
            const auto& tf = registry.get<crumblt::ecs::Transform>(entity);
            const auto* mesh = registry.try_get<crumblt::ecs::Mesh>(entity);
            const auto* avatar = registry.try_get<crumblt::ecs::Avatar>(entity);
            if (!avatar && mesh && !mesh->is_visible) continue;

            crumblt::math::Vec3 bounds_min, bounds_max;
            entity_local_bounds(registry, entity, assets, bounds_min, bounds_max);

            float t = 0.0f;
            if (ray_intersects_bounds(ray, tf, bounds_min, bounds_max, t) && t < best_t) {
                best_t = t;
                best = entity;
            }
        }
        return best;
    }

    bool ray_plane_y(const Ray& ray, float plane_y, crumblt::math::Vec3& out_hit) {
        if (std::fabs(ray.direction.y) < 1e-6f) return false;
        const float t = (plane_y - ray.origin.y) / ray.direction.y;
        if (t < 0.0f) return false;
        out_hit = ray.origin + ray.direction * t;
        return true;
    }

    // Ground point (y = plane_y) under a viewport pixel; falls back to the camera target.
    crumblt::math::Vec3 viewport_ground_point(const Camera& camera, const ViewportRect& viewport,
                                              const ImVec2& mouse, float plane_y = 0.0f) {
        if (viewport.valid) {
            const Ray ray = camera_mouse_ray(camera, viewport, mouse);
            crumblt::math::Vec3 hit;
            if (ray_plane_y(ray, plane_y, hit) &&
                std::fabs(hit.x) < 200.0f && std::fabs(hit.z) < 200.0f) {
                return hit;
            }
        }
        return crumblt::math::Vec3(camera.target.x, plane_y, camera.target.z);
    }

    // --- Entity authoring helpers -------------------------------------------

    std::string entity_display_name(const crumblt::Registry& registry, entt::entity entity) {
        if (const auto* name = registry.try_get<crumblt::ecs::Name>(entity); name && !name->value.empty()) {
            return name->value;
        }
        if (const auto* avatar = registry.try_get<crumblt::ecs::Avatar>(entity)) {
            return "Avatar: " + avatar->username;
        }
        if (const auto* mesh = registry.try_get<crumblt::ecs::Mesh>(entity)) {
            return mesh->mesh_asset;
        }
        return "Entity #" + std::to_string(static_cast<uint32_t>(entity));
    }

    std::string sanitize_entity_name(const std::string& raw) {
        const size_t begin = raw.find_first_not_of(" \t\r\n");
        if (begin == std::string::npos) return {};
        const size_t end = raw.find_last_not_of(" \t\r\n");
        std::string out;
        out.reserve(end - begin + 1);
        for (size_t i = begin; i <= end; ++i) {
            const unsigned char ch = static_cast<unsigned char>(raw[i]);
            if (ch < 0x20) continue; // strip control characters
            out += raw[i];
        }
        return out;
    }

    std::string next_entity_name(const crumblt::Registry& registry) {
        auto name_view = registry.view<const crumblt::ecs::Name>();
        for (int index = 1; index < 100000; ++index) {
            const std::string candidate = "Entity " + std::to_string(index);
            bool taken = false;
            for (auto [entity, name] : name_view.each()) {
                (void)entity;
                if (name.value == candidate) {
                    taken = true;
                    break;
                }
            }
            if (!taken) return candidate;
        }
        return "Entity";
    }

    entt::entity create_named_entity(crumblt::Registry& registry, const std::string& name,
                                     const crumblt::math::Vec3& position) {
        entt::entity entity = registry.create();
        registry.emplace<crumblt::ecs::Name>(entity, name);
        registry.emplace<crumblt::ecs::Transform>(entity, position);
        return entity;
    }

    void rename_entity(crumblt::Registry& registry, entt::entity entity, const std::string& raw_name) {
        if (entity == entt::null || !registry.valid(entity)) return;
        const std::string clean = sanitize_entity_name(raw_name);
        if (clean.empty()) return;
        if (auto* name = registry.try_get<crumblt::ecs::Name>(entity)) {
            name->value = clean;
        } else {
            registry.emplace<crumblt::ecs::Name>(entity, clean);
        }
    }

    entt::entity duplicate_entity(crumblt::Registry& registry, entt::entity source) {
        if (source == entt::null || !registry.valid(source)) return entt::null;

        entt::entity copy = registry.create();

        if (const auto* transform = registry.try_get<crumblt::ecs::Transform>(source)) {
            auto copy_transform = *transform;
            copy_transform.position.x += 0.75f;
            registry.emplace<crumblt::ecs::Transform>(copy, copy_transform);
        } else {
            registry.emplace<crumblt::ecs::Transform>(copy, crumblt::math::Vec3{});
        }

        if (const auto* mesh = registry.try_get<crumblt::ecs::Mesh>(source)) {
            registry.emplace<crumblt::ecs::Mesh>(copy, *mesh);
        }
        if (const auto* collider = registry.try_get<crumblt::ecs::BoxCollider>(source)) {
            registry.emplace<crumblt::ecs::BoxCollider>(copy, *collider);
        } else if (registry.try_get<crumblt::ecs::Mesh>(copy)) {
            registry.emplace<crumblt::ecs::BoxCollider>(copy);
        }
        if (const auto* script = registry.try_get<crumblt::ecs::Script>(source)) {
            registry.emplace<crumblt::ecs::Script>(copy, *script);
        }

        std::string base_name = entity_display_name(registry, source);
        if (base_name.empty()) base_name = "Entity";
        registry.emplace<crumblt::ecs::Name>(copy, base_name + " Copy");
        return copy;
    }

    void delete_entity(crumblt::Registry& registry, entt::entity entity) {
        if (entity == entt::null || !registry.valid(entity)) return;
        registry.destroy(entity);
    }

    // --- Project (room) file management --------------------------------------

    constexpr const char* kStudioVersion = "3.1.3192";
    constexpr const char* kRoomsDirectory = "rooms";
    constexpr const char* kAssetsDirectory = "assets";

    struct ProjectState {
        std::string current_path;
        std::string project_name{"Untitled Project"};
        std::string room_name{"Room-Alpha"};
        std::string status_message;
        bool dirty{false};

        // Modal request flags (consumed once per frame by render_ui).
        bool new_modal_requested{false};
        bool open_modal_requested{false};
        bool save_modal_requested{false};
        bool confirm_modal_requested{false};
        bool import_modal_requested{false};
        int pending_after_confirm{0}; // 1 = New Project, 2 = Edit Existing Project

        char path_buffer[512]{};
        char save_name_buffer[128]{};
        char import_path_buffer[512]{};
        std::string modal_error;
        std::string import_error;
    };

    // --- Asset browser helpers ----------------------------------------------

    struct AssetListEntry {
        std::string path; // relative path from the working directory, e.g. assets/models/duck/duck.gltf
        std::string name; // creator-facing display name (file stem)
    };

    struct AssetListing {
        std::vector<AssetListEntry> models;
        std::vector<AssetListEntry> textures;
    };

    AssetListing scan_assets() {
        AssetListing listing;
        std::error_code ec;
        const std::filesystem::path root(kAssetsDirectory);
        const std::filesystem::path models_dir = root / "models";
        if (std::filesystem::is_directory(models_dir, ec)) {
            for (const auto& entry : std::filesystem::recursive_directory_iterator(models_dir, ec)) {
                if (!entry.is_regular_file(ec)) continue;
                const std::string path = entry.path().generic_string();
                if (!crumblt::assets::is_model_path(path)) continue;
                listing.models.push_back({path, entry.path().stem().string()});
            }
        }
        const std::filesystem::path textures_dir = root / "textures";
        if (std::filesystem::is_directory(textures_dir, ec)) {
            for (const auto& entry : std::filesystem::recursive_directory_iterator(textures_dir, ec)) {
                if (!entry.is_regular_file(ec)) continue;
                const std::string path = entry.path().generic_string();
                if (!crumblt::assets::is_texture_path(path)) continue;
                listing.textures.push_back({path, entry.path().filename().string()});
            }
        }
        auto by_path = [](const AssetListEntry& a, const AssetListEntry& b) { return a.path < b.path; };
        std::sort(listing.models.begin(), listing.models.end(), by_path);
        std::sort(listing.textures.begin(), listing.textures.end(), by_path);
        return listing;
    }

    std::string unique_entity_name(const crumblt::Registry& registry, const std::string& base) {
        auto name_view = registry.view<const crumblt::ecs::Name>();
        auto name_taken = [&](const std::string& candidate) {
            for (auto [entity, name] : name_view.each()) {
                (void)entity;
                if (name.value == candidate) return true;
            }
            return false;
        };
        if (!name_taken(base)) return base;
        for (int index = 2; index < 100000; ++index) {
            const std::string candidate = base + " " + std::to_string(index);
            if (!name_taken(candidate)) return candidate;
        }
        return base;
    }

    // Spawns a placed instance of an imported model with its bottom resting on ground_pos.y.
    entt::entity place_model_entity(crumblt::Registry& registry, AssetCache& assets,
                                    const std::string& asset_path,
                                    const crumblt::math::Vec3& ground_pos,
                                    ProjectState& project, entt::entity& selected_entity) {
        AssetCache::ModelEntry* entry = assets.get_model(asset_path);
        if (!entry || !entry->loaded || !entry->data.has_geometry) {
            std::cerr << "[Studio] Cannot place model '" << asset_path << "': "
                      << (entry && !entry->error.empty() ? entry->error : "no geometry") << "\n";
            return entt::null;
        }

        std::string base_name = entry->data.name.empty()
            ? std::filesystem::path(asset_path).stem().string()
            : entry->data.name;
        if (base_name.empty()) base_name = "Model";
        const std::string entity_name = unique_entity_name(registry, base_name);

        crumblt::math::Vec3 spawn = ground_pos;
        spawn.y = ground_pos.y - entry->data.bounds_min.y;

        entt::entity entity = create_named_entity(registry, entity_name, spawn);
        registry.emplace<crumblt::ecs::Mesh>(entity, asset_path, "materials/default.mat");
        // Static box collider matching the model's local AABB (the crate is a box).
        const auto& bounds_min = entry->data.bounds_min;
        const auto& bounds_max = entry->data.bounds_max;
        crumblt::ecs::BoxCollider collider;
        collider.center = crumblt::math::Vec3(
            (bounds_min.x + bounds_max.x) * 0.5f,
            (bounds_min.y + bounds_max.y) * 0.5f,
            (bounds_min.z + bounds_max.z) * 0.5f);
        collider.half_extents = crumblt::math::Vec3(
            std::max(0.05f, std::fabs(bounds_max.x - bounds_min.x) * 0.5f),
            std::max(0.05f, std::fabs(bounds_max.y - bounds_min.y) * 0.5f),
            std::max(0.05f, std::fabs(bounds_max.z - bounds_min.z) * 0.5f));
        collider.is_static = true;
        registry.emplace<crumblt::ecs::BoxCollider>(entity, collider);
        selected_entity = entity;
        project.dirty = true;
        project.status_message = "Placed " + entity_name;
        return entity;
    }

    void assign_texture_to_entity(crumblt::Registry& registry, entt::entity entity,
                                  const std::string& texture_path, ProjectState& project) {
        if (entity == entt::null || !registry.valid(entity)) return;
        auto* mesh = registry.try_get<crumblt::ecs::Mesh>(entity);
        if (!mesh) {
            mesh = &registry.emplace<crumblt::ecs::Mesh>(entity, "models/primitive_cube.obj", texture_path);
        } else {
            mesh->material_id = texture_path;
        }
        if (!registry.try_get<crumblt::ecs::BoxCollider>(entity)) {
            registry.emplace<crumblt::ecs::BoxCollider>(entity);
        }
        project.dirty = true;
        project.status_message = "Assigned texture " + std::filesystem::path(texture_path).filename().string();
    }

    void assign_model_to_entity(crumblt::Registry& registry, AssetCache& assets,
                                entt::entity entity, const std::string& model_path,
                                ProjectState& project) {
        if (entity == entt::null || !registry.valid(entity)) return;
        auto* mesh = registry.try_get<crumblt::ecs::Mesh>(entity);
        if (!mesh) {
            mesh = &registry.emplace<crumblt::ecs::Mesh>(entity, model_path, "materials/default.mat");
        } else {
            mesh->mesh_asset = model_path;
            mesh->is_visible = true;
        }
        crumblt::ecs::BoxCollider collider;
        AssetCache::ModelEntry* entry = assets.get_model(model_path);
        if (entry && entry->loaded && entry->data.has_geometry) {
            const auto& bounds_min = entry->data.bounds_min;
            const auto& bounds_max = entry->data.bounds_max;
            collider.center = crumblt::math::Vec3(
                (bounds_min.x + bounds_max.x) * 0.5f,
                (bounds_min.y + bounds_max.y) * 0.5f,
                (bounds_min.z + bounds_max.z) * 0.5f);
            collider.half_extents = crumblt::math::Vec3(
                std::max(0.05f, std::fabs(bounds_max.x - bounds_min.x) * 0.5f),
                std::max(0.05f, std::fabs(bounds_max.y - bounds_min.y) * 0.5f),
                std::max(0.05f, std::fabs(bounds_max.z - bounds_min.z) * 0.5f));
        }
        registry.emplace_or_replace<crumblt::ecs::BoxCollider>(entity, collider);
        project.dirty = true;
        project.status_message = "Assigned model " + std::filesystem::path(model_path).stem().string();
    }

    struct GizmoState {
        ImGuizmo::OPERATION operation{ImGuizmo::TRANSLATE};
        ImGuizmo::MODE mode{ImGuizmo::LOCAL};
        bool snap{false};
        bool enabled{true};
    };

    // Draws the translate/rotate/scale manipulator for the selected entity inside
    // the Viewport window. The matrices mirror the fixed-function scene render so
    // the handles align exactly with the drawn geometry.
    void draw_transform_gizmo(crumblt::Registry& registry, entt::entity selected_entity,
                              const Camera& camera, const ViewportRect& viewport,
                              GizmoState& gizmo, bool playing, ProjectState& project) {
        if (playing || !gizmo.enabled) return;
        if (!viewport.valid || viewport.width < 1.0f || viewport.height < 1.0f) return;
        if (selected_entity == entt::null || !registry.valid(selected_entity)) return;

        auto* transform = registry.try_get<crumblt::ecs::Transform>(selected_entity);
        if (!transform) return;

        const Mat4 view = mat4_look_at(camera.pos, camera.target, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
        const Mat4 projection = mat4_perspective(
            60.0f, viewport.width / std::max(1.0f, viewport.height), 0.1f, 1000.0f);
        Mat4 object = mat4_from_trs(transform->position, transform->rotation, transform->scale);

        ImGuizmo::SetOrthographic(false);
        ImGuizmo::AllowAxisFlip(false);
        ImGuizmo::SetDrawlist(ImGui::GetWindowDrawList());
        ImGuizmo::SetRect(viewport.x, viewport.y, viewport.width, viewport.height);

        float snap_values[3] = {0.5f, 0.5f, 0.5f};
        if (gizmo.operation == ImGuizmo::ROTATE) {
            snap_values[0] = snap_values[1] = snap_values[2] = 15.0f;
        }
        const bool snap_active = gizmo.snap || ImGui::GetIO().KeyCtrl;
        const float* snap = snap_active ? snap_values : nullptr;

        if (ImGuizmo::Manipulate(view.m, projection.m, gizmo.operation, gizmo.mode,
                                 object.m, nullptr, snap)) {
            crumblt::math::Vec3 position, scale;
            crumblt::math::Quat rotation;
            mat4_to_trs(object, position, rotation, scale);
            transform->position = position;
            transform->rotation = rotation;
            transform->scale = scale;
            project.dirty = true;
        }
    }

    std::string sanitize_file_stem(const std::string& raw) {
        const size_t begin = raw.find_first_not_of(" \t\r\n");
        if (begin == std::string::npos) return {};
        const size_t end = raw.find_last_not_of(" \t\r\n");
        std::string out;
        out.reserve(end - begin + 1);
        for (size_t i = begin; i <= end; ++i) {
            const unsigned char ch = static_cast<unsigned char>(raw[i]);
            if (ch < 0x20) continue;
            switch (raw[i]) {
                case '<': case '>': case ':': case '"': case '/': case '\\': case '|': case '?': case '*':
                    out += '_';
                    break;
                default:
                    out += raw[i];
                    break;
            }
        }
        // Avoid trailing dots/spaces which are awkward on Windows.
        while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
        return out;
    }

    std::vector<std::string> list_project_files() {
        std::vector<std::string> files;
        std::error_code ec;
        if (std::filesystem::is_directory(kRoomsDirectory, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(kRoomsDirectory, ec)) {
                if (!entry.is_regular_file(ec)) continue;
                if (entry.path().extension() == ".json") {
                    files.push_back(entry.path().generic_string());
                }
            }
        }
        std::sort(files.begin(), files.end());
        return files;
    }

    bool is_safe_subpath(const std::filesystem::path& base_dir,
        const std::filesystem::path& target_path,
        const std::vector<std::string>& allowed_exts) {
        std::error_code ec;
        std::filesystem::create_directories(base_dir, ec);
        const auto canon_base = std::filesystem::weakly_canonical(base_dir, ec);
        if (ec) return false;

        const auto canon_target = std::filesystem::weakly_canonical(target_path, ec);
        if (ec) return false;

        auto mismatch = std::mismatch(canon_base.begin(), canon_base.end(), canon_target.begin());
        if (mismatch.first != canon_base.end() || canon_target == canon_base) {
            return false;
        }

        if (!allowed_exts.empty()) {
            std::string ext = canon_target.extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(),
                [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (std::find(allowed_exts.begin(), allowed_exts.end(), ext) == allowed_exts.end()) {
                return false;
            }
        }
        return true;
    }

    bool save_project_to_file(ProjectState& project, const crumblt::Registry& registry,
                              const std::string& path, std::string& error) {
        std::error_code ec;
        const std::filesystem::path fs_path(path);
        if (fs_path.has_parent_path()) {
            std::filesystem::create_directories(fs_path.parent_path(), ec);
        }
        const std::string room_name = project.room_name.empty() ? "Room-Alpha" : project.room_name;
        crumblt::WorldSnapshot snapshot = crumblt::WorldSnapshot::capture(registry, 0, room_name);
        if (!snapshot.save_to_file(path)) {
            error = "Failed to save project: " + path;
            return false;
        }
        project.current_path = path;
        project.project_name = fs_path.stem().string();
        project.dirty = false;
        project.status_message = "Saved " + path;
        return true;
    }

    bool load_project_from_file(ProjectState& project, crumblt::Registry& registry,
                                entt::entity& selected_entity, const std::string& path, std::string& error) {
        crumblt::WorldSnapshot snapshot;
        if (!crumblt::WorldSnapshot::load_from_file(path, snapshot)) {
            error = "Could not load project file: " + path;
            return false;
        }
        snapshot.apply_to(registry);
        selected_entity = entt::null;
        project.current_path = path;
        project.project_name = std::filesystem::path(path).stem().string();
        project.room_name = snapshot.room_name.empty() ? "Room-Alpha" : snapshot.room_name;
        project.dirty = false;
        project.status_message = "Loaded " + path;
        return true;
    }

    void create_new_project(ProjectState& project, crumblt::Registry& registry, entt::entity& selected_entity) {
        crumblt::WorldSnapshot starter = crumblt::WorldSnapshot::create_default();
        starter.apply_to(registry);
        selected_entity = entt::null;
        project.current_path.clear();
        project.project_name = "Untitled Project";
        project.room_name = starter.room_name;
        project.dirty = false;
        project.status_message = "New project created (starter room template)";
    }

    std::string resolve_relative_file(const std::string& relative) {
        namespace fs = std::filesystem;
        std::vector<std::string> candidates = {
            relative,
            "../" + relative,
            "../../" + relative,
            "../../../" + relative
        };
        for (const auto& candidate : candidates) {
            std::error_code ec;
            if (fs::exists(candidate, ec)) return candidate;
        }
        return relative;
    }

    bool is_script_module_extension(const std::filesystem::path& path) {
        std::string ext = path.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return ext == ".wat" || ext == ".wast" || ext == ".wasm";
    }

    std::string canonical_script_key(const std::string& path) {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::path canonical = fs::weakly_canonical(fs::path(path), ec);
        if (ec || canonical.empty()) canonical = fs::path(path).lexically_normal();
        std::string key = canonical.generic_string();
#ifdef _WIN32
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
#endif
        return key;
    }

    // Stable identity tag persisted in UgcOwner. Scripts inside a scripts/
    // folder use a project-relative "scripts/..." key so Studio, the standalone
    // server, and restarts from different working directories agree on ownership.
    std::string stable_script_id(const std::string& path) {
        std::string key = canonical_script_key(path);
        static const std::string marker = "/scripts/";
        const size_t pos = key.rfind(marker);
        if (pos != std::string::npos) return key.substr(pos + 1);
        return key;
    }

    // Discover every playable module dropped into the project scripts/ folder.
    // Folder scripts are autoloaded; entities do not need Script components for them.
    std::vector<std::string> list_autoload_script_files() {
        namespace fs = std::filesystem;
        std::vector<std::string> files;
        std::error_code ec;
        const fs::path scripts_dir = resolve_relative_file("scripts");
        if (!fs::is_directory(scripts_dir, ec)) return files;
        for (const auto& entry : fs::directory_iterator(scripts_dir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file(ec)) continue;
            if (!is_script_module_extension(entry.path())) continue;
            files.push_back(entry.path().generic_string());
        }
        std::sort(files.begin(), files.end());
        return files;
    }

    bool studio_manifest_bool_field(const std::string& json, const char* key, bool& out) {
        size_t pos = json.find(std::string("\"") + key + "\"");
        if (pos == std::string::npos) return false;
        size_t colon = json.find(':', pos);
        if (colon == std::string::npos) return false;
        size_t start = json.find_first_not_of(" \t\r\n", colon + 1);
        if (start == std::string::npos) return false;
        if (json.compare(start, 4, "true") == 0) { out = true; return true; }
        if (json.compare(start, 5, "false") == 0) { out = false; return true; }
        return false;
    }

    std::string studio_manifest_norm_key(std::string value) {
        std::replace(value.begin(), value.end(), '\\', '/');
        while (value.size() > 2 && value[0] == '.' && value[1] == '/') {
            value.erase(0, 2);
        }
        return value;
    }

    struct ScriptManifestInfo {
        std::string script_path;
        std::unordered_set<std::string> capabilities;
        bool persist_across_reload{false};
        std::unordered_map<std::string, bool> persist_overrides;
    };

    bool studio_manifest_persist_for(const ScriptManifestInfo& manifest, const std::string& script_id) {
        const std::string norm = studio_manifest_norm_key(script_id);
        for (const auto& entry : manifest.persist_overrides) {
            const std::string key = studio_manifest_norm_key(entry.first);
            if (key.empty()) continue;
            if (norm == key || (norm.size() > key.size() &&
                                norm.compare(norm.size() - key.size(), key.size(), key) == 0 &&
                                norm[norm.size() - key.size() - 1] == '/')) {
                return entry.second;
            }
        }
        return manifest.persist_across_reload;
    }

    bool load_script_manifest_info(const std::string& manifest_path, ScriptManifestInfo& info) {
        info = ScriptManifestInfo{};
        std::ifstream in(manifest_path);
        if (!in.is_open()) return false;
        std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

        // "script" path (optional)
        {
            size_t p = json.find("\"script\"");
            if (p != std::string::npos) {
                size_t colon = json.find(':', p);
                size_t q1 = colon == std::string::npos ? std::string::npos : json.find('"', colon + 1);
                size_t q2 = q1 == std::string::npos ? std::string::npos : json.find('"', q1 + 1);
                if (q1 != std::string::npos && q2 != std::string::npos) {
                    info.script_path = json.substr(q1 + 1, q2 - q1 - 1);
                }
            }
        }

        size_t cap_pos = json.find("\"capabilities\"");
        if (cap_pos != std::string::npos) {
            size_t open = json.find('[', cap_pos);
            size_t close = json.find(']', open == std::string::npos ? cap_pos : open);
            if (open != std::string::npos && close != std::string::npos && close > open) {
                std::string arr = json.substr(open + 1, close - open - 1);
                size_t cursor = 0;
                while (true) {
                    size_t q1 = arr.find('"', cursor);
                    if (q1 == std::string::npos) break;
                    size_t q2 = arr.find('"', q1 + 1);
                    if (q2 == std::string::npos) break;
                    info.capabilities.insert(arr.substr(q1 + 1, q2 - q1 - 1));
                    cursor = q2 + 1;
                }
            }
        }

        studio_manifest_bool_field(json, "persist_across_reload", info.persist_across_reload);

        size_t ov_pos = json.find("\"persist_overrides\"");
        if (ov_pos != std::string::npos) {
            size_t open = json.find('{', ov_pos);
            if (open != std::string::npos) {
                int depth = 0;
                size_t close = std::string::npos;
                for (size_t i = open; i < json.size(); ++i) {
                    if (json[i] == '{') ++depth;
                    else if (json[i] == '}') {
                        --depth;
                        if (depth == 0) { close = i; break; }
                    }
                }
                if (close != std::string::npos) {
                    std::string obj = json.substr(open + 1, close - open - 1);
                    size_t cursor = 0;
                    while (true) {
                        size_t q1 = obj.find('"', cursor);
                        if (q1 == std::string::npos) break;
                        size_t q2 = obj.find('"', q1 + 1);
                        if (q2 == std::string::npos) break;
                        std::string key = obj.substr(q1 + 1, q2 - q1 - 1);
                        size_t colon = obj.find(':', q2 + 1);
                        if (colon == std::string::npos) break;
                        size_t vstart = obj.find_first_not_of(" \t\r\n", colon + 1);
                        if (vstart == std::string::npos) break;
                        if (obj.compare(vstart, 4, "true") == 0) {
                            info.persist_overrides[key] = true;
                            cursor = vstart + 4;
                        } else if (obj.compare(vstart, 5, "false") == 0) {
                            info.persist_overrides[key] = false;
                            cursor = vstart + 5;
                        } else {
                            size_t next = obj.find(',', vstart);
                            if (next == std::string::npos) break;
                            cursor = next + 1;
                        }
                    }
                }
            }
        }
        return true;
    }

    bool load_capability_manifest(const std::string& manifest_path, std::unordered_set<std::string>& caps) {
        caps.clear();
        ScriptManifestInfo info;
        if (!load_script_manifest_info(manifest_path, info)) return false;
        caps = std::move(info.capabilities);
        return true;
    }

    struct PlaySession {
        std::atomic<bool> is_playing{false};
        std::atomic<bool> server_should_run{false};
        std::thread server_thread;
        ENetHost* client_host{nullptr};
        ENetPeer* server_peer{nullptr};
        bool client_connected{false};
        uint16_t port{7778};
        uint32_t my_avatar_id{888};
        crumblt::WorldSnapshot edit_snapshot;
        bool has_edit_snapshot{false};

        // Scripts launched in the embedded Play Mode server. Scripts in scripts/
        // are autoloaded; active entity Script components are added too.
        struct PlayScriptSpec {
            std::string source_path;   // requested path or module_path from a component
            std::string resolved_path; // resolved file path for file-backed scripts
            std::string inline_source;
            std::string module_name;
            bool inline_script{false};
            bool autoloaded{false};
            uint32_t entity_id{0};
            uint64_t fuel_limit{50000};
            uint32_t tick_interval{1};
            bool persist_across_reload{false};

            std::string script_id() const {
                return inline_script ? ("inline:" + std::to_string(entity_id))
                                     : stable_script_id(resolved_path);
            }
        };
        std::vector<PlayScriptSpec> script_specs;
        std::mutex inline_update_mutex;
        std::unordered_map<uint32_t, std::string> inline_source_updates;
        uint64_t script_fuel_limit{50000};
        std::unordered_set<std::string> script_capabilities;
        std::atomic<bool> script_reload_requested{false};
        std::atomic<uint32_t> server_tick{0};
        std::atomic<uint32_t> script_loaded_count{0};
        std::atomic<uint32_t> script_ticks{0};
        std::atomic<uint32_t> script_errors{0};
        std::atomic<uint32_t> script_spawns{0};
        crumblt::physics::PlayerBody player_body;
    };

    // Opt-in Play Mode tracing for debugging local player/camera sync.
    // Enable by setting CRUMBLT_DEBUG_PLAY=1 in the environment.
    bool play_debug_enabled() {
        static const bool enabled = std::getenv("CRUMBLT_DEBUG_PLAY") != nullptr;
        return enabled;
    }

    void queue_play_script_reload(PlaySession& session, const crumblt::Registry& registry) {
        {
            std::lock_guard<std::mutex> lock(session.inline_update_mutex);
            session.inline_source_updates.clear();
            auto script_view = registry.view<const crumblt::ecs::Script>();
            for (auto [entity, script] : script_view.each()) {
                if (!script.is_active || script.script_source.empty()) continue;
                session.inline_source_updates[static_cast<uint32_t>(entity)] = script.script_source;
            }
        }
        session.script_reload_requested = true;
    }

    std::string resolve_script_path_studio(const std::string& raw) {
        namespace fs = std::filesystem;
        std::error_code ec;
        if (fs::exists(raw, ec)) return raw;
        return resolve_relative_file(raw);
    }

    void render_scene_3d(crumblt::Registry& registry, AssetCache& assets, const Camera& camera,
                         int framebuffer_width, int framebuffer_height,
                         int viewport_x, int viewport_y, int viewport_width, int viewport_height,
                         bool hide_local_avatar = false, uint32_t local_avatar_id = 0,
                         entt::entity selected_entity = entt::null,
                         entt::entity hovered_entity = entt::null) {
        if (framebuffer_width <= 0 || framebuffer_height <= 0) return;
        if (viewport_width <= 0 || viewport_height <= 0) return;

        viewport_x = std::max(0, std::min(viewport_x, framebuffer_width));
        viewport_y = std::max(0, std::min(viewport_y, framebuffer_height));
        viewport_width = std::min(viewport_width, framebuffer_width - viewport_x);
        viewport_height = std::min(viewport_height, framebuffer_height - viewport_y);
        if (viewport_width <= 0 || viewport_height <= 0) return;

        // Render the 3D scene only inside the Viewport window's content rectangle.
        glEnable(GL_SCISSOR_TEST);
        glScissor(viewport_x, viewport_y, viewport_width, viewport_height);
        glViewport(viewport_x, viewport_y, viewport_width, viewport_height);
        glClearColor(0.12f, 0.15f, 0.22f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);

        float aspect = static_cast<float>(viewport_width) / static_cast<float>(viewport_height > 0 ? viewport_height : 1);
        setup_perspective(60.0f, aspect, 0.1f, 1000.0f);

        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        setup_model_lighting();
        gluLookAt(
            camera.pos.x, camera.pos.y, camera.pos.z,
            camera.target.x, camera.target.y, camera.target.z,
            0.0, 1.0, 0.0
        );

        g_last_draw_calls = 0;
        draw_grid(20.0f, 1.0f);
        g_last_draw_calls++;

        glDisable(GL_TEXTURE_2D);
        auto draw_loaded_model = [&](AssetCache::ModelEntry& entry, const crumblt::ecs::Mesh& mesh) {
            // Light imported meshes with their glTF vertex normals. Built-in
            // primitives use hand-painted per-face colors without lighting.
            glEnable(GL_LIGHTING);
            glEnable(GL_COLOR_MATERIAL);
            unsigned int override_texture = 0;
            if (!mesh.material_id.empty() && crumblt::assets::is_texture_path(mesh.material_id)) {
                AssetCache::TextureEntry* tex = assets.get_texture(mesh.material_id);
                if (tex && tex->loaded) {
                    if (tex->gl_texture == 0) tex->gl_texture = upload_texture_gl(tex->data);
                    override_texture = tex->gl_texture;
                }
            }
            for (const auto& part : entry.data.meshes) {
                crumblt::math::Vec3 base_color(1.0f, 1.0f, 1.0f);
                int texture_index = -1;
                if (part.material_index >= 0 &&
                    static_cast<size_t>(part.material_index) < entry.data.materials.size()) {
                    const auto& material = entry.data.materials[static_cast<size_t>(part.material_index)];
                    base_color = material.base_color;
                    texture_index = material.texture_index;
                }
                unsigned int texture_id = override_texture;
                if (texture_id == 0 && texture_index >= 0 &&
                    static_cast<size_t>(texture_index) < entry.data.textures.size() &&
                    static_cast<size_t>(texture_index) < entry.gl_textures.size()) {
                    if (entry.gl_textures[static_cast<size_t>(texture_index)] == 0) {
                        entry.gl_textures[static_cast<size_t>(texture_index)] =
                            upload_texture_gl(entry.data.textures[static_cast<size_t>(texture_index)]);
                    }
                    texture_id = entry.gl_textures[static_cast<size_t>(texture_index)];
                }
                if (texture_id != 0) {
                    glEnable(GL_TEXTURE_2D);
                    glBindTexture(GL_TEXTURE_2D, texture_id);
                } else {
                    glDisable(GL_TEXTURE_2D);
                }
                glColor3f(base_color.x * mesh.tint_color.x,
                          base_color.y * mesh.tint_color.y,
                          base_color.z * mesh.tint_color.z);
                glBegin(GL_TRIANGLES);
                for (uint32_t index : part.indices) {
                    if (index >= part.vertices.size()) continue;
                    const auto& vertex = part.vertices[index];
                    glNormal3f(vertex.normal.x, vertex.normal.y, vertex.normal.z);
                    if (texture_id != 0) glTexCoord2f(vertex.u, vertex.v);
                    glVertex3f(vertex.position.x, vertex.position.y, vertex.position.z);
                }
                glEnd();
                if (texture_id != 0) {
                    glBindTexture(GL_TEXTURE_2D, 0);
                    glDisable(GL_TEXTURE_2D);
                }
            }
            glDisable(GL_COLOR_MATERIAL);
            glDisable(GL_LIGHTING);
        };

        auto view = registry.view<crumblt::ecs::Transform>();
        for (auto entity : view) {
            // First-person play mode: do not draw the local player's own avatar
            // capsule at the camera eye position, as it would fill/obstruct the view.
            if (hide_local_avatar &&
                static_cast<uint32_t>(entity) == local_avatar_id &&
                registry.try_get<crumblt::ecs::Avatar>(entity) != nullptr) {
                continue;
            }

            auto& tf = registry.get<crumblt::ecs::Transform>(entity);
            auto* avatar = registry.try_get<crumblt::ecs::Avatar>(entity);
            auto* mesh = registry.try_get<crumblt::ecs::Mesh>(entity);
            if (!avatar && mesh && !mesh->is_visible) {
                continue;
            }

            glPushMatrix();
            glTranslatef(tf.position.x, tf.position.y, tf.position.z);
            apply_rotation(tf.rotation);
            glScalef(tf.scale.x, tf.scale.y, tf.scale.z);
            g_last_draw_calls++;

            if (avatar) {
                draw_capsule(crumblt::physics::kCapsuleRadius, crumblt::physics::kCapsuleHeight,
                             0.1f, 0.9f, 0.8f);
            } else if (mesh) {
                AssetCache::ModelEntry* imported = nullptr;
                if (crumblt::assets::is_model_path(mesh->mesh_asset)) {
                    imported = assets.get_model(mesh->mesh_asset);
                    if (imported && !imported->loaded) imported = nullptr;
                }
                if (imported) {
                    draw_loaded_model(*imported, *mesh);
                } else if (!mesh->material_id.empty() && crumblt::assets::is_texture_path(mesh->material_id)) {
                    AssetCache::TextureEntry* tex = assets.get_texture(mesh->material_id);
                    if (tex && tex->loaded) {
                        if (tex->gl_texture == 0) tex->gl_texture = upload_texture_gl(tex->data);
                        glEnable(GL_TEXTURE_2D);
                        glBindTexture(GL_TEXTURE_2D, tex->gl_texture);
                        draw_textured_cube(1.0f, mesh->tint_color.x, mesh->tint_color.y, mesh->tint_color.z);
                        glBindTexture(GL_TEXTURE_2D, 0);
                        glDisable(GL_TEXTURE_2D);
                    } else {
                        draw_cube(1.0f, mesh->tint_color.x, mesh->tint_color.y, mesh->tint_color.z);
                    }
                } else if (mesh->mesh_asset.find("orb") != std::string::npos) {
                    draw_orb(0.5f, mesh->tint_color.x, mesh->tint_color.y, mesh->tint_color.z);
                } else if (mesh->mesh_asset.find("pyramid") != std::string::npos) {
                    draw_pyramid(1.0f, mesh->tint_color.x, mesh->tint_color.y, mesh->tint_color.z);
                } else {
                    draw_cube(1.0f, mesh->tint_color.x, mesh->tint_color.y, mesh->tint_color.z);
                }
            } else {
                draw_cube(1.0f, 0.85f, 0.55f, 0.25f);
            }

            glPopMatrix();
        }
        glDisable(GL_TEXTURE_2D);

        // Selection / hover outlines drawn on top of the scene geometry.
        auto draw_entity_outline = [&](entt::entity entity, float r, float g, float b, float inflate) {
            if (entity == entt::null || !registry.valid(entity)) return;
            const auto* tf = registry.try_get<crumblt::ecs::Transform>(entity);
            if (!tf) return;
            if (hide_local_avatar &&
                static_cast<uint32_t>(entity) == local_avatar_id &&
                registry.try_get<crumblt::ecs::Avatar>(entity) != nullptr) {
                return;
            }

            crumblt::math::Vec3 bounds_min, bounds_max;
            entity_local_bounds(registry, entity, assets, bounds_min, bounds_max);
            const crumblt::math::Vec3 center((bounds_min.x + bounds_max.x) * 0.5f,
                                             (bounds_min.y + bounds_max.y) * 0.5f,
                                             (bounds_min.z + bounds_max.z) * 0.5f);
            const crumblt::math::Vec3 half((bounds_max.x - bounds_min.x) * 0.5f * inflate,
                                           (bounds_max.y - bounds_min.y) * 0.5f * inflate,
                                           (bounds_max.z - bounds_min.z) * 0.5f * inflate);

            glPushMatrix();
            glTranslatef(tf->position.x, tf->position.y, tf->position.z);
            apply_rotation(tf->rotation);
            glScalef(tf->scale.x, tf->scale.y, tf->scale.z);
            glColor3f(r, g, b);
            const float corners[8][3] = {
                {center.x - half.x, center.y - half.y, center.z - half.z},
                {center.x + half.x, center.y - half.y, center.z - half.z},
                {center.x + half.x, center.y + half.y, center.z - half.z},
                {center.x - half.x, center.y + half.y, center.z - half.z},
                {center.x - half.x, center.y - half.y, center.z + half.z},
                {center.x + half.x, center.y - half.y, center.z + half.z},
                {center.x + half.x, center.y + half.y, center.z + half.z},
                {center.x - half.x, center.y + half.y, center.z + half.z},
            };
            const int edges[12][2] = {
                {0, 1}, {1, 2}, {2, 3}, {3, 0},
                {4, 5}, {5, 6}, {6, 7}, {7, 4},
                {0, 4}, {1, 5}, {2, 6}, {3, 7},
            };
            g_last_draw_calls++;
            glBegin(GL_LINES);
            for (const auto& edge : edges) {
                glVertex3f(corners[edge[0]][0], corners[edge[0]][1], corners[edge[0]][2]);
                glVertex3f(corners[edge[1]][0], corners[edge[1]][1], corners[edge[1]][2]);
            }
            glEnd();
            glPopMatrix();
        };

        glDisable(GL_DEPTH_TEST);
        glLineWidth(2.0f);
        if (hovered_entity != entt::null && hovered_entity != selected_entity) {
            draw_entity_outline(hovered_entity, 0.85f, 0.92f, 1.0f, 1.06f);
        }
        draw_entity_outline(selected_entity, 1.0f, 0.82f, 0.2f, 1.05f);
        glLineWidth(1.0f);
        glEnable(GL_DEPTH_TEST);

        glDisable(GL_SCISSOR_TEST);
        glViewport(0, 0, framebuffer_width, framebuffer_height);
    }

    void run_server_simulation(std::atomic<bool>& should_run, ENetHost* srv, uint32_t avatar_id,
                               crumblt::WorldSnapshot initial_state, PlaySession& session) {
        if (!srv) return;

        crumblt::Registry srv_reg;
        initial_state.apply_to(srv_reg);
        uint64_t tick = 0;
        float angle = 0.0f;
        entt::entity server_avatar = entt::null;
        std::unordered_map<uint32_t, entt::entity> id_to_entity;
        struct EmbeddedPlayerSim {
            crumblt::physics::PlayerBody body;
            float target_x{0.0f};
            float target_z{0.0f};
            bool has_target{false};
            bool jump_pending{false};
        };
        std::unordered_map<uint32_t, EmbeddedPlayerSim> player_sim;
        uint32_t next_ugc_id = 500;
        std::vector<uint32_t> online_user_ids;
        for (auto entity : srv_reg.view<crumblt::ecs::Transform>()) {
            const uint32_t id = static_cast<uint32_t>(entity);
            id_to_entity[id] = entity;
            if (id >= next_ugc_id) next_ugc_id = id + 1;
        }

        struct PlayScriptRuntime {
            std::string source_path;
            std::string resolved_path;
            std::string inline_source;
            std::string module_name;
            std::string script_id;
            bool inline_script{false};
            bool autoloaded{false};
            bool persist_across_reload{false};
            uint32_t entity_id{0};
            uint64_t fuel_limit{50000};
            uint64_t generation{0};
            uint32_t tick_interval{1};
            std::unique_ptr<crumblt::wasm::WasmSandbox> sandbox;
            std::filesystem::file_time_type mtime{};
            bool loaded{false};
        };
        std::vector<PlayScriptRuntime> scripts;
        scripts.reserve(session.script_specs.size());
        for (const auto& spec : session.script_specs) {
            PlayScriptRuntime rt;
            rt.source_path = spec.source_path;
            rt.resolved_path = spec.resolved_path;
            rt.inline_source = spec.inline_source;
            rt.module_name = spec.module_name.empty() ? "StudioPlayScript" : spec.module_name;
            rt.script_id = spec.script_id();
            rt.inline_script = spec.inline_script;
            rt.autoloaded = spec.autoloaded;
            rt.persist_across_reload = spec.persist_across_reload;
            rt.entity_id = spec.entity_id;
            rt.fuel_limit = spec.fuel_limit;
            rt.tick_interval = std::max<uint32_t>(1u, spec.tick_interval);
            scripts.push_back(std::move(rt));
        }
        session.script_loaded_count = 0;
        const std::string play_manifest_path = resolve_relative_file("scripts/script_manifest.json");

        auto script_label = [](const PlayScriptRuntime& rt) {
            return rt.inline_script ? std::string("inline source") : rt.resolved_path;
        };

        // Drop stale owned props from a previous run for non-persistent scripts
        // before any init runs.
        for (const auto& rt : scripts) {
            if (rt.persist_across_reload || rt.script_id.empty()) continue;
            size_t removed = crumblt::wasm::WasmSandbox::despawn_owned(srv_reg, id_to_entity, rt.script_id);
            if (removed > 0) {
                std::cout << "[Studio] Play Mode: removed " << removed
                          << " stale owned entities for " << rt.script_id
                          << " (persist_across_reload=false)\n";
            }
        }

        auto handle_play_runtime_failure = [&](PlayScriptRuntime& rt, const char* phase) {
            if (rt.persist_across_reload || !rt.sandbox) return;
            size_t removed = crumblt::wasm::WasmSandbox::despawn_owned(srv_reg, id_to_entity, rt.script_id);
            std::cerr << "[Studio] Play Mode script failed during " << phase << " ("
                      << script_label(rt) << "); despawned " << removed
                      << " owned entities (persist_across_reload=false)\n";
        };

        auto load_script_runtime = [&](PlayScriptRuntime& rt, bool initial_load) -> bool {
            if (rt.inline_script ? rt.inline_source.empty() : rt.resolved_path.empty()) {
                return false;
            }
            if (!rt.inline_script) {
                std::error_code ec;
                auto mt = std::filesystem::last_write_time(rt.resolved_path, ec);
                if (!ec) rt.mtime = mt;
            }
            // Default reload: despawn the old instance's spawned entities
            // BEFORE the new instance's init runs so props are not duplicated.
            if (rt.sandbox && !rt.persist_across_reload) {
                size_t removed = crumblt::wasm::WasmSandbox::despawn_owned(srv_reg, id_to_entity, rt.script_id);
                if (removed > 0) {
                    std::cout << "[Studio] Play Mode: despawned " << removed
                              << " owned entities before reload of " << rt.script_id << "\n";
                }
            }
            rt.generation++;
            auto candidate = std::make_unique<crumblt::wasm::WasmSandbox>();
            if (!candidate->init(nullptr, rt.fuel_limit, 16 * 1024 * 1024,
                                 &srv_reg, &id_to_entity, &next_ugc_id,
                                 &session.script_capabilities, &online_user_ids,
                                 rt.script_id, rt.generation, rt.persist_across_reload,
                                 rt.entity_id, 256)) {
                session.script_errors++;
                std::cerr << "[Studio] Play Mode script init failed ("
                          << script_label(rt) << "): " << candidate->last_error << "\n";
                return false;
            }
            bool loaded = false;
            if (rt.inline_script) {
                loaded = candidate->load_wat(rt.inline_source, rt.module_name);
            } else {
                loaded = candidate->load_file(rt.resolved_path, rt.module_name);
            }
            if (!loaded) {
                if (!rt.persist_across_reload) {
                    crumblt::wasm::WasmSandbox::despawn_owned(srv_reg, id_to_entity, rt.script_id);
                }
                session.script_errors++;
                std::cerr << "[Studio] Play Mode script load failed ("
                          << script_label(rt) << "): "
                          << (candidate->last_error.empty() ? "compile/instantiate error" : candidate->last_error)
                          << "\n";
                return false;
            }
            rt.sandbox = std::move(candidate);
            rt.loaded = true;
            std::cout << "[Studio] Play Mode script "
                      << (initial_load ? "loaded" : "reloaded") << ": "
                      << script_label(rt) << " (generation=" << rt.generation
                      << ", persist=" << (rt.persist_across_reload ? "true" : "false")
                      << ", exports:";
            for (const auto& name : rt.sandbox->export_names()) std::cout << " " << name;
            std::cout << ")\n";
            return true;
        };

        uint32_t loaded_count = 0;
        for (auto& rt : scripts) {
            if (load_script_runtime(rt, true)) ++loaded_count;
        }
        session.script_loaded_count = loaded_count;
        if (scripts.empty()) {
            std::cout << "[Studio] Play Mode: no WASM scripts found "
                         "(scripts/ folder empty and no active Script components).\n";
        }

        ENetPeer* authorized_peer = nullptr;

        while (should_run) {
            auto t0 = std::chrono::steady_clock::now();
            ENetEvent ev;
            while (enet_host_service(srv, &ev, 0) > 0) {
                if (ev.type == ENET_EVENT_TYPE_CONNECT) {
                    if (!authorized_peer) {
                        authorized_peer = ev.peer;
                    }
                    else {
                        enet_peer_disconnect_now(ev.peer, 0);
                        continue;
                    }
                    auto snap = crumblt::WorldSnapshot::capture(srv_reg, tick, "StudioSimulation");
                    std::string j = snap.to_json();
                    ENetPacket* p = enet_packet_create(j.data(), j.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                    enet_peer_send(ev.peer, 0, p);
                    enet_host_flush(srv);
                }
                else if (ev.type == ENET_EVENT_TYPE_DISCONNECT) {
                    if (ev.peer == authorized_peer) authorized_peer = nullptr;
                }
                else if (ev.type == ENET_EVENT_TYPE_RECEIVE) {
                    if (ev.peer != authorized_peer || ev.packet->dataLength > 4096) {
                        enet_packet_destroy(ev.packet);
                        continue;
                    }
                    std::string payload(reinterpret_cast<char*>(ev.packet->data), ev.packet->dataLength);
                    while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                    enet_packet_destroy(ev.packet);
                    if (payload.find("\"player_input\"") != std::string::npos) {
                        size_t p_pos = payload.find("\"position\"");
                        if (p_pos != std::string::npos) {
                            size_t b1 = payload.find('[', p_pos);
                            size_t b2 = payload.find(']', b1);
                            if (b1 != std::string::npos && b2 != std::string::npos) {
                                std::stringstream ss(payload.substr(b1 + 1, b2 - b1 - 1));
                                std::string item;
                                std::vector<float> coords;
                                while (std::getline(ss, item, ',')) {
                                    try { coords.push_back(std::stof(item)); } catch (...) {}
                                }
                                if (coords.size() >= 3 &&
                                    std::isfinite(coords[0]) && std::isfinite(coords[1]) && std::isfinite(coords[2])) {
                                    bool jump_requested = false;
                                    size_t jump_pos = payload.find("\"jump\"");
                                    if (jump_pos != std::string::npos) {
                                        size_t c = payload.find(':', jump_pos);
                                        if (c != std::string::npos) {
                                            const size_t t = payload.find("true", c);
                                            const size_t end_val = payload.find_first_of(",}\n", c);
                                            jump_requested = (t != std::string::npos &&
                                                              (end_val == std::string::npos || t < end_val));
                                        }
                                    }
                                    // Keep the Studio simulation server authoritative over client transforms.
                                    float px = std::max(-100.0f, std::min(100.0f, coords[0]));
                                    float py = std::max(0.0f, std::min(100.0f, coords[1]));
                                    float pz = std::max(-100.0f, std::min(100.0f, coords[2]));

                                    auto av_entity = static_cast<entt::entity>(avatar_id);
                                    const bool have_avatar = server_avatar != entt::null &&
                                                             srv_reg.valid(server_avatar);
                                    if (!have_avatar) {
                                        av_entity = srv_reg.create(av_entity);
                                        server_avatar = av_entity;
                                        if (py < crumblt::physics::kCapsuleHalfHeight) {
                                            py = crumblt::physics::kCapsuleHalfHeight;
                                        }
                                        srv_reg.emplace_or_replace<crumblt::ecs::Transform>(av_entity, crumblt::math::Vec3(px, py, pz));
                                        srv_reg.emplace_or_replace<crumblt::ecs::Mesh>(av_entity, "models/avatar_capsule.obj", "materials/player.mat");
                                        srv_reg.emplace_or_replace<crumblt::ecs::Avatar>(av_entity, "StudioUser", "StudioPlayer", 1u);
                                        id_to_entity[avatar_id] = av_entity;
                                        online_user_ids.push_back(avatar_id);
                                        {
                                            auto& sim = player_sim[static_cast<uint32_t>(av_entity)];
                                            sim.body = crumblt::physics::PlayerBody{};
                                            sim.target_x = px;
                                            sim.target_z = pz;
                                            sim.has_target = true;
                                            sim.jump_pending = jump_requested;
                                        }
                                        for (auto& rt : scripts) {
                                            if (!rt.loaded || !rt.sandbox || !rt.sandbox->has_on_user_enter) continue;
                                            if (!rt.sandbox->execute_on_user_enter(avatar_id, 25000)) {
                                                session.script_errors++;
                                                handle_play_runtime_failure(rt, "on_user_enter");
                                            }
                                        }
                                    } else {
                                        av_entity = server_avatar;
                                        auto& sim = player_sim[static_cast<uint32_t>(av_entity)];
                                        sim.target_x = px;
                                        sim.target_z = pz;
                                        sim.has_target = true;
                                        if (jump_requested) sim.jump_pending = true;
                                    }
                                    if (play_debug_enabled()) {
                                        static std::atomic<uint32_t> debug_count{0};
                                        if ((debug_count.fetch_add(1) % 15u) == 0u) {
                                            const auto* dbg_tf = srv_reg.try_get<crumblt::ecs::Transform>(av_entity);
                                            std::cout << "[Studio][debug] server avatar="
                                                      << static_cast<uint32_t>(av_entity)
                                                      << " created=" << (!have_avatar ? 1 : 0)
                                                      << " pos=["
                                                      << (dbg_tf ? dbg_tf->position.x : 0.0f) << ", "
                                                      << (dbg_tf ? dbg_tf->position.y : 0.0f) << ", "
                                                      << (dbg_tf ? dbg_tf->position.z : 0.0f) << "]\n";
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // Script watch-folder swap / explicit reload request (simple swap per script).
            const bool reload_all_requested = session.script_reload_requested.exchange(false);
            std::unordered_map<uint32_t, std::string> inline_updates;
            if (reload_all_requested) {
                std::lock_guard<std::mutex> lock(session.inline_update_mutex);
                inline_updates = session.inline_source_updates;
                session.inline_source_updates.clear();
            }
            for (auto& rt : scripts) {
                bool reload_rt = reload_all_requested;
                if (reload_all_requested && rt.inline_script && rt.entity_id != 0) {
                    auto update = inline_updates.find(rt.entity_id);
                    if (update != inline_updates.end() && !update->second.empty()) {
                        rt.inline_source = update->second;
                    }
                }
                if (!rt.inline_script && !rt.resolved_path.empty()) {
                    std::error_code ec;
                    auto mt = std::filesystem::last_write_time(rt.resolved_path, ec);
                    if (!ec && mt != rt.mtime) {
                        rt.mtime = mt;
                        reload_rt = true;
                    }
                }
                if (reload_rt) {
                    // Pick up manifest persist_across_reload changes on reload.
                    ScriptManifestInfo live_manifest;
                    if (load_script_manifest_info(play_manifest_path, live_manifest)) {
                        rt.persist_across_reload = studio_manifest_persist_for(live_manifest, rt.script_id);
                    }
                    load_script_runtime(rt, false);
                }
            }
            uint32_t loaded_count_now = 0;
            for (const auto& rt : scripts) {
                if (rt.loaded) ++loaded_count_now;
            }
            session.script_loaded_count = loaded_count_now;

            tick++;
            session.server_tick = static_cast<uint32_t>(tick);

            // Authoritative player-capsule simulation (20Hz fixed step). Only the
            // player capsule is dynamic; placed props and the baseplate are static
            // AABB colliders and never fall.
            {
                const crumblt::math::Vec3 gravity = crumblt::physics::world_gravity(srv_reg);
                const auto colliders = crumblt::physics::collect_static_colliders(srv_reg);
                for (auto [entity, avatar, tf] :
                     srv_reg.view<crumblt::ecs::Avatar, crumblt::ecs::Transform>().each()) {
                    auto& sim = player_sim[static_cast<uint32_t>(entity)];
                    crumblt::math::Vec3 delta(0.0f, 0.0f, 0.0f);
                    if (sim.has_target) {
                        delta.x = sim.target_x - tf.position.x;
                        delta.z = sim.target_z - tf.position.z;
                    }
                    const bool jump = sim.jump_pending;
                    sim.jump_pending = false;
                    crumblt::physics::step_player(sim.body, tf.position, gravity, 0.05f,
                                                  jump, colliders, delta);
                    avatar.is_grounded = sim.body.grounded;
                }
            }

            for (auto& rt : scripts) {
                if (!rt.loaded || !rt.sandbox || !rt.sandbox->has_on_tick) continue;
                if (rt.tick_interval > 1 && (tick % rt.tick_interval != 0)) continue;
                session.script_ticks++;
                if (!rt.sandbox->execute_on_tick(rt.fuel_limit)) {
                    session.script_errors++;
                    handle_play_runtime_failure(rt, "on_tick");
                }
            }

            if (srv->connectedPeers > 0) {
                auto snap = crumblt::WorldSnapshot::capture(srv_reg, tick, "StudioSimulation");
                std::string j = snap.to_json();
                ENetPacket* p = enet_packet_create(j.data(), j.size() + 1, ENET_PACKET_FLAG_UNSEQUENCED);
                enet_host_broadcast(srv, 1, p);
                enet_host_flush(srv);
            }

            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
            if (elapsed < std::chrono::milliseconds(50)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50) - elapsed);
            }
        }

        scripts.clear();
        enet_host_destroy(srv);
    }

    uint32_t choose_avatar_entity_id(const crumblt::WorldSnapshot& initial_snap,
                                     uint32_t start_id = 888, uint32_t limit = 100000u) {
        using entity_traits = entt::entt_traits<entt::entity>;
        // Compare entity indices, not raw handles: saved/protocol entity IDs may
        // carry EnTT version bits, so a room entity at index 888 can have a raw
        // ID like 3146616 and still collide with the avatar slot.
        for (uint32_t id = start_id; id < limit; ++id) {
            const uint32_t avatar_index = static_cast<uint32_t>(
                entity_traits::to_entity(static_cast<entt::entity>(id)));
            bool index_in_use = false;
            for (const auto& e : initial_snap.entities) {
                const uint32_t entity_index = static_cast<uint32_t>(
                    entity_traits::to_entity(static_cast<entt::entity>(e.id)));
                if (entity_index == avatar_index) {
                    index_in_use = true;
                    break;
                }
            }
            if (!index_in_use) return id;
        }
        return start_id;
    }

    void start_play_mode(PlaySession& session, const crumblt::Registry& current_reg,
                         const std::unordered_set<std::string>& capabilities = {}) {
        if (session.is_playing) return;
        if (!g_enet_ready) {
            std::cerr << "[Studio] Play Mode unavailable: ENet failed to initialize.\n";
            return;
        }

        // Capture the edit-time scene so Play Mode runtime mutations can be rolled back on Stop.
        session.edit_snapshot = crumblt::WorldSnapshot::capture(current_reg, 0, "StudioLiveState");
        session.has_edit_snapshot = true;

        // Build Play Mode scripts: autoload every module in scripts/ (no entity
        // Script component required), then add active entity Script components.
        {
            std::lock_guard<std::mutex> lock(session.inline_update_mutex);
            session.inline_source_updates.clear();
        }
        session.script_specs.clear();
        session.script_fuel_limit = 50000;
        session.script_reload_requested = false;
        session.server_tick = 0;
        session.script_loaded_count = 0;
        session.script_ticks = 0;
        session.script_errors = 0;
        session.script_spawns = 0;
        session.player_body = crumblt::physics::PlayerBody{};

        std::unordered_set<std::string> seen_script_files;
        for (const auto& file_path : list_autoload_script_files()) {
            PlaySession::PlayScriptSpec spec;
            spec.source_path = file_path;
            spec.resolved_path = file_path;
            spec.inline_script = false;
            spec.autoloaded = true;
            spec.fuel_limit = 50000;
            spec.tick_interval = 1;
            const std::filesystem::path fs_path(file_path);
            spec.module_name = fs_path.stem().string();
            if (spec.module_name.empty()) spec.module_name = "StudioPlayScript";
            session.script_specs.push_back(spec);
            seen_script_files.insert(canonical_script_key(file_path));
        }

        std::vector<entt::entity> script_entities;
        for (auto entity : current_reg.view<const crumblt::ecs::Script>()) {
            script_entities.push_back(entity);
        }
        std::sort(script_entities.begin(), script_entities.end(),
                  [](entt::entity a, entt::entity b) {
                      return static_cast<uint32_t>(a) < static_cast<uint32_t>(b);
                  });
        for (entt::entity entity : script_entities) {
            const auto* script = current_reg.try_get<crumblt::ecs::Script>(entity);
            if (!script || !script->is_active) continue;
            if (script->module_path.empty() && script->script_source.empty()) continue;
            PlaySession::PlayScriptSpec spec;
            spec.entity_id = static_cast<uint32_t>(entity);
            spec.fuel_limit = std::max<uint64_t>(10000ULL, script->fuel_limit);
            spec.tick_interval = std::max<uint32_t>(1u, script->tick_interval);
            spec.source_path = script->module_path;
            if (!script->script_source.empty()) {
                spec.inline_script = true;
                spec.inline_source = script->script_source;
                spec.module_name = script->module_path.empty() ? "StudioInlineScript"
                    : std::filesystem::path(script->module_path).stem().string();
                if (spec.module_name.empty()) spec.module_name = "StudioPlayScript";
                session.script_specs.push_back(std::move(spec));
            } else {
                spec.inline_script = false;
                spec.resolved_path = resolve_script_path_studio(script->module_path);
                const std::string key = canonical_script_key(spec.resolved_path);
                if (seen_script_files.find(key) != seen_script_files.end()) {
                    // Already autoloaded from scripts/; avoid executing it twice.
                    continue;
                }
                seen_script_files.insert(key);
                spec.autoloaded = false;
                spec.module_name = std::filesystem::path(spec.resolved_path).stem().string();
                if (spec.module_name.empty()) spec.module_name = "StudioPlayScript";
                session.script_specs.push_back(std::move(spec));
                session.script_fuel_limit = std::max(session.script_fuel_limit,
                                                     session.script_specs.back().fuel_limit);
            }
        }
        for (const auto& spec : session.script_specs) {
            if (!spec.inline_script) {
                session.script_fuel_limit = std::max(session.script_fuel_limit, spec.fuel_limit);
            }
        }
        ScriptManifestInfo manifest_info;
        const std::string manifest_path = resolve_relative_file("scripts/script_manifest.json");
        const bool have_manifest = load_script_manifest_info(manifest_path, manifest_info);
        for (auto& spec : session.script_specs) {
            spec.persist_across_reload = studio_manifest_persist_for(manifest_info, spec.script_id());
        }
        session.script_capabilities = capabilities;
        if (session.script_capabilities.empty()) {
            if (!have_manifest || manifest_info.capabilities.empty()) {
                session.script_capabilities = {"spawn_prop", "set_transform", "identity", "read_transform"};
            } else {
                session.script_capabilities = manifest_info.capabilities;
            }
        }

        auto initial_snap = session.edit_snapshot;
        // Avatars are connection-scoped and must not be seeded into a fresh Play session.
        initial_snap.entities.erase(
            std::remove_if(initial_snap.entities.begin(), initial_snap.entities.end(),
                [](const crumblt::EntitySnapshot& e) { return e.has_avatar; }),
            initial_snap.entities.end()
        );

        uint32_t avatar_id = choose_avatar_entity_id(initial_snap);
        session.my_avatar_id = avatar_id;

        ENetAddress srv_addr;
        enet_address_set_host(&srv_addr, "127.0.0.1");
        srv_addr.port = session.port;
        ENetHost* srv = enet_host_create(&srv_addr, 1, 2, 0, 0);
        if (!srv) {
            std::cerr << "[Studio] Play Mode failed: could not bind ENet server port " << session.port << ".\n";
            session.has_edit_snapshot = false;
            return;
        }

        session.server_should_run = true;
        session.server_thread = std::thread(
            run_server_simulation,
            std::ref(session.server_should_run),
            srv,
            avatar_id,
            std::move(initial_snap),
            std::ref(session)
        );

        session.client_host = enet_host_create(nullptr, 1, 2, 0, 0);
        if (!session.client_host) {
            std::cerr << "[Studio] Play Mode failed: could not create client ENet host.\n";
            session.server_should_run = false;
            if (session.server_thread.joinable()) session.server_thread.join();
            session.has_edit_snapshot = false;
            return;
        }

        ENetAddress addr;
        enet_address_set_host(&addr, "127.0.0.1");
        addr.port = session.port;
        session.server_peer = enet_host_connect(session.client_host, &addr, 2, 0);
        if (!session.server_peer) {
            std::cerr << "[Studio] Play Mode failed: could not initiate ENet connection.\n";
            enet_host_destroy(session.client_host);
            session.client_host = nullptr;
            session.server_should_run = false;
            if (session.server_thread.joinable()) session.server_thread.join();
            session.has_edit_snapshot = false;
            return;
        }
        session.client_connected = false;
        session.is_playing = true;
        std::cout << "[Studio] Play Mode started: Headless server thread running on port " << session.port << ".\n";
    }

    void stop_play_mode(PlaySession& session, crumblt::Registry* registry = nullptr) {
        if (!session.is_playing && !session.server_thread.joinable() && !session.client_host) return;
        if (session.server_peer) {
            enet_peer_disconnect_now(session.server_peer, 0);
            if (session.client_host) {
                enet_host_flush(session.client_host);
            }
            session.server_peer = nullptr;
        }
        if (session.client_host) {
            enet_host_destroy(session.client_host);
            session.client_host = nullptr;
        }
        session.client_connected = false;
        session.server_should_run = false;
        if (session.server_thread.joinable()) {
            session.server_thread.join();
        }
        if (registry && session.has_edit_snapshot) {
            session.edit_snapshot.apply_to(*registry);
        }
        session.has_edit_snapshot = false;
        session.edit_snapshot = crumblt::WorldSnapshot{};
        session.is_playing = false;
        session.script_specs.clear();
        {
            std::lock_guard<std::mutex> lock(session.inline_update_mutex);
            session.inline_source_updates.clear();
        }
        session.script_loaded_count = 0;
        session.script_reload_requested = false;
        session.player_body = crumblt::physics::PlayerBody{};
        std::cout << "[Studio] Play Mode stopped: Headless server thread terminated cleanly.\n";
    }

    // --- Developer Console (Phase 2a) ---------------------------------------

    enum class ConsoleLevel { Info, Output, Warn, Error };

    struct ConsoleLine {
        ConsoleLevel level{ConsoleLevel::Info};
        std::string text;
    };

    struct ScriptModuleInfo {
        std::string name;
        std::string source_path; // path requested by the creator (portable in room snapshots)
        std::string path;        // resolved path used for file I/O
        std::string module_name;
        std::string error;
        bool validate_ok{false};
        bool loaded{false};
        bool has_init{false};
        bool has_on_tick{false};
        bool has_on_user_enter{false};
        bool has_on_user_leave{false};
        size_t byte_size{0};
        uint64_t fuel_limit{10000};
        size_t memory_limit{16 * 1024 * 1024};
        std::vector<std::string> exports;
    };

    struct DeveloperConsole {
        using CustomCommandFn = std::function<void(DeveloperConsole&, const std::vector<std::string>&)>;

        crumblt::Registry* registry{nullptr};
        AssetCache* assets{nullptr};
        entt::entity* selected_entity{nullptr};
        PlaySession* session{nullptr};
        Camera* camera{nullptr};
        ViewportRect* viewport{nullptr};
        ProjectState* project{nullptr};
        GizmoState* gizmo{nullptr};
        entt::entity* hovered_entity{nullptr};

        bool open{false};
        bool focus_requested{false};
        char input_buffer[512]{};
        std::vector<ConsoleLine> lines;
        std::vector<std::string> history;
        int history_pos{-1};
        std::string pending_command;
        bool scroll_to_bottom{false};
        bool json_mode{false};
        std::string active_command;

        bool autosave_enabled{false};
        double autosave_timer{0.0};
        std::chrono::steady_clock::time_point start_time{std::chrono::steady_clock::now()};
        int frame_count{0};
        float fps{0.0f};
        float frame_ms{0.0f};
        int draw_calls{0};

        std::unordered_map<std::string, ScriptModuleInfo> script_modules;
        std::unordered_set<std::string> script_capabilities;
        std::string manifest_path;
        std::unordered_map<std::string, std::string> aliases;
        std::unordered_map<std::string, CustomCommandFn> custom_commands;
        std::unordered_map<std::string, std::string> custom_help;

        DeveloperConsole(crumblt::Registry& reg, AssetCache& asset_cache, entt::entity& sel,
                         PlaySession& play_session, Camera& cam, ViewportRect& vp,
                         ProjectState& proj, GizmoState& gizmo_state, entt::entity& hovered)
            : registry(&reg), assets(&asset_cache), selected_entity(&sel),
              session(&play_session), camera(&cam), viewport(&vp), project(&proj),
              gizmo(&gizmo_state), hovered_entity(&hovered) {
            aliases["ls"] = "entities";
            aliases["rm"] = "delete";
            aliases["del"] = "delete";
            aliases["cls"] = "clear";
            aliases["?"] = "help";
            reload_script_capabilities();
            start_time = std::chrono::steady_clock::now();
            emit(ConsoleLevel::Info, "Crumblt Studio Developer Console. Type 'help' for commands, '~' to hide.");
        }

        static const char* level_name(ConsoleLevel level) {
            switch (level) {
                case ConsoleLevel::Warn: return "warn";
                case ConsoleLevel::Error: return "error";
                case ConsoleLevel::Output: return "output";
                default: return "info";
            }
        }

        static std::string json_escape(const std::string& in) {
            std::string out;
            out.reserve(in.size() + 8);
            for (unsigned char c : in) {
                switch (c) {
                    case '"': out += "\\\""; break;
                    case '\\': out += "\\\\"; break;
                    case '\n': out += "\\n"; break;
                    case '\r': out += "\\r"; break;
                    case '\t': out += "\\t"; break;
                    default:
                        if (c < 0x20) {
                            char buf[8];
                            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                            out += buf;
                        } else {
                            out += static_cast<char>(c);
                        }
                        break;
                }
            }
            return out;
        }

        static std::string trim_copy(const std::string& s) {
            const size_t begin = s.find_first_not_of(" \t\r\n");
            if (begin == std::string::npos) return {};
            const size_t end = s.find_last_not_of(" \t\r\n");
            return s.substr(begin, end - begin + 1);
        }

        static std::string lower_copy(std::string s) {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }

        static std::vector<std::string> tokenize(const std::string& line) {
            std::vector<std::string> out;
            std::string cur;
            bool in_quotes = false;
            char quote = 0;
            for (size_t i = 0; i < line.size(); ++i) {
                char c = line[i];
                if (in_quotes) {
                    if (c == quote) {
                        in_quotes = false;
                    } else if (c == '\\' && i + 1 < line.size() && (line[i + 1] == quote || line[i + 1] == '\\')) {
                        cur += line[++i];
                    } else {
                        cur += c;
                    }
                } else if (c == '"' || c == '\'') {
                    in_quotes = true;
                    quote = c;
                } else if (std::isspace(static_cast<unsigned char>(c))) {
                    if (!cur.empty()) {
                        out.push_back(cur);
                        cur.clear();
                    }
                } else {
                    cur += c;
                }
            }
            if (!cur.empty()) out.push_back(cur);
            return out;
        }

        static std::string fmt_float(float value, int precision = 3) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.*f", precision, value);
            return buf;
        }

        static std::string fmt_vec(const crumblt::math::Vec3& v) {
            return "(" + fmt_float(v.x) + ", " + fmt_float(v.y) + ", " + fmt_float(v.z) + ")";
        }

        static bool parse_float_token(const std::string& token, float& out) {
            try {
                size_t used = 0;
                const float value = std::stof(token, &used);
                if (used != token.size()) return false;
                out = value;
                return true;
            } catch (...) {
                return false;
            }
        }

        static bool parse_vec3_tokens(const std::vector<std::string>& tokens, size_t start,
                                      crumblt::math::Vec3& out, size_t& consumed) {
            consumed = 0;
            if (start >= tokens.size()) return false;
            const std::string& first = tokens[start];
            if (first.find(',') != std::string::npos) {
                std::string normalized = first;
                for (char& c : normalized) {
                    if (c == '(' || c == ')' || c == '[' || c == ']' || c == ',') c = ' ';
                }
                std::istringstream ss(normalized);
                float x = 0.0f, y = 0.0f, z = 0.0f;
                std::string extra;
                if (!(ss >> x >> y >> z) || (ss >> extra)) return false;
                out = crumblt::math::Vec3(x, y, z);
                consumed = 1;
                return true;
            }
            if (start + 2 < tokens.size()) {
                float x = 0.0f, y = 0.0f, z = 0.0f;
                if (parse_float_token(tokens[start], x) &&
                    parse_float_token(tokens[start + 1], y) &&
                    parse_float_token(tokens[start + 2], z)) {
                    out = crumblt::math::Vec3(x, y, z);
                    consumed = 3;
                    return true;
                }
            }
            return false;
        }

        static bool is_finite_vec(const crumblt::math::Vec3& v) {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        }

        static bool is_finite_quat(const crumblt::math::Quat& q) {
            return std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z) && std::isfinite(q.w);
        }

        void receive(ConsoleLevel level, const std::string& text) {
            if (json_mode) {
                lines.push_back({level, std::string("{\"command\":\"") + json_escape(active_command) +
                    "\",\"level\":\"" + level_name(level) + "\",\"message\":\"" + json_escape(text) + "\"}"});
            } else {
                lines.push_back({level, text});
            }
            if (lines.size() > 1000) {
                lines.erase(lines.begin(), lines.begin() + 200);
            }
            scroll_to_bottom = true;
        }
        void emit(ConsoleLevel level, const std::string& text) { receive(level, text); }
        void info(const std::string& text) { receive(ConsoleLevel::Info, text); }
        void output(const std::string& text) { receive(ConsoleLevel::Output, text); }
        void warn(const std::string& text) { receive(ConsoleLevel::Warn, text); }
        void error(const std::string& text) { receive(ConsoleLevel::Error, text); }

        void update_frame(float dt, int frames, int draws) {
            frame_count = frames;
            draw_calls = draws;
            frame_ms = dt * 1000.0f;
            fps = (dt > 1e-6f) ? (1.0f / dt) : 0.0f;
            if (autosave_enabled && project && !(session && session->is_playing) && project->dirty &&
                !project->current_path.empty()) {
                autosave_timer += dt;
                if (autosave_timer >= 60.0) {
                    autosave_timer = 0.0;
                    std::string err;
                    if (save_project_to_file(*project, *registry, project->current_path, err)) {
                        info("Autosaved " + project->current_path);
                    } else {
                        warn("Autosave failed: " + err);
                    }
                }
            }
        }

        void toggle() {
            open = !open;
            if (open) focus_requested = true;
        }

        void submit(const std::string& raw_line) {
            const std::string command = trim_copy(raw_line);
            if (command.empty()) return;
            if (history.empty() || history.back() != command) {
                history.push_back(command);
                if (history.size() > 200) history.erase(history.begin());
            }
            history_pos = -1;
            execute(command);
        }

        entt::entity find_entity(const std::string& raw_token) const {
            if (raw_token.empty() || !registry) return entt::null;
            std::string token = raw_token;
            if (!token.empty() && token[0] == '#') token.erase(token.begin());
            bool numeric = !token.empty();
            for (char c : token) {
                if (!std::isdigit(static_cast<unsigned char>(c))) { numeric = false; break; }
            }
            if (numeric) {
                try {
                    const unsigned long id = std::stoul(token);
                    const auto entity = static_cast<entt::entity>(static_cast<uint32_t>(id));
                    if (registry->valid(entity)) return entity;
                } catch (...) {}
            }
            std::string lower = lower_copy(raw_token);
            auto view = registry->view<const crumblt::ecs::Transform>();
            entt::entity case_insensitive_match = entt::null;
            for (auto entity : view) {
                if (!registry->valid(entity)) continue;
                const std::string display = entity_display_name(*registry, entity);
                if (display == raw_token) return entity;
                if (lower_copy(display) == lower && case_insensitive_match == entt::null) {
                    case_insensitive_match = entity;
                }
            }
            // Also match entities that have a Name/Script but no Transform.
            for (auto entity : registry->view<const crumblt::ecs::Name>()) {
                if (!registry->valid(entity)) continue;
                const std::string display = entity_display_name(*registry, entity);
                if (display == raw_token) return entity;
                if (lower_copy(display) == lower && case_insensitive_match == entt::null) {
                    case_insensitive_match = entity;
                }
            }
            return case_insensitive_match;
        }

        static std::vector<std::string> components_of(const crumblt::Registry& reg, entt::entity entity) {
            std::vector<std::string> out;
            if (reg.try_get<crumblt::ecs::Name>(entity)) out.push_back("Name");
            if (reg.try_get<crumblt::ecs::Transform>(entity)) out.push_back("Transform");
            if (reg.try_get<crumblt::ecs::Mesh>(entity)) out.push_back("Mesh");
            if (reg.try_get<crumblt::ecs::Avatar>(entity)) out.push_back("Avatar");
            if (reg.try_get<crumblt::ecs::Script>(entity)) out.push_back("Script");
            if (reg.try_get<crumblt::ecs::Space>(entity)) out.push_back("Space");
            return out;
        }

        static std::string join_strings(const std::vector<std::string>& values, const std::string& sep = ", ") {
            std::string out;
            for (size_t i = 0; i < values.size(); ++i) {
                if (i > 0) out += sep;
                out += values[i];
            }
            return out;
        }

        void reload_script_capabilities() {
            manifest_path = resolve_relative_file("scripts/script_manifest.json");
            if (!load_capability_manifest(manifest_path, script_capabilities)) {
                // Built-in Phase 2a allowlist fallback if a standalone binary has no scripts folder.
                script_capabilities = {"spawn_prop", "set_transform", "identity", "read_transform"};
            }
        }

        bool validate_script_file(const std::string& request_path, ScriptModuleInfo& info, bool mark_loaded = false) {
            info = ScriptModuleInfo{};
            info.source_path = request_path;
            info.path = resolve_script_path_studio(request_path);
            const std::filesystem::path fs_path(info.path);
            info.name = fs_path.stem().string();
            if (info.name.empty()) info.name = fs_path.filename().string();
            if (info.name.empty()) info.name = "module";
            info.module_name = info.name;
            info.fuel_limit = 10000;
            info.memory_limit = 16 * 1024 * 1024;
            info.loaded = mark_loaded;
            std::error_code ec;
            if (!std::filesystem::exists(info.path, ec) || !std::filesystem::is_regular_file(info.path, ec)) {
                info.error = "Script not found: " + info.path;
                return false;
            }
            info.byte_size = static_cast<size_t>(std::filesystem::file_size(info.path, ec));
            crumblt::Registry dummy_registry;
            std::unordered_map<uint32_t, entt::entity> id_map;
            uint32_t next_id = 500;
            std::vector<uint32_t> online;
            crumblt::wasm::WasmSandbox sandbox;
            if (!sandbox.init(nullptr, info.fuel_limit, info.memory_limit, &dummy_registry,
                              &id_map, &next_id, &script_capabilities, &online)) {
                info.error = sandbox.last_error.empty() ? "Wasm sandbox init failed" : sandbox.last_error;
                sandbox.cleanup();
                return false;
            }
            if (!sandbox.load_file(info.path, info.name, false)) {
                info.error = sandbox.last_error.empty() ? "Script validation failed" : sandbox.last_error;
                sandbox.cleanup();
                return false;
            }
            info.validate_ok = true;
            info.loaded = mark_loaded;
            info.has_init = sandbox.has_init;
            info.has_on_tick = sandbox.has_on_tick;
            info.has_on_user_enter = sandbox.has_on_user_enter;
            info.has_on_user_leave = sandbox.has_on_user_leave;
            info.exports = sandbox.export_names();
            sandbox.cleanup();
            return true;
        }

        void register_command(const std::string& name, const std::string& help,
                              CustomCommandFn fn) {
            const std::string key = lower_copy(name);
            custom_commands[key] = std::move(fn);
            custom_help[key] = help;
        }

        // Defined below: execute() dispatch, command implementations, and ImGui rendering.
        void execute(const std::string& raw_line);
        void render();
        static int input_callback(ImGuiInputTextCallbackData* data);
        std::string complete(const std::string& line) const;
        void emit_help(const std::string& topic);
        void cmd_script(const std::vector<std::string>& args, bool force, const std::string& raw_line);
        void cmd_tick(const std::vector<std::string>& args);
        void cmd_validate();
        void cmd_nancheck(const std::vector<std::string>& args);
    };


    void DeveloperConsole::emit_help(const std::string& topic) {
        static const std::vector<std::pair<std::string, std::string>> entries = {
            {"help [command]", "Show command list or detail for one command."},
            {"clear", "Clear the console output."},
            {"history", "Show recent console command history."},
            {"echo <text>", "Print text to the console."},
            {"version", "Show Studio version."},
            {"quit", "Request Studio shutdown."},
            {"space / space info", "Show active Space ID/name, gravity, bounds, occupants, tick rate, persistence."},
            {"entities / ls", "List entities with ID, name, components, and position."},
            {"inspect <name|id>", "Dump full component state for an entity."},
            {"components <name|id>", "List attached component types."},
            {"spawn <mesh> [name] [pos]", "Create an entity with Transform + Mesh."},
            {"delete <name|id> [--force] / rm", "Delete an entity (asks for confirmation without --force)."},
            {"rename <name|id> <new>", "Rename an entity."},
            {"move <name|id> <x> <y> <z>", "Set entity world position."},
            {"rotate <name|id> <x> <y> <z>", "Set entity Euler rotation in degrees."},
            {"scale <name|id> <x> <y> <z>", "Set entity scale."},
            {"attach <name|id> <component>", "Attach Name/Transform/Mesh/Avatar/Script/Space."},
            {"detach <name|id> <component>", "Detach Mesh/Avatar/Script/Space/Name."},
            {"select <name|id>", "Select an entity."},
            {"deselect", "Clear the current selection."},
            {"selection", "Show current selection."},
            {"focus <name|id>", "Move the editor camera to an entity."},
            {"gizmo [move|rotate|scale|world|local|on|off|snap on|off]", "Inspect or configure the transform gizmo."},
            {"script list", "List validated/loaded modules, scripts/ autoload files, and entity Script components."},
            {"script load <path>", "Compile/validate and register a WAT/WASM module."},
            {"script unload <name>", "Remove a module from the module registry."},
            {"script reload", "Re-validate modules and request a Play Mode script swap."},
            {"script attach <name|id> <module>", "Attach a module to an entity."},
            {"script detach <name|id>", "Detach the Script component from an entity."},
            {"script validate <path>", "Compile/link/validate a module without running it."},
            {"script info <name>", "Show module ABI, exports, limits, path, and status."},
            {"script run <inline...>", "Inline evaluation is not supported; use load + attach + tick/play."},
            {"room / room info", "Show current room/project details."},
            {"room <name>", "Switch/load a saved room from rooms/<name>.json."},
            {"save [path]", "Save the current room (defaults to current path or rooms/<name>.json)."},
            {"load <path> [--force]", "Load a saved room (asks for confirmation without --force)."},
            {"new [--force]", "Create a new starter project (asks for confirmation without --force)."},
            {"autosave [on|off]", "Inspect or toggle 60-second autosave for saved projects."},
            {"play / stop / restart", "Control Studio Play Mode."},
            {"tick", "Step one active script on_tick in edit mode (debug)."},
            {"time", "Show runtime, frame count, FPS, and Play Mode ticks."},
            {"gravity <x> <y> <z>", "Update gravity on all Space components."},
            {"perf", "Show frame stats, entity count, draw calls, memory, and WASM activity."},
            {"nancheck [name|id]", "Detect NaN/inf Transform values."},
            {"validate", "Sanity-check bounds, gravity, transforms, and script paths."}
        };
        std::string key = lower_copy(trim_copy(topic));
        if (key.empty()) {
            info("Commands (use 'help <command>' for detail; aliases: ls, rm, del, cls, ?):");
            for (const auto& entry : entries) {
                info("  " + entry.first + " - " + entry.second);
            }
            for (const auto& entry : custom_help) {
                info("  " + entry.first + " - " + entry.second);
            }
            return;
        }
        if (key == "ls") key = "entities";
        if (key == "rm" || key == "del") key = "delete";
        if (key == "cls") key = "clear";
        if (key == "?") key = "help";
        auto custom = custom_help.find(key);
        if (custom != custom_help.end()) {
            info(custom->first + " - " + custom->second);
            return;
        }
        for (const auto& entry : entries) {
            std::string first_word = entry.first.substr(0, entry.first.find(' '));
            if (first_word == key || entry.first == key) {
                info(entry.first + " - " + entry.second);
                return;
            }
        }
        warn("No help entry for '" + key + "'. Type 'help' for all commands.");
    }

    void DeveloperConsole::execute(const std::string& raw_line) {
        const std::string trimmed = trim_copy(raw_line);
        if (trimmed.empty()) return;
        std::vector<std::string> tokens = tokenize(trimmed);
        if (tokens.empty()) return;

        bool json = false;
        bool force = false;
        std::vector<std::string> filtered;
        filtered.push_back(tokens[0]);
        for (size_t i = 1; i < tokens.size(); ++i) {
            if (tokens[i] == "--json") {
                json = true;
            } else if (tokens[i] == "--force") {
                force = true;
            } else {
                filtered.push_back(tokens[i]);
            }
        }
        tokens = std::move(filtered);

        for (int guard = 0; guard < 8; ++guard) {
            const std::string key = lower_copy(tokens[0]);
            auto alias_it = aliases.find(key);
            if (alias_it == aliases.end()) break;
            std::vector<std::string> replacement = tokenize(alias_it->second);
            if (replacement.empty()) break;
            replacement.insert(replacement.end(), tokens.begin() + 1, tokens.end());
            tokens = std::move(replacement);
        }

        const std::string cmd = lower_copy(tokens[0]);
        json_mode = json;
        active_command = cmd;

        if (cmd == "confirm") {
            if (pending_command.empty()) {
                warn("Nothing is waiting for confirmation.");
                return;
            }
            const std::string pending = pending_command;
            pending_command.clear();
            execute(pending);
            return;
        }
        if (cmd == "cancel") {
            if (pending_command.empty()) {
                info("No pending command.");
            } else {
                pending_command.clear();
                info("Cancelled pending command.");
            }
            return;
        }

        auto require_edit = [&]() -> bool {
            if (session && session->is_playing) {
                error("Stop Play Mode first with 'stop'.");
                return false;
            }
            return true;
        };
        auto confirm_destructive = [&](const std::string& prompt) -> bool {
            if (force) return true;
            pending_command = trimmed + " --force";
            warn("Confirmation required: " + prompt +
                 ". Type 'confirm' to proceed, 'cancel' to abort, or re-run with --force.");
            return false;
        };

        if (cmd == "help") {
            emit_help(tokens.size() > 1 ? tokens[1] : "");
            return;
        }
        if (cmd == "clear") {
            lines.clear();
            scroll_to_bottom = false;
            return;
        }
        if (cmd == "history") {
            if (history.empty()) {
                info("History is empty.");
            } else {
                for (size_t i = 0; i < history.size(); ++i) {
                    output(std::to_string(i + 1) + ": " + history[i]);
                }
            }
            return;
        }
        if (cmd == "echo") {
            std::string text;
            for (size_t i = 1; i < tokens.size(); ++i) {
                if (i > 1) text += ' ';
                text += tokens[i];
            }
            output(text);
            return;
        }
        if (cmd == "version") {
            info(std::string("Crumblt Studio ") + kStudioVersion);
            return;
        }
        if (cmd == "quit" || cmd == "exit") {
            info("Shutting down Studio...");
            g_running = false;
            return;
        }
        if (cmd == "alias") {
            if (tokens.size() == 1) {
                info("Aliases:");
                std::vector<std::string> keys;
                for (const auto& kv : aliases) keys.push_back(kv.first);
                std::sort(keys.begin(), keys.end());
                for (const auto& k : keys) info("  " + k + " -> " + aliases[k]);
            } else if (tokens.size() == 3) {
                const std::string name = lower_copy(tokens[1]);
                const std::string target = tokens[2];
                if (name == target || custom_commands.count(name) || aliases.count(name)) {
                    warn("Alias '" + name + "' already exists or would recurse.");
                } else {
                    aliases[name] = target;
                    info("Alias added: " + name + " -> " + target);
                }
            } else {
                error("Usage: alias <name> <command>");
            }
            return;
        }

        // --- World / Space Inspection ------------------------------------------
        if (cmd == "space") {
            auto space_view = registry->view<const crumblt::ecs::Space>();
            if (space_view.size() == 0) {
                warn("No Space component in the current room.");
            } else {
                size_t occupants = 0;
                for (auto e : registry->view<const crumblt::ecs::Avatar>()) { (void)e; ++occupants; }
                const std::string persistence = project->current_path.empty()
                    ? "unsaved project" : ("saved to " + project->current_path);
                size_t index = 0;
                for (auto [entity, space] : space_view.each()) {
                    (void)entity;
                    const std::string prefix = space_view.size() > 1
                        ? ("[" + std::to_string(++index) + "] ") : "";
                    info(prefix + "Space: " + space.name + " (" + space.space_id + ")");
                    info("  Gravity: " + fmt_vec(space.gravity));
                    info("  Bounds: min " + fmt_vec(space.bounds_min) + " max " + fmt_vec(space.bounds_max));
                    info("  Max Occupants: " + std::to_string(space.max_occupants) + ", current occupant entities: " + std::to_string(occupants));
                    info("  Tick Rate: 20 Hz server simulation / 60 Hz editor");
                    info("  Persistence: " + persistence + " (room_name=" + project->room_name + ")");
                }
            }
            return;
        }
        if (cmd == "entities" || cmd == "list") {
            auto view = registry->view<const crumblt::ecs::Transform>();
            if (view.size() == 0) {
                output("No entities.");
                return;
            }
            std::vector<entt::entity> entities(view.begin(), view.end());
            std::sort(entities.begin(), entities.end(), [](entt::entity a, entt::entity b) {
                return static_cast<uint32_t>(a) < static_cast<uint32_t>(b);
            });
            for (auto entity : entities) {
                const auto* tf = registry->try_get<crumblt::ecs::Transform>(entity);
                const std::string comps = join_strings(components_of(*registry, entity));
                output("#" + std::to_string(static_cast<uint32_t>(entity)) + " " +
                       entity_display_name(*registry, entity) + " [" + comps + "] @ " +
                       fmt_vec(tf ? tf->position : crumblt::math::Vec3{}));
            }
            return;
        }
        if (cmd == "inspect") {
            if (tokens.size() < 2) { error("Usage: inspect <name|id>"); return; }
            const entt::entity entity = find_entity(tokens[1]);
            if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
            info("Entity #" + std::to_string(static_cast<uint32_t>(entity)) + " " +
                 entity_display_name(*registry, entity));
            info("  Components: " + join_strings(components_of(*registry, entity)));
            if (const auto* n = registry->try_get<crumblt::ecs::Name>(entity)) {
                info("  Name: " + n->value);
            }
            if (const auto* tf = registry->try_get<crumblt::ecs::Transform>(entity)) {
                const auto euler = quat_to_euler_deg(tf->rotation);
                info("  Transform: pos=" + fmt_vec(tf->position) + " euler_deg=" + fmt_vec(euler) +
                     " quat=(" + fmt_float(tf->rotation.x, 4) + ", " + fmt_float(tf->rotation.y, 4) + ", " +
                     fmt_float(tf->rotation.z, 4) + ", " + fmt_float(tf->rotation.w, 4) + ") scale=" +
                     fmt_vec(tf->scale));
            }
            if (const auto* m = registry->try_get<crumblt::ecs::Mesh>(entity)) {
                info("  Mesh: asset=" + m->mesh_asset + " material=" + m->material_id +
                     " tint=" + fmt_vec(m->tint_color) +
                     " visible=" + (m->is_visible ? "true" : "false") +
                     " cast_shadows=" + (m->cast_shadows ? "true" : "false"));
            }
            if (const auto* a = registry->try_get<crumblt::ecs::Avatar>(entity)) {
                info("  Avatar: user_id=" + a->user_id + " username=" + a->username +
                     " peer_id=" + std::to_string(a->peer_id) + " eye_height=" + fmt_float(a->eye_height) +
                     " grounded=" + (a->is_grounded ? "true" : "false"));
            }
            if (const auto* s = registry->try_get<crumblt::ecs::Script>(entity)) {
                std::string source = s->script_source;
                std::string one_line;
                for (char c : source) one_line += (c == '\n' ? ' ' : (c == '\r' ? ' ' : c));
                info("  Script: module=" + s->module_path + " source_bytes=" + std::to_string(source.size()) +
                     " fuel_limit=" + std::to_string(s->fuel_limit) +
                     " active=" + (s->is_active ? "true" : "false") +
                     " tick_interval=" + std::to_string(s->tick_interval));
                if (!source.empty()) info("    source: " + one_line);
            }
            if (const auto* sp = registry->try_get<crumblt::ecs::Space>(entity)) {
                info("  Space: id=" + sp->space_id + " name=" + sp->name + " gravity=" + fmt_vec(sp->gravity) +
                     " bounds_min=" + fmt_vec(sp->bounds_min) + " bounds_max=" + fmt_vec(sp->bounds_max) +
                     " max_occupants=" + std::to_string(sp->max_occupants));
            }
            return;
        }
        if (cmd == "components") {
            if (tokens.size() < 2) { error("Usage: components <name|id>"); return; }
            const entt::entity entity = find_entity(tokens[1]);
            if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
            output("Components: " + join_strings(components_of(*registry, entity)));
            return;
        }

        // --- Selection / Gizmo ------------------------------------------------
        if (cmd == "select") {
            if (tokens.size() < 2) { error("Usage: select <name|id>"); return; }
            const entt::entity entity = find_entity(tokens[1]);
            if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
            *selected_entity = entity;
            if (hovered_entity) *hovered_entity = entt::null;
            info("Selected #" + std::to_string(static_cast<uint32_t>(entity)) + " " +
                 entity_display_name(*registry, entity));
            return;
        }
        if (cmd == "deselect") {
            *selected_entity = entt::null;
            if (hovered_entity) *hovered_entity = entt::null;
            info("Selection cleared.");
            return;
        }
        if (cmd == "selection") {
            if (*selected_entity != entt::null && registry->valid(*selected_entity)) {
                info("Selected: #" + std::to_string(static_cast<uint32_t>(*selected_entity)) + " " +
                     entity_display_name(*registry, *selected_entity));
            } else {
                info("No entity selected.");
            }
            return;
        }
        if (cmd == "focus") {
            if (tokens.size() < 2) { error("Usage: focus <name|id>"); return; }
            const entt::entity entity = find_entity(tokens[1]);
            if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
            const auto* tf = registry->try_get<crumblt::ecs::Transform>(entity);
            if (!tf) { error("Entity has no Transform: " + tokens[1]); return; }
            crumblt::math::Vec3 offset = camera->pos - camera->target;
            if (offset.length() < 0.1f) offset = crumblt::math::Vec3(5.0f, 3.5f, 7.0f);
            camera->target = tf->position;
            camera->pos = tf->position + offset;
            info("Focused camera on " + entity_display_name(*registry, entity) + " at " + fmt_vec(tf->position));
            return;
        }
        if (cmd == "gizmo") {
            if (tokens.size() == 1) {
                const char* op = gizmo->operation == ImGuizmo::TRANSLATE ? "move" :
                    (gizmo->operation == ImGuizmo::ROTATE ? "rotate" : "scale");
                const char* mode = gizmo->mode == ImGuizmo::WORLD ? "world" : "local";
                info(std::string("Gizmo: operation=") + op + " mode=" + mode +
                     " enabled=" + (gizmo->enabled ? "true" : "false") +
                     " snap=" + (gizmo->snap ? "true" : "false"));
                return;
            }
            const std::string arg = lower_copy(tokens[1]);
            if (arg == "move" || arg == "translate") gizmo->operation = ImGuizmo::TRANSLATE;
            else if (arg == "rotate") gizmo->operation = ImGuizmo::ROTATE;
            else if (arg == "scale") gizmo->operation = ImGuizmo::SCALE;
            else if (arg == "world" || arg == "global") gizmo->mode = ImGuizmo::WORLD;
            else if (arg == "local") gizmo->mode = ImGuizmo::LOCAL;
            else if (arg == "on") gizmo->enabled = true;
            else if (arg == "off") gizmo->enabled = false;
            else if (arg == "snap") {
                if (tokens.size() >= 3) {
                    const std::string v = lower_copy(tokens[2]);
                    if (v == "on" || v == "true" || v == "1") gizmo->snap = true;
                    else if (v == "off" || v == "false" || v == "0") gizmo->snap = false;
                    else { error("Usage: gizmo snap on|off"); return; }
                } else {
                    gizmo->snap = !gizmo->snap;
                }
            } else {
                error("Usage: gizmo [move|rotate|scale|world|local|on|off|snap on|off]");
                return;
            }
            const char* op = gizmo->operation == ImGuizmo::TRANSLATE ? "move" :
                (gizmo->operation == ImGuizmo::ROTATE ? "rotate" : "scale");
            const char* mode = gizmo->mode == ImGuizmo::WORLD ? "world" : "local";
            info(std::string("Gizmo set: operation=") + op + " mode=" + mode +
                 " enabled=" + (gizmo->enabled ? "true" : "false") +
                 " snap=" + (gizmo->snap ? "true" : "false"));
            return;
        }

        // --- Mutation / Editing -----------------------------------------------
        if (cmd == "spawn") {
            if (!require_edit()) return;
            if (tokens.size() < 2) { error("Usage: spawn <mesh> [name] [pos]"); return; }
            const std::string mesh_spec = tokens[1];
            const std::string lower_mesh = lower_copy(mesh_spec);
            std::string mesh_path = mesh_spec;
            if (lower_mesh == "cube" || lower_mesh == "box") mesh_path = "models/primitive_cube.obj";
            else if (lower_mesh == "orb" || lower_mesh == "sphere") mesh_path = "models/orb.obj";
            else if (lower_mesh == "pyramid") mesh_path = "models/pyramid.obj";
            else if (lower_mesh == "capsule") mesh_path = "models/capsule.obj";

            std::string requested_name;
            size_t idx = 2;
            crumblt::math::Vec3 position(camera->target.x, 0.5f, camera->target.z);
            if (idx < tokens.size()) {
                crumblt::math::Vec3 parsed;
                size_t consumed = 0;
                const bool first_is_pos = parse_vec3_tokens(tokens, idx, parsed, consumed);
                if (first_is_pos) {
                    position = parsed;
                    idx += consumed;
                } else {
                    requested_name = tokens[idx++];
                    if (idx < tokens.size()) {
                        if (!parse_vec3_tokens(tokens, idx, parsed, consumed)) {
                            error("Invalid position. Use x y z or \"x,y,z\".");
                            return;
                        }
                        position = parsed;
                        idx += consumed;
                    }
                }
            }
            if (idx < tokens.size()) warn("Ignoring extra spawn arguments.");

            entt::entity entity = entt::null;
            if (crumblt::assets::is_model_path(mesh_path)) {
                AssetCache::ModelEntry* entry = assets->get_model(mesh_path);
                if (!entry || !entry->loaded) {
                    error("Model not found or not loadable: " + mesh_path);
                    return;
                }
                entity = place_model_entity(*registry, *assets, mesh_path, position, *project, *selected_entity);
                if (entity != entt::null && !requested_name.empty()) {
                    rename_entity(*registry, entity, requested_name);
                }
            } else {
                std::string base = std::filesystem::path(mesh_path).stem().string();
                if (base.empty()) base = "Entity";
                const std::string name = requested_name.empty()
                    ? unique_entity_name(*registry, base) : sanitize_entity_name(requested_name);
                entity = create_named_entity(*registry, name, position);
                registry->emplace<crumblt::ecs::Mesh>(entity, mesh_path, "materials/default.mat");
                registry->emplace<crumblt::ecs::BoxCollider>(entity);
                *selected_entity = entity;
                project->dirty = true;
                project->status_message = "Spawned " + name;
            }
            if (entity == entt::null) {
                error("Failed to spawn entity.");
                return;
            }
            if (hovered_entity) *hovered_entity = entt::null;
            info("Spawned #" + std::to_string(static_cast<uint32_t>(entity)) + " " +
                 entity_display_name(*registry, entity) + " mesh=" + mesh_path + " at " + fmt_vec(position));
            return;
        }
        if (cmd == "delete") {
            if (!require_edit()) return;
            if (tokens.size() < 2) { error("Usage: delete <name|id> [--force]"); return; }
            const entt::entity entity = find_entity(tokens[1]);
            if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
            const std::string name = entity_display_name(*registry, entity);
            if (!confirm_destructive("delete entity '" + name + "'")) return;
            if (*selected_entity == entity) *selected_entity = entt::null;
            if (hovered_entity && *hovered_entity == entity) *hovered_entity = entt::null;
            delete_entity(*registry, entity);
            project->dirty = true;
            project->status_message = "Deleted " + name;
            info("Deleted #" + std::to_string(static_cast<uint32_t>(entity)) + " " + name);
            return;
        }
        if (cmd == "rename") {
            if (!require_edit()) return;
            if (tokens.size() < 3) { error("Usage: rename <name|id> <new>"); return; }
            const entt::entity entity = find_entity(tokens[1]);
            if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
            std::string new_name;
            for (size_t i = 2; i < tokens.size(); ++i) {
                if (i > 2) new_name += ' ';
                new_name += tokens[i];
            }
            new_name = sanitize_entity_name(new_name);
            if (new_name.empty()) { error("New name is empty."); return; }
            const std::string before = entity_display_name(*registry, entity);
            rename_entity(*registry, entity, new_name);
            project->dirty = true;
            info("Renamed '" + before + "' -> '" + new_name + "'");
            return;
        }
        if (cmd == "move" || cmd == "rotate" || cmd == "scale") {
            if (!require_edit()) return;
            if (tokens.size() < 5) {
                error("Usage: " + cmd + " <name|id> <x> <y> <z>");
                return;
            }
            const entt::entity entity = find_entity(tokens[1]);
            if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
            auto* tf = registry->try_get<crumblt::ecs::Transform>(entity);
            if (!tf) { error("Entity has no Transform."); return; }
            crumblt::math::Vec3 v;
            size_t consumed = 0;
            if (!parse_vec3_tokens(tokens, 2, v, consumed)) {
                error("Invalid vector. Use x y z.");
                return;
            }
            if (cmd == "move") tf->position = v;
            else if (cmd == "rotate") tf->rotation = euler_deg_to_quat(v);
            else tf->scale = v;
            project->dirty = true;
            info("Updated " + entity_display_name(*registry, entity) + " " + cmd + " -> " + fmt_vec(v));
            return;
        }
        if (cmd == "attach") {
            if (!require_edit()) return;
            if (tokens.size() < 3) { error("Usage: attach <name|id> <component>"); return; }
            const entt::entity entity = find_entity(tokens[1]);
            if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
            const std::string comp = lower_copy(tokens[2]);
            bool already = false;
            if (comp == "name") {
                if (registry->try_get<crumblt::ecs::Name>(entity)) already = true;
                else registry->emplace<crumblt::ecs::Name>(entity, entity_display_name(*registry, entity));
            } else if (comp == "transform") {
                if (registry->try_get<crumblt::ecs::Transform>(entity)) already = true;
                else registry->emplace<crumblt::ecs::Transform>(entity, crumblt::math::Vec3(0.0f, 0.5f, 0.0f));
            } else if (comp == "mesh") {
                if (registry->try_get<crumblt::ecs::Mesh>(entity)) already = true;
                else {
                    registry->emplace<crumblt::ecs::Mesh>(entity);
                    if (!registry->try_get<crumblt::ecs::BoxCollider>(entity)) {
                        registry->emplace<crumblt::ecs::BoxCollider>(entity);
                    }
                }
            } else if (comp == "avatar") {
                if (registry->try_get<crumblt::ecs::Avatar>(entity)) already = true;
                else registry->emplace<crumblt::ecs::Avatar>(entity, "user-local", "Creator", 0);
            } else if (comp == "script") {
                if (registry->try_get<crumblt::ecs::Script>(entity)) already = true;
                else registry->emplace<crumblt::ecs::Script>(entity);
            } else if (comp == "space") {
                if (registry->try_get<crumblt::ecs::Space>(entity)) already = true;
                else registry->emplace<crumblt::ecs::Space>(entity);
            } else {
                error("Unknown component '" + tokens[2] + "'. Use Name/Transform/Mesh/Avatar/Script/Space.");
                return;
            }
            if (already) {
                info(entity_display_name(*registry, entity) + " already has " + tokens[2]);
            } else {
                project->dirty = true;
                info("Attached " + tokens[2] + " to " + entity_display_name(*registry, entity));
            }
            return;
        }
        if (cmd == "detach") {
            if (!require_edit()) return;
            if (tokens.size() < 3) { error("Usage: detach <name|id> <component>"); return; }
            const entt::entity entity = find_entity(tokens[1]);
            if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
            const std::string comp = lower_copy(tokens[2]);
            if (comp == "transform") {
                error("Transform is required by the editor hierarchy and cannot be detached.");
                return;
            }
            bool removed = false;
            if (comp == "name") { removed = registry->remove<crumblt::ecs::Name>(entity) > 0; }
            else if (comp == "mesh") {
                removed = registry->remove<crumblt::ecs::Mesh>(entity) > 0;
                registry->remove<crumblt::ecs::BoxCollider>(entity);
            }
            else if (comp == "avatar") { removed = registry->remove<crumblt::ecs::Avatar>(entity) > 0; }
            else if (comp == "script") { removed = registry->remove<crumblt::ecs::Script>(entity) > 0; }
            else if (comp == "space") { removed = registry->remove<crumblt::ecs::Space>(entity) > 0; }
            else {
                error("Unknown component '" + tokens[2] + "'. Use Name/Mesh/Avatar/Script/Space.");
                return;
            }
            if (!removed) {
                warn(entity_display_name(*registry, entity) + " has no " + tokens[2] + " component.");
            } else {
                project->dirty = true;
                info("Detached " + tokens[2] + " from " + entity_display_name(*registry, entity));
            }
            return;
        }


        // --- Scripting / WASM --------------------------------------------------
        if (cmd == "script") {
            cmd_script(tokens, force, trimmed);
            return;
        }
        if (cmd == "tick") {
            cmd_tick(tokens);
            return;
        }

        // --- Room / Persistence -------------------------------------------------
        if (cmd == "room") {
            if (tokens.size() > 1 && lower_copy(tokens[1]) != "info") {
                if (!require_edit()) return;
                std::string raw;
                for (size_t i = 1; i < tokens.size(); ++i) {
                    if (i > 1) raw += ' ';
                    raw += tokens[i];
                }
                std::error_code ec;
                std::string resolved;
                std::filesystem::path candidates[4] = {
                    std::filesystem::path(raw),
                    std::filesystem::path(kRoomsDirectory) / raw,
                    std::filesystem::path(kRoomsDirectory) / (raw + ".json"),
                    std::filesystem::path(raw + ".json")
                };
                for (const auto& candidate : candidates) {
                    if (std::filesystem::exists(candidate, ec) && std::filesystem::is_regular_file(candidate, ec)) {
                        resolved = candidate.generic_string();
                        break;
                    }
                }
                if (resolved.empty()) {
                    error("Room not found: " + raw);
                } else if (confirm_destructive("load room '" + resolved + "' and replace the current scene")) {
                    std::string err;
                    if (load_project_from_file(*project, *registry, *selected_entity, resolved, err)) {
                        *selected_entity = entt::null;
                        if (hovered_entity) *hovered_entity = entt::null;
                        info("Loaded room " + resolved);
                    } else {
                        error(err);
                    }
                }
                return;
            }
            info("Project: " + project->project_name + " (" + project->room_name + ")");
            info("Path: " + (project->current_path.empty() ? std::string("<unsaved>") : project->current_path));
            info("Dirty: " + std::string(project->dirty ? "true" : "false"));
            info("Entities: " + std::to_string(registry->storage<crumblt::ecs::Transform>().size()));
            info("Autosave: " + std::string(autosave_enabled ? "on" : "off") + " (60s interval for saved projects)");
            const std::vector<std::string> files = list_project_files();
            info("Saved rooms (" + std::to_string(files.size()) + "):");
            for (const auto& file : files) info("  " + file);
            return;
        }
        if (cmd == "save") {
            if (!require_edit()) return;
            std::string path;
            if (tokens.size() > 1) {
                for (size_t i = 1; i < tokens.size(); ++i) {
                    if (i > 1) path += ' ';
                    path += tokens[i];
                }
            }
            if (path.empty()) {
                if (!project->current_path.empty()) {
                    path = project->current_path;
                } else {
                    std::string stem = sanitize_file_stem(project->project_name);
                    if (stem.empty() || stem == "Untitled Project") stem = "my_room";
                    path = std::string(kRoomsDirectory) + "/" + stem + ".json";
                }
            } else if (std::filesystem::path(path).extension().empty()) {
                path += ".json";
            }
            if (!is_safe_subpath(kRoomsDirectory, path, { ".json" })) {
                error("Save blocked: room files must stay inside rooms/ and end with .json.");
                return;
            }
            std::string err;
            if (save_project_to_file(*project, *registry, path, err)) {
                info("Saved " + path);
            } else {
                error(err);
            }
            return;
        }
        if (cmd == "load") {
            if (!require_edit()) return;
            if (tokens.size() < 2) { error("Usage: load <path> [--force]"); return; }
            std::string raw;
            for (size_t i = 1; i < tokens.size(); ++i) {
                if (i > 1) raw += ' ';
                raw += tokens[i];
            }
            std::string resolved = raw;
            std::error_code ec;
            if (!std::filesystem::exists(resolved, ec)) {
                std::filesystem::path candidate = std::filesystem::path(kRoomsDirectory) / raw;
                if (std::filesystem::exists(candidate, ec)) resolved = candidate.generic_string();
                else if (std::filesystem::exists(candidate.string() + ".json", ec)) resolved = candidate.string() + ".json";
            }
            if (!confirm_destructive("load '" + resolved + "' and replace the current scene")) return;
            std::string err;
            if (load_project_from_file(*project, *registry, *selected_entity, resolved, err)) {
                *selected_entity = entt::null;
                if (hovered_entity) *hovered_entity = entt::null;
                info("Loaded " + resolved);
            } else {
                error(err);
            }
            return;
        }
        if (cmd == "new") {
            if (!require_edit()) return;
            if (!confirm_destructive("create a new starter project and discard the current scene")) return;
            create_new_project(*project, *registry, *selected_entity);
            *selected_entity = entt::null;
            if (hovered_entity) *hovered_entity = entt::null;
            info("New project created (starter room template).");
            return;
        }
        if (cmd == "autosave") {
            if (tokens.size() == 1) {
                info(std::string("Autosave is ") + (autosave_enabled ? "on" : "off") +
                     " (60s interval for saved projects).");
                return;
            }
            const std::string value = lower_copy(tokens[1]);
            if (value == "on" || value == "true" || value == "1") {
                autosave_enabled = true;
                autosave_timer = 0.0;
                info("Autosave enabled (60s interval for saved projects).");
            } else if (value == "off" || value == "false" || value == "0") {
                autosave_enabled = false;
                autosave_timer = 0.0;
                info("Autosave disabled.");
            } else {
                error("Usage: autosave [on|off]");
            }
            return;
        }

        // --- Play / Server Controls --------------------------------------------
        if (cmd == "play") {
            if (session->is_playing) {
                warn("Play Mode is already active.");
                return;
            }
            start_play_mode(*session, *registry, script_capabilities);
            if (session->is_playing) {
                std::string script_desc = "none";
                if (session->script_specs.size() == 1) {
                    const auto& spec = session->script_specs[0];
                    script_desc = spec.inline_script ? "inline script_source"
                        : (spec.autoloaded ? spec.resolved_path : spec.source_path);
                } else if (session->script_specs.size() > 1) {
                    script_desc = std::to_string(session->script_specs.size()) + " scripts (";
                    for (size_t i = 0; i < session->script_specs.size(); ++i) {
                        if (i > 0) script_desc += ", ";
                        const auto& spec = session->script_specs[i];
                        script_desc += spec.inline_script ? "inline script_source"
                            : (spec.autoloaded ? spec.resolved_path : spec.source_path);
                    }
                    script_desc += ")";
                }
                info("Play Mode started on port " + std::to_string(session->port) +
                     " (WASM script: " + script_desc + ").");
            } else {
                error("Play Mode failed to start.");
            }
            return;
        }
        if (cmd == "stop") {
            if (!session->is_playing && !session->server_thread.joinable() && !session->client_host) {
                warn("Play Mode is not active.");
                return;
            }
            stop_play_mode(*session, registry);
            if (*selected_entity != entt::null && !registry->valid(*selected_entity)) {
                *selected_entity = entt::null;
            }
            if (hovered_entity) *hovered_entity = entt::null;
            info("Play Mode stopped; edit scene restored.");
            return;
        }
        if (cmd == "restart") {
            if (session->is_playing) stop_play_mode(*session, registry);
            start_play_mode(*session, *registry, script_capabilities);
            if (session->is_playing) info("Play Mode restarted on port " + std::to_string(session->port) + ".");
            else error("Play Mode restart failed.");
            return;
        }
        if (cmd == "time") {
            const double uptime = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - start_time).count();
            info("Uptime: " + fmt_float(static_cast<float>(uptime), 1) + " s");
            info("Frames: " + std::to_string(frame_count) + ", FPS: " + fmt_float(fps, 1) +
                 ", frame_ms: " + fmt_float(frame_ms, 2));
            info(std::string("Play Mode: ") + (session->is_playing ? "active" : "inactive") +
                 ", server_tick=" + std::to_string(session->server_tick.load()) +
                 ", script_ticks=" + std::to_string(session->script_ticks.load()) +
                 ", script_errors=" + std::to_string(session->script_errors.load()));
            return;
        }
        if (cmd == "gravity") {
            if (!require_edit()) return;
            if (tokens.size() < 5) { error("Usage: gravity <x> <y> <z>"); return; }
            crumblt::math::Vec3 g;
            size_t consumed = 0;
            if (!parse_vec3_tokens(tokens, 2, g, consumed) || !is_finite_vec(g)) {
                error("Invalid gravity vector. Use x y z.");
                return;
            }
            size_t updated = 0;
            for (auto [entity, space] : registry->view<crumblt::ecs::Space>().each()) {
                (void)entity;
                space.gravity = g;
                ++updated;
            }
            if (updated == 0) {
                warn("No Space components found to update.");
            } else {
                project->dirty = true;
                info("Updated gravity to " + fmt_vec(g) + " on " + std::to_string(updated) + " Space component(s).");
            }
            return;
        }
        if (cmd == "perf") {
            size_t memory_bytes = 0;
#ifdef _WIN32
            PROCESS_MEMORY_COUNTERS pmc{};
            if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
                memory_bytes = static_cast<size_t>(pmc.WorkingSetSize);
            }
#endif
            info("Perf: fps=" + fmt_float(fps, 1) + " frame_ms=" + fmt_float(frame_ms, 2) +
                 " frames=" + std::to_string(frame_count) +
                 " draw_calls=" + std::to_string(draw_calls) +
                 " entities=" + std::to_string(registry->storage<crumblt::ecs::Transform>().size()));
            info("  memory_mb=" + fmt_float(static_cast<float>(memory_bytes) / (1024.0f * 1024.0f), 2) +
                 " script_modules=" + std::to_string(script_modules.size()) +
                 " wasm_fuel_limit=" + std::to_string(session->script_fuel_limit) +
                 " wasm_ticks=" + std::to_string(session->script_ticks.load()) +
                 " wasm_errors=" + std::to_string(session->script_errors.load()) +
                 " playing=" + (session->is_playing ? "true" : "false"));
            return;
        }

        // --- Validation ----------------------------------------------------------
        if (cmd == "validate") {
            cmd_validate();
            return;
        }
        if (cmd == "nancheck") {
            cmd_nancheck(tokens);
            return;
        }

        auto custom = custom_commands.find(cmd);
        if (custom != custom_commands.end()) {
            custom->second(*this, tokens);
            return;
        }
        error("Unknown command '" + tokens[0] + "'. Type 'help' for commands.");
    }

    void DeveloperConsole::cmd_script(const std::vector<std::string>& args, bool force, const std::string& raw_line) {
        (void)force;
        (void)raw_line;
        if (args.size() < 2) {
            error("Usage: script <list|load|unload|reload|attach|detach|validate|info|run> ...");
            return;
        }
        const std::string sub = lower_copy(args[1]);
        auto find_module = [&](const std::string& key) -> ScriptModuleInfo* {
            const std::string lower_key = lower_copy(key);
            for (auto& kv : script_modules) {
                if (lower_copy(kv.first) == lower_key ||
                    lower_copy(kv.second.name) == lower_key ||
                    kv.second.source_path == key || kv.second.path == key ||
                    lower_copy(kv.second.source_path) == lower_key ||
                    lower_copy(kv.second.path) == lower_key) {
                    return &kv.second;
                }
            }
            return nullptr;
        };
        auto join_from = [&](size_t start) {
            std::string out;
            for (size_t i = start; i < args.size(); ++i) {
                if (i > start) out += ' ';
                out += args[i];
            }
            return out;
        };

        if (sub == "list") {
            if (script_modules.empty()) {
                info("No validated/loaded script modules.");
            } else {
                std::vector<std::string> keys;
                for (const auto& kv : script_modules) keys.push_back(kv.first);
                std::sort(keys.begin(), keys.end());
                for (const auto& key : keys) {
                    const auto& info = script_modules.at(key);
                    output("module " + info.name + " path=" + info.path +
                           " status=" + (info.validate_ok ? (info.loaded ? "loaded" : "validated") : "invalid") +
                           " exports=[" + join_strings(info.exports) + "]" +
                           (info.error.empty() ? "" : (" error=" + info.error)));
                }
            }
            size_t attached = 0;
            for (auto [entity, script] : registry->view<const crumblt::ecs::Script>().each()) {
                ++attached;
                output("entity #" + std::to_string(static_cast<uint32_t>(entity)) + " " +
                       entity_display_name(*registry, entity) +
                       " script=" + (script.module_path.empty() ? std::string("<inline>") : script.module_path) +
                       " active=" + (script.is_active ? "true" : "false") +
                       " tick_interval=" + std::to_string(script.tick_interval) +
                       " source_bytes=" + std::to_string(script.script_source.size()));
            }
            if (attached == 0) info("No entity Script components attached.");
            const auto autoload_files = list_autoload_script_files();
            for (const auto& path : autoload_files) {
                output("autoload " + path + " status=scripts-folder");
            }
            if (!autoload_files.empty()) {
                info("Autoload scripts/ folder: " + std::to_string(autoload_files.size()) +
                     " module(s) will load automatically at Play Mode startup.");
            }
            return;
        }
        if (sub == "load" || sub == "validate") {
            if (args.size() < 3) { error("Usage: script " + sub + " <path>"); return; }
            const std::string path = join_from(2);
            ScriptModuleInfo mod_info;
            const bool ok = validate_script_file(path, mod_info, sub == "load");
            if (!ok) {
                error("Script validation failed for " + path + ": " + mod_info.error);
                return;
            }
            script_modules[mod_info.name] = mod_info;
            if (sub == "load") {
                info("Loaded module " + mod_info.name + " (" + mod_info.path + ") exports=[" +
                     join_strings(mod_info.exports) + "] fuel_limit=" + std::to_string(mod_info.fuel_limit));
            } else {
                info("Validated module " + mod_info.name + " (" + mod_info.path + ") exports=[" +
                     join_strings(mod_info.exports) + "] (not run)");
            }
            return;
        }
        if (sub == "unload") {
            if (args.size() < 3) { error("Usage: script unload <name>"); return; }
            ScriptModuleInfo* mod = find_module(args[2]);
            if (!mod) { error("Module not found: " + args[2]); return; }
            const std::string name = mod->name;
            const std::string mod_path = mod->source_path;
            size_t attached = 0;
            for (auto [entity, script] : registry->view<const crumblt::ecs::Script>().each()) {
                (void)entity;
                if (script.module_path == mod_path || script.module_path == mod->path) ++attached;
            }
            if (attached > 0) warn("Module is still attached to " + std::to_string(attached) + " entity(s).");
            script_modules.erase(name);
            info("Unloaded module " + name + ".");
            return;
        }
        if (sub == "reload") {
            if (script_modules.empty()) {
                for (auto [entity, script] : registry->view<const crumblt::ecs::Script>().each()) {
                    (void)entity;
                    if (script.module_path.empty()) continue;
                    ScriptModuleInfo info;
                    if (validate_script_file(script.module_path, info, true)) {
                        script_modules[info.name] = info;
                    }
                }
            }
            if (script_modules.empty()) {
                warn("No file-backed script modules to reload.");
            } else {
                std::vector<std::string> keys;
                for (const auto& kv : script_modules) keys.push_back(kv.first);
                for (const auto& key : keys) {
                    ScriptModuleInfo old = script_modules[key];
                    ScriptModuleInfo fresh;
                    if (validate_script_file(old.source_path, fresh, old.loaded)) {
                        script_modules[key] = fresh;
                        info("Reloaded module " + fresh.name + " exports=[" + join_strings(fresh.exports) + "]");
                    } else {
                        fresh.source_path = old.source_path;
                        fresh.path = old.path;
                        fresh.name = old.name;
                        fresh.loaded = false;
                        script_modules[key] = fresh;
                        error("Reload failed for " + old.source_path + ": " + fresh.error);
                    }
                }
            }
            if (session && session->is_playing) {
                queue_play_script_reload(*session, *registry);
                info("Play Mode script reload requested.");
            }
            return;
        }
        if (sub == "attach") {
            if (args.size() < 4) { error("Usage: script attach <name|id> <module>"); return; }
            if (session && session->is_playing) { error("Stop Play Mode first with 'stop'."); return; }
            const entt::entity entity = find_entity(args[2]);
            if (entity == entt::null) { error("Entity not found: " + args[2]); return; }
            const std::string module_arg = join_from(3);
            ScriptModuleInfo* mod = find_module(module_arg);
            if (!mod) {
                std::error_code ec;
                if (std::filesystem::exists(resolve_script_path_studio(module_arg), ec)) {
                    ScriptModuleInfo mod_info;
                    if (validate_script_file(module_arg, mod_info, true)) {
                        script_modules[mod_info.name] = mod_info;
                        mod = &script_modules[mod_info.name];
                    } else {
                        error("Module validation failed: " + mod_info.error);
                        return;
                    }
                } else {
                    error("Module not found: " + module_arg + ". Use script load <path> first.");
                    return;
                }
            }
            auto* script = registry->try_get<crumblt::ecs::Script>(entity);
            if (!script) script = &registry->emplace<crumblt::ecs::Script>(entity);
            script->module_path = mod->source_path;
            script->script_source.clear();
            script->is_active = true;
            script->tick_interval = std::max<uint32_t>(1u, script->tick_interval);
            if (script->fuel_limit < 10000) script->fuel_limit = 10000;
            project->dirty = true;
            info("Attached module " + mod->name + " to #" + std::to_string(static_cast<uint32_t>(entity)) +
                 " " + entity_display_name(*registry, entity));
            return;
        }
        if (sub == "detach") {
            if (args.size() < 3) { error("Usage: script detach <name|id>"); return; }
            if (session && session->is_playing) { error("Stop Play Mode first with 'stop'."); return; }
            const entt::entity entity = find_entity(args[2]);
            if (entity == entt::null) { error("Entity not found: " + args[2]); return; }
            if (!registry->try_get<crumblt::ecs::Script>(entity)) {
                warn(entity_display_name(*registry, entity) + " has no Script component.");
                return;
            }
            registry->remove<crumblt::ecs::Script>(entity);
            project->dirty = true;
            info("Detached Script from " + entity_display_name(*registry, entity));
            return;
        }
        if (sub == "info") {
            if (args.size() < 3) { error("Usage: script info <name>"); return; }
            ScriptModuleInfo* mod = find_module(args[2]);
            if (!mod) {
                error("Module not registered: " + args[2] + ". Try script validate <path>.");
                return;
            }
            info("Module: " + mod->name);
            info("  Path: " + mod->path + " (requested: " + mod->source_path + ")");
            info("  Status: " + std::string(mod->validate_ok ? (mod->loaded ? "loaded" : "validated") : "invalid"));
            info("  ABI: Crumblt WASM host ABI v1");
            info("  Entry points/exports: [" + join_strings(mod->exports) + "]");
            info("  Lifecycle: init=" + std::string(mod->has_init ? "yes" : "no") +
                 " on_tick=" + std::string(mod->has_on_tick ? "yes" : "no") +
                 " on_user_enter=" + std::string(mod->has_on_user_enter ? "yes" : "no") +
                 " on_user_leave=" + std::string(mod->has_on_user_leave ? "yes" : "no"));
            info("  Limits: fuel_limit=" + std::to_string(mod->fuel_limit) +
                 " memory_limit=" + std::to_string(mod->memory_limit) + " bytes" +
                 " module_bytes=" + std::to_string(mod->byte_size));
            info("  Capabilities: [" + join_strings(std::vector<std::string>(
                 script_capabilities.begin(), script_capabilities.end())) + "]");
            if (!mod->error.empty()) info("  Error: " + mod->error);
            return;
        }
        if (sub == "run") {
            warn("Inline script evaluation is not supported. Use script load + script attach + tick/play for WAT/WASM modules.");
            return;
        }
        error("Unknown script subcommand '" + args[1] + "'. Use list/load/unload/reload/attach/detach/validate/info/run.");
    }

    void DeveloperConsole::cmd_tick(const std::vector<std::string>& args) {
        (void)args;
        if (session->is_playing) {
            error("Stop Play Mode before single-stepping ('tick').");
            return;
        }
        entt::entity chosen_entity = entt::null;
        std::string module_path;
        std::string inline_source;
        uint64_t fuel = 10000;
        for (auto [entity, script] : registry->view<const crumblt::ecs::Script>().each()) {
            if (!script.is_active) continue;
            if (script.script_source.empty() && script.module_path.empty()) continue;
            chosen_entity = entity;
            module_path = script.module_path;
            inline_source = script.script_source;
            fuel = std::max<uint64_t>(10000ULL, script.fuel_limit);
            break;
        }
        if (chosen_entity == entt::null) {
            error("No active Script component with a module_path or inline script_source.");
            return;
        }
        std::unordered_map<uint32_t, entt::entity> id_map;
        uint32_t next_ugc_id = 500;
        for (auto entity : registry->view<const crumblt::ecs::Transform>()) {
            const uint32_t id = static_cast<uint32_t>(entity);
            id_map[id] = entity;
            if (id >= next_ugc_id) next_ugc_id = id + 1;
        }
        std::vector<uint32_t> online_users;
        crumblt::wasm::WasmSandbox sandbox;
        if (!sandbox.init(nullptr, fuel, 16 * 1024 * 1024, registry, &id_map,
                          &next_ugc_id, &script_capabilities, &online_users,
                          "console:" + std::to_string(static_cast<uint32_t>(chosen_entity)),
                          1, false, static_cast<uint32_t>(chosen_entity), 256)) {
            error("Tick failed: sandbox init error: " + sandbox.last_error);
            sandbox.cleanup();
            return;
        }
        bool loaded = false;
        if (!inline_source.empty()) {
            loaded = sandbox.load_wat(inline_source, "StudioConsoleTick");
        } else {
            loaded = sandbox.load_file(resolve_script_path_studio(module_path), "StudioConsoleTick");
        }
        if (!loaded) {
            error("Tick failed: script load error: " + sandbox.last_error);
            sandbox.cleanup();
            return;
        }
        if (!sandbox.has_on_tick) {
            error("Tick failed: module has no on_tick export.");
            sandbox.cleanup();
            return;
        }
        if (!sandbox.execute_on_tick(fuel)) {
            error("Tick failed: " + sandbox.last_error);
            sandbox.cleanup();
            return;
        }
        sandbox.cleanup();
        project->dirty = true;
        info("Stepped one script tick: " + entity_display_name(*registry, chosen_entity) +
             " on_tick=ok (fuel_limit=" + std::to_string(fuel) + ")");
    }

    void DeveloperConsole::cmd_validate() {
        std::vector<std::string> issues;
        size_t entities = 0;
        auto push_issue = [&](const std::string& entity_name, const std::string& message) {
            issues.push_back(entity_name + ": " + message);
        };
        for (auto [entity, tf] : registry->view<const crumblt::ecs::Transform>().each()) {
            ++entities;
            const std::string name = entity_display_name(*registry, entity);
            if (!is_finite_vec(tf.position) || !is_finite_quat(tf.rotation) || !is_finite_vec(tf.scale)) {
                push_issue(name, "non-finite Transform value");
            }
            const auto* space = registry->try_get<crumblt::ecs::Space>(entity);
            if (space) {
                if (!is_finite_vec(space->gravity)) push_issue(name, "non-finite Space gravity");
                if (!is_finite_vec(space->bounds_min) || !is_finite_vec(space->bounds_max)) {
                    push_issue(name, "non-finite Space bounds");
                } else if (space->bounds_min.x > space->bounds_max.x ||
                           space->bounds_min.y > space->bounds_max.y ||
                           space->bounds_min.z > space->bounds_max.z) {
                    push_issue(name, "Space bounds_min exceeds bounds_max");
                }
                if (space->max_occupants == 0) push_issue(name, "Space max_occupants is 0");
            }
            const auto* script = registry->try_get<crumblt::ecs::Script>(entity);
            if (script) {
                if (script->module_path.empty() && script->script_source.empty()) {
                    push_issue(name, "Script has neither module_path nor script_source");
                } else if (!script->module_path.empty()) {
                    std::error_code ec;
                    if (!std::filesystem::exists(resolve_script_path_studio(script->module_path), ec)) {
                        push_issue(name, "Script module_path not found: " + script->module_path);
                    }
                }
            }
        }
        if (issues.empty()) {
            info("Validation passed: " + std::to_string(entities) + " entities checked (spaces, gravity, transforms, scripts).");
        } else {
            for (const auto& issue : issues) error("Validate: " + issue);
            error("Validation found " + std::to_string(issues.size()) + " issue(s) across " +
                  std::to_string(entities) + " entities.");
        }
    }

    void DeveloperConsole::cmd_nancheck(const std::vector<std::string>& args) {
        std::vector<entt::entity> entities;
        if (args.size() > 1) {
            const entt::entity entity = find_entity(args[1]);
            if (entity == entt::null) {
                error("Entity not found: " + args[1]);
                return;
            }
            entities.push_back(entity);
        } else {
            for (auto entity : registry->view<const crumblt::ecs::Transform>()) {
                entities.push_back(entity);
            }
        }
        size_t issues = 0;
        for (auto entity : entities) {
            const auto* tf = registry->try_get<crumblt::ecs::Transform>(entity);
            if (!tf) continue;
            std::vector<std::string> bad;
            if (!is_finite_vec(tf->position)) bad.push_back("position");
            if (!is_finite_quat(tf->rotation)) bad.push_back("rotation");
            if (!is_finite_vec(tf->scale)) bad.push_back("scale");
            if (!bad.empty()) {
                ++issues;
                error("nancheck: " + entity_display_name(*registry, entity) + " has non-finite " +
                      join_strings(bad));
            }
        }
        if (issues == 0) {
            info("nancheck clean: " + std::to_string(entities.size()) + " entity(s) have finite Transform values.");
        } else {
            error("nancheck found " + std::to_string(issues) + " entity(s) with NaN/inf Transform values.");
        }
    }


    std::string DeveloperConsole::complete(const std::string& line) const {
        const size_t last_space = line.find_last_of(" \t");
        const size_t token_start = (last_space == std::string::npos) ? 0 : last_space + 1;
        const std::string prefix = line.substr(token_start);
        const std::string before = line.substr(0, token_start);
        const std::string lower_prefix = lower_copy(prefix);

        struct Candidate { std::string match; std::string insert; };
        std::vector<Candidate> candidates;
        auto add_candidate = [&](const std::string& value) {
            if (value.empty()) return;
            if (lower_copy(value).rfind(lower_prefix, 0) != 0) return;
            for (const auto& existing : candidates) {
                if (existing.insert == value) return;
            }
            candidates.push_back({value, value});
        };
        auto add_entity_candidates = [&]() {
            std::vector<entt::entity> entities;
            for (auto entity : registry->view<const crumblt::ecs::Transform>()) entities.push_back(entity);
            std::sort(entities.begin(), entities.end(), [](entt::entity a, entt::entity b) {
                return static_cast<uint32_t>(a) < static_cast<uint32_t>(b);
            });
            for (auto entity : entities) {
                const std::string id = std::to_string(static_cast<uint32_t>(entity));
                add_candidate(id);
                const std::string name = entity_display_name(*registry, entity);
                const std::string quoted = "\"" + name + "\"";
                const std::string match = (!prefix.empty() && prefix[0] == '"') ? quoted : name;
                if (lower_copy(match).rfind(lower_prefix, 0) == 0) {
                    const std::string insert = (name.find(' ') != std::string::npos) ? quoted : name;
                    bool exists = false;
                    for (const auto& c : candidates) if (c.insert == insert) exists = true;
                    if (!exists) candidates.push_back({match, insert});
                }
            }
        };
        auto add_script_candidates = [&]() {
            for (const auto& kv : script_modules) {
                add_candidate(kv.second.name);
                add_candidate(kv.second.source_path);
                add_candidate(kv.second.path);
            }
            std::error_code ec;
            const std::filesystem::path scripts_dir = resolve_relative_file("scripts");
            if (std::filesystem::is_directory(scripts_dir, ec)) {
                const std::string prefix_path = scripts_dir == std::filesystem::path("scripts")
                    ? "scripts/" : (scripts_dir.generic_string() + "/");
                for (const auto& entry : std::filesystem::directory_iterator(scripts_dir, ec)) {
                    if (!entry.is_regular_file(ec)) continue;
                    const std::string ext = lower_copy(entry.path().extension().string());
                    if (ext != ".wat" && ext != ".wasm" && ext != ".wast") continue;
                    add_candidate(prefix_path + entry.path().filename().string());
                    add_candidate(entry.path().filename().string());
                }
            }
        };

        if (token_start == 0) {
            static const std::vector<std::string> commands = {
                "help", "clear", "history", "echo", "version", "quit", "alias",
                "space", "entities", "inspect", "components",
                "spawn", "delete", "rename", "move", "rotate", "scale", "attach", "detach",
                "select", "deselect", "selection", "focus", "gizmo",
                "script", "tick", "room", "save", "load", "new", "autosave",
                "play", "stop", "restart", "time", "gravity", "perf",
                "validate", "nancheck", "confirm", "cancel"
            };
            for (const auto& c : commands) add_candidate(c);
            for (const auto& kv : aliases) add_candidate(kv.first);
            for (const auto& kv : custom_commands) add_candidate(kv.first);
        } else {
            const std::vector<std::string> tokens_before = tokenize(before);
            std::string first = tokens_before.empty() ? std::string() : lower_copy(tokens_before[0]);
            auto alias_it = aliases.find(first);
            if (alias_it != aliases.end()) first = lower_copy(alias_it->second);
            if (first == "script") {
                if (tokens_before.size() == 1) {
                    for (const char* sub : {"list", "load", "unload", "reload", "attach", "detach",
                                            "validate", "info", "run"}) {
                        add_candidate(sub);
                    }
                } else if (tokens_before.size() >= 2) {
                    const std::string sub = lower_copy(tokens_before[1]);
                    if (sub == "attach") {
                        if (tokens_before.size() == 2) add_entity_candidates();
                        else add_script_candidates();
                    } else if (sub == "detach") {
                        add_entity_candidates();
                    } else {
                        add_script_candidates();
                    }
                }
            } else if (first == "select" || first == "delete" || first == "rename" ||
                       first == "move" || first == "rotate" || first == "scale" ||
                       first == "attach" || first == "detach" || first == "focus" ||
                       first == "inspect" || first == "components" || first == "nancheck") {
                add_entity_candidates();
                if ((first == "attach" || first == "detach") && tokens_before.size() >= 2) {
                    for (const char* comp : {"Name", "Transform", "Mesh", "Avatar", "Script", "Space"}) {
                        add_candidate(comp);
                    }
                }
            } else if (first == "gizmo") {
                for (const char* arg : {"move", "rotate", "scale", "world", "local", "on", "off", "snap"}) {
                    add_candidate(arg);
                }
            } else if (first == "autosave") {
                add_candidate("on");
                add_candidate("off");
            } else if (first == "save" || first == "load" || first == "room") {
                std::error_code ec;
                if (std::filesystem::is_directory(kRoomsDirectory, ec)) {
                    for (const auto& entry : std::filesystem::directory_iterator(kRoomsDirectory, ec)) {
                        if (!entry.is_regular_file(ec) || entry.path().extension() != ".json") continue;
                        add_candidate(entry.path().stem().string());
                        add_candidate(entry.path().generic_string());
                    }
                }
            }
        }

        if (candidates.empty()) return {};
        if (candidates.size() == 1) {
            const std::string insert = candidates[0].insert;
            // Add closing quote if we completed inside an unterminated quote.
            std::string completed = insert;
            if (!prefix.empty() && prefix[0] == '"' && (completed.empty() || completed.back() != '"')) {
                completed += '"';
            }
            return before + completed + " ";
        }
        std::string lcp = candidates[0].insert;
        for (size_t i = 1; i < candidates.size(); ++i) {
            const std::string& s = candidates[i].insert;
            size_t n = 0;
            while (n < lcp.size() && n < s.size() &&
                   std::tolower(static_cast<unsigned char>(lcp[n])) ==
                   std::tolower(static_cast<unsigned char>(s[n]))) {
                ++n;
            }
            lcp.resize(n);
            if (lcp.empty()) break;
        }
        if (lcp.size() > prefix.size()) {
            return before + lcp;
        }
        return {};
    }

    int DeveloperConsole::input_callback(ImGuiInputTextCallbackData* data) {
        auto* self = static_cast<DeveloperConsole*>(data->UserData);
        if (!self) return 0;
        if (data->EventFlag == ImGuiInputTextFlags_CallbackHistory) {
            if (self->history.empty()) return 0;
            if (data->EventKey == ImGuiKey_UpArrow) {
                if (self->history_pos < 0) self->history_pos = static_cast<int>(self->history.size()) - 1;
                else if (self->history_pos > 0) --self->history_pos;
            } else if (data->EventKey == ImGuiKey_DownArrow) {
                if (self->history_pos >= 0) {
                    ++self->history_pos;
                    if (self->history_pos >= static_cast<int>(self->history.size())) self->history_pos = -1;
                }
            } else {
                return 0;
            }
            const char* text = (self->history_pos >= 0)
                ? self->history[self->history_pos].c_str() : "";
            data->DeleteChars(0, data->BufTextLen);
            data->InsertChars(0, text);
        } else if (data->EventFlag == ImGuiInputTextFlags_CallbackCompletion) {
            const std::string line(data->Buf, static_cast<size_t>(data->BufTextLen));
            const std::string completed = self->complete(line);
            if (!completed.empty() && completed != line) {
                data->DeleteChars(0, data->BufTextLen);
                data->InsertChars(0, completed.c_str());
            }
        }
        return 0;
    }

    void DeveloperConsole::render() {
        if (!open) return;
        ImGui::SetNextWindowBgAlpha(0.97f);
        if (!ImGui::Begin("Developer Console", &open, ImGuiWindowFlags_NoCollapse)) {
            ImGui::End();
            return;
        }

        if (ImGui::SmallButton("Clear")) execute("clear");
        ImGui::SameLine();
        if (ImGui::SmallButton("Help")) execute("help");
        ImGui::SameLine();
        ImGui::TextDisabled("| ~ toggles console | Up/Down history | Tab completes");
        if (!pending_command.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.25f, 1.0f),
                               "Pending confirmation: %s (type 'confirm', 'cancel', or use --force)",
                               pending_command.c_str());
        }

        const float footer_height = ImGui::GetFrameHeightWithSpacing() + 4.0f;
        if (ImGui::BeginChild("##ConsoleOutput", ImVec2(0.0f, -footer_height), true,
                              ImGuiWindowFlags_HorizontalScrollbar)) {
            for (const auto& line : lines) {
                ImVec4 color(0.86f, 0.89f, 0.94f, 1.0f);
                const char* tag = "[info] ";
                switch (line.level) {
                    case ConsoleLevel::Info: color = ImVec4(0.72f, 0.80f, 0.92f, 1.0f); tag = "[info] "; break;
                    case ConsoleLevel::Output: color = ImVec4(0.94f, 0.95f, 0.97f, 1.0f); tag = "[out]  "; break;
                    case ConsoleLevel::Warn: color = ImVec4(1.0f, 0.80f, 0.30f, 1.0f); tag = "[warn] "; break;
                    case ConsoleLevel::Error: color = ImVec4(1.0f, 0.42f, 0.42f, 1.0f); tag = "[error]"; break;
                }
                ImGui::PushStyleColor(ImGuiCol_Text, color);
                ImGui::TextUnformatted((std::string(tag) + " " + line.text).c_str());
                ImGui::PopStyleColor();
            }
            if (scroll_to_bottom) {
                ImGui::SetScrollHereY(1.0f);
                scroll_to_bottom = false;
            }
        }
        ImGui::EndChild();

        if (focus_requested) {
            ImGui::SetKeyboardFocusHere();
            focus_requested = false;
        }
        ImGui::SetNextItemWidth(-1.0f);
        const ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue |
            ImGuiInputTextFlags_CallbackHistory | ImGuiInputTextFlags_CallbackCompletion;
        if (ImGui::InputText("##ConsoleInput", input_buffer, sizeof(input_buffer), flags,
                             &DeveloperConsole::input_callback, this)) {
            const std::string command = input_buffer;
            input_buffer[0] = '\0';
            submit(command);
            focus_requested = true;
        }
        ImGui::End();
    }


    void setup_default_dock_layout(ImGuiID dockspace_id, const ImVec2& size) {
        ImGui::DockBuilderRemoveNode(dockspace_id);
        ImGui::DockBuilderAddNode(dockspace_id, ImGuiDockNodeFlags_DockSpace);
        ImGui::DockBuilderSetNodeSize(dockspace_id, size);

        ImGuiID dock_main = dockspace_id;
        ImGuiID dock_bottom = ImGui::DockBuilderSplitNode(dock_main, ImGuiDir_Down, 0.24f, nullptr, &dock_main);
        ImGuiID dock_top = ImGui::DockBuilderSplitNode(dock_main, ImGuiDir_Up, 0.11f, nullptr, &dock_main);
        ImGuiID dock_left = ImGui::DockBuilderSplitNode(dock_main, ImGuiDir_Left, 0.24f, nullptr, &dock_main);
        ImGuiID dock_right = ImGui::DockBuilderSplitNode(dock_main, ImGuiDir_Right, 0.24f, nullptr, &dock_main);
        ImGuiID dock_left_top = ImGui::DockBuilderSplitNode(dock_left, ImGuiDir_Up, 0.60f, nullptr, &dock_left);

        ImGui::DockBuilderDockWindow("Crumblt Studio", dock_top);
        ImGui::DockBuilderDockWindow("Hierarchy", dock_left_top);
        ImGui::DockBuilderDockWindow("Assets", dock_left);
        ImGui::DockBuilderDockWindow("Inspector", dock_right);
        ImGui::DockBuilderDockWindow("Viewport", dock_main);
        ImGui::DockBuilderDockWindow("Developer Console", dock_bottom);
        ImGui::DockBuilderFinish(dockspace_id);
    }

    void draw_studio_dockspace() {
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        // Leave room for the application menu bar (File / Edit / Help) drawn above.
        const float menu_bar_height = ImGui::GetFrameHeight();
        const ImVec2 host_pos(viewport->Pos.x, viewport->Pos.y + menu_bar_height);
        const ImVec2 host_size(viewport->Size.x, std::max(1.0f, viewport->Size.y - menu_bar_height));
        ImGui::SetNextWindowPos(host_pos);
        ImGui::SetNextWindowSize(host_size);
        ImGui::SetNextWindowViewport(viewport->ID);
        ImGui::SetNextWindowBgAlpha(0.0f);

        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        const ImGuiWindowFlags host_flags =
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus |
            ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoDocking;

        ImGui::Begin("##StudioDockSpaceHost", nullptr, host_flags);
        ImGui::PopStyleVar(3);

        const ImGuiID dockspace_id = ImGui::GetID("StudioDockSpace");
        static bool layout_checked = false;
        if (!layout_checked) {
            layout_checked = true;
            bool need_default_layout = ImGui::DockBuilderGetNode(dockspace_id) == nullptr;
            if (!need_default_layout) {
                // Migrate layouts saved before the Developer Console existed (or
                // layouts where the console was left floating) to a docked bottom tab.
                ImGuiWindowSettings* console_settings =
                    ImGui::FindWindowSettingsByID(ImGui::GetID("Developer Console"));
                if (!console_settings || console_settings->DockId == 0 ||
                    ImGui::DockBuilderGetNode(console_settings->DockId) == nullptr) {
                    need_default_layout = true;
                }
            }
            if (need_default_layout) {
                setup_default_dock_layout(dockspace_id, host_size);
            }
        }

        // Keep the dockspace root background transparent so the 3D Viewport scene
        // rendered behind the ImGui draw data remains visible.
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        ImGui::DockSpace(dockspace_id, ImVec2(0.0f, 0.0f), ImGuiDockNodeFlags_PassthruCentralNode);
        ImGui::PopStyleColor();
        ImGui::End();
    }

    void render_ui(crumblt::Registry& registry, AssetCache& assets, entt::entity& selected_entity, PlaySession& session, Camera& camera, float dt, ViewportRect& viewport_rect, ProjectState& project, GizmoState& gizmo, entt::entity& hovered_entity, DeveloperConsole& console) {
        if (ImGui::IsKeyPressed(ImGuiKey_GraveAccent, false) &&
            !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
            console.toggle();
        }
        // Rename state shared by the Hierarchy inline editor and Inspector button.
        static entt::entity renaming_entity = entt::null;
        static char rename_buffer[128] = {};
        static bool rename_focus_requested = false;
        static bool show_controls_window = false;

        // Asset browser listing (refreshed after imports / when the folder changes).
        static bool asset_list_dirty = true;
        static AssetListing asset_listing;
        if (asset_list_dirty) {
            asset_listing = scan_assets();
            asset_list_dirty = false;
        }

        auto begin_rename = [&](entt::entity entity) {
            if (entity == entt::null || !registry.valid(entity)) return;
            renaming_entity = entity;
            const std::string current = entity_display_name(registry, entity);
            std::snprintf(rename_buffer, sizeof(rename_buffer), "%s", current.c_str());
            rename_focus_requested = true;
        };

        auto commit_rename = [&]() {
            if (renaming_entity != entt::null && registry.valid(renaming_entity)) {
                const std::string before = entity_display_name(registry, renaming_entity);
                const std::string clean = sanitize_entity_name(rename_buffer);
                if (!clean.empty() && clean != before) {
                    rename_entity(registry, renaming_entity, clean);
                    project.dirty = true;
                }
            }
            renaming_entity = entt::null;
        };

        auto prompt_open_modal = [&]() {
            project.modal_error.clear();
            const std::string initial = project.current_path.empty() ? "" : project.current_path;
            std::snprintf(project.path_buffer, sizeof(project.path_buffer), "%s", initial.c_str());
            project.open_modal_requested = true;
        };

        auto save_to_current_or_prompt = [&]() {
            if (project.current_path.empty()) {
                project.modal_error.clear();
                const std::string suggested =
                    (project.project_name.empty() || project.project_name == "Untitled Project")
                        ? "my_room"
                        : sanitize_file_stem(project.project_name);
                std::snprintf(project.save_name_buffer, sizeof(project.save_name_buffer), "%s", suggested.c_str());
                project.save_modal_requested = true;
            } else {
                std::string error;
                if (!save_project_to_file(project, registry, project.current_path, error)) {
                    project.status_message = error;
                }
            }
        };

        auto request_new_project = [&]() {
            if (project.dirty) {
                project.pending_after_confirm = 1;
                project.confirm_modal_requested = true;
            } else {
                create_new_project(project, registry, selected_entity);
                renaming_entity = entt::null;
            }
        };

        auto request_open_project = [&]() {
            if (project.dirty) {
                project.pending_after_confirm = 2;
                project.confirm_modal_requested = true;
            } else {
                prompt_open_modal();
            }
        };

        // Keyboard shortcuts for project actions (ignored while typing, in Play Mode, or in a modal).
        const ImGuiIO& io = ImGui::GetIO();
        if (!session.is_playing && !ImGui::IsAnyItemActive() &&
            !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
            if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_S, false)) {
                save_to_current_or_prompt();
            }
            if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_O, false)) {
                request_open_project();
            }
            if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_N, false)) {
                request_new_project();
            }
        }

        // 0a. Application menu bar: File / Edit / Help.
        if (ImGui::BeginMainMenuBar()) {
            if (ImGui::BeginMenu("File")) {
                const bool playing = session.is_playing;
                ImGui::BeginDisabled(playing);
                if (ImGui::MenuItem("New Project", "Ctrl+N")) {
                    request_new_project();
                }
                if (ImGui::MenuItem("Edit Existing Project...", "Ctrl+O")) {
                    request_open_project();
                }
                if (ImGui::MenuItem("Save Project", "Ctrl+S")) {
                    save_to_current_or_prompt();
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Import Asset...")) {
                    project.import_error.clear();
                    project.import_modal_requested = true;
                }
                ImGui::EndDisabled();
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("Edit")) {
                ImGui::MenuItem("Undo", "Ctrl+Z", false, false);
                ImGui::MenuItem("Redo", "Ctrl+Y", false, false);
                ImGui::Separator();
                ImGui::MenuItem("Cut", nullptr, false, false);
                ImGui::MenuItem("Copy", nullptr, false, false);
                ImGui::MenuItem("Paste", nullptr, false, false);
                ImGui::Separator();
                if (ImGui::MenuItem("Developer Console", "~", console.open)) {
                    console.toggle();
                }
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("Help")) {
                ImGui::MenuItem("Controls", nullptr, &show_controls_window);
                ImGui::Separator();
                ImGui::MenuItem("Version 3.1.3192", nullptr, false, false);
                ImGui::EndMenu();
            }
            ImGui::EndMainMenuBar();
        }

        // 0b. Project modals.
        if (project.confirm_modal_requested) {
            project.confirm_modal_requested = false;
            ImGui::OpenPopup("Unsaved Changes");
        }
        if (ImGui::BeginPopupModal("Unsaved Changes", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("'%s' has unsaved changes.", project.project_name.c_str());
            ImGui::TextDisabled("Continuing will discard them.");
            ImGui::Spacing();
            if (ImGui::Button("Discard Changes", ImVec2(140, 0))) {
                const int action = project.pending_after_confirm;
                project.pending_after_confirm = 0;
                ImGui::CloseCurrentPopup();
                if (action == 1) {
                    create_new_project(project, registry, selected_entity);
                    renaming_entity = entt::null;
                } else if (action == 2) {
                    prompt_open_modal();
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(90, 0))) {
                project.pending_after_confirm = 0;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        if (project.open_modal_requested) {
            project.open_modal_requested = false;
            ImGui::OpenPopup("Edit Existing Project");
        }
        if (ImGui::BeginPopupModal("Edit Existing Project", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Open a saved project from the rooms/ folder for editing.");
            ImGui::Separator();
            const std::vector<std::string> files = list_project_files();
            if (files.empty()) {
                ImGui::TextDisabled("No saved projects yet in rooms/.");
            } else {
                ImGui::TextDisabled("Saved projects:");
                if (ImGui::BeginChild("##ProjectFileList", ImVec2(420.0f, 140.0f), true)) {
                    for (const auto& file : files) {
                        const bool selected = (std::string(project.path_buffer) == file);
                        if (ImGui::Selectable(file.c_str(), selected)) {
                            std::snprintf(project.path_buffer, sizeof(project.path_buffer), "%s", file.c_str());
                            project.modal_error.clear();
                        }
                    }
                }
                ImGui::EndChild();
            }
            ImGui::TextUnformatted("Project file path:");
            ImGui::SetNextItemWidth(420.0f);
            ImGui::InputText("##project_file_path", project.path_buffer, sizeof(project.path_buffer));
            if (!project.modal_error.empty()) {
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", project.modal_error.c_str());
            }
            ImGui::Spacing();
            if (ImGui::Button("Open", ImVec2(120, 0))) {
                std::string error;
                if (load_project_from_file(project, registry, selected_entity, project.path_buffer, error)) {
                    renaming_entity = entt::null;
                    ImGui::CloseCurrentPopup();
                } else {
                    project.modal_error = error;
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(90, 0))) {
                project.modal_error.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        if (project.save_modal_requested) {
            project.save_modal_requested = false;
            ImGui::OpenPopup("Save Project");
        }
        if (ImGui::BeginPopupModal("Save Project", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Save the current room as a project file in rooms/.");
            ImGui::TextUnformatted("Project name:");
            ImGui::SetNextItemWidth(320.0f);
            ImGui::InputText("##project_name", project.save_name_buffer, sizeof(project.save_name_buffer));
            const std::string preview_stem = sanitize_file_stem(project.save_name_buffer);
            ImGui::TextDisabled("Target: rooms/%s.json", preview_stem.empty() ? "<name>" : preview_stem.c_str());
            if (!project.modal_error.empty()) {
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", project.modal_error.c_str());
            }
            ImGui::Spacing();
            if (ImGui::Button("Save", ImVec2(120, 0))) {
                const std::string stem = sanitize_file_stem(project.save_name_buffer);
                if (stem.empty()) {
                    project.modal_error = "Enter a project name.";
                } else {
                    const std::string path = std::string(kRoomsDirectory) + "/" + stem + ".json";
                    std::string error;
                    if (save_project_to_file(project, registry, path, error)) {
                        project.modal_error.clear();
                        ImGui::CloseCurrentPopup();
                    } else {
                        project.modal_error = error;
                    }
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(90, 0))) {
                project.modal_error.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        if (project.import_modal_requested) {
            project.import_modal_requested = false;
            ImGui::OpenPopup("Import Asset");
        }
        if (ImGui::BeginPopupModal("Import Asset", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Import a glTF 2.0 model (.gltf / .glb) or a texture (.png).");
            ImGui::TextDisabled("Files are copied into the project's assets/ folder.");
            ImGui::SetNextItemWidth(540.0f);
            ImGui::InputText("##import_path", project.import_path_buffer, sizeof(project.import_path_buffer));
            if (!project.import_error.empty()) {
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", project.import_error.c_str());
            }
            ImGui::Spacing();
            if (ImGui::Button("Import", ImVec2(120, 0))) {
                std::string raw = project.import_path_buffer;
                const size_t begin = raw.find_first_not_of(" \t\r\n\"");
                const size_t end = raw.find_last_not_of(" \t\r\n\"");
                std::string path = (begin == std::string::npos) ? std::string{} : raw.substr(begin, end - begin + 1);
                if (path.empty()) {
                    project.import_error = "Enter a file path.";
                } else if (crumblt::assets::is_model_path(path)) {
                    std::string asset_path, error;
                    if (crumblt::assets::import_model_to_assets(path, kAssetsDirectory, asset_path, error)) {
                        assets.forget_model(asset_path);
                        project.status_message = "Imported " + asset_path;
                        project.import_error.clear();
                        asset_list_dirty = true;
                        ImGui::CloseCurrentPopup();
                    } else {
                        project.import_error = error;
                    }
                } else if (crumblt::assets::is_texture_path(path)) {
                    std::string asset_path, error;
                    if (crumblt::assets::import_texture_to_assets(path, kAssetsDirectory, asset_path, error)) {
                        assets.forget_texture(asset_path);
                        project.status_message = "Imported " + asset_path;
                        project.import_error.clear();
                        asset_list_dirty = true;
                        ImGui::CloseCurrentPopup();
                    } else {
                        project.import_error = error;
                    }
                } else {
                    project.import_error = "Unsupported format. Use .gltf, .glb, or .png.";
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(90, 0))) {
                project.import_error.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        // 0c. Full-screen dockspace: tabs can be dragged out and re-docked.
        draw_studio_dockspace();

        // 1. Studio Toolbar Window
        ImGui::Begin("Crumblt Studio");
        if (!session.is_playing) {
            if (ImGui::Button("Play (Start Simulation)", ImVec2(180, 30))) {
                start_play_mode(session, registry);
            }
        } else {
            if (ImGui::Button("Stop (Return to Edit)", ImVec2(180, 30))) {
                stop_play_mode(session, &registry);
            }
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.2f, 1.0f, 0.4f, 1.0f), "[PLAY MODE ACTIVE]");
        }
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        ImGui::Text("Project: %s%s", project.project_name.c_str(), project.dirty ? " *" : "");
        if (!project.status_message.empty()) {
            ImGui::SameLine();
            ImGui::TextDisabled("| %s", project.status_message.c_str());
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Console (~)")) console.toggle();
        if (session.is_playing) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Reload Script")) {
                queue_play_script_reload(session, registry);
            }
        }
        ImGui::End();

        // 2. Viewport Controls & Camera Window
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        const bool viewport_visible = ImGui::Begin("Viewport", nullptr, ImGuiWindowFlags_NoBackground);
        if (viewport_visible) {
            // Record the content rectangle so the 3D scene is rendered only inside this window.
            const ImVec2 content_pos = ImGui::GetCursorScreenPos();
            const ImVec2 content_avail = ImGui::GetContentRegionAvail();
            viewport_rect.x = content_pos.x;
            viewport_rect.y = content_pos.y;
            viewport_rect.width = content_avail.x;
            viewport_rect.height = content_avail.y;
            viewport_rect.valid = (content_avail.x > 0.0f && content_avail.y > 0.0f);

            ImGui::Text("Camera Pos: [%.1f, %.1f, %.1f]", camera.pos.x, camera.pos.y, camera.pos.z);
            ImGui::SameLine();
            ImGui::TextDisabled("| Gizmo:");
            ImGui::SameLine();

            ImGui::BeginDisabled(session.is_playing);
            auto gizmo_mode_button = [&](const char* label, ImGuizmo::OPERATION operation) {
                const bool active = (gizmo.operation == operation);
                if (active) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.26f, 0.52f, 0.86f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.30f, 0.58f, 0.94f, 1.0f));
                }
                if (ImGui::SmallButton(label)) {
                    gizmo.operation = operation;
                }
                if (active) ImGui::PopStyleColor(2);
                ImGui::SameLine();
            };
            gizmo_mode_button("Move [1]", ImGuizmo::TRANSLATE);
            gizmo_mode_button("Rotate [2]", ImGuizmo::ROTATE);
            gizmo_mode_button("Scale [3]", ImGuizmo::SCALE);
            if (ImGui::SmallButton(gizmo.mode == ImGuizmo::LOCAL ? "Local" : "World")) {
                gizmo.mode = (gizmo.mode == ImGuizmo::LOCAL) ? ImGuizmo::WORLD : ImGuizmo::LOCAL;
            }
            ImGui::SameLine();
            ImGui::Checkbox("Snap", &gizmo.snap);
            ImGui::SameLine();
            ImGui::Checkbox("Show", &gizmo.enabled);
            ImGui::EndDisabled();
            ImGui::Separator();

            // Transform manipulator for the selected entity (edit mode only).
            draw_transform_gizmo(registry, selected_entity, camera, viewport_rect, gizmo,
                                 session.is_playing.load(), project);

            ImGuiIO& viewport_io = ImGui::GetIO();
            static bool free_looking = false;
            static bool panning = false;
            const bool viewport_hovered = ImGui::IsWindowHovered();
            const bool item_engaged = ImGui::IsAnyItemHovered() || ImGui::IsAnyItemActive();
            const bool has_live_selection = selected_entity != entt::null && registry.valid(selected_entity);
            const bool gizmo_busy = has_live_selection && (ImGuizmo::IsOver() || ImGuizmo::IsUsing());

            // Mouse camera controls: right-drag free look, middle-drag pan, wheel zoom.
            if (viewport_hovered && !item_engaged && !gizmo_busy) {
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) free_looking = true;
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Middle)) panning = true;
            }
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Right)) free_looking = false;
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Middle)) panning = false;

            const ImVec2 mouse_delta = viewport_io.MouseDelta;
            if (free_looking && (mouse_delta.x != 0.0f || mouse_delta.y != 0.0f)) {
                camera_free_look(camera, mouse_delta.x, mouse_delta.y);
            }
            if (panning && (mouse_delta.x != 0.0f || mouse_delta.y != 0.0f)) {
                const crumblt::math::Vec3 forward = (camera.target - camera.pos).normalized();
                crumblt::math::Vec3 right = cross3(forward, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
                if (right.length() < 1e-5f) right = crumblt::math::Vec3(1.0f, 0.0f, 0.0f);
                right = right.normalized();
                const crumblt::math::Vec3 up = cross3(right, forward).normalized();
                const float pan_scale = std::max(0.001f, (camera.target - camera.pos).length() * 0.0015f);
                const crumblt::math::Vec3 pan_delta =
                    right * (-mouse_delta.x * pan_scale) + up * (mouse_delta.y * pan_scale);
                camera.pos = camera.pos + pan_delta;
                camera.target = camera.target + pan_delta;
            }
            if (viewport_hovered && !item_engaged && !gizmo_busy && viewport_io.MouseWheel != 0.0f) {
                const crumblt::math::Vec3 offset = camera.pos - camera.target;
                float distance = std::max(0.001f, offset.length());
                distance = std::max(0.5f, std::min(100.0f, distance * std::pow(0.88f, viewport_io.MouseWheel)));
                camera.pos = camera.target + offset.normalized() * distance;
            }

            // Left-click selection (edit mode only; gizmo handles and UI widgets win).
            const bool can_pick = !session.is_playing && !gizmo_busy && !item_engaged && viewport_rect.valid;
            hovered_entity = (can_pick && viewport_hovered && !free_looking && !panning)
                ? pick_entity_under_mouse(registry, assets, camera, viewport_rect, viewport_io.MousePos)
                : entt::null;
            if (can_pick && viewport_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                selected_entity = hovered_entity; // entt::null clears the selection
            }
            if (hovered_entity != entt::null && hovered_entity != selected_entity) {
                ImGui::SetTooltip("%s", entity_display_name(registry, hovered_entity).c_str());
            }

            // Process camera navigation. Edit Mode keeps free-fly (Space/LShift
            // up/down); Play Mode applies gravity vertically and Space jumps.
            const bool viewport_input_active =
                (ImGui::IsWindowHovered() || ImGui::IsWindowFocused()) && !ImGuizmo::IsUsing();
            crumblt::math::Vec3 play_move(0.0f, 0.0f, 0.0f);
            bool play_jump_pressed = false;
            if (viewport_input_active) {
                const bool* keys = SDL_GetKeyboardState(nullptr);
                if (keys && !viewport_io.KeyCtrl) {
                    const crumblt::math::Vec3 look = (camera.target - camera.pos).normalized();
                    crumblt::math::Vec3 flat_forward(look.x, 0.0f, look.z);
                    if (flat_forward.length() < 1e-4f) flat_forward = crumblt::math::Vec3(0.0f, 0.0f, -1.0f);
                    flat_forward = flat_forward.normalized();
                    crumblt::math::Vec3 flat_right = cross3(flat_forward, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
                    if (flat_right.length() < 1e-4f) flat_right = crumblt::math::Vec3(1.0f, 0.0f, 0.0f);
                    flat_right = flat_right.normalized();

                    crumblt::math::Vec3 move(0.0f, 0.0f, 0.0f);
                    if (keys[SDL_SCANCODE_W]) move = move + flat_forward;
                    if (keys[SDL_SCANCODE_S]) move = move - flat_forward;
                    if (keys[SDL_SCANCODE_D]) move = move + flat_right;
                    if (keys[SDL_SCANCODE_A]) move = move - flat_right;

                    if (session.is_playing) {
                        play_move = move;
                        play_jump_pressed = ImGui::IsKeyPressed(ImGuiKey_Space, false);
                    } else {
                        if (keys[SDL_SCANCODE_SPACE]) move.y += 1.0f;
                        if (keys[SDL_SCANCODE_LSHIFT]) move.y -= 1.0f;
                        const bool camera_moved = move.length() > 0.0001f;
                        if (camera_moved) {
                            const crumblt::math::Vec3 delta = move * (camera.speed * dt);
                            camera.pos = camera.pos + delta;
                            camera.target = camera.target + delta;
                            if (keys[SDL_SCANCODE_LSHIFT]) {
                                camera.pos.y = std::max(0.5f, camera.pos.y);
                                camera.target.y = std::max(0.0f, camera.target.y);
                            }
                        }
                    }
                }
            }

            if (session.is_playing) {
                const crumblt::math::Vec3 horizontal_delta = play_move.length() > 0.0001f
                    ? play_move * (camera.speed * dt)
                    : crumblt::math::Vec3(0.0f, 0.0f, 0.0f);
                const crumblt::math::Vec3 old_pos = camera.pos;
                const crumblt::math::Vec3 gravity = crumblt::physics::world_gravity(registry);
                const auto colliders = crumblt::physics::collect_static_colliders(registry);
                crumblt::physics::step_player(session.player_body, camera.pos, gravity, dt,
                                              play_jump_pressed, colliders, horizontal_delta);
                const crumblt::math::Vec3 gravity_delta = camera.pos - old_pos;
                const bool camera_moved = gravity_delta.length() > 0.0001f ||
                                          play_jump_pressed || horizontal_delta.length() > 0.0001f;
                if (gravity_delta.length() > 0.0001f) {
                    camera.target = camera.target + gravity_delta;
                }
                if (camera_moved && session.client_host && session.server_peer) {
                    std::ostringstream ss;
                    ss << "{\"type\":\"player_input\",\"position\":[" << camera.pos.x << "," << camera.pos.y << "," << camera.pos.z << "]";
                    if (play_jump_pressed) ss << ",\"jump\":true";
                    ss << "}";
                    std::string j = ss.str();
                    ENetPacket* p = enet_packet_create(j.data(), j.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                    enet_peer_send(session.server_peer, 0, p);
                    enet_host_flush(session.client_host);
                    if (play_debug_enabled()) {
                        static std::atomic<uint32_t> debug_send{0};
                        if ((debug_send.fetch_add(1) % 15u) == 0u) {
                            std::cout << "[Studio][debug] send player_input pos=["
                                      << camera.pos.x << ", " << camera.pos.y << ", " << camera.pos.z << "]\n";
                        }
                    }
                }
            }

            if (ImGui::IsWindowFocused() && !viewport_io.WantTextInput) {
                if (ImGui::IsKeyPressed(ImGuiKey_1, false)) gizmo.operation = ImGuizmo::TRANSLATE;
                if (ImGui::IsKeyPressed(ImGuiKey_2, false)) gizmo.operation = ImGuizmo::ROTATE;
                if (ImGui::IsKeyPressed(ImGuiKey_3, false)) gizmo.operation = ImGuizmo::SCALE;
            }

            // Drag-and-drop from the Assets window into the viewport.
            if (viewport_rect.valid && !session.is_playing) {
                const ImVec2 drop_min(viewport_rect.x, viewport_rect.y);
                const ImVec2 drop_max(viewport_rect.x + viewport_rect.width,
                                      viewport_rect.y + viewport_rect.height);
                if (ImGui::BeginDragDropTargetCustom(ImRect(drop_min, drop_max),
                                                     ImGui::GetID("##ViewportAssetDrop"))) {
                    if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("CRUMBLT_ASSET_MODEL")) {
                        const std::string path(static_cast<const char*>(payload->Data),
                                               payload->DataSize > 0 ? payload->DataSize - 1 : 0);
                        const crumblt::math::Vec3 ground =
                            viewport_ground_point(camera, viewport_rect, viewport_io.MousePos, 0.0f);
                        place_model_entity(registry, assets, path, ground, project, selected_entity);
                    }
                    if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("CRUMBLT_ASSET_TEXTURE")) {
                        const std::string path(static_cast<const char*>(payload->Data),
                                               payload->DataSize > 0 ? payload->DataSize - 1 : 0);
                        const entt::entity target =
                            (hovered_entity != entt::null) ? hovered_entity : selected_entity;
                        assign_texture_to_entity(registry, target, path, project);
                    }
                    ImGui::EndDragDropTarget();
                }
            }
        } else {
            viewport_rect.valid = false;
        }
        ImGui::End();
        ImGui::PopStyleColor();

        // 3. Hierarchy Window
        ImGui::Begin("Hierarchy");

        const bool has_selection = selected_entity != entt::null && registry.valid(selected_entity);

        ImGui::Text("Entities (%zu total)", registry.storage<crumblt::ecs::Transform>().size());
        ImGui::BeginDisabled(session.is_playing);
        if (ImGui::SmallButton("+ Add")) {
            const float spawn_x = std::round(camera.target.x);
            const float spawn_z = std::round(camera.target.z);
            entt::entity created = create_named_entity(registry, next_entity_name(registry),
                                                       crumblt::math::Vec3{spawn_x, 0.5f, spawn_z});
            selected_entity = created;
            project.dirty = true;
            begin_rename(created);
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!has_selection);
        if (ImGui::SmallButton("Duplicate")) {
            entt::entity copy = duplicate_entity(registry, selected_entity);
            if (copy != entt::null) {
                selected_entity = copy;
                project.dirty = true;
            }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Rename")) {
            begin_rename(selected_entity);
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Delete")) {
            if (renaming_entity == selected_entity) {
                renaming_entity = entt::null;
            }
            delete_entity(registry, selected_entity);
            selected_entity = entt::null;
            project.dirty = true;
        }
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        ImGui::Separator();

        auto view = registry.view<crumblt::ecs::Transform>();
        for (auto entity : view) {
            ImGui::PushID(static_cast<int>(static_cast<uint32_t>(entity)));

            if (renaming_entity == entity) {
                if (rename_focus_requested) {
                    ImGui::SetKeyboardFocusHere();
                    rename_focus_requested = false;
                }
                ImGui::SetNextItemWidth(-1.0f);
                const bool enter_pressed = ImGui::InputText(
                    "##inline_rename", rename_buffer, sizeof(rename_buffer),
                    ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
                if (enter_pressed) {
                    commit_rename();
                } else if (ImGui::IsItemDeactivated()) {
                    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                        renaming_entity = entt::null;
                    } else {
                        commit_rename();
                    }
                }
            } else {
                const std::string label = entity_display_name(registry, entity);
                const bool is_selected = (selected_entity == entity);
                if (ImGui::Selectable(label.c_str(), is_selected, ImGuiSelectableFlags_AllowDoubleClick)) {
                    selected_entity = entity;
                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                        begin_rename(entity);
                    }
                }
            }

            ImGui::PopID();
        }
        ImGui::End();

        // 3b. Assets Window (import + placement)
        ImGui::Begin("Assets");
        ImGui::BeginDisabled(session.is_playing);
        if (ImGui::Button("Import Asset...")) {
            project.import_error.clear();
            project.import_modal_requested = true;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Refresh")) {
            asset_list_dirty = true;
        }
        ImGui::EndDisabled();
        ImGui::TextDisabled("Drag a model into the viewport to place it.");
        ImGui::Separator();

        ImGui::TextDisabled("Models (.gltf / .glb)");
        if (asset_listing.models.empty()) {
            ImGui::TextWrapped("No models yet. Import a glTF/GLB file, or put one under assets/models/.");
        }
        for (const auto& item : asset_listing.models) {
            ImGui::PushID(item.path.c_str());
            const float list_width = std::max(50.0f, ImGui::GetContentRegionAvail().x * 0.40f);
            ImGui::Selectable(item.name.c_str(), false, 0, ImVec2(list_width, 0.0f));
            if (ImGui::BeginDragDropSource()) {
                ImGui::SetDragDropPayload("CRUMBLT_ASSET_MODEL", item.path.c_str(), item.path.size() + 1);
                ImGui::Text("Place %s", item.name.c_str());
                ImGui::EndDragDropSource();
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", item.path.c_str());
            ImGui::SameLine();
            ImGui::BeginDisabled(session.is_playing);
            if (ImGui::SmallButton("Place")) {
                const ImVec2 center(viewport_rect.x + viewport_rect.width * 0.5f,
                                    viewport_rect.y + viewport_rect.height * 0.5f);
                const crumblt::math::Vec3 ground =
                    viewport_rect.valid
                        ? viewport_ground_point(camera, viewport_rect, center, 0.0f)
                        : crumblt::math::Vec3(camera.target.x, 0.0f, camera.target.z);
                place_model_entity(registry, assets, item.path, ground, project, selected_entity);
                ImGui::SetItemTooltip("Place at the center of the viewport.");
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Assign")) {
                assign_model_to_entity(registry, assets, selected_entity, item.path, project);
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }

        ImGui::Separator();
        ImGui::TextDisabled("Textures (.png)");
        if (asset_listing.textures.empty()) {
            ImGui::TextWrapped("No textures yet. Import a PNG, or put one under assets/textures/.");
        }
        for (const auto& item : asset_listing.textures) {
            ImGui::PushID(item.path.c_str());
            const float list_width = std::max(50.0f, ImGui::GetContentRegionAvail().x * 0.58f);
            ImGui::Selectable(item.name.c_str(), false, 0, ImVec2(list_width, 0.0f));
            if (ImGui::BeginDragDropSource()) {
                ImGui::SetDragDropPayload("CRUMBLT_ASSET_TEXTURE", item.path.c_str(), item.path.size() + 1);
                ImGui::Text("Apply %s", item.name.c_str());
                ImGui::EndDragDropSource();
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", item.path.c_str());
            ImGui::SameLine();
            ImGui::BeginDisabled(session.is_playing);
            if (ImGui::SmallButton("Assign")) {
                assign_texture_to_entity(registry, selected_entity, item.path, project);
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::End();

        // 4. Inspector Window
        ImGui::Begin("Inspector");
        if (selected_entity != entt::null && registry.valid(selected_entity)) {
            uint32_t entity_id = static_cast<uint32_t>(selected_entity);
            const std::string selected_name = entity_display_name(registry, selected_entity);
            ImGui::Text("Selected: %s", selected_name.c_str());
            ImGui::BeginDisabled(session.is_playing);
            if (ImGui::SmallButton("Rename")) {
                begin_rename(selected_entity);
            }
            ImGui::EndDisabled();
            ImGui::TextDisabled("Entity ID %u", entity_id);
            ImGui::Separator();

            ImGui::BeginDisabled(session.is_playing);
            ImGui::PushItemWidth(-104.0f);

            if (auto* transform = registry.try_get<crumblt::ecs::Transform>(selected_entity)) {
                if (ImGui::CollapsingHeader("Transform", ImGuiTreeNodeFlags_DefaultOpen)) {
                    float pos[3] = { transform->position.x, transform->position.y, transform->position.z };
                    if (ImGui::DragFloat3("Position", pos, 0.1f)) {
                        transform->position.x = pos[0];
                        transform->position.y = pos[1];
                        transform->position.z = pos[2];
                        project.dirty = true;
                    }

                    // Euler display cache keeps drags stable while the quaternion is
                    // the source of truth (gizmo/Play Mode may rewrite it externally).
                    static entt::entity rotation_owner = entt::null;
                    static float rotation_euler[3] = {0.0f, 0.0f, 0.0f};
                    static bool rotation_editing = false;
                    if (rotation_owner != selected_entity || (!rotation_editing && !ImGuizmo::IsUsing())) {
                        const crumblt::math::Vec3 euler = quat_to_euler_deg(transform->rotation);
                        rotation_euler[0] = euler.x;
                        rotation_euler[1] = euler.y;
                        rotation_euler[2] = euler.z;
                        rotation_owner = selected_entity;
                    }
                    if (ImGui::DragFloat3("Rotation", rotation_euler, 0.5f, -360.0f, 360.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp)) {
                        transform->rotation = euler_deg_to_quat(crumblt::math::Vec3(
                            rotation_euler[0], rotation_euler[1], rotation_euler[2]));
                        project.dirty = true;
                    }
                    rotation_editing = ImGui::IsItemActive();

                    float scale[3] = { transform->scale.x, transform->scale.y, transform->scale.z };
                    if (ImGui::DragFloat3("Scale", scale, 0.1f, 0.01f, 100.0f)) {
                        transform->scale.x = scale[0];
                        transform->scale.y = scale[1];
                        transform->scale.z = scale[2];
                        project.dirty = true;
                    }
                }
            }

            if (auto* mesh = registry.try_get<crumblt::ecs::Mesh>(selected_entity)) {
                if (ImGui::CollapsingHeader("Mesh", ImGuiTreeNodeFlags_DefaultOpen)) {
                    if (ImGui::InputText("Asset", &mesh->mesh_asset)) project.dirty = true;
                    if (ImGui::InputText("Material", &mesh->material_id)) project.dirty = true;
                    float color[3] = { mesh->tint_color.x, mesh->tint_color.y, mesh->tint_color.z };
                    if (ImGui::ColorEdit3("Tint Color", color)) {
                        mesh->tint_color.x = color[0];
                        mesh->tint_color.y = color[1];
                        mesh->tint_color.z = color[2];
                        project.dirty = true;
                    }
                    if (ImGui::Checkbox("Visible", &mesh->is_visible)) project.dirty = true;
                    if (ImGui::Checkbox("Cast Shadows", &mesh->cast_shadows)) project.dirty = true;
                }
            }

            if (auto* avatar = registry.try_get<crumblt::ecs::Avatar>(selected_entity)) {
                if (ImGui::CollapsingHeader("Avatar", ImGuiTreeNodeFlags_DefaultOpen)) {
                    if (ImGui::InputText("User ID", &avatar->user_id)) project.dirty = true;
                    if (ImGui::InputText("Username", &avatar->username)) project.dirty = true;
                    int peer_id = static_cast<int>(avatar->peer_id);
                    if (ImGui::InputInt("Peer ID", &peer_id)) {
                        avatar->peer_id = static_cast<uint32_t>(std::max(0, peer_id));
                        project.dirty = true;
                    }
                    if (ImGui::DragFloat("Eye Height", &avatar->eye_height, 0.05f, 0.5f, 3.0f)) project.dirty = true;
                    if (ImGui::Checkbox("Grounded", &avatar->is_grounded)) project.dirty = true;
                }
            }

            if (auto* script = registry.try_get<crumblt::ecs::Script>(selected_entity)) {
                if (ImGui::CollapsingHeader("Script", ImGuiTreeNodeFlags_DefaultOpen)) {
                    static std::string script_feedback;
                    static entt::entity script_feedback_entity = entt::null;
                    if (script_feedback_entity != selected_entity) {
                        script_feedback.clear();
                        script_feedback_entity = selected_entity;
                    }
                    if (ImGui::InputText("Module", &script->module_path)) {
                        project.dirty = true;
                        script_feedback.clear();
                    }
                    if (ImGui::InputTextMultiline("Source", &script->script_source, ImVec2(-1.0f, 80.0f))) {
                        project.dirty = true;
                        script_feedback.clear();
                    }
                    if (ImGui::Button("Load Source from Module")) {
                        const std::string resolved = resolve_script_path_studio(script->module_path);
                        std::ifstream in(resolved, std::ios::binary);
                        if (!in.is_open()) {
                            script_feedback = "Load failed: cannot open " + resolved;
                        } else {
                            std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                            if (content.empty()) {
                                script_feedback = "Load failed: script is empty (" + resolved + ")";
                            } else {
                                script->script_source = content;
                                project.dirty = true;
                                script_feedback = "Loaded " + resolved + " (" + std::to_string(content.size()) + " bytes)";
                                project.status_message = "Loaded script source from " + resolved;
                            }
                        }
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Save Source to Module")) {
                        if (script->module_path.empty()) {
                            script_feedback = "Save failed: set Module path first.";
                        }
                        else if (!is_safe_subpath("scripts", script->module_path, { ".wat", ".wasm" })) {
                            script_feedback = "Save blocked: path must stay inside scripts/ and end with .wat or .wasm.";
                        }
                        else {
                            std::error_code ec;
                            const std::filesystem::path target(script->module_path);
                            if (target.has_parent_path()) {
                                std::filesystem::create_directories(target.parent_path(), ec);
                            }
                            std::ofstream out(target, std::ios::binary | std::ios::trunc);
                            if (!out.is_open()) {
                                script_feedback = "Save failed: cannot write " + script->module_path;
                            } else {
                                out << script->script_source;
                                out.close();
                                if (!out) {
                                    script_feedback = "Save failed while writing " + script->module_path;
                                } else {
                                    script_feedback = "Saved " + std::to_string(script->script_source.size()) +
                                                      " bytes to " + script->module_path;
                                    project.status_message = "Saved script source to " + script->module_path;
                                }
                            }
                        }
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Validate")) {
                        if (script->module_path.empty()) {
                            script_feedback = "Validate failed: set Module path first.";
                        } else {
                            ScriptModuleInfo info;
                            if (console.validate_script_file(script->module_path, info, false)) {
                                console.script_modules[info.name] = info;
                                script_feedback = "Valid: " + info.name + " exports=[" +
                                                  DeveloperConsole::join_strings(info.exports) + "]";
                                project.status_message = "Validated script " + info.name;
                            } else {
                                script_feedback = "Invalid: " + info.error;
                            }
                        }
                    }
                    if (!script_feedback.empty()) {
                        const bool bad = script_feedback.find("failed") != std::string::npos ||
                                         script_feedback.find("Invalid") != std::string::npos;
                        ImGui::TextColored(bad ? ImVec4(1.0f, 0.4f, 0.4f, 1.0f)
                                               : ImVec4(0.4f, 0.95f, 0.55f, 1.0f),
                                           "%s", script_feedback.c_str());
                    }
                    if (ImGui::InputScalar("Fuel Limit", ImGuiDataType_U64, &script->fuel_limit)) {
                        project.dirty = true;
                    }
                    if (ImGui::Checkbox("Active", &script->is_active)) project.dirty = true;
                    int tick_interval = static_cast<int>(script->tick_interval);
                    if (ImGui::InputInt("Tick Interval", &tick_interval)) {
                        script->tick_interval = static_cast<uint32_t>(std::max(1, tick_interval));
                        project.dirty = true;
                    }
                }
            }

            if (auto* space = registry.try_get<crumblt::ecs::Space>(selected_entity)) {
                if (ImGui::CollapsingHeader("Space", ImGuiTreeNodeFlags_DefaultOpen)) {
                    if (ImGui::InputText("Space ID", &space->space_id)) project.dirty = true;
                    if (ImGui::InputText("Space Name", &space->name)) project.dirty = true;
                    float gravity[3] = { space->gravity.x, space->gravity.y, space->gravity.z };
                    if (ImGui::DragFloat3("Gravity", gravity, 0.1f)) {
                        space->gravity = crumblt::math::Vec3(gravity[0], gravity[1], gravity[2]);
                        project.dirty = true;
                    }
                    float bounds_min[3] = { space->bounds_min.x, space->bounds_min.y, space->bounds_min.z };
                    if (ImGui::DragFloat3("Bounds Min", bounds_min, 0.5f)) {
                        space->bounds_min = crumblt::math::Vec3(bounds_min[0], bounds_min[1], bounds_min[2]);
                        project.dirty = true;
                    }
                    float bounds_max[3] = { space->bounds_max.x, space->bounds_max.y, space->bounds_max.z };
                    if (ImGui::DragFloat3("Bounds Max", bounds_max, 0.5f)) {
                        space->bounds_max = crumblt::math::Vec3(bounds_max[0], bounds_max[1], bounds_max[2]);
                        project.dirty = true;
                    }
                    int max_occupants = static_cast<int>(space->max_occupants);
                    if (ImGui::InputInt("Max Occupants", &max_occupants)) {
                        space->max_occupants = static_cast<uint32_t>(std::max(0, max_occupants));
                        project.dirty = true;
                    }
                }
            }

            ImGui::PopItemWidth();
            ImGui::EndDisabled();
        } else {
            ImGui::TextDisabled("No entity selected.");
            ImGui::TextWrapped("Select an entity from the Hierarchy window to view and edit its components.");
        }
        ImGui::End();

        if (show_controls_window) {
            ImGui::SetNextWindowSize(ImVec2(420.0f, 0.0f), ImGuiCond_FirstUseEver);
            if (ImGui::Begin("Controls", &show_controls_window)) {
                ImGui::TextDisabled("Reference only. Controls are currently fixed.");
                ImGui::Separator();

                if (ImGui::CollapsingHeader("Viewport Camera", ImGuiTreeNodeFlags_DefaultOpen)) {
                    ImGui::BulletText("Right-drag: free look");
                    ImGui::BulletText("Middle-drag: pan");
                    ImGui::BulletText("Mouse wheel: zoom");
                    ImGui::BulletText("W / A / S / D: move");
                    ImGui::BulletText("Edit Mode Space / LShift: up / down");
                }

                if (ImGui::CollapsingHeader("Play Mode", ImGuiTreeNodeFlags_DefaultOpen)) {
                    ImGui::BulletText("W / A / S / D: move horizontally");
                    ImGui::BulletText("Space: jump when grounded");
                    ImGui::BulletText("Gravity is active only in Play Mode");
                }

                if (ImGui::CollapsingHeader("Selection & Gizmos", ImGuiTreeNodeFlags_DefaultOpen)) {
                    ImGui::BulletText("Left-click: select entity");
                    ImGui::BulletText("1 / 2 / 3: Move / Rotate / Scale gizmo");
                    ImGui::BulletText("Hold Ctrl: snap while dragging a gizmo");
                }

                if (ImGui::CollapsingHeader("Project & Windows", ImGuiTreeNodeFlags_DefaultOpen)) {
                    ImGui::BulletText("Ctrl+N: new project");
                    ImGui::BulletText("Ctrl+O: open project");
                    ImGui::BulletText("Ctrl+S: save project");
                    ImGui::BulletText("~: toggle Developer Console");
                }
            }
            ImGui::End();
        }

        console.render();
    }
}

int main(int argc, char* argv[]) {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    int duration_seconds = -1;
    int max_frames = -1;
    bool headless = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--duration" && i + 1 < argc) {
            duration_seconds = std::stoi(argv[++i]);
        } else if (arg == "--frames" && i + 1 < argc) {
            max_frames = std::stoi(argv[++i]);
        } else if (arg == "--headless") {
            headless = true;
        }
    }

    EnetScope enet_scope;
    g_enet_ready = enet_scope.initialized;
    if (!g_enet_ready) {
        std::cerr << "[Studio] Warning: ENet failed to initialize; Play Mode will be unavailable.\n";
    }

    std::cout << "========================================\n";
    std::cout << " Starting Crumblt Studio\n";
    std::cout << " Scene Hierarchy & Inspector\n";
    std::cout << "========================================\n";

    // 1. Create local ECS Registry instance
    crumblt::Registry registry;
    AssetCache asset_cache;

    // 2. Load default ECS snapshot into Studio registry
    crumblt::WorldSnapshot default_snapshot = crumblt::WorldSnapshot::create_default();
    default_snapshot.apply_to(registry);
    std::cout << "[Studio] Loaded default world snapshot into local ECS registry ("
              << default_snapshot.entities.size() << " entities initialized).\n";

    entt::entity selected_entity = entt::null;

    if (headless) {
        std::cout << "[Studio] Running in headless test mode.\n";
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        // Headless verification must not overwrite the creator's saved window layout.
        io.IniFilename = nullptr;
        io.DisplaySize = ImVec2(1280.0f, 720.0f);
        io.DeltaTime = 1.0f / 60.0f;

        unsigned char* pixels = nullptr;
        int width = 0, height = 0;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

        // Select first entity with transform
        auto view = registry.view<crumblt::ecs::Transform>();
        for (auto entity : view) {
            selected_entity = entity;
            break;
        }

        if (selected_entity != entt::null) {
            auto& tf = registry.get<crumblt::ecs::Transform>(selected_entity);
            std::cout << "[Studio] Initial Entity #" << static_cast<uint32_t>(selected_entity)
                      << " Transform: [" << tf.position.x << ", " << tf.position.y << ", " << tf.position.z << "]\n";

            // Mutate position
            tf.position.x += 5.0f;
            tf.position.y += 2.5f;
            tf.position.z -= 1.0f;

            std::cout << "[Studio] Mutated Entity #" << static_cast<uint32_t>(selected_entity)
                      << " Transform: [" << tf.position.x << ", " << tf.position.y << ", " << tf.position.z << "]\n";
        }

        ImGui::NewFrame();
        ImGuizmo::BeginFrame();
        PlaySession test_session;
        Camera test_camera;
        ViewportRect test_viewport;
        ProjectState test_project;
        GizmoState test_gizmo;
        entt::entity test_hovered = entt::null;
        DeveloperConsole test_console(registry, asset_cache, selected_entity, test_session, test_camera,
                                      test_viewport, test_project, test_gizmo, test_hovered);
        render_ui(registry, asset_cache, selected_entity, test_session, test_camera, 1.0f / 60.0f,
                  test_viewport, test_project, test_gizmo, test_hovered, test_console);
        ImGui::Render();

        // Verify Play Mode lifecycle in headless mode
        start_play_mode(test_session, registry);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        stop_play_mode(test_session, &registry);

        // Verify Play Mode player input drives the local avatar transform and
        // that the local avatar entity keeps the ID used to hide it in
        // first-person rendering.
        {
            crumblt::Registry play_reg;
            crumblt::WorldSnapshot::create_default().apply_to(play_reg);
            PlaySession play_session;
            start_play_mode(play_session, play_reg);

            auto pump = [&](int iterations) {
                for (int i = 0; i < iterations; ++i) {
                    if (play_session.client_host) {
                        ENetEvent ev;
                        while (enet_host_service(play_session.client_host, &ev, 0) > 0) {
                            if (ev.type == ENET_EVENT_TYPE_CONNECT) {
                                play_session.client_connected = true;
                            } else if (ev.type == ENET_EVENT_TYPE_RECEIVE) {
                                std::string payload(reinterpret_cast<char*>(ev.packet->data),
                                                    ev.packet->dataLength);
                                while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                                enet_packet_destroy(ev.packet);
                                crumblt::WorldSnapshot incoming;
                                if (crumblt::WorldSnapshot::from_json(payload, incoming)) {
                                    incoming.apply_to(play_reg);
                                }
                            } else if (ev.type == ENET_EVENT_TYPE_DISCONNECT) {
                                play_session.client_connected = false;
                                play_session.server_peer = nullptr;
                            }
                        }
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            };

            auto send_position = [&](float x, float y, float z) {
                std::ostringstream ss;
                ss << "{\"type\":\"player_input\",\"position\":[" << x << "," << y << "," << z << "]}";
                const std::string j = ss.str();
                ENetPacket* p = enet_packet_create(j.data(), j.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                enet_peer_send(play_session.server_peer, 0, p);
                enet_host_flush(play_session.client_host);
            };

            pump(30); // finish the handshake and apply the initial snapshot
            send_position(5.0f, 1.5f, 6.0f);
            pump(15);
            send_position(14.0f, 1.5f, 18.0f);
            pump(15);

            bool avatar_found = false;
            bool avatar_follows = false;
            bool local_id_ok = false;
            for (auto [entity, avatar] : play_reg.view<const crumblt::ecs::Avatar>().each()) {
                (void)avatar;
                avatar_found = true;
                if (const auto* tf = play_reg.try_get<crumblt::ecs::Transform>(entity)) {
                    avatar_follows = std::fabs(tf->position.x - 14.0f) < 1e-3f &&
                                     std::fabs(tf->position.z - 18.0f) < 1e-3f;
                }
                local_id_ok = static_cast<uint32_t>(entity) == play_session.my_avatar_id;
            }
            stop_play_mode(play_session, &play_reg);
            std::cout << "[Studio] Play Mode local avatar: spawned="
                      << (avatar_found ? "ok" : "FAIL")
                      << ", follows_input=" << (avatar_follows ? "ok" : "FAIL")
                      << ", local_id=" << (local_id_ok ? "ok" : "FAIL") << ".\n";
        }

        // Verify static colliders + player-capsule physics: Studio edit mode
        // leaves authored transforms untouched, Play Mode keeps placed props
        // static while the server-simulated player capsule falls/lands on the
        // baseplate, capsule-vs-AABB blocks walls and ceilings with grounded
        // state, and Stop restores the edit scene.
        {
            crumblt::Registry gravity_reg;
            crumblt::WorldSnapshot::create_default().apply_to(gravity_reg);
            const entt::entity probe = gravity_reg.create();
            gravity_reg.emplace<crumblt::ecs::Name>(probe, "Static Collider Probe");
            gravity_reg.emplace<crumblt::ecs::Transform>(
                probe, crumblt::math::Vec3(2.0f, 5.0f, 2.0f),
                crumblt::math::Quat::identity(), crumblt::math::Vec3(1.0f, 1.0f, 1.0f));
            gravity_reg.emplace<crumblt::ecs::Mesh>(
                probe, "models/primitive_cube.obj", "materials/default.mat");
            gravity_reg.emplace<crumblt::ecs::BoxCollider>(probe);

            const bool edit_unchanged =
                std::fabs(gravity_reg.get<crumblt::ecs::Transform>(probe).position.y - 5.0f) < 1e-4f;

            PlaySession gravity_session;
            start_play_mode(gravity_session, gravity_reg);

            auto pump = [&](int iterations) {
                for (int i = 0; i < iterations; ++i) {
                    if (gravity_session.client_host) {
                        ENetEvent ev;
                        while (enet_host_service(gravity_session.client_host, &ev, 0) > 0) {
                            if (ev.type == ENET_EVENT_TYPE_CONNECT) {
                                gravity_session.client_connected = true;
                            } else if (ev.type == ENET_EVENT_TYPE_RECEIVE) {
                                std::string payload(reinterpret_cast<char*>(ev.packet->data),
                                                    ev.packet->dataLength);
                                while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                                enet_packet_destroy(ev.packet);
                                crumblt::WorldSnapshot incoming;
                                if (crumblt::WorldSnapshot::from_json(payload, incoming)) {
                                    incoming.apply_to(gravity_reg);
                                }
                            } else if (ev.type == ENET_EVENT_TYPE_DISCONNECT) {
                                gravity_session.client_connected = false;
                                gravity_session.server_peer = nullptr;
                            }
                        }
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            };
            auto send_gravity_position = [&](float x, float y, float z) {
                std::ostringstream ss;
                ss << "{\"type\":\"player_input\",\"position\":[" << x << "," << y << "," << z << "]}";
                const std::string j = ss.str();
                ENetPacket* p = enet_packet_create(j.data(), j.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                enet_peer_send(gravity_session.server_peer, 0, p);
                enet_host_flush(gravity_session.client_host);
            };

            pump(30);
            send_gravity_position(0.0f, 6.0f, 0.0f);
            bool player_fell = false;
            bool player_landed = false;
            bool player_grounded = false;
            float last_y = 6.0f;
            for (int i = 0; i < 180; ++i) {
                pump(1);
                for (auto [entity, avatar] : gravity_reg.view<const crumblt::ecs::Avatar>().each()) {
                if (const auto* tf = gravity_reg.try_get<crumblt::ecs::Transform>(entity)) {
                    if (tf->position.y < last_y - 1e-4f) player_fell = true;
                    last_y = tf->position.y;
                    if (std::fabs(tf->position.y - crumblt::physics::kPlayerGroundY) < 0.02f &&
                        avatar.is_grounded) {
                        player_landed = true;
                        player_grounded = avatar.is_grounded;
                    }
                }
            }
                if (player_landed) break;
            }
            bool prop_static = false;
            if (const auto* tf = gravity_reg.try_get<crumblt::ecs::Transform>(probe)) {
                prop_static = std::fabs(tf->position.y - 5.0f) < 1e-4f;
            } else {
                prop_static = true; // removed from registry would also mean it was not simulated/moved
            }

            stop_play_mode(gravity_session, &gravity_reg);
            const bool restored = gravity_reg.valid(probe) &&
                std::fabs(gravity_reg.get<crumblt::ecs::Transform>(probe).position.y - 5.0f) < 1e-4f;

            // Shared capsule-vs-AABB checks (same core used by server/client/Studio).
            using crumblt::physics::AABB;
            using crumblt::physics::PlayerBody;
            const crumblt::math::Vec3 gravity = crumblt::physics::kDefaultGravity;
            const AABB floor{{-10.0f, -1.0f, -10.0f}, {10.0f, 0.0f, 10.0f}};
            const AABB wall{{1.0f, 0.0f, -10.0f}, {2.0f, 3.0f, 10.0f}};
            const AABB ceiling{{-10.0f, 3.0f, -10.0f}, {10.0f, 4.0f, 10.0f}};
            const std::vector<AABB> floor_only{floor};
            const float radius = crumblt::physics::kCapsuleRadius;
            const float height = crumblt::physics::kCapsuleHeight;

            PlayerBody core_body;
            crumblt::math::Vec3 core_pos(0.0f, 4.0f, 0.0f);
            bool core_fell = false;
            for (int i = 0; i < 100; ++i) {
                const float prev_y = core_pos.y;
                crumblt::physics::step_player(core_body, core_pos, gravity, 0.05f, false, floor_only);
                if (core_pos.y < prev_y - 1e-4f) core_fell = true;
            }
            const bool core_landed = core_fell && core_body.grounded &&
                std::fabs(core_pos.y - crumblt::physics::kPlayerGroundY) < 1e-3f;

            PlayerBody jump_body;
            jump_body.grounded = true;
            crumblt::math::Vec3 jump_pos(0.0f, crumblt::physics::kPlayerGroundY, 0.0f);
            crumblt::physics::step_player(jump_body, jump_pos, gravity, 0.05f, true, floor_only);
            const bool jump_airborne = jump_pos.y > crumblt::physics::kPlayerGroundY + 1e-4f &&
                                       !jump_body.grounded;
            for (int i = 0; i < 100; ++i) {
                crumblt::physics::step_player(jump_body, jump_pos, gravity, 0.05f, false, floor_only);
            }
            const bool jump_grounded = jump_airborne && jump_body.grounded &&
                std::fabs(jump_pos.y - crumblt::physics::kPlayerGroundY) < 1e-3f;

            const std::vector<AABB> wall_colliders{floor, wall};
            PlayerBody wall_body;
            wall_body.grounded = true;
            crumblt::math::Vec3 wall_pos(0.0f, crumblt::physics::kPlayerGroundY, 0.0f);
            for (int i = 0; i < 20; ++i) {
                crumblt::physics::step_player(wall_body, wall_pos, gravity, 0.05f, false,
                                              wall_colliders, crumblt::math::Vec3(0.4f, 0.0f, 0.0f));
            }
            const bool wall_blocked = std::fabs(wall_pos.x - (1.0f - radius)) < 1e-3f &&
                                      std::fabs(wall_pos.y - crumblt::physics::kPlayerGroundY) < 1e-3f;

            const std::vector<AABB> ceil_colliders{floor, ceiling};
            PlayerBody ceil_body;
            ceil_body.grounded = true;
            crumblt::math::Vec3 ceil_pos(0.0f, crumblt::physics::kPlayerGroundY, 0.0f);
            float max_top = 0.0f;
            bool ceiling_hit = false;
            crumblt::physics::step_player(ceil_body, ceil_pos, gravity, 0.05f, true, ceil_colliders);
            for (int i = 0; i < 60; ++i) {
                crumblt::physics::step_player(ceil_body, ceil_pos, gravity, 0.05f, false, ceil_colliders);
                max_top = std::max(max_top, ceil_pos.y + height * 0.5f);
                if (std::fabs(ceil_pos.y - (3.0f - height * 0.5f)) < 1e-3f) ceiling_hit = true;
            }
            const bool ceiling_blocked = ceiling_hit && max_top <= 3.0f + 1e-3f;

            std::cout << "[Studio] Play Mode gravity: edit_unchanged="
                      << (edit_unchanged ? "ok" : "FAIL")
                      << ", prop_static=" << (prop_static ? "ok" : "FAIL")
                      << ", player_fell=" << (player_fell ? "ok" : "FAIL")
                      << ", player_landed=" << ((player_landed && player_grounded) ? "ok" : "FAIL")
                      << ", restored=" << (restored ? "ok" : "FAIL") << ".\n";
            std::cout << "[Studio] Capsule physics: fall=" << (core_fell ? "ok" : "FAIL")
                      << ", land=" << (core_landed ? "ok" : "FAIL")
                      << ", grounded=" << (jump_grounded ? "ok" : "FAIL")
                      << ", wall=" << (wall_blocked ? "ok" : "FAIL")
                      << ", ceiling=" << (ceiling_blocked ? "ok" : "FAIL") << ".\n";
        }

        // Verify scripts/ folder autoload: drop-in modules run at Play Mode
        // startup without requiring a Script component on any entity.
        {
            namespace fs = std::filesystem;
            std::error_code ec;
            const fs::path scripts_dir = resolve_relative_file("scripts");
            const bool created_dir = !fs::exists(scripts_dir, ec);
            if (created_dir) fs::create_directories(scripts_dir, ec);
            const fs::path autoload_path = scripts_dir / "crumblt_autoload_smoke_test.wat";
            {
                std::ofstream wat(autoload_path, std::ios::binary | std::ios::trunc);
                wat << R"WAT((module (func (export "on_tick"))))WAT";
            }
            const auto discovered = list_autoload_script_files();
            const std::string autoload_str = autoload_path.generic_string();
            const std::string autoload_key = canonical_script_key(autoload_str);
            bool discovered_ok = false;
            for (const auto& p : discovered) {
                if (canonical_script_key(p) == autoload_key) discovered_ok = true;
            }
            crumblt::Registry autoload_reg;
            crumblt::WorldSnapshot::create_default().apply_to(autoload_reg);
            size_t script_components = 0;
            for (auto [entity, script] : autoload_reg.view<const crumblt::ecs::Script>().each()) {
                (void)entity; (void)script;
                ++script_components;
            }
            PlaySession autoload_session;
            start_play_mode(autoload_session, autoload_reg);
            std::this_thread::sleep_for(std::chrono::milliseconds(180));
            bool spec_ok = false;
            for (const auto& spec : autoload_session.script_specs) {
                if (spec.autoloaded && canonical_script_key(spec.resolved_path) == autoload_key) {
                    spec_ok = true;
                }
            }
            const uint32_t loaded = autoload_session.script_loaded_count.load();
            const bool loaded_ok = loaded == autoload_session.script_specs.size() &&
                loaded >= discovered.size() && loaded >= 1;
            const bool ticks_ok = autoload_session.script_ticks.load() > 0;
            const bool errors_ok = autoload_session.script_errors.load() == 0;
            queue_play_script_reload(autoload_session, autoload_reg);
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            const bool reload_ok = autoload_session.script_loaded_count.load() == loaded && loaded > 0;
            stop_play_mode(autoload_session, &autoload_reg);
            fs::remove(autoload_path, ec);
            if (created_dir) fs::remove(scripts_dir, ec);
            std::cout << "[Studio] scripts/ autoload (no Script components): discovery="
                      << (discovered_ok ? "ok" : "FAIL")
                      << ", component-free=" << (script_components == 0 ? "ok" : "FAIL")
                      << ", spec=" << (spec_ok ? "ok" : "FAIL")
                      << ", loaded=" << (loaded_ok ? "ok" : "FAIL")
                      << ", ticks=" << (ticks_ok ? "ok" : "FAIL")
                      << ", errors=" << (errors_ok ? "ok" : "FAIL")
                      << ", reload=" << (reload_ok ? "ok" : "FAIL") << ".\n";
        }

        // Regression: script-owned entity lifecycle. Spawned entities carry an
        // UgcOwner tag (script ID + instance generation); default reloads
        // despawn the old instance's props before init, opt-in persistence keeps
        // them tagged for tag-based re-acquisition, and cross-script
        // set_transform is rejected.
        {
            namespace fs = std::filesystem;
            std::error_code ec;
            const fs::path scripts_dir = resolve_relative_file("scripts");
            const bool created_dir = !fs::exists(scripts_dir, ec);
            if (created_dir) fs::create_directories(scripts_dir, ec);

            const fs::path lifecycle_path = scripts_dir / "crumblt_owner_lifecycle_test.wat";
            const fs::path trap_path = scripts_dir / "crumblt_owner_trap_test.wat";
            const fs::path setter_path = scripts_dir / "crumblt_owner_setter_test.wat";
            const std::string owner_rel = "scripts/" + lifecycle_path.filename().string();
            const std::string trap_rel = "scripts/" + trap_path.filename().string();

            {
                std::ofstream wat(lifecycle_path, std::ios::binary | std::ios::trunc);
                wat << R"WAT((module
  (import "env" "spawn_prop" (func $spawn_prop (param i32 f32 f32 f32) (result i32)))
  (import "env" "get_owned_count" (func $get_owned_count (result i32)))
  (import "env" "get_owned_entity" (func $get_owned_entity (param i32) (result i32)))
  (import "env" "set_transform" (func $set_transform (param i32 f32 f32 f32)))
  (func (export "init")
    call $get_owned_count
    i32.eqz
    if
      i32.const 1
      f32.const 2.0
      f32.const 2.0
      f32.const 2.0
      call $spawn_prop
      drop
    end
  )
  (func (export "on_tick")
    call $get_owned_count
    i32.const 0
    i32.gt_s
    if
      i32.const 0
      call $get_owned_entity
      f32.const 4.0
      f32.const 2.0
      f32.const 2.0
      call $set_transform
    end
  )
))WAT";
            }
            {
                std::ofstream wat(setter_path, std::ios::binary | std::ios::trunc);
                wat << R"WAT((module
  (import "env" "set_transform" (func $set_transform (param i32 f32 f32 f32)))
  (func (export "on_tick")
    i32.const 500
    f32.const 99.0
    f32.const 99.0
    f32.const 99.0
    call $set_transform
  )
))WAT";
            }

            const std::string owner_key = canonical_script_key(lifecycle_path.generic_string());
            const std::string trap_key = canonical_script_key(trap_path.generic_string());
            const std::string manifest_file = (scripts_dir / "script_manifest.json").generic_string();
            std::string original_manifest;
            bool had_manifest = false;
            {
                std::ifstream in(manifest_file, std::ios::binary);
                if (in.is_open()) {
                    had_manifest = true;
                    original_manifest.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                }
            }
            auto write_manifest_override = [&](const std::string& persist_path) {
                std::ofstream mf(manifest_file, std::ios::binary | std::ios::trunc);
                mf << "{\n  \"script\": \"scripts/demo_ugc.wat\",\n"
                   << "  \"capabilities\": [\"spawn_prop\", \"set_transform\", \"identity\", \"read_transform\"],\n"
                   << "  \"persist_across_reload\": false";
                if (!persist_path.empty()) {
                    mf << ",\n  \"persist_overrides\": { \"" << persist_path << "\": true }";
                }
                mf << "\n}\n";
            };

            // 1) Ownership enforcement at the sandbox boundary.
            bool own_ok = false, cross_denied = false, own_move_ok = false;
            {
                crumblt::Registry owner_reg;
                crumblt::RoomState owner_room;
                std::unordered_map<uint32_t, entt::entity> owner_ids;
                uint32_t owner_next_id = 500;
                std::vector<uint32_t> owner_users;
                std::unordered_set<std::string> owner_caps = {"spawn_prop", "set_transform", "identity", "read_transform"};
                crumblt::wasm::WasmSandbox a, b;
                bool init_a = a.init(&owner_room, 50000, 16 * 1024 * 1024, &owner_reg, &owner_ids,
                                     &owner_next_id, &owner_caps, &owner_users, "owner-a", 1, false, 0, 256) &&
                              a.load_file(lifecycle_path.generic_string(), "owner_a");
                own_ok = init_a && owner_ids.count(500) != 0 &&
                         owner_reg.try_get<crumblt::ecs::UgcOwner>(owner_ids[500]) != nullptr &&
                         owner_reg.try_get<crumblt::ecs::UgcOwner>(owner_ids[500])->script_id == "owner-a";
                bool init_b = b.init(&owner_room, 50000, 16 * 1024 * 1024, &owner_reg, &owner_ids,
                                     &owner_next_id, &owner_caps, &owner_users, "owner-b", 1, false, 0, 256) &&
                              b.load_file(setter_path.generic_string(), "owner_b");
                bool b_failed = init_b && !b.execute_on_tick(5000);
                float x_after_cross = -1.0f;
                if (owner_ids.count(500) && owner_reg.valid(owner_ids[500])) {
                    if (auto* tf = owner_reg.try_get<crumblt::ecs::Transform>(owner_ids[500])) x_after_cross = tf->position.x;
                }
                cross_denied = b_failed && std::fabs(x_after_cross - 2.0f) < 1e-4f;
                bool a_tick = a.execute_on_tick(5000);
                float x_after_own = -1.0f;
                if (owner_ids.count(500) && owner_reg.valid(owner_ids[500])) {
                    if (auto* tf = owner_reg.try_get<crumblt::ecs::Transform>(owner_ids[500])) x_after_own = tf->position.x;
                }
                own_move_ok = a_tick && std::fabs(x_after_own - 4.0f) < 1e-4f;
                a.despawn_owned_entities();
                b.despawn_owned_entities();
            }
            // Keep the trap/setter modules out of the scripts/ folder while the
            // reload + persistence scenarios run, so their intentional failures
            // don't pollute the per-session error counts under test.
            fs::remove(setter_path, ec);

            auto pump_play = [&](PlaySession& ps, crumblt::Registry& target, int iterations) {
                for (int i = 0; i < iterations; ++i) {
                    if (ps.client_host) {
                        ENetEvent ev;
                        while (enet_host_service(ps.client_host, &ev, 0) > 0) {
                            if (ev.type == ENET_EVENT_TYPE_RECEIVE) {
                                std::string payload(reinterpret_cast<char*>(ev.packet->data), ev.packet->dataLength);
                                while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                                enet_packet_destroy(ev.packet);
                                crumblt::WorldSnapshot incoming;
                                if (crumblt::WorldSnapshot::from_json(payload, incoming)) {
                                    incoming.apply_to(target);
                                }
                            } else if (ev.type == ENET_EVENT_TYPE_DISCONNECT) {
                                ps.client_connected = false;
                                ps.server_peer = nullptr;
                            }
                        }
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            };

            struct OwnedStats {
                size_t count{0};
                uint64_t generation{0};
                float x{0.0f};
                bool tagged{false};
            };
            auto owned_stats = [&](crumblt::Registry& reg, const std::string& key) {
                OwnedStats st;
                for (auto [entity, owner] : reg.view<const crumblt::ecs::UgcOwner>().each()) {
                    if (canonical_script_key(owner.script_id) != key) continue;
                    st.count++;
                    st.generation = owner.instance_generation;
                    st.tagged = true;
                    if (const auto* tf = reg.try_get<crumblt::ecs::Transform>(entity)) st.x = tf->position.x;
                }
                return st;
            };

            // 2) Default reload (persist_across_reload=false): old props are
            //    despawned before init; count stays 1 with a new generation.
            write_manifest_override("");
            bool default_init_ok = false, default_reload_ok = false;
            {
                crumblt::Registry reload_reg;
                crumblt::WorldSnapshot::create_default().apply_to(reload_reg);
                PlaySession reload_session;
                start_play_mode(reload_session, reload_reg);
                pump_play(reload_session, reload_reg, 45);
                OwnedStats before = owned_stats(reload_reg, owner_key);
                default_init_ok = before.count == 1 && before.tagged && before.generation == 1;
                queue_play_script_reload(reload_session, reload_reg);
                pump_play(reload_session, reload_reg, 60);
                OwnedStats after = owned_stats(reload_reg, owner_key);
                default_reload_ok = after.count == 1 && after.generation >= 2 &&
                                    reload_session.script_errors.load() == 0;
                stop_play_mode(reload_session, &reload_reg);
                std::cout << "[Studio] Script-owned reload cleanup: initial=" << (default_init_ok ? "ok" : "FAIL")
                          << ", after_reload=" << (default_reload_ok ? "ok" : "FAIL")
                          << " (count " << before.count << " -> " << after.count
                          << ", gen " << before.generation << " -> " << after.generation << ").\n";
            }

            // 3) Opt-in persistence: old entity survives reload (generation 1),
            //    new instance re-acquires it by tag and moves it without errors.
            write_manifest_override(owner_rel);
            bool persist_init_ok = false, persist_reload_ok = false;
            {
                crumblt::Registry persist_reg;
                crumblt::WorldSnapshot::create_default().apply_to(persist_reg);
                PlaySession persist_session;
                start_play_mode(persist_session, persist_reg);
                pump_play(persist_session, persist_reg, 45);
                OwnedStats before = owned_stats(persist_reg, owner_key);
                persist_init_ok = before.count == 1 && before.generation == 1;
                queue_play_script_reload(persist_session, persist_reg);
                pump_play(persist_session, persist_reg, 65);
                OwnedStats after = owned_stats(persist_reg, owner_key);
                persist_reload_ok = after.count == 1 && after.generation == 1 &&
                                    std::fabs(after.x - 4.0f) < 1e-3f &&
                                    persist_session.script_errors.load() == 0;
                stop_play_mode(persist_session, &persist_reg);
                std::cout << "[Studio] Script-owned persist across reload: initial=" << (persist_init_ok ? "ok" : "FAIL")
                          << ", kept_entity=" << (after.generation == 1 && after.count == 1 ? "ok" : "FAIL")
                          << ", reacquired=" << (std::fabs(after.x - 4.0f) < 1e-3f ? "ok" : "FAIL")
                          << ", errors=" << (persist_reload_ok ? "ok" : "FAIL")
                          << " (count " << before.count << " -> " << after.count
                          << ", gen " << before.generation << " -> " << after.generation << ").\n";
            }

            // 4) Crash/fuel trap hygiene: default policy despawns owned props;
            //    opt-in persistence leaves them orphaned-but-tagged.
            {
                std::ofstream wat(trap_path, std::ios::binary | std::ios::trunc);
                wat << R"WAT((module
  (import "env" "spawn_prop" (func $spawn_prop (param i32 f32 f32 f32) (result i32)))
  (func (export "init")
    i32.const 3
    f32.const 5.0
    f32.const 1.0
    f32.const 5.0
    call $spawn_prop
    drop
  )
  (func (export "on_tick")
    (loop $forever
      br $forever
    )
  )
))WAT";
            }
            write_manifest_override("");
            bool trap_despawn_ok = false, trap_persist_ok = false;
            {
                crumblt::Registry trap_reg;
                crumblt::WorldSnapshot::create_default().apply_to(trap_reg);
                PlaySession trap_session;
                start_play_mode(trap_session, trap_reg);
                pump_play(trap_session, trap_reg, 55);
                OwnedStats st = owned_stats(trap_reg, trap_key);
                trap_despawn_ok = st.count == 0 && trap_session.script_errors.load() > 0;
                stop_play_mode(trap_session, &trap_reg);
            }
            write_manifest_override(trap_rel);
            {
                crumblt::Registry trap_reg;
                crumblt::WorldSnapshot::create_default().apply_to(trap_reg);
                PlaySession trap_session;
                start_play_mode(trap_session, trap_reg);
                pump_play(trap_session, trap_reg, 55);
                OwnedStats st = owned_stats(trap_reg, trap_key);
                trap_persist_ok = st.count == 1 && st.tagged && trap_session.script_errors.load() > 0;
                stop_play_mode(trap_session, &trap_reg);
            }
            std::cout << "[Studio] Script-owned trap hygiene: default_despawn="
                      << (trap_despawn_ok ? "ok" : "FAIL")
                      << ", persist_orphan_tagged=" << (trap_persist_ok ? "ok" : "FAIL") << ".\n";

            std::cout << "[Studio] Streamlined ownership checks: owner_tag=" << (own_ok ? "ok" : "FAIL")
                      << ", cross_script_denied=" << (cross_denied ? "ok" : "FAIL")
                      << ", own_transform=" << (own_move_ok ? "ok" : "FAIL") << ".\n";

            // Restore manifest + remove temp scripts.
            if (had_manifest) {
                std::ofstream out(manifest_file, std::ios::binary | std::ios::trunc);
                out << original_manifest;
            } else {
                fs::remove(manifest_file, ec);
            }
            fs::remove(lifecycle_path, ec);
            fs::remove(trap_path, ec);
            fs::remove(setter_path, ec);
            if (created_dir) {
                fs::remove_all(scripts_dir, ec);
            }
        }

        // Regression: room entities with versioned IDs (including one occupying
        // avatar index 888) must round-trip without duplication and must not
        // collide with the chosen avatar entity ID.
        {
            crumblt::WorldSnapshot collision_snap = crumblt::WorldSnapshot::create_default();
            crumblt::EntitySnapshot collided;
            collided.id = (3u << 20) | 888u;
            collided.has_name = true;
            collided.name = crumblt::ecs::Name("Collision Prop");
            collided.has_transform = true;
            collided.transform = crumblt::ecs::Transform(crumblt::math::Vec3(0.0f, 0.5f, 0.0f));
            collision_snap.entities.push_back(collided);

            const uint32_t chosen = choose_avatar_entity_id(collision_snap);
            crumblt::Registry collision_reg;
            collision_snap.apply_to(collision_reg);
            collision_snap.apply_to(collision_reg);
            const bool stable =
                collision_reg.storage<crumblt::ecs::Transform>().size() == 2 &&
                collision_reg.valid(static_cast<entt::entity>(collided.id));
            const bool no_collision = chosen == 889u;
            std::cout << "[Studio] Versioned entity ID collision guard: IDs="
                      << (stable ? "ok" : "FAIL")
                      << ", avatar-id=" << (no_collision ? "ok" : "FAIL") << ".\n";
        }

        // Verify entity authoring operations: add -> rename -> duplicate -> delete.
        {
            const size_t before = registry.storage<crumblt::ecs::Transform>().size();
            entt::entity added = create_named_entity(registry, next_entity_name(registry),
                                                     crumblt::math::Vec3{3.0f, 0.5f, 3.0f});
            rename_entity(registry, added, "Smoke Test Entity");
            const bool renamed_ok =
                registry.try_get<crumblt::ecs::Name>(added) != nullptr &&
                registry.try_get<crumblt::ecs::Name>(added)->value == "Smoke Test Entity";

            entt::entity copy = duplicate_entity(registry, added);
            const bool duplicate_ok =
                copy != entt::null && registry.valid(copy) &&
                registry.try_get<crumblt::ecs::Transform>(copy) != nullptr &&
                registry.try_get<crumblt::ecs::Name>(copy) != nullptr;

            delete_entity(registry, added);
            delete_entity(registry, copy);
            const size_t after = registry.storage<crumblt::ecs::Transform>().size();
            std::cout << "[Studio] Entity ops: add/rename=" << (renamed_ok ? "ok" : "FAIL")
                      << ", duplicate=" << (duplicate_ok ? "ok" : "FAIL")
                      << ", delete=" << (after == before ? "ok" : "FAIL")
                      << " (" << before << " -> " << after << " entities).\n";
        }

        // Verify creator-facing names survive snapshot serialization.
        {
            crumblt::WorldSnapshot captured = crumblt::WorldSnapshot::capture(registry, 0, "NameRoundTrip");
            crumblt::WorldSnapshot reparsed;
            bool name_roundtrip = false;
            if (crumblt::WorldSnapshot::from_json(captured.to_json(), reparsed)) {
                for (const auto& e : reparsed.entities) {
                    if (e.has_name && e.name.value == "Baseplate") {
                        name_roundtrip = true;
                        break;
                    }
                }
            }
            std::cout << "[Studio] Entity name snapshot round-trip: "
                      << (name_roundtrip ? "ok" : "FAIL") << ".\n";
        }

        // Verify gizmo matrix composition/decomposition and Euler angle editing.
        {
            const crumblt::math::Vec3 position(1.5f, -2.25f, 3.75f);
            const crumblt::math::Vec3 euler(30.0f, 45.0f, -60.0f);
            const crumblt::math::Quat rotation = euler_deg_to_quat(euler);
            const crumblt::math::Vec3 scale(1.5f, 2.0f, 0.5f);

            const Mat4 matrix = mat4_from_trs(position, rotation, scale);
            crumblt::math::Vec3 out_position, out_scale;
            crumblt::math::Quat out_rotation;
            mat4_to_trs(matrix, out_position, out_rotation, out_scale);
            const Mat4 rebuilt = mat4_from_trs(out_position, out_rotation, out_scale);

            float matrix_error = 0.0f;
            for (int i = 0; i < 16; ++i) {
                matrix_error = std::max(matrix_error, std::fabs(matrix.m[i] - rebuilt.m[i]));
            }
            const crumblt::math::Vec3 euler_back = quat_to_euler_deg(rotation);
            const float euler_error = std::max({
                std::fabs(euler.x - euler_back.x),
                std::fabs(euler.y - euler_back.y),
                std::fabs(euler.z - euler_back.z)
            });
            const bool matrix_ok = matrix_error < 1e-3f &&
                (out_position - position).length() < 1e-3f &&
                (out_scale - scale).length() < 1e-3f;
            const bool euler_ok = euler_error < 1e-2f;
            std::cout << "[Studio] Gizmo matrix/Euler round-trip: matrix="
                      << (matrix_ok ? "ok" : "FAIL")
                      << ", euler=" << (euler_ok ? "ok" : "FAIL") << ".\n";
        }

        // Verify viewport mouse picking selects the entity under the cursor.
        {
            crumblt::Registry pick_reg;
            crumblt::WorldSnapshot::create_default().apply_to(pick_reg);

            Camera pick_camera;
            pick_camera.pos = crumblt::math::Vec3(0.0f, 10.0f, 5.0f);
            pick_camera.target = crumblt::math::Vec3(0.0f, 0.0f, 0.0f);
            ViewportRect pick_viewport;
            pick_viewport.x = 0.0f;
            pick_viewport.y = 0.0f;
            pick_viewport.width = 800.0f;
            pick_viewport.height = 600.0f;
            pick_viewport.valid = true;

            AssetCache pick_cache;
            const entt::entity hit = pick_entity_under_mouse(
                pick_reg, pick_cache, pick_camera, pick_viewport, ImVec2(400.0f, 300.0f));
            const auto* hit_name = (hit != entt::null)
                ? pick_reg.try_get<crumblt::ecs::Name>(hit)
                : nullptr;
            const bool hit_ok = hit_name && hit_name->value == "Baseplate";

            Camera empty_camera;
            empty_camera.pos = crumblt::math::Vec3(60.0f, 10.0f, 5.0f);
            empty_camera.target = crumblt::math::Vec3(60.0f, 0.0f, 0.0f);
            const entt::entity miss = pick_entity_under_mouse(
                pick_reg, pick_cache, empty_camera, pick_viewport, ImVec2(400.0f, 300.0f));

            // Rotated / scaled entities remain pickable through their oriented bounds.
            entt::entity rotated = create_named_entity(pick_reg, "Rotated Target",
                crumblt::math::Vec3(-8.0f, 1.0f, 0.0f));
            auto& rotated_tf = pick_reg.get<crumblt::ecs::Transform>(rotated);
            rotated_tf.rotation = euler_deg_to_quat(crumblt::math::Vec3(0.0f, 45.0f, 0.0f));
            rotated_tf.scale = crumblt::math::Vec3(2.0f, 1.0f, 1.0f);
            Camera rotated_camera;
            rotated_camera.pos = crumblt::math::Vec3(-8.0f, 1.0f, 8.0f);
            rotated_camera.target = crumblt::math::Vec3(-8.0f, 1.0f, 0.0f);
            const entt::entity rotated_hit = pick_entity_under_mouse(
                pick_reg, pick_cache, rotated_camera, pick_viewport, ImVec2(400.0f, 300.0f));
            const bool rotated_ok = rotated_hit == rotated;

            std::cout << "[Studio] Viewport mouse picking: hit=" << (hit_ok ? "ok" : "FAIL")
                      << ", miss=" << (miss == entt::null ? "ok" : "FAIL")
                      << ", oriented=" << (rotated_ok ? "ok" : "FAIL") << ".\n";
        }

        // Verify free-look rotates in place around the camera position.
        {
            Camera look_camera;
            look_camera.pos = crumblt::math::Vec3(1.0f, 2.0f, 3.0f);
            look_camera.target = look_camera.pos + crumblt::math::Vec3(0.0f, 0.0f, -10.0f);
            const crumblt::math::Vec3 pos_before = look_camera.pos;
            camera_free_look(look_camera, 100.0f, 0.0f);
            const crumblt::math::Vec3 look = (look_camera.target - look_camera.pos).normalized();
            const bool fixed_ok = (look_camera.pos - pos_before).length() < 1e-5f;
            const bool right_ok = look.x > 0.4f && look.z < -0.8f;
            const bool dist_ok = std::fabs((look_camera.target - look_camera.pos).length() - 10.0f) < 1e-3f;

            Camera pitch_camera;
            pitch_camera.pos = crumblt::math::Vec3(0.0f, 0.0f, 0.0f);
            pitch_camera.target = crumblt::math::Vec3(0.0f, 0.0f, -10.0f);
            camera_free_look(pitch_camera, 0.0f, -100.0f);
            const bool up_ok = ((pitch_camera.target - pitch_camera.pos).normalized()).y > 0.4f;
            std::cout << "[Studio] Free-look camera: fixed=" << (fixed_ok ? "ok" : "FAIL")
                      << ", right=" << (right_ok ? "ok" : "FAIL")
                      << ", distance=" << (dist_ok ? "ok" : "FAIL")
                      << ", up=" << (up_ok ? "ok" : "FAIL") << ".\n";
        }

        // Verify full five-component data survives save/load (inspector edits persist).
        {
            crumblt::WorldSnapshot snap;
            snap.room_name = "InspectorRoundTrip";
            crumblt::EntitySnapshot entity;
            entity.id = 42;
            entity.has_name = true;
            entity.name = crumblt::ecs::Name("Edited Entity");
            entity.has_transform = true;
            entity.transform = crumblt::ecs::Transform(
                crumblt::math::Vec3(1.0f, 2.0f, 3.0f),
                euler_deg_to_quat(crumblt::math::Vec3(10.0f, 20.0f, 30.0f)),
                crumblt::math::Vec3(1.0f, 1.0f, 1.0f));
            entity.has_mesh = true;
            entity.mesh = crumblt::ecs::Mesh("models/Custom \"Prop\".obj", "materials/custom.mat");
            entity.mesh.is_visible = false;
            entity.mesh.cast_shadows = false;
            entity.has_collider = true;
            entity.collider = crumblt::ecs::BoxCollider(
                crumblt::math::Vec3(0.0f, 0.25f, 0.0f), crumblt::math::Vec3(0.75f, 0.5f, 0.75f), true);
            entity.has_avatar = true;
            entity.avatar = crumblt::ecs::Avatar("user-7", "Creator", 7);
            entity.avatar.eye_height = 1.8f;
            entity.avatar.is_grounded = false;
            entity.has_script = true;
            entity.script = crumblt::ecs::Script("scripts/test.wat", 12345ULL);
            entity.script.script_source = "(module\n  (func \"hi\"))";
            entity.script.is_active = false;
            entity.script.tick_interval = 3;
            entity.has_space = true;
            entity.space = crumblt::ecs::Space("space_custom", "Custom Zone");
            entity.space.gravity = crumblt::math::Vec3(0.0f, -3.5f, 0.0f);
            entity.space.bounds_min = crumblt::math::Vec3(-5.0f, -1.0f, -5.0f);
            entity.space.bounds_max = crumblt::math::Vec3(5.0f, 9.0f, 5.0f);
            entity.space.max_occupants = 12;
            snap.entities.push_back(entity);

            crumblt::WorldSnapshot parsed;
            const bool parsed_ok = crumblt::WorldSnapshot::from_json(snap.to_json(), parsed) &&
                                   parsed.entities.size() == 1;
            bool components_ok = false;
            if (parsed_ok) {
                const auto& e = parsed.entities[0];
                components_ok =
                    e.has_name && e.name.value == "Edited Entity" &&
                    e.has_mesh && e.mesh.mesh_asset == "models/Custom \"Prop\".obj" &&
                    e.mesh.material_id == "materials/custom.mat" &&
                    !e.mesh.is_visible && !e.mesh.cast_shadows &&
                    e.has_collider && e.collider.is_static &&
                    std::fabs(e.collider.center.y - 0.25f) < 1e-4f &&
                    std::fabs(e.collider.half_extents.x - 0.75f) < 1e-4f &&
                    std::fabs(e.collider.half_extents.z - 0.75f) < 1e-4f &&
                    e.has_avatar && e.avatar.user_id == "user-7" && e.avatar.username == "Creator" &&
                    e.avatar.peer_id == 7 && std::fabs(e.avatar.eye_height - 1.8f) < 1e-4f &&
                    !e.avatar.is_grounded &&
                    e.has_script && e.script.module_path == "scripts/test.wat" &&
                    e.script.script_source == "(module\n  (func \"hi\"))" &&
                    e.script.fuel_limit == 12345ULL && !e.script.is_active &&
                    e.script.tick_interval == 3 &&
                    e.has_space && e.space.space_id == "space_custom" && e.space.name == "Custom Zone" &&
                    std::fabs(e.space.gravity.y + 3.5f) < 1e-4f &&
                    std::fabs(e.space.bounds_min.x + 5.0f) < 1e-4f &&
                    std::fabs(e.space.bounds_max.y - 9.0f) < 1e-4f &&
                    e.space.max_occupants == 12;
            }
            std::cout << "[Studio] Five-component snapshot round-trip: "
                      << (components_ok ? "ok" : "FAIL") << ".\n";
        }

        // Verify glTF + PNG asset import, placement, picking, and persistence.
        {
            namespace fs = std::filesystem;
            const fs::path temp_root = fs::temp_directory_path() / "crumblt_studio_assets_smoke";
            std::error_code ec;
            fs::remove_all(temp_root, ec);
            fs::create_directories(temp_root / "src", ec);
            fs::create_directories(temp_root / "dst", ec);

            // 1x1 red RGBA PNG fixture.
            static const unsigned char kPng[] = {
                0x89,0x50,0x4e,0x47,0x0d,0x0a,0x1a,0x0a,0x00,0x00,0x00,0x0d,0x49,0x48,0x44,0x52,
                0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01,0x08,0x06,0x00,0x00,0x00,0x1f,0x15,0xc4,
                0x89,0x00,0x00,0x00,0x0d,0x49,0x44,0x41,0x54,0x78,0x9c,0x63,0xf8,0xcf,0xc0,0xf0,
                0x1f,0x00,0x05,0x00,0x01,0xff,0x89,0x99,0x3d,0x1d,0x00,0x00,0x00,0x00,0x49,0x45,
                0x4e,0x44,0xae,0x42,0x60,0x82
            };
            {
                std::ofstream f(temp_root / "src" / "fixture.png", std::ios::binary);
                f.write(reinterpret_cast<const char*>(kPng), sizeof(kPng));
            }

            // Interleaved quad: 4 vertices (pos, normal, uv) + 6 uint16 indices.
            const float vertex_data[] = {
                -1.0f, -0.5f, -1.0f,  0.0f, 1.0f, 0.0f,  0.0f, 1.0f,
                 1.0f, -0.5f, -1.0f,  0.0f, 1.0f, 0.0f,  1.0f, 1.0f,
                 1.0f, -0.5f,  1.0f,  0.0f, 1.0f, 0.0f,  1.0f, 0.0f,
                -1.0f, -0.5f,  1.0f,  0.0f, 1.0f, 0.0f,  0.0f, 0.0f
            };
            const uint16_t index_data[] = {0, 1, 2, 0, 2, 3};
            {
                std::ofstream f(temp_root / "src" / "fixture.bin", std::ios::binary);
                f.write(reinterpret_cast<const char*>(vertex_data), sizeof(vertex_data));
                f.write(reinterpret_cast<const char*>(index_data), sizeof(index_data));
            }
            const std::string gltf_json = R"JSON({
              "asset": {"version": "2.0"},
              "scene": 0,
              "scenes": [{"nodes": [0]}],
              "nodes": [{"mesh": 0, "name": "QuadNode"}],
              "meshes": [{"name": "Quad", "primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2}, "indices": 3, "material": 0}]}],
              "materials": [{"name": "Mat", "pbrMetallicRoughness": {"baseColorFactor": [1, 1, 1, 1], "baseColorTexture": {"index": 0}}}],
              "textures": [{"source": 0}],
              "images": [{"uri": "fixture.png"}],
              "buffers": [{"uri": "fixture.bin", "byteLength": 140}],
              "bufferViews": [
                {"buffer": 0, "byteOffset": 0, "byteLength": 128, "byteStride": 32},
                {"buffer": 0, "byteOffset": 128, "byteLength": 12}
              ],
              "accessors": [
                {"bufferView": 0, "byteOffset": 0, "componentType": 5126, "count": 4, "type": "VEC3"},
                {"bufferView": 0, "byteOffset": 12, "componentType": 5126, "count": 4, "type": "VEC3"},
                {"bufferView": 0, "byteOffset": 24, "componentType": 5126, "count": 4, "type": "VEC2"},
                {"bufferView": 1, "byteOffset": 0, "componentType": 5123, "count": 6, "type": "SCALAR"}
              ]
            })JSON";
            {
                std::ofstream f(temp_root / "src" / "fixture.gltf");
                f << gltf_json;
            }

            // GLB single-triangle fixture (embedded BIN chunk).
            {
                const std::string glb_json =
                    R"JSON({"asset":{"version":"2.0"},"buffers":[{"byteLength":36}],"bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36}],"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"}],"meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}],"nodes":[{"mesh":0}],"scenes":[{"nodes":[0]}],"scene":0})JSON";
                std::vector<unsigned char> json_chunk(glb_json.begin(), glb_json.end());
                while (json_chunk.size() % 4 != 0) json_chunk.push_back(' ');
                const float tri[] = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
                std::vector<unsigned char> bin_chunk(sizeof(tri));
                std::memcpy(bin_chunk.data(), tri, sizeof(tri));
                while (bin_chunk.size() % 4 != 0) bin_chunk.push_back(0);
                const uint32_t total = static_cast<uint32_t>(12 + 8 + json_chunk.size() + 8 + bin_chunk.size());
                const uint32_t version = 2;
                const uint32_t json_len = static_cast<uint32_t>(json_chunk.size());
                const uint32_t json_type = 0x4E4F534A;
                const uint32_t bin_len = static_cast<uint32_t>(bin_chunk.size());
                const uint32_t bin_type = 0x004E4942;
                std::ofstream f(temp_root / "src" / "triangle.glb", std::ios::binary);
                f.write("glTF", 4);
                f.write(reinterpret_cast<const char*>(&version), 4);
                f.write(reinterpret_cast<const char*>(&total), 4);
                f.write(reinterpret_cast<const char*>(&json_len), 4);
                f.write(reinterpret_cast<const char*>(&json_type), 4);
                f.write(reinterpret_cast<const char*>(json_chunk.data()), static_cast<std::streamsize>(json_chunk.size()));
                f.write(reinterpret_cast<const char*>(&bin_len), 4);
                f.write(reinterpret_cast<const char*>(&bin_type), 4);
                f.write(reinterpret_cast<const char*>(bin_chunk.data()), static_cast<std::streamsize>(bin_chunk.size()));
            }

            const fs::path assets_root = temp_root / "dst";
            std::string model_asset, texture_asset, error;
            const bool model_imported = crumblt::assets::import_model_to_assets(
                (temp_root / "src" / "fixture.gltf").generic_string(), assets_root.generic_string(),
                model_asset, error);
            const bool deps_copied =
                fs::exists(assets_root / "models" / "fixture" / "fixture.gltf") &&
                fs::exists(assets_root / "models" / "fixture" / "fixture.bin") &&
                fs::exists(assets_root / "models" / "fixture" / "fixture.png");
            crumblt::assets::ModelData loaded_model;
            const bool model_loaded = model_imported &&
                crumblt::assets::load_gltf(model_asset, loaded_model, error);
            const bool model_ok = model_loaded &&
                loaded_model.triangle_count() == 2 && loaded_model.vertex_count() == 4 &&
                loaded_model.textures.size() == 1 && loaded_model.textures[0].width == 1 &&
                loaded_model.textures[0].height == 1 &&
                loaded_model.materials.size() == 1 && loaded_model.materials[0].texture_index == 0 &&
                std::fabs(loaded_model.bounds_min.y + 0.5f) < 1e-4f &&
                std::fabs(loaded_model.bounds_max.x - 1.0f) < 1e-4f &&
                std::fabs(loaded_model.meshes[0].vertices[0].u - 0.0f) < 1e-4f &&
                std::fabs(loaded_model.meshes[0].vertices[0].v - 1.0f) < 1e-4f &&
                std::fabs(loaded_model.meshes[0].vertices[2].u - 1.0f) < 1e-4f &&
                std::fabs(loaded_model.meshes[0].vertices[2].v - 0.0f) < 1e-4f &&
                std::fabs(loaded_model.meshes[0].vertices[0].normal.y - 1.0f) < 1e-4f &&
                std::fabs(loaded_model.meshes[0].vertices[0].normal.z) < 1e-4f;

            std::string glb_asset;
            const bool glb_imported = crumblt::assets::import_model_to_assets(
                (temp_root / "src" / "triangle.glb").generic_string(), assets_root.generic_string(),
                glb_asset, error);
            crumblt::assets::ModelData glb_model;
            const bool glb_ok = glb_imported &&
                crumblt::assets::load_gltf(glb_asset, glb_model, error) &&
                glb_model.triangle_count() == 1 && glb_model.vertex_count() == 3;

            // Mirrored + non-uniformly scaled node: normals must follow the
            // inverse-transpose and stay outward even with negative determinant.
            {
                const float p = 0.70710678f;
                const float geom[] = {
                    0.0f, 0.0f, 0.0f,
                    1.0f, 0.0f, 0.0f,
                    0.0f, 1.0f, 0.0f
                };
                const float normals[] = {
                    p, p, 0.0f,
                    p, p, 0.0f,
                    p, p, 0.0f
                };
                const uint16_t nidx[] = {0, 1, 2};
                {
                    std::ofstream f(temp_root / "src" / "normals.bin", std::ios::binary);
                    f.write(reinterpret_cast<const char*>(geom), sizeof(geom));
                    f.write(reinterpret_cast<const char*>(normals), sizeof(normals));
                    f.write(reinterpret_cast<const char*>(nidx), sizeof(nidx));
                }
                const std::string normals_json = R"JSON({
                  "asset": {"version": "2.0"},
                  "scene": 0,
                  "scenes": [{"nodes": [0]}],
                  "nodes": [{"mesh": 0, "matrix": [-2,0,0,0, 0,3,0,0, 0,0,1,0, 0,0,0,1]}],
                  "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1}, "indices": 2}]}],
                  "buffers": [{"uri": "normals.bin", "byteLength": 78}],
                  "bufferViews": [
                    {"buffer": 0, "byteOffset": 0, "byteLength": 36},
                    {"buffer": 0, "byteOffset": 36, "byteLength": 36},
                    {"buffer": 0, "byteOffset": 72, "byteLength": 6}
                  ],
                  "accessors": [
                    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3"},
                    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"},
                    {"bufferView": 2, "componentType": 5123, "count": 3, "type": "SCALAR"}
                  ]
                })JSON";
                {
                    std::ofstream f(temp_root / "src" / "normals.gltf");
                    f << normals_json;
                }
                crumblt::assets::ModelData normals_model;
                const bool normals_loaded = crumblt::assets::load_gltf(
                    (temp_root / "src" / "normals.gltf").generic_string(), normals_model, error);
                const bool normals_ok = normals_loaded &&
                    normals_model.meshes.size() == 1 &&
                    normals_model.meshes[0].vertices.size() == 3 &&
                    std::fabs(normals_model.meshes[0].vertices[1].position.x + 2.0f) < 1e-4f &&
                    std::fabs(normals_model.meshes[0].vertices[2].position.y - 3.0f) < 1e-4f &&
                    std::fabs(normals_model.meshes[0].vertices[0].normal.x + 0.8320503f) < 1e-3f &&
                    std::fabs(normals_model.meshes[0].vertices[0].normal.y - 0.5547002f) < 1e-3f &&
                    std::fabs(normals_model.meshes[0].vertices[0].normal.z) < 1e-3f;
                std::cout << "[Studio] glTF mirrored normal transform: "
                          << (normals_ok ? "ok" : "FAIL") << ".\n";
            }

            const bool texture_imported = crumblt::assets::import_texture_to_assets(
                (temp_root / "src" / "fixture.png").generic_string(), assets_root.generic_string(),
                texture_asset, error);
            crumblt::assets::TextureData texture;
            const bool texture_loaded = texture_imported &&
                crumblt::assets::load_texture(texture_asset, texture, error);
            const bool texture_ok = texture_loaded && texture.width == 1 && texture.height == 1 &&
                texture.rgba.size() == 4 && texture.rgba[0] == 255 && texture.rgba[1] == 0;

            std::cout << "[Studio] Asset import (glTF/GLB/PNG): gltf="
                      << (model_ok ? "ok" : "FAIL")
                      << ", deps=" << (deps_copied ? "ok" : "FAIL")
                      << ", glb=" << (glb_ok ? "ok" : "FAIL")
                      << ", png=" << (texture_ok ? "ok" : "FAIL")
                      << (error.empty() ? "" : (" (" + error + ")")) << ".\n";

            // Placement rests the model on the ground and persists asset paths.
            crumblt::Registry model_reg;
            AssetCache model_cache;
            ProjectState model_project;
            entt::entity model_selected = entt::null;
            const entt::entity placed = place_model_entity(
                model_reg, model_cache, model_asset, crumblt::math::Vec3(3.0f, 0.0f, -2.0f),
                model_project, model_selected);
            bool placement_ok = placed != entt::null && model_selected == placed &&
                model_reg.valid(placed) && model_project.dirty;
            if (placement_ok) {
                const auto& tf = model_reg.get<crumblt::ecs::Transform>(placed);
                const auto* mesh = model_reg.try_get<crumblt::ecs::Mesh>(placed);
                const auto* name = model_reg.try_get<crumblt::ecs::Name>(placed);
                placement_ok = mesh && mesh->mesh_asset == model_asset && name && name->value == "fixture" &&
                    std::fabs(tf.position.x - 3.0f) < 1e-4f &&
                    std::fabs(tf.position.y - 0.5f) < 1e-4f &&
                    std::fabs(tf.position.z + 2.0f) < 1e-4f;
                if (placement_ok) {
                    model_reg.get<crumblt::ecs::Mesh>(placed).material_id = texture_asset;
                }
            }

            crumblt::WorldSnapshot model_snap = crumblt::WorldSnapshot::capture(model_reg, 0, "AssetSmoke");
            crumblt::WorldSnapshot model_reparsed;
            bool snapshot_ok = false;
            if (placed != entt::null && crumblt::WorldSnapshot::from_json(model_snap.to_json(), model_reparsed) &&
                model_reparsed.entities.size() == 1) {
                const auto& e = model_reparsed.entities[0];
                snapshot_ok = e.has_mesh && e.mesh.mesh_asset == model_asset &&
                    e.mesh.material_id == texture_asset;
            }

            // Picking uses the imported model's real bounds instead of a unit cube.
            AssetCache pick_model_cache;
            const entt::entity origin_model = place_model_entity(
                model_reg, pick_model_cache, model_asset, crumblt::math::Vec3(0.0f, 0.0f, 0.0f),
                model_project, model_selected);
            ViewportRect model_viewport;
            model_viewport.width = 800.0f;
            model_viewport.height = 600.0f;
            model_viewport.valid = true;
            Camera model_camera;
            model_camera.pos = crumblt::math::Vec3(0.0f, 6.0f, 0.01f);
            model_camera.target = crumblt::math::Vec3(0.0f, 0.0f, 0.0f);
            const entt::entity model_hit = pick_entity_under_mouse(
                model_reg, pick_model_cache, model_camera, model_viewport, ImVec2(400.0f, 300.0f));
            bool pick_ok = origin_model != entt::null && model_hit == origin_model;
            Camera miss_camera;
            miss_camera.pos = crumblt::math::Vec3(8.0f, 6.0f, 0.01f);
            miss_camera.target = crumblt::math::Vec3(8.0f, 0.0f, 0.0f);
            const entt::entity model_miss = pick_entity_under_mouse(
                model_reg, pick_model_cache, miss_camera, model_viewport, ImVec2(400.0f, 300.0f));
            pick_ok = pick_ok && model_miss == entt::null;

            std::cout << "[Studio] Asset placement/picking: place=" << (placement_ok ? "ok" : "FAIL")
                      << ", snapshot=" << (snapshot_ok ? "ok" : "FAIL")
                      << ", pick=" << (pick_ok ? "ok" : "FAIL") << ".\n";

            fs::remove_all(temp_root, ec);
        }

        // Verify project save/load round-trip (including restoring deleted entities).
        {
            ProjectState save_project_state;
            std::string error;
            const std::filesystem::path tmp_path =
                std::filesystem::temp_directory_path() / "crumblt_studio_project_smoke.json";
            const bool saved = save_project_to_file(save_project_state, registry, tmp_path.string(), error);

            // Remove the Baseplate entity so the load has to restore it.
            entt::entity baseplate_entity = entt::null;
            auto name_view = registry.view<const crumblt::ecs::Name>();
            for (auto [entity, name] : name_view.each()) {
                if (name.value == "Baseplate") {
                    baseplate_entity = entity;
                    break;
                }
            }
            if (baseplate_entity != entt::null) delete_entity(registry, baseplate_entity);
            const bool removed = (registry.storage<crumblt::ecs::Transform>().size() == 0);

            const bool loaded = load_project_from_file(save_project_state, registry, selected_entity,
                                                       tmp_path.string(), error);
            bool restored = (registry.storage<crumblt::ecs::Transform>().size() == 1);
            if (restored) {
                restored = false;
                auto check_view = registry.view<const crumblt::ecs::Name>();
                for (auto [entity, name] : check_view.each()) {
                    (void)entity;
                    if (name.value == "Baseplate") {
                        restored = true;
                        break;
                    }
                }
            }
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);

            std::cout << "[Studio] Project save/load: save=" << (saved ? "ok" : "FAIL")
                      << ", mutate=" << (removed ? "ok" : "FAIL")
                      << ", load/restore=" << (loaded && restored ? "ok" : "FAIL")
                      << (error.empty() ? "" : (" (" + error + ")")) << ".\n";
        }

        // Verify developer console commands, safety confirmation, JSON output, and WASM script workflow.
        {
            namespace fs = std::filesystem;
            crumblt::Registry con_reg;
            crumblt::WorldSnapshot::create_default().apply_to(con_reg);
            AssetCache con_assets;
            entt::entity con_selected = entt::null;
            PlaySession con_session;
            Camera con_camera;
            ViewportRect con_viewport;
            ProjectState con_project;
            GizmoState con_gizmo;
            entt::entity con_hovered = entt::null;
            DeveloperConsole con(con_reg, con_assets, con_selected, con_session, con_camera,
                                 con_viewport, con_project, con_gizmo, con_hovered);

            auto console_has = [&](const std::string& needle) {
                for (const auto& line : con.lines) {
                    if (line.text.find(needle) != std::string::npos) return true;
                }
                return false;
            };
            auto console_clear = [&]() { con.lines.clear(); };
            auto find_named = [&](const std::string& name) -> entt::entity {
                for (auto [entity, n] : con_reg.view<const crumblt::ecs::Name>().each()) {
                    if (n.value == name) return entity;
                }
                return entt::null;
            };

            con.execute("space");
            const bool space_ok = console_has("Main Plaza World") && console_has("Gravity:");
            console_clear();
            con.execute("entities");
            const bool entities_ok = console_has("Baseplate") && console_has("Transform");
            console_clear();
            con.execute("inspect \"Baseplate\"");
            const bool inspect_ok = console_has("Mesh:") && !console_has("Script:");
            console_clear();
            con.execute("select \"Baseplate\"");
            const bool select_ok = con_selected != entt::null &&
                entity_display_name(con_reg, con_selected) == "Baseplate" && console_has("Selected #");
            con.execute("focus \"Baseplate\"");
            const bool focus_ok = (con_camera.target - crumblt::math::Vec3(0.0f, -0.5f, 0.0f)).length() < 1e-3f;
            con.execute("gizmo rotate");
            con.execute("gizmo world");
            const bool gizmo_ok = con_gizmo.operation == ImGuizmo::ROTATE && con_gizmo.mode == ImGuizmo::WORLD;

            console_clear();
            con.execute("spawn cube \"Console Box\" 1 2 3");
            entt::entity box = find_named("Console Box");
            bool spawn_ok = box != entt::null && con_selected == box &&
                con_reg.try_get<crumblt::ecs::Mesh>(box) != nullptr;
            if (spawn_ok) {
                const auto& tf = con_reg.get<crumblt::ecs::Transform>(box);
                spawn_ok = (tf.position - crumblt::math::Vec3(1.0f, 2.0f, 3.0f)).length() < 1e-4f;
            }
            con.execute("move \"Console Box\" 4 5 6");
            bool move_ok = box != entt::null &&
                (con_reg.get<crumblt::ecs::Transform>(box).position -
                 crumblt::math::Vec3(4.0f, 5.0f, 6.0f)).length() < 1e-4f;
            con.execute("rotate \"Console Box\" 0 90 0");
            bool rotate_ok = box != entt::null &&
                DeveloperConsole::is_finite_quat(con_reg.get<crumblt::ecs::Transform>(box).rotation);
            con.execute("scale \"Console Box\" 2 2 2");
            bool scale_ok = box != entt::null &&
                (con_reg.get<crumblt::ecs::Transform>(box).scale -
                 crumblt::math::Vec3(2.0f, 2.0f, 2.0f)).length() < 1e-4f;
            con.execute("rename \"Console Box\" Renamed Box");
            box = find_named("Renamed Box");
            const bool rename_ok = box != entt::null;
            con.execute("attach \"Renamed Box\" script");
            const bool attach_ok = box != entt::null && con_reg.try_get<crumblt::ecs::Script>(box) != nullptr;
            con.execute("detach \"Renamed Box\" script");
            const bool detach_ok = box != entt::null && con_reg.try_get<crumblt::ecs::Script>(box) == nullptr;
            con.execute("delete \"Renamed Box\"");
            const bool confirm_required = box != entt::null && con_reg.valid(box) && !con.pending_command.empty();
            con.execute("confirm");
            const bool delete_ok = box != entt::null && !con_reg.valid(box) && con.pending_command.empty();

            console_clear();
            con.execute("echo --json hello");
            const bool json_ok = !con.lines.empty() &&
                con.lines.back().text.rfind("{\"command\":\"echo\"", 0) == 0 &&
                con.lines.back().text.find("\"message\":\"hello\"") != std::string::npos;

            const fs::path wat_path = fs::temp_directory_path() / "crumblt_console_tick_test.wat";
            {
                std::ofstream wat(wat_path, std::ios::binary | std::ios::trunc);
                wat << R"WAT((module
  (import "env" "set_transform" (func $set_transform (param i32 f32 f32 f32)))
  (func (export "on_tick")
    i32.const 0
    f32.const 9.0
    f32.const 8.0
    f32.const 7.0
    call $set_transform))
)WAT";
            }
            const std::string wat_str = wat_path.generic_string();
            console_clear();
            con.execute("script validate \"" + wat_str + "\"");
            const bool validate_script_ok = console_has("Validated module crumblt_console_tick_test");
            con.execute("script load \"" + wat_str + "\"");
            const bool load_script_ok = console_has("Loaded module crumblt_console_tick_test");
            console_clear();
            con.execute("script info crumblt_console_tick_test");
            const bool script_info_ok = console_has("Crumblt WASM host ABI v1") && console_has("on_tick=yes");
            con.execute("script attach \"Baseplate\" \"" + wat_str + "\"");
            entt::entity spinning = find_named("Baseplate");
            const bool attach_script_ok = spinning != entt::null &&
                con_reg.try_get<crumblt::ecs::Script>(spinning) != nullptr &&
                con_reg.try_get<crumblt::ecs::Script>(spinning)->module_path == wat_str;
            console_clear();
            con.execute("tick");
            bool tick_ok = console_has("on_tick=ok") && spinning != entt::null &&
                (con_reg.get<crumblt::ecs::Transform>(spinning).position -
                 crumblt::math::Vec3(9.0f, 8.0f, 7.0f)).length() < 1e-4f;
            console_clear();
            con.execute("script reload");
            const bool reload_ok = console_has("Reloaded module crumblt_console_tick_test");
            con.execute("script detach \"Baseplate\"");
            const bool detach_script_ok = spinning != entt::null &&
                con_reg.try_get<crumblt::ecs::Script>(spinning) == nullptr;
            con.execute("script unload crumblt_console_tick_test");
            const bool unload_ok = con.script_modules.empty();
            std::error_code ec;
            fs::remove(wat_path, ec);

            console_clear();
            con.execute("nancheck \"Baseplate\"");
            const bool nan_ok = console_has("nancheck clean");
            console_clear();
            con.execute("validate");
            const bool room_validate_ok = console_has("Validation passed");

            const fs::path room_path = fs::path("rooms") / "crumblt_console_room_test.json";
            fs::remove(room_path, ec);
            con.execute("save \"" + room_path.generic_string() + "\"");
            const bool save_ok = fs::exists(room_path, ec) && console_has("Saved ");
            con.execute("new --force");
            con.execute("load \"" + room_path.generic_string() + "\" --force");
            const bool load_ok = console_has("Loaded ") && find_named("Baseplate") != entt::null;
            fs::remove(room_path, ec);

            console_clear();
            con.execute("version");
            const bool version_ok = console_has("3.1.3192");
            con.execute("help delete");
            const bool help_ok = console_has("delete <name|id>");
            con.execute("alias bx echo");
            con.execute("bx alias-ok");
            const bool alias_ok = console_has("alias-ok");
            con.execute("time");
            con.execute("perf");
            const bool diagnostics_ok = console_has("Perf:") && console_has("memory_mb=");

            const bool inspection_ok = space_ok && entities_ok && inspect_ok && select_ok && focus_ok && gizmo_ok;
            const bool editing_ok = spawn_ok && move_ok && rotate_ok && scale_ok && rename_ok &&
                attach_ok && detach_ok && confirm_required && delete_ok;
            const bool script_ok = validate_script_ok && load_script_ok && script_info_ok &&
                attach_script_ok && tick_ok && reload_ok && detach_script_ok && unload_ok;
            console_clear();
            con.execute("save \"../crumblt_console_escape_test.json\"");
            const bool save_traversal_blocked =
                !fs::exists("../crumblt_console_escape_test.json", ec) && console_has("Save blocked");
            const bool path_guard_ok =
                !is_safe_subpath("rooms", "rooms/../evil.json", { ".json" }) &&
                !is_safe_subpath("scripts", "../evil.wat", { ".wat" }) &&
                is_safe_subpath("rooms", "rooms/ok.json", { ".json" });
            const bool safety_ok = json_ok && nan_ok && room_validate_ok && save_ok && load_ok &&
                version_ok && help_ok && alias_ok && diagnostics_ok &&
                save_traversal_blocked && path_guard_ok;
            std::cout << "[Studio] Developer console: inspection=" << (inspection_ok ? "ok" : "FAIL")
                      << ", editing=" << (editing_ok ? "ok" : "FAIL")
                      << ", script=" << (script_ok ? "ok" : "FAIL")
                      << ", safety/tools=" << (safety_ok ? "ok" : "FAIL") << ".\n";
        }

        std::cout << "[Studio] Viewport, Hierarchy & Inspector UI rendered successfully in headless mode.\n";
        ImGui::DestroyContext();
        std::cout << "[Studio] Headless verification complete.\n";
        return 0;
    }

    // Initialize SDL3
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        std::cerr << "[Studio] SDL_Init failed: " << SDL_GetError() << "\n";
        return 1;
    }

    // Configure OpenGL attributes
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);

    int win_width = 1280;
    int win_height = 720;
    SDL_Window* window = SDL_CreateWindow(
        "Crumblt Studio - Scene Hierarchy & Inspector",
        win_width,
        win_height,
        SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE
    );

    if (!window) {
        std::cerr << "[Studio] SDL_CreateWindow failed: " << SDL_GetError() << "\n";
        SDL_Quit();
        return 1;
    }

    SDL_GLContext gl_context = SDL_GL_CreateContext(window);
    if (!gl_context) {
        std::cerr << "[Studio] SDL_GL_CreateContext failed: " << SDL_GetError() << "\n";
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    SDL_GL_MakeCurrent(window, gl_context);
    SDL_GL_SetSwapInterval(1); // Enable VSync

    std::cout << "[Studio] SDL3 Window and OpenGL Context initialized.\n";

    // Setup Dear ImGui context
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;

    // Setup Dear ImGui style
    ImGui::StyleColorsDark();

    // Setup Platform/Renderer backends
    if (!ImGui_ImplSDL3_InitForOpenGL(window, gl_context)) {
        std::cerr << "[Studio] ImGui_ImplSDL3_InitForOpenGL failed!\n";
        ImGui::DestroyContext();
        SDL_GL_DestroyContext(gl_context);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    const char* glsl_version = "#version 130";
    if (!ImGui_ImplOpenGL3_Init(glsl_version)) {
        std::cerr << "[Studio] ImGui_ImplOpenGL3_Init failed!\n";
        ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
        SDL_GL_DestroyContext(gl_context);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    std::cout << "[Studio] Dear ImGui initialized successfully (Docking branch).\n";

    PlaySession session;
    Camera camera;
    ProjectState project;
    GizmoState gizmo;
    entt::entity hovered_entity = entt::null;
    ViewportRect viewport_rect;
    DeveloperConsole console(registry, asset_cache, selected_entity, session, camera, viewport_rect,
                             project, gizmo, hovered_entity);

    auto start_time = std::chrono::steady_clock::now();
    auto last_frame_time = std::chrono::steady_clock::now();
    int frame_count = 0;

    while (g_running) {
        auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - last_frame_time).count();
        last_frame_time = now;
        if (dt > 0.1f) dt = 0.1f;

        if (duration_seconds > 0) {
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - start_time).count();
            if (elapsed >= duration_seconds) {
                std::cout << "[Studio] Duration limit reached (" << duration_seconds << "s). Exiting loop...\n";
                g_running = false;
            }
        }

        if (max_frames > 0 && frame_count >= max_frames) {
            std::cout << "[Studio] Frame limit reached (" << max_frames << " frames). Exiting loop...\n";
            g_running = false;
        }

        // Service Studio ENet client events when in Play Mode
        if (session.is_playing && session.client_host) {
            ENetEvent net_ev;
            while (enet_host_service(session.client_host, &net_ev, 0) > 0) {
                if (net_ev.type == ENET_EVENT_TYPE_CONNECT) {
                    session.client_connected = true;
                } else if (net_ev.type == ENET_EVENT_TYPE_DISCONNECT) {
                    session.client_connected = false;
                    session.server_peer = nullptr;
                } else if (net_ev.type == ENET_EVENT_TYPE_RECEIVE) {
                    std::string payload(reinterpret_cast<char*>(net_ev.packet->data), net_ev.packet->dataLength);
                    while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                    enet_packet_destroy(net_ev.packet);
                    crumblt::WorldSnapshot incoming_snap;
                    if (crumblt::WorldSnapshot::from_json(payload, incoming_snap)) {
                        incoming_snap.apply_to(registry);
                        if (play_debug_enabled()) {
                            static std::atomic<uint32_t> debug_apply{0};
                            if ((debug_apply.fetch_add(1) % 30u) == 0u) {
                                for (auto [dbg_entity, dbg_avatar] :
                                     registry.view<const crumblt::ecs::Avatar>().each()) {
                                    const auto* dbg_tf =
                                        registry.try_get<crumblt::ecs::Transform>(dbg_entity);
                                    std::cout << "[Studio][debug] client avatar="
                                              << static_cast<uint32_t>(dbg_entity)
                                              << " my_avatar=" << session.my_avatar_id
                                              << " pos=["
                                              << (dbg_tf ? dbg_tf->position.x : 0.0f) << ", "
                                              << (dbg_tf ? dbg_tf->position.y : 0.0f) << ", "
                                              << (dbg_tf ? dbg_tf->position.z : 0.0f)
                                              << "] camera=["
                                              << camera.pos.x << ", " << camera.pos.y << ", "
                                              << camera.pos.z << "]\n";
                                }
                            }
                        }
                    }
                }
            }
        }

        // Poll SDL events
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL3_ProcessEvent(&event);
            if (event.type == SDL_EVENT_QUIT) {
                g_running = false;
            }
            if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && event.window.windowID == SDL_GetWindowID(window)) {
                g_running = false;
            }
        }

        // 1. Clear the backbuffer behind the editor UI panels
        int display_w = 0, display_h = 0;
        SDL_GetWindowSizeInPixels(window, &display_w, &display_h);
        glViewport(0, 0, display_w, display_h);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0.07f, 0.08f, 0.11f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        // 2. Start Dear ImGui frame and build the Studio UI (captures Viewport rect)
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        ImGuizmo::BeginFrame();

        // 3. Render Studio UI: Toolbar, Viewport controls, Hierarchy, and Inspector
        console.update_frame(dt, frame_count, g_last_draw_calls);
        render_ui(registry, asset_cache, selected_entity, session, camera, dt, viewport_rect, project, gizmo, hovered_entity, console);
        ImGui::Render();

        // 4. Render the 3D scene clipped to the Viewport window content area
        if (viewport_rect.valid) {
            const ImVec2 fb_scale = io.DisplayFramebufferScale;
            const int vx = static_cast<int>(std::lround(viewport_rect.x * fb_scale.x));
            const int vy_top = static_cast<int>(std::lround(viewport_rect.y * fb_scale.y));
            const int vw = static_cast<int>(std::lround(viewport_rect.width * fb_scale.x));
            const int vh = static_cast<int>(std::lround(viewport_rect.height * fb_scale.y));
            const int vy_gl = display_h - (vy_top + vh);
            render_scene_3d(registry, asset_cache, camera, display_w, display_h,
                            vx, vy_gl, vw, vh,
                            session.is_playing.load(), session.my_avatar_id,
                            selected_entity, hovered_entity);
        }

        // 5. Draw ImGui windows/controls on top of the 3D scene
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

        SDL_GL_SwapWindow(window);
        frame_count++;
    }

    std::cout << "[Studio] Rendered " << frame_count << " frames. Shutting down...\n";

    stop_play_mode(session, &registry);

    // Cleanup
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();

    SDL_GL_DestroyContext(gl_context);
    SDL_DestroyWindow(window);
    SDL_Quit();

    std::cout << "[Studio] Shutdown complete.\n";
    return 0;
}
