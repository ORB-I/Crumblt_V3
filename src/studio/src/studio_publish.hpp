#pragma once
#include "studio_types.hpp"
#include <string>

// Studio room upload + choosable local save location (see studio_publish.cpp).
namespace crumblt::gui { class GuiDocument; }
namespace crumblt::studio_publish {
using crumblt::studio_types::ProjectState;

// Account login (shared remembered Supabase session with client/launcher).
struct AccountInfo {
    bool signed_in{false};
    std::string email;
    std::string user_id;
    std::string supervisor_user_id;
    std::string username;
    std::string display_name;
};

// Face name for account UI: profile display_name, else @username, else
// email. Display only — never used as an identity/token.
std::string account_face_name(const AccountInfo& info);
bool sign_in_account(const std::string& email, const std::string& password,
                     AccountInfo& out, std::string& error);
bool restore_account(AccountInfo& out);
bool sign_out_account();
std::string shared_session_path();

// One avatar/asset entry recorded in a room package manifest.
struct RoomPackageAsset {
    std::string path;    // logical asset path (e.g. assets/models/avatar/avatar_animated_v3.glb)
    std::string sha256;  // content hash of the copied file
    uint64_t bytes{0};
};

// Writes a self-contained room package directory:
//   <out_dir>/<room>.json           room snapshot (avatar fields included)
//   <out_dir>/<asset logical path>  every referenced avatar model (+ siblings for .gltf)
//   <out_dir>/package_manifest.json {"room": ..., "assets": [{path, sha256, bytes}]}
// Fails when a referenced avatar asset is missing, unsafe, unreadable or does
// not match the model_hash recorded on the avatar.
// ui (optional) embeds the room's StarterGui document under the room JSON
// "ui" section (gui_v1); nullptr keeps the room without a ui section.
bool write_room_package(const crumblt::Registry& registry,
                        const std::string& room_name,
                        const std::string& out_dir,
                        std::vector<RoomPackageAsset>* assets_out,
                        std::string& error,
                        const crumblt::gui::GuiDocument* ui = nullptr);

// Serializes the registry to room JSON under an explicit room name
// (tick 0, same snapshot the local save writes). The unused parameter is
// kept for symmetry with future validation hooks.
// ui (optional) embeds the StarterGui document as the room JSON "ui" section.
std::string serialize_room_json(const crumblt::Registry& registry,
                                const std::string& room_name,
                                const std::string& error_out = {},
                                const crumblt::gui::GuiDocument* ui = nullptr);

// Validates locally, mints/uses a bearer (override > remembered account >
// guest device), POSTs /api/v1/rooms/upload, returns the new room id and
// the uploader identity the supervisor stamped on it.
bool upload_room_json(const std::string& supervisor_url,
                      const std::string& room_name,
                      const std::string& room_json,
                      const std::string& bearer_override,
                      bool use_account,
                      const std::string& supabase_url_override,
                      const std::string& supabase_anon_key_override,
                      std::string& room_id_out, std::string& uploader_out, std::string& error,
                      std::string* listing_note_out = nullptr);

} // namespace crumblt::studio_publish
