#pragma once

// M7 generated API reference + capability matrix (Task.md "Documentation and
// tooling": generated API reference from the capability/signature table and a
// formal capability matrix). The capability rows are rendered directly from
// capabilities::all_capabilities(); API rows come from the table below, which
// mirrors Specifications/Scripting_API.md. `crumblt-tests` block 16b checks
// that docs/API_REFERENCE.md and docs/CAPABILITY_MATRIX.md match this output
// (set CRUMBLT_UPDATE_API_DOCS=1 to regenerate).

#include <string>
#include <vector>

namespace crumblt::api_reference {

struct ApiEntry {
    const char* group;
    const char* luau;
    const char* wasm;
    const char* capability; // comma-separated capability names, "-" = none
    const char* description;
};

const std::vector<ApiEntry>& api_entries();
std::string render_api_reference();
std::string render_capability_matrix();
// Paths relative to the repo root.
const char* api_reference_doc_path();
const char* capability_matrix_doc_path();

} // namespace crumblt::api_reference