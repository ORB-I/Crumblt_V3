#pragma once
// M5 2D GUI renderer: deterministic CPU display-list builder (no GL needed,
// unit-testable) plus a fixed-function OpenGL 1.1 painter that draws the
// display list after the 3D world pass. Text uses an original 3x5 bitmap font
// bundled in code (CC0, see assets/fonts/LICENSE-crumblt-bitmap.txt) rasterised
// into a cached 11x20-cell alpha atlas; glyph advances and line heights match
// measure_text_size() in gui.hpp so layout and pixels agree.
#include "crumblt/core/gui.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace crumblt::gui {

// ---- Bitmap font ---------------------------------------------------------

// Maps a Unicode codepoint to the glyph actually drawn: ASCII lowercase folds
// to uppercase; unsupported codepoints fall back to '?'.
uint32_t gui_font_codepoint(uint32_t cp);
// The 5 rows of a glyph; each row has 3 columns, '#' = ink, ' ' = empty.
const char* gui_font_glyph_rows(uint32_t mapped_codepoint);
// Atlas geometry (COLUMNS x ROWS cells, cell width/height in texels).
inline constexpr int kGuiFontAtlasCols = 16;
inline constexpr int kGuiFontAtlasRows = 8;
inline constexpr int kGuiFontCellW = 11;
inline constexpr int kGuiFontCellH = 20;
inline constexpr uint32_t kGuiFontWhiteCell = 95; // alpha atlas cell filled white
int gui_font_atlas_index(uint32_t cp);
// Rasterises the alpha atlas (8-bit coverage, COLS*CELL_W x ROWS*CELL_H).
std::vector<uint8_t> build_gui_font_atlas();

// ---- Display list ---------------------------------------------------------

enum class GuiPrimitiveKind : uint8_t {
    Rect = 0,       // solid axis-aligned quad (rotation may still apply)
    RoundedRect,    // solid quad with quad-approximated rounded corners
    Border,         // outline drawn as four bars (sharp corners)
    Glyph,          // one text glyph quad sampled from the font atlas
    TextRule,       // textured white rule (underline / caret) in the font batch
    Image,          // image quad (or 9-slice source described by fields)
};

struct GuiPrimitive {
    GuiPrimitiveKind kind{GuiPrimitiveKind::Rect};
    uint32_t node_id{0};
    GuiRect rect{};            // virtual coordinates
    float rotation{0.0f};      // clockwise degrees about pivot (inherited from element)
    GuiVec2 pivot{0.0f, 0.0f}; // virtual coordinates
    GuiColor3 color{1.0f, 1.0f, 1.0f};
    float alpha{1.0f};
    float radius{0.0f};        // RoundedRect corner radius (virtual px)
    float border_width{0.0f};  // Border bar thickness (virtual px)
    // Glyph / TextRule
    uint32_t codepoint{0};
    float font_size{14.0f};
    bool bold{false};
    bool italic{false};
    bool underline{false};
    // Image
    std::string image_path;
    float image_rect_offset_x{0.0f};
    float image_rect_offset_y{0.0f};
    float image_rect_w{0.0f};  // 0 = full source image
    float image_rect_h{0.0f};
    int scale_type{0};         // enums::ScaleType_*
    float slice_l{0.0f}, slice_t{0.0f}, slice_r{0.0f}, slice_b{0.0f};
    float slice_scale{1.0f};
    bool image_missing{false};
    // Scissor state for this primitive (virtual coordinates).
    bool clip_active{false};
    GuiRect clip_rect{};
};

struct GuiDisplayListStats {
    size_t elements_visited{0};
    size_t elements_drawn{0};
    size_t elements_skipped_hidden{0};
    size_t text_elements{0};
    size_t glyphs{0};           // glyph primitives (includes stroke shadow copies)
    size_t images{0};
    size_t images_unique{0};
    size_t images_missing{0};
    size_t rounded{0};
    size_t borders{0};
    size_t clipped{0};
    std::vector<std::string> image_paths;         // unique, first-use order
    std::vector<std::string> missing_image_paths; // unique, first-use order
};

struct GuiDisplayList {
    GuiVirtualViewport viewport;
    std::vector<GuiPrimitive> primitives;
    GuiDisplayListStats stats;
    // Deterministic JSON dump used by golden tests and the Studio "gui dump"
    // console command. Floats are rounded to 3 decimals.
    std::string to_json() const;
};

struct GuiRenderOptions {
    bool draw_text{true};
    bool draw_carets{true};
    bool draw_placeholders{true};
    bool draw_images{true};
    float caret_blink_seconds{0.0f}; // 0 = caret solid (deterministic default)
};

// Builds the display list for the current runtime layout. The runtime layout
// is refreshed if dirty. Primitives are emitted in draw order (back to front)
// and never contain non-finite coordinates.
GuiDisplayList build_gui_display_list(const GuiRuntime& runtime,
                                      const GuiRenderOptions& options = {});

// Estimated GL draw calls if rendered as-is: contiguous primitives sharing a
// clip rectangle and a texture (solid / font / one image) form one batch.
size_t count_gui_draw_calls(const GuiDisplayList& list);

// ---- World-space GUI (M6) -------------------------------------------------

// Builds the display list of one BillboardGui/SurfaceGui laid out into its
// canvas (compute_world_layout) in canvas pixel coordinates. No runtime state
// (no hover/pressed/focus caret) is applied; options still control text,
// images and placeholders.
GuiDisplayList build_world_gui_display_list(const GuiDocument& doc, uint32_t world_id,
                                            float canvas_w, float canvas_h,
                                            const GuiRenderOptions& options = {});

// Adornee description supplied by the host from its snapshot/registry.
// Units are studs. rot is a w,x,y,z quaternion; size is the full box extents
// (half_extents * 2 * abs(scale)) in the adornee's local axes. Avatars use
// size {2*radius, height, 2*radius}. Entity transforms are capsule centres, so
// the "Head" bone anchor is approximated at height * 0.35 above the centre and
// torso/root part anchors at the transform itself (other bone names ignored).
struct GuiWorldEntity {
    uint32_t id{0};
    std::string name;
    float pos[3]{0.0f, 0.0f, 0.0f};
    float rot[4]{1.0f, 0.0f, 0.0f, 0.0f}; // w,x,y,z
    float size[3]{1.0f, 1.0f, 1.0f};
    bool is_avatar{false};
    float avatar_height{5.0f};
};

struct GuiWorldCamera {
    float pos[3]{0.0f, 10.0f, 20.0f};
    float forward[3]{0.0f, 0.0f, -1.0f};
    float up[3]{0.0f, 1.0f, 0.0f};
    float right[3]{1.0f, 0.0f, 0.0f};
    float fov_y_deg{60.0f};
    float near_z{0.1f};
    float far_z{1000.0f};
};

struct GuiWorldStats {
    size_t world_guis{0};
    size_t drawn{0};
    size_t skipped_disabled{0};
    size_t skipped_no_adornee{0};
    size_t skipped_too_far{0};
    size_t canvases{0};
    size_t display_primitives{0};
};

// ---- GL painter -----------------------------------------------------------

// Fixed-function GL 1.1 renderer with a pimpl (no GL headers in this file).
// Rendering uses device-pixel scissor clipping and a full-window ortho
// projection; it saves/restores the GL state it touches.
class GuiRenderer {
public:
    GuiRenderer();
    ~GuiRenderer();
    GuiRenderer(const GuiRenderer&) = delete;
    GuiRenderer& operator=(const GuiRenderer&) = delete;

    // Base directory for relative image paths (empty = process CWD). Only
    // validated relative images with .png/.jpg/.jpeg/.bmp extensions load.
    void set_asset_root(const std::string& root);
    const std::string& asset_root() const;

    // Draws the display list into the current GL context with viewport
    // dimensions width x height (device pixels). Does not clear the target,
    // and leaves GL state restored. Returns the number of GL draw batches.
    size_t draw(const GuiDisplayList& list, int width, int height);

    // Draws the list into a sub-rectangle of the current target: (offset_x,
    // offset_y) is the top-left origin of the GUI viewport inside a
    // target_width x target_height framebuffer (device pixels). Used by hosts
    // that render the GUI inside a viewport widget or dock region.
    size_t draw_in_rect(const GuiDisplayList& list, int width, int height,
                        int offset_x, int offset_y, int target_width, int target_height);

    // Convenience: build the display list from the runtime and draw it.
    size_t draw_runtime(const GuiRuntime& runtime, int width, int height,
                        const GuiRenderOptions& options = {});
    size_t draw_runtime_in_rect(const GuiRuntime& runtime, int width, int height,
                                int offset_x, int offset_y, int target_width, int target_height,
                                const GuiRenderOptions& options = {});

    // M6: renders every enabled BillboardGui/SurfaceGui in doc into its own
    // offscreen FBO (pos/neg alpha), then maps the result onto camera-facing
    // billboard quads or adornee face quads in the current 3D scene (using
    // camera projection/viewport target_width x target_height). Depth test /
    // AlwaysOnTop / MaxDistance fade are applied per GUI; GL state is saved
    // and restored. Returns the number of GL batches issued.
    size_t draw_world(const GuiDocument& doc, const std::vector<GuiWorldEntity>& entities,
                      const GuiWorldCamera& camera, int target_width, int target_height,
                      const GuiRenderOptions& options = {}, GuiWorldStats* stats = nullptr);

    // Frees cached GPU textures (font atlas + images). Safe to call anytime.
    void release();
    // Image cache diagnostics (for tests/console).
    size_t cached_image_count() const;
    size_t missing_image_count() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace crumblt::gui
