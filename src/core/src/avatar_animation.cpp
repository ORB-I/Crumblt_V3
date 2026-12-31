#include "crumblt/core/avatar_animation.hpp"
#include "crumblt/core/avatar_render.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace crumblt::avatar {

namespace {

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool finite_positive(float v) { return std::isfinite(v) && v > 0.0f; }

float sanitize_speed(float v, float fallback) {
    if (!std::isfinite(v) || v <= 0.0f) return fallback;
    return std::max(0.05f, std::min(v, 20.0f));
}

float sanitize_fade(float v, float fallback) {
    if (!std::isfinite(v) || v < 0.0f) return fallback;
    return std::min(v, 2.0f);
}

// Alias lists per locomotion state (lower-case). The configured clip name is
// always tried first; these cover common glTF export names.
const char* const kIdleAliases[] = {"idle", "standing", "stand", "idle_loop", "breath", "breathing", nullptr};
const char* const kWalkAliases[] = {"walk", "walking", "walk_loop", "walk_cycle", nullptr};
const char* const kRunAliases[] = {"run", "running", "run_loop", "sprint", "sprint_loop", "run_cycle", nullptr};
const char* const kJumpAliases[] = {"jump", "jumping", "jump_start", "jump_loop", nullptr};
const char* const kFallAliases[] = {"fall", "falling", "fall_loop", "air", "airborne", nullptr};

const char* const* aliases_for(LocomotionState state) {
    switch (state) {
        case LocomotionState::Idle: return kIdleAliases;
        case LocomotionState::Walk: return kWalkAliases;
        case LocomotionState::Run: return kRunAliases;
        case LocomotionState::Jump: return kJumpAliases;
        case LocomotionState::Fall: return kFallAliases;
    }
    return kIdleAliases;
}

} // namespace

ecs::AvatarAppearance default_animated_appearance() {
    ecs::AvatarAppearance appearance;
    appearance.model_asset = kDefaultAvatarModelAsset;
    appearance.model_hash = kDefaultAvatarModelHash;
    return appearance;
}

ecs::AvatarAnimator default_avatar_animator() {
    return ecs::AvatarAnimator{};
}

const char* locomotion_state_name(LocomotionState state) {
    switch (state) {
        case LocomotionState::Idle: return "Idle";
        case LocomotionState::Walk: return "Walk";
        case LocomotionState::Run: return "Run";
        case LocomotionState::Jump: return "Jump";
        case LocomotionState::Fall: return "Fall";
    }
    return "Idle";
}

bool parse_locomotion_state(const std::string& name, LocomotionState& out) {
    const std::string lower = to_lower_ascii(name);
    if (lower == "idle") { out = LocomotionState::Idle; return true; }
    if (lower == "walk") { out = LocomotionState::Walk; return true; }
    if (lower == "run") { out = LocomotionState::Run; return true; }
    if (lower == "jump") { out = LocomotionState::Jump; return true; }
    if (lower == "fall") { out = LocomotionState::Fall; return true; }
    return false;
}

const char* locomotion_alias(LocomotionState state, size_t index) {
    const char* const* list = aliases_for(state);
    for (size_t i = 0; list[i] != nullptr; ++i) {
        if (i == index) return list[i];
    }
    return nullptr;
}

LocomotionState compute_locomotion_state(bool grounded, const math::Vec3& velocity,
                                         const StateMachineConfig& config) {
    if (!grounded) {
        const float vy = std::isfinite(velocity.y) ? velocity.y : 0.0f;
        return vy > config.jump_upward_speed ? LocomotionState::Jump : LocomotionState::Fall;
    }
    const float vx = std::isfinite(velocity.x) ? velocity.x : 0.0f;
    const float vz = std::isfinite(velocity.z) ? velocity.z : 0.0f;
    const float speed = std::sqrt(vx * vx + vz * vz);
    if (speed < config.walk_threshold) return LocomotionState::Idle;
    if (speed < config.run_threshold) return LocomotionState::Walk;
    return LocomotionState::Run;
}

float locomotion_playback_rate(LocomotionState state, float horizontal_speed,
                               const StateMachineConfig& config) {
    if (!std::isfinite(horizontal_speed) || horizontal_speed < 0.0f) horizontal_speed = 0.0f;
    const float min_scale = std::min(config.min_playback_scale, config.max_playback_scale);
    const float max_scale = std::max(config.min_playback_scale, config.max_playback_scale);
    auto clamp_scale = [&](float v) { return std::max(min_scale, std::min(max_scale, v)); };
    switch (state) {
        case LocomotionState::Walk:
            if (!finite_positive(config.walk_reference_speed)) return 1.0f;
            return clamp_scale(horizontal_speed / config.walk_reference_speed);
        case LocomotionState::Run:
            if (!finite_positive(config.run_reference_speed)) return 1.0f;
            return clamp_scale(horizontal_speed / config.run_reference_speed);
        case LocomotionState::Idle:
        case LocomotionState::Jump:
        case LocomotionState::Fall:
            return 1.0f;
    }
    return 1.0f;
}

// ---------------------------------------------------------------------------
// AvatarAnimationRuntime
// ---------------------------------------------------------------------------

void AvatarAnimationRuntime::reset() {
    model_ = nullptr;
    animator_.clear();
    animator_.skeleton = nullptr;
    source_ = Source::None;
    locomotion_ = LocomotionState::Idle;
    active_clip_index_ = -1;
    active_clip_name_.clear();
    active_loop_ = true;
    active_speed_ = 1.0f;
    started_ = false;
    resolved_state_.fill(-2);
    api_override_active_ = false;
    api_override_clip_.clear();
    api_override_index_ = -1;
    api_override_loop_ = true;
    api_override_speed_ = 1.0f;
    api_override_fade_ = -1.0f;
    api_override_start_time_ = 0.0f;
    api_override_restart_ = true;
    intent_override_active_ = false;
    intent_override_key_.clear();
    intent_override_clip_.clear();
    intent_override_index_ = -1;
    intent_override_loop_ = true;
    intent_override_speed_ = 1.0f;
    intent_override_fade_ = config_.locomotion_fade;
    one_shot_head_ = 0;
    one_shot_count_ = 0;
    last_one_shot_seq_ = 0;
    current_one_shot_ = OneShotRequest{};
    preview_active_ = false;
    preview_clip_.clear();
    preview_time_ = 0.0f;
    preview_speed_ = 1.0f;
    preview_loop_ = true;
    preview_paused_ = false;
    events_.clear();
    warned_state_.fill(false);
    warned_override_clip_.clear();
    warned_default_.clear();
    pending_warning_.clear();
}

void AvatarAnimationRuntime::set_model(const SkinnedModelData* model) {
    reset();
    model_ = model;
    if (model_) animator_.skeleton = model_->primary_skeleton();
}

void AvatarAnimationRuntime::set_config(const StateMachineConfig& config) {
    config_ = config;
    base_clips_ = config_.clips;
    if (!(config_.min_playback_scale >= 0.0f) || !std::isfinite(config_.min_playback_scale)) config_.min_playback_scale = 0.5f;
    if (!std::isfinite(config_.max_playback_scale)) config_.max_playback_scale = 1.5f;
    if (config_.max_playback_scale < config_.min_playback_scale)
        std::swap(config_.max_playback_scale, config_.min_playback_scale);
    if (!std::isfinite(config_.locomotion_fade) || config_.locomotion_fade < 0.0f) config_.locomotion_fade = 0.15f;
    if (!std::isfinite(config_.air_fade) || config_.air_fade < 0.0f) config_.air_fade = 0.10f;
    if (!std::isfinite(config_.one_shot_fade) || config_.one_shot_fade < 0.0f) config_.one_shot_fade = 0.10f;
    resolved_state_.fill(-2);
}

int AvatarAnimationRuntime::find_clip(const std::string& name) const {
    if (!model_ || name.empty()) return -1;
    const auto& clips = model_->clips;
    for (size_t i = 0; i < clips.size(); ++i) {
        if (clips[i].name == name) return static_cast<int>(i);
    }
    const std::string lower = to_lower_ascii(name);
    for (size_t i = 0; i < clips.size(); ++i) {
        if (to_lower_ascii(clips[i].name) == lower) return static_cast<int>(i);
    }
    return -1;
}

int AvatarAnimationRuntime::resolve_script_clip(const std::string& name) const {
    int idx = find_clip(name);
    if (idx >= 0) return idx;
    if (!model_ || name.empty()) return -1;
    // Built-in alias table: "idle"/"walk"/... map onto common exported names.
    for (size_t s = 0; s < kLocomotionStateCount; ++s) {
        const LocomotionState state = static_cast<LocomotionState>(s);
        for (size_t a = 0;; ++a) {
            const char* alias = locomotion_alias(state, a);
            if (!alias) break;
            if (to_lower_ascii(name) == alias) {
                for (const char* const* list = aliases_for(state); *list; ++list) {
                    idx = find_clip(*list);
                    if (idx >= 0) return idx;
                }
            }
        }
    }
    return -1;
}

int AvatarAnimationRuntime::resolve_state_clip(LocomotionState state, bool* used_fallback) const {
    if (used_fallback) *used_fallback = false;
    if (!model_) return -1;
    const size_t si = static_cast<size_t>(state);
    if (si >= kLocomotionStateCount) return -1;
    const std::string& configured = config_.clips[si];
    int idx = find_clip(configured);
    if (idx >= 0) return idx;
    for (const char* const* list = aliases_for(state); *list; ++list) {
        idx = find_clip(*list);
        if (idx >= 0) return idx;
    }
    // Configured fallback (DefaultIdle), including its own aliases.
    if (!config_.default_clip.empty()) {
        idx = find_clip(config_.default_clip);
        if (idx >= 0) {
            if (used_fallback) *used_fallback = true;
            return idx;
        }
    }
    for (const char* const* list = aliases_for(LocomotionState::Idle); *list; ++list) {
        idx = find_clip(*list);
        if (idx >= 0) {
            if (used_fallback) *used_fallback = true;
            return idx;
        }
    }
    return -1;
}

std::vector<std::string> AvatarAnimationRuntime::clip_names() const {
    std::vector<std::string> names;
    if (!model_) return names;
    names.reserve(model_->clips.size());
    for (const auto& clip : model_->clips) names.push_back(clip.name);
    return names;
}

void AvatarAnimationRuntime::push_warning(const std::string& warning) {
    if (pending_warning_.empty()) pending_warning_ = warning;
}

bool AvatarAnimationRuntime::consume_warning(std::string& out_warning) {
    if (pending_warning_.empty()) return false;
    out_warning = pending_warning_;
    pending_warning_.clear();
    return true;
}

void AvatarAnimationRuntime::warn_once(std::string& slot, const std::string& message) {
    if (slot == message) return;
    slot = message;
    push_warning(message);
}

int AvatarAnimationRuntime::cached_state_clip(LocomotionState state) {
    const size_t si = static_cast<size_t>(state);
    if (si >= kLocomotionStateCount) return -1;
    if (resolved_state_[si] != -2) return resolved_state_[si];
    bool fallback = false;
    const int idx = resolve_state_clip(state, &fallback);
    resolved_state_[si] = idx;
    if ((idx < 0 || fallback) && !warned_state_[si]) {
        warned_state_[si] = true;
        std::string message = "avatar animation: missing clip '" + config_.clips[si] +
                              "' for state " + locomotion_state_name(state);
        if (idx >= 0 && model_ && static_cast<size_t>(idx) < model_->clips.size()) {
            message += " (falling back to '" + model_->clips[static_cast<size_t>(idx)].name + "')";
        } else {
            message += " (static rest pose)";
        }
        push_warning(message);
    }
    return idx;
}

void AvatarAnimationRuntime::set_locomotion_clip(LocomotionState state, const std::string& clip_name) {
    const size_t si = static_cast<size_t>(state);
    if (si >= kLocomotionStateCount) return;
    base_clips_[si] = clip_name;
    config_.clips[si] = clip_name;
    resolved_state_[si] = -2;
    warned_state_[si] = false;
}

void AvatarAnimationRuntime::set_default_clip(const std::string& clip_name) {
    config_.default_clip = clip_name;
    resolved_state_.fill(-2);
    warned_state_.fill(false);
}

void AvatarAnimationRuntime::start_clip(int clip_index, const std::string& name, bool loop,
                                        float speed, float fade, float start_time,
                                        Source source) {
    if (!model_ || clip_index < 0 || static_cast<size_t>(clip_index) >= model_->clips.size()) return;
    const float use_fade = sanitize_fade(fade, config_.locomotion_fade);
    const float use_speed = sanitize_speed(speed, 1.0f);
    if (!animator_.play(model_->clips, clip_index, use_fade, loop, use_speed, start_time)) return;
    source_ = source;
    active_clip_index_ = clip_index;
    active_clip_name_ = name.empty() ? model_->clips[static_cast<size_t>(clip_index)].name : name;
    active_loop_ = loop;
    active_speed_ = use_speed;
    started_ = true;
}

bool AvatarAnimationRuntime::play_clip(const std::string& name, float speed, bool loop,
                                       float fade, float start_time, bool restart) {
    const int idx = resolve_script_clip(name);
    if (idx < 0) {
        push_warning("avatar animation: missing clip '" + name + "' (keeping current animation)");
        return false;
    }
    if (!model_) return false;
    api_override_active_ = true;
    api_override_clip_ = model_->clips[static_cast<size_t>(idx)].name;
    api_override_index_ = idx;
    api_override_loop_ = loop;
    api_override_speed_ = sanitize_speed(speed, 1.0f);
    api_override_fade_ = fade;
    api_override_start_time_ = std::isfinite(start_time) ? std::max(0.0f, start_time) : 0.0f;
    api_override_restart_ = restart;
    preview_active_ = false;
    cancel_one_shots();
    if (restart || source_ != Source::Override || active_clip_index_ != idx) {
        start_clip(idx, api_override_clip_, loop, api_override_speed_,
                   api_override_fade_ < 0.0f ? config_.locomotion_fade : api_override_fade_,
                   api_override_start_time_, Source::Override);
    }
    return true;
}

void AvatarAnimationRuntime::stop_clip(float fade) {
    api_override_active_ = false;
    api_override_clip_.clear();
    api_override_index_ = -1;
    intent_override_active_ = false;
    intent_override_key_.clear();
    intent_override_index_ = -1;
    cancel_one_shots();
    preview_active_ = false;
    animator_.stop(fade < 0.0f ? config_.locomotion_fade : fade);
    source_ = Source::None;
    active_clip_index_ = -1;
    active_clip_name_.clear();
    // The next update() selects locomotion again (Idle/...) with a crossfade.
    started_ = true;
}

void AvatarAnimationRuntime::clear_override() {
    api_override_active_ = false;
    api_override_clip_.clear();
    api_override_index_ = -1;
    intent_override_active_ = false;
    intent_override_key_.clear();
    intent_override_index_ = -1;
    cancel_one_shots();
    animator_.stop(config_.locomotion_fade);
    source_ = Source::None;
    active_clip_index_ = -1;
    active_clip_name_.clear();
    started_ = true;
}

bool AvatarAnimationRuntime::queue_clip(const std::string& name, float speed, float fade) {
    const int idx = resolve_script_clip(name);
    if (idx < 0 || !model_) {
        push_warning("avatar animation: missing clip '" + name + "' (one-shot ignored)");
        return false;
    }
    if (one_shot_count_ >= kMaxQueuedOneShots) {
        push_warning("avatar animation: one-shot queue full (max " +
                     std::to_string(kMaxQueuedOneShots) + "), dropping '" + name + "'");
        return false;
    }
    OneShotRequest req;
    req.clip = model_->clips[static_cast<size_t>(idx)].name;
    req.speed = sanitize_speed(speed, 1.0f);
    req.fade = sanitize_fade(fade, config_.one_shot_fade);
    req.start_offset = 0.0f;
    one_shots_[(one_shot_head_ + one_shot_count_) % kMaxQueuedOneShots] = req;
    ++one_shot_count_;
    return true;
}

void AvatarAnimationRuntime::cancel_one_shots() {
    one_shot_head_ = 0;
    one_shot_count_ = 0;
    current_one_shot_ = OneShotRequest{};
    if (source_ == Source::OneShot) {
        source_ = Source::None;
        active_clip_index_ = -1;
        active_clip_name_.clear();
    }
}

bool AvatarAnimationRuntime::set_preview(const std::string& clip_name, float time, float speed,
                                         bool loop, bool paused) {
    if (!model_) return false;
    const int idx = resolve_script_clip(clip_name);
    if (idx < 0) {
        push_warning("avatar animation: missing preview clip '" + clip_name + "'");
        return false;
    }
    preview_active_ = true;
    preview_clip_ = model_->clips[static_cast<size_t>(idx)].name;
    preview_time_ = std::isfinite(time) ? std::max(0.0f, time) : 0.0f;
    preview_speed_ = sanitize_speed(speed, 1.0f);
    preview_loop_ = loop;
    preview_paused_ = paused;
    active_clip_index_ = idx;
    active_clip_name_ = preview_clip_;
    active_speed_ = preview_speed_;
    active_loop_ = loop;
    source_ = Source::Override;
    started_ = true;
    return true;
}

void AvatarAnimationRuntime::clear_preview() {
    if (!preview_active_) return;
    preview_active_ = false;
    preview_clip_.clear();
    animator_.clear();
    source_ = Source::None;
    active_clip_index_ = -1;
    active_clip_name_.clear();
    started_ = false;
}

float AvatarAnimationRuntime::active_clip_time() const {
    if (preview_active_) return preview_time_;
    if (!model_ || active_clip_index_ < 0) return 0.0f;
    for (size_t i = 0; i < animator_.state_count; ++i) {
        const AnimationState& s = animator_.states[i];
        if (s.clip_index == active_clip_index_) return s.time;
    }
    return 0.0f;
}

float AvatarAnimationRuntime::state_rate(LocomotionState state, const math::Vec3& velocity) const {
    const float vx = std::isfinite(velocity.x) ? velocity.x : 0.0f;
    const float vz = std::isfinite(velocity.z) ? velocity.z : 0.0f;
    const float speed = std::sqrt(vx * vx + vz * vz);
    return locomotion_playback_rate(state, speed, config_);
}

void AvatarAnimationRuntime::start_one_shot(const OneShotRequest& request) {
    const int idx = resolve_script_clip(request.clip);
    if (idx < 0 || !model_) {
        warn_once(warned_override_clip_, "avatar animation: missing clip '" + request.clip + "' (one-shot ignored)");
        return;
    }
    // Safety: never let a start offset exceed the clip duration.
    float start = std::max(0.0f, request.start_offset);
    const float duration = model_->clips[static_cast<size_t>(idx)].duration;
    if (duration > 0.0f) {
        start = std::fmod(start, duration);
        if (start < 0.0f) start += duration;
    } else {
        start = 0.0f;
    }
    current_one_shot_ = request;
    start_clip(idx, model_->clips[static_cast<size_t>(idx)].name, false,
               sanitize_speed(request.speed, 1.0f),
               sanitize_fade(request.fade, config_.one_shot_fade), start, Source::OneShot);
}

bool AvatarAnimationRuntime::start_next_one_shot() {
    while (one_shot_count_ > 0) {
        const OneShotRequest req = one_shots_[one_shot_head_];
        one_shot_head_ = (one_shot_head_ + 1) % kMaxQueuedOneShots;
        --one_shot_count_;
        if (resolve_script_clip(req.clip) < 0) continue;
        start_one_shot(req);
        if (source_ == Source::OneShot) return true;
    }
    return false;
}

void AvatarAnimationRuntime::finish_one_shot() {
    source_ = Source::None;
    active_clip_index_ = -1;
    active_clip_name_.clear();
    if (!start_next_one_shot()) {
        // Leave source_ None: the next update() selects the override or
        // locomotion state again with a crossfade out of the finished clip.
    }
}

void AvatarAnimationRuntime::handle_animator_events() {
    if (!model_) return;
    const auto& clips = model_->clips;
    bool one_shot_finished = false;
    int clip_index = -1;
    int kind = -1;
    size_t guard = 0;
    while (animator_.consume_event(clip_index, kind) && guard++ < 64) {
        if (clip_index < 0 || static_cast<size_t>(clip_index) >= clips.size()) continue;
        if (events_.size() < 64) {
            AnimationEventRecord rec;
            rec.kind = static_cast<uint8_t>(kind);
            rec.clip = clips[static_cast<size_t>(clip_index)].name;
            events_.push_back(std::move(rec));
        }
        if (kind == 1 && source_ == Source::OneShot && clip_index == active_clip_index_) {
            one_shot_finished = true;
        }
    }
    if (one_shot_finished) finish_one_shot();
}

void AvatarAnimationRuntime::update(float dt, bool grounded, const math::Vec3& velocity,
                                    const ecs::AvatarAnimator* intent, uint64_t server_tick) {
    events_.clear();
    if (!std::isfinite(dt) || dt < 0.0f) dt = 0.0f;
    const Skeleton* skeleton = model_ ? model_->primary_skeleton() : nullptr;
    if (!model_ || !skeleton || model_->clips.empty()) {
        animator_.skeleton = skeleton;
        source_ = Source::None;
        active_clip_index_ = -1;
        active_clip_name_.clear();
        return;
    }
    animator_.skeleton = skeleton;
    if (preview_active_) return;

    const auto& clips = model_->clips;
    if (intent) animator_.paused = intent->paused;

    // ---- 0. Replicated per-state clip overrides (AvatarAnimator.locomotion_clips).
    for (size_t si = 0; si < kLocomotionStateCount; ++si) {
        const std::string& ov = intent ? intent->locomotion_clips[si] : std::string();
        const std::string& want = ov.empty() ? base_clips_[si] : ov;
        if (config_.clips[si] != want) {
            config_.clips[si] = want;
            resolved_state_[si] = -2;
            warned_state_[si] = false;
        }
    }

    // ---- 1. Replicated one-shot requests (new sequence number).
    if (intent && intent->one_shot_seq != last_one_shot_seq_) {
        last_one_shot_seq_ = intent->one_shot_seq;
        if (!intent->one_shot_clip.empty()) {
            OneShotRequest req;
            req.clip = intent->one_shot_clip;
            req.speed = sanitize_speed(intent->one_shot_speed, 1.0f);
            req.fade = config_.one_shot_fade;
            req.start_offset = 0.0f;
            if (intent->one_shot_start_tick != 0 && server_tick > intent->one_shot_start_tick) {
                req.start_offset = static_cast<float>(server_tick - intent->one_shot_start_tick) *
                                   kAvatarServerTickSeconds * req.speed;
            }
            const int idx = resolve_script_clip(req.clip);
            if (idx < 0) {
                warn_once(warned_override_clip_,
                          "avatar animation: missing clip '" + req.clip + "' (one-shot ignored)");
            } else if (one_shot_count_ >= kMaxQueuedOneShots) {
                push_warning("avatar animation: one-shot queue full, dropping '" + req.clip + "'");
            } else {
                req.clip = clips[static_cast<size_t>(idx)].name;
                one_shots_[(one_shot_head_ + one_shot_count_) % kMaxQueuedOneShots] = req;
                ++one_shot_count_;
            }
        }
    }

    // ---- 2. Replicated script override intent (AvatarAnimator.current_clip).
    if (intent && !intent->current_clip.empty()) {
        const std::string key = intent->current_clip + "|" +
                                std::to_string(intent->clip_start_tick) + "|" +
                                (intent->loop ? "L" : "S");
        if (key != intent_override_key_) {
            intent_override_key_ = key;
            const int idx = resolve_script_clip(intent->current_clip);
            if (idx < 0) {
                warn_once(warned_override_clip_,
                          "avatar animation: missing clip '" + intent->current_clip +
                              "' (keeping current animation)");
            } else {
                intent_override_active_ = true;
                intent_override_clip_ = clips[static_cast<size_t>(idx)].name;
                intent_override_index_ = idx;
                intent_override_loop_ = intent->loop;
                intent_override_speed_ = sanitize_speed(intent->speed, 1.0f);
                intent_override_fade_ = sanitize_fade(intent->crossfade_time, config_.locomotion_fade);
                cancel_one_shots();
            }
        } else if (intent_override_active_) {
            intent_override_speed_ = sanitize_speed(intent->speed, 1.0f);
        }
    } else if (intent_override_active_) {
        intent_override_active_ = false;
        intent_override_key_.clear();
        intent_override_clip_.clear();
        intent_override_index_ = -1;
    }

    // ---- 3. Locomotion state derived from velocity + grounded.
    const LocomotionState desired = compute_locomotion_state(grounded, velocity, config_);

    // ---- 4. Pick / transition the primary clip (unless a one-shot owns it).
    if (source_ != Source::OneShot) {
        const bool want_intent_override = intent_override_active_;
        const bool want_api_override = !want_intent_override && api_override_active_;
        if (want_intent_override || want_api_override) {
            const int want_idx = want_intent_override ? intent_override_index_ : api_override_index_;
            const bool want_loop = want_intent_override ? intent_override_loop_ : api_override_loop_;
            const float want_speed = want_intent_override ? intent_override_speed_ : api_override_speed_;
            const float want_fade = want_intent_override ? intent_override_fade_ : api_override_fade_;
            const bool same = source_ == Source::Override && active_clip_index_ == want_idx &&
                              active_loop_ == want_loop;
            if (!same) {
                float fade = want_fade;
                if (want_api_override && api_override_fade_ >= 0.0f) fade = api_override_fade_;
                if (!started_) fade = 0.0f;
                start_clip(want_idx,
                           want_intent_override ? intent_override_clip_ : api_override_clip_,
                           want_loop, want_speed, fade,
                           want_api_override ? api_override_start_time_ : 0.0f,
                           Source::Override);
            } else if (source_ == Source::Override && active_clip_index_ == want_idx) {
                // Live speed update without restarting the clip.
                active_speed_ = sanitize_speed(want_speed, 1.0f);
                for (size_t i = 0; i < animator_.state_count; ++i) {
                    if (animator_.states[i].clip_index == active_clip_index_) {
                        animator_.states[i].speed = active_speed_;
                        break;
                    }
                }
            }
        } else {
            const int want_idx = cached_state_clip(desired);
            const bool same = source_ == Source::Locomotion && locomotion_ == desired &&
                              active_clip_index_ == want_idx;
            if (!same) {
                const LocomotionState old_state = locomotion_;
                const bool old_air = old_state == LocomotionState::Jump || old_state == LocomotionState::Fall;
                const bool new_air = desired == LocomotionState::Jump || desired == LocomotionState::Fall;
                float fade = (old_air || new_air) ? config_.air_fade : config_.locomotion_fade;
                if (!started_ || source_ == Source::None) fade = config_.locomotion_fade;
                if (!started_) fade = 0.0f;
                locomotion_ = desired;
                if (want_idx >= 0) {
                    const float rate = state_rate(desired, velocity);
                    const bool loop = (desired == LocomotionState::Jump || desired == LocomotionState::Fall)
                                          ? clips[static_cast<size_t>(want_idx)].loop
                                          : true;
                    start_clip(want_idx, clips[static_cast<size_t>(want_idx)].name, loop, rate, fade, 0.0f,
                               Source::Locomotion);
                } else {
                    // No usable clip: static rest pose (warning emitted once).
                    source_ = Source::Locomotion;
                    active_clip_index_ = -1;
                    active_clip_name_.clear();
                    started_ = true;
                }
            } else if (source_ == Source::Locomotion && active_clip_index_ >= 0) {
                locomotion_ = desired;
                const float rate = state_rate(desired, velocity);
                active_speed_ = rate;
                for (size_t i = 0; i < animator_.state_count; ++i) {
                    if (animator_.states[i].clip_index == active_clip_index_) {
                        animator_.states[i].speed = rate;
                        break;
                    }
                }
            } else {
                locomotion_ = desired;
            }
        }
        // Start a queued one-shot as soon as the primary slot is free.
        if (source_ != Source::OneShot && one_shot_count_ > 0) {
            start_next_one_shot();
        }
    } else {
        locomotion_ = desired;
    }

    // ---- 5. Advance the low-level animator and collect transient events.
    animator_.update(dt, clips);
    handle_animator_events();
}

bool AvatarAnimationRuntime::evaluate(Pose& out) const {
    out = Pose{};
    if (!model_) return false;
    const Skeleton* skeleton = model_->primary_skeleton();
    if (!skeleton || skeleton->joints.empty()) return false;
    if (preview_active_) {
        out.reset_to_rest(*skeleton);
        const int idx = resolve_script_clip(preview_clip_);
        if (idx >= 0 && static_cast<size_t>(idx) < model_->clips.size()) {
            const AnimationClip& clip = model_->clips[static_cast<size_t>(idx)];
            float t = preview_time_;
            if (preview_loop_ && clip.duration > 0.0f) {
                t = std::fmod(t, clip.duration);
                if (t < 0.0f) t += clip.duration;
            } else if (clip.duration > 0.0f) {
                t = std::max(0.0f, std::min(t, clip.duration));
            } else {
                t = 0.0f;
            }
            evaluate_pose(*skeleton, clip, t, preview_loop_, out, config_.root_motion);
        }
        return true;
    }
    if (!model_->clips.empty() && animator_.evaluate(model_->clips, out, config_.root_motion)) {
        return true;
    }
    out.reset_to_rest(*skeleton);
    return true;
}

const char* animation_event_name(uint8_t kind) {
    switch (kind) {
        case 0: return "animation_started";
        case 1: return "animation_finished";
        case 2: return "animation_looped";
        default: return "animation_event";
    }
}

std::string animation_event_payload_json(uint32_t entity_id, const AnimationEventRecord& record) {
    std::string out = "{";
    out += "\"entity_id\":" + std::to_string(entity_id);
    out += ",\"clip\":\"";
    for (char c : record.clip) {
        if (c == '\\' || c == '\"') { out.push_back('\\'); out.push_back(c); }
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out.push_back(c);
    }
    out += "\"}";
    return out;
}

namespace {

ModelCache& script_model_cache() {
    static ModelCache cache;
    return cache;
}

bool script_hash_equal_ci(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

} // namespace

const SkinnedModelData* script_avatar_model(const std::string& asset_path,
                                            const std::string& expected_hash,
                                            std::string* out_error) {
    if (out_error) out_error->clear();
    if (asset_path.empty()) {
        if (out_error) *out_error = "empty avatar model asset";
        return nullptr;
    }
    const std::string resolved = resolve_avatar_asset_path(asset_path);
    if (resolved.empty()) {
        if (out_error) *out_error = "avatar model asset not found: " + asset_path;
        return nullptr;
    }
    std::string load_error;
    auto model = script_model_cache().load(resolved, &load_error);
    if (!model) {
        if (out_error) *out_error = load_error.empty() ? ("failed to load " + asset_path) : load_error;
        return nullptr;
    }
    if (!expected_hash.empty() && !script_hash_equal_ci(model->source_hash, expected_hash)) {
        if (out_error) *out_error = "avatar model hash mismatch for " + asset_path;
        return nullptr;
    }
    const Skeleton* skel = model->primary_skeleton();
    if (!skel || skel->joints.empty() || !model->has_geometry) {
        if (out_error) *out_error = "avatar model has no skinned skeleton: " + asset_path;
        return nullptr;
    }
    return model.get();
}

std::vector<std::string> script_avatar_clips(const std::string& asset_path,
                                             const std::string& expected_hash) {
    std::vector<std::string> out;
    const SkinnedModelData* model = script_avatar_model(asset_path, expected_hash, nullptr);
    if (!model) return out;
    out.reserve(model->clips.size());
    for (const auto& clip : model->clips) out.push_back(clip.name);
    return out;
}

int script_avatar_resolve_clip(const SkinnedModelData& model, const std::string& clip_name) {
    if (clip_name.empty()) return -1;
    AvatarAnimationRuntime rt;
    rt.set_model(&model);
    return rt.resolve_script_clip(clip_name);
}

std::vector<std::string> script_avatar_joint_names(const std::string& asset_path,
                                                   const std::string& expected_hash) {
    std::vector<std::string> out;
    const SkinnedModelData* model = script_avatar_model(asset_path, expected_hash, nullptr);
    if (!model) return out;
    const Skeleton* skel = model->primary_skeleton();
    if (!skel) return out;
    for (const auto& j : skel->joints) out.push_back(j.name);
    return out;
}

bool script_avatar_joint_position(entt::registry& registry, entt::entity entity,
                                  const std::string& joint_name, math::Vec3& out_world) {
    const auto* appearance = registry.try_get<ecs::AvatarAppearance>(entity);
    const auto* transform = registry.try_get<ecs::Transform>(entity);
    if (!appearance || !transform || appearance->model_asset.empty()) return false;
    const SkinnedModelData* model = script_avatar_model(appearance->model_asset,
                                                        appearance->model_hash, nullptr);
    if (!model) return false;
    const Skeleton* skel = model->primary_skeleton();
    if (!skel) return false;
    AvatarAnimationRuntime rt;
    rt.set_model(model);
    const auto* intent = registry.try_get<ecs::AvatarAnimator>(entity);
    rt.update(0.0f, transform ? true : true, math::Vec3(), intent, 0);
    Pose pose;
    if (!rt.evaluate(pose) || pose.joint_count != skel->joints.size()) pose.reset_to_rest(*skel);
    math::Vec3 local;
    if (!joint_world_position(*skel, pose, joint_name, local)) return false;
    float app_scale = appearance->scale;
    if (!std::isfinite(app_scale) || app_scale <= 0.0f) app_scale = 1.0f;
    const math::Vec3 scaled(local.x * transform->scale.x * app_scale,
                            local.y * transform->scale.y * app_scale,
                            local.z * transform->scale.z * app_scale);
    out_world = transform->position + quat_rotate(transform->rotation, scaled);
    return true;
}

bool skin_runtime_avatar(const SkinnedModelData& model, AvatarAnimationRuntime& runtime,
                         std::vector<SkinnedMeshOutput>& out, Pose& out_pose,
                         math::Vec3* out_bounds_min, math::Vec3* out_bounds_max) {
    const Skeleton* skeleton = model.primary_skeleton();
    if (!skeleton || skeleton->joints.empty()) return false;
    bool have_pose = false;
    if (runtime.model() == &model) {
        have_pose = runtime.evaluate(out_pose);
        if (have_pose && out_pose.joint_count != skeleton->joints.size()) have_pose = false;
    }
    if (!have_pose) out_pose.reset_to_rest(*skeleton);
    if (!compose_palette(*skeleton, out_pose, runtime.palette())) return false;
    if (!skin_model(model, runtime.palette(), out)) return false;
    if (out_bounds_min && out_bounds_max) {
        compute_posed_bounds(model, runtime.palette(), *out_bounds_min, *out_bounds_max);
    }
    return true;
}

} // namespace crumblt::avatar
