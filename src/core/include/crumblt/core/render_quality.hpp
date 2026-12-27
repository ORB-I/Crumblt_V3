#pragma once
#include <string>
#include "crumblt/core/math.hpp"
namespace crumblt::render {
enum class QualityTier { Primitive = 0, Standard = 1 };
inline const char* quality_tier_name(QualityTier t) { return t == QualityTier::Standard ? "Standard" : "Primitive"; }
inline bool parse_quality_tier(const std::string& text, QualityTier& out) {
    std::string s; s.reserve(text.size());
    for (char c : text) s += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    if (s == "primitive" || s == "0") { out = QualityTier::Primitive; return true; }
    if (s == "standard" || s == "1") { out = QualityTier::Standard; return true; }
    return false; }
inline crumblt::math::Vec3 key_light_direction() {
    const crumblt::math::Vec3 d{-0.45f, 0.65f, 1.0f};
    const float len = d.length();
    return len > 1e-6f ? d * (1.0f / len) : crumblt::math::Vec3(0.0f, 1.0f, 0.0f); }
inline bool project_to_ground_plane(const crumblt::math::Vec3& point, const crumblt::math::Vec3& light_dir, float plane_y, crumblt::math::Vec3& out) {
    if (light_dir.y > -1e-4f) return false;
    const float t = (plane_y - point.y) / light_dir.y;
    if (t < 0.0f) return false;
    out = point + light_dir * t; out.y = plane_y; return true; }
struct ShadowBlob { crumblt::math::Vec3 ground_center{}; float radius{1.0f}; float opacity{0.35f}; };
inline ShadowBlob make_shadow_blob(const crumblt::math::Vec3& center, float radius, const crumblt::math::Vec3& light_dir, float plane_y) {
    // light_dir points TOWARD the light (GL position vector, y>0); the shadow
    // ray travels the opposite way (y<0) down to the ground plane.
    const crumblt::math::Vec3 travel{-light_dir.x, -light_dir.y, -light_dir.z};
    ShadowBlob b; b.radius = radius > 0.01f ? radius : 0.01f;
    if (!project_to_ground_plane(center, travel, plane_y, b.ground_center)) b.ground_center = crumblt::math::Vec3(center.x, plane_y, center.z);
    return b; }
} // namespace crumblt::render
