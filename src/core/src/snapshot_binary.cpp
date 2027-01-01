
#include "crumblt/core/ecs/snapshot.hpp"
#include "snapshot_parse.hpp"
#include <cstring>
#include <cmath>
#include <limits>

// Binary wire form (Phase 2b item 2, trigger measured: JSON = ~20% of tick
// work at 204 entities/8 clients; threshold 5%). JSON stays the persistence
// and debug format; this replaces only the server->client wire payload.
// Layout (little-endian, our own peers only):
//   magic "CRWB" | u8 kind (1=snapshot,2=delta) | u32 schema_version
//   snapshot: u64 tick, str room_name, RoomSettings, u32 entity_count, entities
//   delta:    u64 base_tick, u64 tick, str room_name, RoomSettings,
//             u32 removed_count, removed ids, u32 entity_count, entities
//   RoomSettings: str name, 3x3 vec3 (gravity/bounds), u32 max_occupants,
//                 f32 interest_radius, 3 vec3 lighting
//   entity: u32 id, u8 flags, [u32 parent_id], str service,
//           [str name], [transform], [mesh], [collider], [avatar],
//           [script], [space], [ugc_owner]
// All floats are raw f32 (better than JSON's default ostream digits).
// Decode mirrors JSON caps: 16MiB payload, 100k entities, string caps.
namespace crumblt::ecs {
namespace {
constexpr char kMagic[4] = {'C','R','W','B'};
constexpr uint8_t kKindSnapshot = 1, kKindDelta = 2, kKindDeltaCompact = 3;
// M4 avatar extension payloads (only sent to peers that advertised
// avatar_anim_v1). Identical to kinds 1/2/3 plus optional AvatarAppearance /
// AvatarAnimator components; legacy peers never receive these kinds.
constexpr uint8_t kKindSnapshotExt = 4, kKindDeltaExt = 5, kKindDeltaCompactExt = 6;
constexpr size_t kMaxClipName = 128;
constexpr size_t kMaxBytes = 16u*1024u*1024u;
constexpr uint32_t kMaxEntities = 100000;
constexpr size_t kMaxStr = 512, kMaxAsset = 1024, kMaxScript = 512u*1024u, kMaxServiceStr = 128, kMaxClassStr = 64;

struct Writer {
    std::string buf;
    void u8(uint8_t v){ buf.push_back(static_cast<char>(v)); }
    void u16(uint16_t v){ char b[2]; std::memcpy(b,&v,2); buf.append(b,2); }
    void u32(uint32_t v){ char b[4]; std::memcpy(b,&v,4); buf.append(b,4); }
    void u64(uint64_t v){ char b[8]; std::memcpy(b,&v,8); buf.append(b,8); }
    void i64(int64_t v){ u64(static_cast<uint64_t>(v)); }
    void f32(float v){ char b[4]; std::memcpy(b,&v,4); buf.append(b,4); }
    void str(const std::string& s){ u32(static_cast<uint32_t>(s.size())); buf.append(s); }
    void vec3(const math::Vec3& v){ f32(v.x); f32(v.y); f32(v.z); }
    void quat(const math::Quat& q){ f32(q.x); f32(q.y); f32(q.z); f32(q.w); }
};

struct Reader {
    const uint8_t* p; size_t n; size_t off{0};
    bool ok{true};
    size_t left() const { return n - off; }
    uint8_t u8(){ if(left()<1){ok=false;return 0;} return p[off++]; }
    uint16_t u16(){ if(left()<2){ok=false;return 0;} uint16_t v; std::memcpy(&v,p+off,2); off+=2; return v; }
    uint32_t u32(){ if(left()<4){ok=false;return 0;} uint32_t v; std::memcpy(&v,p+off,4); off+=4; return v; }
    uint64_t u64(){ if(left()<8){ok=false;return 0;} uint64_t v; std::memcpy(&v,p+off,8); off+=8; return v; }
    int64_t i64(){ return static_cast<int64_t>(u64()); }
    float f32(){ uint32_t v=u32(); float f; std::memcpy(&f,&v,4); return f; }
    bool fin(float f) const { return std::isfinite(f); }
    math::Vec3 vec3(){ float x=f32(),y=f32(),z=f32(); if(!fin(x)||!fin(y)||!fin(z)) ok=false; return {x,y,z}; }
    math::Quat quat(){ float x=f32(),y=f32(),z=f32(),w=f32(); if(!fin(x)||!fin(y)||!fin(z)||!fin(w)) ok=false; return {x,y,z,w}; }
    bool str(std::string& out, size_t cap){
        uint32_t len=u32(); if(!ok||len>cap||len>left()){ ok=false; return false; }
        out.assign(reinterpret_cast<const char*>(p+off), len); off+=len; return true;
    }
};

void put_settings(Writer& w, const RoomSettings& rs){
    w.str(rs.space_id); w.str(rs.name); w.vec3(rs.gravity); w.vec3(rs.bounds_min); w.vec3(rs.bounds_max);
    w.u32(rs.max_occupants); w.f32(rs.interest_radius);
    w.vec3(rs.lighting_ambient); w.vec3(rs.lighting_key_ambient); w.vec3(rs.lighting_sky);
}
bool get_settings(Reader& r, RoomSettings& rs){
    if(!r.str(rs.space_id,kMaxStr)||!r.str(rs.name,kMaxStr)) return false;
    rs.gravity=r.vec3(); rs.bounds_min=r.vec3(); rs.bounds_max=r.vec3();
    rs.max_occupants=r.u32(); rs.interest_radius=r.f32();
    rs.lighting_ambient=r.vec3(); rs.lighting_key_ambient=r.vec3(); rs.lighting_sky=r.vec3();
    return r.ok && r.fin(rs.interest_radius);
}
void put_appearance(Writer& w, const AvatarAppearance& a){
    w.str(a.model_asset); w.str(a.model_hash); w.f32(a.scale); w.f32(a.height);
    w.vec3(a.tint); w.vec3(a.body_color); w.vec3(a.shirt_color); w.vec3(a.pants_color);
}
bool get_appearance(Reader& r, AvatarAppearance& a){
    if(!r.str(a.model_asset,kMaxAsset)||!r.str(a.model_hash,128)) return false;
    a.scale=r.f32(); a.height=r.f32();
    a.tint=r.vec3(); a.body_color=r.vec3(); a.shirt_color=r.vec3(); a.pants_color=r.vec3();
    if(!r.ok) return false;
    if(!r.fin(a.scale)||a.scale<0.01f||a.scale>100.0f) return false;
    if(!r.fin(a.height)||a.height<0.05f||a.height>100.0f) return false;
    return true;
}
void put_animator(Writer& w, const AvatarAnimator& a){
    w.str(a.current_clip); w.str(a.queued_one_shot); w.f32(a.clip_time); w.f32(a.speed);
    w.u8(a.loop?1:0); w.u8(a.paused?1:0); w.f32(a.crossfade_time);
    w.u8(a.playback_authority); w.u8(a.locomotion_state); w.u64(a.clip_start_tick);
    w.str(a.one_shot_clip); w.u64(a.one_shot_start_tick); w.f32(a.one_shot_speed); w.u32(a.one_shot_seq);
    for (const auto& c : a.locomotion_clips) w.str(c);
}
bool get_animator(Reader& r, AvatarAnimator& a){
    if(!r.str(a.current_clip,kMaxClipName)||!r.str(a.queued_one_shot,kMaxClipName)) return false;
    a.clip_time=r.f32(); a.speed=r.f32(); a.loop=r.u8()!=0; a.paused=r.u8()!=0; a.crossfade_time=r.f32();
    a.playback_authority=r.u8(); a.locomotion_state=r.u8(); a.clip_start_tick=r.u64();
    if(!r.str(a.one_shot_clip,kMaxClipName)) return false;
    a.one_shot_start_tick=r.u64(); a.one_shot_speed=r.f32(); a.one_shot_seq=r.u32();
    for (size_t li = 0; li < a.locomotion_clips.size(); ++li) {
        if(!r.str(a.locomotion_clips[li],kMaxClipName)) return false;
    }
    if(!r.ok) return false;
    if(!r.fin(a.clip_time)||a.clip_time<0.0f||a.clip_time>1e9f) return false;
    if(!r.fin(a.speed)||a.speed<0.0f||a.speed>100.0f) return false;
    if(!r.fin(a.crossfade_time)||a.crossfade_time<0.0f||a.crossfade_time>10.0f) return false;
    if(a.locomotion_state>4) return false;
    if(!r.fin(a.one_shot_speed)||a.one_shot_speed<0.0f||a.one_shot_speed>100.0f) return false;
    return true;
}
void put_entity(Writer& w, const EntitySnapshot& e, bool include_class, bool include_avatar = false){
    w.u32(e.id);
    uint8_t flags=0;
    if(e.has_parent) flags|=1<<0; if(e.has_name) flags|=1<<1; if(e.has_transform) flags|=1<<2;
    if(e.has_mesh) flags|=1<<3; if(e.has_collider) flags|=1<<4; if(e.has_avatar) flags|=1<<5;
    if(e.has_script) flags|=1<<6; if(e.has_space) flags|=1<<7;
    // ugc_owner needs a 9th bit: separate byte after flags byte 0.
    // flags2 bit 6: optional replicated class_name string after service.
    uint8_t flags2 = (e.has_ugc_owner ? 1 : 0) | (e.has_sun ? 2 : 0) | (e.has_post ? 4 : 0) | (e.has_sun ? 8 : 0) | (e.has_light ? 16 : 0) | ((e.has_script && e.script.is_module) ? 32 : 0) | ((include_class && e.has_class) ? 64 : 0);
    w.u8(flags); w.u8(flags2);
    if(e.has_parent) w.u32(e.parent_id);
    w.str(canonical_service_name(e.service.empty() ? std::string{"Workspace"} : e.service));
    if(include_class && e.has_class) w.str(e.class_tag.name);
    if(e.has_name) w.str(e.name.value);
    if(e.has_transform){ w.vec3(e.transform.position); w.quat(e.transform.rotation); w.vec3(e.transform.scale); }
    if(e.has_mesh){ w.str(e.mesh.mesh_asset); w.str(e.mesh.material_id); w.vec3(e.mesh.tint_color); w.u8(e.mesh.is_visible?1:0); w.u8(e.mesh.cast_shadows?1:0); }
    if(e.has_collider){ w.vec3(e.collider.center); w.vec3(e.collider.half_extents); w.u8(e.collider.is_static?1:0); }
    if(e.has_avatar){ w.str(e.avatar.user_id); w.str(e.avatar.username); w.u32(e.avatar.peer_id); w.f32(e.avatar.eye_height); w.u8(e.avatar.is_grounded?1:0); w.i64(e.avatar.last_input_sent_ms); w.u64(e.avatar.last_input_seq); w.u64(e.avatar.acked_input_seq); w.u64(e.avatar.acked_tick); }
    if(e.has_script){ w.str(e.script.module_path); w.str(e.script.script_context); w.str(e.script.runtime); w.str(e.script.script_source); w.u64(e.script.fuel_limit); w.u8(e.script.is_active?1:0); w.u32(e.script.tick_interval); }
    if(e.has_space){ w.str(e.space.space_id); w.str(e.space.name); w.vec3(e.space.gravity); w.vec3(e.space.bounds_min); w.vec3(e.space.bounds_max); w.u32(e.space.max_occupants); }
    if(e.has_ugc_owner){ w.str(e.ugc_owner.script_id); w.u64(e.ugc_owner.instance_generation); w.u32(e.ugc_owner.owner_entity_id); }
    if(e.has_sun){ w.f32(e.sun.intensity); w.vec3(e.sun.color); w.u8(e.sun.cast_shadows?1:0); w.vec3(e.sun.direction); }
    if(e.has_post){ w.str(e.post.kind); w.u8(e.post.enabled?1:0); w.f32(e.post.strength); w.vec3(e.post.color); w.i64(e.post.priority); }
    if(e.has_light){ w.u8(e.light.enabled?1:0); w.f32(e.light.intensity); w.vec3(e.light.color); w.f32(e.light.range); w.f32(e.light.cone_angle); }
    if(include_avatar){
        uint8_t ext=0;
        if(e.has_appearance) ext|=1<<0;
        if(e.has_animator) ext|=1<<1;
        w.u8(ext);
        if(e.has_appearance) put_appearance(w,e.appearance);
        if(e.has_animator) put_animator(w,e.animator);
    }
}
bool get_entity(Reader& r, EntitySnapshot& e, bool sv3=true, bool has_ext=false){ // sv3 schemas carry Script.runtime; earlier payloads default wasm
    (void)sv3;
    e.id=r.u32();
    uint8_t f=r.u8(), f2=r.u8(); if(!r.ok) return false;
    e.has_parent=f&1; e.has_name=f&2; e.has_transform=f&4; e.has_mesh=f&8;
    e.has_collider=f&16; e.has_avatar=f&32; e.has_script=f&64; e.has_space=f&128;
    // flags2 byte: bit0 ugc_owner, bit1 sun, bit2 post, bit3 sun direction
    // (old payloads: sun/post absent; dir absent defaults to the standard sun).
    bool has_sun = (f2 & 2) != 0; bool has_post = (f2 & 4) != 0; bool has_sun_dir = (f2 & 8) != 0; bool has_light = (f2 & 16) != 0;
    const bool script_is_module = (f2 & 32) != 0;
    const bool has_class = (f2 & 64) != 0;
    e.has_ugc_owner=f2&1;
    if(e.has_parent) e.parent_id=r.u32();
    if(!r.str(e.service,kMaxServiceStr)) return false;
    e.service=canonical_service_name(e.service);
    if(has_class){ if(!r.str(e.class_tag.name,kMaxClassStr)) return false; e.has_class=true; }
    if(e.has_name && !r.str(e.name.value,kMaxStr)) return false;
    if(e.has_transform){ e.transform.position=r.vec3(); e.transform.rotation=r.quat(); e.transform.scale=r.vec3(); }
    if(e.has_mesh){ if(!r.str(e.mesh.mesh_asset,kMaxAsset)||!r.str(e.mesh.material_id,1024)) return false; e.mesh.tint_color=r.vec3(); e.mesh.is_visible=r.u8()!=0; e.mesh.cast_shadows=r.u8()!=0; }
    if(e.has_collider){ e.collider.center=r.vec3(); e.collider.half_extents=r.vec3(); e.collider.is_static=r.u8()!=0; }
    if(e.has_avatar){ if(!r.str(e.avatar.user_id,kMaxStr)||!r.str(e.avatar.username,kMaxStr)) return false; e.avatar.peer_id=r.u32(); e.avatar.eye_height=r.f32(); e.avatar.is_grounded=r.u8()!=0; e.avatar.last_input_sent_ms=static_cast<int64_t>(r.u64()); e.avatar.last_input_seq=r.u64(); e.avatar.acked_input_seq=r.u64(); e.avatar.acked_tick=r.u64(); if(!r.fin(e.avatar.eye_height)) return false; }
    if(e.has_script){ if(sv3){ if(!r.str(e.script.module_path,kMaxAsset)||!r.str(e.script.script_context,64)||!r.str(e.script.runtime,64)||!r.str(e.script.script_source,kMaxScript)) return false; } else { if(!r.str(e.script.module_path,kMaxAsset)||!r.str(e.script.script_context,64)||!r.str(e.script.script_source,kMaxScript)) return false; e.script.runtime="wasm"; } e.script.fuel_limit=r.u64(); e.script.is_active=r.u8()!=0; e.script.tick_interval=r.u32(); e.script.is_module=script_is_module; }
    if(e.has_space){ if(!r.str(e.space.space_id,kMaxStr)||!r.str(e.space.name,kMaxStr)) return false; e.space.gravity=r.vec3(); e.space.bounds_min=r.vec3(); e.space.bounds_max=r.vec3(); e.space.max_occupants=r.u32(); }
    if(e.has_ugc_owner){ if(!r.str(e.ugc_owner.script_id,kMaxAsset)) return false; e.ugc_owner.instance_generation=r.u64(); e.ugc_owner.owner_entity_id=r.u32(); }
    if(has_sun){ e.has_sun=true; e.sun.intensity=r.f32(); e.sun.color=r.vec3(); e.sun.cast_shadows=r.u8()!=0; if(has_sun_dir) e.sun.direction=r.vec3(); if(!r.fin(e.sun.intensity)) return false; }
    if(has_post){ e.has_post=true; if(!r.str(e.post.kind,64)) return false; e.post.enabled=r.u8()!=0; e.post.strength=r.f32(); e.post.color=r.vec3(); e.post.priority=static_cast<int>(r.i64()); if(!r.fin(e.post.strength)) return false; }
    if(has_light){ e.has_light=true; e.light.enabled=r.u8()!=0; e.light.intensity=r.f32(); e.light.color=r.vec3(); e.light.range=r.f32(); e.light.cone_angle=r.f32(); if(!r.fin(e.light.intensity)||!r.fin(e.light.range)||!r.fin(e.light.cone_angle)) return false; }
    if(has_ext){
        const uint8_t ext=r.u8(); if(!r.ok) return false;
        if(ext&1){ e.has_appearance=true; if(!get_appearance(r,e.appearance)) return false; }
        if(ext&2){ e.has_animator=true; if(!get_animator(r,e.animator)) return false; }
        if(ext&~3) return false;
    }
    return r.ok;
}
// Compact delta entity record: only the components named in mask are
// present. A masked component still writes a presence byte so a component
// that disappeared from the entity clears itself on the receiver.
void put_compact_entity(Writer& w, const EntitySnapshot& e, uint16_t mask){
    w.u32(e.id); w.u16(mask);
    if(mask & kEntityFieldService) w.str(canonical_service_name(e.service.empty() ? std::string{"Workspace"} : e.service));
    if(mask & kEntityFieldParent){ w.u8(e.has_parent?1:0); if(e.has_parent) w.u32(e.parent_id); }
    if(mask & kEntityFieldName){ w.u8(e.has_name?1:0); if(e.has_name) w.str(e.name.value); }
    if(mask & kEntityFieldTransform){ w.u8(e.has_transform?1:0); if(e.has_transform){ w.vec3(e.transform.position); w.quat(e.transform.rotation); w.vec3(e.transform.scale); } }
    if(mask & kEntityFieldMesh){ w.u8(e.has_mesh?1:0); if(e.has_mesh){ w.str(e.mesh.mesh_asset); w.str(e.mesh.material_id); w.vec3(e.mesh.tint_color); w.u8(e.mesh.is_visible?1:0); w.u8(e.mesh.cast_shadows?1:0); } }
    if(mask & kEntityFieldCollider){ w.u8(e.has_collider?1:0); if(e.has_collider){ w.vec3(e.collider.center); w.vec3(e.collider.half_extents); w.u8(e.collider.is_static?1:0); } }
    if(mask & kEntityFieldAvatar){ w.u8(e.has_avatar?1:0); if(e.has_avatar){ w.str(e.avatar.user_id); w.str(e.avatar.username); w.u32(e.avatar.peer_id); w.f32(e.avatar.eye_height); w.u8(e.avatar.is_grounded?1:0); w.i64(e.avatar.last_input_sent_ms); w.u64(e.avatar.last_input_seq); w.u64(e.avatar.acked_input_seq); w.u64(e.avatar.acked_tick); } }
    if(mask & kEntityFieldScript){ w.u8(e.has_script?1:0); if(e.has_script){ w.str(e.script.module_path); w.str(e.script.script_context); w.str(e.script.runtime); w.str(e.script.script_source); w.u64(e.script.fuel_limit); w.u8(e.script.is_active?1:0); w.u32(e.script.tick_interval); w.u8(e.script.is_module?1:0); } }
    if(mask & kEntityFieldSpace){ w.u8(e.has_space?1:0); if(e.has_space){ w.str(e.space.space_id); w.str(e.space.name); w.vec3(e.space.gravity); w.vec3(e.space.bounds_min); w.vec3(e.space.bounds_max); w.u32(e.space.max_occupants); } }
    if(mask & kEntityFieldUgcOwner){ w.u8(e.has_ugc_owner?1:0); if(e.has_ugc_owner){ w.str(e.ugc_owner.script_id); w.u64(e.ugc_owner.instance_generation); w.u32(e.ugc_owner.owner_entity_id); } }
    if(mask & kEntityFieldSun){ w.u8(e.has_sun?1:0); if(e.has_sun){ w.f32(e.sun.intensity); w.vec3(e.sun.color); w.u8(e.sun.cast_shadows?1:0); w.vec3(e.sun.direction); } }
    if(mask & kEntityFieldPost){ w.u8(e.has_post?1:0); if(e.has_post){ w.str(e.post.kind); w.u8(e.post.enabled?1:0); w.f32(e.post.strength); w.vec3(e.post.color); w.i64(e.post.priority); } }
    if(mask & kEntityFieldLight){ w.u8(e.has_light?1:0); if(e.has_light){ w.u8(e.light.enabled?1:0); w.f32(e.light.intensity); w.vec3(e.light.color); w.f32(e.light.range); w.f32(e.light.cone_angle); } }
    if(mask & kEntityFieldClass){ w.u8(e.has_class?1:0); if(e.has_class) w.str(e.class_tag.name); }
    if(mask & kEntityFieldAppearance){ w.u8(e.has_appearance?1:0); if(e.has_appearance) put_appearance(w,e.appearance); }
    if(mask & kEntityFieldAnimator){ w.u8(e.has_animator?1:0); if(e.has_animator) put_animator(w,e.animator); }
}
bool get_compact_entity(Reader& r, EntitySnapshot& e, uint16_t& mask){
    e = EntitySnapshot{};
    e.id = r.u32(); mask = r.u16();
    if(!r.ok) return false;
    if(mask & kEntityFieldService){ std::string svc; if(!r.str(svc,kMaxServiceStr)) return false; e.service = canonical_service_name(svc.empty() ? std::string{"Workspace"} : svc); }
    auto pres = [&](bool& has) -> bool { uint8_t b = r.u8(); if(!r.ok) return false; has = b != 0; return has; };
    if(mask & kEntityFieldParent){ if(pres(e.has_parent)) e.parent_id = r.u32(); }
    if(mask & kEntityFieldName){ if(pres(e.has_name) && !r.str(e.name.value,kMaxStr)) return false; }
    if(mask & kEntityFieldTransform){ if(pres(e.has_transform)){ e.transform.position=r.vec3(); e.transform.rotation=r.quat(); e.transform.scale=r.vec3(); } }
    if(mask & kEntityFieldMesh){ if(pres(e.has_mesh)){ if(!r.str(e.mesh.mesh_asset,kMaxAsset)||!r.str(e.mesh.material_id,1024)) return false; e.mesh.tint_color=r.vec3(); e.mesh.is_visible=r.u8()!=0; e.mesh.cast_shadows=r.u8()!=0; } }
    if(mask & kEntityFieldCollider){ if(pres(e.has_collider)){ e.collider.center=r.vec3(); e.collider.half_extents=r.vec3(); e.collider.is_static=r.u8()!=0; } }
    if(mask & kEntityFieldAvatar){ if(pres(e.has_avatar)){ if(!r.str(e.avatar.user_id,kMaxStr)||!r.str(e.avatar.username,kMaxStr)) return false; e.avatar.peer_id=r.u32(); e.avatar.eye_height=r.f32(); e.avatar.is_grounded=r.u8()!=0; e.avatar.last_input_sent_ms=static_cast<int64_t>(r.u64()); e.avatar.last_input_seq=r.u64(); e.avatar.acked_input_seq=r.u64(); e.avatar.acked_tick=r.u64(); if(!r.fin(e.avatar.eye_height)) return false; } }
    if(mask & kEntityFieldScript){ if(pres(e.has_script)){ if(!r.str(e.script.module_path,kMaxAsset)||!r.str(e.script.script_context,64)||!r.str(e.script.runtime,64)||!r.str(e.script.script_source,kMaxScript)) return false; e.script.fuel_limit=r.u64(); e.script.is_active=r.u8()!=0; e.script.tick_interval=r.u32(); e.script.is_module=r.u8()!=0; } }
    if(mask & kEntityFieldSpace){ if(pres(e.has_space)){ if(!r.str(e.space.space_id,kMaxStr)||!r.str(e.space.name,kMaxStr)) return false; e.space.gravity=r.vec3(); e.space.bounds_min=r.vec3(); e.space.bounds_max=r.vec3(); e.space.max_occupants=r.u32(); } }
    if(mask & kEntityFieldUgcOwner){ if(pres(e.has_ugc_owner)){ if(!r.str(e.ugc_owner.script_id,kMaxAsset)) return false; e.ugc_owner.instance_generation=r.u64(); e.ugc_owner.owner_entity_id=r.u32(); } }
    if(mask & kEntityFieldSun){ if(pres(e.has_sun)){ e.sun.intensity=r.f32(); e.sun.color=r.vec3(); e.sun.cast_shadows=r.u8()!=0; e.sun.direction=r.vec3(); if(!r.fin(e.sun.intensity)) return false; } }
    if(mask & kEntityFieldPost){ if(pres(e.has_post)){ if(!r.str(e.post.kind,64)) return false; e.post.enabled=r.u8()!=0; e.post.strength=r.f32(); e.post.color=r.vec3(); e.post.priority=static_cast<int>(r.i64()); if(!r.fin(e.post.strength)) return false; } }
    if(mask & kEntityFieldLight){ if(pres(e.has_light)){ e.light.enabled=r.u8()!=0; e.light.intensity=r.f32(); e.light.color=r.vec3(); e.light.range=r.f32(); e.light.cone_angle=r.f32(); if(!r.fin(e.light.intensity)||!r.fin(e.light.range)||!r.fin(e.light.cone_angle)) return false; } }
    if(mask & kEntityFieldClass){ if(pres(e.has_class) && !r.str(e.class_tag.name,kMaxClassStr)) return false; }
    if(mask & kEntityFieldAppearance){ if(pres(e.has_appearance) && !get_appearance(r,e.appearance)) return false; }
    if(mask & kEntityFieldAnimator){ if(pres(e.has_animator) && !get_animator(r,e.animator)) return false; }
    return r.ok;
}
} // namespace

bool is_binary_snapshot_payload(const std::string& payload){
    return payload.size()>=4 && std::memcmp(payload.data(),kMagic,4)==0;
}

std::string WorldSnapshot::to_binary(bool include_class, bool include_avatar) const {
    Writer w; w.buf.append(kMagic,4); w.u8(include_avatar ? kKindSnapshotExt : kKindSnapshot); w.u32(schema_version);
    w.u64(tick); w.str(room_name); put_settings(w,room_settings);
    w.u32(static_cast<uint32_t>(entities.size()));
    for(const auto& e: entities) put_entity(w,e,include_class,include_avatar);
    return w.buf;
}
bool WorldSnapshot::from_binary(const std::string& payload, WorldSnapshot& out){
    if(payload.empty()||payload.size()>kMaxBytes) return false;
    Reader r{reinterpret_cast<const uint8_t*>(payload.data()), payload.size()};
    if(r.left() < 9 || std::memcmp(r.p, kMagic, 4) != 0) return false;
    r.off = 4;
    const uint8_t kind = r.u8();
    if(kind != kKindSnapshot && kind != kKindSnapshotExt) return false;
    const bool has_ext = (kind == kKindSnapshotExt);
    WorldSnapshot s;
    s.schema_version=r.u32();
    if(s.schema_version!=kSupportedSchemaVersion && s.schema_version!=kSchemaVersionV2 && s.schema_version!=kSchemaVersionV1) return false;
    s.tick=r.u64();
    if(!r.str(s.room_name,kMaxStr)) return false;
    if(!get_settings(r,s.room_settings)) return false;
    uint32_t count=r.u32(); if(!r.ok||count>kMaxEntities) return false;
    s.entities.reserve(count);
    const bool sv3 = s.schema_version>=3;
    for(uint32_t i=0;i<count;++i){ EntitySnapshot e; if(!get_entity(r,e,sv3,has_ext)) return false; s.entities.push_back(std::move(e)); }
    if(!r.ok) return false;
    migrate_legacy_space(s);
    if(!snapshot_parse::validate_snapshot_semantics(s)) return false;
    out=std::move(s); return true;
}

std::string WorldDelta::to_binary(bool include_class, bool include_avatar) const {
    const bool compact = !changed_fields.empty() && changed_fields.size() == entities.size();
    const uint8_t kind = compact ? (include_avatar ? kKindDeltaCompactExt : kKindDeltaCompact)
                                 : (include_avatar ? kKindDeltaExt : kKindDelta);
    Writer w; w.buf.append(kMagic,4); w.u8(kind); w.u32(schema_version);
    w.u64(base_tick); w.u64(tick); w.str(room_name); put_settings(w,room_settings);
    w.u32(static_cast<uint32_t>(removed_ids.size()));
    for(uint32_t id: removed_ids) w.u32(id);
    w.u32(static_cast<uint32_t>(entities.size()));
    if(compact){
        for(size_t i=0;i<entities.size();++i) {
            uint16_t mask = changed_fields[i];
            if(!include_class) mask &= static_cast<uint16_t>(~kEntityFieldClass);
            if(!include_avatar) mask &= static_cast<uint16_t>(~(kEntityFieldAppearance | kEntityFieldAnimator));
            put_compact_entity(w,entities[i],mask);
        }
    }
    else { for(const auto& e: entities) put_entity(w,e,include_class,include_avatar); }
    return w.buf;
}
bool WorldDelta::from_binary(const std::string& payload, WorldDelta& out){
    if(payload.empty()||payload.size()>kMaxBytes) return false;
    Reader r{reinterpret_cast<const uint8_t*>(payload.data()), payload.size()};
    if(r.left() < 9 || std::memcmp(r.p, kMagic, 4) != 0) return false;
    r.off = 4;
    const uint8_t kind = r.u8();
    if(kind != kKindDelta && kind != kKindDeltaCompact && kind != kKindDeltaExt && kind != kKindDeltaCompactExt) return false;
    const bool compact = (kind == kKindDeltaCompact || kind == kKindDeltaCompactExt);
    const bool has_ext = (kind == kKindDeltaExt || kind == kKindDeltaCompactExt);
    WorldDelta d; d.is_delta=true;
    d.schema_version=r.u32();
    if(d.schema_version!=kSupportedSchemaVersion && d.schema_version!=kSchemaVersionV2 && d.schema_version!=kSchemaVersionV1) return false;
    d.base_tick=r.u64(); d.tick=r.u64();
    if(!r.str(d.room_name,kMaxStr)) return false;
    if(!get_settings(r,d.room_settings)) return false;
    uint32_t rc=r.u32(); if(!r.ok||rc>kMaxEntities) return false;
    d.removed_ids.reserve(rc);
    for(uint32_t i=0;i<rc;++i) d.removed_ids.push_back(r.u32());
    uint32_t count=r.u32(); if(!r.ok||count>kMaxEntities) return false;
    d.entities.reserve(count);
    if(compact){
        d.changed_fields.reserve(count);
        for(uint32_t i=0;i<count;++i){ EntitySnapshot e; uint16_t mask=0; if(!get_compact_entity(r,e,mask)) return false; d.entities.push_back(std::move(e)); d.changed_fields.push_back(mask); }
    } else {
        const bool sv3 = d.schema_version>=3;
        for(uint32_t i=0;i<count;++i){ EntitySnapshot e; if(!get_entity(r,e,sv3,has_ext)) return false; d.entities.push_back(std::move(e)); }
    }
    if(!r.ok) return false;
    { WorldSnapshot tmp; tmp.room_settings=d.room_settings; tmp.entities=d.entities; migrate_legacy_space(tmp); d.room_settings=tmp.room_settings; d.entities=std::move(tmp.entities); }
    if(!snapshot_parse::validate_delta_semantics(d, compact)) return false;
    out=std::move(d); return true;
}

} // namespace crumblt::ecs
