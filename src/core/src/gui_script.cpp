#include "crumblt/core/gui_script.hpp"

#include <algorithm>
#include <cmath>

namespace crumblt::gui {

namespace {
constexpr uint32_t kMaxGeneration = 0x7FFFFu;
constexpr size_t kMaxPendingEvents = 1024;

bool prop_tweenable(PropKind k) {
    return k == PropKind::Number || k == PropKind::Color3 || k == PropKind::Vector2 || k == PropKind::UDim ||
           k == PropKind::UDim2;
}
} // namespace

const char* gui_script_error_name(GuiScriptError e) {
    switch (e) {
        case GuiScriptError::Ok: return "OK";
        case GuiScriptError::InvalidClass: return "ERR_INVALID_CLASS";
        case GuiScriptError::InvalidParent: return "ERR_INVALID_PARENT";
        case GuiScriptError::NotFound: return "ERR_NOT_FOUND";
        case GuiScriptError::Depth: return "ERR_DEPTH";
        case GuiScriptError::Cycle: return "ERR_CYCLE";
        case GuiScriptError::Protected: return "ERR_PROTECTED";
        case GuiScriptError::Limit: return "ERR_LIMIT";
        case GuiScriptError::Type: return "ERR_TYPE";
        case GuiScriptError::UnknownProperty: return "ERR_UNKNOWN_PROPERTY";
        case GuiScriptError::NonFinite: return "ERR_NON_FINITE";
        case GuiScriptError::Range: return "ERR_RANGE";
        case GuiScriptError::TextTotal: return "ERR_TEXT_TOTAL";
        case GuiScriptError::InvalidImage: return "ERR_INVALID_IMAGE";
        case GuiScriptError::Corrupt: return "ERR_CORRUPT";
        case GuiScriptError::UnknownClass: return "ERR_UNKNOWN_CLASS";
        case GuiScriptError::InvalidHandle: return "ERR_INVALID_HANDLE";
        case GuiScriptError::Capability: return "ERR_CAPABILITY";
        case GuiScriptError::Ownership: return "ERR_OWNERSHIP";
        case GuiScriptError::RateLimit: return "ERR_RATE_LIMIT";
        case GuiScriptError::InvalidArg: return "ERR_INVALID_ARG";
        case GuiScriptError::InvalidEvent: return "ERR_INVALID_EVENT";
        case GuiScriptError::InvalidState: return "ERR_INVALID_STATE";
    }
    return "ERR_INTERNAL";
}

GuiScriptError gui_script_error_from_string(const std::string& err) {
    static const std::pair<const char*, GuiScriptError> kMap[] = {
        {"ERR_INVALID_CLASS", GuiScriptError::InvalidClass},
        {"ERR_INVALID_PARENT", GuiScriptError::InvalidParent},
        {"ERR_NOT_FOUND", GuiScriptError::NotFound},
        {"ERR_DEPTH", GuiScriptError::Depth},
        {"ERR_CYCLE", GuiScriptError::Cycle},
        {"ERR_PROTECTED", GuiScriptError::Protected},
        {"ERR_LIMIT", GuiScriptError::Limit},
        {"ERR_TYPE", GuiScriptError::Type},
        {"ERR_UNKNOWN_PROPERTY", GuiScriptError::UnknownProperty},
        {"ERR_NON_FINITE", GuiScriptError::NonFinite},
        {"ERR_RANGE", GuiScriptError::Range},
        {"ERR_TEXT_TOTAL", GuiScriptError::TextTotal},
        {"ERR_INVALID_IMAGE", GuiScriptError::InvalidImage},
        {"ERR_CORRUPT", GuiScriptError::Corrupt},
        {"ERR_UNKNOWN_CLASS", GuiScriptError::UnknownClass},
    };
    for (const auto& [name, code] : kMap) {
        if (err.rfind(name, 0) == 0) return code;
    }
    return GuiScriptError::Corrupt;
}

GuiScriptHost::GuiScriptHost(GuiRuntime* runtime, uint32_t owner_script,
                             const std::unordered_set<std::string>* capabilities, GuiLimits limits) {
    slots_.push_back(Slot{});
    bind(runtime, owner_script, capabilities);
    if (!runtime_) limits_ = limits;
}

void GuiScriptHost::bind(GuiRuntime* runtime, uint32_t owner_script,
                         const std::unordered_set<std::string>* capabilities) {
    runtime_ = runtime;
    owner_script_ = owner_script;
    capabilities_ = capabilities;
    if (runtime_) {
        limits_ = runtime_->document().limits;
    }
    slots_.clear();
    slots_.push_back(Slot{}); // slot 0 reserved
    node_handles_.clear();
    tweens_.clear();
    pending_events_.clear();
    dropped_events_ = 0;
    mutations_this_tick_ = 0;
    events_this_tick_ = 0;
    tick_ = 0;
    last_error_code_ = GuiScriptError::Ok;
    last_error_.clear();
}

void GuiScriptHost::set_limits(const GuiLimits& limits) { limits_ = limits; }

bool GuiScriptHost::has_capability(const char* cap) const {
    if (!cap || !*cap) return true;
    if (!capabilities_) return true;
    return capabilities_->find(cap) != capabilities_->end();
}

GuiScriptError GuiScriptHost::fail(GuiScriptError e, const std::string& detail) {
    last_error_code_ = e;
    last_error_ = gui_script_error_name(e);
    if (!detail.empty()) last_error_ += ": " + detail;
    return e;
}

GuiScriptError GuiScriptHost::ok() {
    last_error_code_ = GuiScriptError::Ok;
    last_error_.clear();
    return GuiScriptError::Ok;
}

bool GuiScriptHost::check_cap(const char* cap) {
    if (!has_capability(cap)) {
        fail(GuiScriptError::Capability, cap ? cap : "");
        return false;
    }
    return true;
}

bool GuiScriptHost::check_mutation() {
    if (mutations_this_tick_ >= limits_.mutations_per_script_per_tick) {
        fail(GuiScriptError::RateLimit, "GUI mutations per tick");
        return false;
    }
    return true;
}

// ---- Handle table ---------------------------------------------------------

int32_t GuiScriptHost::alloc_slot(GuiScriptSlotKind kind) {
    for (uint32_t i = 1; i < slots_.size(); ++i) {
        if (slots_[i].kind == GuiScriptSlotKind::Free) {
            Slot& s = slots_[i];
            s.kind = kind;
            s.node_id = 0;
            s.conn_node = 0;
            s.event.clear();
            if (s.generation == 0) s.generation = 1;
            return static_cast<int32_t>((s.generation << kSlotBits) | i);
        }
    }
    if (slots_.size() <= kMaxSlots) {
        Slot s;
        s.kind = kind;
        s.generation = 1;
        slots_.push_back(s);
        const uint32_t i = static_cast<uint32_t>(slots_.size() - 1);
        return static_cast<int32_t>((1u << kSlotBits) | i);
    }
    return 0;
}

GuiScriptHost::Slot* GuiScriptHost::resolve_slot(int32_t handle, GuiScriptSlotKind kind) {
    if (handle <= 0) return nullptr;
    const uint32_t h = static_cast<uint32_t>(handle);
    const uint32_t idx = h & kSlotMask;
    const uint32_t gen = h >> kSlotBits;
    if (idx == 0 || idx >= slots_.size()) return nullptr;
    Slot& s = slots_[idx];
    if (s.kind != kind || s.generation != gen) return nullptr;
    return &s;
}

const GuiScriptHost::Slot* GuiScriptHost::resolve_slot(int32_t handle, GuiScriptSlotKind kind) const {
    if (handle <= 0) return nullptr;
    const uint32_t h = static_cast<uint32_t>(handle);
    const uint32_t idx = h & kSlotMask;
    const uint32_t gen = h >> kSlotBits;
    if (idx == 0 || idx >= slots_.size()) return nullptr;
    const Slot& s = slots_[idx];
    if (s.kind != kind || s.generation != gen) return nullptr;
    return &s;
}

void GuiScriptHost::release_slot(int32_t handle) {
    if (handle <= 0) return;
    const uint32_t h = static_cast<uint32_t>(handle);
    const uint32_t idx = h & kSlotMask;
    const uint32_t gen = h >> kSlotBits;
    if (idx == 0 || idx >= slots_.size()) return;
    Slot& s = slots_[idx];
    if (s.kind == GuiScriptSlotKind::Free || s.generation != gen) return;
    s.kind = GuiScriptSlotKind::Free;
    s.node_id = 0;
    s.conn_node = 0;
    s.event.clear();
    s.generation = (s.generation >= kMaxGeneration) ? 1u : s.generation + 1u;
}

int32_t GuiScriptHost::alloc_node_handle(uint32_t node_id) {
    if (node_id == 0 || !runtime_) return 0;
    auto it = node_handles_.find(node_id);
    if (it != node_handles_.end() && handle_alive(it->second)) return it->second;
    const int32_t handle = alloc_slot(GuiScriptSlotKind::Node);
    if (handle == 0) {
        fail(GuiScriptError::Limit, "too many live GUI handles");
        return 0;
    }
    Slot* s = resolve_slot(handle, GuiScriptSlotKind::Node);
    s->node_id = node_id;
    node_handles_[node_id] = handle;
    return handle;
}

int32_t GuiScriptHost::intern_node(uint32_t node_id) { return alloc_node_handle(node_id); }

uint32_t GuiScriptHost::node_of(int32_t handle) const {
    const Slot* s = resolve_slot(handle, GuiScriptSlotKind::Node);
    if (!s || !runtime_) return 0;
    const GuiDocument& doc = runtime_->document();
    if (!doc.has(s->node_id)) return 0;
    return s->node_id;
}

bool GuiScriptHost::handle_alive(int32_t handle) const { return resolve_slot(handle, GuiScriptSlotKind::Node) != nullptr; }

size_t GuiScriptHost::live_handles() const {
    size_t n = 0;
    for (size_t i = 1; i < slots_.size(); ++i) {
        if (slots_[i].kind == GuiScriptSlotKind::Node) ++n;
    }
    return n;
}

size_t GuiScriptHost::live_listeners() const {
    size_t n = 0;
    for (size_t i = 1; i < slots_.size(); ++i) {
        if (slots_[i].kind == GuiScriptSlotKind::Connection) ++n;
    }
    return n;
}

size_t GuiScriptHost::active_tweens() const {
    size_t n = 0;
    for (const Tween& t : tweens_) {
        if (t.active) ++n;
    }
    return n;
}

void GuiScriptHost::forget_node(uint32_t node_id) {
    auto it = node_handles_.find(node_id);
    if (it != node_handles_.end()) {
        release_slot(it->second);
        node_handles_.erase(it);
    }
    for (size_t i = 1; i < slots_.size(); ++i) {
        Slot& s = slots_[i];
        if (s.kind == GuiScriptSlotKind::Connection && s.conn_node == node_id) {
            const int32_t h = static_cast<int32_t>((s.generation << kSlotBits) | i);
            release_slot(h);
        }
    }
    destroy_tweens_for(node_id);
}

void GuiScriptHost::destroy_tweens_for(uint32_t node_id) {
    for (Tween& t : tweens_) {
        if (t.node_id == node_id) t.active = false;
    }
}

uint32_t GuiScriptHost::resolve_readable(int32_t handle, const char* cap) {
    if (!runtime_) {
        fail(GuiScriptError::InvalidState, "no GUI runtime bound");
        return 0;
    }
    const Slot* s = resolve_slot(handle, GuiScriptSlotKind::Node);
    if (!s) {
        fail(GuiScriptError::InvalidHandle);
        return 0;
    }
    const GuiDocument& doc = runtime_->document();
    if (!doc.has(s->node_id)) {
        fail(GuiScriptError::InvalidHandle, "node no longer exists");
        return 0;
    }
    if (cap && !check_cap(cap)) return 0;
    return s->node_id;
}

uint32_t GuiScriptHost::resolve_owned(int32_t handle, const char* cap) {
    const uint32_t node = resolve_readable(handle, cap);
    if (node == 0) return 0;
    const GuiDocument& doc = runtime_->document();
    if (node == doc.root()) {
        fail(GuiScriptError::Protected, "the GUI root is read-only");
        return 0;
    }
    const GuiNode* n = doc.find(node);
    if (!n || n->owner_script != owner_script_ || owner_script_ == 0) {
        fail(GuiScriptError::Ownership, "node is not owned by this script");
        return 0;
    }
    return node;
}

int32_t GuiScriptHost::root_handle() {
    if (!runtime_) {
        fail(GuiScriptError::InvalidState, "no GUI runtime bound");
        return -static_cast<int32_t>(last_error_code_);
    }
    if (!check_cap("gui_read")) return -static_cast<int32_t>(last_error_code_);
    const int32_t h = alloc_node_handle(runtime_->document().root());
    if (h == 0) return -static_cast<int32_t>(last_error_code_);
    ok();
    return h;
}

// ---- Node operations ------------------------------------------------------

int32_t GuiScriptHost::create(const std::string& class_name, int32_t parent_handle) {
    if (!check_cap("gui_create")) return -static_cast<int32_t>(last_error_code_);
    if (!runtime_) {
        fail(GuiScriptError::InvalidState, "no GUI runtime bound");
        return -static_cast<int32_t>(last_error_code_);
    }
    const Slot* ps = resolve_slot(parent_handle, GuiScriptSlotKind::Node);
    if (!ps || !runtime_->document().has(ps->node_id)) {
        fail(GuiScriptError::InvalidHandle);
        return -static_cast<int32_t>(last_error_code_);
    }
    if (!check_mutation()) return -static_cast<int32_t>(last_error_code_);
    const GuiClass cls = gui_class_from_name(class_name);
    if (cls == GuiClass::None || cls == GuiClass::Count) {
        fail(GuiScriptError::UnknownClass, class_name);
        return -static_cast<int32_t>(last_error_code_);
    }
    GuiDocument& doc = runtime_->document();
    std::string err;
    const uint32_t id = doc.create(cls, ps->node_id, owner_script_, &err);
    if (id == 0) {
        fail(gui_script_error_from_string(err), err);
        return -static_cast<int32_t>(last_error_code_);
    }
    runtime_->mark_dirty();
    const int32_t h = alloc_node_handle(id);
    if (h == 0) {
        doc.destroy(id);
        return -static_cast<int32_t>(last_error_code_);
    }
    ++mutations_this_tick_;
    ok();
    return h;
}

int32_t GuiScriptHost::destroy(int32_t handle) {
    const uint32_t node = resolve_owned(handle, "gui_write");
    if (node == 0) return -static_cast<int32_t>(last_error_code_);
    if (!check_mutation()) return -static_cast<int32_t>(last_error_code_);
    GuiDocument& doc = runtime_->document();
    std::vector<uint32_t> subtree;
    const std::vector<uint32_t> all = doc.preorder();
    // Collect the node's subtree (preorder keeps ancestors before descendants).
    bool in_subtree = false;
    const size_t node_depth = doc.depth_of(node);
    for (uint32_t id : all) {
        if (id == node) {
            in_subtree = true;
            subtree.push_back(id);
            continue;
        }
        if (in_subtree) {
            if (id == doc.root() || doc.depth_of(id) <= node_depth) {
                // A node at the same or shallower depth outside our subtree:
                // only stop skipping when it is not a descendant. Since
                // preorder visits full subtrees, depth <= node_depth means the
                // subtree is finished.
                in_subtree = false;
            } else {
                subtree.push_back(id);
            }
        }
    }
    std::string err;
    if (!doc.destroy(node, &err)) {
        fail(gui_script_error_from_string(err), err);
        return -static_cast<int32_t>(last_error_code_);
    }
    for (uint32_t id : subtree) forget_node(id);
    runtime_->mark_dirty();
    ++mutations_this_tick_;
    ok();
    return 0;
}

int32_t GuiScriptHost::clone(int32_t handle) {
    const uint32_t src_id = resolve_readable(handle, "gui_read");
    if (src_id == 0) return -static_cast<int32_t>(last_error_code_);
    if (!check_cap("gui_create")) return -static_cast<int32_t>(last_error_code_);
    if (!runtime_) {
        fail(GuiScriptError::InvalidState, "no GUI runtime bound");
        return -static_cast<int32_t>(last_error_code_);
    }
    GuiDocument& doc = runtime_->document();
    if (src_id == doc.root()) {
        fail(GuiScriptError::Protected, "cannot clone the GUI root");
        return -static_cast<int32_t>(last_error_code_);
    }
    if (!check_mutation()) return -static_cast<int32_t>(last_error_code_);
    const GuiNode* src = doc.find(src_id);
    if (!src) {
        fail(GuiScriptError::InvalidHandle);
        return -static_cast<int32_t>(last_error_code_);
    }
    const uint32_t parent_id = src->parent;
    // Pre-collect (id, class, props) in preorder so recursion is not invalidated
    // by unordered_map rehashing while creating nodes.
    struct Pending {
        GuiClass cls;
        std::map<std::string, GuiValue> props;
        std::vector<size_t> children;
    };
    std::vector<Pending> items;
    std::vector<uint32_t> ids;
    ids.push_back(src_id);
    {
        std::vector<std::pair<uint32_t, size_t>> stack; // (source id, index into items)
        Pending root_item;
        root_item.cls = src->cls;
        root_item.props = src->props;
        items.push_back(std::move(root_item));
        stack.push_back({src_id, 0});
        while (!stack.empty()) {
            const auto [sid, item_idx] = stack.back();
            stack.pop_back();
            const GuiNode* sn = doc.find(sid);
            if (!sn) continue;
            for (uint32_t cid : sn->children) {
                const GuiNode* cn = doc.find(cid);
                if (!cn) continue;
                Pending it;
                it.cls = cn->cls;
                it.props = cn->props;
                const size_t new_idx = items.size();
                items.push_back(std::move(it));
                items[item_idx].children.push_back(new_idx);
                stack.push_back({cid, new_idx});
            }
        }
    }
    std::vector<uint32_t> created(items.size(), 0);
    std::string err;
    GuiScriptError errc = GuiScriptError::Ok;
    auto rollback = [&]() {
        // Destroy the created root (removes the whole partial subtree).
        if (!created.empty() && created[0] != 0) doc.destroy(created[0]);
        runtime_->mark_dirty();
        fail(errc, err);
        return -static_cast<int32_t>(last_error_code_);
    };
    for (size_t i = 0; i < items.size(); ++i) {
        uint32_t parent = parent_id;
        if (i > 0) {
            // Find the owning item of i by scanning children lists (ids are
            // small in practice; keeps the structure simple).
            parent = 0;
            for (size_t p = 0; p < i && parent == 0; ++p) {
                for (size_t c : items[p].children) {
                    if (c == i) {
                        parent = created[p];
                        break;
                    }
                }
            }
        }
        const uint32_t nid = doc.create(items[i].cls, parent, owner_script_, &err);
        if (nid == 0) {
            errc = gui_script_error_from_string(err);
            return rollback();
        }
        created[i] = nid;
        for (const auto& [name, val] : items[i].props) {
            std::string perr;
            if (!doc.set_property(nid, name, val, &perr)) {
                err = perr;
                errc = gui_script_error_from_string(perr);
                return rollback();
            }
        }
    }
    runtime_->mark_dirty();
    const int32_t h = alloc_node_handle(created[0]);
    if (h == 0) {
        doc.destroy(created[0]);
        return -static_cast<int32_t>(last_error_code_);
    }
    ++mutations_this_tick_;
    ok();
    return h;
}

int32_t GuiScriptHost::set_parent(int32_t handle, int32_t new_parent_handle) {
    const uint32_t node = resolve_owned(handle, "gui_write");
    if (node == 0) return -static_cast<int32_t>(last_error_code_);
    const Slot* ps = resolve_slot(new_parent_handle, GuiScriptSlotKind::Node);
    if (!ps || !runtime_->document().has(ps->node_id)) {
        fail(GuiScriptError::InvalidHandle, "parent handle");
        return -static_cast<int32_t>(last_error_code_);
    }
    if (!check_mutation()) return -static_cast<int32_t>(last_error_code_);
    GuiDocument& doc = runtime_->document();
    std::string err;
    if (!doc.set_parent(node, ps->node_id, &err)) {
        fail(gui_script_error_from_string(err), err);
        return -static_cast<int32_t>(last_error_code_);
    }
    runtime_->mark_dirty();
    ++mutations_this_tick_;
    ok();
    return 0;
}

// ---- Properties -----------------------------------------------------------

int32_t GuiScriptHost::set_value(int32_t handle, const std::string& prop, const GuiValue& value) {
    const uint32_t node = resolve_owned(handle, "gui_write");
    if (node == 0) return -static_cast<int32_t>(last_error_code_);
    if (!check_mutation()) return -static_cast<int32_t>(last_error_code_);
    GuiDocument& doc = runtime_->document();
    const GuiNode* n = doc.find(node);
    if (!n || gui_property_id(n->cls, prop) == 0) {
        fail(GuiScriptError::UnknownProperty, prop);
        return -static_cast<int32_t>(last_error_code_);
    }
    std::string err;
    if (!doc.set_property(node, prop, value, &err)) {
        fail(gui_script_error_from_string(err), err);
        return -static_cast<int32_t>(last_error_code_);
    }
    runtime_->mark_dirty();
    ++mutations_this_tick_;
    ok();
    // Notify property_changed listeners (counts toward the event budget).
    deliver_event(GuiEvent{node, "property_changed", tick_, 0, 0.0f, 0.0f, 0.0f, {}, prop});
    return 0;
}

int32_t GuiScriptHost::set_number(int32_t handle, const std::string& prop, double v) {
    return set_value(handle, prop, GuiValue::make_number(v));
}
int32_t GuiScriptHost::set_bool(int32_t handle, const std::string& prop, bool v) {
    return set_value(handle, prop, GuiValue::make_bool(v));
}
int32_t GuiScriptHost::set_int(int32_t handle, const std::string& prop, int32_t v) {
    return set_value(handle, prop, GuiValue::make_number(static_cast<double>(v)));
}
int32_t GuiScriptHost::set_string(int32_t handle, const std::string& prop, const std::string& v) {
    return set_value(handle, prop, GuiValue::make_string(v));
}
int32_t GuiScriptHost::set_color(int32_t handle, const std::string& prop, GuiColor3 v) {
    return set_value(handle, prop, GuiValue::make_color(v));
}
int32_t GuiScriptHost::set_vec2(int32_t handle, const std::string& prop, GuiVec2 v) {
    return set_value(handle, prop, GuiValue::make_vec2(v));
}
int32_t GuiScriptHost::set_udim(int32_t handle, const std::string& prop, GuiUDim v) {
    return set_value(handle, prop, GuiValue::make_udim(v));
}
int32_t GuiScriptHost::set_udim2(int32_t handle, const std::string& prop, GuiUDim2 v) {
    return set_value(handle, prop, GuiValue::make_udim2(v));
}

int32_t GuiScriptHost::get_value(int32_t handle, const std::string& prop, GuiValue* out) {
    const uint32_t node = resolve_readable(handle, "gui_read");
    if (node == 0) return -static_cast<int32_t>(last_error_code_);
    const GuiDocument& doc = runtime_->document();
    const GuiNode* n = doc.find(node);
    if (!n || gui_property_id(n->cls, prop) == 0) {
        fail(GuiScriptError::UnknownProperty, prop);
        return -static_cast<int32_t>(last_error_code_);
    }
    if (out) *out = doc.get_property(node, prop);
    ok();
    return 0;
}

int32_t GuiScriptHost::get_number(int32_t handle, const std::string& prop, double* out) {
    GuiValue v;
    const int32_t rc = get_value(handle, prop, &v);
    if (rc != 0) return rc;
    if (v.kind != PropKind::Number) {
        fail(GuiScriptError::Type, prop + " is not a number");
        return -static_cast<int32_t>(last_error_code_);
    }
    if (out) *out = v.n;
    return 0;
}

int32_t GuiScriptHost::get_bool(int32_t handle, const std::string& prop, bool* out) {
    GuiValue v;
    const int32_t rc = get_value(handle, prop, &v);
    if (rc != 0) return rc;
    if (v.kind != PropKind::Bool) {
        fail(GuiScriptError::Type, prop + " is not a bool");
        return -static_cast<int32_t>(last_error_code_);
    }
    if (out) *out = v.b;
    return 0;
}

int32_t GuiScriptHost::get_string(int32_t handle, const std::string& prop, std::string* out) {
    GuiValue v;
    const int32_t rc = get_value(handle, prop, &v);
    if (rc != 0) return rc;
    if (v.kind != PropKind::String) {
        fail(GuiScriptError::Type, prop + " is not a string");
        return -static_cast<int32_t>(last_error_code_);
    }
    if (out) *out = v.s;
    return 0;
}

int32_t GuiScriptHost::get_color(int32_t handle, const std::string& prop, GuiColor3* out) {
    GuiValue v;
    const int32_t rc = get_value(handle, prop, &v);
    if (rc != 0) return rc;
    if (v.kind != PropKind::Color3) {
        fail(GuiScriptError::Type, prop + " is not a Color3");
        return -static_cast<int32_t>(last_error_code_);
    }
    if (out) *out = v.color;
    return 0;
}

int32_t GuiScriptHost::get_vec2(int32_t handle, const std::string& prop, GuiVec2* out) {
    GuiValue v;
    const int32_t rc = get_value(handle, prop, &v);
    if (rc != 0) return rc;
    if (v.kind != PropKind::Vector2) {
        fail(GuiScriptError::Type, prop + " is not a Vector2");
        return -static_cast<int32_t>(last_error_code_);
    }
    if (out) *out = v.v2;
    return 0;
}

int32_t GuiScriptHost::get_udim2(int32_t handle, const std::string& prop, GuiUDim2* out) {
    GuiValue v;
    const int32_t rc = get_value(handle, prop, &v);
    if (rc != 0) return rc;
    if (v.kind != PropKind::UDim2) {
        fail(GuiScriptError::Type, prop + " is not a UDim2");
        return -static_cast<int32_t>(last_error_code_);
    }
    if (out) *out = v.u2;
    return 0;
}

// ---- Queries --------------------------------------------------------------

std::string GuiScriptHost::class_name(int32_t handle) {
    const uint32_t node = resolve_readable(handle, "gui_read");
    if (node == 0) return {};
    const GuiNode* n = runtime_->document().find(node);
    return n ? gui_class_name(n->cls) : std::string();
}

int32_t GuiScriptHost::child_count(int32_t handle) {
    const uint32_t node = resolve_readable(handle, "gui_read");
    if (node == 0) return -static_cast<int32_t>(last_error_code_);
    const GuiNode* n = runtime_->document().find(node);
    if (!n) return -static_cast<int32_t>(fail(GuiScriptError::InvalidHandle));
    ok();
    return static_cast<int32_t>(n->children.size());
}

int32_t GuiScriptHost::child(int32_t handle, int32_t index) {
    const uint32_t node = resolve_readable(handle, "gui_read");
    if (node == 0) return -static_cast<int32_t>(last_error_code_);
    const GuiNode* n = runtime_->document().find(node);
    if (!n) return -static_cast<int32_t>(fail(GuiScriptError::InvalidHandle));
    if (index < 0 || static_cast<size_t>(index) >= n->children.size()) {
        ok();
        return 0; // no such child
    }
    const int32_t h = alloc_node_handle(n->children[static_cast<size_t>(index)]);
    if (h == 0) return -static_cast<int32_t>(last_error_code_);
    ok();
    return h;
}

int32_t GuiScriptHost::find_child(int32_t handle, const std::string& name) {
    const uint32_t node = resolve_readable(handle, "gui_read");
    if (node == 0) return -static_cast<int32_t>(last_error_code_);
    const GuiNode* n = runtime_->document().find(node);
    if (!n) return -static_cast<int32_t>(fail(GuiScriptError::InvalidHandle));
    for (uint32_t cid : n->children) {
        const GuiNode* c = runtime_->document().find(cid);
        if (!c) continue;
        if (runtime_->document().get_string(cid, "Name", "") == name) {
            const int32_t h = alloc_node_handle(cid);
            if (h == 0) return -static_cast<int32_t>(last_error_code_);
            ok();
            return h;
        }
    }
    ok();
    return 0;
}

int32_t GuiScriptHost::parent_handle(int32_t handle) {
    const uint32_t node = resolve_readable(handle, "gui_read");
    if (node == 0) return -static_cast<int32_t>(last_error_code_);
    const GuiDocument& doc = runtime_->document();
    if (node == doc.root()) {
        ok();
        return 0;
    }
    const GuiNode* n = doc.find(node);
    if (!n) return -static_cast<int32_t>(fail(GuiScriptError::InvalidHandle));
    const int32_t h = alloc_node_handle(n->parent);
    if (h == 0) return -static_cast<int32_t>(last_error_code_);
    ok();
    return h;
}

// ---- Events ---------------------------------------------------------------

bool GuiScriptHost::is_valid_event_name(const std::string& name) {
    static const char* kEvents[] = {"activated", "mouse_entered", "mouse_left", "mouse_down", "mouse_up",
                                    "focus_gained", "focus_lost", "text_changed", "text_submitted", "scroll",
                                    "selection_changed", "canvas_position_changed", "property_changed",
                                    "destroying"};
    for (const char* e : kEvents) {
        if (name == e) return true;
    }
    return false;
}

int32_t GuiScriptHost::connect(int32_t handle, const std::string& event) {
    const uint32_t node = resolve_readable(handle, "gui_events");
    if (node == 0) return -static_cast<int32_t>(last_error_code_);
    if (!is_valid_event_name(event)) {
        fail(GuiScriptError::InvalidEvent, event);
        return -static_cast<int32_t>(last_error_code_);
    }
    if (live_listeners() >= limits_.max_listeners_per_script) {
        fail(GuiScriptError::Limit, "maximum GUI listeners per script");
        return -static_cast<int32_t>(last_error_code_);
    }
    const int32_t h = alloc_slot(GuiScriptSlotKind::Connection);
    if (h == 0) {
        fail(GuiScriptError::Limit, "no free GUI handle slots");
        return -static_cast<int32_t>(last_error_code_);
    }
    Slot* s = resolve_slot(h, GuiScriptSlotKind::Connection);
    s->conn_node = node;
    s->event = event;
    ok();
    return h;
}

int32_t GuiScriptHost::disconnect(int32_t conn_handle) {
    if (!resolve_slot(conn_handle, GuiScriptSlotKind::Connection)) {
        fail(GuiScriptError::InvalidHandle, "connection handle");
        return -static_cast<int32_t>(last_error_code_);
    }
    release_slot(conn_handle);
    ok();
    return 0;
}

void GuiScriptHost::deliver_event(const GuiEvent& ev) {
    if (!runtime_ || ev.node_id == 0) return;
    for (size_t i = 1; i < slots_.size(); ++i) {
        Slot& s = slots_[i];
        if (s.kind != GuiScriptSlotKind::Connection) continue;
        if (s.conn_node != ev.node_id || s.event != ev.name) continue;
        if (events_this_tick_ >= limits_.events_per_script_per_tick) {
            ++dropped_events_;
            continue;
        }
        GuiScriptEvent se;
        const auto nh = node_handles_.find(ev.node_id);
        se.handle = (nh != node_handles_.end()) ? nh->second : 0;
        se.name = ev.name;
        se.button = ev.button;
        se.x = ev.x;
        se.y = ev.y;
        se.scroll_delta = ev.scroll_delta;
        se.text = ev.text;
        se.property = ev.property;
        se.tick = tick_;
        if (pending_events_.size() >= kMaxPendingEvents) {
            pending_events_.erase(pending_events_.begin());
            ++dropped_events_;
        }
        pending_events_.push_back(std::move(se));
        ++events_this_tick_;
    }
}

bool GuiScriptHost::pop_event(GuiScriptEvent& out) {
    if (pending_events_.empty()) return false;
    out = std::move(pending_events_.front());
    pending_events_.erase(pending_events_.begin());
    return true;
}

void GuiScriptHost::begin_tick(int64_t tick) {
    tick_ = tick;
    mutations_this_tick_ = 0;
    events_this_tick_ = 0;
}

// ---- Focus ----------------------------------------------------------------

int32_t GuiScriptHost::capture_focus(int32_t handle) {
    if (!check_cap("gui_focus")) return -static_cast<int32_t>(last_error_code_);
    const uint32_t node = resolve_readable(handle, nullptr);
    if (node == 0) return -static_cast<int32_t>(last_error_code_);
    const GuiNode* n = runtime_->document().find(node);
    if (!n || n->cls != GuiClass::TextBox) {
        fail(GuiScriptError::InvalidArg, "only TextBox nodes can take focus");
        return -static_cast<int32_t>(last_error_code_);
    }
    runtime_->focus_node(node);
    ok();
    return 0;
}

int32_t GuiScriptHost::release_focus(int32_t handle) {
    if (!check_cap("gui_focus")) return -static_cast<int32_t>(last_error_code_);
    const uint32_t node = resolve_readable(handle, nullptr);
    if (node == 0) return -static_cast<int32_t>(last_error_code_);
    if (runtime_->focused() == node) runtime_->key_escape();
    ok();
    return 0;
}

int32_t GuiScriptHost::is_focused(int32_t handle, bool* out) {
    const uint32_t node = resolve_readable(handle, nullptr);
    if (node == 0) return -static_cast<int32_t>(last_error_code_);
    if (out) *out = runtime_->is_focused(node);
    ok();
    return 0;
}

// ---- Tweens ---------------------------------------------------------------

GuiValue GuiScriptHost::lerp_value(const GuiValue& a, const GuiValue& b, float t) {
    GuiValue r = a;
    switch (a.kind) {
        case PropKind::Number:
            r.n = a.n + (b.n - a.n) * static_cast<double>(t);
            break;
        case PropKind::Color3:
            r.color.r = a.color.r + (b.color.r - a.color.r) * t;
            r.color.g = a.color.g + (b.color.g - a.color.g) * t;
            r.color.b = a.color.b + (b.color.b - a.color.b) * t;
            break;
        case PropKind::Vector2:
            r.v2.x = a.v2.x + (b.v2.x - a.v2.x) * t;
            r.v2.y = a.v2.y + (b.v2.y - a.v2.y) * t;
            break;
        case PropKind::UDim:
            r.u.scale = a.u.scale + (b.u.scale - a.u.scale) * t;
            r.u.offset = a.u.offset + (b.u.offset - a.u.offset) * t;
            break;
        case PropKind::UDim2:
            r.u2.x.scale = a.u2.x.scale + (b.u2.x.scale - a.u2.x.scale) * t;
            r.u2.x.offset = a.u2.x.offset + (b.u2.x.offset - a.u2.x.offset) * t;
            r.u2.y.scale = a.u2.y.scale + (b.u2.y.scale - a.u2.y.scale) * t;
            r.u2.y.offset = a.u2.y.offset + (b.u2.y.offset - a.u2.y.offset) * t;
            break;
        default:
            r = b;
            break;
    }
    return r;
}

int32_t GuiScriptHost::tween_value(int32_t handle, const std::string& prop, const GuiValue& target, double duration) {
    const uint32_t node = resolve_owned(handle, "gui_write");
    if (node == 0) return -static_cast<int32_t>(last_error_code_);
    if (!check_cap("gui_tween")) return -static_cast<int32_t>(last_error_code_);
    if (!std::isfinite(duration) || duration < 0.0) {
        fail(GuiScriptError::InvalidArg, "tween duration must be a finite non-negative number");
        return -static_cast<int32_t>(last_error_code_);
    }
    GuiDocument& doc = runtime_->document();
    const GuiNode* n = doc.find(node);
    if (!n || gui_property_id(n->cls, prop) == 0) {
        fail(GuiScriptError::UnknownProperty, prop);
        return -static_cast<int32_t>(last_error_code_);
    }
    const GuiValue from = doc.get_property(node, prop);
    if (!prop_tweenable(from.kind)) {
        fail(GuiScriptError::Type, prop + " cannot be tweened");
        return -static_cast<int32_t>(last_error_code_);
    }
    if (target.kind != from.kind) {
        fail(GuiScriptError::Type, prop + " type mismatch");
        return -static_cast<int32_t>(last_error_code_);
    }
    // Validate and normalise the target through the document, then restore.
    const bool had = n->props.count(prop) != 0;
    std::string err;
    if (!doc.set_property(node, prop, target, &err)) {
        fail(gui_script_error_from_string(err), err);
        return -static_cast<int32_t>(last_error_code_);
    }
    const GuiValue to = doc.get_property(node, prop);
    if (!doc.set_property(node, prop, from, nullptr)) {
        // Should not happen (the old value was valid); keep going with what we have.
    }
    (void)had;
    runtime_->mark_dirty();
    if (duration == 0.0) {
        doc.set_property(node, prop, to, nullptr);
        runtime_->mark_dirty();
        ok();
        return 0;
    }
    if (active_tweens() >= limits_.max_tweens_per_script) {
        fail(GuiScriptError::Limit, "maximum active GUI tweens per script");
        return -static_cast<int32_t>(last_error_code_);
    }
    // Replace an existing tween on the same (node, property).
    for (Tween& t : tweens_) {
        if (t.active && t.node_id == node && t.prop == prop) t.active = false;
    }
    Tween t;
    t.node_id = node;
    t.prop = prop;
    t.kind = from.kind;
    t.from = from;
    t.to = to;
    t.elapsed = 0.0;
    t.duration = duration;
    t.active = true;
    tweens_.push_back(std::move(t));
    ok();
    return 0;
}

int32_t GuiScriptHost::tween_number(int32_t handle, const std::string& prop, double target, double duration) {
    return tween_value(handle, prop, GuiValue::make_number(target), duration);
}

int32_t GuiScriptHost::tween_color(int32_t handle, const std::string& prop, GuiColor3 target, double duration) {
    return tween_value(handle, prop, GuiValue::make_color(target), duration);
}

void GuiScriptHost::advance(double dt_seconds) {
    if (!runtime_ || tweens_.empty()) return;
    if (!std::isfinite(dt_seconds) || dt_seconds < 0.0) dt_seconds = 0.0;
    GuiDocument& doc = runtime_->document();
    bool changed = false;
    for (Tween& t : tweens_) {
        if (!t.active) continue;
        if (!doc.has(t.node_id)) {
            t.active = false;
            continue;
        }
        t.elapsed += dt_seconds;
        float u = t.duration > 0.0 ? static_cast<float>(std::clamp(t.elapsed / t.duration, 0.0, 1.0)) : 1.0f;
        GuiValue val;
        if (u >= 1.0f) {
            val = t.to;
            t.active = false;
        } else {
            val = lerp_value(t.from, t.to, u);
        }
        if (doc.set_property(t.node_id, t.prop, val, nullptr)) changed = true;
    }
    tweens_.erase(std::remove_if(tweens_.begin(), tweens_.end(), [](const Tween& t) { return !t.active; }),
                  tweens_.end());
    if (changed) runtime_->mark_dirty();
}

} // namespace crumblt::gui
