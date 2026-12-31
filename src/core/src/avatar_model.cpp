#include "crumblt/core/avatar_model.hpp"

#include "crumblt/core/json.hpp"
#include "crumblt/core/sha256.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <utility>

namespace crumblt::avatar {

namespace {

constexpr uint8_t kDirtyTranslation = 1u << 0;
constexpr uint8_t kDirtyRotation = 1u << 1;
constexpr uint8_t kDirtyScale = 1u << 2;

inline bool finite_f(float v) { return std::isfinite(v); }
inline float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

} // namespace

// ---------------------------------------------------------------------------
// Math helpers
// ---------------------------------------------------------------------------

Mat4 Mat4::from_trs(const math::Vec3& t, const math::Quat& q_in, const math::Vec3& s) {
    const math::Quat q = normalize_quat(q_in);
    const float x = q.x, y = q.y, z = q.z, w = q.w;
    Mat4 out;
    out.m[0] = (1.0f - 2.0f * (y * y + z * z)) * s.x;
    out.m[1] = (2.0f * (x * y + w * z)) * s.x;
    out.m[2] = (2.0f * (x * z - w * y)) * s.x;
    out.m[3] = 0.0f;
    out.m[4] = (2.0f * (x * y - w * z)) * s.y;
    out.m[5] = (1.0f - 2.0f * (x * x + z * z)) * s.y;
    out.m[6] = (2.0f * (y * z + w * x)) * s.y;
    out.m[7] = 0.0f;
    out.m[8] = (2.0f * (x * z + w * y)) * s.z;
    out.m[9] = (2.0f * (y * z - w * x)) * s.z;
    out.m[10] = (1.0f - 2.0f * (x * x + y * y)) * s.z;
    out.m[11] = 0.0f;
    out.m[12] = t.x;
    out.m[13] = t.y;
    out.m[14] = t.z;
    out.m[15] = 1.0f;
    return out;
}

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

bool mat4_inverse(const Mat4& in, Mat4& out) {
    double a[4][8]{};
    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 4; ++col) {
            a[row][col] = static_cast<double>(in.m[col * 4 + row]);
        }
        a[row][4 + row] = 1.0;
    }
    for (int col = 0; col < 4; ++col) {
        int pivot = col;
        double best = std::fabs(a[col][col]);
        for (int row = col + 1; row < 4; ++row) {
            const double v = std::fabs(a[row][col]);
            if (v > best) { best = v; pivot = row; }
        }
        if (best < 1e-12 || !std::isfinite(best)) return false;
        if (pivot != col) {
            for (int k = 0; k < 8; ++k) std::swap(a[col][k], a[pivot][k]);
        }
        const double inv_pivot = 1.0 / a[col][col];
        for (int k = 0; k < 8; ++k) a[col][k] *= inv_pivot;
        for (int row = 0; row < 4; ++row) {
            if (row == col) continue;
            const double factor = a[row][col];
            if (factor == 0.0) continue;
            for (int k = 0; k < 8; ++k) a[row][k] -= factor * a[col][k];
        }
    }
    Mat4 result;
    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 4; ++col) {
            const double v = a[row][4 + col];
            if (!std::isfinite(v)) return false;
            result.m[col * 4 + row] = static_cast<float>(v);
        }
    }
    out = result;
    return true;
}

math::Vec3 transform_point(const Mat4& mat, const math::Vec3& p) {
    return math::Vec3(
        mat.m[0] * p.x + mat.m[4] * p.y + mat.m[8] * p.z + mat.m[12],
        mat.m[1] * p.x + mat.m[5] * p.y + mat.m[9] * p.z + mat.m[13],
        mat.m[2] * p.x + mat.m[6] * p.y + mat.m[10] * p.z + mat.m[14]);
}

math::Vec3 transform_direction(const Mat4& mat, const math::Vec3& d) {
    return math::Vec3(
        mat.m[0] * d.x + mat.m[4] * d.y + mat.m[8] * d.z,
        mat.m[1] * d.x + mat.m[5] * d.y + mat.m[9] * d.z,
        mat.m[2] * d.x + mat.m[6] * d.y + mat.m[10] * d.z);
}

static math::Quat quat_scale(const math::Quat& q, float s) {
    return math::Quat(q.x * s, q.y * s, q.z * s, q.w * s);
}

static math::Quat quat_add(const math::Quat& a, const math::Quat& b) {
    return math::Quat(a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w);
}

math::Quat normalize_quat(const math::Quat& q) {
    const float len2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (!std::isfinite(len2) || len2 < 1e-20f) return math::Quat::identity();
    const float inv = 1.0f / std::sqrt(len2);
    return math::Quat(q.x * inv, q.y * inv, q.z * inv, q.w * inv);
}

math::Quat quat_nlerp(const math::Quat& a_in, const math::Quat& b_in, float t) {
    math::Quat a = normalize_quat(a_in);
    math::Quat b = normalize_quat(b_in);
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0.0f) { b = quat_scale(b, -1.0f); }
    return normalize_quat(quat_add(quat_scale(a, 1.0f - t), quat_scale(b, t)));
}

math::Quat quat_slerp(const math::Quat& a_in, const math::Quat& b_in, float t) {
    math::Quat a = normalize_quat(a_in);
    math::Quat b = normalize_quat(b_in);
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0.0f) { b = quat_scale(b, -1.0f); d = -d; }
    if (d > 0.9995f) return quat_nlerp(a, b, t);
    d = std::clamp(d, -1.0f, 1.0f);
    const float theta = std::acos(d);
    const float sin_theta = std::sin(theta);
    if (std::fabs(sin_theta) < 1e-8f) return quat_nlerp(a, b, t);
    const float wa = std::sin((1.0f - t) * theta) / sin_theta;
    const float wb = std::sin(t * theta) / sin_theta;
    return normalize_quat(quat_add(quat_scale(a, wa), quat_scale(b, wb)));
}

// ---------------------------------------------------------------------------
// Skeleton
// ---------------------------------------------------------------------------

int Skeleton::find_joint(const std::string& name) const {
    const auto it = joint_by_name.find(name);
    return it == joint_by_name.end() ? -1 : it->second;
}

int Skeleton::joint_for_node(int node_index) const {
    if (node_index < 0) return -1;
    for (size_t i = 0; i < joints.size(); ++i) {
        if (joints[i].node_index == node_index) return static_cast<int>(i);
    }
    return -1;
}

void Skeleton::rebuild_lookup() {
    joint_by_name.clear();
    for (size_t i = 0; i < joints.size(); ++i) {
        joint_by_name[joints[i].name] = static_cast<int>(i);
    }
    root_joint = -1;
    for (size_t i = 0; i < joints.size(); ++i) {
        if (joints[i].parent < 0) { root_joint = static_cast<int>(i); break; }
    }
    if (root_joint < 0 && !joints.empty()) root_joint = 0;
    root_motion_joint = -1;
    // Default rig convention: the Hips joint carries character translation.
    for (size_t i = 0; i < joints.size(); ++i) {
        std::string lower = joints[i].name;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lower == "hips") { root_motion_joint = static_cast<int>(i); break; }
    }
    if (root_motion_joint < 0 && root_joint >= 0) {
        for (size_t i = 0; i < joints.size(); ++i) {
            if (joints[i].parent == root_joint) { root_motion_joint = static_cast<int>(i); break; }
        }
    }
    if (root_motion_joint < 0) root_motion_joint = root_joint;
}

// ---------------------------------------------------------------------------
// Animation sampling and pose composition
// ---------------------------------------------------------------------------

bool sample_channel(const AnimationChannel& ch, float time, float out[4]) {
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = ch.components >= 4 ? 1.0f : 0.0f;
    if (ch.components == 0 || ch.components > 4 || ch.times.empty()) return false;
    const size_t comps = ch.components;
    const size_t key_count = ch.times.size();
    const size_t per_key = ch.interpolation == AnimationChannel::Interpolation::CubicSpline ? 3 : 1;
    const size_t stride = comps * per_key;
    if (ch.values.size() < key_count * stride) return false;
    const float t = std::isfinite(time) ? time : 0.0f;

    auto value_at = [&](size_t key, size_t comp) -> float {
        return ch.values[key * stride + (per_key == 3 ? comps : 0) + comp];
    };
    auto out_tangent_at = [&](size_t key, size_t comp) -> float {
        return ch.values[key * stride + 2 * comps + comp];
    };
    auto in_tangent_at = [&](size_t key, size_t comp) -> float {
        return ch.values[key * stride + comp];
    };
    auto copy_key = [&](size_t key) {
        for (size_t c = 0; c < comps; ++c) out[c] = value_at(key, c);
    };

    if (key_count == 1 || t <= ch.times.front()) {
        copy_key(0);
        if (ch.path == AnimationChannel::Path::Rotation) {
            const math::Quat q = normalize_quat(math::Quat(out[0], out[1], out[2], out[3]));
            out[0] = q.x; out[1] = q.y; out[2] = q.z; out[3] = q.w;
        }
        return true;
    }
    if (t >= ch.times.back()) {
        copy_key(key_count - 1);
        if (ch.path == AnimationChannel::Path::Rotation) {
            const math::Quat q = normalize_quat(math::Quat(out[0], out[1], out[2], out[3]));
            out[0] = q.x; out[1] = q.y; out[2] = q.z; out[3] = q.w;
        }
        return true;
    }

    // Last key with time <= t. upper_bound handles duplicate timestamps.
    const auto it = std::upper_bound(ch.times.begin(), ch.times.end(), t);
    size_t k = static_cast<size_t>(it - ch.times.begin());
    if (k == 0) k = 0; else --k;
    if (k + 1 >= key_count) { copy_key(key_count - 1); return true; }
    const float t0 = ch.times[k];
    const float t1 = ch.times[k + 1];
    const float dt = t1 - t0;
    const float alpha = dt > 1e-9f ? clamp01((t - t0) / dt) : 0.0f;

    if (ch.interpolation == AnimationChannel::Interpolation::Step) {
        copy_key(k);
    } else if (ch.interpolation == AnimationChannel::Interpolation::Linear) {
        if (ch.path == AnimationChannel::Path::Rotation) {
            const math::Quat qa = normalize_quat(math::Quat(value_at(k, 0), value_at(k, 1),
                                                           value_at(k, 2), value_at(k, 3)));
            const math::Quat qb = normalize_quat(math::Quat(value_at(k + 1, 0), value_at(k + 1, 1),
                                                           value_at(k + 1, 2), value_at(k + 1, 3)));
            const math::Quat q = quat_slerp(qa, qb, alpha);
            out[0] = q.x; out[1] = q.y; out[2] = q.z; out[3] = q.w;
        } else {
            for (size_t c = 0; c < comps; ++c) {
                const float v0 = value_at(k, c);
                const float v1 = value_at(k + 1, c);
                out[c] = v0 + (v1 - v0) * alpha;
            }
        }
    } else {
        // CUBICSPLINE: Hermite basis with per-key in/out tangents.
        const float s = dt > 1e-9f ? (t - t0) : 0.0f;
        const float s2 = s * s;
        const float s3 = s2 * s;
        const float h00 = 2.0f * s3 - 3.0f * s2 + 1.0f;
        const float h10 = s3 - 2.0f * s2 + s;
        const float h01 = -2.0f * s3 + 3.0f * s2;
        const float h11 = s3 - s2;
        for (size_t c = 0; c < comps; ++c) {
            const float v0 = value_at(k, c);
            const float v1 = value_at(k + 1, c);
            const float b0 = out_tangent_at(k, c);
            const float a1 = in_tangent_at(k + 1, c);
            out[c] = h00 * v0 + h10 * dt * b0 + h01 * v1 + h11 * dt * a1;
        }
        if (ch.path == AnimationChannel::Path::Rotation) {
            const math::Quat q = normalize_quat(math::Quat(out[0], out[1], out[2], out[3]));
            out[0] = q.x; out[1] = q.y; out[2] = q.z; out[3] = q.w;
        }
    }
    return true;
}

void Pose::reset_to_rest(const Skeleton& skeleton) {
    joint_count = std::min(skeleton.joints.size(), kMaxJoints);
    for (size_t i = 0; i < kMaxJoints; ++i) {
        if (i < joint_count) local[i] = skeleton.joints[i].rest_local;
        else local[i] = math::Transform{};
        dirty[i] = 0;
    }
}

void Pose::clear_dirty() {
    dirty.fill(0);
}

bool evaluate_pose(const Skeleton& skeleton, const AnimationClip& clip, float time, bool loop,
                   Pose& out, RootMotionPolicy policy) {
    const size_t joint_count = skeleton.joints.size();
    if (joint_count > kMaxJoints) return false;
    out.reset_to_rest(skeleton);
    const float duration = clip.duration;
    float t = std::isfinite(time) ? time : 0.0f;
    if (duration > 0.0f && std::isfinite(duration)) {
        if (loop) {
            t = std::fmod(t, duration);
            if (t < 0.0f) t += duration;
            if (t >= duration) t = 0.0f;
        } else {
            t = std::clamp(t, 0.0f, duration);
        }
    } else {
        t = 0.0f;
    }

    for (const AnimationChannel& ch : clip.channels) {
        if (ch.target_joint < 0 || static_cast<size_t>(ch.target_joint) >= joint_count) continue;
        float v[4]{};
        if (!sample_channel(ch, t, v)) continue;
        math::Transform& local = out.local[static_cast<size_t>(ch.target_joint)];
        uint8_t dirty = 0;
        switch (ch.path) {
            case AnimationChannel::Path::Translation:
                local.position = math::Vec3(v[0], v[1], v[2]);
                dirty = kDirtyTranslation;
                break;
            case AnimationChannel::Path::Rotation:
                local.rotation = normalize_quat(math::Quat(v[0], v[1], v[2], v[3]));
                dirty = kDirtyRotation;
                break;
            case AnimationChannel::Path::Scale:
                local.scale = math::Vec3(v[0], v[1], v[2]);
                dirty = kDirtyScale;
                break;
        }
        out.dirty[static_cast<size_t>(ch.target_joint)] |= dirty;
    }

    // In-place default: keep vertical bob but discard horizontal Hips motion.
    if (policy == RootMotionPolicy::IgnoreHorizontal && skeleton.root_motion_joint >= 0 &&
        static_cast<size_t>(skeleton.root_motion_joint) < joint_count) {
        const size_t r = static_cast<size_t>(skeleton.root_motion_joint);
        const math::Vec3 rest = skeleton.joints[r].rest_local.position;
        out.local[r].position.x = rest.x;
        out.local[r].position.z = rest.z;
    }
    return true;
}

static bool compute_joint_globals(const Skeleton& skeleton, const Pose& pose,
                                  std::array<Mat4, kMaxJoints>& globals, size_t& out_count) {
    const size_t n = skeleton.joints.size();
    if (n > kMaxJoints || pose.joint_count < n) return false;
    out_count = n;
    std::array<uint8_t, kMaxJoints> state{};
    bool ok = true;
    auto resolve = [&](auto&& self, int index) -> Mat4 {
        if (!ok || index < 0 || static_cast<size_t>(index) >= n) { ok = false; return Mat4::identity(); }
        const size_t i = static_cast<size_t>(index);
        if (state[i] == 2) return globals[i];
        if (state[i] == 1) { ok = false; return Mat4::identity(); }
        state[i] = 1;
        const int parent = skeleton.joints[i].parent;
        if (parent >= 0 && static_cast<size_t>(parent) >= n) { ok = false; return Mat4::identity(); }
        const Mat4 local = Mat4::from_trs(pose.local[i].position, pose.local[i].rotation,
                                          pose.local[i].scale);
        const Mat4 g = parent < 0 ? local : mat4_multiply(self(self, parent), local);
        globals[i] = g;
        state[i] = 2;
        return g;
    };
    for (size_t i = 0; i < n && ok; ++i) (void)resolve(resolve, static_cast<int>(i));
    return ok;
}

bool compose_palette(const Skeleton& skeleton, const Pose& pose, SkinningPalette& out) {
    std::array<Mat4, kMaxJoints> globals{};
    size_t n = 0;
    if (!compute_joint_globals(skeleton, pose, globals, n)) return false;
    out.count = n;
    for (size_t i = 0; i < n; ++i) {
        out.matrices[i] = mat4_multiply(globals[i], skeleton.joints[i].inverse_bind);
    }
    return true;
}

bool joint_global_transform(const Skeleton& skeleton, const Pose& pose, int joint_index, Mat4& out) {
    if (joint_index < 0 || static_cast<size_t>(joint_index) >= skeleton.joints.size()) return false;
    std::array<Mat4, kMaxJoints> globals{};
    size_t n = 0;
    if (!compute_joint_globals(skeleton, pose, globals, n)) return false;
    if (static_cast<size_t>(joint_index) >= n) return false;
    out = globals[static_cast<size_t>(joint_index)];
    return true;
}

bool joint_world_position(const Skeleton& skeleton, const Pose& pose, int joint_index,
                          math::Vec3& out_position) {
    Mat4 g;
    if (!joint_global_transform(skeleton, pose, joint_index, g)) return false;
    out_position = math::Vec3(g.m[12], g.m[13], g.m[14]);
    return true;
}

bool joint_world_position(const Skeleton& skeleton, const Pose& pose, const std::string& joint_name,
                          math::Vec3& out_position) {
    const int index = skeleton.find_joint(joint_name);
    if (index < 0) return false;
    return joint_world_position(skeleton, pose, index, out_position);
}

// ---------------------------------------------------------------------------
// Animator
// ---------------------------------------------------------------------------

namespace {

void compact_states(Animator& animator) {
    size_t dst = 0;
    for (size_t i = 0; i < animator.state_count; ++i) {
        AnimationState& s = animator.states[i];
        const bool dead = s.clip_index < 0 || (s.target_weight <= 0.0f && s.weight <= 0.0f);
        if (dead) continue;
        if (dst != i) animator.states[dst] = s;
        ++dst;
    }
    animator.state_count = dst;
}

} // namespace

void Animator::clear() {
    state_count = 0;
    states = {};
    paused = false;
}

int Animator::state_index_for_clip(int clip_index) const {
    for (size_t i = 0; i < state_count; ++i) {
        if (states[i].clip_index == clip_index) return static_cast<int>(i);
    }
    return -1;
}

bool Animator::play(const std::vector<AnimationClip>& clips, int clip_index, float fade,
                    bool loop, float speed, float start_time) {
    if (clip_index < 0 || static_cast<size_t>(clip_index) >= clips.size()) return false;
    const float requested_fade = (fade < 0.0f) ? default_fade : fade;
    const float fade_seconds = (std::isfinite(requested_fade) && requested_fade > 0.0f) ? requested_fade : 0.0f;
    const float use_speed = (std::isfinite(speed) && speed != 0.0f) ? speed : 1.0f;
    const float clip_duration = clips[static_cast<size_t>(clip_index)].duration;
    float start = std::isfinite(start_time) ? std::max(0.0f, start_time) : 0.0f;
    if (loop && clip_duration > 0.0f) {
        start = std::fmod(start, clip_duration);
        if (start < 0.0f) start += clip_duration;
    } else if (clip_duration > 0.0f) {
        start = std::min(start, clip_duration);
    } else {
        start = 0.0f;
    }

    // Fade every existing state out. With fade 0 they are removed instantly.
    for (size_t i = 0; i < state_count; ++i) {
        AnimationState& s = states[i];
        s.target_weight = 0.0f;
        s.fade_out = fade_seconds;
        if (fade_seconds > 0.0f && s.weight > 0.0f) s.fade_speed = s.weight / fade_seconds;
        else { s.weight = 0.0f; s.fade_speed = 0.0f; }
    }
    compact_states(*this);

    if (state_count >= kMaxAnimatorStates) {
        // Drop the oldest state (lowest index) to make room.
        for (size_t i = 1; i < state_count; ++i) states[i - 1] = states[i];
        --state_count;
    }
    AnimationState fresh;
    fresh.clip_index = clip_index;
    fresh.time = start;
    fresh.speed = use_speed;
    fresh.playing = true;
    fresh.loop = loop;
    fresh.weight = fade_seconds > 0.0f ? 0.0f : 1.0f;
    fresh.target_weight = 1.0f;
    fresh.fade_in = fade_seconds;
    fresh.fade_speed = fade_seconds > 0.0f ? (1.0f / fade_seconds) : 0.0f;
    fresh.event_started = true;
    states[state_count++] = fresh;
    return true;
}

bool Animator::play(const std::vector<AnimationClip>& clips, const std::string& clip_name,
                    float fade, bool loop, float speed, float start_time) {
    int found = -1;
    for (size_t i = 0; i < clips.size(); ++i) {
        if (clips[i].name == clip_name) { found = static_cast<int>(i); break; }
    }
    if (found < 0) {
        std::string lower = clip_name;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        for (size_t i = 0; i < clips.size(); ++i) {
            std::string candidate = clips[i].name;
            std::transform(candidate.begin(), candidate.end(), candidate.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (candidate == lower) { found = static_cast<int>(i); break; }
        }
    }
    if (found < 0) return false;
    return play(clips, found, fade, loop, speed, start_time);
}

void Animator::stop(float fade) {
    const float use_fade = fade < 0.0f ? default_fade : fade;
    const float fade_seconds = (std::isfinite(use_fade) && use_fade > 0.0f) ? use_fade : 0.0f;
    for (size_t i = 0; i < state_count; ++i) {
        AnimationState& s = states[i];
        s.target_weight = 0.0f;
        s.fade_out = fade_seconds;
        if (fade_seconds > 0.0f && s.weight > 0.0f) s.fade_speed = s.weight / fade_seconds;
        else { s.weight = 0.0f; s.fade_speed = 0.0f; }
    }
    compact_states(*this);
}

void Animator::update(float dt, const std::vector<AnimationClip>& clips) {
    if (!std::isfinite(dt) || dt <= 0.0f) dt = 0.0f;
    if (paused) return;
    for (size_t i = 0; i < state_count; ++i) {
        AnimationState& s = states[i];
        if (s.clip_index < 0 || static_cast<size_t>(s.clip_index) >= clips.size()) {
            s.target_weight = 0.0f;
            s.weight = 0.0f;
            continue;
        }
        const AnimationClip& clip = clips[static_cast<size_t>(s.clip_index)];
        const float duration = clip.duration;
        if (s.playing && duration > 0.0f && dt > 0.0f) {
            const float advance = dt * s.speed;
            float next = s.time + advance;
            if (s.loop) {
                if (next >= duration || next < 0.0f) {
                    next = std::fmod(next, duration);
                    if (next < 0.0f) next += duration;
                    if (next >= duration) next = 0.0f;
                    s.event_looped = true;
                }
                s.time = next;
            } else {
                if (next >= duration) {
                    s.time = duration;
                    s.playing = false;
                    s.event_finished = true;
                } else if (next <= 0.0f) {
                    s.time = 0.0f;
                    s.playing = false;
                    s.event_finished = true;
                } else {
                    s.time = next;
                }
            }
        }
        if (s.weight != s.target_weight) {
            if (s.fade_speed > 0.0f && dt > 0.0f) {
                const float delta = s.fade_speed * dt;
                if (s.weight < s.target_weight) s.weight = std::min(s.target_weight, s.weight + delta);
                else s.weight = std::max(s.target_weight, s.weight - delta);
            } else {
                s.weight = s.target_weight;
            }
        }
        s.weight = clamp01(s.weight);
        s.target_weight = clamp01(s.target_weight);
    }
    compact_states(*this);
}

bool Animator::evaluate(const std::vector<AnimationClip>& clips, Pose& out,
                        RootMotionPolicy policy) const {
    if (!skeleton) return false;
    out.reset_to_rest(*skeleton);
    const size_t joint_count = std::min(skeleton->joints.size(), kMaxJoints);
    if (joint_count == 0 || skeleton->joints.size() > kMaxJoints) return false;
    Pose accum;
    Pose temp;
    bool have = false;
    float total = 0.0f;
    for (size_t si = 0; si < state_count; ++si) {
        const AnimationState& state = states[si];
        if (state.weight <= 0.0f) continue;
        if (state.clip_index < 0 || static_cast<size_t>(state.clip_index) >= clips.size()) continue;
        const AnimationClip& clip = clips[static_cast<size_t>(state.clip_index)];
        if (!evaluate_pose(*skeleton, clip, state.time, state.loop, temp, policy)) continue;
        const float w = state.weight;
        if (!have) {
            accum = temp;
            total = w;
            have = true;
        } else {
            const float denom = total + w;
            const float alpha = denom > 1e-8f ? (w / denom) : 0.0f;
            for (size_t j = 0; j < joint_count; ++j) {
                const math::Transform& a = accum.local[j];
                const math::Transform& b = temp.local[j];
                math::Transform mixed;
                mixed.position = math::Vec3(a.position.x + (b.position.x - a.position.x) * alpha,
                                            a.position.y + (b.position.y - a.position.y) * alpha,
                                            a.position.z + (b.position.z - a.position.z) * alpha);
                mixed.rotation = quat_slerp(a.rotation, b.rotation, alpha);
                mixed.scale = math::Vec3(a.scale.x + (b.scale.x - a.scale.x) * alpha,
                                         a.scale.y + (b.scale.y - a.scale.y) * alpha,
                                         a.scale.z + (b.scale.z - a.scale.z) * alpha);
                accum.local[j] = mixed;
                accum.dirty[j] = static_cast<uint8_t>(accum.dirty[j] | temp.dirty[j]);
            }
            total = denom;
        }
    }
    if (!have || total <= 1e-8f) return false;
    out = accum;
    out.joint_count = joint_count;
    return true;
}

int Animator::current_clip() const {
    for (size_t i = state_count; i > 0; --i) {
        const AnimationState& s = states[i - 1];
        if (s.clip_index >= 0 && s.weight > 0.0f) return s.clip_index;
    }
    return -1;
}

bool Animator::finished(const std::vector<AnimationClip>& clips) const {
    if (state_count == 0) return true;
    for (size_t i = 0; i < state_count; ++i) {
        const AnimationState& s = states[i];
        if (s.weight <= 0.0f || s.clip_index < 0 || static_cast<size_t>(s.clip_index) >= clips.size()) continue;
        const AnimationClip& clip = clips[static_cast<size_t>(s.clip_index)];
        if (clip.loop || s.loop || s.playing) return false;
    }
    return true;
}

bool Animator::consume_event(int& out_clip, int& out_kind) {
    for (size_t i = 0; i < state_count; ++i) {
        AnimationState& s = states[i];
        if (s.event_started) { s.event_started = false; out_clip = s.clip_index; out_kind = 0; return true; }
        if (s.event_finished) { s.event_finished = false; out_clip = s.clip_index; out_kind = 1; return true; }
        if (s.event_looped) { s.event_looped = false; out_clip = s.clip_index; out_kind = 2; return true; }
    }
    return false;
}

// ---------------------------------------------------------------------------
// SkinnedModelData helpers
// ---------------------------------------------------------------------------

uint32_t SkinnedModelData::triangle_count() const {
    uint64_t total = 0;
    for (const SkinnedMeshData& mesh : meshes) {
        for (const SkinnedPrimitive& prim : mesh.primitives) total += prim.indices.size() / 3;
    }
    return total > std::numeric_limits<uint32_t>::max() ? std::numeric_limits<uint32_t>::max()
                                                         : static_cast<uint32_t>(total);
}

size_t SkinnedModelData::vertex_count() const {
    size_t total = 0;
    for (const SkinnedMeshData& mesh : meshes) {
        for (const SkinnedPrimitive& prim : mesh.primitives) total += prim.vertices.size();
    }
    return total;
}

const Skeleton* SkinnedModelData::primary_skeleton() const {
    return skeletons.empty() ? nullptr : &skeletons.front();
}

int SkinnedModelData::find_clip(const std::string& name) const {
    for (size_t i = 0; i < clips.size(); ++i) {
        if (clips[i].name == name) return static_cast<int>(i);
    }
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (size_t i = 0; i < clips.size(); ++i) {
        std::string candidate = clips[i].name;
        std::transform(candidate.begin(), candidate.end(), candidate.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (candidate == lower) return static_cast<int>(i);
    }
    return -1;
}

size_t SkinnedModelData::estimate_bytes() const {
    size_t total = sizeof(SkinnedModelData) + name.size() + source_hash.size();
    for (const ModelNode& node : nodes) {
        total += sizeof(ModelNode) + node.name.size() + node.children.size() * sizeof(int);
    }
    for (const Skeleton& skeleton : skeletons) {
        total += sizeof(Skeleton) + skeleton.joints.size() * sizeof(Joint);
        for (const Joint& j : skeleton.joints) total += j.name.size() + 32;
    }
    for (const SkinnedMeshData& mesh : meshes) {
        total += sizeof(SkinnedMeshData) + mesh.name.size();
        for (const SkinnedPrimitive& prim : mesh.primitives) {
            total += sizeof(SkinnedPrimitive) + prim.name.size();
            total += prim.vertices.size() * sizeof(SkinnedVertex);
            total += prim.indices.size() * sizeof(uint32_t);
        }
    }
    for (const auto& mat : materials) total += sizeof(mat) + mat.name.size() + 64;
    for (const auto& tex : textures) {
        total += sizeof(tex) + tex.source.size() + tex.rgba.size() + 64;
    }
    for (const AnimationClip& clip : clips) {
        total += sizeof(AnimationClip) + clip.name.size();
        for (const AnimationChannel& ch : clip.channels) {
            total += sizeof(AnimationChannel) + ch.times.size() * sizeof(float) +
                     ch.values.size() * sizeof(float);
        }
    }
    for (const std::string& w : warnings) total += w.size() + 32;
    return total;
}

// ---------------------------------------------------------------------------
// CPU skinning
// ---------------------------------------------------------------------------

void skin_vertex(const SkinnedVertex& vertex, const SkinningPalette& palette,
                 math::Vec3& out_position, math::Vec3& out_normal) {
    math::Vec3 p(0.0f, 0.0f, 0.0f);
    math::Vec3 n(0.0f, 0.0f, 0.0f);
    float weight_sum = 0.0f;
    for (size_t i = 0; i < kMaxInfluences; ++i) {
        const float w = vertex.weights[i];
        if (w == 0.0f) continue;
        const uint8_t joint = vertex.joints[i];
        if (joint >= palette.count || joint >= kMaxJoints) continue;
        const Mat4& mat = palette.matrices[joint];
        p = p + transform_point(mat, vertex.position) * w;
        n = n + transform_direction(mat, vertex.normal) * w;
        weight_sum += w;
    }
    if (weight_sum <= 1e-8f) {
        out_position = vertex.position;
        out_normal = vertex.normal.length() > 1e-8f ? vertex.normal.normalized()
                                                    : math::Vec3(0.0f, 1.0f, 0.0f);
        return;
    }
    out_position = p * (1.0f / weight_sum);
    const float len = n.length();
    out_normal = len > 1e-8f ? n * (1.0f / len) : math::Vec3(0.0f, 1.0f, 0.0f);
}

bool skin_primitive(const SkinnedPrimitive& primitive, const SkinningPalette& palette,
                    std::vector<math::Vec3>& out_positions, std::vector<math::Vec3>& out_normals) {
    out_positions.resize(primitive.vertices.size());
    out_normals.resize(primitive.vertices.size());
    for (size_t i = 0; i < primitive.vertices.size(); ++i) {
        skin_vertex(primitive.vertices[i], palette, out_positions[i], out_normals[i]);
    }
    return true;
}

bool skin_model(const SkinnedModelData& model, const SkinningPalette& palette,
                std::vector<SkinnedMeshOutput>& out) {
    out.resize(model.meshes.size());
    for (size_t m = 0; m < model.meshes.size(); ++m) {
        const SkinnedMeshData& mesh = model.meshes[m];
        size_t vertex_total = 0;
        for (const SkinnedPrimitive& prim : mesh.primitives) vertex_total += prim.vertices.size();
        out[m].positions.resize(vertex_total);
        out[m].normals.resize(vertex_total);
        size_t offset = 0;
        for (const SkinnedPrimitive& prim : mesh.primitives) {
            for (const SkinnedVertex& v : prim.vertices) {
                skin_vertex(v, palette, out[m].positions[offset], out[m].normals[offset]);
                ++offset;
            }
        }
    }
    return true;
}

bool compute_posed_bounds(const SkinnedModelData& model, const SkinningPalette& palette,
                          math::Vec3& out_min, math::Vec3& out_max) {
    out_min = math::Vec3(std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
                         std::numeric_limits<float>::max());
    out_max = math::Vec3(std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(),
                         std::numeric_limits<float>::lowest());
    bool any = false;
    for (const SkinnedMeshData& mesh : model.meshes) {
        for (const SkinnedPrimitive& prim : mesh.primitives) {
            for (const SkinnedVertex& v : prim.vertices) {
                math::Vec3 p, n;
                skin_vertex(v, palette, p, n);
                out_min.x = std::min(out_min.x, p.x);
                out_min.y = std::min(out_min.y, p.y);
                out_min.z = std::min(out_min.z, p.z);
                out_max.x = std::max(out_max.x, p.x);
                out_max.y = std::max(out_max.y, p.y);
                out_max.z = std::max(out_max.z, p.z);
                any = true;
            }
        }
    }
    if (!any) {
        out_min = out_max = math::Vec3(0.0f, 0.0f, 0.0f);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Bounded thread-safe model cache
// ---------------------------------------------------------------------------

ModelCache::ModelCache(size_t max_bytes) : max_bytes_(max_bytes) {}

std::shared_ptr<const SkinnedModelData> ModelCache::load(const std::string& path,
                                                         std::string* out_error,
                                                         bool* out_from_cache) {
    if (out_from_cache) *out_from_cache = false;
    std::string hash;
    std::string hash_error;
    if (!crumblt::assets::compute_model_asset_hash(path, hash, hash_error)) {
        if (out_error) *out_error = hash_error;
        return nullptr;
    }
    const std::string key = path + "\n" + hash;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = index_.find(key);
        if (it != index_.end()) {
            entries_.splice(entries_.begin(), entries_, it->second);
            ++hits_;
            if (out_from_cache) *out_from_cache = true;
            return it->second->model;
        }
        ++misses_;
    }

    SkinnedModelData parsed;
    std::string error;
    if (!load_skinned_model(path, parsed, error)) {
        if (out_error) *out_error = error;
        return nullptr;
    }
    if (parsed.source_hash.empty()) parsed.source_hash = hash;
    auto model = std::make_shared<SkinnedModelData>(std::move(parsed));
    const size_t bytes = model->estimate_bytes();

    std::lock_guard<std::mutex> lock(mutex_);
    const auto existing = index_.find(key);
    if (existing != index_.end()) {
        // Another thread parsed the same key concurrently; reuse its entry.
        entries_.splice(entries_.begin(), entries_, existing->second);
        ++hits_;
        return existing->second->model;
    }
    if (bytes <= max_bytes_) {
        while (!entries_.empty() && bytes_ + bytes > max_bytes_) {
            Entry& back = entries_.back();
            bytes_ -= back.bytes;
            index_.erase(back.key);
            entries_.pop_back();
            ++evictions_;
        }
    }
    if (bytes <= max_bytes_) {
        Entry entry;
        entry.key = key;
        entry.path = path;
        entry.hash = hash;
        entry.model = model;
        entry.bytes = bytes;
        entries_.push_front(std::move(entry));
        index_[key] = entries_.begin();
        bytes_ += bytes;
    }
    return model;
}

std::shared_ptr<const SkinnedModelData> ModelCache::find(const std::string& path,
                                                         const std::string& hash) {
    const std::string key = path + "\n" + hash;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = index_.find(key);
    if (it == index_.end()) return nullptr;
    entries_.splice(entries_.begin(), entries_, it->second);
    ++hits_;
    return it->second->model;
}

void ModelCache::evict_path(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->path == path) {
            bytes_ -= it->bytes;
            index_.erase(it->key);
            it = entries_.erase(it);
            ++evictions_;
        } else {
            ++it;
        }
    }
}

void ModelCache::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
    index_.clear();
    bytes_ = 0;
}

void ModelCache::set_max_bytes(size_t max_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    max_bytes_ = max_bytes;
    while (!entries_.empty() && bytes_ > max_bytes_) {
        Entry& back = entries_.back();
        bytes_ -= back.bytes;
        index_.erase(back.key);
        entries_.pop_back();
        ++evictions_;
    }
}

size_t ModelCache::max_bytes() const { std::lock_guard<std::mutex> lock(mutex_); return max_bytes_; }
size_t ModelCache::entry_count() const { std::lock_guard<std::mutex> lock(mutex_); return entries_.size(); }
size_t ModelCache::byte_count() const { std::lock_guard<std::mutex> lock(mutex_); return bytes_; }
size_t ModelCache::hit_count() const { std::lock_guard<std::mutex> lock(mutex_); return hits_; }
size_t ModelCache::miss_count() const { std::lock_guard<std::mutex> lock(mutex_); return misses_; }
size_t ModelCache::eviction_count() const { std::lock_guard<std::mutex> lock(mutex_); return evictions_; }

namespace {

using Json = crumblt::json::Value;
namespace fs = std::filesystem;

std::string jstring(const Json& v, const char* key, const std::string& fallback = {}) {
    const Json* f = v.find(key);
    return (f && f->is_string()) ? f->as_string() : fallback;
}
double jnumber(const Json& v, const char* key, double fallback = 0.0) {
    const Json* f = v.find(key);
    return (f && f->is_number()) ? f->as_number() : fallback;
}
int jint(const Json& v, const char* key, int fallback = 0) {
    const Json* f = v.find(key);
    return (f && f->is_number()) ? static_cast<int>(std::llround(f->as_number())) : fallback;
}
bool jbool(const Json& v, const char* key, bool fallback = false) {
    const Json* f = v.find(key);
    return (f && f->is_bool()) ? f->as_bool() : fallback;
}
bool json_parse_object(const std::string& text, Json& out) {
    std::string e;
    return Json::parse(text, out, e) && out.is_object();
}

std::string lower_ext(const fs::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext;
}

bool read_file_limited(const fs::path& path, size_t max_bytes, std::vector<uint8_t>& out,
                       std::string& error) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        error = "Could not open file: " + path.generic_string();
        return false;
    }
    const uintmax_t size = fs::file_size(path, ec);
    if (ec) {
        error = "Could not read file size: " + path.generic_string();
        return false;
    }
    if (size > static_cast<uintmax_t>(max_bytes)) {
        error = "glTF file exceeds size cap (" + std::to_string(size) + " > " +
                std::to_string(max_bytes) + " bytes): " + path.generic_string();
        return false;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "Could not open file: " + path.generic_string();
        return false;
    }
    out.resize(static_cast<size_t>(size));
    if (size > 0 && !file.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(size))) {
        error = "Could not read file: " + path.generic_string();
        return false;
    }
    return true;
}

int base64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

std::string percent_decode(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int hi = hex(in[i + 1]);
            const int lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out += in[i];
    }
    return out;
}

bool decode_data_uri_limited(const std::string& uri, size_t max_bytes, std::vector<uint8_t>& out,
                             std::string& error) {
    out.clear();
    if (uri.rfind("data:", 0) != 0) { error = "not a data URI"; return false; }
    const size_t comma = uri.find(',');
    if (comma == std::string::npos) { error = "data URI has no comma separator"; return false; }
    const std::string meta = uri.substr(5, comma - 5);
    const std::string payload = uri.substr(comma + 1);
    const bool is_base64 = meta.find(";base64") != std::string::npos;
    if (is_base64) {
        size_t significant = 0;
        for (char c : payload) {
            if (c == '=' || c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
            if (base64_value(c) < 0) { error = "invalid base64 data in data URI"; return false; }
            ++significant;
        }
        if (significant % 4 == 1) { error = "invalid base64 length in data URI"; return false; }
        const size_t estimated = (significant / 4) * 3 + (significant % 4 == 2 ? 1 : (significant % 4 == 3 ? 2 : 0));
        if (estimated > max_bytes) {
            error = "data URI payload exceeds cap (" + std::to_string(estimated) + " > " +
                    std::to_string(max_bytes) + " bytes)";
            return false;
        }
        out.reserve(estimated);
        uint32_t buffer = 0;
        int bits = 0;
        for (char c : payload) {
            if (c == '=' || c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
            const int value = base64_value(c);
            buffer = (buffer << 6) | static_cast<uint32_t>(value);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out.push_back(static_cast<uint8_t>((buffer >> bits) & 0xFF));
            }
        }
        if (out.size() > max_bytes) { error = "data URI payload exceeds cap"; return false; }
        return true;
    }
    if (payload.size() > max_bytes) {
        error = "data URI payload exceeds cap (" + std::to_string(payload.size()) + " > " +
                std::to_string(max_bytes) + " bytes)";
        return false;
    }
    const std::string decoded = percent_decode(payload);
    if (decoded.size() > max_bytes) { error = "data URI payload exceeds cap"; return false; }
    out.assign(decoded.begin(), decoded.end());
    return true;
}

bool local_uri_path(const std::string& uri, const fs::path& base_dir, const char* what,
                    fs::path& out_path, std::string& error) {
    if (uri.empty()) { error = std::string("glTF ") + what + " has an empty URI"; return false; }
    if (uri.rfind("data:", 0) == 0) { error = std::string("glTF ") + what + " data URI was not decoded"; return false; }
    if (uri.size() >= 2 && ((uri[0] == '/' && uri[1] == '/') || (uri[0] == '\\' && uri[1] == '\\'))) {
        error = std::string("glTF ") + what + " URI uses a network path (unsupported): " + uri;
        return false;
    }
    if (uri[0] == '/' || uri[0] == '\\') {
        error = std::string("glTF ") + what + " URI is an absolute path (unsupported): " + uri;
        return false;
    }
    // Any URI scheme (http:, https:, file:, C:, ...) is rejected before decoding.
    for (char c : uri) {
        if (c == '/' || c == '\\') break;
        if (c == ':') {
            error = std::string("glTF ") + what + " URI uses an external/absolute scheme (unsupported): " + uri;
            return false;
        }
    }
    std::string decoded = percent_decode(uri);
    for (char& c : decoded) if (c == '\\') c = '/';
    if (decoded.find('\0') != std::string::npos || decoded.find('?') != std::string::npos ||
        decoded.find('#') != std::string::npos) {
        error = std::string("glTF ") + what + " URI contains an unsupported character: " + uri;
        return false;
    }
    fs::path rel;
    size_t pos = 0;
    while (pos <= decoded.size()) {
        size_t slash = decoded.find('/', pos);
        if (slash == std::string::npos) slash = decoded.size();
        const std::string part = decoded.substr(pos, slash - pos);
        if (part == "..") {
            error = std::string("Unsafe glTF ") + what + " URI escapes the asset root: " + uri;
            return false;
        }
        if (!part.empty() && part != ".") rel /= fs::path(part);
        pos = slash + 1;
    }
    if (rel.empty()) { error = std::string("glTF ") + what + " URI has no file path: " + uri; return false; }
    out_path = base_dir / rel;
    std::error_code ec;
    const fs::path abs_base = fs::weakly_canonical(fs::absolute(base_dir, ec), ec);
    if (ec) { error = "Could not resolve glTF base directory: " + base_dir.generic_string(); return false; }
    const fs::path abs_file = fs::weakly_canonical(fs::absolute(out_path, ec), ec);
    if (ec) { error = "Could not resolve glTF " + std::string(what) + " path: " + out_path.generic_string(); return false; }
    const std::string abs_base_s = abs_base.generic_string();
    const std::string abs_file_s = abs_file.generic_string();
    if (abs_file_s.size() <= abs_base_s.size() || abs_file_s.compare(0, abs_base_s.size(), abs_base_s) != 0 ||
        abs_file_s[abs_base_s.size()] != '/') {
        error = std::string("Unsafe glTF ") + what + " URI escapes the asset root: " + uri;
        return false;
    }
    return true;
}

bool parse_gltf_chunks(const std::string& path, size_t max_file_size,
                       std::vector<uint8_t>& file_bytes, Json& root,
                       std::vector<uint8_t>& glb_bin, std::string& error) {
    const fs::path gltf_path(path);
    if (!read_file_limited(gltf_path, max_file_size, file_bytes, error)) return false;
    if (file_bytes.size() < 4) {
        error = "glTF file is too small: " + path;
        return false;
    }
    std::string json_text;
    const bool is_glb = file_bytes[0] == 'g' && file_bytes[1] == 'l' &&
                        file_bytes[2] == 'T' && file_bytes[3] == 'F';
    if (is_glb) {
        if (file_bytes.size() < 20) { error = "GLB header is truncated: " + path; return false; }
        uint32_t version = 0, total_length = 0;
        std::memcpy(&version, file_bytes.data() + 4, 4);
        std::memcpy(&total_length, file_bytes.data() + 8, 4);
        if (version != 2) { error = "Unsupported GLB version (expected 2): " + path; return false; }
        if (total_length < 20 || total_length > file_bytes.size()) {
            error = "GLB length field is invalid (" + std::to_string(total_length) + " vs " +
                    std::to_string(file_bytes.size()) + " bytes): " + path;
            return false;
        }
        const size_t limit = total_length;
        size_t offset = 12;
        bool have_json = false;
        while (offset < limit) {
            if (limit - offset < 8) { error = "GLB chunk header is truncated: " + path; return false; }
            uint32_t chunk_length = 0, chunk_type = 0;
            std::memcpy(&chunk_length, file_bytes.data() + offset, 4);
            std::memcpy(&chunk_type, file_bytes.data() + offset + 4, 4);
            offset += 8;
            if (chunk_length > limit - offset) {
                error = "GLB chunk is truncated: " + path;
                return false;
            }
            if (chunk_type == 0x4E4F534A && !have_json) {
                json_text.assign(reinterpret_cast<const char*>(file_bytes.data() + offset), chunk_length);
                have_json = true;
            } else if (chunk_type == 0x004E4942 && glb_bin.empty()) {
                glb_bin.assign(file_bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                               file_bytes.begin() + static_cast<std::ptrdiff_t>(offset + chunk_length));
            }
            offset += chunk_length;
        }
        if (!have_json) { error = "GLB file has no JSON chunk: " + path; return false; }
        while (!json_text.empty() && json_text.back() == '\0') json_text.pop_back();
    } else {
        json_text.assign(reinterpret_cast<const char*>(file_bytes.data()), file_bytes.size());
    }
    if (!json_parse_object(json_text, root)) {
        error = "Invalid glTF JSON: " + path;
        return false;
    }
    const Json* asset = root.find("asset");
    if (asset && asset->is_object()) {
        const std::string version = jstring(*asset, "version");
        if (!version.empty() && version.rfind("2.", 0) != 0) {
            error = "Unsupported glTF version '" + version + "' (expected 2.x): " + path;
            return false;
        }
    }
    return true;
}

struct BufferViewInfo {
    int buffer{-1};
    size_t byteOffset{0};
    size_t byteLength{0};
    size_t byteStride{0};
};

struct AccessorInfo {
    int bufferView{-1};
    size_t byteOffset{0};
    int componentType{0};
    size_t count{0};
    int components{0};
    bool normalized{false};
};

struct GltfDoc {
    std::vector<std::vector<uint8_t>> buffers;
    std::vector<BufferViewInfo> bufferViews;
    std::vector<AccessorInfo> accessors;
    fs::path base_dir;
};

int component_size(int type) {
    switch (type) {
        case 5120: case 5121: return 1;
        case 5122: case 5123: return 2;
        case 5125: case 5126: return 4;
        default: return 0;
    }
}

int type_components(const std::string& type) {
    if (type == "SCALAR") return 1;
    if (type == "VEC2") return 2;
    if (type == "VEC3") return 3;
    if (type == "VEC4") return 4;
    if (type == "MAT2") return 4;
    if (type == "MAT3") return 9;
    if (type == "MAT4") return 16;
    return 0;
}

bool load_buffers_and_accessors(const Json& root, GltfDoc& doc,
                                const std::vector<uint8_t>& glb_bin,
                                const SkinnedLoadLimits& limits, std::string& error) {
    const Json* buffers = root.find("buffers");
    if (buffers && buffers->is_array()) {
        if (buffers->as_array().size() > 64) {
            error = "glTF has too many buffers (max 64)";
            return false;
        }
        size_t total_bytes = 0;
        for (size_t i = 0; i < buffers->as_array().size(); ++i) {
            const Json& buf = buffers->as_array()[i];
            if (!buf.is_object()) { error = "glTF buffer " + std::to_string(i) + " is not an object"; return false; }
            const double declared_d = jnumber(buf, "byteLength", -1.0);
            if (!std::isfinite(declared_d) || declared_d < 0.0) {
                error = "glTF buffer " + std::to_string(i) + " has an invalid byteLength";
                return false;
            }
            const size_t declared = static_cast<size_t>(declared_d);
            if (declared > limits.max_buffer_bytes) {
                error = "glTF buffer " + std::to_string(i) + " exceeds buffer cap (" +
                        std::to_string(declared) + " > " + std::to_string(limits.max_buffer_bytes) + " bytes)";
                return false;
            }
            const std::string uri = jstring(buf, "uri");
            std::vector<uint8_t> bytes;
            if (uri.empty()) {
                if (i == 0 && !glb_bin.empty()) bytes = glb_bin;
                else { error = "glTF buffer " + std::to_string(i) + " has no URI or GLB BIN chunk"; return false; }
            } else if (uri.rfind("data:", 0) == 0) {
                std::string derr;
                if (!decode_data_uri_limited(uri, limits.max_data_uri_bytes, bytes, derr)) {
                    error = "glTF buffer " + std::to_string(i) + " " + derr;
                    return false;
                }
            } else {
                fs::path resolved;
                if (!local_uri_path(uri, doc.base_dir, "buffer", resolved, error)) return false;
                if (!read_file_limited(resolved, limits.max_buffer_bytes, bytes, error)) return false;
            }
            if (bytes.size() < declared) {
                error = "glTF buffer " + std::to_string(i) + " is shorter than its declared byteLength (" +
                        std::to_string(bytes.size()) + " < " + std::to_string(declared) + ")";
                return false;
            }
            bytes.resize(declared);
            total_bytes += declared;
            if (total_bytes > limits.max_buffer_bytes) {
                error = "glTF buffers exceed total buffer cap (" + std::to_string(limits.max_buffer_bytes) + " bytes)";
                return false;
            }
            doc.buffers.push_back(std::move(bytes));
        }
    }

    const Json* views = root.find("bufferViews");
    if (views && views->is_array()) {
        if (views->as_array().size() > 1000000) { error = "glTF has too many bufferViews"; return false; }
        for (size_t i = 0; i < views->as_array().size(); ++i) {
            const Json& bv = views->as_array()[i];
            if (!bv.is_object()) { error = "glTF bufferView " + std::to_string(i) + " is not an object"; return false; }
            BufferViewInfo info;
            info.buffer = jint(bv, "buffer", -1);
            const double off = jnumber(bv, "byteOffset", 0.0);
            const double len = jnumber(bv, "byteLength", -1.0);
            const double stride = jnumber(bv, "byteStride", 0.0);
            if (!std::isfinite(off) || !std::isfinite(len) || !std::isfinite(stride) ||
                off < 0.0 || len < 0.0 || stride < 0.0) {
                error = "glTF bufferView " + std::to_string(i) + " has invalid offsets/length";
                return false;
            }
            info.byteOffset = static_cast<size_t>(off);
            info.byteLength = static_cast<size_t>(len);
            info.byteStride = static_cast<size_t>(stride);
            if (info.buffer < 0 || static_cast<size_t>(info.buffer) >= doc.buffers.size()) {
                error = "glTF bufferView " + std::to_string(i) + " references an invalid buffer";
                return false;
            }
            if (info.byteOffset > doc.buffers[static_cast<size_t>(info.buffer)].size() ||
                info.byteLength > doc.buffers[static_cast<size_t>(info.buffer)].size() - info.byteOffset) {
                error = "glTF bufferView " + std::to_string(i) + " reads past end of buffer";
                return false;
            }
            if (info.byteStride != 0 &&
                (info.byteStride < 4 || info.byteStride > 252 || info.byteStride % 4 != 0)) {
                error = "glTF bufferView " + std::to_string(i) + " has invalid byteStride " +
                        std::to_string(info.byteStride);
                return false;
            }
            doc.bufferViews.push_back(info);
        }
    }

    const Json* accessors = root.find("accessors");
    if (accessors && accessors->is_array()) {
        if (accessors->as_array().size() > 2000000) { error = "glTF has too many accessors"; return false; }
        for (size_t i = 0; i < accessors->as_array().size(); ++i) {
            const Json& acc = accessors->as_array()[i];
            if (!acc.is_object()) { error = "glTF accessor " + std::to_string(i) + " is not an object"; return false; }
            AccessorInfo info;
            info.bufferView = jint(acc, "bufferView", -1);
            const double off = jnumber(acc, "byteOffset", 0.0);
            const double count = jnumber(acc, "count", -1.0);
            if (!std::isfinite(off) || !std::isfinite(count) || off < 0.0 || count < 0.0) {
                error = "glTF accessor " + std::to_string(i) + " has an invalid offset/count";
                return false;
            }
            info.byteOffset = static_cast<size_t>(off);
            info.count = static_cast<size_t>(count);
            info.componentType = jint(acc, "componentType", 0);
            info.components = type_components(jstring(acc, "type"));
            info.normalized = jbool(acc, "normalized", false);
            if (component_size(info.componentType) == 0 || info.components == 0) {
                error = "glTF accessor " + std::to_string(i) + " has an unsupported componentType/type";
                return false;
            }
            doc.accessors.push_back(info);
        }
    }
    return true;
}

bool read_accessor(const GltfDoc& doc, int index, std::vector<double>& out, int& out_components,
                   std::string& error) {
    out.clear();
    out_components = 0;
    if (index < 0 || static_cast<size_t>(index) >= doc.accessors.size()) {
        error = "glTF accessor index out of range: " + std::to_string(index);
        return false;
    }
    const AccessorInfo& acc = doc.accessors[static_cast<size_t>(index)];
    const int csize = component_size(acc.componentType);
    if (csize == 0 || acc.components <= 0 || acc.components > 16) {
        error = "glTF accessor " + std::to_string(index) + " has an unsupported type";
        return false;
    }
    if (acc.count > (1ull << 26)) {
        error = "glTF accessor " + std::to_string(index) + " exceeds accessor element cap";
        return false;
    }
    out_components = acc.components;
    if (acc.bufferView < 0) {
        if (acc.count == 0) return true;
        error = "glTF accessor " + std::to_string(index) + " has no bufferView (sparse accessors unsupported)";
        return false;
    }
    if (static_cast<size_t>(acc.bufferView) >= doc.bufferViews.size()) {
        error = "glTF accessor " + std::to_string(index) + " references an invalid bufferView";
        return false;
    }
    const BufferViewInfo& view = doc.bufferViews[static_cast<size_t>(acc.bufferView)];
    if (view.buffer < 0 || static_cast<size_t>(view.buffer) >= doc.buffers.size()) {
        error = "glTF bufferView references an invalid buffer";
        return false;
    }
    const size_t element_size = static_cast<size_t>(csize) * static_cast<size_t>(acc.components);
    const size_t stride = view.byteStride ? view.byteStride : element_size;
    if (stride < element_size) {
        error = "glTF accessor " + std::to_string(index) + " stride is smaller than element size";
        return false;
    }
    if (acc.byteOffset > view.byteLength || element_size > view.byteLength - acc.byteOffset) {
        error = "glTF accessor reads past end of bufferView";
        return false;
    }
    if (acc.count > 0) {
        const size_t remaining = view.byteLength - acc.byteOffset - element_size;
        if (acc.count - 1 > remaining / stride) {
            error = "glTF accessor reads past end of bufferView";
            return false;
        }
    }
    if (acc.count > std::numeric_limits<size_t>::max() / static_cast<size_t>(acc.components)) {
        error = "glTF accessor count overflows";
        return false;
    }
    const auto& buffer = doc.buffers[static_cast<size_t>(view.buffer)];
    const size_t base = view.byteOffset + acc.byteOffset;
    if (base > buffer.size() || buffer.size() - base < element_size) {
        error = "glTF accessor reads past end of buffer";
        return false;
    }
    out.resize(acc.count * static_cast<size_t>(acc.components));
    const uint8_t* data = buffer.data() + base;
    for (size_t i = 0; i < acc.count; ++i) {
        const uint8_t* elem = data + i * stride;
        for (int c = 0; c < acc.components; ++c) {
            const uint8_t* src = elem + static_cast<size_t>(c) * static_cast<size_t>(csize);
            double value = 0.0;
            switch (acc.componentType) {
                case 5120: {
                    int8_t v = 0; std::memcpy(&v, src, 1);
                    value = acc.normalized ? std::max(-1.0, static_cast<double>(v) / 127.0)
                                           : static_cast<double>(v);
                    break;
                }
                case 5121: {
                    uint8_t v = 0; std::memcpy(&v, src, 1);
                    value = acc.normalized ? static_cast<double>(v) / 255.0 : static_cast<double>(v);
                    break;
                }
                case 5122: {
                    int16_t v = 0; std::memcpy(&v, src, 2);
                    value = acc.normalized ? std::max(-1.0, static_cast<double>(v) / 32767.0)
                                           : static_cast<double>(v);
                    break;
                }
                case 5123: {
                    uint16_t v = 0; std::memcpy(&v, src, 2);
                    value = acc.normalized ? static_cast<double>(v) / 65535.0 : static_cast<double>(v);
                    break;
                }
                case 5125: {
                    uint32_t v = 0; std::memcpy(&v, src, 4);
                    value = acc.normalized ? static_cast<double>(v) / 4294967295.0 : static_cast<double>(v);
                    break;
                }
                case 5126: {
                    float v = 0.0f; std::memcpy(&v, src, 4);
                    value = static_cast<double>(v);
                    break;
                }
                default: break;
            }
            out[i * static_cast<size_t>(acc.components) + static_cast<size_t>(c)] = value;
        }
    }
    return true;
}

bool finite_array(const std::vector<double>& v) {
    for (double x : v) if (!std::isfinite(x)) return false;
    return true;
}

bool parse_images_textures_materials(const Json& root, GltfDoc& doc,
                                     SkinnedModelData& out, const std::vector<uint8_t>& file_bytes,
                                     const SkinnedLoadLimits& limits, std::string& error) {
    (void)file_bytes;
    std::vector<int> image_to_texture_index;
    const Json* images = root.find("images");
    if (images && images->is_array()) {
        if (images->as_array().size() > limits.max_textures) {
            error = "glTF image count " + std::to_string(images->as_array().size()) +
                    " exceeds cap " + std::to_string(limits.max_textures);
            return false;
        }
        for (size_t i = 0; i < images->as_array().size(); ++i) {
            const Json& image = images->as_array()[i];
            std::vector<uint8_t> bytes;
            std::string image_error;
            bool got = false;
            bool fatal_image = false;
            if (!image.is_object()) {
                image_error = "image is not an object";
                fatal_image = true;
            } else {
                const std::string uri = jstring(image, "uri");
                if (!uri.empty()) {
                    if (uri.rfind("data:", 0) == 0) {
                        got = decode_data_uri_limited(uri, limits.max_data_uri_bytes, bytes, image_error);
                        if (!got) {
                            image_error = "image data URI: " + image_error;
                            fatal_image = true;
                        }
                    } else {
                        fs::path resolved;
                        if (!local_uri_path(uri, doc.base_dir, "image", resolved, image_error)) {
                            fatal_image = true;
                        } else {
                            got = read_file_limited(resolved, limits.max_data_uri_bytes, bytes, image_error);
                        }
                    }
                } else {
                    const int view_index = jint(image, "bufferView", -1);
                    if (view_index >= 0 && static_cast<size_t>(view_index) < doc.bufferViews.size()) {
                        const BufferViewInfo& view = doc.bufferViews[static_cast<size_t>(view_index)];
                        if (view.buffer >= 0 && static_cast<size_t>(view.buffer) < doc.buffers.size() &&
                            view.byteLength <= limits.max_data_uri_bytes) {
                            const auto& buffer = doc.buffers[static_cast<size_t>(view.buffer)];
                            if (view.byteOffset <= buffer.size() && view.byteLength <= buffer.size() - view.byteOffset) {
                                bytes.assign(buffer.begin() + static_cast<std::ptrdiff_t>(view.byteOffset),
                                             buffer.begin() + static_cast<std::ptrdiff_t>(view.byteOffset + view.byteLength));
                                got = true;
                            } else {
                                image_error = "image bufferView reads past end of buffer";
                            }
                        } else {
                            image_error = "image bufferView is invalid or exceeds image byte cap";
                        }
                    } else {
                        image_error = "glTF image has no usable source";
                    }
                }
            }
            if (!got) {
                if (fatal_image) {
                    error = "glTF image " + std::to_string(i) + ": " + image_error;
                    return false;
                }
                out.warnings.push_back("skipped glTF image " + std::to_string(i) + ": " + image_error);
                image_to_texture_index.push_back(-1);
                continue;
            }
            crumblt::assets::TextureData texture;
            std::string decode_error;
            if (!crumblt::assets::load_texture_from_memory_limited(
                    bytes.data(), bytes.size(), limits.max_texture_dimension, texture, decode_error)) {
                out.warnings.push_back("skipped glTF image " + std::to_string(i) + ": " + decode_error);
                image_to_texture_index.push_back(-1);
                continue;
            }
            const std::string uri = jstring(image, "uri");
            texture.source = !uri.empty() ? uri : jstring(image, "name", "embedded");
            out.textures.push_back(std::move(texture));
            image_to_texture_index.push_back(static_cast<int>(out.textures.size() - 1));
        }
    }

    std::vector<int> texture_to_texture_index;
    const Json* textures = root.find("textures");
    if (textures && textures->is_array()) {
        if (textures->as_array().size() > limits.max_textures) {
            error = "glTF texture count " + std::to_string(textures->as_array().size()) +
                    " exceeds cap " + std::to_string(limits.max_textures);
            return false;
        }
        for (const Json& tex : textures->as_array()) {
            const int source = jint(tex, "source", -1);
            int mapped = -1;
            if (source >= 0 && static_cast<size_t>(source) < image_to_texture_index.size()) {
                mapped = image_to_texture_index[static_cast<size_t>(source)];
            }
            texture_to_texture_index.push_back(mapped);
        }
    }

    const Json* materials = root.find("materials");
    if (materials && materials->is_array()) {
        if (materials->as_array().size() > 256) {
            error = "glTF material count exceeds cap 256";
            return false;
        }
        for (const Json& mat : materials->as_array()) {
            if (!mat.is_object()) { error = "glTF material is not an object"; return false; }
            crumblt::assets::MaterialData data;
            data.name = jstring(mat, "name", "material");
            const Json* pbr = mat.find("pbrMetallicRoughness");
            if (pbr && pbr->is_object()) {
                const Json* factor = pbr->find("baseColorFactor");
                if (factor && factor->is_array() && factor->as_array().size() >= 3) {
                    data.base_color = math::Vec3(
                        static_cast<float>(factor->as_array()[0].as_number(1.0)),
                        static_cast<float>(factor->as_array()[1].as_number(1.0)),
                        static_cast<float>(factor->as_array()[2].as_number(1.0)));
                }
                if (factor && factor->is_array() && factor->as_array().size() >= 4) {
                    data.alpha = static_cast<float>(factor->as_array()[3].as_number(1.0));
                }
                data.metallic = static_cast<float>(jnumber(*pbr, "metallicFactor", 1.0));
                data.roughness = static_cast<float>(jnumber(*pbr, "roughnessFactor", 1.0));
                const Json* tex_info = pbr->find("baseColorTexture");
                if (tex_info && tex_info->is_object()) {
                    const int tex_index = jint(*tex_info, "index", -1);
                    if (tex_index >= 0 && static_cast<size_t>(tex_index) < texture_to_texture_index.size()) {
                        data.texture_index = texture_to_texture_index[static_cast<size_t>(tex_index)];
                    }
                }
            }
            const Json* emissive = mat.find("emissiveFactor");
            if (emissive && emissive->is_array() && emissive->as_array().size() >= 3) {
                data.emissive = math::Vec3(
                    static_cast<float>(emissive->as_array()[0].as_number(0.0)),
                    static_cast<float>(emissive->as_array()[1].as_number(0.0)),
                    static_cast<float>(emissive->as_array()[2].as_number(0.0)));
            }
            data.alpha_mode = jstring(mat, "alphaMode", "OPAQUE");
            data.double_sided = jbool(mat, "doubleSided", false);
            out.materials.push_back(data);
        }
    }
    return true;
}

math::Vec3 vec3_from_json(const Json* arr, const math::Vec3& fallback, bool& ok) {
    if (!arr || !arr->is_array() || arr->as_array().size() < 3) return fallback;
    for (size_t i = 0; i < 3; ++i) {
        if (!arr->as_array()[i].is_number() || !std::isfinite(arr->as_array()[i].as_number())) { ok = false; return fallback; }
    }
    return math::Vec3(static_cast<float>(arr->as_array()[0].as_number()),
                      static_cast<float>(arr->as_array()[1].as_number()),
                      static_cast<float>(arr->as_array()[2].as_number()));
}

math::Quat quat_from_json(const Json* arr, bool& ok) {
    if (!arr || !arr->is_array() || arr->as_array().size() < 4) return math::Quat::identity();
    for (size_t i = 0; i < 4; ++i) {
        if (!arr->as_array()[i].is_number() || !std::isfinite(arr->as_array()[i].as_number())) {
            ok = false; return math::Quat::identity();
        }
    }
    const double x = arr->as_array()[0].as_number();
    const double y = arr->as_array()[1].as_number();
    const double z = arr->as_array()[2].as_number();
    const double w = arr->as_array()[3].as_number();
    return normalize_quat(math::Quat(static_cast<float>(x), static_cast<float>(y),
                                     static_cast<float>(z), static_cast<float>(w)));
}

bool decompose_matrix(const double m_in[16], math::Transform& out, std::string& error) {
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(m_in[i])) { error = "glTF node matrix contains a non-finite value"; return false; }
    }
    const double t[3] = {m_in[12], m_in[13], m_in[14]};
    double c0[3] = {m_in[0], m_in[1], m_in[2]};
    double c1[3] = {m_in[4], m_in[5], m_in[6]};
    double c2[3] = {m_in[8], m_in[9], m_in[10]};
    auto len3 = [](const double c[3]) { return std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]); };
    double sx = len3(c0), sy = len3(c1), sz = len3(c2);
    const double det = c0[0] * (c1[1] * c2[2] - c1[2] * c2[1]) -
                       c1[0] * (c0[1] * c2[2] - c0[2] * c2[1]) +
                       c2[0] * (c0[1] * c1[2] - c0[2] * c1[1]);
    if (det < 0.0) { sx = -sx; for (int i = 0; i < 3; ++i) c0[i] = -c0[i]; }
    auto normalize3 = [](double c[3], double& len) {
        if (len > 1e-12) { c[0] /= len; c[1] /= len; c[2] /= len; }
        else { c[0] = c[1] = c[2] = 0.0; len = 0.0; }
    };
    normalize3(c0, sx); normalize3(c1, sy); normalize3(c2, sz);
    if (std::fabs(sx) < 1e-12 || std::fabs(sy) < 1e-12 || std::fabs(sz) < 1e-12) {
        // Degenerate basis: keep translation and scale, use identity rotation.
        out.position = math::Vec3(static_cast<float>(t[0]), static_cast<float>(t[1]), static_cast<float>(t[2]));
        out.rotation = math::Quat::identity();
        out.scale = math::Vec3(static_cast<float>(sx), static_cast<float>(sy), static_cast<float>(sz));
        return true;
    }
    // R[row][col] with columns c0,c1,c2.
    const double r00 = c0[0], r01 = c1[0], r02 = c2[0];
    const double r10 = c0[1], r11 = c1[1], r12 = c2[1];
    const double r20 = c0[2], r21 = c1[2], r22 = c2[2];
    const double trace = r00 + r11 + r22;
    double qx, qy, qz, qw;
    if (trace > 0.0) {
        const double s = std::sqrt(trace + 1.0) * 2.0;
        qw = 0.25 * s;
        qx = (r21 - r12) / s;
        qy = (r02 - r20) / s;
        qz = (r10 - r01) / s;
    } else if (r00 > r11 && r00 > r22) {
        const double s = std::sqrt(1.0 + r00 - r11 - r22) * 2.0;
        qw = (r21 - r12) / s;
        qx = 0.25 * s;
        qy = (r01 + r10) / s;
        qz = (r02 + r20) / s;
    } else if (r11 > r22) {
        const double s = std::sqrt(1.0 + r11 - r00 - r22) * 2.0;
        qw = (r02 - r20) / s;
        qx = (r01 + r10) / s;
        qy = 0.25 * s;
        qz = (r12 + r21) / s;
    } else {
        const double s = std::sqrt(1.0 + r22 - r00 - r11) * 2.0;
        qw = (r10 - r01) / s;
        qx = (r02 + r20) / s;
        qy = (r12 + r21) / s;
        qz = 0.25 * s;
    }
    out.position = math::Vec3(static_cast<float>(t[0]), static_cast<float>(t[1]), static_cast<float>(t[2]));
    out.rotation = normalize_quat(math::Quat(static_cast<float>(qx), static_cast<float>(qy),
                                             static_cast<float>(qz), static_cast<float>(qw)));
    out.scale = math::Vec3(static_cast<float>(sx), static_cast<float>(sy), static_cast<float>(sz));
    return true;
}

bool parse_nodes(const Json& root, SkinnedModelData& out, std::vector<int>& raw_mesh,
                 std::vector<int>& raw_skin, const SkinnedLoadLimits& limits, std::string& error) {
    const Json* nodes = root.find("nodes");
    if (!nodes || !nodes->is_array() || nodes->as_array().empty()) {
        error = "glTF has no nodes";
        return false;
    }
    const size_t n = nodes->as_array().size();
    if (n > limits.max_nodes) {
        error = "glTF node count " + std::to_string(n) + " exceeds cap " + std::to_string(limits.max_nodes);
        return false;
    }
    out.nodes.resize(n);
    raw_mesh.assign(n, -1);
    raw_skin.assign(n, -1);
    for (size_t i = 0; i < n; ++i) {
        const Json& node = nodes->as_array()[i];
        if (!node.is_object()) { error = "glTF node " + std::to_string(i) + " is not an object"; return false; }
        ModelNode& dst = out.nodes[i];
        dst.name = jstring(node, "name");
        if (dst.name.empty()) dst.name = "node_" + std::to_string(i);
        raw_mesh[i] = jint(node, "mesh", -1);
        raw_skin[i] = jint(node, "skin", -1);
        const Json* matrix = node.find("matrix");
        if (matrix && matrix->is_array() && matrix->as_array().size() >= 16) {
            double m[16]{};
            bool ok = true;
            for (size_t k = 0; k < 16; ++k) {
                if (!matrix->as_array()[k].is_number() || !std::isfinite(matrix->as_array()[k].as_number())) {
                    ok = false; break;
                }
                m[k] = matrix->as_array()[k].as_number();
            }
            if (!ok) { error = "glTF node '" + dst.name + "' matrix contains a non-finite value"; return false; }
            std::string derr;
            if (!decompose_matrix(m, dst.local, derr)) { error = derr + " (node '" + dst.name + "')"; return false; }
        } else {
            bool ok = true;
            const math::Vec3 t = vec3_from_json(node.find("translation"), math::Vec3(0.0f, 0.0f, 0.0f), ok);
            if (!ok) { error = "glTF node '" + dst.name + "' has an invalid translation"; return false; }
            const math::Quat r = quat_from_json(node.find("rotation"), ok);
            if (!ok) { error = "glTF node '" + dst.name + "' has an invalid rotation"; return false; }
            const math::Vec3 s = vec3_from_json(node.find("scale"), math::Vec3(1.0f, 1.0f, 1.0f), ok);
            if (!ok) { error = "glTF node '" + dst.name + "' has an invalid scale"; return false; }
            dst.local = math::Transform(t, r, s);
        }
        const Json* children = node.find("children");
        if (children && children->is_array()) {
            for (const Json& child : children->as_array()) {
                if (!child.is_number() || !std::isfinite(child.as_number())) {
                    error = "glTF node '" + dst.name + "' has an invalid child index";
                    return false;
                }
                const int child_index = static_cast<int>(std::llround(child.as_number()));
                if (child_index < 0 || static_cast<size_t>(child_index) >= n) {
                    error = "glTF node '" + dst.name + "' references child " + std::to_string(child_index) +
                            " out of range";
                    return false;
                }
                if (out.nodes[static_cast<size_t>(child_index)].parent >= 0) {
                    error = "glTF node " + std::to_string(child_index) + " has multiple parents";
                    return false;
                }
                out.nodes[static_cast<size_t>(child_index)].parent = static_cast<int>(i);
                dst.children.push_back(child_index);
            }
        }
    }
    for (size_t i = 0; i < n; ++i) {
        int cursor = out.nodes[i].parent;
        size_t steps = 0;
        while (cursor >= 0) {
            if (static_cast<size_t>(cursor) >= n || ++steps > n) {
                error = "glTF node hierarchy contains a cycle";
                return false;
            }
            cursor = out.nodes[static_cast<size_t>(cursor)].parent;
        }
    }
    return true;
}

bool parse_skins(const Json& root, GltfDoc& doc, SkinnedModelData& out,
                 const SkinnedLoadLimits& limits, std::string& error) {
    const Json* skins = root.find("skins");
    if (!skins || !skins->is_array() || skins->as_array().empty()) {
        error = "glTF has no skin (not a skinned model); skinned avatars require at least one skin";
        return false;
    }
    if (skins->as_array().size() > limits.max_nodes) {
        error = "glTF skin count exceeds cap";
        return false;
    }
    const size_t node_count = out.nodes.size();
    for (size_t si = 0; si < skins->as_array().size(); ++si) {
        const Json& skin = skins->as_array()[si];
        if (!skin.is_object()) { error = "glTF skin " + std::to_string(si) + " is not an object"; return false; }
        const Json* joints = skin.find("joints");
        if (!joints || !joints->is_array() || joints->as_array().empty()) {
            error = "glTF skin " + std::to_string(si) + " has zero joints";
            return false;
        }
        const size_t joint_count = joints->as_array().size();
        if (joint_count > limits.max_joints) {
            error = "glTF skin " + std::to_string(si) + " joint count " + std::to_string(joint_count) +
                    " exceeds cap " + std::to_string(limits.max_joints);
            return false;
        }
        Skeleton skeleton;
        std::vector<int> node_to_joint(node_count, -1);
        skeleton.joints.resize(joint_count);
        for (size_t j = 0; j < joint_count; ++j) {
            const Json& jv = joints->as_array()[j];
            if (!jv.is_number() || !std::isfinite(jv.as_number())) {
                error = "glTF skin " + std::to_string(si) + " has a non-numeric joint index";
                return false;
            }
            const int node_index = static_cast<int>(std::llround(jv.as_number()));
            if (node_index < 0 || static_cast<size_t>(node_index) >= node_count) {
                error = "glTF skin " + std::to_string(si) + " joint " + std::to_string(j) +
                        " references node " + std::to_string(node_index) + " out of range";
                return false;
            }
            if (node_to_joint[static_cast<size_t>(node_index)] >= 0) {
                error = "glTF skin " + std::to_string(si) + " lists node " + std::to_string(node_index) +
                        " more than once";
                return false;
            }
            node_to_joint[static_cast<size_t>(node_index)] = static_cast<int>(j);
        }
        std::unordered_map<std::string, int> seen_names;
        for (size_t j = 0; j < joint_count; ++j) {
            const int node_index = static_cast<int>(std::llround(joints->as_array()[j].as_number()));
            const ModelNode& node = out.nodes[static_cast<size_t>(node_index)];
            Joint& joint = skeleton.joints[j];
            joint.name = node.name;
            joint.node_index = node_index;
            joint.rest_local = node.local;
            joint.parent = -1;
            int cursor = node.parent;
            size_t guard = 0;
            while (cursor >= 0 && static_cast<size_t>(cursor) < node_count && ++guard <= node_count) {
                const int parent_joint = node_to_joint[static_cast<size_t>(cursor)];
                if (parent_joint >= 0) { joint.parent = parent_joint; break; }
                cursor = out.nodes[static_cast<size_t>(cursor)].parent;
            }
            const auto dup = seen_names.find(joint.name);
            if (dup != seen_names.end()) {
                error = "glTF skin " + std::to_string(si) + " has duplicate joint name '" + joint.name + "'";
                return false;
            }
            seen_names[joint.name] = static_cast<int>(j);
            joint.inverse_bind = Mat4::identity();
        }

        const int ibm_accessor = jint(skin, "inverseBindMatrices", -1);
        if (ibm_accessor >= 0) {
            std::vector<double> mats;
            int comps = 0;
            if (!read_accessor(doc, ibm_accessor, mats, comps, error)) {
                error = "glTF skin " + std::to_string(si) + " inverseBindMatrices: " + error;
                return false;
            }
            if (comps != 16 || mats.size() / 16 < joint_count) {
                error = "glTF skin " + std::to_string(si) + " inverseBindMatrices has fewer than " +
                        std::to_string(joint_count) + " MAT4 entries";
                return false;
            }
            if (!finite_array(mats)) {
                error = "glTF skin " + std::to_string(si) + " inverseBindMatrices contains a non-finite value";
                return false;
            }
            for (size_t j = 0; j < joint_count; ++j) {
                for (int k = 0; k < 16; ++k) {
                    skeleton.joints[j].inverse_bind.m[k] = static_cast<float>(mats[j * 16 + static_cast<size_t>(k)]);
                }
            }
        }
        skeleton.rebuild_lookup();
        const int skeleton_root = jint(skin, "skeleton", -1);
        if (skeleton_root >= 0 && static_cast<size_t>(skeleton_root) < node_count) {
            const int root_joint = skeleton.joint_for_node(skeleton_root);
            if (root_joint >= 0) skeleton.root_joint = root_joint;
        }
        for (size_t j = 0; j < joint_count; ++j) {
            ModelNode& node = out.nodes[static_cast<size_t>(skeleton.joints[j].node_index)];
            if (!node.is_joint) {
                node.is_joint = true;
                node.joint_index = static_cast<int>(j);
            }
        }
        out.skeletons.push_back(std::move(skeleton));
    }
    return true;
}

math::Vec3 cross3(const math::Vec3& a, const math::Vec3& b) {
    return math::Vec3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}

bool parse_meshes(const Json& root, const GltfDoc& doc, SkinnedModelData& out,
                  const std::vector<int>& raw_mesh, const std::vector<int>& raw_skin,
                  const SkinnedLoadLimits& limits, std::string& error) {
    const Json* meshes = root.find("meshes");
    size_t total_vertices = 0;
    size_t total_triangles = 0;
    for (size_t node_index = 0; node_index < out.nodes.size(); ++node_index) {
        if (raw_mesh[node_index] < 0) continue;
        ModelNode& node = out.nodes[node_index];
        if (raw_skin[node_index] < 0 || static_cast<size_t>(raw_skin[node_index]) >= out.skeletons.size()) {
            error = "glTF mesh node '" + node.name + "' has no valid skin; skinned avatar meshes require a skin";
            return false;
        }
        if (!meshes || !meshes->is_array() || static_cast<size_t>(raw_mesh[node_index]) >= meshes->as_array().size()) {
            error = "glTF node '" + node.name + "' references mesh " + std::to_string(raw_mesh[node_index]) +
                    " out of range";
            return false;
        }
        const Json& mesh_json = meshes->as_array()[static_cast<size_t>(raw_mesh[node_index])];
        if (!mesh_json.is_object()) { error = "glTF mesh is not an object"; return false; }
        const std::string mesh_name = jstring(mesh_json, "name", node.name);
        const Json* primitives = mesh_json.find("primitives");
        if (!primitives || !primitives->is_array() || primitives->as_array().empty()) {
            error = "glTF mesh '" + mesh_name + "' has no primitives";
            return false;
        }
        SkinnedMeshData mesh_out;
        mesh_out.name = mesh_name;
        mesh_out.node_index = static_cast<int>(node_index);
        mesh_out.skin_index = raw_skin[node_index];
        const size_t skin_joint_count = out.skeletons[static_cast<size_t>(mesh_out.skin_index)].joints.size();

        for (size_t p = 0; p < primitives->as_array().size(); ++p) {
            const Json& prim = primitives->as_array()[p];
            if (!prim.is_object()) { error = "glTF mesh '" + mesh_name + "' primitive is not an object"; return false; }
            const int mode = jint(prim, "mode", 4);
            if (mode != 4) {
                out.warnings.push_back("skipped non-triangle primitive (mode " + std::to_string(mode) +
                                       ") in mesh '" + mesh_name + "'");
                continue;
            }
            const Json* attrs = prim.find("attributes");
            if (!attrs || !attrs->is_object()) {
                error = "glTF primitive missing attributes in mesh '" + mesh_name + "'";
                return false;
            }
            if (attrs->find("JOINTS_1") || attrs->find("WEIGHTS_1")) {
                error = "glTF vertex uses more than 4 skin influences (JOINTS_1/WEIGHTS_1 unsupported; max 4) in mesh '" +
                        mesh_name + "'";
                return false;
            }
            const int pos_index = jint(*attrs, "POSITION", -1);
            if (pos_index < 0) { error = "glTF primitive missing POSITION in mesh '" + mesh_name + "'"; return false; }
            std::vector<double> positions, normals, uvs, joints_raw, weights_raw;
            int pos_comps = 0, normal_comps = 0, uv_comps = 0, joint_comps = 0, weight_comps = 0;
            if (!read_accessor(doc, pos_index, positions, pos_comps, error)) {
                error = "glTF POSITION in mesh '" + mesh_name + "': " + error;
                return false;
            }
            if (pos_comps != 3) { error = "glTF POSITION accessor is not VEC3 in mesh '" + mesh_name + "'"; return false; }
            if (!finite_array(positions)) { error = "glTF POSITION contains a non-finite value in mesh '" + mesh_name + "'"; return false; }
            const size_t vertex_count = positions.size() / 3;
            if (vertex_count == 0) { error = "glTF primitive has no vertices in mesh '" + mesh_name + "'"; return false; }
            if (vertex_count > limits.max_vertices || total_vertices + vertex_count > limits.max_vertices) {
                error = "glTF vertex count exceeds cap " + std::to_string(limits.max_vertices) +
                        " (mesh '" + mesh_name + "')";
                return false;
            }
            bool has_normals = false;
            const int normal_index = jint(*attrs, "NORMAL", -1);
            if (normal_index >= 0) {
                if (!read_accessor(doc, normal_index, normals, normal_comps, error)) {
                    error = "glTF NORMAL in mesh '" + mesh_name + "': " + error;
                    return false;
                }
                if (normal_comps != 3 || normals.size() != vertex_count * 3) {
                    error = "glTF NORMAL count/type does not match POSITION in mesh '" + mesh_name + "'";
                    return false;
                }
                if (!finite_array(normals)) { error = "glTF NORMAL contains a non-finite value in mesh '" + mesh_name + "'"; return false; }
                has_normals = true;
            }
            bool has_uvs = false;
            const int uv_index = jint(*attrs, "TEXCOORD_0", -1);
            if (uv_index >= 0) {
                if (!read_accessor(doc, uv_index, uvs, uv_comps, error)) {
                    error = "glTF TEXCOORD_0 in mesh '" + mesh_name + "': " + error;
                    return false;
                }
                if (uv_comps != 2 || uvs.size() != vertex_count * 2) {
                    error = "glTF TEXCOORD_0 count/type does not match POSITION in mesh '" + mesh_name + "'";
                    return false;
                }
                if (!finite_array(uvs)) { error = "glTF TEXCOORD_0 contains a non-finite value in mesh '" + mesh_name + "'"; return false; }
                has_uvs = true;
            }
            const int joints_index = jint(*attrs, "JOINTS_0", -1);
            if (joints_index < 0) { error = "skinned primitive missing JOINTS_0 in mesh '" + mesh_name + "'"; return false; }
            if (static_cast<size_t>(joints_index) >= doc.accessors.size()) {
                error = "glTF JOINTS_0 accessor index out of range in mesh '" + mesh_name + "'";
                return false;
            }
            {
                const AccessorInfo& ja = doc.accessors[static_cast<size_t>(joints_index)];
                if (ja.components != 4 || (ja.componentType != 5121 && ja.componentType != 5123) || ja.normalized) {
                    error = "glTF JOINTS_0 must be unnormalized VEC4 unsigned byte/short in mesh '" + mesh_name + "'";
                    return false;
                }
            }
            if (!read_accessor(doc, joints_index, joints_raw, joint_comps, error)) {
                error = "glTF JOINTS_0 in mesh '" + mesh_name + "': " + error;
                return false;
            }
            if (joint_comps != 4 || joints_raw.size() != vertex_count * 4) {
                error = "glTF JOINTS_0 count/type does not match POSITION in mesh '" + mesh_name + "'";
                return false;
            }
            const int weights_index = jint(*attrs, "WEIGHTS_0", -1);
            if (weights_index < 0) { error = "skinned primitive missing WEIGHTS_0 in mesh '" + mesh_name + "'"; return false; }
            if (!read_accessor(doc, weights_index, weights_raw, weight_comps, error)) {
                error = "glTF WEIGHTS_0 in mesh '" + mesh_name + "': " + error;
                return false;
            }
            if (weight_comps != 4 || weights_raw.size() != vertex_count * 4) {
                error = "glTF WEIGHTS_0 count/type does not match POSITION in mesh '" + mesh_name + "'";
                return false;
            }

            std::vector<uint32_t> indices;
            const int indices_index = jint(prim, "indices", -1);
            if (indices_index >= 0) {
                if (static_cast<size_t>(indices_index) >= doc.accessors.size()) {
                    error = "glTF indices accessor index out of range in mesh '" + mesh_name + "'";
                    return false;
                }
                const AccessorInfo& ia = doc.accessors[static_cast<size_t>(indices_index)];
                if (ia.components != 1 || (ia.componentType != 5121 && ia.componentType != 5123 && ia.componentType != 5125)) {
                    error = "glTF indices must be SCALAR unsigned byte/short/int in mesh '" + mesh_name + "'";
                    return false;
                }
                if (ia.count % 3 != 0) {
                    error = "glTF index count is not a multiple of 3 in mesh '" + mesh_name + "'";
                    return false;
                }
                if (total_triangles + ia.count / 3 > limits.max_triangles) {
                    error = "glTF triangle count exceeds cap " + std::to_string(limits.max_triangles) +
                            " (mesh '" + mesh_name + "')";
                    return false;
                }
                std::vector<double> raw_indices;
                int idx_comps = 0;
                if (!read_accessor(doc, indices_index, raw_indices, idx_comps, error)) {
                    error = "glTF indices in mesh '" + mesh_name + "': " + error;
                    return false;
                }
                indices.reserve(raw_indices.size());
                for (double value : raw_indices) {
                    if (!std::isfinite(value) || std::fabs(value - std::round(value)) > 1e-6) {
                        error = "glTF index is not an integer in mesh '" + mesh_name + "'";
                        return false;
                    }
                    const long long iv = static_cast<long long>(std::llround(value));
                    if (iv < 0 || static_cast<size_t>(iv) >= vertex_count) {
                        error = "glTF index out of range in mesh '" + mesh_name + "'";
                        return false;
                    }
                    indices.push_back(static_cast<uint32_t>(iv));
                }
                if (indices.size() < 3) { error = "glTF primitive has fewer than 3 indices in mesh '" + mesh_name + "'"; return false; }
            } else {
                if (vertex_count % 3 != 0) {
                    error = "non-indexed glTF primitive vertex count is not a multiple of 3 in mesh '" + mesh_name + "'";
                    return false;
                }
                if (total_triangles + vertex_count / 3 > limits.max_triangles) {
                    error = "glTF triangle count exceeds cap " + std::to_string(limits.max_triangles) +
                            " (mesh '" + mesh_name + "')";
                    return false;
                }
                indices.resize(vertex_count);
                for (size_t i = 0; i < vertex_count; ++i) indices[i] = static_cast<uint32_t>(i);
            }

            SkinnedPrimitive prim_out;
            prim_out.name = mesh_name + "_" + std::to_string(p);
            prim_out.vertices.resize(vertex_count);
            size_t off_weights = 0;
            float max_deviation = 0.0f;
            math::Vec3 bmin(std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
            math::Vec3 bmax(std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest());
            for (size_t i = 0; i < vertex_count; ++i) {
                SkinnedVertex& v = prim_out.vertices[i];
                v.position = math::Vec3(static_cast<float>(positions[i * 3 + 0]),
                                        static_cast<float>(positions[i * 3 + 1]),
                                        static_cast<float>(positions[i * 3 + 2]));
                if (has_normals) {
                    v.normal = math::Vec3(static_cast<float>(normals[i * 3 + 0]),
                                          static_cast<float>(normals[i * 3 + 1]),
                                          static_cast<float>(normals[i * 3 + 2]));
                } else {
                    v.normal = math::Vec3(0.0f, 0.0f, 0.0f);
                }
                if (has_uvs) {
                    v.u = static_cast<float>(uvs[i * 2 + 0]);
                    v.v = static_cast<float>(uvs[i * 2 + 1]);
                } else {
                    v.u = v.position.x + 0.5f;
                    v.v = v.position.z + 0.5f;
                }
                float weight_sum = 0.0f;
                for (size_t k = 0; k < 4; ++k) {
                    const double jd = joints_raw[i * 4 + k];
                    if (!std::isfinite(jd) || std::fabs(jd - std::round(jd)) > 1e-6) {
                        error = "glTF JOINTS_0 vertex " + std::to_string(i) + " is not an integer in mesh '" + mesh_name + "'";
                        return false;
                    }
                    const long long ji = static_cast<long long>(std::llround(jd));
                    if (ji < 0 || static_cast<size_t>(ji) >= skin_joint_count) {
                        error = "glTF JOINTS_0 vertex " + std::to_string(i) + " references joint " +
                                std::to_string(ji) + " outside skin (" + std::to_string(skin_joint_count) +
                                " joints) in mesh '" + mesh_name + "'";
                        return false;
                    }
                    v.joints[k] = static_cast<uint8_t>(ji);
                    const float w = static_cast<float>(weights_raw[i * 4 + k]);
                    if (!std::isfinite(w) || w < 0.0f) {
                        error = "glTF WEIGHTS_0 vertex " + std::to_string(i) +
                                " has a non-finite or negative weight in mesh '" + mesh_name + "'";
                        return false;
                    }
                    v.weights[k] = w;
                    weight_sum += w;
                }
                if (!std::isfinite(weight_sum) || weight_sum <= 1e-8f) {
                    error = "glTF WEIGHTS_0 vertex " + std::to_string(i) + " has zero total weight in mesh '" + mesh_name + "'";
                    return false;
                }
                const float deviation = std::fabs(weight_sum - 1.0f);
                if (deviation > limits.weight_normalization_tolerance) {
                    ++off_weights;
                    max_deviation = std::max(max_deviation, deviation);
                }
                for (size_t k = 0; k < 4; ++k) v.weights[k] /= weight_sum;
                bmin.x = std::min(bmin.x, v.position.x);
                bmin.y = std::min(bmin.y, v.position.y);
                bmin.z = std::min(bmin.z, v.position.z);
                bmax.x = std::max(bmax.x, v.position.x);
                bmax.y = std::max(bmax.y, v.position.y);
                bmax.z = std::max(bmax.z, v.position.z);
            }
            if (off_weights > 0) {
                out.warnings.push_back("renormalized " + std::to_string(off_weights) +
                                       " vertex weight set(s) with deviation up to " +
                                       std::to_string(max_deviation) + " in mesh '" + mesh_name + "'");
            }
            prim_out.indices = std::move(indices);
            prim_out.bounds_min = bmin;
            prim_out.bounds_max = bmax;
            int material_index = jint(prim, "material", -1);
            if (material_index >= 0 && static_cast<size_t>(material_index) >= out.materials.size()) {
                out.warnings.push_back("primitive material index " + std::to_string(material_index) +
                                       " out of range in mesh '" + mesh_name + "'; using default material");
                material_index = -1;
            }
            prim_out.material_index = material_index;

            if (!has_normals) {
                for (size_t i = 0; i + 2 < prim_out.indices.size(); i += 3) {
                    SkinnedVertex& a = prim_out.vertices[prim_out.indices[i + 0]];
                    SkinnedVertex& b = prim_out.vertices[prim_out.indices[i + 1]];
                    SkinnedVertex& c = prim_out.vertices[prim_out.indices[i + 2]];
                    const math::Vec3 n = cross3(b.position - a.position, c.position - a.position);
                    a.normal = a.normal + n;
                    b.normal = b.normal + n;
                    c.normal = c.normal + n;
                }
                for (SkinnedVertex& v : prim_out.vertices) {
                    const float len = v.normal.length();
                    v.normal = len > 1e-8f ? v.normal * (1.0f / len) : math::Vec3(0.0f, 1.0f, 0.0f);
                }
            }

            total_vertices += vertex_count;
            total_triangles += prim_out.indices.size() / 3;
            mesh_out.bounds_min = mesh_out.primitives.empty()
                ? bmin
                : math::Vec3(std::min(mesh_out.bounds_min.x, bmin.x), std::min(mesh_out.bounds_min.y, bmin.y),
                             std::min(mesh_out.bounds_min.z, bmin.z));
            mesh_out.bounds_max = mesh_out.primitives.empty()
                ? bmax
                : math::Vec3(std::max(mesh_out.bounds_max.x, bmax.x), std::max(mesh_out.bounds_max.y, bmax.y),
                             std::max(mesh_out.bounds_max.z, bmax.z));
            mesh_out.primitives.push_back(std::move(prim_out));
        }
        if (mesh_out.primitives.empty()) {
            out.warnings.push_back("mesh node '" + node.name + "' has no triangle geometry; skipped");
            continue;
        }
        node.mesh_index = static_cast<int>(out.meshes.size());
        node.skin_index = raw_skin[node_index];
        out.meshes.push_back(std::move(mesh_out));
    }
    if (out.meshes.empty()) {
        error = "glTF contains no skinned triangle geometry";
        return false;
    }
    out.has_geometry = true;
    return true;
}

bool parse_animations(const Json& root, const GltfDoc& doc, SkinnedModelData& out,
                      const SkinnedLoadLimits& limits, std::string& error) {
    const Json* animations = root.find("animations");
    if (!animations) return true;
    if (!animations->is_array()) { error = "glTF animations is not an array"; return false; }
    if (animations->as_array().size() > limits.max_clips) {
        error = "glTF clip count " + std::to_string(animations->as_array().size()) +
                " exceeds cap " + std::to_string(limits.max_clips);
        return false;
    }
    const Skeleton* primary = out.primary_skeleton();
    for (size_t ai = 0; ai < animations->as_array().size(); ++ai) {
        const Json& anim = animations->as_array()[ai];
        if (!anim.is_object()) { error = "glTF animation " + std::to_string(ai) + " is not an object"; return false; }
        AnimationClip clip;
        clip.name = jstring(anim, "name");
        if (clip.name.empty()) clip.name = "clip_" + std::to_string(ai);
        const Json* extras = anim.find("extras");
        if (extras && extras->is_object()) {
            clip.loop = jbool(*extras, "loop", true);
            clip.root_motion = jbool(*extras, "root_motion", jbool(*extras, "rootMotion", false));
        }
        const Json* channels = anim.find("channels");
        const Json* samplers = anim.find("samplers");
        if (!channels || !channels->is_array() || channels->as_array().empty()) {
            error = "animation clip '" + clip.name + "' has no channels";
            return false;
        }
        if (!samplers || !samplers->is_array() || samplers->as_array().empty()) {
            error = "animation clip '" + clip.name + "' has no samplers";
            return false;
        }
        if (channels->as_array().size() > limits.max_channels_per_clip) {
            error = "animation clip '" + clip.name + "' channel count " +
                    std::to_string(channels->as_array().size()) + " exceeds cap " +
                    std::to_string(limits.max_channels_per_clip);
            return false;
        }
        for (size_t ci = 0; ci < channels->as_array().size(); ++ci) {
            const Json& ch_json = channels->as_array()[ci];
            if (!ch_json.is_object()) { error = "animation clip '" + clip.name + "' channel is not an object"; return false; }
            const Json* target = ch_json.find("target");
            if (!target || !target->is_object()) {
                error = "animation clip '" + clip.name + "' channel " + std::to_string(ci) + " has no target";
                return false;
            }
            const int target_node = jint(*target, "node", -1);
            if (target_node < 0 || static_cast<size_t>(target_node) >= out.nodes.size()) {
                error = "animation clip '" + clip.name + "' channel " + std::to_string(ci) +
                        " targets node " + std::to_string(target_node) + " out of range";
                return false;
            }
            const std::string path_name = jstring(*target, "path");
            AnimationChannel::Path path;
            uint8_t components = 3;
            if (path_name == "translation") { path = AnimationChannel::Path::Translation; components = 3; }
            else if (path_name == "rotation") { path = AnimationChannel::Path::Rotation; components = 4; }
            else if (path_name == "scale") { path = AnimationChannel::Path::Scale; components = 3; }
            else if (path_name == "weights") {
                out.warnings.push_back("skipped morph-target weights channel in clip '" + clip.name + "'");
                continue;
            } else {
                error = "animation clip '" + clip.name + "' channel " + std::to_string(ci) +
                        " has unsupported target path '" + path_name + "'";
                return false;
            }
            const int sampler_index = jint(ch_json, "sampler", -1);
            if (sampler_index < 0 || static_cast<size_t>(sampler_index) >= samplers->as_array().size()) {
                error = "animation clip '" + clip.name + "' channel " + std::to_string(ci) +
                        " references sampler " + std::to_string(sampler_index) + " out of range";
                return false;
            }
            const Json& sampler = samplers->as_array()[static_cast<size_t>(sampler_index)];
            if (!sampler.is_object()) { error = "animation clip '" + clip.name + "' sampler is not an object"; return false; }
            const int input_index = jint(sampler, "input", -1);
            const int output_index = jint(sampler, "output", -1);
            if (input_index < 0 || output_index < 0) {
                error = "animation clip '" + clip.name + "' sampler is missing an input/output accessor";
                return false;
            }
            const std::string interp_name = jstring(sampler, "interpolation", "LINEAR");
            AnimationChannel::Interpolation interpolation;
            if (interp_name == "LINEAR") interpolation = AnimationChannel::Interpolation::Linear;
            else if (interp_name == "STEP") interpolation = AnimationChannel::Interpolation::Step;
            else if (interp_name == "CUBICSPLINE") interpolation = AnimationChannel::Interpolation::CubicSpline;
            else {
                error = "animation clip '" + clip.name + "' uses unsupported interpolation '" + interp_name + "'";
                return false;
            }
            std::vector<double> times_raw, values_raw;
            int time_comps = 0, value_comps = 0;
            if (!read_accessor(doc, input_index, times_raw, time_comps, error)) {
                error = "animation clip '" + clip.name + "' input accessor: " + error;
                return false;
            }
            if (time_comps != 1 || times_raw.empty()) {
                error = "animation clip '" + clip.name + "' input accessor must be a non-empty SCALAR";
                return false;
            }
            if (!finite_array(times_raw)) {
                error = "animation clip '" + clip.name + "' has a non-finite keyframe time";
                return false;
            }
            if (!read_accessor(doc, output_index, values_raw, value_comps, error)) {
                error = "animation clip '" + clip.name + "' output accessor: " + error;
                return false;
            }
            if (value_comps != components) {
                error = "animation clip '" + clip.name + "' output accessor has " + std::to_string(value_comps) +
                        " components, expected " + std::to_string(components) + " for " + path_name;
                return false;
            }
            const size_t key_count = times_raw.size();
            const size_t per_key = interpolation == AnimationChannel::Interpolation::CubicSpline ? 3 : 1;
            if (values_raw.size() / static_cast<size_t>(components) != key_count * per_key) {
                error = "animation clip '" + clip.name + "' output count does not match input keys (" +
                        std::to_string(values_raw.size() / static_cast<size_t>(components)) + " vs " +
                        std::to_string(key_count * per_key) + ")";
                return false;
            }
            if (!finite_array(values_raw)) {
                error = "animation clip '" + clip.name + "' has a non-finite keyframe value";
                return false;
            }
            for (double t : times_raw) {
                if (t < -1e-6) {
                    error = "animation clip '" + clip.name + "' has a negative keyframe time";
                    return false;
                }
            }
            std::vector<size_t> order(key_count);
            for (size_t k = 0; k < key_count; ++k) order[k] = k;
            std::stable_sort(order.begin(), order.end(),
                             [&](size_t a, size_t b) { return times_raw[a] < times_raw[b]; });
            AnimationChannel channel;
            channel.target_node = target_node;
            channel.target_joint = primary ? primary->joint_for_node(target_node) : -1;
            channel.path = path;
            channel.interpolation = interpolation;
            channel.components = components;
            channel.times.resize(key_count);
            channel.values.resize(key_count * static_cast<size_t>(components) * per_key);
            for (size_t k = 0; k < key_count; ++k) {
                const size_t src = order[k];
                channel.times[k] = static_cast<float>(std::max(0.0, times_raw[src]));
                const size_t dst_base = k * static_cast<size_t>(components) * per_key;
                const size_t src_base = src * static_cast<size_t>(components) * per_key;
                for (size_t v = 0; v < static_cast<size_t>(components) * per_key; ++v) {
                    channel.values[dst_base + v] = static_cast<float>(values_raw[src_base + v]);
                }
            }
            if (channel.times.back() > clip.duration) clip.duration = channel.times.back();
            clip.channels.push_back(std::move(channel));
        }
        if (clip.channels.empty()) {
            error = "animation clip '" + clip.name + "' has no supported channels";
            return false;
        }
        if (!std::isfinite(clip.duration) || clip.duration <= 1e-6f) {
            error = "animation clip '" + clip.name + "' has zero length";
            return false;
        }
        if (clip.duration > limits.max_clip_duration) {
            error = "animation clip '" + clip.name + "' duration " + std::to_string(clip.duration) +
                    "s exceeds cap " + std::to_string(limits.max_clip_duration) + "s";
            return false;
        }
        out.clips.push_back(std::move(clip));
    }
    return true;
}

} // namespace

bool load_skinned_model(const std::string& path, SkinnedModelData& out, std::string& out_error,
                        const SkinnedLoadLimits& limits) {
    out = SkinnedModelData{};
    out_error.clear();
    try {
        const fs::path gltf_path(path);
        const std::string ext = lower_ext(gltf_path);
        if (ext != ".glb" && ext != ".gltf") {
            out_error = "Unsupported model format (expected .gltf or .glb): " + path;
            return false;
        }
        std::vector<uint8_t> file_bytes;
        Json root;
        std::vector<uint8_t> glb_bin;
        if (!parse_gltf_chunks(path, limits.max_file_size, file_bytes, root, glb_bin, out_error)) return false;

        GltfDoc doc;
        doc.base_dir = gltf_path.has_parent_path() ? gltf_path.parent_path() : fs::path(".");
        if (!load_buffers_and_accessors(root, doc, glb_bin, limits, out_error)) return false;

        std::vector<int> raw_mesh, raw_skin;
        if (!parse_nodes(root, out, raw_mesh, raw_skin, limits, out_error)) return false;
        if (!parse_skins(root, doc, out, limits, out_error)) return false;
        if (!parse_images_textures_materials(root, doc, out, file_bytes, limits, out_error)) return false;
        if (!parse_meshes(root, doc, out, raw_mesh, raw_skin, limits, out_error)) return false;
        if (!parse_animations(root, doc, out, limits, out_error)) return false;

        out.name = gltf_path.stem().string();
        out.format_version = kSkinnedModelFormatVersion;
        out.source_hash = crumblt::crypto::sha256_hex(
            std::string(reinterpret_cast<const char*>(file_bytes.data()), file_bytes.size()));
        out.bounds_min = math::Vec3(std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
                                    std::numeric_limits<float>::max());
        out.bounds_max = math::Vec3(std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(),
                                    std::numeric_limits<float>::lowest());
        for (const SkinnedMeshData& mesh : out.meshes) {
            out.bounds_min.x = std::min(out.bounds_min.x, mesh.bounds_min.x);
            out.bounds_min.y = std::min(out.bounds_min.y, mesh.bounds_min.y);
            out.bounds_min.z = std::min(out.bounds_min.z, mesh.bounds_min.z);
            out.bounds_max.x = std::max(out.bounds_max.x, mesh.bounds_max.x);
            out.bounds_max.y = std::max(out.bounds_max.y, mesh.bounds_max.y);
            out.bounds_max.z = std::max(out.bounds_max.z, mesh.bounds_max.z);
        }
        return true;
    } catch (const std::exception& e) {
        out = SkinnedModelData{};
        out_error = std::string("Skinned glTF loader exception: ") + e.what();
        return false;
    } catch (...) {
        out = SkinnedModelData{};
        out_error = "Skinned glTF loader failed with an unknown exception";
        return false;
    }
}

bool gltf_document_has_skins(const std::string& path, bool& out_has_skins, std::string& out_error) {
    out_has_skins = false;
    out_error.clear();
    try {
        std::vector<uint8_t> file_bytes;
        Json root;
        std::vector<uint8_t> glb_bin;
        SkinnedLoadLimits limits;
        if (!parse_gltf_chunks(path, limits.max_file_size, file_bytes, root, glb_bin, out_error)) return false;
        const Json* skins = root.find("skins");
        out_has_skins = skins && skins->is_array() && !skins->as_array().empty();
        return true;
    } catch (const std::exception& e) {
        out_error = std::string("glTF inspection exception: ") + e.what();
        return false;
    } catch (...) {
        out_error = "glTF inspection failed with an unknown exception";
        return false;
    }
}


} // namespace crumblt::avatar
