#pragma once
#include "studio_types.hpp"
#include <string>

// Studio room upload + choosable local save location (see studio_publish.cpp).
namespace crumblt::studio_publish {
using crumblt::studio_types::ProjectState;

// Serializes the registry to room JSON under an explicit room name
// (tick 0, same snapshot the local save writes). The unused parameter is
// kept for symmetry with future validation hooks.
std::string serialize_room_json(const crumblt::Registry& registry,
                                const std::string& room_name,
                                const std::string& error_out = {});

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
                      std::string& room_id_out, std::string& uploader_out, std::string& error);

} // namespace crumblt::studio_publish
