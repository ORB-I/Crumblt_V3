#include "crumblt/core/gui.hpp"
#include "crumblt/core/json.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <set>

namespace crumblt::gui {
namespace {

constexpr float kMaxAbsOffset = 1.0e6f;
constexpr float kMaxAbsScale = 1000.0f;
constexpr float kMaxAbsVector = 1.0e6f;

enum : uint32_t {
    A_All = 1u << 0,
    A_Screen = 1u << 1,
    A_Element = 1u << 2,
    A_Text = 1u << 3,
    A_Image = 1u << 4,
    A_TextBox = 1u << 5,
    A_Button = 1u << 6,
    A_Scrolling = 1u << 7,
    A_List = 1u << 8,
    A_Grid = 1u << 9,
    A_Padding = 1u << 10,
    A_Aspect = 1u << 11,
    A_SizeConstraint = 1u << 12,
    A_UIScale = 1u << 13,
    // M6 world-space GUI properties.
    A_World = 1u << 14,
    A_Billboard = 1u << 15,
    A_Surface = 1u << 16,
};

struct PropDef {
    std::string name;
    PropKind kind;
    uint32_t mask;
    GuiValue def;
};

GuiValue v_bool(bool b) { return GuiValue::make_bool(b); }
GuiValue v_num(double n) { return GuiValue::make_number(n); }
GuiValue v_str(const char* s) { return GuiValue::make_string(s); }
GuiValue v_udim(float scale, float offset) {
    GuiValue v;
    v.kind = PropKind::UDim;
    v.u = {scale, offset};
    return v;
}
GuiValue v_udim2(float xs, float xo, float ys, float yo) {
    GuiValue v;
    v.kind = PropKind::UDim2;
    v.u2 = {{xs, xo}, {ys, yo}};
    return v;
}
GuiValue v_vec2(float x, float y) {
    GuiValue v;
    v.kind = PropKind::Vector2;
    v.v2 = {x, y};
    return v;
}
GuiValue v_color(float r, float g, float b) {
    GuiValue v;
    v.kind = PropKind::Color3;
    v.color = {r, g, b};
    return v;
}

const std::vector<PropDef>& prop_table() {
    static const std::vector<PropDef> table = [] {
        using K = PropKind;
        std::vector<PropDef> t;
        auto add = [&](const char* name, K kind, uint32_t mask, GuiValue def) {
            t.push_back(PropDef{name, kind, mask, std::move(def)});
        };
        // Common / GuiObject.
        add("Name", K::String, A_All, v_str(""));
        add("Visible", K::Bool, A_Element, v_bool(true));
        add("Active", K::Bool, A_Element, v_bool(false));
        add("Interactable", K::Bool, A_Element, v_bool(true));
        add("Size", K::UDim2, A_Element | A_Billboard, v_udim2(0, 0, 0, 0));
        add("Position", K::UDim2, A_Element, v_udim2(0, 0, 0, 0));
        add("AnchorPoint", K::Vector2, A_Element, v_vec2(0, 0));
        add("PivotOffset", K::UDim2, A_Element, v_udim2(0, 0, 0, 0));
        add("Rotation", K::Number, A_Element, v_num(0));
        add("ZIndex", K::Number, A_Element, v_num(1));
        add("LayoutOrder", K::Number, A_Element, v_num(0));
        add("ClipsDescendants", K::Bool, A_Element | A_World, v_bool(false));
        add("BackgroundColor3", K::Color3, A_Element, v_color(0.64f, 0.64f, 0.64f));
        add("BackgroundTransparency", K::Number, A_Element, v_num(0));
        add("BorderColor3", K::Color3, A_Element, v_color(0, 0, 0));
        add("BorderSizePixel", K::Number, A_Element, v_num(1));
        add("CornerRadius", K::UDim, A_Element, v_udim(0, 0));
        add("Transparency", K::Number, A_Element, v_num(0));
        add("AutomaticSize", K::Number, A_Element, v_num(0));
        add("MouseFilter", K::Number, A_Element, v_num(0));
        add("Selectable", K::Bool, A_Element, v_bool(false));
        add("SelectionOrder", K::Number, A_Element, v_num(0));
        // Text.
        add("Text", K::String, A_Text, v_str(""));
        add("Font", K::String, A_Text, v_str("Default"));
        add("FontSize", K::Number, A_Text, v_num(14));
        add("TextColor3", K::Color3, A_Text, v_color(1, 1, 1));
        add("TextTransparency", K::Number, A_Text, v_num(0));
        add("TextXAlignment", K::Number, A_Text, v_num(2));
        add("TextYAlignment", K::Number, A_Text, v_num(1));
        add("TextWrapped", K::Bool, A_Text, v_bool(false));
        add("TextScaled", K::Bool, A_Text, v_bool(false));
        add("TextStrokeColor3", K::Color3, A_Text, v_color(0, 0, 0));
        add("TextStrokeTransparency", K::Number, A_Text, v_num(1));
        add("TextStrokeThickness", K::Number, A_Text, v_num(0));
        add("RichText", K::Bool, A_Text, v_bool(false));
        add("TextTruncate", K::Number, A_Text, v_num(0));
        add("MaxVisibleGraphemes", K::Number, A_Text, v_num(-1));
        add("LineHeight", K::Number, A_Text, v_num(1));
        // TextBox.
        add("PlaceholderText", K::String, A_TextBox, v_str(""));
        add("TextEditable", K::Bool, A_TextBox, v_bool(true));
        add("ClearTextOnFocus", K::Bool, A_TextBox, v_bool(false));
        add("MultiLine", K::Bool, A_TextBox, v_bool(false));
        // Image.
        add("Image", K::String, A_Image, v_str(""));
        add("ImageColor3", K::Color3, A_Image, v_color(1, 1, 1));
        add("ImageTransparency", K::Number, A_Image, v_num(0));
        add("ImageRectOffset", K::Vector2, A_Image, v_vec2(0, 0));
        add("ImageRectSize", K::Vector2, A_Image, v_vec2(0, 0));
        add("ScaleType", K::Number, A_Image, v_num(0));
        add("SliceCenter", K::String, A_Image, v_str("0,0,0,0"));
        add("SliceScale", K::Number, A_Image, v_num(1));
        add("ResampleMode", K::Number, A_Image, v_num(0));
        // Buttons / TextBox.
        add("AutoButtonColor", K::Bool, A_Button, v_bool(true));
        add("Modal", K::Bool, A_Button, v_bool(false));
        add("Selected", K::Bool, A_Button, v_bool(false));
        // ScreenGui.
        add("Enabled", K::Bool, A_Screen | A_World, v_bool(true));
        add("ResetOnSpawn", K::Bool, A_Screen | A_World, v_bool(true));
        add("DisplayOrder", K::Number, A_Screen | A_World, v_num(0));
        add("IgnoreGuiInset", K::Bool, A_Screen, v_bool(false));
        add("ZIndexBehavior", K::Number, A_Screen, v_num(0));
        add("SafeAreaCompatibility", K::Number, A_Screen, v_num(0));
        add("ScreenPadding", K::Vector2, A_Screen, v_vec2(0, 0));
        // ScrollingFrame.
        add("CanvasSize", K::UDim2, A_Scrolling | A_Surface, v_udim2(0, 0, 0, 0));
        add("AutomaticCanvasSize", K::Number, A_Scrolling, v_num(0));
        add("CanvasPosition", K::Vector2, A_Scrolling, v_vec2(0, 0));
        add("ScrollBarThickness", K::Number, A_Scrolling, v_num(12));
        add("ScrollingEnabled", K::Bool, A_Scrolling, v_bool(true));
        // Layout modifiers.
        add("FillDirection", K::Number, A_List | A_Grid, v_num(1));
        add("Padding", K::UDim, A_List, v_udim(0, 0));
        add("HorizontalAlignment", K::Number, A_List | A_Grid, v_num(0));
        add("VerticalAlignment", K::Number, A_List | A_Grid, v_num(0));
        add("SortOrder", K::Number, A_List | A_Grid, v_num(0));
        add("Wraps", K::Bool, A_List, v_bool(false));
        add("CellSize", K::UDim2, A_Grid, v_udim2(0, 100, 0, 100));
        add("CellPadding", K::UDim2, A_Grid, v_udim2(0, 5, 0, 5));
        add("MaxEntries", K::Number, A_Grid, v_num(0));
        add("PaddingLeft", K::UDim, A_Padding, v_udim(0, 0));
        add("PaddingRight", K::UDim, A_Padding, v_udim(0, 0));
        add("PaddingTop", K::UDim, A_Padding, v_udim(0, 0));
        add("PaddingBottom", K::UDim, A_Padding, v_udim(0, 0));
        add("AspectRatio", K::Number, A_Aspect, v_num(1));
        add("AspectType", K::Number, A_Aspect, v_num(0));
        add("DominantAxis", K::Number, A_Aspect, v_num(0));
        add("MaxSize", K::Vector2, A_SizeConstraint, v_vec2(1.0e5f, 1.0e5f));
        add("MinSize", K::Vector2, A_SizeConstraint, v_vec2(0, 0));
        add("Scale", K::Number, A_UIScale, v_num(1));
        // World-space GUI (M6): BillboardGui / SurfaceGui.
        add("Adornee", K::String, A_World, v_str(""));
        add("AdorneeBone", K::String, A_World, v_str(""));
        add("AlwaysOnTop", K::Bool, A_World, v_bool(false));
        add("MaxDistance", K::Number, A_World, v_num(1000));
        add("LightInfluence", K::Number, A_World, v_num(0));
        add("StudsOffset", K::Vector2, A_Billboard, v_vec2(0, 0));
        add("ExtentsOffsetWorldSpace", K::Vector2, A_Billboard, v_vec2(0, 0));
        add("Face", K::Number, A_Surface, v_num(0));
        add("SizingMode", K::Number, A_Surface, v_num(0));
        add("PixelsPerStud", K::Number, A_Surface, v_num(50));
        return t;
    }();
    return table;
}

uint32_t class_mask(GuiClass cls) {
    if (cls == GuiClass::PlayerGui || cls == GuiClass::StarterGui) return A_All;
    if (cls == GuiClass::ScreenGui) return A_All | A_Screen;
    if (cls == GuiClass::BillboardGui) return A_All | A_Screen | A_World | A_Billboard;
    if (cls == GuiClass::SurfaceGui) return A_All | A_Screen | A_World | A_Surface;
    if (gui_class_is_element(cls)) {
        uint32_t m = A_All | A_Element;
        if (gui_class_is_text(cls)) m |= A_Text;
        if (gui_class_is_image(cls)) m |= A_Image;
        if (cls == GuiClass::TextBox) m |= A_TextBox | A_Button;
        if (cls == GuiClass::TextButton || cls == GuiClass::ImageButton) m |= A_Button;
        if (cls == GuiClass::ScrollingFrame) m |= A_Scrolling;
        return m;
    }
    switch (cls) {
        case GuiClass::UIListLayout: return A_All | A_List;
        case GuiClass::UIGridLayout: return A_All | A_Grid;
        case GuiClass::UIPadding: return A_All | A_Padding;
        case GuiClass::UIAspectRatioConstraint: return A_All | A_Aspect;
        case GuiClass::UISizeConstraint: return A_All | A_SizeConstraint;
        case GuiClass::UIScale: return A_All | A_UIScale;
        default: return 0;
    }
}

const PropDef* find_prop(GuiClass cls, const std::string& name) {
    const uint32_t mask = class_mask(cls);
    for (const auto& def : prop_table()) {
        if (def.name == name) {
            return (def.mask & mask) ? &def : nullptr;
        }
    }
    return nullptr;
}

bool is_enum_2(const std::string& n) {
    return n == "TextXAlignment" || n == "TextYAlignment" || n == "HorizontalAlignment" ||
           n == "VerticalAlignment" || n == "SafeAreaCompatibility" || n == "TextTruncate" ||
           n == "MouseFilter" || n == "SortOrder";
}
bool is_enum_1(const std::string& n) {
    return n == "FillDirection" || n == "AspectType" || n == "DominantAxis" ||
           n == "ZIndexBehavior" || n == "ResampleMode";
}
bool is_enum_3(const std::string& n) {
    return n == "ScaleType" || n == "AutomaticSize" || n == "AutomaticCanvasSize";
}
bool is_enum_5(const std::string& n) { return n == "Face"; }
bool is_enum_6(const std::string& n) { return n == "SizingMode"; }

bool validate_image_path(const std::string& s, std::string& err) {
    if (s.empty()) return true;
    if (s.size() > 512) {
        err = "ERR_INVALID_IMAGE: path too long";
        return false;
    }
    if (s.find("://") != std::string::npos || s.find(':') != std::string::npos) {
        err = "ERR_INVALID_IMAGE: URLs and drive-letter paths are not allowed";
        return false;
    }
    if (s.front() == '/' || s.front() == '\\') {
        err = "ERR_INVALID_IMAGE: absolute paths are not allowed";
        return false;
    }
    if (s.find("..") != std::string::npos) {
        err = "ERR_INVALID_IMAGE: parent directory segments are not allowed";
        return false;
    }
    for (unsigned char c : s) {
        if (c < 0x20 || c == 0x7f) {
            err = "ERR_INVALID_IMAGE: control characters are not allowed";
            return false;
        }
        if (c == '\\' || c == '?' || c == '#' || c == '%') {
            err = "ERR_INVALID_IMAGE: unsupported character in asset path";
            return false;
        }
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '_' || c == '-' || c == '.' || c == '/';
        if (!ok) {
            err = "ERR_INVALID_IMAGE: unsupported character in asset path";
            return false;
        }
    }
    if (s.find("//") != std::string::npos) {
        err = "ERR_INVALID_IMAGE: empty path segment";
        return false;
    }
    return true;
}

bool validate_slice_center(const std::string& s, std::string& err) {
    if (s.empty()) {
        err = "ERR_INVALID_VALUE: SliceCenter must be four comma-separated numbers";
        return false;
    }
    int count = 0;
    const char* p = s.c_str();
    while (*p) {
        char* end = nullptr;
        const double v = std::strtod(p, &end);
        if (end == p || !std::isfinite(v)) {
            err = "ERR_INVALID_VALUE: SliceCenter must be four comma-separated numbers";
            return false;
        }
        ++count;
        p = end;
        if (*p == ',') {
            ++p;
        } else if (*p != '\0') {
            err = "ERR_INVALID_VALUE: SliceCenter must be four comma-separated numbers";
            return false;
        }
    }
    if (count != 4) {
        err = "ERR_INVALID_VALUE: SliceCenter must be four comma-separated numbers";
        return false;
    }
    return true;
}

bool normalize_finite_float(const std::string& name, float& f, float lo, float hi, std::string& err) {
    if (!std::isfinite(f)) {
        err = "ERR_NON_FINITE: " + name;
        return false;
    }
    f = std::clamp(f, lo, hi);
    return true;
}

bool normalize_property_value(GuiClass cls, const PropDef& def, GuiValue& v, const GuiLimits& limits,
                              std::string* error) {
    (void)cls;
    std::string err;
    if (v.kind != def.kind) {
        err = "ERR_TYPE: " + def.name + " expects " + prop_kind_name(def.kind);
    } else {
        switch (def.kind) {
            case PropKind::Bool:
                break;
            case PropKind::Number: {
                if (!std::isfinite(v.n)) {
                    err = "ERR_NON_FINITE: " + def.name;
                    break;
                }
                const std::string& n = def.name;
                if (n == "FontSize") {
                    if (v.n <= 0) {
                        err = "ERR_RANGE: FontSize must be positive";
                        break;
                    }
                    v.n = std::clamp(std::floor(v.n), 1.0, 256.0);
                } else if (n == "TextTransparency" || n == "BackgroundTransparency" ||
                           n == "ImageTransparency" || n == "TextStrokeTransparency" ||
                           n == "Transparency") {
                    v.n = std::clamp(v.n, 0.0, 1.0);
                } else if (n == "BorderSizePixel" || n == "TextStrokeThickness" || n == "ScrollBarThickness") {
                    v.n = std::clamp(v.n, 0.0, 100.0);
                } else if (n == "LineHeight") {
                    v.n = std::clamp(v.n, 0.1, 10.0);
                } else if (n == "SliceScale") {
                    v.n = std::clamp(v.n, 0.0, 100.0);
                } else if (n == "Scale") {
                    if (v.n <= 0) {
                        err = "ERR_RANGE: Scale must be positive";
                        break;
                    }
                    v.n = std::clamp(v.n, 0.01, 100.0);
                } else if (n == "AspectRatio") {
                    if (v.n <= 0) {
                        err = "ERR_RANGE: AspectRatio must be positive";
                        break;
                    }
                    v.n = std::clamp(v.n, 0.01, 1000.0);
                } else if (n == "MaxVisibleGraphemes") {
                    v.n = std::clamp(std::floor(v.n), -1.0, 100000.0);
                } else if (n == "MaxEntries") {
                    v.n = std::clamp(std::floor(v.n), 0.0, 100000.0);
                } else if (n == "MaxDistance") {
                    if (v.n < 0) {
                        err = "ERR_RANGE: MaxDistance must be non-negative";
                        break;
                    }
                    v.n = std::clamp(v.n, 0.0, 1.0e6);
                } else if (n == "LightInfluence") {
                    v.n = std::clamp(v.n, 0.0, 1.0);
                } else if (n == "PixelsPerStud") {
                    if (v.n <= 0) {
                        err = "ERR_RANGE: PixelsPerStud must be positive";
                        break;
                    }
                    v.n = std::clamp(v.n, 1.0, 256.0);
                } else if (is_enum_5(n)) {
                    const double r = std::round(v.n);
                    if (r < 0 || r > 5) {
                        err = "ERR_RANGE: Face enum out of range";
                        break;
                    }
                    v.n = r;
                } else if (is_enum_6(n)) {
                    const double r = std::round(v.n);
                    if (r < 0 || r > 1) {
                        err = "ERR_RANGE: SizingMode enum out of range";
                        break;
                    }
                    v.n = r;
                } else if (is_enum_1(n)) {
                    const double r = std::round(v.n);
                    if (r < 0 || r > 1) {
                        err = "ERR_RANGE: " + n + " enum out of range";
                        break;
                    }
                    v.n = r;
                } else if (is_enum_2(n)) {
                    const double r = std::round(v.n);
                    const double hi = (n == "SortOrder" || n == "MouseFilter" || n == "SafeAreaCompatibility" ||
                                       n == "TextTruncate")
                                          ? 2.0
                                          : 2.0;
                    if (r < 0 || r > hi) {
                        err = "ERR_RANGE: " + n + " enum out of range";
                        break;
                    }
                    v.n = r;
                } else if (is_enum_3(n)) {
                    const double r = std::round(v.n);
                    if (r < 0 || r > 3) {
                        err = "ERR_RANGE: " + n + " enum out of range";
                        break;
                    }
                    v.n = r;
                } else if (n == "ZIndex" || n == "LayoutOrder" || n == "DisplayOrder" || n == "SelectionOrder") {
                    v.n = std::clamp(std::round(v.n), -1000000.0, 1000000.0);
                } else {
                    v.n = std::clamp(v.n, -1.0e6, 1.0e6);
                }
                break;
            }
            case PropKind::String: {
                const std::string& n = def.name;
                if (n == "Text" || n == "PlaceholderText") {
                    v.s = sanitize_gui_text(v.s, limits.max_text_bytes);
                } else if (n == "Name") {
                    v.s = sanitize_gui_text(v.s, 256);
                } else if (n == "Image") {
                    std::string e;
                    if (!validate_image_path(v.s, e)) err = e;
                } else if (n == "SliceCenter") {
                    std::string e;
                    const std::string sanitized = sanitize_gui_text(v.s, 64);
                    if (!validate_slice_center(sanitized, e)) {
                        err = e;
                    } else {
                        v.s = sanitized;
                    }
                } else if (n == "Font") {
                    v.s = sanitize_gui_text(v.s, 64);
                } else if (n == "Adornee") {
                    v.s = sanitize_gui_text(v.s, 256);
                } else if (n == "AdorneeBone") {
                    v.s = sanitize_gui_text(v.s, 128);
                } else {
                    v.s = sanitize_gui_text(v.s, 1024);
                }
                break;
            }
            case PropKind::UDim: {
                if (!normalize_finite_float(def.name, v.u.scale, -kMaxAbsScale, kMaxAbsScale, err)) break;
                normalize_finite_float(def.name, v.u.offset, -kMaxAbsOffset, kMaxAbsOffset, err);
                break;
            }
            case PropKind::UDim2: {
                if (!normalize_finite_float(def.name, v.u2.x.scale, -kMaxAbsScale, kMaxAbsScale, err)) break;
                if (!normalize_finite_float(def.name, v.u2.x.offset, -kMaxAbsOffset, kMaxAbsOffset, err)) break;
                if (!normalize_finite_float(def.name, v.u2.y.scale, -kMaxAbsScale, kMaxAbsScale, err)) break;
                normalize_finite_float(def.name, v.u2.y.offset, -kMaxAbsOffset, kMaxAbsOffset, err);
                break;
            }
            case PropKind::Vector2: {
                if (!normalize_finite_float(def.name, v.v2.x, -kMaxAbsVector, kMaxAbsVector, err)) break;
                normalize_finite_float(def.name, v.v2.y, -kMaxAbsVector, kMaxAbsVector, err);
                break;
            }
            case PropKind::Color3: {
                if (!std::isfinite(v.color.r) || !std::isfinite(v.color.g) || !std::isfinite(v.color.b)) {
                    err = "ERR_NON_FINITE: " + def.name;
                    break;
                }
                v.color.r = std::clamp(v.color.r, 0.0f, 1.0f);
                v.color.g = std::clamp(v.color.g, 0.0f, 1.0f);
                v.color.b = std::clamp(v.color.b, 0.0f, 1.0f);
                break;
            }
            default:
                err = "ERR_TYPE: " + def.name + " has no value kind";
                break;
        }
    }
    if (!err.empty()) {
        if (error) *error = err;
        return false;
    }
    return true;
}

} // namespace

bool gui_validate_image_path(const std::string& path, std::string* error) {
    std::string err;
    if (!validate_image_path(path, err)) {
        if (error) *error = err;
        return false;
    }
    return true;
}

// ---- Class helpers --------------------------------------------------------

const char* gui_class_name(GuiClass cls) {
    switch (cls) {
        case GuiClass::None: return "None";
        case GuiClass::PlayerGui: return "PlayerGui";
        case GuiClass::StarterGui: return "StarterGui";
        case GuiClass::ScreenGui: return "ScreenGui";
        case GuiClass::Frame: return "Frame";
        case GuiClass::ScrollingFrame: return "ScrollingFrame";
        case GuiClass::CanvasGroup: return "CanvasGroup";
        case GuiClass::ViewportFrame: return "ViewportFrame";
        case GuiClass::TextLabel: return "TextLabel";
        case GuiClass::TextButton: return "TextButton";
        case GuiClass::TextBox: return "TextBox";
        case GuiClass::ImageLabel: return "ImageLabel";
        case GuiClass::ImageButton: return "ImageButton";
        case GuiClass::UIListLayout: return "UIListLayout";
        case GuiClass::UIGridLayout: return "UIGridLayout";
        case GuiClass::UIPadding: return "UIPadding";
        case GuiClass::UIAspectRatioConstraint: return "UIAspectRatioConstraint";
        case GuiClass::UISizeConstraint: return "UISizeConstraint";
        case GuiClass::UIScale: return "UIScale";
        case GuiClass::BillboardGui: return "BillboardGui";
        case GuiClass::SurfaceGui: return "SurfaceGui";
        default: return "None";
    }
}

GuiClass gui_class_from_name(const std::string& name) {
    for (int i = 0; i < static_cast<int>(GuiClass::Count); ++i) {
        const auto cls = static_cast<GuiClass>(i);
        if (name == gui_class_name(cls)) return cls;
    }
    return GuiClass::None;
}

bool gui_class_is_element(GuiClass cls) {
    return cls >= GuiClass::Frame && cls <= GuiClass::ImageButton;
}
bool gui_class_is_layout(GuiClass cls) {
    return cls >= GuiClass::UIListLayout && cls <= GuiClass::UIScale;
}
bool gui_class_is_text(GuiClass cls) {
    return cls == GuiClass::TextLabel || cls == GuiClass::TextButton || cls == GuiClass::TextBox;
}
bool gui_class_is_image(GuiClass cls) {
    return cls == GuiClass::ImageLabel || cls == GuiClass::ImageButton;
}
bool gui_class_is_button(GuiClass cls) {
    return cls == GuiClass::TextButton || cls == GuiClass::ImageButton;
}
bool gui_class_is_scrolling(GuiClass cls) { return cls == GuiClass::ScrollingFrame; }
bool gui_class_is_container(GuiClass cls) {
    return cls == GuiClass::PlayerGui || cls == GuiClass::StarterGui || cls == GuiClass::ScreenGui ||
           gui_class_is_world(cls) || gui_class_is_element(cls);
}
bool gui_class_is_world(GuiClass cls) {
    return cls == GuiClass::BillboardGui || cls == GuiClass::SurfaceGui;
}

// ---- Values & property schema ---------------------------------------------

const char* prop_kind_name(PropKind kind) {
    switch (kind) {
        case PropKind::Bool: return "bool";
        case PropKind::Number: return "number";
        case PropKind::String: return "string";
        case PropKind::UDim: return "udim";
        case PropKind::UDim2: return "udim2";
        case PropKind::Vector2: return "vector2";
        case PropKind::Color3: return "color3";
        default: return "none";
    }
}

bool GuiValue::operator==(const GuiValue& o) const {
    if (kind != o.kind) return false;
    switch (kind) {
        case PropKind::None: return true;
        case PropKind::Bool: return b == o.b;
        case PropKind::Number: return n == o.n;
        case PropKind::String: return s == o.s;
        case PropKind::UDim: return u.scale == o.u.scale && u.offset == o.u.offset;
        case PropKind::UDim2:
            return u2.x.scale == o.u2.x.scale && u2.x.offset == o.u2.x.offset &&
                   u2.y.scale == o.u2.y.scale && u2.y.offset == o.u2.y.offset;
        case PropKind::Vector2: return v2.x == o.v2.x && v2.y == o.v2.y;
        case PropKind::Color3: return color.r == o.color.r && color.g == o.color.g && color.b == o.color.b;
        default: return false;
    }
}

std::optional<PropKind> gui_property_kind(GuiClass cls, const std::string& prop) {
    const PropDef* def = find_prop(cls, prop);
    if (!def) return std::nullopt;
    return def->kind;
}

GuiValue gui_property_default(GuiClass cls, const std::string& prop) {
    const PropDef* def = find_prop(cls, prop);
    if (!def) return GuiValue{};
    // Class-specific defaults (M6 world GUI canvases).
    if (cls == GuiClass::BillboardGui && prop == "Size") return v_udim2(0, 256, 0, 128);
    if (cls == GuiClass::SurfaceGui && prop == "CanvasSize") return v_udim2(0, 400, 0, 300);
    return def->def;
}

int gui_property_id(GuiClass cls, const std::string& prop) {
    if (!find_prop(cls, prop)) return 0;
    const auto& table = prop_table();
    for (size_t i = 0; i < table.size(); ++i) {
        if (table[i].name == prop) return static_cast<int>(i) + 1;
    }
    return 0;
}

int gui_property_id_any(const std::string& prop) {
    const auto& table = prop_table();
    for (size_t i = 0; i < table.size(); ++i) {
        if (table[i].name == prop) return static_cast<int>(i) + 1;
    }
    return 0;
}

const char* gui_property_name_by_id(GuiClass cls, int prop_id) {
    if (prop_id <= 0) return nullptr;
    const auto& table = prop_table();
    const size_t idx = static_cast<size_t>(prop_id - 1);
    if (idx >= table.size()) return nullptr;
    if (!(table[idx].mask & class_mask(cls))) return nullptr;
    return table[idx].name.c_str();
}

// ---- Text helpers --------------------------------------------------------

namespace {

size_t decode_utf8(const std::string& s, size_t i, uint32_t& cp) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
        cp = c;
        return 1;
    }
    int need = 0;
    uint32_t val = 0;
    uint32_t min_cp = 0;
    if ((c & 0xE0) == 0xC0) {
        need = 1;
        val = c & 0x1F;
        min_cp = 0x80;
    } else if ((c & 0xF0) == 0xE0) {
        need = 2;
        val = c & 0x0F;
        min_cp = 0x800;
    } else if ((c & 0xF8) == 0xF0) {
        need = 3;
        val = c & 0x07;
        min_cp = 0x10000;
    } else {
        cp = 0xFFFD;
        return 1;
    }
    if (i + static_cast<size_t>(need) >= s.size()) {
        cp = 0xFFFD;
        return 1;
    }
    for (int k = 1; k <= need; ++k) {
        const unsigned char b = static_cast<unsigned char>(s[i + k]);
        if ((b & 0xC0) != 0x80) {
            cp = 0xFFFD;
            return 1;
        }
        val = (val << 6) | (b & 0x3F);
    }
    if (val < min_cp || val > 0x10FFFF || (val >= 0xD800 && val <= 0xDFFF)) {
        cp = 0xFFFD;
        return 1;
    }
    cp = val;
    return static_cast<size_t>(need) + 1;
}

void append_utf8_cp(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

} // namespace

std::string sanitize_gui_text(const std::string& text, size_t max_bytes, bool* truncated) {
    if (truncated) *truncated = false;
    std::string out;
    out.reserve(std::min<size_t>(text.size(), max_bytes));
    size_t i = 0;
    while (i < text.size()) {
        uint32_t cp = 0;
        const size_t used = decode_utf8(text, i, cp);
        i += used;
        if (used == 1 && cp == 0xFFFD) {
            // Invalid byte replaced with '?' (decoding a real U+FFFD uses 3 bytes).
            cp = '?';
        }
        if (cp < 0x20) {
            if (cp != '\n' && cp != '\t') continue;
        } else if (cp == 0x7F || (cp >= 0x80 && cp <= 0x9F)) {
            continue;
        }
        char buf[4];
        std::string tmp;
        append_utf8_cp(tmp, cp);
        const size_t len = tmp.size();
        if (out.size() + len > max_bytes) {
            if (truncated) *truncated = true;
            break;
        }
        (void)buf;
        out.append(tmp);
    }
    return out;
}

std::vector<uint32_t> utf8_codepoints(const std::string& text) {
    std::vector<uint32_t> out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        uint32_t cp = 0;
        i += decode_utf8(text, i, cp);
        out.push_back(cp);
    }
    return out;
}

std::string truncate_text_graphemes(const std::string& text, size_t max_graphemes, bool* was_truncated) {
    if (was_truncated) *was_truncated = false;
    std::vector<size_t> starts;
    starts.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        starts.push_back(i);
        uint32_t cp = 0;
        i += decode_utf8(text, i, cp);
    }
    if (starts.size() <= max_graphemes) return text;
    if (was_truncated) *was_truncated = true;
    if (max_graphemes == 0) return {};
    size_t keep = max_graphemes;
    bool ellipsis = false;
    if (max_graphemes >= 3) {
        keep = max_graphemes - 3;
        ellipsis = true;
    }
    const size_t cut = (keep >= starts.size()) ? text.size() : starts[keep];
    std::string out = text.substr(0, cut);
    if (ellipsis) out += "...";
    return out;
}

GuiVec2 measure_text_size(const std::string& text, int font_size, bool wrapped, float wrap_width,
                          float line_height) {
    int fs = std::clamp(font_size, 1, 512);
    if (!(line_height > 0.0f) || !std::isfinite(line_height)) line_height = 1.0f;
    line_height = std::clamp(line_height, 0.1f, 10.0f);
    const float em = static_cast<float>(fs);
    const float line_h = 1.2f * em * line_height;
    auto cp_advance = [em](uint32_t cp) -> float { return cp < 0x80 ? 0.55f * em : 1.0f * em; };
    std::vector<std::vector<uint32_t>> paragraphs(1);
    for (uint32_t cp : utf8_codepoints(text)) {
        if (cp == '\n') {
            paragraphs.emplace_back();
        } else {
            paragraphs.back().push_back(cp);
        }
    }
    float max_w = 0.0f;
    size_t lines = 0;
    const bool do_wrap = wrapped && std::isfinite(wrap_width) && wrap_width > 0.0f;
    for (const auto& para : paragraphs) {
        if (!do_wrap) {
            float w = 0.0f;
            for (uint32_t cp : para) w += cp_advance(cp);
            max_w = std::max(max_w, w);
            lines += 1;
            continue;
        }
        float para_max = 0.0f;
        float line_w = 0.0f;
        size_t para_lines = 1;
        auto push_char = [&](uint32_t cp) {
            const float cw = cp_advance(cp);
            if (line_w > 0.0f && line_w + cw > wrap_width) {
                para_max = std::max(para_max, line_w);
                line_w = 0.0f;
                ++para_lines;
            }
            line_w += cw;
        };
        // Tokenise on ASCII spaces so wraps prefer word boundaries.
        size_t idx = 0;
        const float space_w = cp_advance(' ');
        while (idx < para.size()) {
            if (para[idx] == ' ') {
                if (line_w + space_w > wrap_width && line_w > 0.0f) {
                    para_max = std::max(para_max, line_w);
                    line_w = 0.0f;
                    ++para_lines;
                } else {
                    line_w += space_w;
                }
                ++idx;
                continue;
            }
            size_t end = idx;
            float word_w = 0.0f;
            while (end < para.size() && para[end] != ' ') {
                word_w += cp_advance(para[end]);
                ++end;
            }
            if (line_w > 0.0f && line_w + word_w > wrap_width) {
                para_max = std::max(para_max, line_w);
                line_w = 0.0f;
                ++para_lines;
            }
            if (word_w <= wrap_width) {
                line_w += word_w;
            } else {
                for (size_t k = idx; k < end; ++k) push_char(para[k]);
            }
            idx = end;
        }
        para_max = std::max(para_max, line_w);
        max_w = std::max(max_w, std::min(para_max, wrap_width));
        lines += para_lines;
    }
    if (lines == 0) lines = 1;
    return GuiVec2{max_w, static_cast<float>(lines) * line_h};
}

bool parse_gui_color_name(const std::string& name, GuiColor3& out) {
    std::string lc;
    lc.reserve(name.size());
    for (char c : name) {
        if (c >= 'A' && c <= 'Z') {
            lc.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            lc.push_back(c);
        }
    }
    struct Named {
        const char* name;
        float r, g, b;
    };
    static const Named kNames[] = {
        {"white", 1, 1, 1},       {"black", 0, 0, 0},       {"red", 1, 0, 0},
        {"green", 0, 0.5f, 0},    {"lime", 0, 1, 0},        {"blue", 0, 0, 1},
        {"yellow", 1, 1, 0},      {"cyan", 0, 1, 1},        {"aqua", 0, 1, 1},
        {"magenta", 1, 0, 1},     {"fuchsia", 1, 0, 1},     {"gray", 0.5f, 0.5f, 0.5f},
        {"grey", 0.5f, 0.5f, 0.5f}, {"silver", 0.75f, 0.75f, 0.75f}, {"maroon", 0.5f, 0, 0},
        {"olive", 0.5f, 0.5f, 0}, {"navy", 0, 0, 0.5f},     {"teal", 0, 0.5f, 0.5f},
        {"purple", 0.5f, 0, 0.5f}, {"orange", 1, 0.5f, 0},   {"pink", 1, 0.75f, 0.8f},
        {"brown", 0.6f, 0.3f, 0}, {"gold", 1, 0.84f, 0},     {"transparent", 0, 0, 0},
    };
    for (const auto& n : kNames) {
        if (lc == n.name) {
            out = GuiColor3{n.r, n.g, n.b};
            return true;
        }
    }
    return false;
}

GuiColor3 parse_hex_color(const std::string& hex, bool* ok) {
    if (ok) *ok = false;
    std::string s = hex;
    if (!s.empty() && s[0] == '#') s.erase(0, 1);
    auto hv = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return -1;
    };
    if (s.size() == 3) {
        const int r = hv(s[0]), g = hv(s[1]), b = hv(s[2]);
        if (r < 0 || g < 0 || b < 0) return GuiColor3{0, 0, 0};
        if (ok) *ok = true;
        return GuiColor3{static_cast<float>(r * 17) / 255.0f, static_cast<float>(g * 17) / 255.0f,
                         static_cast<float>(b * 17) / 255.0f};
    }
    if (s.size() == 6 || s.size() == 8) {
        int d[6];
        for (int k = 0; k < 6; ++k) {
            d[k] = hv(s[static_cast<size_t>(k)]);
            if (d[k] < 0) return GuiColor3{0, 0, 0};
        }
        if (ok) *ok = true;
        return GuiColor3{static_cast<float>(d[0] * 16 + d[1]) / 255.0f,
                         static_cast<float>(d[2] * 16 + d[3]) / 255.0f,
                         static_cast<float>(d[4] * 16 + d[5]) / 255.0f};
    }
    return GuiColor3{0, 0, 0};
}

RichTextResult parse_rich_text(const std::string& text, bool strict) {
    RichTextResult res;
    bool bold = false, italic = false, underline = false, has_color = false, font_open = false;
    GuiColor3 color{};
    auto same_style = [&](const RichTextRun& r) {
        if (r.bold != bold || r.italic != italic || r.underline != underline || r.has_color != has_color)
            return false;
        if (has_color && (r.color.r != color.r || r.color.g != color.g || r.color.b != color.b)) return false;
        return true;
    };
    auto append_text = [&](const std::string& segment) {
        if (segment.empty()) return;
        if (!res.runs.empty() && same_style(res.runs.back())) {
            res.runs.back().text += segment;
            return;
        }
        RichTextRun run;
        run.text = segment;
        run.bold = bold;
        run.italic = italic;
        run.underline = underline;
        run.has_color = has_color;
        run.color = color;
        res.runs.push_back(std::move(run));
    };
    auto lower_trim = [](const std::string& in) {
        size_t a = 0, b = in.size();
        while (a < b && (in[a] == ' ' || in[a] == '\t')) ++a;
        while (b > a && (in[b - 1] == ' ' || in[b - 1] == '\t')) --b;
        std::string out;
        for (size_t i = a; i < b; ++i) {
            char c = in[i];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            out.push_back(c);
        }
        return out;
    };
    bool rejected = false;
    auto malformed = [&](const std::string& raw) {
        if (res.error.empty()) res.error = "malformed rich text tag: <" + raw + ">";
        if (strict) {
            res.valid = false;
            res.runs.clear();
            rejected = true;
        } else {
            append_text("<" + raw + ">");
        }
    };
    size_t i = 0;
    while (i < text.size() && !rejected) {
        const size_t lt = text.find('<', i);
        if (lt == std::string::npos) {
            append_text(text.substr(i));
            break;
        }
        if (lt > i) append_text(text.substr(i, lt - i));
        if (lt + 1 < text.size() &&
            (text[lt + 1] == ' ' || text[lt + 1] == '\t' || text[lt + 1] == '\n' || text[lt + 1] == '\r')) {
            // Not a tag: a tag name never starts with whitespace.
            append_text("<");
            i = lt + 1;
            continue;
        }
        const size_t gt = text.find('>', lt + 1);
        if (gt == std::string::npos) {
            append_text(text.substr(lt));
            break;
        }
        const std::string inner = text.substr(lt + 1, gt - lt - 1);
        i = gt + 1;
        if (inner.empty()) {
            malformed(inner);
            continue;
        }
        const std::string lc = lower_trim(inner);
        if (!lc.empty() && lc[0] == '/') {
            const std::string name = lower_trim(lc.substr(1));
            if (name == "b") {
                if (!bold) malformed(inner); else bold = false;
            } else if (name == "i") {
                if (!italic) malformed(inner); else italic = false;
            } else if (name == "u") {
                if (!underline) malformed(inner); else underline = false;
            } else if (name == "color") {
                if (!has_color) malformed(inner); else has_color = false;
            } else if (name == "font") {
                if (!font_open) malformed(inner); else font_open = false;
            } else {
                malformed(inner);
            }
            continue;
        }
        if (lc == "br" || lc == "br/" || lc == "br /") {
            append_text("\n");
            continue;
        }
        if (lc == "b") { bold = true; continue; }
        if (lc == "i") { italic = true; continue; }
        if (lc == "u") { underline = true; continue; }
        if (lc.rfind("color", 0) == 0 && lc.size() > 5 && lc[5] == '=') {
            std::string attr = lc.substr(6);
            GuiColor3 c{};
            bool okc = false;
            if (!attr.empty() && attr[0] == '#') {
                c = parse_hex_color(attr, &okc);
            } else if (!attr.empty()) {
                okc = parse_gui_color_name(attr, c);
            }
            if (!okc) {
                malformed(inner);
            } else {
                color = c;
                has_color = true;
            }
            continue;
        }
        if (lc.rfind("font=", 0) == 0 && lc.size() > 5) {
            font_open = true;
            continue;
        }
        malformed(inner);
    }
    if (!rejected && (bold || italic || underline || has_color || font_open)) {
        if (res.error.empty()) res.error = "unclosed rich text tag";
        if (strict) {
            res.valid = false;
            res.runs.clear();
        }
    }
    return res;
}

// ---- GuiDocument ----------------------------------------------------------

namespace {

size_t subtree_height(const GuiDocument& doc, uint32_t id) {
    const GuiNode* n = doc.find(id);
    if (!n) return 0;
    size_t h = 0;
    for (uint32_t c : n->children) h = std::max(h, 1 + subtree_height(doc, c));
    return h;
}

bool count_owner_nodes(const GuiDocument& doc, uint32_t owner_script, size_t& count) {
    count = 0;
    if (owner_script == 0) return true;
    for (const auto& [id, node] : doc.nodes()) {
        if (id == doc.root()) continue;
        if (node.owner_script == owner_script) ++count;
    }
    return true;
}

} // namespace

GuiDocument::GuiDocument() {
    reset(GuiClass::StarterGui);
}

bool GuiDocument::reset(GuiClass root_cls, std::string* error) {
    if (root_cls != GuiClass::PlayerGui && root_cls != GuiClass::StarterGui) {
        if (error) *error = "ERR_INVALID_CLASS: root must be PlayerGui or StarterGui";
        return false;
    }
    nodes_.clear();
    root_ = 1;
    next_id_ = 2;
    GuiNode n;
    n.id = root_;
    n.cls = root_cls;
    n.parent = 0;
    nodes_[root_] = std::move(n);
    return true;
}

void GuiDocument::clear() {
    const GuiLimits saved = limits;
    reset(GuiClass::StarterGui);
    limits = saved;
}

GuiClass GuiDocument::root_class() const {
    const GuiNode* n = find(root_);
    return n ? n->cls : GuiClass::None;
}

GuiNode* GuiDocument::find(uint32_t id) {
    auto it = nodes_.find(id);
    return it == nodes_.end() ? nullptr : &it->second;
}

const GuiNode* GuiDocument::find(uint32_t id) const {
    auto it = nodes_.find(id);
    return it == nodes_.end() ? nullptr : &it->second;
}

uint32_t GuiDocument::depth_of(uint32_t id) const {
    uint32_t depth = 0;
    const GuiNode* n = find(id);
    if (!n) return 0;
    while (n->parent != 0) {
        ++depth;
        n = find(n->parent);
        if (!n || depth > nodes_.size() + 1) break;
    }
    return depth;
}

bool GuiDocument::is_ancestor(uint32_t ancestor, uint32_t node) const {
    const GuiNode* n = find(node);
    if (!n || ancestor == 0) return false;
    uint32_t cur = n->parent;
    size_t guard = 0;
    while (cur != 0 && guard++ <= nodes_.size()) {
        if (cur == ancestor) return true;
        const GuiNode* p = find(cur);
        if (!p) return false;
        cur = p->parent;
    }
    return false;
}

void GuiDocument::collect_preorder(uint32_t id, std::vector<uint32_t>& out) const {
    const GuiNode* n = find(id);
    if (!n) return;
    out.push_back(id);
    for (uint32_t c : n->children) collect_preorder(c, out);
}

std::vector<uint32_t> GuiDocument::preorder() const {
    std::vector<uint32_t> out;
    collect_preorder(root_, out);
    return out;
}

std::vector<uint32_t> GuiDocument::children_of(uint32_t id) const {
    const GuiNode* n = find(id);
    return n ? n->children : std::vector<uint32_t>{};
}

bool GuiDocument::node_allowed_parent(GuiClass cls, GuiClass parent_cls, bool parent_is_root) const {
    if (cls == GuiClass::None || cls == GuiClass::PlayerGui || cls == GuiClass::StarterGui ||
        cls == GuiClass::Count || static_cast<int>(cls) > static_cast<int>(GuiClass::Count)) {
        return false;
    }
    if (cls == GuiClass::ScreenGui || gui_class_is_world(cls)) {
        return parent_is_root && (parent_cls == GuiClass::PlayerGui || parent_cls == GuiClass::StarterGui);
    }
    if (gui_class_is_layout(cls)) {
        return !parent_is_root && (gui_class_is_element(parent_cls) || gui_class_is_world(parent_cls));
    }
    if (gui_class_is_element(cls)) {
        return parent_cls == GuiClass::ScreenGui || gui_class_is_world(parent_cls) ||
               gui_class_is_element(parent_cls);
    }
    return false;
}

uint32_t GuiDocument::create(GuiClass cls, uint32_t parent, uint32_t owner_script, std::string* error) {
    auto fail = [&](const std::string& msg) -> uint32_t {
        if (error) *error = msg;
        return 0;
    };
    if (cls == GuiClass::None || cls == GuiClass::PlayerGui || cls == GuiClass::StarterGui ||
        static_cast<int>(cls) >= static_cast<int>(GuiClass::Count)) {
        return fail("ERR_INVALID_CLASS: cannot create " + std::string(gui_class_name(cls)));
    }
    const GuiNode* parent_node = find(parent);
    if (!parent_node) return fail("ERR_NOT_FOUND: parent node");
    const bool parent_is_root = (parent == root_);
    if (!node_allowed_parent(cls, parent_node->cls, parent_is_root)) {
        return fail("ERR_INVALID_PARENT: " + std::string(gui_class_name(cls)) + " cannot be parented to " +
                    gui_class_name(parent_node->cls));
    }
    const size_t new_depth = static_cast<size_t>(depth_of(parent)) + 1;
    if (new_depth > limits.max_depth) return fail("ERR_DEPTH: maximum GUI depth exceeded");
    size_t non_root = nodes_.empty() ? 0 : nodes_.size() - 1;
    if (non_root >= limits.max_elements) return fail("ERR_LIMIT: maximum GUI element count exceeded");
    if (cls == GuiClass::ScreenGui || gui_class_is_world(cls)) {
        size_t screens = 0;
        size_t worlds = 0;
        for (const auto& [id, node] : nodes_) {
            if (id == root_) continue;
            if (node.cls == GuiClass::ScreenGui) ++screens;
            else if (gui_class_is_world(node.cls)) ++worlds;
        }
        if (cls == GuiClass::ScreenGui && screens >= limits.max_screen_guis) {
            return fail("ERR_LIMIT: maximum ScreenGui count exceeded");
        }
        if (gui_class_is_world(cls) && worlds >= limits.max_screen_guis) {
            return fail("ERR_LIMIT: maximum world GUI count exceeded");
        }
    }
    if (owner_script != 0) {
        size_t owned = 0;
        count_owner_nodes(*this, owner_script, owned);
        if (owned >= limits.max_elements_per_script) {
            return fail("ERR_LIMIT: maximum GUI elements per script exceeded");
        }
    }
    if (next_id_ == 0 || next_id_ == std::numeric_limits<uint32_t>::max()) {
        return fail("ERR_LIMIT: GUI node id space exhausted");
    }
    while (nodes_.count(next_id_)) {
        if (next_id_ == std::numeric_limits<uint32_t>::max()) {
            return fail("ERR_LIMIT: GUI node id space exhausted");
        }
        ++next_id_;
    }
    const uint32_t id = next_id_++;
    GuiNode node;
    node.id = id;
    node.cls = cls;
    node.parent = parent;
    node.owner_script = owner_script;
    nodes_[id] = std::move(node);
    nodes_[parent].children.push_back(id);
    return id;
}

void GuiDocument::destroy_subtree(uint32_t id) {
    auto it = nodes_.find(id);
    if (it == nodes_.end()) return;
    const std::vector<uint32_t> kids = it->second.children;
    for (uint32_t c : kids) destroy_subtree(c);
    nodes_.erase(id);
}

bool GuiDocument::destroy(uint32_t id, std::string* error) {
    if (id == 0 || !has(id)) {
        if (error) *error = "ERR_NOT_FOUND: node";
        return false;
    }
    if (id == root_) {
        if (error) *error = "ERR_PROTECTED: cannot destroy the root";
        return false;
    }
    GuiNode* n = find(id);
    const uint32_t parent = n->parent;
    GuiNode* p = find(parent);
    if (p) {
        auto& ch = p->children;
        ch.erase(std::remove(ch.begin(), ch.end(), id), ch.end());
    }
    destroy_subtree(id);
    return true;
}

size_t GuiDocument::destroy_owned_by(uint32_t script_instance, std::string* error) {
    (void)error;
    if (script_instance == 0) return 0;
    size_t removed = 0;
    const std::vector<uint32_t> order = preorder();
    for (uint32_t id : order) {
        if (id == root_) continue;
        const GuiNode* n = find(id);
        if (n && n->owner_script == script_instance) {
            // Count the entire subtree that this Destroy removes.
            std::vector<uint32_t> stack{id};
            while (!stack.empty()) {
                const uint32_t cur = stack.back();
                stack.pop_back();
                const GuiNode* cn = find(cur);
                if (!cn) continue;
                ++removed;
                for (uint32_t c : cn->children) stack.push_back(c);
            }
            destroy(id);
        }
    }
    return removed;
}

bool GuiDocument::set_parent(uint32_t id, uint32_t new_parent, std::string* error) {
    auto fail = [&](const std::string& msg) {
        if (error) *error = msg;
        return false;
    };
    GuiNode* n = find(id);
    if (!n) return fail("ERR_NOT_FOUND: node");
    if (id == root_) return fail("ERR_PROTECTED: cannot reparent the root");
    GuiNode* np = find(new_parent);
    if (!np) return fail("ERR_NOT_FOUND: parent node");
    if (new_parent == id || is_ancestor(id, new_parent)) return fail("ERR_CYCLE: cannot parent a node under its descendant");
    if (n->parent == new_parent) return true;
    const bool new_parent_is_root = (new_parent == root_);
    if (!node_allowed_parent(n->cls, np->cls, new_parent_is_root)) {
        return fail("ERR_INVALID_PARENT: " + std::string(gui_class_name(n->cls)) + " cannot be parented to " +
                    gui_class_name(np->cls));
    }
    const size_t new_depth = static_cast<size_t>(depth_of(new_parent)) + 1 + subtree_height(*this, id);
    if (new_depth > limits.max_depth) return fail("ERR_DEPTH: maximum GUI depth exceeded");
    GuiNode* old_parent = find(n->parent);
    if (old_parent) {
        auto& ch = old_parent->children;
        ch.erase(std::remove(ch.begin(), ch.end(), id), ch.end());
    }
    np = find(new_parent);
    np->children.push_back(id);
    n = find(id);
    n->parent = new_parent;
    return true;
}

size_t GuiDocument::text_bytes_total() const {
    size_t total = 0;
    for (const auto& [id, node] : nodes_) {
        for (const char* prop : {"Text", "PlaceholderText"}) {
            auto it = node.props.find(prop);
            if (it != node.props.end() && it->second.kind == PropKind::String) total += it->second.s.size();
        }
    }
    return total;
}

namespace {

bool image_assets_within_limit(const GuiDocument& doc, uint32_t node_id, std::string* error) {
    // Find the enclosing ScreenGui (or the root when not under one).
    const GuiNode* n = doc.find(node_id);
    while (n && n->parent != 0) {
        if (n->cls == GuiClass::ScreenGui || gui_class_is_world(n->cls)) break;
        n = doc.find(n->parent);
    }
    if (!n) return true;
    const uint32_t screen_id = n->id;
    std::set<std::string> assets;
    std::vector<uint32_t> stack{screen_id};
    while (!stack.empty()) {
        const uint32_t cur = stack.back();
        stack.pop_back();
        const GuiNode* cn = doc.find(cur);
        if (!cn) continue;
        auto it = cn->props.find("Image");
        if (it != cn->props.end() && it->second.kind == PropKind::String && !it->second.s.empty()) {
            assets.insert(it->second.s);
        }
        for (uint32_t c : cn->children) stack.push_back(c);
    }
    if (assets.size() > doc.limits.max_image_assets) {
        if (error) *error = "ERR_LIMIT: maximum image assets per screen exceeded";
        return false;
    }
    return true;
}

} // namespace

bool GuiDocument::set_property(uint32_t id, const std::string& name, const GuiValue& value, std::string* error) {
    GuiNode* n = find(id);
    if (!n) {
        if (error) *error = "ERR_NOT_FOUND: node";
        return false;
    }
    if (name == "Parent") {
        if (error) *error = "ERR_UNKNOWN_PROPERTY: Parent is not a settable property";
        return false;
    }
    const PropDef* def = find_prop(n->cls, name);
    if (!def) {
        if (error) *error = "ERR_UNKNOWN_PROPERTY: " + std::string(gui_class_name(n->cls)) + "." + name;
        return false;
    }
    GuiValue v = value;
    std::string err;
    if (!normalize_property_value(n->cls, *def, v, limits, &err)) {
        if (error) *error = err;
        return false;
    }
    if (name == "Text" || name == "PlaceholderText") {
        size_t other = text_bytes_total();
        auto it = n->props.find(name);
        if (it != n->props.end() && it->second.kind == PropKind::String) other -= it->second.s.size();
        if (other + v.s.size() > limits.max_total_text_bytes) {
            if (error) *error = "ERR_TEXT_TOTAL: total GUI text limit exceeded";
            return false;
        }
    }
    const bool had = n->props.count(name) != 0;
    GuiValue old;
    if (had) old = n->props[name];
    n->props[name] = v;
    if (name == "Image") {
        std::string ierr;
        if (!image_assets_within_limit(*this, id, &ierr)) {
            if (had) {
                n->props[name] = old;
            } else {
                n->props.erase(name);
            }
            if (error) *error = ierr;
            return false;
        }
    }
    return true;
}

GuiValue GuiDocument::get_property(uint32_t id, const std::string& name) const {
    const GuiNode* n = find(id);
    if (!n) return GuiValue{};
    auto it = n->props.find(name);
    if (it != n->props.end()) return it->second;
    return gui_property_default(n->cls, name);
}

bool GuiDocument::set_bool(uint32_t id, const std::string& name, bool v, std::string* error) {
    return set_property(id, name, GuiValue::make_bool(v), error);
}
bool GuiDocument::set_number(uint32_t id, const std::string& name, double v, std::string* error) {
    return set_property(id, name, GuiValue::make_number(v), error);
}
bool GuiDocument::set_string(uint32_t id, const std::string& name, const std::string& v, std::string* error) {
    return set_property(id, name, GuiValue::make_string(v), error);
}
bool GuiDocument::set_udim2(uint32_t id, const std::string& name, GuiUDim2 v, std::string* error) {
    return set_property(id, name, GuiValue::make_udim2(v), error);
}
bool GuiDocument::set_vec2(uint32_t id, const std::string& name, GuiVec2 v, std::string* error) {
    return set_property(id, name, GuiValue::make_vec2(v), error);
}
bool GuiDocument::set_color(uint32_t id, const std::string& name, GuiColor3 v, std::string* error) {
    return set_property(id, name, GuiValue::make_color(v), error);
}

bool GuiDocument::get_bool(uint32_t id, const std::string& name, bool fallback) const {
    const GuiValue v = get_property(id, name);
    return v.kind == PropKind::Bool ? v.b : fallback;
}
double GuiDocument::get_number(uint32_t id, const std::string& name, double fallback) const {
    const GuiValue v = get_property(id, name);
    return v.kind == PropKind::Number ? v.n : fallback;
}
std::string GuiDocument::get_string(uint32_t id, const std::string& name, const std::string& fallback) const {
    const GuiValue v = get_property(id, name);
    return v.kind == PropKind::String ? v.s : fallback;
}
GuiUDim2 GuiDocument::get_udim2(uint32_t id, const std::string& name) const {
    const GuiValue v = get_property(id, name);
    return v.kind == PropKind::UDim2 ? v.u2 : GuiUDim2{};
}
GuiVec2 GuiDocument::get_vec2(uint32_t id, const std::string& name) const {
    const GuiValue v = get_property(id, name);
    return v.kind == PropKind::Vector2 ? v.v2 : GuiVec2{};
}
GuiColor3 GuiDocument::get_color(uint32_t id, const std::string& name) const {
    const GuiValue v = get_property(id, name);
    return v.kind == PropKind::Color3 ? v.color : GuiColor3{};
}

bool GuiDocument::validate(std::string* error) const {
    auto fail = [&](const std::string& msg) {
        if (error) *error = msg;
        return false;
    };
    const GuiNode* root_node = find(root_);
    if (!root_node) return fail("ERR_CORRUPT: missing root node");
    if (root_node->parent != 0) return fail("ERR_CORRUPT: root node has a parent");
    if (root_node->cls != GuiClass::PlayerGui && root_node->cls != GuiClass::StarterGui) {
        return fail("ERR_CORRUPT: root must be PlayerGui or StarterGui");
    }
    std::unordered_map<uint32_t, bool> visited;
    std::unordered_map<uint32_t, size_t> owner_counts;
    size_t non_root = 0;
    size_t screens = 0;
    size_t worlds = 0;
    size_t total_text = 0;
    bool ok = true;
    std::string first_err;
    auto set_err = [&](const std::string& msg) {
        if (ok) first_err = msg;
        ok = false;
    };
    std::set<std::pair<uint32_t, std::string>> checked_images;
    auto dfs = [&](auto&& self, uint32_t id, uint32_t expected_parent, size_t depth) -> void {
        if (!ok) return;
        const GuiNode* n = find(id);
        if (!n) {
            set_err("ERR_CORRUPT: missing child node " + std::to_string(id));
            return;
        }
        if (visited.count(id)) {
            set_err("ERR_CORRUPT: cycle or duplicate node " + std::to_string(id));
            return;
        }
        visited[id] = true;
        if (n->parent != expected_parent) {
            set_err("ERR_CORRUPT: parent link mismatch at node " + std::to_string(id));
            return;
        }
        if (depth > limits.max_depth) {
            set_err("ERR_DEPTH: maximum GUI depth exceeded");
            return;
        }
        if (id != root_) {
            ++non_root;
            if (non_root > limits.max_elements) {
                set_err("ERR_LIMIT: maximum GUI element count exceeded");
                return;
            }
            const GuiNode* p = find(n->parent);
            if (!p || !node_allowed_parent(n->cls, p->cls, n->parent == root_)) {
                set_err("ERR_INVALID_PARENT: invalid parent for node " + std::to_string(id));
                return;
            }
            if (n->cls == GuiClass::ScreenGui) {
                ++screens;
                if (screens > limits.max_screen_guis) {
                    set_err("ERR_LIMIT: maximum ScreenGui count exceeded");
                    return;
                }
            } else if (gui_class_is_world(n->cls)) {
                ++worlds;
                if (worlds > limits.max_screen_guis) {
                    set_err("ERR_LIMIT: maximum world GUI count exceeded");
                    return;
                }
            }
            if (n->owner_script != 0) {
                size_t& c = owner_counts[n->owner_script];
                ++c;
                if (c > limits.max_elements_per_script) {
                    set_err("ERR_LIMIT: maximum GUI elements per script exceeded");
                    return;
                }
            }
        }
        for (const auto& [name, val] : n->props) {
            const PropDef* def = find_prop(n->cls, name);
            if (!def) {
                set_err("ERR_UNKNOWN_PROPERTY: " + std::string(gui_class_name(n->cls)) + "." + name);
                return;
            }
            if (def->kind != val.kind) {
                set_err("ERR_TYPE: " + name + " has the wrong value kind");
                return;
            }
            GuiValue copy = val;
            std::string e;
            if (!normalize_property_value(n->cls, *def, copy, limits, &e)) {
                set_err(e);
                return;
            }
            if (name == "Text" || name == "PlaceholderText") total_text += val.s.size();
            if (name == "Image" && !val.s.empty()) {
                // Collect per-screen distinct image assets below.
                uint32_t top = id;
                const GuiNode* cur = n;
                while (cur && cur->parent != 0) {
                    if (cur->cls == GuiClass::ScreenGui || gui_class_is_world(cur->cls)) break;
                    cur = find(cur->parent);
                    if (cur) top = cur->id;
                }
                checked_images.insert({top, val.s});
            }
        }
        for (uint32_t c : n->children) self(self, c, id, depth + 1);
    };
    dfs(dfs, root_, 0, 0);
    if (!ok) return fail(first_err);
    if (visited.size() != nodes_.size()) return fail("ERR_CORRUPT: orphaned GUI nodes present");
    if (total_text > limits.max_total_text_bytes) return fail("ERR_TEXT_TOTAL: total GUI text limit exceeded");
    std::unordered_map<uint32_t, size_t> per_screen;
    for (const auto& entry : checked_images) {
        const size_t c = ++per_screen[entry.first];
        if (c > limits.max_image_assets) return fail("ERR_LIMIT: maximum image assets per screen exceeded");
    }
    return true;
}

// ---- Serialization --------------------------------------------------------

namespace {

json::Value value_to_json(const GuiValue& v) {
    using json::Value;
    switch (v.kind) {
        case PropKind::Bool: return Value::make_bool(v.b);
        case PropKind::Number: return Value::make_number(v.n);
        case PropKind::String: return Value::make_string(v.s);
        case PropKind::UDim: {
            Value a = Value::make_array();
            a.push_back(Value::make_number(v.u.scale));
            a.push_back(Value::make_number(v.u.offset));
            return a;
        }
        case PropKind::UDim2: {
            Value a = Value::make_array();
            a.push_back(Value::make_number(v.u2.x.scale));
            a.push_back(Value::make_number(v.u2.x.offset));
            a.push_back(Value::make_number(v.u2.y.scale));
            a.push_back(Value::make_number(v.u2.y.offset));
            return a;
        }
        case PropKind::Vector2: {
            Value a = Value::make_array();
            a.push_back(Value::make_number(v.v2.x));
            a.push_back(Value::make_number(v.v2.y));
            return a;
        }
        case PropKind::Color3: {
            Value a = Value::make_array();
            a.push_back(Value::make_number(v.color.r));
            a.push_back(Value::make_number(v.color.g));
            a.push_back(Value::make_number(v.color.b));
            return a;
        }
        default: return Value{};
    }
}

bool json_number_array(const json::Value& j, size_t n, std::vector<float>& out, std::string& err) {
    out.clear();
    if (!j.is_array() || j.size() != n) {
        err = "expected array of " + std::to_string(n) + " numbers";
        return false;
    }
    for (const auto& item : j.as_array()) {
        if (!item.is_number() || !std::isfinite(item.as_number())) {
            err = "expected finite number";
            return false;
        }
        out.push_back(static_cast<float>(item.as_number()));
    }
    return true;
}

bool json_to_value(const json::Value& j, PropKind kind, GuiValue& out, std::string& err) {
    out = GuiValue{};
    switch (kind) {
        case PropKind::Bool:
            if (!j.is_bool()) { err = "expected bool"; return false; }
            out = GuiValue::make_bool(j.as_bool());
            return true;
        case PropKind::Number:
            if (!j.is_number() || !std::isfinite(j.as_number())) { err = "expected finite number"; return false; }
            out = GuiValue::make_number(j.as_number());
            return true;
        case PropKind::String:
            if (!j.is_string()) { err = "expected string"; return false; }
            out = GuiValue::make_string(j.as_string());
            return true;
        case PropKind::UDim: {
            std::vector<float> a;
            if (!json_number_array(j, 2, a, err)) return false;
            out = GuiValue::make_udim(GuiUDim{a[0], a[1]});
            return true;
        }
        case PropKind::UDim2: {
            std::vector<float> a;
            if (!json_number_array(j, 4, a, err)) return false;
            GuiUDim2 u;
            u.x = {a[0], a[1]};
            u.y = {a[2], a[3]};
            out = GuiValue::make_udim2(u);
            return true;
        }
        case PropKind::Vector2: {
            std::vector<float> a;
            if (!json_number_array(j, 2, a, err)) return false;
            out = GuiValue::make_vec2(GuiVec2{a[0], a[1]});
            return true;
        }
        case PropKind::Color3: {
            std::vector<float> a;
            if (!json_number_array(j, 3, a, err)) return false;
            out = GuiValue::make_color(GuiColor3{a[0], a[1], a[2]});
            return true;
        }
        default:
            err = "unsupported property kind";
            return false;
    }
}

json::Value node_to_json(const GuiDocument& doc, uint32_t id) {
    using json::Value;
    const GuiNode* n = doc.find(id);
    Value obj = Value::make_object();
    if (!n) return obj;
    obj["id"] = Value::make_unsigned(n->id);
    obj["class"] = Value::make_string(gui_class_name(n->cls));
    if (n->owner_script != 0) obj["owner_script"] = Value::make_unsigned(n->owner_script);
    Value props = Value::make_object();
    for (const auto& [name, val] : n->props) props[name] = value_to_json(val);
    obj["props"] = props;
    Value children = Value::make_array();
    for (uint32_t c : n->children) children.push_back(node_to_json(doc, c));
    obj["children"] = children;
    return obj;
}

bool parse_node_json(const json::Value& j, uint32_t parent, bool is_root, GuiClass expected_root_cls,
                     const GuiLimits& limits, std::unordered_map<uint32_t, GuiNode>& nodes, uint32_t& max_id,
                     std::string& err) {
    if (!j.is_object()) {
        err = "ERR_CORRUPT: node must be an object";
        return false;
    }
    const json::Value* jid = j.find("id");
    if (!jid || !jid->is_number() || jid->as_number() < 1 ||
        jid->as_number() > static_cast<double>(std::numeric_limits<uint32_t>::max() - 1)) {
        err = "ERR_CORRUPT: node id must be a positive integer";
        return false;
    }
    const double id_raw = jid->as_number();
    if (std::floor(id_raw) != id_raw) {
        err = "ERR_CORRUPT: node id must be an integer";
        return false;
    }
    const uint32_t id = static_cast<uint32_t>(id_raw);
    if (nodes.count(id)) {
        err = "ERR_CORRUPT: duplicate node id " + std::to_string(id);
        return false;
    }
    const json::Value* jclass = j.find("class");
    if (!jclass || !jclass->is_string()) {
        err = "ERR_CORRUPT: node class missing";
        return false;
    }
    const GuiClass cls = gui_class_from_name(jclass->as_string());
    if (cls == GuiClass::None) {
        err = "ERR_UNKNOWN_CLASS: " + jclass->as_string();
        return false;
    }
    if (is_root) {
        if (cls != expected_root_cls || (cls != GuiClass::PlayerGui && cls != GuiClass::StarterGui)) {
            err = "ERR_CORRUPT: root class mismatch";
            return false;
        }
    } else if (cls == GuiClass::PlayerGui || cls == GuiClass::StarterGui) {
        err = "ERR_INVALID_CLASS: nested root class";
        return false;
    }
    GuiNode node;
    node.id = id;
    node.cls = cls;
    node.parent = parent;
    if (const json::Value* own = j.find("owner_script")) {
        if (!own->is_number() || own->as_number() < 0 || own->as_number() > 4294967295.0 ||
            std::floor(own->as_number()) != own->as_number()) {
            err = "ERR_CORRUPT: invalid owner_script";
            return false;
        }
        node.owner_script = static_cast<uint32_t>(own->as_number());
    }
    if (const json::Value* props = j.find("props")) {
        if (!props->is_object()) {
            err = "ERR_CORRUPT: props must be an object";
            return false;
        }
        for (const auto& [name, jval] : props->as_object()) {
            const PropDef* def = find_prop(cls, name);
            if (!def) {
                err = "ERR_UNKNOWN_PROPERTY: " + std::string(gui_class_name(cls)) + "." + name +
                      " at node " + std::to_string(id);
                return false;
            }
            GuiValue v;
            std::string verr;
            if (!json_to_value(jval, def->kind, v, verr)) {
                err = "ERR_TYPE: " + name + " at node " + std::to_string(id) + ": " + verr;
                return false;
            }
            std::string nerr;
            if (!normalize_property_value(cls, *def, v, limits, &nerr)) {
                err = nerr + " at node " + std::to_string(id) + "." + name;
                return false;
            }
            node.props[name] = std::move(v);
        }
    }
    nodes[id] = std::move(node);
    max_id = std::max(max_id, id);
    if (const json::Value* children = j.find("children")) {
        if (!children->is_array()) {
            err = "ERR_CORRUPT: children must be an array";
            return false;
        }
        for (const auto& child : children->as_array()) {
            uint32_t child_id = 0;
            // Parse into a temporary id capture by peeking the id field first.
            if (!child.is_object() || !child.find("id") || !child.find("id")->is_number()) {
                err = "ERR_CORRUPT: child node id missing";
                return false;
            }
            const double cid = child.find("id")->as_number();
            if (cid < 1 || cid > static_cast<double>(std::numeric_limits<uint32_t>::max() - 1) ||
                std::floor(cid) != cid) {
                err = "ERR_CORRUPT: child node id invalid";
                return false;
            }
            child_id = static_cast<uint32_t>(cid);
            if (!parse_node_json(child, id, false, expected_root_cls, limits, nodes, max_id, err)) return false;
            nodes[id].children.push_back(child_id);
        }
    }
    return true;
}

} // namespace

std::string GuiDocument::to_json(std::string* error) const {
    std::string verr;
    if (!validate(&verr)) {
        if (error) *error = verr;
        return {};
    }
    using json::Value;
    Value root = Value::make_object();
    root["version"] = Value::make_unsigned(1);
    root["next_id"] = Value::make_unsigned(next_id_);
    root["root_class"] = Value::make_string(gui_class_name(root_class()));
    root["root"] = node_to_json(*this, root_);
    return root.dump();
}

bool GuiDocument::from_json(const std::string& text, GuiDocument& out, std::string* error) {
    auto fail = [&](const std::string& msg) {
        if (error) *error = msg;
        return false;
    };
    GuiLimits limits = out.limits;
    if (text.size() > limits.max_document_bytes) {
        return fail("ERR_DOCUMENT_TOO_LARGE: GUI document exceeds " + std::to_string(limits.max_document_bytes) +
                    " bytes");
    }
    json::Value root;
    std::string perr;
    if (!json::Value::parse(text, root, perr)) return fail("ERR_JSON: " + perr);
    if (!root.is_object()) return fail("ERR_JSON: GUI document must be an object");
    const json::Value* jver = root.find("version");
    if (!jver || !jver->is_number() || jver->as_number() != 1.0) {
        return fail("ERR_UNSUPPORTED_VERSION: GUI document version must be 1");
    }
    const json::Value* jrc = root.find("root_class");
    if (!jrc || !jrc->is_string()) return fail("ERR_CORRUPT: root_class missing");
    const GuiClass root_cls = gui_class_from_name(jrc->as_string());
    if (root_cls != GuiClass::PlayerGui && root_cls != GuiClass::StarterGui) {
        return fail("ERR_INVALID_CLASS: root_class must be PlayerGui or StarterGui");
    }
    const json::Value* jroot = root.find("root");
    if (!jroot || !jroot->is_object()) return fail("ERR_CORRUPT: root node missing");

    std::unordered_map<uint32_t, GuiNode> nodes;
    uint32_t max_id = 0;
    std::string nerr;
    if (!parse_node_json(*jroot, 0, true, root_cls, limits, nodes, max_id, nerr)) return fail(nerr);
    // The root must be the only parentless node; the root has id from the JSON.
    uint32_t root_id = 0;
    for (const auto& [id, node] : nodes) {
        if (node.parent == 0) {
            if (root_id != 0) return fail("ERR_CORRUPT: multiple root nodes");
            root_id = id;
        }
    }
    if (root_id == 0) return fail("ERR_CORRUPT: root node missing");

    GuiDocument tmp;
    tmp.limits = limits;
    tmp.nodes_ = std::move(nodes);
    tmp.root_ = root_id;
    uint32_t next_id = max_id + 1;
    if (const json::Value* jnext = root.find("next_id")) {
        if (!jnext->is_number() || jnext->as_number() < 0 ||
            jnext->as_number() > static_cast<double>(std::numeric_limits<uint32_t>::max() - 1)) {
            return fail("ERR_CORRUPT: invalid next_id");
        }
        next_id = std::max(next_id, static_cast<uint32_t>(jnext->as_number()));
    }
    if (next_id <= max_id) return fail("ERR_CORRUPT: next_id must exceed all node ids");
    tmp.next_id_ = next_id;
    std::string verr;
    if (!tmp.validate(&verr)) return fail(verr);
    out.nodes_ = std::move(tmp.nodes_);
    out.root_ = tmp.root_;
    out.next_id_ = tmp.next_id_;
    out.limits = limits;
    return true;
}

// ---- Room/StarterGui helpers ------------------------------------------------

namespace {

uint32_t clone_subtree_rec(const GuiDocument& src, uint32_t src_id, GuiDocument& dst,
                           uint32_t dst_parent, uint32_t owner_override, std::string* error,
                           std::string& err) {
    const GuiNode* sn = src.find(src_id);
    if (!sn) {
        err = "ERR_NOT_FOUND: source node missing";
        return 0;
    }
    const uint32_t owner = owner_override != 0 ? owner_override : sn->owner_script;
    uint32_t new_id = dst.create(sn->cls, dst_parent, owner, &err);
    if (new_id == 0) return 0;
    for (const auto& [name, value] : sn->props) {
        if (!dst.set_property(new_id, name, value, &err)) {
            dst.destroy(new_id);
            return 0;
        }
    }
    for (uint32_t child : sn->children) {
        if (clone_subtree_rec(src, child, dst, new_id, owner_override, nullptr, err) == 0) {
            dst.destroy(new_id);
            return 0;
        }
    }
    return new_id;
}

} // namespace

uint32_t gui_clone_subtree(const GuiDocument& src, uint32_t src_id, GuiDocument& dst,
                           uint32_t dst_parent, uint32_t owner_script, std::string* error) {
    std::string err;
    uint32_t id = clone_subtree_rec(src, src_id, dst, dst_parent, owner_script, error, err);
    if (id == 0 && error) *error = err.empty() ? "ERR_CORRUPT: clone failed" : err;
    return id;
}

size_t gui_apply_starter_gui(const GuiDocument& starter, GuiDocument& dst,
                             bool respawn, std::string* error) {
    auto fail = [&](const std::string& msg) {
        if (error) *error = msg;
        return static_cast<size_t>(0);
    };
    if (starter.root_class() != GuiClass::StarterGui) {
        return fail("ERR_INVALID_CLASS: starter document root must be StarterGui");
    }
    if (dst.root() == 0) return fail("ERR_INVALID_STATE: destination document has no root");
    // Remove previous room clones of the affected kind (owner_script 0 only;
    // script-owned GUI and persistent screens are untouched).
    std::vector<uint32_t> to_remove;
    for (uint32_t cid : dst.children_of(dst.root())) {
        const GuiNode* n = dst.find(cid);
        if (!n || (n->cls != GuiClass::ScreenGui && !gui_class_is_world(n->cls)) || n->owner_script != 0) continue;
        if (respawn && !dst.get_bool(cid, "ResetOnSpawn", false)) continue;
        to_remove.push_back(cid);
    }
    for (uint32_t cid : to_remove) {
        std::string derr;
        if (!dst.destroy(cid, &derr)) return fail(derr);
    }
    size_t applied = 0;
    for (uint32_t sid : starter.children_of(starter.root())) {
        const GuiNode* sn = starter.find(sid);
        if (!sn || (sn->cls != GuiClass::ScreenGui && !gui_class_is_world(sn->cls))) continue;
        if (respawn && !starter.get_bool(sid, "ResetOnSpawn", false)) continue;
        std::string cerr;
        if (gui_clone_subtree(starter, sid, dst, dst.root(), 0, &cerr) == 0) {
            return fail(cerr);
        }
        ++applied;
    }
    return applied;
}

bool gui_room_ui_from_json(const std::string& room_json, GuiDocument& out,
                           bool& present, std::string* error) {
    present = false;
    auto fail = [&](const std::string& msg) {
        if (error) *error = msg;
        return false;
    };
    json::Value root;
    std::string perr;
    if (!json::Value::parse(room_json, root, perr)) return fail("ERR_JSON: " + perr);
    if (!root.is_object()) return fail("ERR_JSON: room document must be an object");
    const json::Value* ui = root.find("ui");
    if (!ui) return true;
    if (!ui->is_object()) return fail("ERR_CORRUPT: ui section must be an object");
    const json::Value* ver = ui->find("version");
    if (!ver || !ver->is_number() || ver->as_number() != 1.0) {
        return fail("ERR_UNSUPPORTED_VERSION: ui section version must be 1");
    }
    const json::Value* doc = ui->find("document");
    if (!doc) return fail("ERR_CORRUPT: ui section missing document");
    std::string doc_text;
    if (doc->is_string()) {
        doc_text = doc->as_string();
    } else if (doc->is_object()) {
        doc_text = doc->dump();
    } else {
        return fail("ERR_CORRUPT: ui document must be an object or JSON string");
    }
    GuiDocument parsed;
    std::string derr;
    if (!GuiDocument::from_json(doc_text, parsed, &derr)) return fail(derr);
    if (parsed.root_class() != GuiClass::StarterGui) {
        return fail("ERR_INVALID_CLASS: room ui document root must be StarterGui");
    }
    out = std::move(parsed);
    present = true;
    return true;
}

std::string gui_room_ui_embed(const std::string& room_json, const GuiDocument* ui) {
    json::Value root;
    std::string perr;
    if (!json::Value::parse(room_json, root, perr) || !root.is_object()) return {};
    if (!ui) {
        root.as_object().erase("ui");
        return root.dump();
    }
    if (ui->root_class() != GuiClass::StarterGui) return {};
    std::string derr;
    std::string doc = ui->to_json(&derr);
    if (doc.empty()) return {};
    json::Value section = json::Value::make_object();
    section["version"] = json::Value::make_unsigned(1);
    section["document"] = json::Value::make_string(std::move(doc));
    root["ui"] = std::move(section);
    return root.dump();
}

// ---- Layout ----------------------------------------------------------------

namespace {

float clamp_axis_size(float v) {
    if (!std::isfinite(v) || v <= 0.0f) return 0.0f;
    return std::min(v, kMaxAbsOffset);
}
float clamp_offset(float v) {
    if (!std::isfinite(v)) return 0.0f;
    return std::clamp(v, -kMaxAbsOffset, kMaxAbsOffset);
}
float resolve_len(GuiUDim u, float base, float scale) {
    return u.scale * base + u.offset * scale;
}
float resolve_pad(GuiUDim u, float base) {
    return u.scale * base + u.offset;
}
float resolve_normalized(float v) {
    if (!std::isfinite(v)) return 0.0f;
    return std::clamp(v, -kMaxAbsOffset, kMaxAbsOffset);
}

struct LayoutBuilder {
    const GuiDocument* doc{nullptr};
    GuiLayout* out{nullptr};
    float root_w{kVirtualWidth};
    float root_h{kVirtualHeight};
};

const GuiNode* find_layout_child(const GuiDocument& doc, uint32_t parent, GuiClass cls) {
    const GuiNode* p = doc.find(parent);
    if (!p) return nullptr;
    for (uint32_t c : p->children) {
        const GuiNode* cn = doc.find(c);
        if (cn && cn->cls == cls) return cn;
    }
    return nullptr;
}

float ui_scale_of(const GuiDocument& doc, uint32_t node_id) {
    const GuiNode* sc = find_layout_child(doc, node_id, GuiClass::UIScale);
    if (!sc) return 1.0f;
    const double v = doc.get_number(sc->id, "Scale", 1.0);
    if (!std::isfinite(v) || v <= 0.0) return 1.0f;
    return static_cast<float>(std::clamp(v, 0.01, 100.0));
}

void apply_padding(const GuiDocument& doc, uint32_t node_id, const GuiRect& rect, float scale, GuiRect& content) {
    const GuiNode* pad = find_layout_child(doc, node_id, GuiClass::UIPadding);
    if (!pad) return;
    auto resolve = [&](const char* prop, float base) -> float {
        const GuiValue v = doc.get_property(pad->id, prop);
        if (v.kind != PropKind::UDim) return 0.0f;
        return std::clamp(resolve_len(v.u, base, scale), 0.0f, kMaxAbsOffset);
    };
    const float l = resolve("PaddingLeft", rect.w);
    const float r = resolve("PaddingRight", rect.w);
    const float t = resolve("PaddingTop", rect.h);
    const float b = resolve("PaddingBottom", rect.h);
    content.x = rect.x + l;
    content.y = rect.y + t;
    content.w = std::max(0.0f, rect.w - l - r);
    content.h = std::max(0.0f, rect.h - t - b);
}

void apply_constraints(const GuiDocument& doc, uint32_t node_id, GuiRect& rect) {
    const GuiNode* sc = find_layout_child(doc, node_id, GuiClass::UISizeConstraint);
    if (sc) {
        const GuiVec2 mn = doc.get_vec2(sc->id, "MinSize");
        const GuiVec2 mx = doc.get_vec2(sc->id, "MaxSize");
        const float min_w = std::max(0.0f, mn.x);
        const float min_h = std::max(0.0f, mn.y);
        float max_w = std::max(0.0f, mx.x);
        float max_h = std::max(0.0f, mx.y);
        if (max_w <= 0.0f) max_w = kMaxAbsOffset;
        if (max_h <= 0.0f) max_h = kMaxAbsOffset;
        // When MinSize exceeds MaxSize the upper bound wins (deterministic, keeps layout bounded).
        rect.w = std::clamp(rect.w, std::min(min_w, max_w), max_w);
        rect.h = std::clamp(rect.h, std::min(min_h, max_h), max_h);
    }
    const GuiNode* ar = find_layout_child(doc, node_id, GuiClass::UIAspectRatioConstraint);
    if (ar) {
        double ratio = doc.get_number(ar->id, "AspectRatio", 1.0);
        if (!std::isfinite(ratio) || ratio <= 0.0) ratio = 1.0;
        ratio = std::clamp(ratio, 0.01, 1000.0);
        const int type = static_cast<int>(doc.get_number(ar->id, "AspectType", 0.0));
        const int dominant = static_cast<int>(doc.get_number(ar->id, "DominantAxis", 0.0));
        const float r = static_cast<float>(ratio);
        if (type == enums::AspectType_ScaleWithParentSize) {
            // Keep the parent-relative width and derive the height (or vice versa).
            if (dominant == enums::DominantAxis_Width) {
                rect.h = rect.w / r;
            } else {
                rect.w = rect.h * r;
            }
        } else {
            // FitWithinMaxSize: shrink the overflowing dimension.
            if (rect.w <= 0.0f && rect.h <= 0.0f) {
                // remains zero
            } else if (rect.h <= 0.0f) {
                rect.h = rect.w / r;
            } else if (rect.w <= 0.0f) {
                rect.w = rect.h * r;
            } else if (rect.w / rect.h > r) {
                rect.w = rect.h * r;
            } else {
                rect.h = rect.w / r;
            }
        }
    }
}

void apply_text_autosize(const GuiDocument& doc, uint32_t node_id, GuiClass cls, GuiRect& rect, int auto_size) {
    if (!gui_class_is_text(cls) || auto_size == 0) return;
    const bool ax = auto_size == enums::AutomaticSize_X || auto_size == enums::AutomaticSize_XY;
    const bool ay = auto_size == enums::AutomaticSize_Y || auto_size == enums::AutomaticSize_XY;
    if (!ax && !ay) return;
    const std::string text = doc.get_string(node_id, "Text", "");
    int font_size = static_cast<int>(doc.get_number(node_id, "FontSize", 14.0));
    const bool wrapped = doc.get_bool(node_id, "TextWrapped", false);
    const float lh = static_cast<float>(doc.get_number(node_id, "LineHeight", 1.0));
    float wrap_width = wrapped && rect.w > 0.0f ? rect.w : 0.0f;
    if (ax && ay) wrap_width = 0.0f;
    const GuiVec2 measured = measure_text_size(text, font_size, wrapped && wrap_width > 0.0f, wrap_width, lh);
    if (ax) rect.w = clamp_axis_size(measured.x);
    if (ay) rect.h = clamp_axis_size(measured.y);
}

void sort_layout_children(const GuiDocument& doc, int sort_order, std::vector<uint32_t>& kids) {
    if (sort_order == enums::SortOrder_Index) return;
    if (sort_order == enums::SortOrder_Name) {
        std::stable_sort(kids.begin(), kids.end(), [&](uint32_t a, uint32_t b) {
            return doc.get_string(a, "Name", "") < doc.get_string(b, "Name", "");
        });
    } else {
        std::stable_sort(kids.begin(), kids.end(), [&](uint32_t a, uint32_t b) {
            return doc.get_number(a, "LayoutOrder", 0.0) < doc.get_number(b, "LayoutOrder", 0.0);
        });
    }
}

void layout_node(LayoutBuilder& b, uint32_t id, GuiRect content, bool parent_clip_active, GuiRect parent_clip,
                 float parent_scale, int screen_display_order, bool parent_visible, bool has_forced,
                 const GuiRect& forced_rect);

void layout_container_children(LayoutBuilder& b, uint32_t parent_id, GuiLayoutEntry parent_entry,
                               size_t parent_index, float parent_scale) {
    const GuiDocument& doc = *b.doc;
    const GuiNode* pnode = doc.find(parent_id);
    if (!pnode) return;
    std::vector<uint32_t> element_children;
    const GuiNode* list_layout = nullptr;
    const GuiNode* grid_layout = nullptr;
    for (uint32_t c : pnode->children) {
        const GuiNode* cn = doc.find(c);
        if (!cn) continue;
        if (gui_class_is_element(cn->cls)) {
            element_children.push_back(c);
        } else if (cn->cls == GuiClass::UIListLayout && !list_layout) {
            list_layout = cn;
        } else if (cn->cls == GuiClass::UIGridLayout && !grid_layout) {
            grid_layout = cn;
        }
    }
    const float own_ui_scale = ui_scale_of(doc, parent_id);
    const float child_scale = parent_scale * own_ui_scale;
    const GuiRect rect = parent_entry.rect;
    GuiRect content = rect;
    apply_padding(doc, parent_id, rect, parent_scale, content);
    // Layout modifier entries are emitted as invisible placeholders (pre-order).
    bool child_clip_active = parent_entry.clip_active;
    GuiRect child_clip = parent_entry.clip_rect;
    if (parent_entry.clips_descendants) {
        if (!child_clip_active) {
            child_clip = rect;
            child_clip_active = true;
        } else {
            child_clip = gui_rect_intersect(child_clip, rect);
        }
    }
    const bool parent_visible = parent_entry.visible;
    const int display_order = parent_entry.display_order;

    // Forced rects from list/grid layouts.
    std::unordered_map<uint32_t, GuiRect> forced;
    if (grid_layout || list_layout) {
        std::vector<uint32_t> ordered = element_children;
        const GuiNode* mod = grid_layout ? grid_layout : list_layout;
        const int sort_order = static_cast<int>(doc.get_number(mod->id, "SortOrder", 0.0));
        sort_layout_children(doc, sort_order, ordered);
        if (grid_layout) {
            const GuiUDim2 cell = doc.get_udim2(grid_layout->id, "CellSize");
            const GuiUDim2 pad = doc.get_udim2(grid_layout->id, "CellPadding");
            const float cw = clamp_axis_size(resolve_len(cell.x, content.w, child_scale));
            const float ch = clamp_axis_size(resolve_len(cell.y, content.h, child_scale));
            const float px = std::max(0.0f, resolve_len(pad.x, content.w, child_scale));
            const float py = std::max(0.0f, resolve_len(pad.y, content.h, child_scale));
            const int fill_dir = static_cast<int>(doc.get_number(grid_layout->id, "FillDirection", 1.0));
            const int halign = static_cast<int>(doc.get_number(grid_layout->id, "HorizontalAlignment", 0.0));
            const int valign = static_cast<int>(doc.get_number(grid_layout->id, "VerticalAlignment", 0.0));
            size_t max_entries = static_cast<size_t>(std::max(0.0, doc.get_number(grid_layout->id, "MaxEntries", 0.0)));
            size_t count = ordered.size();
            if (max_entries > 0 && count > max_entries) count = max_entries;
            if (count > 0) {
                size_t cols = 1, rows = 1;
                if (fill_dir == enums::FillDirection_Horizontal) {
                    const float stride = cw + px;
                    cols = stride > 0.0f ? static_cast<size_t>(std::floor((content.w + px) / stride)) : 1;
                    if (cols < 1) cols = 1;
                    rows = (count + cols - 1) / cols;
                } else {
                    const float stride = ch + py;
                    rows = stride > 0.0f ? static_cast<size_t>(std::floor((content.h + py) / stride)) : 1;
                    if (rows < 1) rows = 1;
                    cols = (count + rows - 1) / rows;
                }
                const float grid_w = static_cast<float>(cols) * cw + static_cast<float>(cols - 1) * px;
                const float grid_h = static_cast<float>(rows) * ch + static_cast<float>(rows - 1) * py;
                float start_x = content.x;
                if (halign == enums::HorizontalAlignment_Center) start_x += (content.w - grid_w) * 0.5f;
                else if (halign == enums::HorizontalAlignment_Right) start_x += content.w - grid_w;
                float start_y = content.y;
                if (valign == enums::VerticalAlignment_Center) start_y += (content.h - grid_h) * 0.5f;
                else if (valign == enums::VerticalAlignment_Bottom) start_y += content.h - grid_h;
                for (size_t i = 0; i < count; ++i) {
                    size_t col = 0, row = 0;
                    if (fill_dir == enums::FillDirection_Horizontal) {
                        col = i % cols;
                        row = i / cols;
                    } else {
                        row = i % rows;
                        col = i / rows;
                    }
                    GuiRect r;
                    r.x = start_x + static_cast<float>(col) * (cw + px);
                    r.y = start_y + static_cast<float>(row) * (ch + py);
                    r.w = cw;
                    r.h = ch;
                    forced[ordered[i]] = r;
                }
            }
        } else {
            const int fill_dir = static_cast<int>(doc.get_number(list_layout->id, "FillDirection", 1.0));
            const GuiValue padv = doc.get_property(list_layout->id, "Padding");
            const GuiUDim padu = padv.kind == PropKind::UDim ? padv.u : GuiUDim{};
            const int halign = static_cast<int>(doc.get_number(list_layout->id, "HorizontalAlignment", 0.0));
            const int valign = static_cast<int>(doc.get_number(list_layout->id, "VerticalAlignment", 0.0));
            const bool wraps = doc.get_bool(list_layout->id, "Wraps", false);
            const float pad_x = std::max(0.0f, resolve_pad(padu, content.w));
            const float pad_y = std::max(0.0f, resolve_pad(padu, content.h));
            struct Item {
                uint32_t id;
                float w;
                float h;
            };
            std::vector<Item> items;
            for (uint32_t cid : ordered) {
                const GuiUDim2 sz = doc.get_udim2(cid, "Size");
                Item it;
                it.id = cid;
                it.w = clamp_axis_size(resolve_len(sz.x, content.w, child_scale));
                it.h = clamp_axis_size(resolve_len(sz.y, content.h, child_scale));
                items.push_back(it);
            }
            if (fill_dir == enums::FillDirection_Vertical) {
                float total_h = 0.0f;
                float max_w = 0.0f;
                for (const auto& it : items) {
                    total_h += it.h;
                    max_w = std::max(max_w, it.w);
                }
                total_h += items.empty() ? 0.0f : pad_y * static_cast<float>(items.size() - 1);
                float start_y = content.y;
                if (valign == enums::VerticalAlignment_Center) start_y += (content.h - total_h) * 0.5f;
                else if (valign == enums::VerticalAlignment_Bottom) start_y += content.h - total_h;
                float cursor_y = start_y;
                float col_x = content.x;
                float col_w = max_w;
                bool placed_in_col = false;
                for (const auto& it : items) {
                    if (wraps && placed_in_col && cursor_y + it.h > content.y + content.h) {
                        col_x += col_w + pad_x;
                        col_w = 0.0f;
                        cursor_y = start_y;
                        placed_in_col = false;
                    }
                    // Cross-axis alignment uses the container width, or the column width when wrapping.
                    const float span_x = wraps ? col_w : content.w;
                    const float base_x = col_x;
                    float x = base_x;
                    if (halign == enums::HorizontalAlignment_Center) x = base_x + (span_x - it.w) * 0.5f;
                    else if (halign == enums::HorizontalAlignment_Right) x = base_x + span_x - it.w;
                    forced[it.id] = GuiRect{x, cursor_y, it.w, it.h};
                    cursor_y += it.h + pad_y;
                    col_w = std::max(col_w, it.w);
                    placed_in_col = true;
                }
            } else {
                float total_w = 0.0f;
                float max_h = 0.0f;
                for (const auto& it : items) {
                    total_w += it.w;
                    max_h = std::max(max_h, it.h);
                }
                total_w += items.empty() ? 0.0f : pad_x * static_cast<float>(items.size() - 1);
                float start_x = content.x;
                if (halign == enums::HorizontalAlignment_Center) start_x += (content.w - total_w) * 0.5f;
                else if (halign == enums::HorizontalAlignment_Right) start_x += content.w - total_w;
                float cursor_x = start_x;
                float row_y = content.y;
                float row_h = max_h;
                bool placed_in_row = false;
                for (const auto& it : items) {
                    if (wraps && placed_in_row && cursor_x + it.w > content.x + content.w) {
                        row_y += row_h + pad_y;
                        row_h = 0.0f;
                        cursor_x = start_x;
                        placed_in_row = false;
                    }
                    // Cross-axis alignment uses the container height, or the row height when wrapping.
                    const float span_y = wraps ? row_h : content.h;
                    float y = row_y;
                    if (valign == enums::VerticalAlignment_Center) y = row_y + (span_y - it.h) * 0.5f;
                    else if (valign == enums::VerticalAlignment_Bottom) y = row_y + span_y - it.h;
                    forced[it.id] = GuiRect{cursor_x, y, it.w, it.h};
                    cursor_x += it.w + pad_x;
                    row_h = std::max(row_h, it.h);
                    placed_in_row = true;
                }
            }
        }
    }

    const size_t shift_start = b.out->entries.size();
    for (uint32_t cid : element_children) {
        auto fit = forced.find(cid);
        if (fit != forced.end()) {
            layout_node(b, cid, content, child_clip_active, child_clip, child_scale, display_order, parent_visible,
                        true, fit->second);
        } else {
            layout_node(b, cid, content, child_clip_active, child_clip, child_scale, display_order, parent_visible,
                        false, GuiRect{});
        }
    }
    // Layout modifier entries (invisible placeholders).
    for (uint32_t cid : pnode->children) {
        const GuiNode* cn = doc.find(cid);
        if (!cn || !gui_class_is_layout(cn->cls)) continue;
        GuiLayoutEntry e;
        e.id = cid;
        e.cls = cn->cls;
        e.rect = GuiRect{rect.x, rect.y, 0.0f, 0.0f};
        e.content_rect = e.rect;
        e.visible = false;
        e.interactable = false;
        e.mouse_filter = enums::MouseFilter_Ignore;
        e.clip_active = child_clip_active;
        e.clip_rect = child_clip;
        e.order = static_cast<int>(b.out->entries.size());
        e.display_order = display_order;
        e.z_index = static_cast<int>(doc.get_number(cid, "ZIndex", 1.0));
        b.out->entries.push_back(e);
    }

    if (pnode->cls == GuiClass::ScrollingFrame) {
        // Clamp and apply CanvasPosition by shifting all child entries.
        const GuiVec2 canvas = doc.get_vec2(parent_id, "CanvasPosition");
        const GuiUDim2 csz = doc.get_udim2(parent_id, "CanvasSize");
        float content_w = clamp_axis_size(resolve_len(csz.x, rect.w, child_scale));
        float content_h = clamp_axis_size(resolve_len(csz.y, rect.h, child_scale));
        for (uint32_t cid : element_children) {
            const GuiLayoutEntry* ce = nullptr;
            for (const auto& e : b.out->entries) {
                if (e.id == cid) {
                    ce = &e;
                    break;
                }
            }
            if (!ce) continue;
            content_w = std::max(content_w, (ce->rect.x - content.x) + ce->rect.w);
            content_h = std::max(content_h, (ce->rect.y - content.y) + ce->rect.h);
        }
        const float max_cx = std::max(0.0f, content_w - content.w);
        const float max_cy = std::max(0.0f, content_h - content.h);
        const float cx = std::clamp(resolve_normalized(canvas.x), 0.0f, max_cx);
        const float cy = std::clamp(resolve_normalized(canvas.y), 0.0f, max_cy);
        if (cx != 0.0f || cy != 0.0f) {
            for (size_t i = shift_start; i < b.out->entries.size(); ++i) {
                GuiLayoutEntry& e = b.out->entries[i];
                e.rect.x -= cx;
                e.rect.y -= cy;
                e.content_rect.x -= cx;
                e.content_rect.y -= cy;
                e.pivot.x -= cx;
                e.pivot.y -= cy;
            }
        }
    }

    // AutomaticSize for containers (grows to fit element children).
    GuiLayoutEntry& pe = b.out->entries[parent_index];
    const int auto_size = static_cast<int>(doc.get_number(parent_id, "AutomaticSize", 0.0));
    if (auto_size != 0 && gui_class_is_element(pnode->cls) && !element_children.empty() && shift_start > 0) {
        const bool ax = auto_size == enums::AutomaticSize_X || auto_size == enums::AutomaticSize_XY;
        const bool ay = auto_size == enums::AutomaticSize_Y || auto_size == enums::AutomaticSize_XY;
        float max_r = content.x, max_b = content.y;
        bool any = false;
        for (uint32_t cid : element_children) {
            for (const auto& e : b.out->entries) {
                if (e.id == cid) {
                    max_r = std::max(max_r, e.rect.x + e.rect.w);
                    max_b = std::max(max_b, e.rect.y + e.rect.h);
                    any = true;
                    break;
                }
            }
        }
        if (any) {
            float new_w = pe.rect.w;
            float new_h = pe.rect.h;
            if (ax) new_w = clamp_axis_size((max_r - content.x) + (pe.rect.w - pe.content_rect.w));
            if (ay) new_h = clamp_axis_size((max_b - content.y) + (pe.rect.h - pe.content_rect.h));
            if (new_w != pe.rect.w || new_h != pe.rect.h) {
                pe.rect.w = new_w;
                pe.rect.h = new_h;
                pe.content_rect.w = new_w;
                pe.content_rect.h = new_h;
            }
        }
    }
    (void)parent_index;
}

void layout_node(LayoutBuilder& b, uint32_t id, GuiRect content, bool parent_clip_active, GuiRect parent_clip,
                 float parent_scale, int screen_display_order, bool parent_visible, bool has_forced,
                 const GuiRect& forced_rect) {
    const GuiDocument& doc = *b.doc;
    const GuiNode* node = doc.find(id);
    if (!node) return;
    GuiLayoutEntry e;
    e.id = id;
    e.cls = node->cls;
    e.order = static_cast<int>(b.out->entries.size());
    e.is_root = false;
    e.is_screen_gui = false;
    e.display_order = screen_display_order;
    e.visible = parent_visible && doc.get_bool(id, "Visible", true);
    e.interactable = doc.get_bool(id, "Interactable", true);
    e.mouse_filter = static_cast<int>(doc.get_number(id, "MouseFilter", 0.0));
    e.clips_descendants = doc.get_bool(id, "ClipsDescendants", false);
    e.rotation = static_cast<float>(doc.get_number(id, "Rotation", 0.0));
    e.z_index = static_cast<int>(doc.get_number(id, "ZIndex", 1.0));
    e.auto_size = static_cast<int>(doc.get_number(id, "AutomaticSize", 0.0));
    if (gui_class_is_text(node->cls)) e.text_value = doc.get_property(id, "Text");
    if (gui_class_is_image(node->cls)) e.image_value = doc.get_property(id, "Image");
    const GuiVec2 anchor = doc.get_vec2(id, "AnchorPoint");

    GuiRect rect{};
    if (has_forced) {
        rect = forced_rect;
    } else {
        const GuiUDim2 pos = doc.get_udim2(id, "Position");
        const GuiUDim2 size = doc.get_udim2(id, "Size");
        rect.w = clamp_axis_size(resolve_len(size.x, content.w, parent_scale));
        rect.h = clamp_axis_size(resolve_len(size.y, content.h, parent_scale));
        rect.x = content.x + clamp_offset(resolve_len(pos.x, content.w, parent_scale));
        rect.y = content.y + clamp_offset(resolve_len(pos.y, content.h, parent_scale));
        apply_constraints(doc, id, rect);
        apply_text_autosize(doc, id, node->cls, rect, e.auto_size);
        rect.x -= anchor.x * rect.w;
        rect.y -= anchor.y * rect.h;
    }
    e.rect = rect;
    e.content_rect = rect;
    apply_padding(doc, id, rect, parent_scale, e.content_rect);
    const GuiUDim2 pivot_off = doc.get_udim2(id, "PivotOffset");
    e.pivot.x = rect.x + pivot_off.x.scale * rect.w + pivot_off.x.offset * parent_scale;
    e.pivot.y = rect.y + pivot_off.y.scale * rect.h + pivot_off.y.offset * parent_scale;
    e.clip_active = parent_clip_active;
    e.clip_rect = parent_clip;
    if (e.clips_descendants) {
        if (!e.clip_active) {
            e.clip_rect = rect;
            e.clip_active = true;
        } else {
            e.clip_rect = gui_rect_intersect(e.clip_rect, rect);
        }
    }
    const size_t idx = b.out->entries.size();
    b.out->entries.push_back(e);
    if (gui_class_is_container(node->cls)) {
        layout_container_children(b, id, b.out->entries[idx], idx, parent_scale);
    }
}

} // namespace

GuiVirtualViewport compute_virtual_viewport(float viewport_w, float viewport_h, float ui_scale) {
    GuiVirtualViewport vp;
    if (!std::isfinite(viewport_w) || viewport_w <= 0.0f) viewport_w = kVirtualWidth;
    if (!std::isfinite(viewport_h) || viewport_h <= 0.0f) viewport_h = kVirtualHeight;
    if (!std::isfinite(ui_scale) || ui_scale <= 0.0f) ui_scale = 1.0f;
    ui_scale = std::clamp(ui_scale, 0.25f, 8.0f);
    const float base = std::min(viewport_w / kVirtualWidth, viewport_h / kVirtualHeight);
    vp.scale = base * ui_scale;
    vp.virtual_w = kVirtualWidth;
    vp.virtual_h = kVirtualHeight;
    vp.offset_x = (viewport_w - kVirtualWidth * vp.scale) * 0.5f;
    vp.offset_y = (viewport_h - kVirtualHeight * vp.scale) * 0.5f;
    return vp;
}

GuiVec2 screen_to_virtual(const GuiVirtualViewport& vp, float screen_x, float screen_y) {
    if (!std::isfinite(screen_x) || !std::isfinite(screen_y) || vp.scale <= 0.0f) return GuiVec2{0, 0};
    return GuiVec2{(screen_x - vp.offset_x) / vp.scale, (screen_y - vp.offset_y) / vp.scale};
}

GuiVec2 virtual_to_screen(const GuiVirtualViewport& vp, float virt_x, float virt_y) {
    if (!std::isfinite(virt_x) || !std::isfinite(virt_y)) return GuiVec2{0, 0};
    return GuiVec2{virt_x * vp.scale + vp.offset_x, virt_y * vp.scale + vp.offset_y};
}

bool gui_rect_contains(const GuiRect& r, float x, float y) {
    if (!std::isfinite(x) || !std::isfinite(y)) return false;
    return r.w > 0.0f && r.h > 0.0f && x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h;
}

GuiRect gui_rect_intersect(const GuiRect& a, const GuiRect& b) {
    const float x1 = std::max(a.x, b.x);
    const float y1 = std::max(a.y, b.y);
    const float x2 = std::min(a.x + a.w, b.x + b.w);
    const float y2 = std::min(a.y + a.h, b.y + b.h);
    GuiRect r;
    r.x = x1;
    r.y = y1;
    r.w = std::max(0.0f, x2 - x1);
    r.h = std::max(0.0f, y2 - y1);
    return r;
}

bool gui_rect_empty(const GuiRect& r) { return !(r.w > 0.0f) || !(r.h > 0.0f); }

const GuiLayoutEntry* GuiLayout::find(uint32_t id) const {
    for (const auto& e : entries) {
        if (e.id == id) return &e;
    }
    return nullptr;
}

GuiLayout compute_layout(const GuiDocument& doc, float viewport_w, float viewport_h, float ui_scale) {
    GuiLayout out;
    out.viewport = compute_virtual_viewport(viewport_w, viewport_h, ui_scale);
    const uint32_t root_id = doc.root();
    const GuiNode* root = doc.find(root_id);
    if (!root) return out;
    LayoutBuilder b;
    b.doc = &doc;
    b.out = &out;
    b.root_w = kVirtualWidth;
    b.root_h = kVirtualHeight;
    GuiLayoutEntry re;
    re.id = root_id;
    re.cls = root->cls;
    re.rect = GuiRect{0.0f, 0.0f, kVirtualWidth, kVirtualHeight};
    re.content_rect = re.rect;
    re.pivot = GuiVec2{0.0f, 0.0f};
    re.visible = true;
    re.interactable = false;
    re.mouse_filter = enums::MouseFilter_Ignore;
    re.clips_descendants = false;
    re.clip_rect = re.rect;
    re.clip_active = false;
    re.is_root = true;
    re.is_screen_gui = false;
    re.order = 0;
    out.entries.push_back(re);

    for (uint32_t sid : root->children) {
        const GuiNode* sn = doc.find(sid);
        if (!sn || sn->cls != GuiClass::ScreenGui) continue;
        GuiLayoutEntry se;
        se.id = sid;
        se.cls = sn->cls;
        se.rect = re.rect;
        const GuiVec2 pad = doc.get_vec2(sid, "ScreenPadding");
        const float px = std::clamp(pad.x, 0.0f, kMaxAbsOffset);
        const float py = std::clamp(pad.y, 0.0f, kMaxAbsOffset);
        se.content_rect = GuiRect{re.rect.x + px, re.rect.y + py, std::max(0.0f, re.rect.w - 2.0f * px),
                                  std::max(0.0f, re.rect.h - 2.0f * py)};
        se.pivot = GuiVec2{0.0f, 0.0f};
        se.visible = doc.get_bool(sid, "Enabled", true);
        se.interactable = false;
        se.mouse_filter = enums::MouseFilter_Stop;
        se.clips_descendants = true;
        se.clip_rect = se.rect;
        se.clip_active = true;
        se.is_screen_gui = true;
        se.is_root = false;
        se.display_order = static_cast<int>(doc.get_number(sid, "DisplayOrder", 0.0));
        se.z_index = 0;
        se.order = static_cast<int>(out.entries.size());
        const size_t s_idx = out.entries.size();
        out.entries.push_back(se);
        layout_container_children(b, sid, out.entries[s_idx], s_idx, 1.0f);
    }

    // Draw order: visible elements sorted by DisplayOrder, ZIndex, then pre-order.
    for (const auto& e : out.entries) {
        if (!e.visible) continue;
        if (!gui_class_is_element(e.cls)) continue;
        out.draw_order.push_back(e.id);
    }
    std::stable_sort(out.draw_order.begin(), out.draw_order.end(), [&](uint32_t a, uint32_t b) {
        const GuiLayoutEntry* ea = out.find(a);
        const GuiLayoutEntry* eb = out.find(b);
        if (!ea || !eb) return false;
        if (ea->display_order != eb->display_order) return ea->display_order < eb->display_order;
        if (ea->z_index != eb->z_index) return ea->z_index < eb->z_index;
        return ea->order < eb->order;
    });
    return out;
}

void gui_world_canvas_size(const GuiDocument& doc, uint32_t world_id,
                           float face_w_studs, float face_h_studs,
                           float& out_w, float& out_h) {
    out_w = 0.0f;
    out_h = 0.0f;
    const GuiNode* n = doc.find(world_id);
    if (!n) return;
    auto clamp_dim = [](double v) -> float {
        if (!std::isfinite(v)) v = 1.0;
        return static_cast<float>(std::clamp(v, 1.0, 4096.0));
    };
    if (n->cls == GuiClass::BillboardGui) {
        // BillboardGui Size: offsets in canvas pixels, scale against 256x128.
        const GuiUDim2 s = doc.get_udim2(world_id, "Size");
        out_w = clamp_dim(static_cast<double>(s.x.scale) * 256.0 + static_cast<double>(s.x.offset));
        out_h = clamp_dim(static_cast<double>(s.y.scale) * 128.0 + static_cast<double>(s.y.offset));
    } else if (n->cls == GuiClass::SurfaceGui) {
        const int mode = static_cast<int>(doc.get_number(world_id, "SizingMode", 0.0));
        if (mode == enums::SizingMode_PixelsPerStud) {
            const double pps = doc.get_number(world_id, "PixelsPerStud", 50.0);
            out_w = clamp_dim(static_cast<double>(face_w_studs) * pps);
            out_h = clamp_dim(static_cast<double>(face_h_studs) * pps);
        } else {
            // FixedSize: CanvasSize offsets in pixels, scale against 1024.
            const GuiUDim2 c = doc.get_udim2(world_id, "CanvasSize");
            out_w = clamp_dim(static_cast<double>(c.x.scale) * 1024.0 + static_cast<double>(c.x.offset));
            out_h = clamp_dim(static_cast<double>(c.y.scale) * 1024.0 + static_cast<double>(c.y.offset));
        }
    }
}

GuiLayout compute_world_layout(const GuiDocument& doc, uint32_t world_id,
                               float canvas_w, float canvas_h) {
    GuiLayout out;
    const GuiNode* wn = doc.find(world_id);
    if (!wn || !gui_class_is_world(wn->cls)) return out;
    if (!std::isfinite(canvas_w) || canvas_w <= 0.0f) canvas_w = 1.0f;
    if (!std::isfinite(canvas_h) || canvas_h <= 0.0f) canvas_h = 1.0f;
    canvas_w = std::clamp(canvas_w, 1.0f, 4096.0f);
    canvas_h = std::clamp(canvas_h, 1.0f, 4096.0f);
    out.viewport.scale = 1.0f;
    out.viewport.offset_x = 0.0f;
    out.viewport.offset_y = 0.0f;
    out.viewport.virtual_w = canvas_w;
    out.viewport.virtual_h = canvas_h;
    LayoutBuilder b;
    b.doc = &doc;
    b.out = &out;
    b.root_w = canvas_w;
    b.root_h = canvas_h;
    GuiLayoutEntry we;
    we.id = world_id;
    we.cls = wn->cls;
    we.rect = GuiRect{0.0f, 0.0f, canvas_w, canvas_h};
    we.content_rect = we.rect;
    we.pivot = GuiVec2{0.0f, 0.0f};
    we.visible = doc.get_bool(world_id, "Enabled", true);
    we.interactable = false;
    we.mouse_filter = enums::MouseFilter_Stop;
    we.clips_descendants = true;
    we.clip_rect = we.rect;
    we.clip_active = true;
    we.is_root = false;
    we.is_screen_gui = false;
    we.is_world_gui = true;
    we.display_order = static_cast<int>(doc.get_number(world_id, "DisplayOrder", 0.0));
    we.z_index = 0;
    we.order = 0;
    const size_t w_idx = out.entries.size();
    out.entries.push_back(we);
    if (we.visible) {
        layout_container_children(b, world_id, out.entries[w_idx], w_idx, 1.0f);
    }
    for (const auto& e : out.entries) {
        if (!e.visible) continue;
        if (!gui_class_is_element(e.cls)) continue;
        out.draw_order.push_back(e.id);
    }
    std::stable_sort(out.draw_order.begin(), out.draw_order.end(), [&](uint32_t a, uint32_t b) {
        const GuiLayoutEntry* ea = out.find(a);
        const GuiLayoutEntry* eb = out.find(b);
        if (!ea || !eb) return false;
        if (ea->z_index != eb->z_index) return ea->z_index < eb->z_index;
        return ea->order < eb->order;
    });
    return out;
}

bool gui_point_in_entry(const GuiLayoutEntry& e, float x, float y) {
    if (!std::isfinite(x) || !std::isfinite(y)) return false;
    if (e.rect.w <= 0.0f || e.rect.h <= 0.0f) return false;
    float lx = x;
    float ly = y;
    float rot = e.rotation;
    if (std::isfinite(rot)) {
        rot = std::fmod(rot, 360.0f);
    } else {
        rot = 0.0f;
    }
    if (rot != 0.0f) {
        // Clockwise rotation by rot degrees: rotate the point by -rot around the pivot.
        const float rad = -rot * 3.14159265358979323846f / 180.0f;
        const float c = std::cos(rad);
        const float s = std::sin(rad);
        const float dx = x - e.pivot.x;
        const float dy = y - e.pivot.y;
        lx = e.pivot.x + dx * c - dy * s;
        ly = e.pivot.y + dx * s + dy * c;
    }
    return lx >= e.rect.x && lx <= e.rect.x + e.rect.w && ly >= e.rect.y && ly <= e.rect.y + e.rect.h;
}

bool gui_point_clipped(const GuiLayout& layout, const GuiLayoutEntry& e, float x, float y) {
    (void)layout;
    if (!gui_point_in_entry(e, x, y)) return false;
    if (e.clip_active) {
        if (gui_rect_empty(e.clip_rect)) return false;
        if (!gui_rect_contains(e.clip_rect, x, y)) return false;
    }
    return true;
}

GuiHit gui_hit_test(const GuiLayout& layout, float virtual_x, float virtual_y, bool skip_ignore) {
    for (auto it = layout.draw_order.rbegin(); it != layout.draw_order.rend(); ++it) {
        const GuiLayoutEntry* e = layout.find(*it);
        if (!e || !e->visible) continue;
        if (skip_ignore && e->mouse_filter == enums::MouseFilter_Ignore) continue;
        if (!gui_point_clipped(layout, *e, virtual_x, virtual_y)) continue;
        return GuiHit{e->id, true};
    }
    return GuiHit{0, false};
}

// ---- Runtime --------------------------------------------------------------

namespace {

std::string strip_newlines(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\n') continue;
        out.push_back(c);
    }
    return out;
}

} // namespace

GuiRuntime::GuiRuntime() {
    doc_.reset(GuiClass::PlayerGui);
    layout_dirty_ = true;
}

const GuiLayout& GuiRuntime::layout() const {
    refresh_layout_if_needed();
    return layout_;
}

void GuiRuntime::refresh_layout_if_needed() const {
    if (!layout_dirty_ && !layout_.entries.empty()) return;
    layout_ = compute_layout(doc_, viewport_w_, viewport_h_, ui_scale_);
    layout_dirty_ = false;
}

void GuiRuntime::set_document(GuiDocument doc) {
    doc_ = std::move(doc);
    layout_ = GuiLayout{};
    layout_dirty_ = true;
    hovered_ = 0;
    pressed_ = 0;
    pressed_button_ = 0;
    focused_ = 0;
    text_box_text_.clear();
    canvas_positions_.clear();
    events_.clear();
    dropped_events_ = 0;
}

void GuiRuntime::set_viewport(float width, float height, float ui_scale) {
    if (!std::isfinite(width) || width <= 0.0f) width = 1280.0f;
    if (!std::isfinite(height) || height <= 0.0f) height = 720.0f;
    width = std::clamp(width, 1.0f, 16384.0f);
    height = std::clamp(height, 1.0f, 16384.0f);
    if (!std::isfinite(ui_scale) || ui_scale <= 0.0f) ui_scale = 1.0f;
    ui_scale = std::clamp(ui_scale, 0.25f, 8.0f);
    viewport_w_ = width;
    viewport_h_ = height;
    ui_scale_ = ui_scale;
    layout_dirty_ = true;
}

void GuiRuntime::push_event(const GuiEvent& e) {
    if (events_.size() >= kMaxQueuedEvents) {
        events_.erase(events_.begin());
        ++dropped_events_;
    }
    GuiEvent copy = e;
    copy.tick = tick_;
    events_.push_back(std::move(copy));
}

void GuiRuntime::drain_events(std::vector<GuiEvent>& out) {
    out.insert(out.end(), events_.begin(), events_.end());
    events_.clear();
}

std::string GuiRuntime::text_for(uint32_t id) const {
    return doc_.get_string(id, "Text", "");
}

void GuiRuntime::set_focus_internal(uint32_t id) {
    if (id == focused_) return;
    if (id == 0) {
        if (focused_ != 0) {
            const uint32_t old = focused_;
            focused_ = 0;
            GuiEvent ev;
            ev.node_id = old;
            ev.name = "focus_lost";
            push_event(ev);
            layout_dirty_ = true;
        }
        return;
    }
    const GuiNode* n = doc_.find(id);
    if (!n || n->cls != GuiClass::TextBox) return;
    const uint32_t old = focused_;
    focused_ = id;
    if (old != 0) {
        GuiEvent lost;
        lost.node_id = old;
        lost.name = "focus_lost";
        push_event(lost);
    }
    if (doc_.get_bool(id, "ClearTextOnFocus", false)) {
        const std::string cur = text_for(id);
        if (!cur.empty()) {
            if (doc_.set_string(id, "Text", std::string(), nullptr)) {
                GuiEvent ch;
                ch.node_id = id;
                ch.name = "text_changed";
                push_event(ch);
            }
        }
    }
    GuiEvent gained;
    gained.node_id = id;
    gained.name = "focus_gained";
    push_event(gained);
    layout_dirty_ = true;
}

void GuiRuntime::focus_node(uint32_t id) {
    set_focus_internal(id);
}

bool GuiRuntime::focus_next_text_box(bool reverse) {
    refresh_layout_if_needed();
    std::vector<uint32_t> boxes;
    boxes.reserve(4);
    for (uint32_t id : layout_.draw_order) {
        const GuiLayoutEntry* e = layout_.find(id);
        if (!e || e->cls != GuiClass::TextBox) continue;
        if (!doc_.get_bool(id, "TextEditable", true)) continue;
        boxes.push_back(id);
    }
    if (boxes.empty()) return false;
    int idx = -1;
    for (size_t i = 0; i < boxes.size(); ++i) {
        if (boxes[i] == focused_) { idx = static_cast<int>(i); break; }
    }
    int next = 0;
    if (idx >= 0) {
        const int n = static_cast<int>(boxes.size());
        next = reverse ? (idx - 1 + n) % n : (idx + 1) % n;
    } else {
        next = reverse ? static_cast<int>(boxes.size()) - 1 : 0;
    }
    set_focus_internal(boxes[static_cast<size_t>(next)]);
    return true;
}

void GuiRuntime::set_pointer(float virtual_x, float virtual_y) {
    if (!std::isfinite(virtual_x) || !std::isfinite(virtual_y)) return;
    refresh_layout_if_needed();
    const GuiHit hit = gui_hit_test(layout_, virtual_x, virtual_y, true);
    const uint32_t new_hover = hit.found ? hit.id : 0;
    if (new_hover == hovered_) return;
    if (hovered_ != 0) {
        GuiEvent left;
        left.node_id = hovered_;
        left.name = "mouse_left";
        left.x = virtual_x;
        left.y = virtual_y;
        push_event(left);
    }
    hovered_ = new_hover;
    if (hovered_ != 0) {
        GuiEvent enter;
        enter.node_id = hovered_;
        enter.name = "mouse_entered";
        enter.x = virtual_x;
        enter.y = virtual_y;
        push_event(enter);
    }
}

void GuiRuntime::pointer_down(int button, float virtual_x, float virtual_y) {
    if (!std::isfinite(virtual_x) || !std::isfinite(virtual_y)) return;
    refresh_layout_if_needed();
    const GuiHit hit = gui_hit_test(layout_, virtual_x, virtual_y, true);
    if (!hit.found) {
        pressed_ = 0;
        pressed_button_ = 0;
        set_focus_internal(0);
        return;
    }
    pressed_ = hit.id;
    pressed_button_ = static_cast<uint32_t>(std::max(0, button));
    GuiEvent down;
    down.node_id = hit.id;
    down.name = "mouse_down";
    down.button = button;
    down.x = virtual_x;
    down.y = virtual_y;
    push_event(down);
    const GuiNode* n = doc_.find(hit.id);
    if (n && n->cls == GuiClass::TextBox) {
        set_focus_internal(hit.id);
    } else if (focused_ != 0 && focused_ != hit.id) {
        set_focus_internal(0);
    }
}

void GuiRuntime::pointer_up(int button, float virtual_x, float virtual_y) {
    if (!std::isfinite(virtual_x) || !std::isfinite(virtual_y)) return;
    refresh_layout_if_needed();
    const GuiHit hit = gui_hit_test(layout_, virtual_x, virtual_y, true);
    const uint32_t hit_id = hit.found ? hit.id : 0;
    const uint32_t pressed = pressed_;
    const uint32_t pressed_button = pressed_button_;
    pressed_ = 0;
    pressed_button_ = 0;
    if (pressed == 0) return;
    GuiEvent up;
    up.node_id = pressed;
    up.name = "mouse_up";
    up.button = button;
    up.x = virtual_x;
    up.y = virtual_y;
    push_event(up);
    const GuiNode* n = doc_.find(pressed);
    if (!n) return;
    const bool click = (button == static_cast<int>(pressed_button)) && hit_id == pressed;
    if (click && gui_class_is_button(n->cls) && doc_.get_bool(pressed, "Interactable", true)) {
        GuiEvent act;
        act.node_id = pressed;
        act.name = "activated";
        act.button = button;
        act.x = virtual_x;
        act.y = virtual_y;
        push_event(act);
    }
}

void GuiRuntime::pointer_wheel(float virtual_x, float virtual_y, float delta) {
    if (!std::isfinite(virtual_x) || !std::isfinite(virtual_y) || !std::isfinite(delta)) return;
    refresh_layout_if_needed();
    const GuiHit hit = gui_hit_test(layout_, virtual_x, virtual_y, true);
    if (!hit.found) return;
    uint32_t scroll_id = 0;
    const GuiNode* n = doc_.find(hit.id);
    while (n) {
        if (n->cls == GuiClass::ScrollingFrame && doc_.get_bool(n->id, "ScrollingEnabled", true)) {
            scroll_id = n->id;
            break;
        }
        if (n->parent == 0) break;
        n = doc_.find(n->parent);
    }
    if (scroll_id != 0) {
        const GuiVec2 cur = canvas_position(scroll_id);
        set_canvas_position(scroll_id, GuiVec2{cur.x, cur.y - delta * 40.0f});
        GuiEvent ev;
        ev.node_id = scroll_id;
        ev.name = "scroll";
        ev.scroll_delta = delta;
        ev.x = virtual_x;
        ev.y = virtual_y;
        push_event(ev);
    } else {
        GuiEvent ev;
        ev.node_id = hit.id;
        ev.name = "scroll";
        ev.scroll_delta = delta;
        ev.x = virtual_x;
        ev.y = virtual_y;
        push_event(ev);
    }
}

void GuiRuntime::key_char(const std::string& utf8) {
    if (focused_ == 0) return;
    const GuiNode* n = doc_.find(focused_);
    if (!n || n->cls != GuiClass::TextBox) return;
    if (!doc_.get_bool(focused_, "TextEditable", true)) return;
    std::string sanitized = sanitize_gui_text(utf8, doc_.limits.max_text_bytes);
    if (!doc_.get_bool(focused_, "MultiLine", false)) sanitized = strip_newlines(sanitized);
    if (sanitized.empty()) return;
    std::string next = text_for(focused_) + sanitized;
    next = sanitize_gui_text(next, doc_.limits.max_text_bytes);
    if (next == text_for(focused_)) return;
    if (!doc_.set_string(focused_, "Text", next, nullptr)) return;
    GuiEvent ev;
    ev.node_id = focused_;
    ev.name = "text_changed";
    ev.text = next;
    push_event(ev);
    layout_dirty_ = true;
}

void GuiRuntime::key_backspace() {
    if (focused_ == 0) return;
    const GuiNode* n = doc_.find(focused_);
    if (!n || n->cls != GuiClass::TextBox) return;
    if (!doc_.get_bool(focused_, "TextEditable", true)) return;
    const std::string cur = text_for(focused_);
    if (cur.empty()) return;
    size_t i = 0;
    size_t last_start = 0;
    while (i < cur.size()) {
        last_start = i;
        const unsigned char c = static_cast<unsigned char>(cur[i]);
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        i = std::min(cur.size(), i + len);
    }
    const std::string next = cur.substr(0, last_start);
    if (!doc_.set_string(focused_, "Text", next, nullptr)) return;
    GuiEvent ev;
    ev.node_id = focused_;
    ev.name = "text_changed";
    ev.text = next;
    push_event(ev);
    layout_dirty_ = true;
}

void GuiRuntime::key_text(const std::string& utf8) {
    if (focused_ == 0) return;
    const GuiNode* n = doc_.find(focused_);
    if (!n || n->cls != GuiClass::TextBox) return;
    if (!doc_.get_bool(focused_, "TextEditable", true)) return;
    std::string sanitized = sanitize_gui_text(utf8, doc_.limits.max_text_bytes);
    if (!doc_.get_bool(focused_, "MultiLine", false)) sanitized = strip_newlines(sanitized);
    if (sanitized == text_for(focused_)) return;
    if (!doc_.set_string(focused_, "Text", sanitized, nullptr)) return;
    GuiEvent ev;
    ev.node_id = focused_;
    ev.name = "text_changed";
    ev.text = sanitized;
    push_event(ev);
    layout_dirty_ = true;
}

void GuiRuntime::key_submit() {
    if (focused_ == 0) return;
    const GuiNode* n = doc_.find(focused_);
    if (!n || n->cls != GuiClass::TextBox) return;
    const uint32_t id = focused_;
    GuiEvent ev;
    ev.node_id = id;
    ev.name = "text_submitted";
    ev.text = text_for(id);
    push_event(ev);
    set_focus_internal(0);
}

void GuiRuntime::key_escape() {
    set_focus_internal(0);
}

std::string GuiRuntime::text_box_text(uint32_t id) const {
    const GuiNode* n = doc_.find(id);
    if (!n || n->cls != GuiClass::TextBox) return {};
    return text_for(id);
}

void GuiRuntime::set_text_box_text(uint32_t id, const std::string& text) {
    const GuiNode* n = doc_.find(id);
    if (!n || n->cls != GuiClass::TextBox) return;
    std::string sanitized = sanitize_gui_text(text, doc_.limits.max_text_bytes);
    if (!doc_.get_bool(id, "MultiLine", false)) sanitized = strip_newlines(sanitized);
    if (doc_.set_string(id, "Text", sanitized, nullptr)) layout_dirty_ = true;
}

void GuiRuntime::recompute_canvas_clamp(uint32_t id, GuiVec2& pos) const {
    const GuiLayoutEntry* fe = layout_.find(id);
    if (!fe) {
        pos = GuiVec2{0.0f, 0.0f};
        return;
    }
    const GuiVec2 cur = doc_.get_vec2(id, "CanvasPosition");
    const GuiUDim2 csz = doc_.get_udim2(id, "CanvasSize");
    float content_w = clamp_axis_size(csz.x.scale * fe->rect.w + csz.x.offset);
    float content_h = clamp_axis_size(csz.y.scale * fe->rect.h + csz.y.offset);
    const GuiNode* node = doc_.find(id);
    if (node) {
        for (uint32_t cid : node->children) {
            const GuiNode* cn = doc_.find(cid);
            if (!cn || !gui_class_is_element(cn->cls)) continue;
            const GuiLayoutEntry* ce = layout_.find(cid);
            if (!ce) continue;
            // Layout rects are shifted by the clamped canvas; undo to get content extent.
            content_w = std::max(content_w, (ce->rect.x - fe->content_rect.x) + ce->rect.w);
            content_h = std::max(content_h, (ce->rect.y - fe->content_rect.y) + ce->rect.h);
        }
    }
    const float max_cx = std::max(0.0f, content_w - fe->content_rect.w);
    const float max_cy = std::max(0.0f, content_h - fe->content_rect.h);
    float px = std::isfinite(pos.x) ? pos.x : 0.0f;
    float py = std::isfinite(pos.y) ? pos.y : 0.0f;
    pos.x = std::clamp(px, 0.0f, max_cx);
    pos.y = std::clamp(py, 0.0f, max_cy);
    (void)cur;
}

GuiVec2 GuiRuntime::canvas_position(uint32_t id) const {
    refresh_layout_if_needed();
    GuiVec2 pos = doc_.get_vec2(id, "CanvasPosition");
    const GuiLayoutEntry* fe = layout_.find(id);
    if (!fe || fe->cls != GuiClass::ScrollingFrame) return GuiVec2{0.0f, 0.0f};
    recompute_canvas_clamp(id, pos);
    return pos;
}

void GuiRuntime::set_canvas_position(uint32_t id, GuiVec2 pos) {
    const GuiNode* n = doc_.find(id);
    if (!n || n->cls != GuiClass::ScrollingFrame) return;
    refresh_layout_if_needed();
    GuiVec2 clamped = pos;
    recompute_canvas_clamp(id, clamped);
    const GuiVec2 old = canvas_position(id);
    if (clamped.x == old.x && clamped.y == old.y) return;
    if (!doc_.set_vec2(id, "CanvasPosition", clamped, nullptr)) return;
    layout_dirty_ = true;
    GuiEvent ev;
    ev.node_id = id;
    ev.name = "canvas_position_changed";
    ev.x = clamped.x;
    ev.y = clamped.y;
    push_event(ev);
}

} // namespace crumblt::gui
