#pragma once
// M5 headless GUI core: class/property model, validation, limits, deterministic
// layout (virtual 1600x900 canvas scaled uniformly with letterboxing), hit
// testing, input/event queue, rich text subset, text sanitisation and JSON
// serialisation. No GL / windowing dependency; the 2D renderer and the
// Luau/WASM bindings build on top of this file.
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
#include <map>
#include <unordered_map>
#include <optional>

namespace crumblt::gui {

inline constexpr int kGuiAbiVersion = 1;
inline constexpr float kVirtualWidth = 1600.0f;
inline constexpr float kVirtualHeight = 900.0f;

enum class GuiClass : uint16_t {
    None = 0,
    PlayerGui,
    StarterGui,
    ScreenGui,
    Frame,
    ScrollingFrame,
    CanvasGroup,
    ViewportFrame,
    TextLabel,
    TextButton,
    TextBox,
    ImageLabel,
    ImageButton,
    UIListLayout,
    UIGridLayout,
    UIPadding,
    UIAspectRatioConstraint,
    UISizeConstraint,
    UIScale,
    BillboardGui,
    SurfaceGui,
    Count
};

const char* gui_class_name(GuiClass cls);
GuiClass gui_class_from_name(const std::string& name);
// GuiObject classes (Frame, ScrollingFrame, CanvasGroup, ViewportFrame,
// TextLabel, TextButton, TextBox, ImageLabel, ImageButton).
bool gui_class_is_element(GuiClass cls);
// Layout modifier classes (UIListLayout, UIGridLayout, UIPadding,
// UIAspectRatioConstraint, UISizeConstraint, UIScale).
bool gui_class_is_layout(GuiClass cls);
bool gui_class_is_text(GuiClass cls);
bool gui_class_is_image(GuiClass cls);
bool gui_class_is_button(GuiClass cls);
bool gui_class_is_scrolling(GuiClass cls);
bool gui_class_is_container(GuiClass cls); // can hold element children
// World-space GUI containers (BillboardGui, SurfaceGui). They live directly
// under PlayerGui/StarterGui like ScreenGui and hold elements/layout modifiers.
bool gui_class_is_world(GuiClass cls);

// Stable integer enum ids (Luau Enum.* and WASM use the same values).
namespace enums {
inline constexpr int TextXAlignment_Left = 0;
inline constexpr int TextXAlignment_Right = 1;
inline constexpr int TextXAlignment_Center = 2;
inline constexpr int TextYAlignment_Top = 0;
inline constexpr int TextYAlignment_Center = 1;
inline constexpr int TextYAlignment_Bottom = 2;
inline constexpr int ScaleType_Stretch = 0;
inline constexpr int ScaleType_Slice = 1;
inline constexpr int ScaleType_Tile = 2;
inline constexpr int ScaleType_Fit = 3;
inline constexpr int SortOrder_LayoutOrder = 0;
inline constexpr int SortOrder_Name = 1;
inline constexpr int SortOrder_Index = 2;
inline constexpr int FillDirection_Horizontal = 0;
inline constexpr int FillDirection_Vertical = 1;
inline constexpr int HorizontalAlignment_Left = 0;
inline constexpr int HorizontalAlignment_Center = 1;
inline constexpr int HorizontalAlignment_Right = 2;
inline constexpr int VerticalAlignment_Top = 0;
inline constexpr int VerticalAlignment_Center = 1;
inline constexpr int VerticalAlignment_Bottom = 2;
inline constexpr int AutomaticSize_None = 0;
inline constexpr int AutomaticSize_X = 1;
inline constexpr int AutomaticSize_Y = 2;
inline constexpr int AutomaticSize_XY = 3;
inline constexpr int MouseFilter_Stop = 0;
inline constexpr int MouseFilter_Pass = 1;
inline constexpr int MouseFilter_Ignore = 2;
inline constexpr int ZIndexBehavior_Sibling = 0;
inline constexpr int ZIndexBehavior_Global = 1;
inline constexpr int AspectType_FitWithinMaxSize = 0;
inline constexpr int AspectType_ScaleWithParentSize = 1;
inline constexpr int DominantAxis_Width = 0;
inline constexpr int DominantAxis_Height = 1;
// World GUI enums (M6).
inline constexpr int Face_Front = 0;
inline constexpr int Face_Back = 1;
inline constexpr int Face_Left = 2;
inline constexpr int Face_Right = 3;
inline constexpr int Face_Top = 4;
inline constexpr int Face_Bottom = 5;
inline constexpr int SizingMode_FixedSize = 0;
inline constexpr int SizingMode_PixelsPerStud = 1;
} // namespace enums

enum class PropKind : uint8_t { None = 0, Bool, Number, String, UDim, UDim2, Vector2, Color3 };

struct GuiVec2 { float x{0.0f}; float y{0.0f}; };
struct GuiColor3 { float r{0.0f}; float g{0.0f}; float b{0.0f}; };
struct GuiUDim { float scale{0.0f}; float offset{0.0f}; };
struct GuiUDim2 { GuiUDim x{}; GuiUDim y{}; };

struct GuiValue {
    PropKind kind{PropKind::None};
    bool b{false};
    double n{0.0};
    std::string s;
    GuiUDim2 u2{};
    GuiVec2 v2{};
    GuiColor3 color{};
    GuiUDim u{};
    static GuiValue make_bool(bool v) { GuiValue x; x.kind = PropKind::Bool; x.b = v; return x; }
    static GuiValue make_number(double v) { GuiValue x; x.kind = PropKind::Number; x.n = v; return x; }
    static GuiValue make_string(std::string v) { GuiValue x; x.kind = PropKind::String; x.s = std::move(v); return x; }
    static GuiValue make_udim2(GuiUDim2 v) { GuiValue x; x.kind = PropKind::UDim2; x.u2 = v; return x; }
    static GuiValue make_vec2(GuiVec2 v) { GuiValue x; x.kind = PropKind::Vector2; x.v2 = v; return x; }
    static GuiValue make_color(GuiColor3 v) { GuiValue x; x.kind = PropKind::Color3; x.color = v; return x; }
    static GuiValue make_udim(GuiUDim v) { GuiValue x; x.kind = PropKind::UDim; x.u = v; return x; }
    bool operator==(const GuiValue& o) const;
    bool operator!=(const GuiValue& o) const { return !(*this == o); }
};

const char* prop_kind_name(PropKind kind);
std::optional<PropKind> gui_property_kind(GuiClass cls, const std::string& prop);
GuiValue gui_property_default(GuiClass cls, const std::string& prop);
// Stable numeric id for WASM property access (0 = unknown for this class).
int gui_property_id(GuiClass cls, const std::string& prop);
const char* gui_property_name_by_id(GuiClass cls, int prop_id);
// Global property id lookup (1-based index in the shared property table,
// valid for every class that has the property; 0 = unknown name). Used by the
// WASM ABI so a guest can resolve "Size" once without knowing the class.
int gui_property_id_any(const std::string& prop);

struct GuiLimits {
    size_t max_elements{2000};
    size_t max_depth{32};
    size_t max_text_bytes{4096};
    size_t max_total_text_bytes{65536};
    size_t max_image_assets{64};
    size_t max_screen_guis{32};
    size_t max_listeners_per_script{256};
    size_t max_image_dimension{2048};
    size_t max_document_bytes{2u * 1024u * 1024u};
    size_t mutations_per_script_per_tick{128};
    size_t events_per_script_per_tick{64};
    size_t max_tweens_per_script{16};
    size_t max_elements_per_script{2000};
};

struct GuiNode {
    uint32_t id{0};
    GuiClass cls{GuiClass::Frame};
    uint32_t parent{0};             // 0 = document root (root node itself has parent 0)
    std::vector<uint32_t> children; // insertion order
    std::map<std::string, GuiValue> props; // explicit values only; defaults via gui_property_default
    uint32_t owner_script{0};       // 0 = room/authoring data; script instance id otherwise
};

// One GUI tree. The root is a PlayerGui or StarterGui singleton; ScreenGuis
// and their descendants live below it. Ids start at 1 (root) and increase;
// 0 means "no node".
class GuiDocument {
public:
    GuiDocument();
    GuiLimits limits;

    // Creates the root singleton (PlayerGui or StarterGui) and clears any
    // existing tree. Returns false for other classes.
    bool reset(GuiClass root_cls, std::string* error = nullptr);
    uint32_t root() const { return root_; }
    GuiClass root_class() const;
    void clear(); // resets to an empty StarterGui root

    // Creates a node under parent. Enforces parent class rules, depth,
    // element/screen-gui caps and cycle safety. Returns 0 on failure and
    // fills error with an ERR_* message.
    uint32_t create(GuiClass cls, uint32_t parent, uint32_t owner_script = 0, std::string* error = nullptr);
    // Destroys a node and its whole subtree (never the root). Returns false
    // when id is unknown, the root, or the node has protected children.
    bool destroy(uint32_t id, std::string* error = nullptr);
    // Destroys every non-root node owned by script_instance (pre-order).
    size_t destroy_owned_by(uint32_t script_instance, std::string* error = nullptr);

    bool set_parent(uint32_t id, uint32_t new_parent, std::string* error = nullptr);
    bool has(uint32_t id) const { return nodes_.find(id) != nodes_.end(); }
    GuiNode* find(uint32_t id);
    const GuiNode* find(uint32_t id) const;
    size_t node_count() const { return nodes_.size(); }
    const std::unordered_map<uint32_t, GuiNode>& nodes() const { return nodes_; }
    uint32_t depth_of(uint32_t id) const;
    bool is_ancestor(uint32_t ancestor, uint32_t node) const;
    std::vector<uint32_t> preorder() const;
    std::vector<uint32_t> children_of(uint32_t id) const;

    // Property set/get. set_property validates class, kind, finiteness,
    // ranges, text/image safety and text limits; get_property returns the
    // class default when a property has not been explicitly set.
    bool set_property(uint32_t id, const std::string& name, const GuiValue& value, std::string* error = nullptr);
    GuiValue get_property(uint32_t id, const std::string& name) const;
    bool set_bool(uint32_t id, const std::string& name, bool v, std::string* error = nullptr);
    bool set_number(uint32_t id, const std::string& name, double v, std::string* error = nullptr);
    bool set_string(uint32_t id, const std::string& name, const std::string& v, std::string* error = nullptr);
    bool set_udim2(uint32_t id, const std::string& name, GuiUDim2 v, std::string* error = nullptr);
    bool set_vec2(uint32_t id, const std::string& name, GuiVec2 v, std::string* error = nullptr);
    bool set_color(uint32_t id, const std::string& name, GuiColor3 v, std::string* error = nullptr);
    bool get_bool(uint32_t id, const std::string& name, bool fallback = false) const;
    double get_number(uint32_t id, const std::string& name, double fallback = 0.0) const;
    std::string get_string(uint32_t id, const std::string& name, const std::string& fallback = {}) const;
    GuiUDim2 get_udim2(uint32_t id, const std::string& name) const;
    GuiVec2 get_vec2(uint32_t id, const std::string& name) const;
    GuiColor3 get_color(uint32_t id, const std::string& name) const;

    std::string to_json(std::string* error = nullptr) const;
    static bool from_json(const std::string& text, GuiDocument& out, std::string* error = nullptr);

    bool validate(std::string* error = nullptr) const;

private:
    std::unordered_map<uint32_t, GuiNode> nodes_;
    uint32_t root_{0};
    uint32_t next_id_{1};
    size_t text_bytes_total() const;
    bool node_allowed_parent(GuiClass cls, GuiClass parent_cls, bool parent_is_root) const;
    void collect_preorder(uint32_t id, std::vector<uint32_t>& out) const;
    void destroy_subtree(uint32_t id);
};

// ---- Room/StarterGui helpers --------------------------------------------

// Clones src_id (and its whole subtree) from src under dst_parent in dst.
// Property values are preserved; ids are reassigned by dst. owner_script
// overrides the source owner when non-zero. Returns the new root id or 0 on
// failure (error gets an ERR_* message and partial nodes are removed).
uint32_t gui_clone_subtree(const GuiDocument& src, uint32_t src_id, GuiDocument& dst,
                           uint32_t dst_parent, uint32_t owner_script = 0,
                           std::string* error = nullptr);

// Copies ScreenGuis (with descendants) from a StarterGui document into dst's
// root (normally a PlayerGui). Existing room clones (owner_script 0) are
// replaced first: all ScreenGuis when respawn is false, or only those with
// ResetOnSpawn=true when respawn is true (and only those are re-applied).
// Returns the number of ScreenGuis applied.
size_t gui_apply_starter_gui(const GuiDocument& starter, GuiDocument& dst,
                             bool respawn = false, std::string* error = nullptr);

// Room document "ui" section: {"version":1,"document":<GuiDocument JSON>}
// stored under the top-level "ui" key (document is the JSON text; an
// embedded object is also accepted on read). A missing section is valid and
// leaves present false. When present, out holds the parsed StarterGui
// document (root class must be StarterGui).
bool gui_room_ui_from_json(const std::string& room_json, GuiDocument& out,
                           bool& present, std::string* error = nullptr);

// Returns room_json with its "ui" section replaced by ui (or removed when
// ui == nullptr). Preserves all other top-level fields.
std::string gui_room_ui_embed(const std::string& room_json, const GuiDocument* ui);

// Relative image asset path rules (no URLs/drive letters/absolute paths,
// no ".." segments, ASCII whitelist). Empty path is valid (no image).
bool gui_validate_image_path(const std::string& path, std::string* error = nullptr);

// ---- Text helpers --------------------------------------------------------

// Strips control characters except '\n' and '\t', replaces invalid UTF-8
// sequences with '?' and truncates to max_bytes on a UTF-8 boundary.
std::string sanitize_gui_text(const std::string& text, size_t max_bytes = 4096, bool* truncated = nullptr);
std::vector<uint32_t> utf8_codepoints(const std::string& text);
// Truncates to at most max_graphemes code points, appending "..." when cut
// (the ellipsis fits inside max_graphemes). Approximate: combining marks are
// treated as separate code points.
std::string truncate_text_graphemes(const std::string& text, size_t max_graphemes, bool* was_truncated = nullptr);
// Deterministic headless text metric (no font needed): advance is
// 0.55 * fontSize per ASCII code point and 1.0 * fontSize otherwise; line
// height is 1.2 * fontSize * line_height. Used for layout/AutomaticSize and
// tests; the renderer uses the same metrics so layout and pixels agree.
GuiVec2 measure_text_size(const std::string& text, int font_size, bool wrapped, float wrap_width, float line_height = 1.0f);

// Rich text subset: <b>, <i>, <u>, <color=#rrggbb|name>, <br/>, </tag>.
// Unknown or malformed tags are kept as literal text and reported via error
// (strict=false) or rejected (strict=true).
struct RichTextRun {
    std::string text;
    bool bold{false};
    bool italic{false};
    bool underline{false};
    bool has_color{false};
    GuiColor3 color{};
};
struct RichTextResult {
    std::vector<RichTextRun> runs;
    bool valid{true};
    std::string error;
};
RichTextResult parse_rich_text(const std::string& text, bool strict = false);
bool parse_gui_color_name(const std::string& name, GuiColor3& out);
GuiColor3 parse_hex_color(const std::string& hex, bool* ok = nullptr);

// ---- Layout --------------------------------------------------------------

struct GuiVirtualViewport {
    float scale{1.0f};        // virtual px -> device px
    float offset_x{0.0f};     // letterbox offset (device px)
    float offset_y{0.0f};
    float virtual_w{kVirtualWidth};
    float virtual_h{kVirtualHeight};
};
GuiVirtualViewport compute_virtual_viewport(float viewport_w, float viewport_h, float ui_scale = 1.0f);
GuiVec2 screen_to_virtual(const GuiVirtualViewport& vp, float screen_x, float screen_y);
GuiVec2 virtual_to_screen(const GuiVirtualViewport& vp, float virt_x, float virt_y);

struct GuiRect { float x{0.0f}; float y{0.0f}; float w{0.0f}; float h{0.0f}; };
bool gui_rect_contains(const GuiRect& r, float x, float y);
GuiRect gui_rect_intersect(const GuiRect& a, const GuiRect& b);
bool gui_rect_empty(const GuiRect& r);

struct GuiLayoutEntry {
    uint32_t id{0};
    GuiClass cls{GuiClass::None};
    GuiRect rect{};
    float rotation{0.0f};      // clockwise degrees
    GuiVec2 pivot{0.0f, 0.0f}; // absolute virtual-pixel pivot (PivotOffset)
    bool visible{false};
    bool interactable{false};
    int mouse_filter{enums::MouseFilter_Stop};
    bool clips_descendants{false};
    GuiRect clip_rect{};       // effective clip applied to this node and its children
    bool clip_active{false};
    int display_order{0};
    int z_index{0};
    int order{0};              // pre-order index
    bool is_screen_gui{false};
    bool is_world_gui{false};
    bool is_root{false};
    GuiRect content_rect{};    // rect children are laid out in
    GuiValue text_value{};     // cached Text for text classes (empty otherwise)
    GuiValue image_value{};    // cached Image for image classes
    int auto_size{0};
};

struct GuiLayout {
    GuiVirtualViewport viewport;
    std::vector<GuiLayoutEntry> entries; // document pre-order, root first
    std::vector<uint32_t> draw_order;    // visible elements, back to front
    const GuiLayoutEntry* find(uint32_t id) const;
};

GuiLayout compute_layout(const GuiDocument& doc, float viewport_w, float viewport_h, float ui_scale = 1.0f);
// M6 world-space GUI layout: lays out the children of a BillboardGui or
// SurfaceGui into a virtual canvas of canvas_w x canvas_h pixels. The world
// container itself is the first entry (is_world_gui=true, rect 0,0,cw,ch) and
// the layout's viewport is {scale=1, offset=0, virtual_w=cw, virtual_h=ch}.
// Returns an empty layout when world_id is not a world GUI in doc.
GuiLayout compute_world_layout(const GuiDocument& doc, uint32_t world_id,
                               float canvas_w, float canvas_h);
// Resolves the canvas pixel dimensions of a world GUI container (clamped to
// at least 1x1 and at most 4096x4096):
//  - BillboardGui: Size = {size.x.scale*256 + size.x.offset, size.y.scale*128 +
//    size.y.offset} (default 256x128).
//  - SurfaceGui FixedSize: CanvasSize offsets + scale*1024 (default 400x300).
//  - SurfaceGui PixelsPerStud: face_w_studs * PixelsPerStud,
//    face_h_studs * PixelsPerStud (face extents come from the adornee part;
//    pass the stud dimensions to gui_world_canvas_size).
void gui_world_canvas_size(const GuiDocument& doc, uint32_t world_id,
                           float face_w_studs, float face_h_studs,
                           float& out_w, float& out_h);
// Rotation-aware point test in virtual coordinates (clip already folded into
// the caller's check). Rotation is clockwise about entry.pivot.
bool gui_point_in_entry(const GuiLayoutEntry& e, float x, float y);
bool gui_point_clipped(const GuiLayout& layout, const GuiLayoutEntry& e, float x, float y);

struct GuiHit {
    uint32_t id{0};
    bool found{false};
};
// Topmost visible element under the point (skip_ignore drops MouseFilter
// Ignore nodes). Points must be in virtual coordinates.
GuiHit gui_hit_test(const GuiLayout& layout, float virtual_x, float virtual_y, bool skip_ignore = true);

// ---- Runtime state, focus, scrolling and event queue ----------------------

struct GuiEvent {
    uint32_t node_id{0};
    std::string name;      // activated, mouse_entered, mouse_left, mouse_down,
                           // mouse_up, focus_gained, focus_lost, text_changed,
                           // text_submitted, scroll, canvas_position_changed,
                           // selection_changed, property_changed, destroying
    int64_t tick{0};
    int button{0};         // mouse_down/up button id
    float x{0.0f}, y{0.0f}; // virtual coordinates for pointer events
    float scroll_delta{0.0f};
    std::string text;      // text_changed / text_submitted
    std::string property;  // property_changed
};

// Per-client GUI runtime: layout cache, hover/focus/capture, TextBox text
// state, ScrollingFrame canvas positions, bounded event queue. Purely
// client-local and never serialised.
class GuiRuntime {
public:
    GuiRuntime();
    void set_document(GuiDocument doc);
    GuiDocument& document() { return doc_; }
    const GuiDocument& document() const { return doc_; }
    // Recomputes layout for the given viewport (call each frame or after edits).
    void set_viewport(float width, float height, float ui_scale = 1.0f);
    const GuiLayout& layout() const;
    bool layout_dirty() const { return layout_dirty_; }
    void mark_dirty() { layout_dirty_ = true; }
    void set_tick(int64_t tick) { tick_ = tick; }
    int64_t tick() const { return tick_; }

    void set_pointer(float virtual_x, float virtual_y); // hover updates + mouse_entered/left
    void pointer_down(int button, float virtual_x, float virtual_y);
    void pointer_up(int button, float virtual_x, float virtual_y);
    void pointer_wheel(float virtual_x, float virtual_y, float delta);
    void key_char(const std::string& utf8);   // focused TextBox: text_changed
    void key_backspace();
    void key_text(const std::string& utf8);   // focused TextBox: replace text (paste/type)
    void key_submit();                         // focused TextBox: text_submitted + release focus
    void key_escape();                         // release focus
    void focus_node(uint32_t id);              // TextBox focus (focus_gained/lost)
    // Tab focus navigation: moves focus to the next (or previous) visible,
    // editable TextBox in draw order. Returns true when a TextBox is focused
    // (including when focus stayed on the current one). TextBoxes with
    // TextEditable=false are skipped.
    bool focus_next_text_box(bool reverse = false);

    uint32_t hovered() const { return hovered_; }
    uint32_t pressed() const { return pressed_; }
    uint32_t focused() const { return focused_; }
    std::string text_box_text(uint32_t id) const;
    void set_text_box_text(uint32_t id, const std::string& text);
    bool is_focused(uint32_t id) const { return focused_ == id; }

    // ScrollingFrame canvas position (clamped to canvas/content bounds).
    GuiVec2 canvas_position(uint32_t id) const;
    void set_canvas_position(uint32_t id, GuiVec2 pos);

    // Events: bounded queue (oldest dropped when full), drained by the host.
    static constexpr size_t kMaxQueuedEvents = 4096;
    const std::vector<GuiEvent>& events() const { return events_; }
    void drain_events(std::vector<GuiEvent>& out);
    size_t dropped_events() const { return dropped_events_; }
    void clear_events() { events_.clear(); }

    GuiDocument& doc_mutable() { return doc_; }

private:
    void push_event(const GuiEvent& e);
    void set_focus_internal(uint32_t id);
    void refresh_layout_if_needed() const;
    std::string text_for(uint32_t id) const;
    void recompute_canvas_clamp(uint32_t id, GuiVec2& pos) const;

    GuiDocument doc_;
    mutable GuiLayout layout_;
    mutable bool layout_dirty_{true};
    float viewport_w_{1280.0f};
    float viewport_h_{720.0f};
    float ui_scale_{1.0f};
    int64_t tick_{0};
    uint32_t hovered_{0};
    uint32_t pressed_{0};
    uint32_t pressed_button_{0};
    uint32_t focused_{0};
    std::unordered_map<uint32_t, std::string> text_box_text_;
    std::unordered_map<uint32_t, GuiVec2> canvas_positions_;
    std::vector<GuiEvent> events_;
    size_t dropped_events_{0};
};

} // namespace crumblt::gui
