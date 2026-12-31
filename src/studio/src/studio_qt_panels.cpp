#include "studio_qt_window.hpp"
#include "studio_qt_code_editor.hpp"
#include "studio_qt_gui_preview.hpp"

#include <QAbstractItemView>
#include <QAction>
#include <QCheckBox>
#include <QColor>
#include <QColorDialog>
#include <QComboBox>
#include <QDockWidget>
#include <QDir>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QFontMetricsF>
#include <QFormLayout>
#include <QGridLayout>
#include <QHash>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLayout>
#include <QLayoutItem>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QRegularExpression>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStatusBar>
#include <QStyle>
#include <QTabBar>
#include <QTabWidget>
#include <QTextEdit>
#include <QTimer>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QVBoxLayout>

#include "crumblt/core/aa_gl.hpp"
#include "crumblt/core/avatar_animation.hpp"
#include "crumblt/core/avatar_render.hpp"
#include "crumblt/core/capabilities.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <unordered_set>

namespace {

const char* const kServiceList[5] = {
    "Workspace", "Lighting", "ServerScriptStorage", "ServerStorage", "ReplicatedStorage"
};

QString qs(const std::string& s) { return QString::fromStdString(s); }

int lineNumberFromMessage(const QString& raw) {
    static const QRegularExpression re(QStringLiteral("(?:line\\s*|stdin:)(\\d+)"),
                                       QRegularExpression::CaseInsensitiveOption);
    const auto m = re.match(raw);
    return m.hasMatch() ? m.captured(1).toInt() : 0;
}

QString blockedScriptCapability(const std::string& source, const std::string& runtime,
                                const std::unordered_set<std::string>& allowed) {
    std::vector<std::string> used;
    if (runtime == "luau") {
        static const QRegularExpression re(QStringLiteral("env\\.([A-Za-z_][A-Za-z0-9_]*)"));
        auto it = re.globalMatch(QString::fromStdString(source));
        while (it.hasNext()) used.push_back(it.next().captured(1).toStdString());
    } else {
        static const QRegularExpression re(QStringLiteral("\\(import\\s+\"env\"\\s+\"([^\"]+)\""));
        auto it = re.globalMatch(QString::fromStdString(source));
        while (it.hasNext()) used.push_back(it.next().captured(1).toStdString());
    }
    for (const std::string& name : used) {
        if (!crumblt::capabilities::find_capability(name)) continue;
        if (name.rfind("gui_", 0) == 0 || name == "api_version") continue;
        if (allowed.count(name) == 0) return qs(name);
    }
    return QString();
}
std::string ss(const QString& s) { return s.toStdString(); }

QString scriptTabTitle(const crumblt::Registry& registry, entt::entity entity) {
    const auto* script = registry.valid(entity) ? registry.try_get<crumblt::ecs::Script>(entity) : nullptr;
    const std::string name = crumblt::studio_scene::entity_display_name(registry, entity);
    return QStringLiteral("%1 Editor - %2")
        .arg(script && script->is_module ? QStringLiteral("ModuleScript") : QStringLiteral("Script"), qs(name));
}

QString accentColorForLevel(int level) {
    switch (level) {
        case 1: return QStringLiteral("#F2F2F4"); // output
        case 2: return QStringLiteral("#F0B54A"); // warn
        case 3: return QStringLiteral("#FF6B72"); // error
        default: return QStringLiteral("#9A9AA5"); // info
    }
}

QString serviceChoiceLabel(const std::string& canon) {
    if (canon == "Workspace") return QStringLiteral("World (Workspace)");
    if (canon == "Lighting") return QStringLiteral("Atmosphere (Lighting)");
    if (canon == "ServerScriptStorage") return QStringLiteral("ServerModules (ServerScriptStorage)");
    if (canon == "ServerStorage") return QStringLiteral("ServerVault (ServerStorage)");
    if (canon == "ReplicatedStorage") return QStringLiteral("Shared (ReplicatedStorage)");
    return qs(canon);
}

QString postFxLabel(const std::string& kind) {
    if (kind == "colorgrade") return QStringLiteral("Color Grade");
    if (kind == "vignette") return QStringLiteral("Vignette");
    if (kind == "grayscale") return QStringLiteral("Grayscale");
    if (kind == "invert") return QStringLiteral("Invert");
    if (kind == "fog") return QStringLiteral("Fog");
    return qs(kind);
}

bool feedbackIsBad(const QString& text) {
    return text.contains(QLatin1String("failed"), Qt::CaseInsensitive) ||
           text.contains(QLatin1String("Invalid"), Qt::CaseInsensitive) ||
           text.contains(QLatin1String("blocked"), Qt::CaseInsensitive);
}

void styleFeedback(QLabel* label, const QString& text) {
    if (!label) return;
    if (text.isEmpty()) {
        label->clear();
        label->hide();
        return;
    }
    label->setStyleSheet(feedbackIsBad(text) ? QStringLiteral("color: #FF6B72; font-size: 11px;")
                                             : QStringLiteral("color: #64E08A; font-size: 11px;"));
    label->setText(text);
    label->show();
}

void clearLayout(QLayout* layout) {
    if (!layout) return;
    while (QLayoutItem* item = layout->takeAt(0)) {
        if (QWidget* w = item->widget()) w->deleteLater();
        if (QLayout* child = item->layout()) {
            clearLayout(child);
            child->deleteLater();
        }
        delete item;
    }
}

QLabel* makeSectionTitle(const QString& text, QWidget* parent) {
    auto* lbl = new QLabel(text, parent);
    lbl->setObjectName(QStringLiteral("sectionTitle"));
    return lbl;
}

QFrame* addCard(QVBoxLayout* parent, const QString& title, const QString& hint = {}) {
    auto* card = new QFrame(parent->parentWidget());
    card->setObjectName(QStringLiteral("card"));
    auto* cl = new QVBoxLayout(card);
    cl->setContentsMargins(12, 10, 12, 12);
    cl->setSpacing(7);
    auto* t = new QLabel(title, card);
    t->setObjectName(QStringLiteral("cardTitle"));
    cl->addWidget(t);
    if (!hint.isEmpty()) {
        auto* h = new QLabel(hint, card);
        h->setObjectName(QStringLiteral("cardHint"));
        h->setWordWrap(true);
        cl->addWidget(h);
    }
    parent->addWidget(card);
    return card;
}

QVBoxLayout* cardBody(QFrame* card) {
    return qobject_cast<QVBoxLayout*>(card->layout());
}

QFormLayout* addForm(QVBoxLayout* cardLayout, QWidget* parent) {
    auto* form = new QFormLayout();
    form->setContentsMargins(0, 2, 0, 0);
    form->setHorizontalSpacing(8);
    form->setVerticalSpacing(7);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    cardLayout->addLayout(form);
    (void)parent;
    return form;
}

QDoubleSpinBox* makeDoubleSpin(double value, double minV, double maxV, double step, int decimals,
                               const QString& prefix = {}, QWidget* parent = nullptr) {
    auto* spin = new QDoubleSpinBox(parent);
    spin->setDecimals(decimals);
    spin->setRange(minV, maxV);
    spin->setSingleStep(step);
    spin->setValue(std::clamp(value, minV, maxV));
    spin->setKeyboardTracking(false);
    if (!prefix.isEmpty()) spin->setPrefix(prefix);
    spin->setMinimumWidth(52);
    spin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    return spin;
}

QWidget* makeVec3Editor(QWidget* parent, double step, const QString& prefixX,
                        std::function<crumblt::math::Vec3()> read,
                        std::function<void(const crumblt::math::Vec3&)> write) {
    auto* w = new QWidget(parent);
    auto* lay = new QHBoxLayout(w);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(4);
    const crumblt::math::Vec3 v = read();
    QDoubleSpinBox* sx = makeDoubleSpin(v.x, -100000.0, 100000.0, step, 3, prefixX + QStringLiteral("X "), w);
    QDoubleSpinBox* sy = makeDoubleSpin(v.y, -100000.0, 100000.0, step, 3, QStringLiteral("Y "), w);
    QDoubleSpinBox* sz = makeDoubleSpin(v.z, -100000.0, 100000.0, step, 3, QStringLiteral("Z "), w);
    for (QDoubleSpinBox* s : {sx, sy, sz}) {
        s->setParent(w);
        lay->addWidget(s, 1);
    }
    auto apply = [sx, sy, sz, write]() {
        write(crumblt::math::Vec3(static_cast<float>(sx->value()),
                                  static_cast<float>(sy->value()),
                                  static_cast<float>(sz->value())));
    };
    for (QDoubleSpinBox* s : {sx, sy, sz}) QObject::connect(s, &QDoubleSpinBox::valueChanged, w, [apply](double) { apply(); });
    return w;
}

QWidget* makeColorEditor(QWidget* parent, const crumblt::math::Vec3& initial,
                         std::function<void(const crumblt::math::Vec3&)> write,
                         QDoubleSpinBox*& outX, QDoubleSpinBox*& outY, QDoubleSpinBox*& outZ,
                         QPushButton*& outPick) {
    auto* w = new QWidget(parent);
    auto* lay = new QHBoxLayout(w);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(4);
    QDoubleSpinBox* sx = makeDoubleSpin(initial.x, 0.0, 1.0, 0.02, 3, QStringLiteral("R "), w);
    QDoubleSpinBox* sy = makeDoubleSpin(initial.y, 0.0, 1.0, 0.02, 3, QStringLiteral("G "), w);
    QDoubleSpinBox* sz = makeDoubleSpin(initial.z, 0.0, 1.0, 0.02, 3, QStringLiteral("B "), w);
    auto* pick = new QPushButton(QStringLiteral("Pick"), w);
    pick->setFixedWidth(48);
    pick->setToolTip(QStringLiteral("Open the colour picker"));
    lay->addWidget(sx, 1);
    lay->addWidget(sy, 1);
    lay->addWidget(sz, 1);
    lay->addWidget(pick);
    outX = sx; outY = sy; outZ = sz; outPick = pick;
    auto apply = [sx, sy, sz, write]() {
        write(crumblt::math::Vec3(static_cast<float>(sx->value()),
                                  static_cast<float>(sy->value()),
                                  static_cast<float>(sz->value())));
    };
    auto choose = [sx, sy, sz, pick, apply]() {
        QColor cur = QColor::fromRgbF(static_cast<float>(sx->value()),
                                      static_cast<float>(sy->value()),
                                      static_cast<float>(sz->value()));
        const QColor picked = QColorDialog::getColor(cur, pick, QStringLiteral("Choose Color"));
        if (!picked.isValid()) return;
        const QSignalBlocker bx(sx);
        const QSignalBlocker by(sy);
        const QSignalBlocker bz(sz);
        sx->setValue(picked.redF());
        sy->setValue(picked.greenF());
        sz->setValue(picked.blueF());
        apply();
    };
    for (QDoubleSpinBox* s : {sx, sy, sz}) QObject::connect(s, &QDoubleSpinBox::valueChanged, w, [apply](double) { apply(); });
    QObject::connect(pick, &QPushButton::clicked, w, [choose]() { choose(); });
    return w;
}

struct ServiceStats {
    size_t entities{0};
    size_t scripts{0};
    size_t avatars{0};
};

ServiceStats serviceStats(const crumblt::Registry& reg, const std::string& svc) {
    ServiceStats st;
    std::unordered_set<uint32_t> seen;
    auto consider = [&](entt::entity e) {
        const uint32_t id = static_cast<uint32_t>(e);
        if (seen.count(id)) return;
        if (!reg.try_get<const crumblt::ecs::Transform>(e) && !reg.try_get<const crumblt::ecs::Placement>(e)) return;
        if (entity_service(reg, e) != svc) return;
        seen.insert(id);
        ++st.entities;
        if (reg.try_get<const crumblt::ecs::Script>(e)) ++st.scripts;
        if (reg.try_get<const crumblt::ecs::Avatar>(e)) ++st.avatars;
    };
    for (auto e : reg.view<const crumblt::ecs::Transform>()) consider(e);
    for (auto e : reg.view<const crumblt::ecs::Name>()) consider(e);
    return st;
}

std::vector<entt::entity> collectSceneEntities(const crumblt::Registry& reg) {
    std::vector<entt::entity> out;
    std::unordered_set<uint32_t> seen;
    for (auto e : reg.view<const crumblt::ecs::Transform>()) {
        if (seen.insert(static_cast<uint32_t>(e)).second) out.push_back(e);
    }
    for (auto e : reg.view<const crumblt::ecs::Name>()) {
        if (reg.try_get<const crumblt::ecs::Transform>(e)) continue;
        if (!reg.try_get<const crumblt::ecs::Placement>(e)) continue;
        if (seen.insert(static_cast<uint32_t>(e)).second) out.push_back(e);
    }
    return out;
}

std::vector<entt::entity> serviceChildren(const crumblt::Registry& reg,
                                          const std::vector<entt::entity>& all,
                                          uint32_t parentId, bool rootOnly, const std::string& svc) {
    std::vector<entt::entity> out;
    for (entt::entity e : all) {
        if (entity_service(reg, e) != svc) continue;
        const auto* pl = reg.try_get<const crumblt::ecs::Placement>(e);
        const bool hasParent = pl && pl->has_parent;
        if (rootOnly) {
            if (!hasParent) out.push_back(e);
        } else if (hasParent && pl->parent_id == parentId) {
            out.push_back(e);
        }
    }
    std::sort(out.begin(), out.end(), [](entt::entity a, entt::entity b) {
        return static_cast<uint32_t>(a) < static_cast<uint32_t>(b);
    });
    return out;
}

bool classOwnsComponent(crumblt::ecs::EntityClass c, const std::string& cname) {
    const auto& info = crumblt::ecs::entity_class_info(c);
    if (cname == "Transform") return info.has_transform;
    if (cname == "Mesh") return info.has_mesh;
    if (cname == "BoxCollider") return info.has_collider;
    if (cname == "Script") return info.has_script;
    if (cname == "SunField") return info.has_sun;
    if (cname == "PostEffect") return info.has_post;
    if (cname == "Light") return info.has_light;
    if (cname == "Avatar") return info.has_avatar;
    return false;
}

void* componentPtr(crumblt::Registry& reg, entt::entity e, const std::string& cname) {
    using namespace crumblt::ecs;
    if (cname == "Transform") return reg.try_get<Transform>(e);
    if (cname == "Mesh") return reg.try_get<Mesh>(e);
    if (cname == "Avatar") return reg.try_get<Avatar>(e);
    if (cname == "Script") return reg.try_get<Script>(e);
    if (cname == "BoxCollider") return reg.try_get<BoxCollider>(e);
    if (cname == "UgcOwner") return reg.try_get<UgcOwner>(e);
    if (cname == "SunField") return reg.try_get<SunField>(e);
    if (cname == "PostEffect") return reg.try_get<PostEffect>(e);
    if (cname == "Light") return reg.try_get<Light>(e);
    return nullptr;
}

} // namespace

// ---------------------------------------------------------------------------
// Selection and scene callbacks
// ---------------------------------------------------------------------------
void StudioWindow::selectEntity(entt::entity entity, bool revealInTree) {
    if (entity != entt::null && !registry.valid(entity)) entity = entt::null;
    selected_entity = entity;
    project.selected_service.clear();
    project.atmosphere_selected = false;
    if (hierarchy_) {
        hierarchy_updating_ = true;
        QTreeWidgetItem* found = nullptr;
        if (selected_entity != entt::null) {
            const QVariant target = QVariant::fromValue<qulonglong>(static_cast<qulonglong>(static_cast<uint32_t>(selected_entity)));
            for (QTreeWidgetItemIterator it(hierarchy_); *it; ++it) {
                QTreeWidgetItem* item = *it;
                if (item->data(0, Qt::UserRole + 1).toString() == QLatin1String("entity") &&
                    item->data(0, Qt::UserRole) == target) {
                    found = item;
                    break;
                }
            }
        }
        if (found) {
            if (revealInTree) {
                for (QTreeWidgetItem* p = found->parent(); p; p = p->parent()) p->setExpanded(true);
            }
            hierarchy_->setCurrentItem(found);
        } else {
            hierarchy_->clearSelection();
        }
        hierarchy_updating_ = false;
    }
    refreshInspector();
    syncActionStates();
    if (viewport_) viewport_->update();
}

void StudioWindow::selectService(const std::string& service, bool revealInTree) {
    const std::string canon = crumblt::ecs::canonical_service_name(service);
    selected_entity = entt::null;
    project.selected_service = canon;
    project.atmosphere_selected = (canon == "Lighting");
    if (hierarchy_) {
        hierarchy_updating_ = true;
        QTreeWidgetItem* found = nullptr;
        for (QTreeWidgetItemIterator it(hierarchy_); *it; ++it) {
            QTreeWidgetItem* item = *it;
            if (item->data(0, Qt::UserRole + 1).toString() == QLatin1String("service") &&
                item->data(0, Qt::UserRole).toString() == qs(canon)) {
                found = item;
                break;
            }
        }
        if (found) {
            if (revealInTree) found->setExpanded(true);
            hierarchy_->setCurrentItem(found);
        } else {
            hierarchy_->clearSelection();
        }
        hierarchy_updating_ = false;
    }
    refreshInspector();
    syncActionStates();
    if (viewport_) viewport_->update();
}

void StudioWindow::clearSelection() {
    selected_entity = entt::null;
    project.selected_service.clear();
    project.atmosphere_selected = false;
    if (hierarchy_) {
        hierarchy_updating_ = true;
        hierarchy_->clearSelection();
        hierarchy_updating_ = false;
    }
    refreshInspector();
    syncActionStates();
    if (viewport_) viewport_->update();
}

void StudioWindow::markDirty(const std::string& status) {
    project.dirty = true;
    if (!status.empty()) project.status_message = status;
    updateWindowTitle();
}

void StudioWindow::setStatus(const std::string& message) {
    project.status_message = message;
    if (statusBar()) statusBar()->showMessage(qs(message), 6000);
}

void StudioWindow::afterSceneChanged(bool structureChanged, bool refreshInspectorNow) {
    if (selected_entity != entt::null && !registry.valid(selected_entity)) {
        selected_entity = entt::null;
    }
    if (selected_entity == entt::null && !project.selected_service.empty() &&
        !crumblt::ecs::is_known_service_name(project.selected_service)) {
        project.selected_service.clear();
        project.atmosphere_selected = false;
    }
    if (edit_script_entity_ != entt::null &&
        (!registry.valid(edit_script_entity_) || !registry.try_get<crumblt::ecs::Script>(edit_script_entity_))) {
        edit_script_entity_ = entt::null;
    }
    if (structureChanged) refreshHierarchy();
    if (refreshInspectorNow) refreshInspector();
    syncActionStates();
    updateWindowTitle();
    if (viewport_) viewport_->update();
}

int StudioWindow::findScriptTab(entt::entity entity) const {
    if (entity == entt::null) return -1;
    for (size_t i = 0; i < script_tabs_.size(); ++i) {
        if (script_tabs_[i].entity == entity) return static_cast<int>(i);
    }
    return -1;
}

void StudioWindow::openScriptEditor(entt::entity entity) {
    if (entity == entt::null || !registry.valid(entity) || !registry.try_get<crumblt::ecs::Script>(entity)) return;
    if (!tabs_) return;

    const int existing = findScriptTab(entity);
    if (existing >= 0) {
        if (QWidget* page = script_tabs_[static_cast<size_t>(existing)].page) tabs_->setCurrentWidget(page);
        refreshScriptEditor();
        if (script_tabs_[static_cast<size_t>(existing)].edit && !session.is_playing.load()) {
            script_tabs_[static_cast<size_t>(existing)].edit->setFocus();
        }
        return;
    }

    // One page per script: header with Help, warning, code editor, action row
    // and a friendly feedback area with a matching Help link.
    ScriptTab tab;
    tab.entity = entity;
    tab.page = new QWidget(tabs_);
    tab.page->setObjectName(QStringLiteral("scriptTabPage"));
    auto* lay = new QVBoxLayout(tab.page);
    lay->setContentsMargins(8, 8, 8, 8);
    lay->setSpacing(6);

    auto* header_row = new QHBoxLayout();
    header_row->setSpacing(6);
    tab.header = new QLabel(tab.page);
    tab.header->setObjectName(QStringLiteral("entityMeta"));
    tab.header->setWordWrap(true);
    tab.header->setTextInteractionFlags(Qt::TextSelectableByMouse);
    header_row->addWidget(tab.header, 1);
    tab.header_help_btn = new QPushButton(QStringLiteral("?"), tab.page);
    tab.header_help_btn->setObjectName(QStringLiteral("scriptHelpButton"));
    tab.header_help_btn->setFixedWidth(26);
    tab.header_help_btn->setToolTip(QStringLiteral("Open Help: Scripting basics"));
    header_row->addWidget(tab.header_help_btn, 0, Qt::AlignTop);
    lay->addLayout(header_row);
    connect(tab.header_help_btn, &QPushButton::clicked, this, [this]() {
        openHelp(QStringLiteral("scripting-basics"));
    });

    tab.warning = new QLabel(tab.page);
    tab.warning->setObjectName(QStringLiteral("warningText"));
    tab.warning->setWordWrap(true);
    tab.warning->hide();
    lay->addWidget(tab.warning);

    auto* code = new ScriptCodeEditor(tab.page);
    code->setObjectName(QStringLiteral("scriptEdit"));
    tab.edit = code;
    lay->addWidget(code, 1);

    auto* btns = new QHBoxLayout();
    btns->setSpacing(6);
    tab.run_btn = new QPushButton(QStringLiteral("Run / Reload"), tab.page);
    tab.run_btn->setObjectName(QStringLiteral("scriptRunButton"));
    tab.run_btn->setToolTip(QStringLiteral("Save, check, and run this script in Play Mode"));
    tab.run_btn->setStyleSheet(QStringLiteral(
        "QPushButton { background: #B82630; border: 1px solid #E63946; border-radius: 2px; "
        "padding: 5px 12px; color: #FFFFFF; font-weight: 600; } "
        "QPushButton:hover { background: #D32F3B; } QPushButton:disabled { background: #2A1A1C; color: #6A5558; }"));
    tab.stop_btn = new QPushButton(QStringLiteral("Stop"), tab.page);
    tab.stop_btn->setObjectName(QStringLiteral("scriptStopButton"));
    tab.stop_btn->setToolTip(QStringLiteral("Stop Play Mode"));
    tab.save_btn = new QPushButton(QStringLiteral("Save to Module"), tab.page);
    tab.save_btn->setObjectName(QStringLiteral("scriptSaveButton"));
    tab.validate_btn = new QPushButton(QStringLiteral("Validate"), tab.page);
    tab.validate_btn->setObjectName(QStringLiteral("scriptValidateButton"));
    tab.reload_btn = new QPushButton(QStringLiteral("Reload from Module"), tab.page);
    tab.reload_btn->setObjectName(QStringLiteral("scriptReloadButton"));
    btns->addWidget(tab.run_btn);
    btns->addWidget(tab.stop_btn);
    btns->addStretch(1);
    btns->addWidget(tab.save_btn);
    btns->addWidget(tab.validate_btn);
    btns->addWidget(tab.reload_btn);
    lay->addLayout(btns);

    auto* feedback_row = new QHBoxLayout();
    feedback_row->setSpacing(6);
    tab.feedback_label = new QLabel(tab.page);
    tab.feedback_label->setWordWrap(true);
    tab.feedback_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    feedback_row->addWidget(tab.feedback_label, 1);
    tab.feedback_help_btn = new QPushButton(QStringLiteral("What does this mean?"), tab.page);
    tab.feedback_help_btn->setObjectName(QStringLiteral("scriptErrorHelpButton"));
    tab.feedback_help_btn->hide();
    feedback_row->addWidget(tab.feedback_help_btn, 0, Qt::AlignTop);
    lay->addLayout(feedback_row);

    QWidget* page = tab.page;
    script_tabs_.push_back(tab);

    connect(tab.run_btn, &QPushButton::clicked, this, [this, page]() {
        tabs_->setCurrentWidget(page);
        runActiveScript();
    });
    connect(tab.stop_btn, &QPushButton::clicked, this, [this, page]() {
        tabs_->setCurrentWidget(page);
        if (session.is_playing.load()) stopPlay();
    });
    connect(tab.save_btn, &QPushButton::clicked, this, [this, page]() {
        tabs_->setCurrentWidget(page);
        applyScriptAction(QStringLiteral("save"));
    });
    connect(tab.validate_btn, &QPushButton::clicked, this, [this, page]() {
        tabs_->setCurrentWidget(page);
        applyScriptAction(QStringLiteral("validate"));
    });
    connect(tab.reload_btn, &QPushButton::clicked, this, [this, page]() {
        tabs_->setCurrentWidget(page);
        applyScriptAction(QStringLiteral("reload"));
    });
    connect(tab.feedback_help_btn, &QPushButton::clicked, this, [this, entity]() {
        const int idx = findScriptTab(entity);
        QString topic = QStringLiteral("scripting-basics");
        if (idx >= 0 && !script_tabs_[static_cast<size_t>(idx)].feedback_topic.isEmpty())
            topic = script_tabs_[static_cast<size_t>(idx)].feedback_topic;
        openHelp(topic);
    });
    connect(code, &QPlainTextEdit::textChanged, this, [this, code, entity]() {
        if (script_updating_ || session.is_playing.load()) return;
        if (!registry.valid(entity)) return;
        auto* script = registry.try_get<crumblt::ecs::Script>(entity);
        if (!script) return;
        const std::string text = ss(code->toPlainText());
        if (script->script_source == text) return;
        script->script_source = text;
        markDirty();
        updateWindowTitle();
    });

    // Remove the empty-state page once a real script editor opens.
    if (script_home_page_) {
        const int home_idx = tabs_->indexOf(script_home_page_);
        if (home_idx >= 0) {
            QWidget* old = script_home_page_;
            { const QSignalBlocker blocker(tabs_); tabs_->removeTab(home_idx); }
            script_home_page_ = nullptr;
            old->deleteLater();
        }
    }
    const int index = tabs_->addTab(page, scriptTabTitle(registry, entity));
    tabs_->setCurrentIndex(index);
    refreshScriptEditor();
    if (code && !session.is_playing.load()) code->setFocus();
}

void StudioWindow::showScriptHome() {
    if (!tabs_) return;
    if (script_home_page_) {
        tabs_->setCurrentWidget(script_home_page_);
        return;
    }
    auto* page = new QWidget(tabs_);
    page->setObjectName(QStringLiteral("scriptHomePage"));
    auto* lay = new QVBoxLayout(page);
    lay->setContentsMargins(12, 12, 12, 12);
    lay->setSpacing(8);

    auto* top = new QHBoxLayout();
    auto* title = new QLabel(QStringLiteral("SCRIPTING IDE"), page);
    title->setObjectName(QStringLiteral("viewportTitle"));
    top->addWidget(title);
    top->addStretch(1);
    auto* help_btn = new QPushButton(QStringLiteral("?"), page);
    help_btn->setObjectName(QStringLiteral("scriptHomeHelpButton"));
    help_btn->setFixedWidth(26);
    help_btn->setToolTip(QStringLiteral("Open Help: Scripting basics"));
    top->addWidget(help_btn);
    lay->addLayout(top);
    connect(help_btn, &QPushButton::clicked, this, [this]() { openHelp(QStringLiteral("scripting-basics")); });

    lay->addStretch(1);
    auto* empty_title = new QLabel(QStringLiteral("No scripts yet"), page);
    empty_title->setAlignment(Qt::AlignCenter);
    empty_title->setStyleSheet(QStringLiteral("font-size: 18px; font-weight: 700; color: #F2F2F4;"));
    lay->addWidget(empty_title);
    auto* hint = new QLabel(QStringLiteral("Create your first script to run code in Play Mode. Press Open Help if you get stuck."), page);
    hint->setObjectName(QStringLiteral("cardHint"));
    hint->setAlignment(Qt::AlignCenter);
    hint->setWordWrap(true);
    lay->addWidget(hint);
    auto* row = new QHBoxLayout();
    row->addStretch(1);
    auto* new_btn = new QPushButton(QStringLiteral("New Script"), page);
    new_btn->setObjectName(QStringLiteral("scriptHomeNewButton"));
    new_btn->setStyleSheet(QStringLiteral(
        "QPushButton { background: #B82630; border: 1px solid #E63946; border-radius: 2px; "
        "padding: 6px 14px; color: #FFFFFF; font-weight: 600; } QPushButton:hover { background: #D32F3B; }"));
    auto* open_help = new QPushButton(QStringLiteral("Open Help"), page);
    open_help->setObjectName(QStringLiteral("scriptHomeHelpButton2"));
    row->addWidget(new_btn);
    row->addWidget(open_help);
    row->addStretch(1);
    lay->addLayout(row);
    lay->addStretch(1);

    connect(new_btn, &QPushButton::clicked, this, &StudioWindow::actionNewScript);
    connect(open_help, &QPushButton::clicked, this, [this]() { openHelp(QStringLiteral("scripting-basics")); });

    script_home_page_ = page;
    const int idx = tabs_->addTab(page, QStringLiteral("Scripting IDE"));
    tabs_->setCurrentIndex(idx);
}

void StudioWindow::openScriptingIde() {
    if (!tabs_) return;
    for (ScriptTab& tab : script_tabs_) {
        if (tab.page && tabs_->indexOf(tab.page) >= 0) {
            tabs_->setCurrentWidget(tab.page);
            if (tab.edit && !session.is_playing.load()) tab.edit->setFocus();
            return;
        }
    }
    for (auto entity : registry.view<const crumblt::ecs::Script>()) {
        if (registry.valid(entity)) {
            openScriptEditor(entity);
            return;
        }
    }
    showScriptHome();
}

void StudioWindow::actionNewScript() {
    if (session.is_playing.load()) {
        setStatus("Stop Play Mode before adding a script.");
        return;
    }
    QDialog dlg(this);
    dlg.setObjectName(QStringLiteral("newScriptDialog"));
    dlg.setWindowTitle(QStringLiteral("New Script"));
    dlg.setMinimumWidth(420);
    auto* lay = new QVBoxLayout(&dlg);
    auto* intro = new QLabel(QStringLiteral("Pick a language and where the script should run. Luau is recommended."), &dlg);
    intro->setWordWrap(true);
    lay->addWidget(intro);
    auto* form = new QFormLayout();
    form->setSpacing(8);

    auto* runtime = new QComboBox(&dlg);
    runtime->setObjectName(QStringLiteral("newScriptRuntime"));
    runtime->addItem(QStringLiteral("Luau (recommended)"), QStringLiteral("luau"));
    runtime->addItem(QStringLiteral("WASM (WAT text)"), QStringLiteral("wasm"));
    form->addRow(QStringLiteral("Language:"), runtime);

    auto* kind = new QComboBox(&dlg);
    kind->setObjectName(QStringLiteral("newScriptKind"));
    kind->addItem(QStringLiteral("Script (runs automatically)"), false);
    kind->addItem(QStringLiteral("ModuleScript (required by other scripts)"), true);
    form->addRow(QStringLiteral("Type:"), kind);

    auto* context = new QComboBox(&dlg);
    context->setObjectName(QStringLiteral("newScriptContext"));
    context->addItem(QStringLiteral("Server"), QStringLiteral("Server"));
    context->addItem(QStringLiteral("Client"), QStringLiteral("Client"));
    context->addItem(QStringLiteral("Replicated"), QStringLiteral("Replicated"));
    form->addRow(QStringLiteral("Runs on:"), context);

    auto* service = new QComboBox(&dlg);
    service->setObjectName(QStringLiteral("newScriptService"));
    const char* services[] = {"Workspace", "ServerScriptStorage", "ReplicatedStorage", "ServerStorage"};
    for (const char* svc : services) {
        service->addItem(qs(crumblt::ecs::service_display_name(svc)), qs(svc));
    }

    const bool valid_selection = selected_entity != entt::null && registry.valid(selected_entity);
    std::string sel_service;
    std::string parentLabel;
    if (valid_selection) {
        sel_service = entity_service(registry, selected_entity);
        parentLabel = crumblt::studio_scene::entity_display_name(registry, selected_entity);
        const int idx = service->findData(qs(sel_service));
        if (idx >= 0) service->setCurrentIndex(idx);
    }
    form->addRow(QStringLiteral("In service:"), service);

    auto* attach = new QCheckBox(QStringLiteral("Attach to selected entity: %1").arg(qs(parentLabel)), &dlg);
    attach->setObjectName(QStringLiteral("newScriptAttach"));
    attach->setEnabled(valid_selection);
    attach->setChecked(valid_selection);
    form->addRow(QString(), attach);
    lay->addLayout(form);

    auto* hint = new QLabel(QStringLiteral("You can move the script later by dragging it in the Hierarchy."), &dlg);
    hint->setObjectName(QStringLiteral("cardHint"));
    hint->setWordWrap(true);
    lay->addWidget(hint);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel | QDialogButtonBox::Ok, &dlg);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("Create Script"));
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    lay->addWidget(buttons);
    if (dlg.exec() != QDialog::Accepted) return;

    const std::string rt = ss(runtime->currentData().toString());
    const bool is_module = kind->currentData().toBool();
    const std::string ctx = is_module ? std::string("Server") : ss(context->currentData().toString());
    const std::string svc = ss(service->currentData().toString());
    const bool do_attach = attach->isChecked() && valid_selection;
    const uint32_t parentId = do_attach ? static_cast<uint32_t>(selected_entity) : 0;
    const std::string pLabel = do_attach ? parentLabel : std::string();
    entt::entity created = addScript(svc, rt, ctx, is_module, parentId, pLabel);
    if (created == entt::null) {
        QMessageBox::warning(this, QStringLiteral("New Script"),
                             QStringLiteral("The script could not be created. Try a different service or turn off Attach to selected entity."));
    }
}

void StudioWindow::runActiveScript() {
    if (edit_script_entity_ == entt::null || !registry.valid(edit_script_entity_) ||
        !registry.try_get<crumblt::ecs::Script>(edit_script_entity_)) {
        setStatus("No script tab is active.");
        return;
    }
    const int idx = findScriptTab(edit_script_entity_);
    if (idx < 0) return;
    ScriptTab& tab = script_tabs_[static_cast<size_t>(idx)];
    if (session.is_playing.load()) {
        crumblt::studio_play::queue_play_script_reload(session, registry);
        tab.feedback = QStringLiteral("Reloaded scripts in Play Mode.");
        tab.feedback_error = false;
        tab.feedback_topic.clear();
        if (auto* code = qobject_cast<ScriptCodeEditor*>(tab.edit)) code->clearErrorLine();
        refreshScriptEditor();
        return;
    }
    auto* script = registry.try_get<crumblt::ecs::Script>(edit_script_entity_);
    if (!script) return;
    const std::string modulePath = script->module_path;
    // 1) Save the current editor text so validation checks what is on screen.
    QString err;
    if (!writeScriptFile(modulePath, script->script_source, err)) {
        tab.feedback = friendlyError(err, QStringLiteral("scripting-basics"));
        tab.feedback_error = true;
        tab.feedback_topic = QStringLiteral("scripting-basics");
        refreshScriptEditor();
        return;
    }
    // 2) Block features the project does not allow before Play Mode starts.
    const QString blocked = blockedScriptCapability(script->script_source, script->runtime, console.script_capabilities);
    if (!blocked.isEmpty()) {
        tab.feedback = QStringLiteral("Run blocked: this script uses '%1', which is not allowed in this project.").arg(blocked);
        if (show_developer_details_) tab.feedback += QStringLiteral("\nDetails: capability '%1' is missing from scripts/script_manifest.json.").arg(blocked);
        tab.feedback_error = true;
        tab.feedback_topic = QStringLiteral("capabilities-limits");
        refreshScriptEditor();
        return;
    }
    // 3) Syntax / load check.
    ScriptModuleInfo info;
    if (!console.validate_script_file(modulePath, info, false, script->runtime)) {
        if (!info.luau_output.empty()) { console.drain_luau_output(info); syncConsole(); }
        const QString raw = qs(info.error);
        tab.feedback = friendlyError(raw, QStringLiteral("scripting-basics"));
        const bool cap = raw.contains(QStringLiteral("capabilit"), Qt::CaseInsensitive) ||
                         raw.contains(QStringLiteral("not allowed"), Qt::CaseInsensitive) ||
                         raw.contains(QStringLiteral("denied"), Qt::CaseInsensitive) ||
                         raw.contains(QStringLiteral("import"), Qt::CaseInsensitive);
        tab.feedback_topic = cap ? QStringLiteral("capabilities-limits") : QStringLiteral("scripting-basics");
        tab.feedback_error = true;
        if (auto* code = qobject_cast<ScriptCodeEditor*>(tab.edit)) {
            code->setErrorLine(lineNumberFromMessage(raw));
        }
        refreshScriptEditor();
        return;
    }
    console.script_modules[info.name] = info;
    if (!info.luau_output.empty()) { console.drain_luau_output(info); syncConsole(); }
    tab.feedback = QStringLiteral("Checked. Starting Play Mode...");
    tab.feedback_error = false;
    tab.feedback_topic.clear();
    if (auto* code = qobject_cast<ScriptCodeEditor*>(tab.edit)) code->clearErrorLine();
    refreshScriptEditor();
    startPlay();
}
void StudioWindow::closeScriptTab(int tabIndex) {
    if (!tabs_ || tabIndex <= 0 || tabIndex >= tabs_->count()) return; // Viewport tab is permanent.
    QWidget* page = tabs_->widget(tabIndex);
    if (!page) return;
    if (page == script_home_page_) script_home_page_ = nullptr;
    {
        const QSignalBlocker blocker(tabs_);
        tabs_->removeTab(tabIndex);
    }
    for (auto it = script_tabs_.begin(); it != script_tabs_.end(); ++it) {
        if (it->page == page) {
            script_tabs_.erase(it);
            break;
        }
    }
    page->deleteLater();
    refreshScriptEditor();
}

void StudioWindow::closeAllScriptTabs() {
    if (!tabs_) return;
    QList<QWidget*> pages;
    {
        const QSignalBlocker blocker(tabs_);
        while (tabs_->count() > 1) {
            QWidget* page = tabs_->widget(tabs_->count() - 1);
            tabs_->removeTab(tabs_->count() - 1);
            if (page) pages.append(page);
        }
        if (tabs_->count() > 0) tabs_->setCurrentIndex(0);
    }
    script_tabs_.clear();
    script_home_page_ = nullptr;
    for (QWidget* page : pages) page->deleteLater();
    edit_script_entity_ = entt::null;
    if (act_script_save_) act_script_save_->setEnabled(false);
    if (act_script_validate_) act_script_validate_->setEnabled(false);
    if (act_script_reload_) act_script_reload_->setEnabled(false);
}

void StudioWindow::onCurrentTabChanged(int /*tabIndex*/) {
    refreshScriptEditor();
}

void StudioWindow::refreshAssets() {
    try {
        asset_listing = crumblt::studio_project::scan_assets();
    } catch (...) {
        // Leave the previous listing in place if scanning fails.
    }
    populateAssets();
}

void StudioWindow::placeModel(const std::string& path) {
    if (session.is_playing.load()) { setStatus("Stop Play Mode before placing assets."); return; }
    crumblt::math::Vec3 ground{camera.target.x, 0.0f, camera.target.z};
    if (viewport_rect.valid && viewport_rect.width > 0.0f && viewport_rect.height > 0.0f) {
        const ImVec2 center{viewport_rect.width * 0.5f, viewport_rect.height * 0.5f};
        ground = crumblt::studio_scene::viewport_ground_point(camera, viewport_rect, center, 0.0f);
    }
    const entt::entity placed = crumblt::studio_project::place_model_entity(registry, assets, path, ground, project, selected_entity);
    if (placed == entt::null) {
        const std::string msg = "Could not place model: " + path;
        console.error(msg);
        setStatus(msg);
        return;
    }
    selectEntity(placed, true);
    afterSceneChanged(true, false);
    setStatus(project.status_message);
}

void StudioWindow::assignTexture(const std::string& path) {
    if (session.is_playing.load()) { setStatus("Stop Play Mode before assigning textures."); return; }
    if (selected_entity == entt::null || !registry.valid(selected_entity)) {
        setStatus("Select an entity first, then assign a texture.");
        return;
    }
    crumblt::studio_project::assign_texture_to_entity(registry, selected_entity, path, project);
    afterSceneChanged(false, true);
    setStatus(project.status_message);
}

void StudioWindow::applyScriptAction(const QString& action) {
    if (edit_script_entity_ == entt::null || !registry.valid(edit_script_entity_) ||
        !registry.try_get<crumblt::ecs::Script>(edit_script_entity_)) {
        setStatus("No script tab is active.");
        return;
    }
    const int idx = findScriptTab(edit_script_entity_);
    if (idx < 0) return;
    ScriptTab& tab = script_tabs_[static_cast<size_t>(idx)];
    auto* code = qobject_cast<ScriptCodeEditor*>(tab.edit);
    if (session.is_playing.load()) {
        tab.feedback = QStringLiteral("Stop Play Mode before changing script files.");
        tab.feedback_error = true;
        tab.feedback_topic = QStringLiteral("scripting-basics");
        refreshScriptEditor();
        return;
    }
    auto* script = registry.try_get<crumblt::ecs::Script>(edit_script_entity_);
    if (!script) return;

    if (action == QLatin1String("validate")) {
        const std::string modulePath = script->module_path;
        if (modulePath.empty()) {
            tab.feedback = QStringLiteral("This script has no module file yet. Save the project, then try again.");
            tab.feedback_error = true;
            tab.feedback_topic = QStringLiteral("scripting-basics");
            refreshScriptEditor();
            return;
        }
        // Save first so validation checks exactly what is on screen.
        QString err;
        if (!writeScriptFile(modulePath, script->script_source, err)) {
            tab.feedback = friendlyError(err, QStringLiteral("scripting-basics"));
            tab.feedback_error = true;
            tab.feedback_topic = QStringLiteral("scripting-basics");
            refreshScriptEditor();
            return;
        }
        const QString blocked = blockedScriptCapability(script->script_source, script->runtime,
                                                        console.script_capabilities);
        if (!blocked.isEmpty()) {
            tab.feedback = QStringLiteral("This script uses '%1', which is not allowed in this project.").arg(blocked);
            if (show_developer_details_)
                tab.feedback += QStringLiteral("\nDetails: capability '%1' is missing from scripts/script_manifest.json.").arg(blocked);
            tab.feedback_error = true;
            tab.feedback_topic = QStringLiteral("capabilities-limits");
            refreshScriptEditor();
            return;
        }
        ScriptModuleInfo info;
        if (console.validate_script_file(modulePath, info, false, script->runtime)) {
            console.script_modules[info.name] = info;
            if (!info.luau_output.empty()) { console.drain_luau_output(info); syncConsole(); }
            tab.feedback = QStringLiteral("Looks good: %1 (%2)").arg(qs(info.name), qs(info.runtime));
            tab.feedback_error = false;
            tab.feedback_topic.clear();
            if (code) code->clearErrorLine();
            project.status_message = "Validated script " + modulePath;
        } else {
            if (!info.luau_output.empty()) { console.drain_luau_output(info); syncConsole(); }
            const QString raw = qs(info.error);
            tab.feedback = friendlyError(raw, QStringLiteral("scripting-basics"));
            const bool cap = raw.contains(QStringLiteral("capabilit"), Qt::CaseInsensitive) ||
                             raw.contains(QStringLiteral("not allowed"), Qt::CaseInsensitive) ||
                             raw.contains(QStringLiteral("denied"), Qt::CaseInsensitive) ||
                             raw.contains(QStringLiteral("import"), Qt::CaseInsensitive);
            tab.feedback_topic = cap ? QStringLiteral("capabilities-limits") : QStringLiteral("scripting-basics");
            tab.feedback_error = true;
            if (code) code->setErrorLine(lineNumberFromMessage(raw));
        }
        refreshScriptEditor();
        if (!project.status_message.empty()) setStatus(project.status_message);
        return;
    }

    QString feedback;
    const bool ok = handleScriptAction(action, edit_script_entity_, feedback);
    tab.feedback = ok ? feedback : friendlyError(feedback, QStringLiteral("scripting-basics"));
    tab.feedback_error = !ok;
    if (ok) {
        tab.feedback_topic.clear();
        if (code) code->clearErrorLine();
    } else {
        const bool cap = feedback.contains(QStringLiteral("capabilit"), Qt::CaseInsensitive) ||
                         feedback.contains(QStringLiteral("not allowed"), Qt::CaseInsensitive) ||
                         feedback.contains(QStringLiteral("denied"), Qt::CaseInsensitive) ||
                         feedback.contains(QStringLiteral("import"), Qt::CaseInsensitive);
        tab.feedback_topic = cap ? QStringLiteral("capabilities-limits") : QStringLiteral("scripting-basics");
    }
    refreshScriptEditor();
    if (!project.status_message.empty()) setStatus(project.status_message);
}

// ---------------------------------------------------------------------------
// Hierarchy
// ---------------------------------------------------------------------------
void StudioWindow::refreshHierarchy() {
    populateHierarchy();
}

void StudioWindow::populateHierarchy() {
    if (!hierarchy_) return;
    hierarchy_updating_ = true;
    hierarchy_->clear();

    const QString filter = hierarchy_filter_ ? hierarchy_filter_->text().trimmed() : QString();
    const QString serviceFilter = filter.toLower();
    const std::vector<entt::entity> all = collectSceneEntities(registry);

    auto labelMatches = [&](const std::string& svc) {
        if (serviceFilter.isEmpty()) return true;
        const QString disp = qs(crumblt::ecs::service_display_name(svc)).toLower();
        const QString canon = qs(svc).toLower();
        return disp.contains(serviceFilter) || canon.contains(serviceFilter);
    };
    std::function<bool(entt::entity, const std::string&)> nodeMatches = [&](entt::entity e, const std::string& svc) {
        if (serviceFilter.isEmpty()) return true;
        return qs(crumblt::studio_scene::entity_display_name(registry, e)).toLower().contains(serviceFilter);
    };
    std::function<bool(entt::entity, const std::string&)> subtreeMatches = [&](entt::entity e, const std::string& svc) {
        if (nodeMatches(e, svc)) return true;
        for (entt::entity kid : serviceChildren(registry, all, static_cast<uint32_t>(e), false, svc)) {
            if (subtreeMatches(kid, svc)) return true;
        }
        return false;
    };

    auto* roomItem = new QTreeWidgetItem(hierarchy_);
    roomItem->setText(0, QStringLiteral("Room"));
    roomItem->setData(0, Qt::UserRole + 1, QStringLiteral("room"));
    roomItem->setForeground(0, QColor(QStringLiteral("#F2F2F4")));
    // The root is a group label only: selecting it would show an empty
    // inspector, so keep it clickable for expand/collapse but not selectable.
    // Room-wide settings (space ID, gravity, bounds) live on Workspace.
    roomItem->setFlags(roomItem->flags() & ~Qt::ItemIsSelectable);
    roomItem->setToolTip(0, QStringLiteral("Room root. Select Workspace for room-wide settings."));
    QFont bold = hierarchy_->font();
    bold.setBold(true);

    QHash<QString, QTreeWidgetItem*> serviceItems;
    QHash<quint32, QTreeWidgetItem*> entityItems;

    std::function<void(QTreeWidgetItem*, entt::entity, const std::string&, bool)> addEntity =
        [&](QTreeWidgetItem* parentItem, entt::entity e, const std::string& svc, bool showAll) {
        if (!showAll && !subtreeMatches(e, svc)) return;
        auto* item = new QTreeWidgetItem(parentItem);
        item->setText(0, qs(crumblt::studio_scene::entity_display_name(registry, e)));
        item->setData(0, Qt::UserRole, QVariant::fromValue<qulonglong>(static_cast<qulonglong>(static_cast<uint32_t>(e))));
        item->setData(0, Qt::UserRole + 1, QStringLiteral("entity"));
        item->setToolTip(0, QStringLiteral("%1  ·  %2  ·  Entity #%3")
                                .arg(qs(crumblt::ecs::entity_class_info(crumblt::ecs::entity_class_of(registry, e)).name),
                                     qs(crumblt::ecs::service_display_name(svc)))
                                .arg(static_cast<uint32_t>(e)));
        entityItems.insert(static_cast<quint32>(static_cast<uint32_t>(e)), item);
        const bool childAll = showAll || nodeMatches(e, svc);
        for (entt::entity kid : serviceChildren(registry, all, static_cast<uint32_t>(e), false, svc)) {
            addEntity(item, kid, svc, childAll);
        }
    };

    for (const char* svcPtr : kServiceList) {
        const std::string svc(svcPtr);
        const std::vector<entt::entity> roots = serviceChildren(registry, all, 0, true, svc);
        const bool svcLabelHit = labelMatches(svc);
        bool anyMatch = svcLabelHit;
        if (!anyMatch) {
            for (entt::entity r : roots) {
                if (subtreeMatches(r, svc)) { anyMatch = true; break; }
            }
        }
        if (!filter.isEmpty() && !anyMatch) continue;

        auto* svcItem = new QTreeWidgetItem(roomItem);
        svcItem->setText(0, QStringLiteral("%1 (%2)  [%3]")
                                .arg(qs(crumblt::ecs::service_display_name(svc)), qs(svc))
                                .arg(roots.size()));
        svcItem->setData(0, Qt::UserRole, qs(svc));
        svcItem->setData(0, Qt::UserRole + 1, QStringLiteral("service"));
        svcItem->setFont(0, bold);
        svcItem->setForeground(0, QColor(QStringLiteral("#B9B9C2")));
        svcItem->setToolTip(0, svc == "Lighting"
            ? QStringLiteral("Atmosphere: room lighting settings singleton. Sun and Post FX live here.")
            : QStringLiteral("%1 service (%2)").arg(qs(crumblt::ecs::service_display_name(svc)), qs(svc)));
        serviceItems.insert(qs(svc), svcItem);

        for (entt::entity root : roots) addEntity(svcItem, root, svc, svcLabelHit);
        if (svcItem->childCount() == 0) {
            auto* empty = new QTreeWidgetItem(svcItem);
            empty->setText(0, QStringLiteral("(empty)"));
            empty->setData(0, Qt::UserRole + 1, QStringLiteral("placeholder"));
            empty->setForeground(0, QColor(QStringLiteral("#5C5C66")));
            empty->setFlags(Qt::ItemIsEnabled);
        }
    }

    roomItem->setExpanded(true);
    for (QTreeWidgetItem* item : serviceItems) item->setExpanded(true);
    for (QTreeWidgetItem* item : entityItems) {
        if (item->childCount() > 0) item->setExpanded(true);
    }

    QTreeWidgetItem* selection = nullptr;
    if (selected_entity != entt::null) {
        selection = entityItems.value(static_cast<quint32>(static_cast<uint32_t>(selected_entity)), nullptr);
    } else if (!project.selected_service.empty()) {
        selection = serviceItems.value(qs(project.selected_service), nullptr);
    }
    if (selection) hierarchy_->setCurrentItem(selection);
    hierarchy_updating_ = false;
}

QMenu* StudioWindow::buildHierarchyContextMenu(QTreeWidgetItem* item) {
    if (!item) return nullptr;
    const QString kind = item->data(0, Qt::UserRole + 1).toString();
    if (kind != QLatin1String("entity") && kind != QLatin1String("service") && kind != QLatin1String("room")) {
        return nullptr;
    }

    const bool playing = session.is_playing.load();
    const bool isEntity = (kind == QLatin1String("entity"));
    const bool isService = (kind == QLatin1String("service"));
    entt::entity entity = entt::null;
    std::string svc = "Workspace";
    uint32_t parentId = 0;
    std::string parentLabel;
    if (isEntity) {
        entity = static_cast<entt::entity>(static_cast<uint32_t>(item->data(0, Qt::UserRole).toULongLong()));
        if (!registry.valid(entity)) return nullptr;
        svc = entity_service(registry, entity);
        parentId = static_cast<uint32_t>(entity);
        parentLabel = crumblt::studio_scene::entity_display_name(registry, entity);
    } else if (isService) {
        svc = ss(item->data(0, Qt::UserRole).toString());
    } else {
        svc = "Workspace";
    }
    const std::string disp = crumblt::ecs::service_display_name(svc);
    const bool isLighting = (svc == "Lighting");
    const bool canParentChildren = isEntity ? crumblt::ecs::service_allows_children(svc) : !isLighting;
    const bool canAddEffects = isEntity ? true : true;

    auto* menu = new QMenu(this);

    // Add Part / Light.
    QAction* addPartAct = menu->addAction(QStringLiteral("Add Part"));
    addPartAct->setEnabled(!playing && canParentChildren);
    connect(addPartAct, &QAction::triggered, this, [this, svc, parentId, parentLabel]() {
        addPart(svc, parentId, parentLabel, false);
    });
    QAction* addLightAct = menu->addAction(QStringLiteral("Add Light"));
    addLightAct->setEnabled(!playing && canParentChildren);
    connect(addLightAct, &QAction::triggered, this, [this, svc, parentId, parentLabel]() {
        addLight(svc, parentId, parentLabel);
    });
    QAction* addSunAct = menu->addAction(QStringLiteral("Add Sun"));
    addSunAct->setEnabled(!playing && canAddEffects);
    connect(addSunAct, &QAction::triggered, this, [this, svc, parentId, parentLabel]() {
        addSun(svc, parentId, parentLabel);
    });
    QAction* addAvatarAct = menu->addAction(QStringLiteral("Add Avatar"));
    addAvatarAct->setEnabled(!playing && canParentChildren);
    connect(addAvatarAct, &QAction::triggered, this, [this, svc, parentId, parentLabel]() {
        addAvatar(svc, parentId, parentLabel, false);
    });
    QAction* addDummyAct = menu->addAction(QStringLiteral("Add Dummy"));
    addDummyAct->setEnabled(!playing && canParentChildren);
    connect(addDummyAct, &QAction::triggered, this, [this, svc, parentId, parentLabel]() {
        addAvatar(svc, parentId, parentLabel, true);
    });

    QMenu* fxMenu = menu->addMenu(QStringLiteral("Add Post FX"));
    fxMenu->setEnabled(!playing && canAddEffects);
    for (const char* fx : {"vignette", "colorgrade", "grayscale", "invert", "fog"}) {
        const std::string kindFx(fx);
        QAction* a = fxMenu->addAction(postFxLabel(kindFx));
        connect(a, &QAction::triggered, this, [this, svc, kindFx, parentId, parentLabel]() {
            addPostEffect(svc, kindFx, parentId, parentLabel);
        });
    }

    menu->addSeparator();

    auto addScriptEntry = [&](const QString& label, const std::string& runtime, const std::string& context, bool isModule) {
        QAction* a = menu->addAction(label);
        a->setEnabled(!playing && canParentChildren);
        connect(a, &QAction::triggered, this, [this, svc, runtime, context, isModule, parentId, parentLabel]() {
            addScript(svc, runtime, context, isModule, parentId, parentLabel);
        });
    };
    addScriptEntry(QStringLiteral("Add WASM Server Script"), "wasm", "Server", false);
    addScriptEntry(QStringLiteral("Add Luau Server Script"), "luau", "Server", false);
    addScriptEntry(QStringLiteral("Add WASM Client Script"), "wasm", "Client", false);
    addScriptEntry(QStringLiteral("Add Luau Client Script"), "luau", "Client", false);
    addScriptEntry(QStringLiteral("Add WASM Replicated Script"), "wasm", "Replicated", false);
    addScriptEntry(QStringLiteral("Add Luau Replicated Script"), "luau", "Replicated", false);
    menu->addSeparator();
    addScriptEntry(QStringLiteral("Add WASM ModuleScript"), "wasm", "Server", true);
    addScriptEntry(QStringLiteral("Add Luau ModuleScript"), "luau", "Server", true);

    menu->addSeparator();

    QAction* renameAct = menu->addAction(QStringLiteral("Rename"));
    renameAct->setEnabled(!playing);
    connect(renameAct, &QAction::triggered, this, [this, isEntity, isService, svc, entity]() {
        if (isEntity) {
            selectEntity(entity, false);
            startRenameSelected();
        } else if (isService) {
            selectService(svc, false);
            const std::string dispS = crumblt::ecs::service_display_name(svc);
            setStatus(dispS + " (" + svc + ") is a built-in service; its name is fixed.");
        }
    });

    QAction* deleteAct = menu->addAction(QStringLiteral("Delete"));
    deleteAct->setEnabled(!playing);
    connect(deleteAct, &QAction::triggered, this, [this, isEntity, isService, svc, entity]() {
        if (isEntity) {
            selectEntity(entity, false);
            deleteSelected();
        } else if (isService) {
            selectService(svc, false);
            const std::string dispS = crumblt::ecs::service_display_name(svc);
            setStatus(dispS + " (" + svc + ") is a built-in service and cannot be deleted.");
        }
    });

    return menu;
}

// ---------------------------------------------------------------------------
// Assets
// ---------------------------------------------------------------------------
void StudioWindow::populateAssets() {
    auto fillList = [](AssetListWidget* list, const std::vector<AssetListEntry>& entries, const QString& emptyText) {
        if (!list) return;
        list->clear();
        for (const auto& entry : entries) {
            auto* item = new QListWidgetItem(qs(entry.name.empty() ? entry.path : entry.name), list);
            item->setData(Qt::UserRole, qs(entry.path));
            item->setToolTip(qs(entry.path));
        }
        if (entries.empty()) {
            auto* empty = new QListWidgetItem(emptyText, list);
            empty->setFlags(Qt::NoItemFlags);
            empty->setForeground(QColor(QStringLiteral("#5C5C66")));
        }
    };
    fillList(asset_models_, asset_listing.models, QStringLiteral("No models found. Import a .gltf or .glb file."));
    fillList(asset_textures_, asset_listing.textures, QStringLiteral("No textures found. Import a .png file."));
    if (asset_hint_) {
        asset_hint_->setText(QStringLiteral("Drag a model into the viewport to place it. Drop a texture on an entity (or select it and double-click / right-click Assign)."));
    }
}

// ---------------------------------------------------------------------------
// Inspector
// ---------------------------------------------------------------------------
void StudioWindow::refreshInspector() {
    if (!inspector_layout_ || !inspector_body_) return;
    inspector_updating_ = true;
    clearLayout(inspector_layout_);

    const bool playing = session.is_playing.load();
    if (selected_entity != entt::null && registry.valid(selected_entity)) {
        inspector_entity_ = selected_entity;
        inspector_service_.clear();
        buildEntityInspector(selected_entity, inspector_layout_);
    } else {
        selected_entity = entt::null;
        std::string svc = project.selected_service;
        if (svc.empty() && project.atmosphere_selected) svc = "Lighting";
        inspector_entity_ = entt::null;
        inspector_service_ = svc;
        if (svc.empty()) {
            if (inspector_body_->layout()) inspector_layout_->addStretch(1);
            auto* ph = new QLabel(QStringLiteral("No entity or service selected."), inspector_body_);
            ph->setObjectName(QStringLiteral("placeholderTitle"));
            ph->setAlignment(Qt::AlignCenter);
            ph->setWordWrap(true);
            inspector_layout_->addWidget(ph);
            auto* hint = new QLabel(QStringLiteral("Select an entity or a service in the Hierarchy, or click something in the viewport, to view and edit it."), inspector_body_);
            hint->setObjectName(QStringLiteral("cardHint"));
            hint->setAlignment(Qt::AlignCenter);
            hint->setWordWrap(true);
            inspector_layout_->addWidget(hint);
            auto* actions = new QHBoxLayout();
            actions->setSpacing(6);
            auto* addPartBtn = new QPushButton(QStringLiteral("Add Part"), inspector_body_);
            addPartBtn->setObjectName(QStringLiteral("inspectorAddPartButton"));
            addPartBtn->setToolTip(QStringLiteral("Add a simple block to Workspace"));
            addPartBtn->setEnabled(!playing);
            auto* emptyHelpBtn = new QPushButton(QStringLiteral("?"), inspector_body_);
            emptyHelpBtn->setObjectName(QStringLiteral("inspectorEmptyHelpButton"));
            emptyHelpBtn->setFixedWidth(26);
            emptyHelpBtn->setToolTip(QStringLiteral("Open Help: Getting started"));
            actions->addStretch(1);
            actions->addWidget(addPartBtn);
            actions->addWidget(emptyHelpBtn);
            actions->addStretch(1);
            inspector_layout_->addLayout(actions);
            connect(addPartBtn, &QPushButton::clicked, this, [this]() {
                if (session.is_playing.load()) return;
                addPart("Workspace", 0, std::string(), false);
            });
            connect(emptyHelpBtn, &QPushButton::clicked, this, [this]() {
                openHelp(QStringLiteral("getting-started"));
            });
            inspector_layout_->addStretch(1);
        } else {
            buildServiceInspector(svc, inspector_layout_);
            inspector_layout_->addStretch(1);
        }
    }
    inspector_body_->setEnabled(!playing);
    inspector_updating_ = false;
}

void StudioWindow::buildEntityInspector(entt::entity entity, QVBoxLayout* layout) {
    using namespace crumblt::ecs;
    const bool playing = session.is_playing.load();
    const uint32_t entityId = static_cast<uint32_t>(entity);
    const auto cls = entity_class_of(registry, entity);
    const auto& clsInfo = entity_class_info(cls);
    const std::string svcCanon = entity_service(registry, entity);
    const std::string displayName = crumblt::studio_scene::entity_display_name(registry, entity);

    auto* meta = new QLabel(QStringLiteral("%1  ·  %2  ·  Entity #%3")
                                    .arg(qs(clsInfo.name), qs(svcCanon))
                                    .arg(entityId), inspector_body_);
    meta->setObjectName(QStringLiteral("entityMeta"));
    meta->setWordWrap(true);
    layout->addWidget(meta);
    auto* title = new QLabel(qs(displayName), inspector_body_);
    title->setObjectName(QStringLiteral("entityTitle"));
    title->setWordWrap(true);
    layout->addWidget(title);
    if (playing) {
        auto* ro = new QLabel(QStringLiteral("Play Mode is active. Stop Play Mode to edit this entity."), inspector_body_);
        ro->setObjectName(QStringLiteral("warningText"));
        ro->setWordWrap(true);
        layout->addWidget(ro);
    }

    // Entity identity card: class + name.
    QFrame* idCard = addCard(layout, QStringLiteral("Entity"), qs(clsInfo.description));
    QFormLayout* idForm = addForm(cardBody(idCard), idCard);

    if (clsInfo.convertible) {
        auto* classCombo = new QComboBox(idCard);
        int currentIndex = -1;
        for (const auto& info : entity_classes()) {
            if (!info.convertible) continue;
            classCombo->addItem(qs(info.name), static_cast<int>(info.cls));
            if (info.cls == cls) currentIndex = classCombo->count() - 1;
        }
        if (currentIndex >= 0) classCombo->setCurrentIndex(currentIndex);
        connect(classCombo, &QComboBox::currentIndexChanged, this, [this, classCombo, entity, entityId](int idx) {
            if (inspector_updating_ || idx < 0) return;
            const auto target = static_cast<EntityClass>(classCombo->itemData(idx).toInt());
            if (target == entity_class_of(registry, entity)) return;
            std::string err;
            if (set_entity_class(registry, entity, target, &err)) {
                if (target == EntityClass::Script || target == EntityClass::ModuleScript) {
                    const std::string rt = registry.try_get<Script>(entity)
                        ? registry.get<Script>(entity).runtime : std::string{"wasm"};
                    name_script_from_class(registry, entity, target == EntityClass::ModuleScript);
                    ensure_script_defaults(registry, entity, rt.empty() ? "wasm" : rt);
                }
                const std::string status = std::string("Changed class to ") + entity_class_info(target).name;
                markDirty(status);
                afterSceneChanged(true, false);
                QTimer::singleShot(0, this, [this, entityId]() {
                    const entt::entity e = static_cast<entt::entity>(entityId);
                    if (registry.valid(e)) {
                        selectEntity(e, true);
                    } else {
                        refreshHierarchy();
                        refreshInspector();
                    }
                    refreshScriptEditor();
                });
            } else {
                const std::string msg = "Class change rejected: " + err;
                console.error(msg);
                setStatus(msg);
                QTimer::singleShot(0, this, [this]() { refreshInspector(); });
            }
        });
        idForm->addRow(QStringLiteral("Class"), classCombo);
    } else {
        auto* runtimeOnly = new QLabel(QStringLiteral("%1 (runtime-only)").arg(qs(clsInfo.name)), idCard);
        runtimeOnly->setObjectName(QStringLiteral("cardHint"));
        idForm->addRow(QStringLiteral("Class"), runtimeOnly);
    }

    auto* nameEdit = new QLineEdit(qs(displayName), idCard);
    nameEdit->setPlaceholderText(QStringLiteral("Entity name"));
    connect(nameEdit, &QLineEdit::editingFinished, this, [this, nameEdit, entity, displayName]() {
        if (inspector_updating_) return;
        const std::string before = crumblt::studio_scene::entity_display_name(registry, entity);
        const std::string clean = crumblt::studio_scene::sanitize_entity_name(ss(nameEdit->text()));
        if (clean.empty() || clean == before) {
            nameEdit->setText(qs(before));
            return;
        }
        rename_entity(registry, entity, clean);
        markDirty("Renamed " + before + " to " + clean);
        afterSceneChanged(true, false);
        setStatus(project.status_message);
        QTimer::singleShot(0, this, [this]() {
            refreshHierarchy();
            refreshInspector();
            refreshScriptEditor();
        });
    });
    idForm->addRow(QStringLiteral("Name"), nameEdit);

    // Placement card.
    const auto* placement = registry.try_get<Placement>(entity);
    const bool hasParent = placement && placement->has_parent;
    const uint32_t curParent = hasParent ? placement->parent_id : 0u;
    QFrame* placeCard = addCard(layout, QStringLiteral("Placement"),
                                QStringLiteral("Where this entity lives and which entity owns it. Changes are validated."));
    QFormLayout* placeForm = addForm(cardBody(placeCard), placeCard);

    auto* svcCombo = new QComboBox(placeCard);
    int svcIdx = 0;
    for (int i = 0; i < 5; ++i) {
        svcCombo->addItem(serviceChoiceLabel(kServiceList[i]), qs(kServiceList[i]));
        if (svcCanon == kServiceList[i]) svcIdx = i;
    }
    svcCombo->setCurrentIndex(svcIdx);
    connect(svcCombo, &QComboBox::currentIndexChanged, this, [this, svcCombo, entity, entityId](int idx) {
        if (inspector_updating_ || idx < 0) return;
        const std::string target = ss(svcCombo->itemData(idx).toString());
        if (target == entity_service(registry, entity)) return;
        std::string err;
        if (set_entity_service(registry, entity, target, err)) {
            markDirty("Moved entity to " + target);
            afterSceneChanged(true, false);
            setStatus(project.status_message);
            QTimer::singleShot(0, this, [this, entityId]() {
                const entt::entity e = static_cast<entt::entity>(entityId);
                if (registry.valid(e)) selectEntity(e, true); else { refreshHierarchy(); refreshInspector(); }
                refreshScriptEditor();
            });
        } else {
            const std::string msg = "Move rejected: " + err;
            console.error(msg);
            setStatus(msg);
            QTimer::singleShot(0, this, [this]() { refreshInspector(); });
        }
    });
    placeForm->addRow(QStringLiteral("Service"), svcCombo);

    auto* parentCombo = new QComboBox(placeCard);
    parentCombo->addItem(QStringLiteral("None (root of service)"), QVariant::fromValue<qulonglong>(0));
    struct ParentChoice { uint32_t id; std::string label; };
    std::vector<ParentChoice> parentChoices;
    for (auto e : registry.view<const Name>()) {
        if (e == entity) continue;
        parentChoices.push_back({static_cast<uint32_t>(e),
            crumblt::studio_scene::entity_display_name(registry, e) + " #" + std::to_string(static_cast<uint32_t>(e))});
    }
    std::sort(parentChoices.begin(), parentChoices.end(), [](const ParentChoice& a, const ParentChoice& b) { return a.id < b.id; });
    int parentIdx = 0;
    for (size_t i = 0; i < parentChoices.size(); ++i) {
        parentCombo->addItem(qs(parentChoices[i].label), QVariant::fromValue<qulonglong>(parentChoices[i].id));
        if (hasParent && parentChoices[i].id == curParent) parentIdx = static_cast<int>(i) + 1;
    }
    parentCombo->setCurrentIndex(parentIdx);
    connect(parentCombo, &QComboBox::currentIndexChanged, this, [this, parentCombo, entity, entityId](int idx) {
        if (inspector_updating_ || idx < 0) return;
        const uint32_t targetId = static_cast<uint32_t>(parentCombo->itemData(idx).toULongLong());
        std::string err;
        if (set_entity_parent(registry, entity, targetId, err)) {
            markDirty(targetId == 0 ? "Detached entity to service root"
                                    : "Parented entity under " + ss(parentCombo->currentText()));
            afterSceneChanged(true, false);
            setStatus(project.status_message);
            QTimer::singleShot(0, this, [this, entityId]() {
                const entt::entity e = static_cast<entt::entity>(entityId);
                if (registry.valid(e)) selectEntity(e, true); else { refreshHierarchy(); refreshInspector(); }
                refreshScriptEditor();
            });
        } else {
            const std::string msg = "Parent rejected: " + err;
            console.error(msg);
            setStatus(msg);
            QTimer::singleShot(0, this, [this]() { refreshInspector(); });
        }
    });
    placeForm->addRow(QStringLiteral("Parent"), parentCombo);

    // Components.
    auto addComponentSection = [&](bool baseSection, const QString& heading) {
        layout->addWidget(makeSectionTitle(heading, inspector_body_));
        bool any = false;
        for (const auto& schema : component_schemas()) {
            const std::string cname = schema.component;
            if (cname == "Name" || cname == "Placement" || cname == "Space") continue;
            if (classOwnsComponent(cls, cname) != baseSection) continue;
            void* comp = componentPtr(registry, entity, cname);
            if (!comp) continue;
            any = true;
            addSchemaComponent(entity, schema, comp, layout);
        }
        if (!any) {
            auto* none = new QLabel(baseSection ? QStringLiteral("No base components present.")
                                                : QStringLiteral("No attached components."), inspector_body_);
            none->setObjectName(QStringLiteral("cardHint"));
            layout->addWidget(none);
        }
    };
    addComponentSection(true, QStringLiteral("BASE COMPONENTS"));
    addComponentSection(false, QStringLiteral("ATTACHED COMPONENTS"));
    buildAvatarInspectorCard(entity, layout, playing);

    // Script file actions.
    if (auto* script = registry.try_get<Script>(entity)) {
        QFrame* sc = addCard(layout, QStringLiteral("Script File"),
            QStringLiteral("Source edits stay in the room until you Save. Module files live under scripts/."));
        QVBoxLayout* scl = cardBody(sc);
        auto* note = new QLabel(QStringLiteral("Module: %1").arg(script->module_path.empty() ? QStringLiteral("(not set)") : qs(script->module_path)), sc);
        note->setObjectName(QStringLiteral("entityMeta"));
        note->setWordWrap(true);
        note->setTextInteractionFlags(Qt::TextSelectableByMouse);
        scl->addWidget(note);
        auto* row = new QHBoxLayout();
        row->setSpacing(6);
        auto* loadBtn = new QPushButton(QStringLiteral("Load Source"), sc);
        auto* saveBtn = new QPushButton(QStringLiteral("Save to Module"), sc);
        auto* validateBtn = new QPushButton(QStringLiteral("Validate"), sc);
        loadBtn->setToolTip(QStringLiteral("Replace the in-memory source with the module file"));
        saveBtn->setToolTip(QStringLiteral("Write the current source to the module file"));
        validateBtn->setToolTip(QStringLiteral("Compile-check the module file with the matching sandbox"));
        row->addWidget(loadBtn);
        row->addWidget(saveBtn);
        row->addWidget(validateBtn);
        row->addStretch(1);
        scl->addLayout(row);
        auto* fb = new QLabel(sc);
        fb->setWordWrap(true);
        fb->setTextInteractionFlags(Qt::TextSelectableByMouse);
        fb->hide();
        scl->addWidget(fb);
        const int openTab = findScriptTab(entity);
        styleFeedback(fb, openTab >= 0 ? script_tabs_[static_cast<size_t>(openTab)].feedback : QString());
        auto run = [this, entity, fb](const QString& action) {
            if (session.is_playing.load()) return;
            QString feedback;
            handleScriptAction(action, entity, feedback);
            const int idx = findScriptTab(entity);
            if (idx >= 0) script_tabs_[static_cast<size_t>(idx)].feedback = feedback;
            styleFeedback(fb, feedback);
            refreshScriptEditor();
            if (!project.status_message.empty()) setStatus(project.status_message);
        };
        connect(loadBtn, &QPushButton::clicked, this, [run]() { run(QStringLiteral("load")); });
        connect(saveBtn, &QPushButton::clicked, this, [run]() { run(QStringLiteral("save")); });
        connect(validateBtn, &QPushButton::clicked, this, [run]() { run(QStringLiteral("validate")); });
        loadBtn->setEnabled(!playing);
        saveBtn->setEnabled(!playing);
        validateBtn->setEnabled(!playing);
        auto* openBtn = new QPushButton(QStringLiteral("Open in Script Editor"), sc);
        openBtn->setEnabled(!playing);
        connect(openBtn, &QPushButton::clicked, this, [this, entity]() { openScriptEditor(entity); });
        scl->addWidget(openBtn);
    }
}

void StudioWindow::buildAvatarInspectorCard(entt::entity entity, QVBoxLayout* layout, bool playing) {
    using namespace crumblt::ecs;
    auto* avatar = registry.try_get<Avatar>(entity);
    auto* appearance = registry.try_get<AvatarAppearance>(entity);
    auto* animator = registry.try_get<AvatarAnimator>(entity);
    if (!avatar && !appearance && !animator) return;

    static AssetListing avatar_models;
    static std::chrono::steady_clock::time_point last_scan{};
    const auto now = std::chrono::steady_clock::now();
    if (last_scan.time_since_epoch().count() == 0 || now - last_scan > std::chrono::seconds(2)) {
        avatar_models = crumblt::studio_project::scan_assets();
        last_scan = now;
    }

    const std::string model_asset = appearance ? appearance->model_asset : std::string{};
    const std::string model_hash = appearance ? appearance->model_hash : std::string{};
    std::string asset_error;
    std::vector<std::string> clips;
    const bool asset_ok = !model_asset.empty() &&
        crumblt::avatar::AvatarRenderer::model_available(model_asset, model_hash, &asset_error, &clips);
    if (!model_asset.empty() && !asset_ok) {
        static std::unordered_set<std::string> warned;
        const std::string key = std::to_string(static_cast<uint32_t>(entity)) + "|" + model_asset + "|" + model_hash;
        if (warned.insert(key).second) console.warn("Avatar asset warning: " + asset_error);
    }

    QFrame* card = addCard(layout, QStringLiteral("Avatar (Animated Rig)"),
        QStringLiteral("Appearance + animation intent replicate with the room. Preview controls are per-user editor settings."));
    QVBoxLayout* body = cardBody(card);
    QFormLayout* form = addForm(body, card);

    auto* assetStatus = new QLabel(card);
    assetStatus->setWordWrap(true);
    assetStatus->setTextInteractionFlags(Qt::TextSelectableByMouse);
    if (model_asset.empty()) {
        assetStatus->setObjectName(QStringLiteral("cardHint"));
        assetStatus->setText(QStringLiteral("No model asset: renders the capsule fallback (legacy v1.5.0 compatible)."));
    } else if (!asset_ok) {
        assetStatus->setObjectName(QStringLiteral("warningText"));
        assetStatus->setText(QStringLiteral("Asset warning: %1").arg(qs(asset_error)));
    } else {
        assetStatus->setObjectName(QStringLiteral("cardHint"));
        assetStatus->setText(QStringLiteral("Rig OK: %1 clips, skinned skeleton present.").arg(clips.size()));
    }
    body->addWidget(assetStatus);

    auto refreshSoon = [this]() {
        QTimer::singleShot(0, this, [this]() { refreshInspector(); });
    };
    auto touchRoom = [this]() {
        markDirty();
        afterSceneChanged(false, false);
        if (viewport_) viewport_->update();
    };

    // Appearance: model asset / hash / transform / colours.
    if (!appearance) {
        auto* addBtn = new QPushButton(QStringLiteral("Add Avatar Appearance"), card);
        connect(addBtn, &QPushButton::clicked, this, [this, entity, refreshSoon]() {
            if (!registry.valid(entity) || registry.try_get<AvatarAppearance>(entity)) return;
            registry.emplace<AvatarAppearance>(entity, crumblt::avatar::default_animated_appearance());
            markDirty();
            afterSceneChanged(false, false);
            if (viewport_) viewport_->update();
            refreshSoon();
        });
        body->addWidget(addBtn);
    } else {
        auto* modelCombo = new QComboBox(card);
        modelCombo->addItem(QStringLiteral("(capsule only)"), QString());
        int modelIdx = appearance->model_asset.empty() ? 0 : -1;
        for (size_t i = 0; i < avatar_models.models.size(); ++i) {
            const std::string& path = avatar_models.models[i].path;
            std::string err;
            if (!crumblt::avatar::AvatarRenderer::model_available(path, std::string(), &err)) continue;
            modelCombo->addItem(qs(path), qs(path));
            if (path == appearance->model_asset) modelIdx = modelCombo->count() - 1;
        }
        if (modelIdx < 0 && !appearance->model_asset.empty()) {
            modelCombo->addItem(qs(appearance->model_asset), qs(appearance->model_asset));
            modelIdx = modelCombo->count() - 1;
        }
        modelCombo->setCurrentIndex(std::max(0, modelIdx));
        connect(modelCombo, &QComboBox::currentIndexChanged, this, [this, modelCombo, appearance, refreshSoon](int idx) {
            if (inspector_updating_ || idx < 0) return;
            const std::string next = ss(modelCombo->itemData(idx).toString());
            if (next == appearance->model_asset) return;
            appearance->model_asset = next;
            appearance->model_hash = next.empty() ? std::string() :
                crumblt::avatar::AvatarRenderer::model_resolved_hash(next);
            markDirty();
            afterSceneChanged(false, false);
            if (viewport_) viewport_->update();
            refreshSoon();
        });
        form->addRow(QStringLiteral("Model Asset"), modelCombo);

        auto* pathEdit = new QLineEdit(qs(appearance->model_asset), card);
        pathEdit->setPlaceholderText(QStringLiteral("assets/models/..."));
        connect(pathEdit, &QLineEdit::editingFinished, this, [this, pathEdit, appearance, refreshSoon]() {
            if (inspector_updating_) return;
            const std::string next = ss(pathEdit->text());
            if (next == appearance->model_asset) return;
            appearance->model_asset = next;
            markDirty();
            afterSceneChanged(false, false);
            if (viewport_) viewport_->update();
            refreshSoon();
        });
        form->addRow(QStringLiteral("Model Path"), pathEdit);

        auto* hashEdit = new QLineEdit(qs(appearance->model_hash), card);
        hashEdit->setPlaceholderText(QStringLiteral("(optional SHA-256)"));
        connect(hashEdit, &QLineEdit::editingFinished, this, [this, hashEdit, appearance, refreshSoon]() {
            if (inspector_updating_) return;
            const std::string next = ss(hashEdit->text());
            if (next == appearance->model_hash) return;
            appearance->model_hash = next;
            markDirty();
            afterSceneChanged(false, false);
            if (viewport_) viewport_->update();
            refreshSoon();
        });
        form->addRow(QStringLiteral("Model Hash"), hashEdit);

        auto* scaleSpin = makeDoubleSpin(appearance->scale, 0.1, 5.0, 0.02, 3, {}, card);
        connect(scaleSpin, &QDoubleSpinBox::valueChanged, this, [this, appearance, touchRoom](double val) {
            if (inspector_updating_) return;
            appearance->scale = static_cast<float>(val);
            touchRoom();
        });
        form->addRow(QStringLiteral("Avatar Scale"), scaleSpin);
        auto* heightSpin = makeDoubleSpin(appearance->height, 0.2, 5.0, 0.02, 3, {}, card);
        connect(heightSpin, &QDoubleSpinBox::valueChanged, this, [this, appearance, touchRoom](double val) {
            if (inspector_updating_) return;
            appearance->height = static_cast<float>(val);
            touchRoom();
        });
        form->addRow(QStringLiteral("Avatar Height"), heightSpin);

        auto addColorRow = [&](const QString& label, crumblt::math::Vec3& vec) {
            QDoubleSpinBox* sx = nullptr; QDoubleSpinBox* sy = nullptr; QDoubleSpinBox* sz = nullptr; QPushButton* pick = nullptr;
            QWidget* editor = makeColorEditor(card, vec,
                [this, &vec, touchRoom](const crumblt::math::Vec3& next) {
                    if (inspector_updating_) return;
                    vec = next;
                    touchRoom();
                }, sx, sy, sz, pick);
            (void)sx; (void)sy; (void)sz; (void)pick;
            form->addRow(label, editor);
        };
        addColorRow(QStringLiteral("Tint"), appearance->tint);
        addColorRow(QStringLiteral("Body Color"), appearance->body_color);
        addColorRow(QStringLiteral("Shirt Color"), appearance->shirt_color);
        addColorRow(QStringLiteral("Pants Color"), appearance->pants_color);

        auto* btnRow = new QHBoxLayout();
        btnRow->setSpacing(6);
        auto* defaultBtn = new QPushButton(QStringLiteral("Use Default Rig"), card);
        auto* hashBtn = new QPushButton(QStringLiteral("Compute Hash"), card);
        hashBtn->setToolTip(QStringLiteral("Resolve and record the model asset SHA-256"));
        btnRow->addWidget(defaultBtn);
        btnRow->addWidget(hashBtn);
        btnRow->addStretch(1);
        body->addLayout(btnRow);
        connect(defaultBtn, &QPushButton::clicked, this, [this, appearance, refreshSoon]() {
            *appearance = crumblt::avatar::default_animated_appearance();
            markDirty();
            afterSceneChanged(false, false);
            if (viewport_) viewport_->update();
            refreshSoon();
        });
        connect(hashBtn, &QPushButton::clicked, this, [this, appearance, refreshSoon]() {
            appearance->model_hash = crumblt::avatar::AvatarRenderer::model_resolved_hash(appearance->model_asset);
            markDirty();
            afterSceneChanged(false, false);
            refreshSoon();
        });
    }

    // Animator intent (replicated with the room).
    body->addWidget(makeSectionTitle(QStringLiteral("ANIMATOR INTENT (REPLICATED)"), card));
    if (!animator) {
        auto* addBtn = new QPushButton(QStringLiteral("Add Avatar Animator"), card);
        connect(addBtn, &QPushButton::clicked, this, [this, entity, refreshSoon]() {
            if (!registry.valid(entity) || registry.try_get<AvatarAnimator>(entity)) return;
            registry.emplace<AvatarAnimator>(entity, crumblt::avatar::default_avatar_animator());
            markDirty();
            afterSceneChanged(false, false);
            if (viewport_) viewport_->update();
            refreshSoon();
        });
        body->addWidget(addBtn);
    } else {
        QFormLayout* animForm = addForm(body, card);
        auto* clipCombo = new QComboBox(card);
        clipCombo->addItem(QStringLiteral("(none / locomotion)"), QString());
        int clipIdx = animator->current_clip.empty() ? 0 : -1;
        for (const auto& c : clips) {
            clipCombo->addItem(qs(c), qs(c));
            if (c == animator->current_clip) clipIdx = clipCombo->count() - 1;
        }
        if (clipIdx < 0 && !animator->current_clip.empty()) {
            clipCombo->addItem(qs(animator->current_clip), qs(animator->current_clip));
            clipIdx = clipCombo->count() - 1;
        }
        clipCombo->setCurrentIndex(std::max(0, clipIdx));
        connect(clipCombo, &QComboBox::currentIndexChanged, this, [this, clipCombo, animator](int idx) {
            if (inspector_updating_ || idx < 0) return;
            const std::string next = ss(clipCombo->itemData(idx).toString());
            if (next == animator->current_clip) return;
            animator->current_clip = next;
            animator->clip_time = 0.0f;
            markDirty();
            afterSceneChanged(false, false);
            if (viewport_) viewport_->update();
        });
        animForm->addRow(QStringLiteral("Animator Clip"), clipCombo);

        auto* speedSpin = makeDoubleSpin(animator->speed, 0.1, 3.0, 0.02, 3, {}, card);
        connect(speedSpin, &QDoubleSpinBox::valueChanged, this, [this, animator, touchRoom](double val) {
            if (inspector_updating_) return;
            animator->speed = static_cast<float>(val);
            touchRoom();
        });
        animForm->addRow(QStringLiteral("Animator Speed"), speedSpin);

        auto* loopCheck = new QCheckBox(QStringLiteral("Loop animation"), card);
        loopCheck->setChecked(animator->loop);
        connect(loopCheck, &QCheckBox::toggled, this, [this, animator, touchRoom](bool on) {
            if (inspector_updating_) return;
            animator->loop = on;
            touchRoom();
        });
        animForm->addRow(QStringLiteral("Animator Loop"), loopCheck);

        auto* pausedCheck = new QCheckBox(QStringLiteral("Pause animation"), card);
        pausedCheck->setChecked(animator->paused);
        connect(pausedCheck, &QCheckBox::toggled, this, [this, animator, touchRoom](bool on) {
            if (inspector_updating_) return;
            animator->paused = on;
            touchRoom();
        });
        animForm->addRow(QStringLiteral("Animator Paused"), pausedCheck);

        auto* authCombo = new QComboBox(card);
        authCombo->addItem(QStringLiteral("Server Authoritative"), 0);
        authCombo->addItem(QStringLiteral("Owning Client Cosmetic"), 1);
        authCombo->setCurrentIndex(animator->playback_authority == 1 ? 1 : 0);
        connect(authCombo, &QComboBox::currentIndexChanged, this, [this, authCombo, animator, touchRoom](int idx) {
            if (inspector_updating_ || idx < 0) return;
            const int next = authCombo->itemData(idx).toInt();
            if (next == (animator->playback_authority == 1 ? 1 : 0)) return;
            animator->playback_authority = static_cast<uint8_t>(next);
            touchRoom();
        });
        animForm->addRow(QStringLiteral("Playback Authority"), authCombo);
    }

    // Editor preview controls (per-user, not saved with the room).
    auto& pv = project.avatar_preview;
    body->addWidget(makeSectionTitle(QStringLiteral("PREVIEW (EDITOR ONLY)"), card));
    auto* pinLabel = new QLabel(pv.preview_entity == entity
        ? QStringLiteral("Pinned preview for this entity in the Studio viewport.")
        : QStringLiteral("Viewport preview is pinned to another entity."), card);
    pinLabel->setObjectName(QStringLiteral("cardHint"));
    pinLabel->setWordWrap(true);
    body->addWidget(pinLabel);
    QFormLayout* pvForm = addForm(body, card);
    auto pinHere = [&pv, entity]() {
        if (pv.preview_entity != entity) {
            pv.preview_entity = entity;
            pv.time = 0.0f;
        }
    };

    auto* previewClipCombo = new QComboBox(card);
    {
        std::vector<std::string> preview_clips = clips;
        if (preview_clips.empty() && !pv.clip.empty()) preview_clips.push_back(pv.clip);
        int idx = 0;
        for (size_t i = 0; i < preview_clips.size(); ++i) {
            previewClipCombo->addItem(qs(preview_clips[i]), qs(preview_clips[i]));
            if (preview_clips[i] == pv.clip) idx = static_cast<int>(i);
        }
        if (previewClipCombo->count() == 0) {
            previewClipCombo->addItem(QStringLiteral("(no clips - asset unavailable)"), QString());
        }
        previewClipCombo->setCurrentIndex(idx);
        connect(previewClipCombo, &QComboBox::currentIndexChanged, this, [this, previewClipCombo, refreshSoon, entity](int sel) {
            if (inspector_updating_ || sel < 0) return;
            const std::string next = ss(previewClipCombo->itemData(sel).toString());
            if (next.empty()) return;
            auto& state = project.avatar_preview;
            state.preview_entity = entity;
            state.clip = next;
            state.time = 0.0f;
            state.playing = true;
            if (viewport_) viewport_->update();
            refreshSoon();
        });
        pvForm->addRow(QStringLiteral("Preview Clip"), previewClipCombo);
    }

    auto* pvSpeedSpin = makeDoubleSpin(pv.speed, 0.1, 3.0, 0.05, 2, {}, card);
    connect(pvSpeedSpin, &QDoubleSpinBox::valueChanged, this, [this, pinHere](double val) {
        if (inspector_updating_) return;
        pinHere();
        project.avatar_preview.speed = static_cast<float>(val);
        if (viewport_) viewport_->update();
    });
    pvForm->addRow(QStringLiteral("Preview Speed"), pvSpeedSpin);

    auto* pvLoopCheck = new QCheckBox(QStringLiteral("Loop preview"), card);
    pvLoopCheck->setChecked(pv.loop);
    connect(pvLoopCheck, &QCheckBox::toggled, this, [this, pinHere](bool on) {
        if (inspector_updating_) return;
        pinHere();
        project.avatar_preview.loop = on;
        if (viewport_) viewport_->update();
    });
    pvForm->addRow(QStringLiteral("Preview Loop"), pvLoopCheck);

    auto* pvBonesCheck = new QCheckBox(QStringLiteral("Show bones"), card);
    pvBonesCheck->setChecked(pv.show_bones && pv.bones_entity == entity);
    connect(pvBonesCheck, &QCheckBox::toggled, this, [this, pinHere, entity, refreshSoon](bool on) {
        if (inspector_updating_) return;
        auto& state = project.avatar_preview;
        pinHere();
        state.show_bones = on;
        if (on) state.bones_entity = entity;
        else if (state.bones_entity == entity) state.bones_entity = entt::null;
        if (viewport_) viewport_->update();
        refreshSoon();
    });
    pvForm->addRow(QStringLiteral("Bones Overlay"), pvBonesCheck);

    auto* pvBtnRow = new QHBoxLayout();
    pvBtnRow->setSpacing(6);
    auto* pvPinBtn = new QPushButton(QStringLiteral("Preview This Avatar"), card);
    auto* pvPlayBtn = new QPushButton(pv.playing ? QStringLiteral("Pause") : QStringLiteral("Play"), card);
    auto* pvRestartBtn = new QPushButton(QStringLiteral("Restart"), card);
    pvBtnRow->addWidget(pvPinBtn);
    pvBtnRow->addWidget(pvPlayBtn);
    pvBtnRow->addWidget(pvRestartBtn);
    pvBtnRow->addStretch(1);
    body->addLayout(pvBtnRow);
    connect(pvPinBtn, &QPushButton::clicked, this, [this, entity, refreshSoon]() {
        auto& state = project.avatar_preview;
        state.preview_entity = entity;
        state.time = 0.0f;
        state.playing = true;
        if (state.clip.empty()) state.clip = "Idle";
        if (viewport_) viewport_->update();
        refreshSoon();
    });
    connect(pvPlayBtn, &QPushButton::clicked, this, [this, pinHere, refreshSoon]() {
        pinHere();
        project.avatar_preview.playing = !project.avatar_preview.playing;
        if (viewport_) viewport_->update();
        refreshSoon();
    });
    connect(pvRestartBtn, &QPushButton::clicked, this, [this, pinHere]() {
        pinHere();
        project.avatar_preview.time = 0.0f;
        project.avatar_preview.playing = true;
        if (viewport_) viewport_->update();
    });

    float duration = 4.0f;
    if (auto* rt = crumblt::avatar::shared_renderer().runtime_for(static_cast<uint32_t>(entity))) {
        if (const auto* model = rt->model()) {
            const int idx = rt->resolve_script_clip(pv.clip);
            if (idx >= 0 && static_cast<size_t>(idx) < model->clips.size() &&
                model->clips[static_cast<size_t>(idx)].duration > 0.0f) {
                duration = model->clips[static_cast<size_t>(idx)].duration;
            }
        }
    }
    auto* pvTimeSpin = makeDoubleSpin(std::clamp(pv.time, 0.0f, duration), 0.0, duration, 0.02, 3, {}, card);
    connect(pvTimeSpin, &QDoubleSpinBox::valueChanged, this, [this, pinHere](double val) {
        if (inspector_updating_) return;
        pinHere();
        project.avatar_preview.time = static_cast<float>(val);
        if (viewport_) viewport_->update();
    });
    pvForm->addRow(QStringLiteral("Preview Time"), pvTimeSpin);

    if (playing) card->setEnabled(false);
}

void StudioWindow::addSchemaComponent(entt::entity entity, const crumblt::ecs::ComponentSchema& schema, void* comp, QVBoxLayout* layout) {
    const bool playing = session.is_playing.load();
    QFrame* card = addCard(layout, qs(schema.component), {});
    QFormLayout* form = addForm(cardBody(card), card);
    for (size_t i = 0; i < schema.field_count; ++i) {
        addFieldRow(form, schema.fields[i], comp, entity);
    }
    if (playing) card->setEnabled(false);
}

void StudioWindow::addFieldRow(QFormLayout* form, const crumblt::ecs::FieldSchema& field, void* comp, entt::entity entity) {
    using namespace crumblt::ecs;
    if (!form || !comp) return;
    char* base = static_cast<char*>(comp);
    const QString labelText = qs(field.name ? field.name : "");
    QWidget* host = form->parentWidget();

    auto afterEdit = [this, entity, field](bool scriptHeaderChanged) {
        markDirty();
        afterSceneChanged(false, false);
        if (scriptHeaderChanged) refreshScriptEditor();
    };

    switch (field.kind) {
        case FieldKind::String: {
            auto* v = reinterpret_cast<std::string*>(base + field.offset);
            auto* edit = new QLineEdit(qs(*v), host);
            connect(edit, &QLineEdit::editingFinished, this, [this, edit, v, afterEdit]() {
                if (inspector_updating_) return;
                const std::string next = ss(edit->text());
                if (next == *v) return;
                *v = next;
                afterEdit(true);
            });
            form->addRow(labelText, edit);
            break;
        }
        case FieldKind::Multiline: {
            auto* v = reinterpret_cast<std::string*>(base + field.offset);
            auto* edit = new QPlainTextEdit(qs(*v), host);
            edit->setMinimumHeight(90);
            edit->setMaximumHeight(150);
            edit->setLineWrapMode(QPlainTextEdit::NoWrap);
            QFont mono(QStringLiteral("Cascadia Mono, Consolas, monospace"));
            mono.setStyleHint(QFont::Monospace);
            mono.setPointSize(9);
            edit->setFont(mono);
            connect(edit, &QPlainTextEdit::textChanged, this, [this, edit, v, afterEdit]() {
                if (inspector_updating_) return;
                const std::string next = ss(edit->toPlainText());
                if (next == *v) return;
                *v = next;
                afterEdit(true);
            });
            form->addRow(labelText, edit);
            break;
        }
        case FieldKind::Vec3: {
            auto* v = reinterpret_cast<crumblt::math::Vec3*>(base + field.offset);
            const double step = std::max(0.01, static_cast<double>(field.drag_speed));
            QWidget* editor = makeVec3Editor(host, step, QString(),
                [v]() { return *v; },
                [this, v, afterEdit](const crumblt::math::Vec3& next) {
                    *v = next;
                    afterEdit(false);
                });
            form->addRow(labelText, editor);
            break;
        }
        case FieldKind::Color3: {
            auto* v = reinterpret_cast<crumblt::math::Vec3*>(base + field.offset);
            QDoubleSpinBox* sx = nullptr; QDoubleSpinBox* sy = nullptr; QDoubleSpinBox* sz = nullptr; QPushButton* pick = nullptr;
            QWidget* editor = makeColorEditor(host, *v,
                [this, v, afterEdit](const crumblt::math::Vec3& next) {
                    *v = next;
                    afterEdit(false);
                }, sx, sy, sz, pick);
            (void)sx; (void)sy; (void)sz; (void)pick;
            form->addRow(labelText, editor);
            break;
        }
        case FieldKind::Float: {
            auto* v = reinterpret_cast<float*>(base + field.offset);
            const double minV = field.has_range ? field.drag_min : -100000.0;
            const double maxV = field.has_range ? field.drag_max : 100000.0;
            const double step = std::max(0.005, static_cast<double>(field.drag_speed));
            auto* spin = makeDoubleSpin(*v, minV, maxV, step, 3, {}, host);
            connect(spin, &QDoubleSpinBox::valueChanged, this, [this, v, afterEdit](double val) {
                if (inspector_updating_) return;
                *v = static_cast<float>(val);
                afterEdit(false);
            });
            form->addRow(labelText, spin);
            break;
        }
        case FieldKind::Bool: {
            auto* v = reinterpret_cast<bool*>(base + field.offset);
            auto* check = new QCheckBox(host);
            check->setChecked(*v);
            connect(check, &QCheckBox::toggled, this, [this, v, afterEdit](bool on) {
                if (inspector_updating_) return;
                *v = on;
                afterEdit(false);
            });
            form->addRow(labelText, check);
            break;
        }
        case FieldKind::UInt32: {
            auto* v = reinterpret_cast<uint32_t*>(base + field.offset);
            auto* spin = new QSpinBox(host);
            spin->setRange(0, 2000000000);
            spin->setValue(static_cast<int>(*v));
            spin->setButtonSymbols(QAbstractSpinBox::NoButtons);
            connect(spin, &QSpinBox::valueChanged, this, [this, v, afterEdit](int val) {
                if (inspector_updating_) return;
                *v = static_cast<uint32_t>(std::max(0, val));
                afterEdit(false);
            });
            form->addRow(labelText, spin);
            break;
        }
        case FieldKind::UInt64: {
            auto* v = reinterpret_cast<uint64_t*>(base + field.offset);
            auto* edit = new QLineEdit(QString::number(static_cast<qulonglong>(*v)), host);
            connect(edit, &QLineEdit::editingFinished, this, [this, edit, v, afterEdit]() {
                if (inspector_updating_) return;
                bool ok = false;
                const qulonglong parsed = edit->text().trimmed().toULongLong(&ok);
                if (!ok) { edit->setText(QString::number(static_cast<qulonglong>(*v))); return; }
                if (parsed == *v) return;
                *v = static_cast<uint64_t>(parsed);
                afterEdit(false);
            });
            form->addRow(labelText, edit);
            break;
        }
        case FieldKind::Int64: {
            auto* v = reinterpret_cast<int64_t*>(base + field.offset);
            auto* edit = new QLineEdit(QString::number(static_cast<qlonglong>(*v)), host);
            connect(edit, &QLineEdit::editingFinished, this, [this, edit, v, afterEdit]() {
                if (inspector_updating_) return;
                bool ok = false;
                const qlonglong parsed = edit->text().trimmed().toLongLong(&ok);
                if (!ok) { edit->setText(QString::number(static_cast<qlonglong>(*v))); return; }
                if (parsed == *v) return;
                *v = static_cast<int64_t>(parsed);
                afterEdit(false);
            });
            form->addRow(labelText, edit);
            break;
        }
        case FieldKind::EulerDeg: {
            auto* v = reinterpret_cast<crumblt::math::Quat*>(base + field.offset);
            const crumblt::math::Vec3 euler = crumblt::studio_render::quat_to_euler_deg(*v);
            auto* w = new QWidget(host);
            auto* lay = new QHBoxLayout(w);
            lay->setContentsMargins(0, 0, 0, 0);
            lay->setSpacing(4);
            QDoubleSpinBox* sx = makeDoubleSpin(euler.x, -3600.0, 3600.0, 0.5, 1, QStringLiteral("X "), w);
            QDoubleSpinBox* sy = makeDoubleSpin(euler.y, -3600.0, 3600.0, 0.5, 1, QStringLiteral("Y "), w);
            QDoubleSpinBox* sz = makeDoubleSpin(euler.z, -3600.0, 3600.0, 0.5, 1, QStringLiteral("Z "), w);
            lay->addWidget(sx, 1);
            lay->addWidget(sy, 1);
            lay->addWidget(sz, 1);
            auto apply = [this, v, sx, sy, sz, afterEdit]() {
                *v = crumblt::studio_render::euler_deg_to_quat(crumblt::math::Vec3(
                    static_cast<float>(sx->value()), static_cast<float>(sy->value()), static_cast<float>(sz->value())));
                afterEdit(false);
            };
            for (QDoubleSpinBox* s : {sx, sy, sz}) QObject::connect(s, &QDoubleSpinBox::valueChanged, w, [apply](double) { apply(); });
            form->addRow(labelText, w);
            break;
        }
    }
}

void StudioWindow::buildServiceInspector(const std::string& service, QVBoxLayout* layout) {
    using namespace crumblt::ecs;
    const std::string svc = canonical_service_name(service.empty() ? std::string("Workspace") : service);
    const std::string disp = service_display_name(svc);
    const bool playing = session.is_playing.load();

    auto* meta = new QLabel(QStringLiteral("Service  ·  %1").arg(qs(svc)), inspector_body_);
    meta->setObjectName(QStringLiteral("entityMeta"));
    layout->addWidget(meta);
    auto* title = new QLabel(qs(disp), inspector_body_);
    title->setObjectName(QStringLiteral("entityTitle"));
    layout->addWidget(title);
    if (playing) {
        auto* ro = new QLabel(QStringLiteral("Play Mode is active. Stop Play Mode to edit room settings."), inspector_body_);
        ro->setObjectName(QStringLiteral("warningText"));
        ro->setWordWrap(true);
        layout->addWidget(ro);
    }

    auto commitRoomSettings = [this]() {
        set_room_settings(registry, project.room_settings);
        markDirty();
        afterSceneChanged(false, false);
        if (viewport_) viewport_->update();
    };

    auto addRoomVec = [&](QFormLayout* form, const QString& label, crumblt::math::Vec3& vec, double step) {
        form->addRow(label, makeVec3Editor(inspector_body_, step, QString(),
            [&vec]() { return vec; },
            [&vec, commitRoomSettings](const crumblt::math::Vec3& next) {
                vec = next;
                commitRoomSettings();
            }));
    };
    auto addRoomColor = [&](QFormLayout* form, const QString& label, crumblt::math::Vec3& vec) {
        QDoubleSpinBox* sx = nullptr; QDoubleSpinBox* sy = nullptr; QDoubleSpinBox* sz = nullptr; QPushButton* pick = nullptr;
        QWidget* editor = makeColorEditor(inspector_body_, vec,
            [&vec, commitRoomSettings](const crumblt::math::Vec3& next) {
                vec = next;
                commitRoomSettings();
            }, sx, sy, sz, pick);
        (void)sx; (void)sy; (void)sz; (void)pick;
        form->addRow(label, editor);
    };

    if (svc == "Workspace") {
        layout->addWidget(makeSectionTitle(QStringLiteral("WORLD (WORKSPACE)"), inspector_body_));
        QFrame* rules = addCard(layout, QStringLiteral("Space Rules"),
            QStringLiteral("Space rules for this room. They live on the Workspace service and are saved in room_settings."));
        QFormLayout* form = addForm(cardBody(rules), rules);

        auto* idEdit = new QLineEdit(qs(project.room_settings.space_id), rules);
        connect(idEdit, &QLineEdit::editingFinished, this, [this, idEdit, commitRoomSettings]() {
            if (inspector_updating_) return;
            const std::string next = ss(idEdit->text());
            if (next == project.room_settings.space_id) return;
            project.room_settings.space_id = next;
            commitRoomSettings();
        });
        form->addRow(QStringLiteral("Space ID"), idEdit);

        auto* nameEdit = new QLineEdit(qs(project.room_settings.name), rules);
        connect(nameEdit, &QLineEdit::editingFinished, this, [this, nameEdit, commitRoomSettings]() {
            if (inspector_updating_) return;
            const std::string next = ss(nameEdit->text());
            if (next == project.room_settings.name) return;
            project.room_settings.name = next;
            commitRoomSettings();
        });
        form->addRow(QStringLiteral("Space Name"), nameEdit);

        addRoomVec(form, QStringLiteral("Gravity"), project.room_settings.gravity, 0.05);
        addRoomVec(form, QStringLiteral("Bounds Min"), project.room_settings.bounds_min, 0.25);
        addRoomVec(form, QStringLiteral("Bounds Max"), project.room_settings.bounds_max, 0.25);

        auto* occSpin = new QSpinBox(rules);
        occSpin->setRange(1, 100000);
        occSpin->setValue(static_cast<int>(std::clamp<uint32_t>(project.room_settings.max_occupants, 1u, 100000u)));
        occSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
        connect(occSpin, &QSpinBox::valueChanged, this, [this, commitRoomSettings](int val) {
            if (inspector_updating_) return;
            project.room_settings.max_occupants = static_cast<uint32_t>(std::clamp(val, 1, 100000));
            commitRoomSettings();
        });
        form->addRow(QStringLiteral("Max Occupants"), occSpin);

        auto* interestSpin = makeDoubleSpin(project.room_settings.interest_radius, 0.0, 100000.0, 0.5, 2, {}, rules);
        connect(interestSpin, &QDoubleSpinBox::valueChanged, this, [this, commitRoomSettings](double val) {
            if (inspector_updating_) return;
            project.room_settings.interest_radius = static_cast<float>(val);
            commitRoomSettings();
        });
        form->addRow(QStringLiteral("Interest Radius"), interestSpin);

        auto* animPrevCheck = new QCheckBox(QStringLiteral("Animated Avatar Preview"), rules);
        animPrevCheck->setChecked(project.avatar_preview.animated_preview);
        animPrevCheck->setToolTip(QStringLiteral("On = skinned rig in Studio; off = capsule-only preview. Play Mode always uses the animated rig."));
        connect(animPrevCheck, &QCheckBox::toggled, this, [this](bool on) {
            if (inspector_updating_) return;
            project.avatar_preview.animated_preview = on;
            if (viewport_) viewport_->update();
        });
        form->addRow(QStringLiteral("Animated Avatars"), animPrevCheck);
        auto* animPrevHint = new QLabel(QStringLiteral("Animated Avatar Preview toggles the Studio edit preview only; Play Mode always renders the animated rig."), rules);
        animPrevHint->setObjectName(QStringLiteral("cardHint"));
        animPrevHint->setWordWrap(true);
        cardBody(rules)->addWidget(animPrevHint);

        // Quick add row.
        auto* quickRow = new QHBoxLayout();
        quickRow->setSpacing(6);
        auto* addPartBtn = new QPushButton(QStringLiteral("+ Part"), rules);
        auto* addLightBtn = new QPushButton(QStringLiteral("+ Light"), rules);
        auto* addScriptBtn = new QPushButton(QStringLiteral("+ Luau Script"), rules);
        addPartBtn->setToolTip(QStringLiteral("Add a Part to World"));
        addLightBtn->setToolTip(QStringLiteral("Add a Light to World (no physical body)"));
        addScriptBtn->setToolTip(QStringLiteral("Add a Luau Server Script to World"));
        quickRow->addWidget(addPartBtn);
        quickRow->addWidget(addLightBtn);
        quickRow->addWidget(addScriptBtn);
        quickRow->addStretch(1);
        cardBody(rules)->addLayout(quickRow);
        connect(addPartBtn, &QPushButton::clicked, this, [this]() { addPart("Workspace", 0, std::string(), false); });
        connect(addLightBtn, &QPushButton::clicked, this, [this]() { addLight("Workspace", 0, std::string()); });
        connect(addScriptBtn, &QPushButton::clicked, this, [this]() { addScript("Workspace", "luau", "Server", false, 0, std::string()); });

        QFrame* stats = addCard(layout, QStringLiteral("World Stats"));
        QFormLayout* sf = addForm(cardBody(stats), stats);
        const ServiceStats st = serviceStats(registry, svc);
        sf->addRow(QStringLiteral("Entities"), new QLabel(QString::number(st.entities), stats));
        sf->addRow(QStringLiteral("Scripts"), new QLabel(QString::number(st.scripts), stats));
        sf->addRow(QStringLiteral("Avatars"), new QLabel(QString::number(st.avatars), stats));
        auto* hint = new QLabel(QStringLiteral("0 interest radius = replicate everything. Space fields are saved in room_settings."), stats);
        hint->setObjectName(QStringLiteral("cardHint"));
        hint->setWordWrap(true);
        cardBody(stats)->addWidget(hint);
    } else if (svc == "Lighting") {
        layout->addWidget(makeSectionTitle(QStringLiteral("ATMOSPHERE (LIGHTING)"), inspector_body_));
        QFrame* atm = addCard(layout, QStringLiteral("Atmosphere"),
            QStringLiteral("Room settings singleton; Sun and Post FX are non-physical effects stored in this service."));
        QFormLayout* form = addForm(cardBody(atm), atm);
        addRoomColor(form, QStringLiteral("Ambient"), project.room_settings.lighting_ambient);
        addRoomColor(form, QStringLiteral("Key Ambient"), project.room_settings.lighting_key_ambient);
        addRoomColor(form, QStringLiteral("Sky / Clear"), project.room_settings.lighting_sky);

        // Quick add row.
        auto* quickRow = new QHBoxLayout();
        quickRow->setSpacing(6);
        auto* addSunBtn = new QPushButton(QStringLiteral("+ Sun"), atm);
        auto* addVigBtn = new QPushButton(QStringLiteral("+ Vignette"), atm);
        quickRow->addWidget(addSunBtn);
        quickRow->addWidget(addVigBtn);
        quickRow->addStretch(1);
        cardBody(atm)->addLayout(quickRow);
        connect(addSunBtn, &QPushButton::clicked, this, [this]() { addSun("Lighting", 0, std::string()); });
        connect(addVigBtn, &QPushButton::clicked, this, [this]() { addPostEffect("Lighting", "vignette", 0, std::string()); });

        QFrame* rq = addCard(layout, QStringLiteral("Render Quality"),
            QStringLiteral("Per-user preview setting; not saved in the room."));
        QFormLayout* rqf = addForm(cardBody(rq), rq);
        auto* tierCombo = new QComboBox(rq);
        tierCombo->addItems({QStringLiteral("Primitive"), QStringLiteral("Standard"), QStringLiteral("Ray Traced")});
        const auto curTier = crumblt::studio_render::quality_tier();
        tierCombo->setCurrentIndex(curTier == crumblt::render::QualityTier::RayTraced ? 2
                                   : (curTier == crumblt::render::QualityTier::Standard ? 1 : 0));
        connect(tierCombo, &QComboBox::currentIndexChanged, this, [this, tierCombo](int idx) {
            if (inspector_updating_ || idx < 0) return;
            crumblt::studio_render::set_quality_tier(
                idx == 2 ? crumblt::render::QualityTier::RayTraced
                         : (idx == 1 ? crumblt::render::QualityTier::Standard : crumblt::render::QualityTier::Primitive));
            syncActionStates();
            if (viewport_) viewport_->update();
        });
        rqf->addRow(QStringLiteral("Quality Tier"), tierCombo);

        auto* aaCombo = new QComboBox(rq);
        aaCombo->addItems({QStringLiteral("Off"), QStringLiteral("FXAA"), QStringLiteral("Dynamic")});
        const auto curAA = crumblt::render::aa_mode();
        aaCombo->setCurrentIndex(curAA == crumblt::render::AntiAliasingMode::Dynamic ? 2
                                 : (curAA == crumblt::render::AntiAliasingMode::FXAA ? 1 : 0));
        connect(aaCombo, &QComboBox::currentIndexChanged, this, [this, aaCombo](int idx) {
            if (inspector_updating_ || idx < 0) return;
            crumblt::render::set_aa_mode(
                idx == 2 ? crumblt::render::AntiAliasingMode::Dynamic
                         : (idx == 1 ? crumblt::render::AntiAliasingMode::FXAA : crumblt::render::AntiAliasingMode::Off));
            syncActionStates();
            if (viewport_) viewport_->update();
        });
        rqf->addRow(QStringLiteral("Anti-Aliasing"), aaCombo);

        auto* tierHint = new QLabel(QStringLiteral("Ray Traced is a software tracer (no RT cores needed). Dynamic AA = FXAA + jittered temporal accumulation."), rq);
        tierHint->setObjectName(QStringLiteral("cardHint"));
        tierHint->setWordWrap(true);
        cardBody(rq)->addWidget(tierHint);

        QFrame* stats = addCard(layout, QStringLiteral("Atmosphere Stats"));
        QFormLayout* sf = addForm(cardBody(stats), stats);
        sf->addRow(QStringLiteral("Sun effects"), new QLabel(QString::number(registry.view<const SunField>().size()), stats));
        sf->addRow(QStringLiteral("Post FX effects"), new QLabel(QString::number(registry.view<const PostEffect>().size()), stats));
        auto* hint = new QLabel(QStringLiteral("Lighting is a room singleton stored in room_settings (not an entity)."), stats);
        hint->setObjectName(QStringLiteral("cardHint"));
        hint->setWordWrap(true);
        cardBody(stats)->addWidget(hint);

        auto* doneBtn = new QPushButton(QStringLiteral("Done"), inspector_body_);
        doneBtn->setObjectName(QStringLiteral("accentButton"));
        doneBtn->setToolTip(QStringLiteral("Close the Atmosphere inspector"));
        connect(doneBtn, &QPushButton::clicked, this, [this]() { clearSelection(); });
        layout->addWidget(doneBtn);
        if (playing) doneBtn->setEnabled(true);
    } else {
        // ServerScriptStorage, ServerStorage, ReplicatedStorage (and unknown services).
        layout->addWidget(makeSectionTitle(qs(disp).toUpper(), inspector_body_));
        const bool replicated = (svc == "ReplicatedStorage");
        QFrame* card = addCard(layout, qs(disp),
            replicated ? QStringLiteral("Shared service: replicated to clients (Shared / ReplicatedStorage).")
                       : QStringLiteral("Server-only service: not replicated to clients (ServerModules / ServerVault)."));
        QFormLayout* form = addForm(cardBody(card), card);
        const ServiceStats st = serviceStats(registry, svc);
        form->addRow(QStringLiteral("Entities in service"), new QLabel(QString::number(st.entities), card));
        form->addRow(QStringLiteral("Scripts in service"), new QLabel(QString::number(st.scripts), card));
        if (!playing) {
            auto* quickRow = new QHBoxLayout();
            quickRow->setSpacing(6);
            auto* addLuauBtn = new QPushButton(QStringLiteral("+ Luau Server Script"), card);
            auto* addModBtn = new QPushButton(QStringLiteral("+ Luau ModuleScript"), card);
            quickRow->addWidget(addLuauBtn);
            quickRow->addWidget(addModBtn);
            quickRow->addStretch(1);
            cardBody(card)->addLayout(quickRow);
            connect(addLuauBtn, &QPushButton::clicked, this, [this, svc]() { addScript(svc, "luau", "Server", false, 0, std::string()); });
            connect(addModBtn, &QPushButton::clicked, this, [this, svc]() { addScript(svc, "luau", "Server", true, 0, std::string()); });
        }
        auto* hint = new QLabel(QStringLiteral("%1 (%2) is a built-in service. Use the Hierarchy context menu to add scripts, effects or entities.").arg(qs(disp), qs(svc)), inspector_body_);
        hint->setObjectName(QStringLiteral("cardHint"));
        hint->setWordWrap(true);
        layout->addWidget(hint);
    }
}

// ---------------------------------------------------------------------------
// Script editor
// ---------------------------------------------------------------------------
QString StudioWindow::readScriptFile(const std::string& modulePath, bool& ok) {
    ok = false;
    if (modulePath.empty()) return {};
    const std::string resolved = crumblt::studio_play::resolve_script_path_studio(modulePath);
    std::ifstream in(resolved, std::ios::binary);
    if (!in.is_open()) return {};
    ok = true;
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return qs(content);
}

bool StudioWindow::writeScriptFile(const std::string& modulePath, const std::string& source, QString& error) {
    if (modulePath.empty()) {
        error = QStringLiteral("Save failed: set Module path first.");
        return false;
    }
    if (!crumblt::studio_project::is_safe_subpath("scripts", modulePath, { ".wat", ".wasm", ".luau" })) {
        error = QStringLiteral("Save blocked: path must stay inside scripts/ and end with .wat, .wasm or .luau.");
        return false;
    }
    std::error_code ec;
    const std::filesystem::path target(modulePath);
    if (target.has_parent_path()) std::filesystem::create_directories(target.parent_path(), ec);
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        error = QStringLiteral("Save failed: cannot write %1").arg(qs(modulePath));
        return false;
    }
    out << source;
    out.close();
    if (!out) {
        error = QStringLiteral("Save failed while writing %1").arg(qs(modulePath));
        return false;
    }
    return true;
}

bool StudioWindow::handleScriptAction(const QString& action, entt::entity entity, QString& feedback) {
    using namespace crumblt::ecs;
    auto* script = registry.valid(entity) ? registry.try_get<Script>(entity) : nullptr;
    if (!script) {
        feedback = QStringLiteral("No script selected.");
        return false;
    }
    const std::string modulePath = script->module_path;
    if (action == QLatin1String("save")) {
        if (modulePath.empty()) {
            feedback = QStringLiteral("Save failed: set Module path first.");
            return false;
        }
        if (!crumblt::studio_project::is_safe_subpath("scripts", modulePath, { ".wat", ".wasm", ".luau" })) {
            feedback = QStringLiteral("Save blocked: path must stay inside scripts/ and end with .wat, .wasm or .luau.");
            return false;
        }
        QString err;
        if (!writeScriptFile(modulePath, script->script_source, err)) {
            feedback = err;
            return false;
        }
        feedback = QStringLiteral("Saved %1 bytes to %2").arg(script->script_source.size()).arg(qs(modulePath));
        project.status_message = "Saved script source to " + modulePath;
        return true;
    }
    if (action == QLatin1String("validate")) {
        if (modulePath.empty()) {
            feedback = QStringLiteral("Validate failed: set Module path first.");
            return false;
        }
        ScriptModuleInfo info;
        if (console.validate_script_file(modulePath, info, false, script->runtime)) {
            console.script_modules[info.name] = info;
            console.drain_luau_output(info);
            feedback = QStringLiteral("Valid: %1 (%2)").arg(qs(info.name), qs(info.runtime));
            project.status_message = "Validated script " + modulePath;
            syncConsole();
            return true;
        }
        if (!info.luau_output.empty()) {
            console.drain_luau_output(info);
            syncConsole();
        }
        feedback = QStringLiteral("Invalid: %1").arg(qs(info.error));
        return false;
    }
    if (action == QLatin1String("reload") || action == QLatin1String("load")) {
        if (modulePath.empty()) {
            feedback = QStringLiteral("Reload failed: set Module path first.");
            return false;
        }
        const std::string resolved = crumblt::studio_play::resolve_script_path_studio(modulePath);
        bool ok = false;
        const QString content = readScriptFile(modulePath, ok);
        if (!ok) {
            feedback = QStringLiteral("Reload failed: cannot open %1").arg(qs(resolved));
            return false;
        }
        if (content.isEmpty()) {
            feedback = QStringLiteral("Reload failed: script is empty (%1)").arg(qs(resolved));
            return false;
        }
        script->script_source = ss(content);
        markDirty();
        feedback = QStringLiteral("Loaded %1 (%2 bytes)").arg(qs(resolved)).arg(content.size());
        project.status_message = "Loaded script source from " + resolved;
        return true;
    }
    feedback = QStringLiteral("Unknown script action: %1").arg(action);
    return false;
}

void StudioWindow::refreshScriptEditor() {
    if (!tabs_) return;
    const bool playing = session.is_playing.load();
    script_updating_ = true;

    // Drop tabs whose entity was deleted or is no longer a Script/ModuleScript.
    for (size_t i = 0; i < script_tabs_.size();) {
        const entt::entity e = script_tabs_[i].entity;
        if (!registry.valid(e) || !registry.try_get<crumblt::ecs::Script>(e)) {
            QWidget* page = script_tabs_[i].page;
            {
                const QSignalBlocker blocker(tabs_);
                const int widgetIndex = tabs_->indexOf(page);
                if (widgetIndex > 0) tabs_->removeTab(widgetIndex);
            }
            script_tabs_.erase(script_tabs_.begin() + static_cast<std::ptrdiff_t>(i));
            if (page) page->deleteLater();
            continue;
        }
        ++i;
    }

    // The active script is whichever script tab page is currently shown.
    edit_script_entity_ = entt::null;
    QWidget* current = tabs_->currentWidget();
    if (current && current != viewport_page_) {
        for (const ScriptTab& tab : script_tabs_) {
            if (tab.page == current) { edit_script_entity_ = tab.entity; break; }
        }
    }

    for (ScriptTab& tab : script_tabs_) {
        auto* script = registry.try_get<crumblt::ecs::Script>(tab.entity);
        if (!script) continue;
        if (tab.header) {
            const std::string name = crumblt::studio_scene::entity_display_name(registry, tab.entity);
            tab.header->setText(QStringLiteral("%1  ·  %2  ·  context: %3  ·  runtime: %4  ·  module: %5")
                .arg(qs(name),
                     script->is_module ? QStringLiteral("ModuleScript (require-able, no auto-run)") : QStringLiteral("Script"),
                     qs(script->script_context), qs(script->runtime),
                     script->module_path.empty() ? QStringLiteral("(not set)") : qs(script->module_path)));
        }

        // Server-only service warning: client-runnable scripts or modules placed
        // in a non-replicated service only work locally in Studio Play.
        QString warning;
        const std::string svc = entity_service(registry, tab.entity);
        const bool serverOnly = (svc == "ServerScriptStorage" || svc == "ServerStorage" || svc.rfind("PlayerStorage", 0) == 0);
        const std::string svcLabel = crumblt::ecs::service_display_name(svc);
        if (serverOnly && script->is_module) {
            warning = QStringLiteral("%1 is server-only: clients cannot require this ModuleScript. Put shared modules in Shared (ReplicatedStorage) or World (Workspace).").arg(qs(svcLabel));
        } else if (serverOnly) {
            crumblt::ecs::ScriptContext ctx = crumblt::ecs::ScriptContext::Server;
            if (crumblt::ecs::script_context_from_name(script->script_context, ctx) &&
                crumblt::ecs::script_context_runs_on_client(ctx, true)) {
                warning = QStringLiteral("%1 is server-only: this %2 script runs only in Studio Play here. Move it to Shared (ReplicatedStorage) or World (Workspace) to run for clients online.")
                    .arg(qs(svcLabel), qs(script->script_context));
            }
        }
        if (tab.warning) {
            tab.warning->setText(warning);
            tab.warning->setVisible(!warning.isEmpty());
        }

        if (tab.edit) {
            const QString source = qs(script->script_source);
            if (tab.edit->toPlainText() != source) {
                const QSignalBlocker blocker(tab.edit);
                tab.edit->setPlainText(source);
            }
            tab.edit->setReadOnly(playing);
            tab.edit->setPlaceholderText(playing
                ? QStringLiteral("Script source is read-only while Play Mode is active.")
                : QStringLiteral("Write script source here, then press Run / Reload."));
            if (auto* code = qobject_cast<ScriptCodeEditor*>(tab.edit))
                code->setLanguage(script->runtime == "luau" ? QStringLiteral("luau") : QStringLiteral("wasm"));
        }
        if (tab.save_btn) tab.save_btn->setEnabled(!playing);
        if (tab.validate_btn) tab.validate_btn->setEnabled(!playing);
        if (tab.reload_btn) tab.reload_btn->setEnabled(!playing);
        if (tab.run_btn) tab.run_btn->setEnabled(true);
        if (tab.stop_btn) tab.stop_btn->setEnabled(playing);
        if (tab.feedback_label) {
            if (tab.feedback.isEmpty()) {
                tab.feedback_label->clear();
                tab.feedback_label->hide();
            } else {
                tab.feedback_label->setText(tab.feedback);
                tab.feedback_label->setStyleSheet(tab.feedback_error || feedbackIsBad(tab.feedback)
                    ? QStringLiteral("color: #FF6B72; font-size: 11px;")
                    : QStringLiteral("color: #64E08A; font-size: 11px;"));
                tab.feedback_label->show();
            }
        }
        if (tab.feedback_help_btn) {
            const bool show_help = !tab.feedback.isEmpty() && (tab.feedback_error || !tab.feedback_topic.isEmpty());
            tab.feedback_help_btn->setVisible(show_help);
            if (show_help) tab.feedback_help_btn->setText(QStringLiteral("What does this mean?"));
        }
        const int widgetIndex = tabs_->indexOf(tab.page);
        if (widgetIndex >= 0) tabs_->setTabText(widgetIndex, scriptTabTitle(registry, tab.entity));
    }

    const bool activeScript = edit_script_entity_ != entt::null &&
                              registry.valid(edit_script_entity_) &&
                              registry.try_get<crumblt::ecs::Script>(edit_script_entity_) != nullptr;
    if (act_script_save_) act_script_save_->setEnabled(!playing && activeScript);
    if (act_script_validate_) act_script_validate_->setEnabled(!playing && activeScript);
    if (act_script_reload_) act_script_reload_->setEnabled(!playing && activeScript);
    if (act_script_run_) act_script_run_->setEnabled(activeScript);
    if (act_script_stop_) act_script_stop_->setEnabled(playing);
    script_updating_ = false;
    syncActionStates();
}
// ---------------------------------------------------------------------------
// Console + action state sync
// ---------------------------------------------------------------------------
void StudioWindow::syncConsole() {
    if (console_view_) {
        if (console.lines.size() < console_lines_rendered_) {
            console_view_->clear();
            console_lines_rendered_ = 0;
        }
        if (console_lines_rendered_ < console.lines.size()) {
            for (size_t i = console_lines_rendered_; i < console.lines.size(); ++i) {
                const ConsoleLine& line = console.lines[i];
                QString text = qs(line.text).toHtmlEscaped();
                text.replace(QLatin1Char('\n'), QStringLiteral("<br>"));
                const QString color = accentColorForLevel(static_cast<int>(line.level));
                console_view_->append(QStringLiteral("<span style=\"color:%1; white-space:pre-wrap;\">%2</span>").arg(color, text));
            }
            console_lines_rendered_ = console.lines.size();
            console_view_->verticalScrollBar()->setValue(console_view_->verticalScrollBar()->maximum());
        }
        console.scroll_to_bottom = false;
    }
    if (console_pending_) {
        if (console.pending_command.empty()) {
            console_pending_->hide();
        } else {
            console_pending_->setText(QStringLiteral("Pending: %1  — press Enter again to force.").arg(qs(console.pending_command)));
            console_pending_->show();
        }
    }
    if (act_console_) {
        const QSignalBlocker blocker(act_console_);
        act_console_->setChecked(console.open);
    }
}

void StudioWindow::syncActionStates() {
    const bool playing = session.is_playing.load();
    auto actionProp = [this](const char* name) -> QAction* {
        return qobject_cast<QAction*>(property(name).value<QObject*>());
    };
    for (const char* prop : {"actNew", "actOpen", "actSave", "actSaveAs", "actImport", "actPublish"}) {
        if (QAction* a = actionProp(prop)) a->setEnabled(!playing);
    }
    if (QAction* a = actionProp("actFocus")) a->setEnabled(!playing);

    if (act_play_) act_play_->setEnabled(true);
    if (act_reload_scripts_) act_reload_scripts_->setEnabled(playing);

    // Gizmo actions.
    for (QAction* a : {act_gizmo_move_, act_gizmo_rotate_, act_gizmo_scale_, act_gizmo_local_, act_gizmo_snap_, act_gizmo_show_}) {
        if (a) a->setEnabled(!playing);
    }
    if (act_gizmo_move_) act_gizmo_move_->setChecked(gizmo.operation == ImGuizmo::TRANSLATE);
    if (act_gizmo_rotate_) act_gizmo_rotate_->setChecked(gizmo.operation == ImGuizmo::ROTATE);
    if (act_gizmo_scale_) act_gizmo_scale_->setChecked(gizmo.operation == ImGuizmo::SCALE);
    if (act_gizmo_local_) act_gizmo_local_->setText(gizmo.mode == ImGuizmo::LOCAL ? QStringLiteral("Local") : QStringLiteral("World"));
    if (act_gizmo_snap_) act_gizmo_snap_->setChecked(gizmo.snap);
    if (act_gizmo_show_) act_gizmo_show_->setChecked(gizmo.enabled);

    // Quality tiers / AA / autosave.
    const auto tier = crumblt::studio_render::quality_tier();
    if (act_tier_primitive_) act_tier_primitive_->setChecked(tier == crumblt::render::QualityTier::Primitive);
    if (act_tier_standard_) act_tier_standard_->setChecked(tier == crumblt::render::QualityTier::Standard);
    if (act_tier_rt_) act_tier_rt_->setChecked(tier == crumblt::render::QualityTier::RayTraced);
    const auto aa = crumblt::render::aa_mode();
    if (act_aa_off_) act_aa_off_->setChecked(aa == crumblt::render::AntiAliasingMode::Off);
    if (act_aa_fxaa_) act_aa_fxaa_->setChecked(aa == crumblt::render::AntiAliasingMode::FXAA);
    if (act_aa_dynamic_) act_aa_dynamic_->setChecked(aa == crumblt::render::AntiAliasingMode::Dynamic);
    if (act_auto_save_) act_auto_save_->setChecked(console.autosave_enabled);

    // Account actions.
    if (act_account_label_) {
        if (project.account_signed_in) {
            std::string face = project.account_display_name;
            if (face.empty()) face = project.account_username.empty() ? project.account_email : ("@" + project.account_username);
            act_account_label_->setText(QStringLiteral("Signed in: %1").arg(qs(face)));
        } else {
            act_account_label_->setText(QStringLiteral("Not signed in"));
        }
    }
    if (act_login_) act_login_->setVisible(!project.account_signed_in);
    if (act_logout_) act_logout_->setVisible(project.account_signed_in);

    // Hierarchy / assets / inspector editability.
    if (hierarchy_filter_) hierarchy_filter_->setEnabled(!playing);
    if (hierarchy_) hierarchy_->setEnabled(!playing);
    for (const char* name : {"hierarchyAddPart", "hierarchyAddLight", "hierarchyAddSun", "hierarchyDup", "hierarchyDel"}) {
        if (QPushButton* b = findChild<QPushButton*>(QString::fromLatin1(name))) b->setEnabled(!playing);
    }
    if (asset_models_) asset_models_->setEnabled(!playing);
    if (asset_textures_) asset_textures_->setEnabled(!playing);
    for (const char* name : {"assetImportButton", "assetRefreshButton"}) {
        if (QPushButton* b = findChild<QPushButton*>(QString::fromLatin1(name))) b->setEnabled(!playing);
    }
    if (inspector_body_) inspector_body_->setEnabled(!playing && !inspector_updating_);

    // Script buttons: each open tab's action row is enabled only while not
    // playing; the Window actions apply to the active script tab.
    for (const ScriptTab& tab : script_tabs_) {
        if (tab.save_btn) tab.save_btn->setEnabled(!playing);
        if (tab.validate_btn) tab.validate_btn->setEnabled(!playing);
        if (tab.reload_btn) tab.reload_btn->setEnabled(!playing);
        if (tab.run_btn) tab.run_btn->setEnabled(true);
        if (tab.stop_btn) tab.stop_btn->setEnabled(playing);
    }
    const bool hasScript = edit_script_entity_ != entt::null && registry.valid(edit_script_entity_) &&
                           registry.try_get<crumblt::ecs::Script>(edit_script_entity_) != nullptr;
    for (QAction* a : {act_script_save_, act_script_validate_, act_script_reload_}) {
        if (a) a->setEnabled(!playing && hasScript);
    }
    if (act_script_run_) act_script_run_->setEnabled(hasScript);
    if (act_script_stop_) act_script_stop_->setEnabled(playing);

    updateWindowTitle();
}

// ===========================================================================
// M5 GUI Editor dock
// ===========================================================================

namespace {

class GuiTreeWidget : public QTreeWidget {
public:
    std::function<void(uint32_t, uint32_t)> onReparent;
    explicit GuiTreeWidget(QWidget* parent = nullptr) : QTreeWidget(parent) {}
protected:
    void dragMoveEvent(QDragMoveEvent* event) override { event->acceptProposedAction(); }
    void dropEvent(QDropEvent* event) override {
        QTreeWidgetItem* dragged = currentItem();
        QTreeWidgetItem* target = itemAt(event->position().toPoint());
        event->accept();
        if (!dragged || !target || dragged == target) return;
        const uint32_t src = dragged->data(0, Qt::UserRole).toUInt();
        const uint32_t dst = target->data(0, Qt::UserRole).toUInt();
        if (onReparent && src != 0 && dst != 0) onReparent(src, dst);
    }
};

QString guiColorToHex(const crumblt::gui::GuiColor3& c) {
    const QColor col = QColor::fromRgbF(
        std::clamp(c.r, 0.0f, 1.0f), std::clamp(c.g, 0.0f, 1.0f), std::clamp(c.b, 0.0f, 1.0f));
    return col.name(QColor::HexRgb).toUpper();
}

bool guiParseHex(QString text, crumblt::gui::GuiColor3& out) {
    text = text.trimmed();
    if (!text.startsWith(QLatin1Char('#'))) text.prepend(QLatin1Char('#'));
    const QColor col(text);
    if (!col.isValid()) return false;
    out.r = static_cast<float>(col.redF());
    out.g = static_cast<float>(col.greenF());
    out.b = static_cast<float>(col.blueF());
    return true;
}

QStringList guiEnumNames(const std::string& prop) {
    if (prop == "MouseFilter") return {QStringLiteral("Stop"), QStringLiteral("Pass"), QStringLiteral("Ignore")};
    if (prop == "TextXAlignment") return {QStringLiteral("Left"), QStringLiteral("Right"), QStringLiteral("Center")};
    if (prop == "TextYAlignment") return {QStringLiteral("Top"), QStringLiteral("Center"), QStringLiteral("Bottom")};
    if (prop == "ScaleType") return {QStringLiteral("Stretch"), QStringLiteral("Slice"), QStringLiteral("Tile"), QStringLiteral("Fit")};
    if (prop == "SortOrder") return {QStringLiteral("LayoutOrder"), QStringLiteral("Name"), QStringLiteral("Index")};
    if (prop == "FillDirection") return {QStringLiteral("Horizontal"), QStringLiteral("Vertical")};
    if (prop == "HorizontalAlignment") return {QStringLiteral("Left"), QStringLiteral("Center"), QStringLiteral("Right")};
    if (prop == "VerticalAlignment") return {QStringLiteral("Top"), QStringLiteral("Center"), QStringLiteral("Bottom")};
    if (prop == "AutomaticSize" || prop == "AutomaticCanvasSize")
        return {QStringLiteral("None"), QStringLiteral("X"), QStringLiteral("Y"), QStringLiteral("XY")};
    if (prop == "ZIndexBehavior") return {QStringLiteral("Sibling"), QStringLiteral("Global")};
    if (prop == "AspectType") return {QStringLiteral("FitWithinMaxSize"), QStringLiteral("ScaleWithParentSize")};
    if (prop == "DominantAxis") return {QStringLiteral("Width"), QStringLiteral("Height")};
    if (prop == "ResampleMode") return {QStringLiteral("Default"), QStringLiteral("Pixelated")};
    if (prop == "SafeAreaCompatibility") return {QStringLiteral("None"), QStringLiteral("FullscreenOnly")};
    if (prop == "TextTruncate") return {QStringLiteral("None"), QStringLiteral("AtEnd"), QStringLiteral("SplitWord")};
    if (prop == "Face")
        return {QStringLiteral("Front"), QStringLiteral("Back"), QStringLiteral("Left"),
                QStringLiteral("Right"), QStringLiteral("Top"), QStringLiteral("Bottom")};
    if (prop == "SizingMode") return {QStringLiteral("FixedSize"), QStringLiteral("PixelsPerStud")};
    return {};
}

int guiPropGroup(const std::string& name) {
    if (name == "Name" || name == "Visible" || name == "Active" || name == "Interactable" ||
        name == "Selectable" || name == "SelectionOrder")
        return 4;
    if (name == "Size" || name == "Position" || name == "AnchorPoint" || name == "PivotOffset" ||
        name == "Rotation" || name == "ZIndex" || name == "LayoutOrder" || name == "AutomaticSize")
        return 0;
    if (name == "BackgroundColor3" || name == "BackgroundTransparency" || name == "BorderColor3" ||
        name == "BorderSizePixel" || name == "CornerRadius" || name == "Transparency" ||
        name == "ClipsDescendants" || name == "MouseFilter")
        return 1;
    if (name.rfind("Text", 0) == 0 || name.rfind("Font", 0) == 0 || name == "RichText" ||
        name == "PlaceholderText" || name == "MaxVisibleGraphemes" || name == "LineHeight" ||
        name == "ClearTextOnFocus" || name == "MultiLine")
        return 2;
    if (name.rfind("Image", 0) == 0 || name == "ScaleType" || name.rfind("Slice", 0) == 0 ||
        name == "ResampleMode")
        return 3;
    if (name == "Adornee" || name == "AdorneeBone" || name == "AlwaysOnTop" || name == "MaxDistance" ||
        name == "LightInfluence" || name == "StudsOffset" || name == "ExtentsOffsetWorldSpace" ||
        name == "Face" || name == "SizingMode" || name == "PixelsPerStud" || name == "Enabled" ||
        name == "ResetOnSpawn" || name == "DisplayOrder")
        return 6;
    if (name.rfind("Canvas", 0) == 0 || name.rfind("Scroll", 0) == 0 || name == "FillDirection" ||
        name == "Padding" || name == "HorizontalAlignment" || name == "VerticalAlignment" ||
        name == "SortOrder" || name == "Wraps" || name == "CellSize" || name == "CellPadding" ||
        name == "MaxEntries" || name.rfind("Padding", 0) == 0 || name == "AspectRatio" ||
        name == "AspectType" || name == "DominantAxis" || name == "MaxSize" || name == "MinSize" ||
        name == "Scale")
        return 5;
    return 4;
}

bool guiCopySubtree(const crumblt::gui::GuiDocument& src, uint32_t src_id,
                    crumblt::gui::GuiDocument& dst, uint32_t dst_parent,
                    uint32_t& out_id, std::string& err) {
    using namespace crumblt::gui;
    const GuiNode* n = src.find(src_id);
    if (!n || src_id == src.root()) { err = "invalid source node"; return false; }
    const uint32_t id = dst.create(n->cls, dst_parent, 0, &err);
    if (id == 0) return false;
    for (const auto& kv : n->props) {
        if (kv.first == "Name") continue;
        std::string perr;
        dst.set_property(id, kv.first, kv.second, &perr);
    }
    std::string base_name = src.get_string(src_id, "Name");
    if (!base_name.empty()) dst.set_string(id, "Name", base_name);
    for (uint32_t c : n->children) {
        uint32_t copy = 0;
        if (!guiCopySubtree(src, c, dst, id, copy, err)) return false;
    }
    out_id = id;
    return true;
}

void guiStylePropLabel(QLabel* label, bool overridden) {
    if (!label) return;
    label->setStyleSheet(overridden ? QStringLiteral("color: #F0B54A; font-weight: 600;")
                                    : QStringLiteral("color: #9A9AA5;"));
}

} // namespace

void StudioWindow::buildGuiDock() {
    gui_dock_ = new QDockWidget(QStringLiteral("GUI Editor"), this);
    gui_dock_->setObjectName(QStringLiteral("guiDock"));
    QWidget* panel = new QWidget(gui_dock_);
    QVBoxLayout* root = new QVBoxLayout(panel);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

    // Primary creation entry + Help.
    QHBoxLayout* topRow = new QHBoxLayout();
    topRow->setSpacing(6);
    QPushButton* createGuiBtn = new QPushButton(QStringLiteral("Create GUI..."), panel);
    createGuiBtn->setObjectName(QStringLiteral("guiCreateButton"));
    createGuiBtn->setToolTip(QStringLiteral("Open the guided Create GUI wizard"));
    createGuiBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background: #B82630; border: 1px solid #E63946; border-radius: 2px; "
        "padding: 5px 10px; color: #FFFFFF; font-weight: 600; } QPushButton:hover { background: #D32F3B; }"));
    QPushButton* guiHelpBtn = new QPushButton(QStringLiteral("?"), panel);
    guiHelpBtn->setObjectName(QStringLiteral("guiHelpButton"));
    guiHelpBtn->setFixedWidth(26);
    guiHelpBtn->setToolTip(QStringLiteral("Open Help: Building your first GUI"));
    topRow->addWidget(createGuiBtn, 1);
    topRow->addWidget(guiHelpBtn);
    root->addLayout(topRow);
    connect(createGuiBtn, &QPushButton::clicked, this, &StudioWindow::actionCreateGuiWizard);
    connect(guiHelpBtn, &QPushButton::clicked, this, [this]() {
        openHelp(QStringLiteral("building-first-gui"));
    });

    gui_empty_label_ = new QLabel(panel);
    gui_empty_label_->setObjectName(QStringLiteral("cardHint"));
    gui_empty_label_->setWordWrap(true);
    gui_empty_label_->setText(QStringLiteral("No GUI yet. Press Create GUI to add your first screen, or insert a ScreenGui below."));
    root->addWidget(gui_empty_label_);

    // Insert palette.
    QHBoxLayout* addRow = new QHBoxLayout();
    addRow->setSpacing(4);
    QLabel* addLabel = new QLabel(QStringLiteral("Insert:"), panel);
    gui_palette_combo_ = new QComboBox(panel);
    gui_palette_combo_->addItems(QStringList{
        QStringLiteral("ScreenGui"), QStringLiteral("Frame"), QStringLiteral("TextLabel"),
        QStringLiteral("TextButton"), QStringLiteral("TextBox"), QStringLiteral("ImageLabel"),
        QStringLiteral("ImageButton"), QStringLiteral("ScrollingFrame"), QStringLiteral("CanvasGroup"),
        QStringLiteral("ViewportFrame"), QStringLiteral("UIListLayout"), QStringLiteral("UIGridLayout"),
        QStringLiteral("UIPadding"), QStringLiteral("UIAspectRatioConstraint"),
        QStringLiteral("UISizeConstraint"), QStringLiteral("UIScale"),
        QStringLiteral("BillboardGui"), QStringLiteral("SurfaceGui")});
    QPushButton* addBtn = new QPushButton(QStringLiteral("Add"), panel);
    addBtn->setToolTip(QStringLiteral("Insert a new GUI instance under the selected container (or its parent)"));
    addRow->addWidget(addLabel);
    addRow->addWidget(gui_palette_combo_, 1);
    addRow->addWidget(addBtn);
    root->addLayout(addRow);
    connect(addBtn, &QPushButton::clicked, this, [this]() {
        if (!gui_palette_combo_) return;
        guiAddElement(ss(gui_palette_combo_->currentText()));
    });

    gui_parent_label_ = new QLabel(QStringLiteral("Select parent: StarterGui (top level)"), panel);
    gui_parent_label_->setObjectName(QStringLiteral("cardHint"));
    gui_parent_label_->setWordWrap(true);
    root->addWidget(gui_parent_label_);

    // Edit buttons.
    QHBoxLayout* btnRow1 = new QHBoxLayout();
    btnRow1->setSpacing(3);
    auto makeBtn = [&](const QString& text, const QString& tip) {
        QPushButton* b = new QPushButton(text, panel);
        b->setToolTip(tip);
        b->setMinimumWidth(0);
        btnRow1->addWidget(b);
        return b;
    };
    connect(makeBtn(QStringLiteral("Del"), QStringLiteral("Delete the selected GUI node and its children")),
            &QPushButton::clicked, this, [this]() { guiDeleteSelected(); });
    connect(makeBtn(QStringLiteral("Dup"), QStringLiteral("Duplicate the selected GUI subtree")),
            &QPushButton::clicked, this, [this]() { guiDuplicateSelected(); });
    connect(makeBtn(QStringLiteral("Copy"), QStringLiteral("Copy the selected GUI subtree")),
            &QPushButton::clicked, this, [this]() { guiCopySelected(); });
    connect(makeBtn(QStringLiteral("Paste"), QStringLiteral("Paste the copied subtree as a child of the selection")),
            &QPushButton::clicked, this, [this]() { guiPasteIntoSelected(); });
    connect(makeBtn(QStringLiteral("Up"), QStringLiteral("Move the selected node up among its siblings")),
            &QPushButton::clicked, this, [this]() { guiMoveSelected(-1); });
    connect(makeBtn(QStringLiteral("Down"), QStringLiteral("Move the selected node down among its siblings")),
            &QPushButton::clicked, this, [this]() { guiMoveSelected(1); });
    connect(makeBtn(QStringLiteral("Undo"), QStringLiteral("Undo the last GUI edit")),
            &QPushButton::clicked, this, [this]() { guiUndo(); });
    connect(makeBtn(QStringLiteral("Redo"), QStringLiteral("Redo the last undone GUI edit")),
            &QPushButton::clicked, this, [this]() { guiRedo(); });
    root->addLayout(btnRow1);

    // Device preset + guides.
    QHBoxLayout* viewRow = new QHBoxLayout();
    viewRow->setSpacing(4);
    viewRow->addWidget(new QLabel(QStringLiteral("Device:"), panel));
    gui_device_combo_ = new QComboBox(panel);
    gui_device_combo_->addItem(QStringLiteral("16:9 (1600x900)"), QPoint(1600, 900));
    gui_device_combo_->addItem(QStringLiteral("4:3 (1200x900)"), QPoint(1200, 900));
    gui_device_combo_->addItem(QStringLiteral("Phone portrait (900x1600)"), QPoint(900, 1600));
    gui_device_combo_->addItem(QStringLiteral("1080p (1920x1080)"), QPoint(1920, 1080));
    gui_device_combo_->addItem(QStringLiteral("1440p (2560x1440)"), QPoint(2560, 1440));
    gui_device_combo_->setCurrentIndex(0);
    viewRow->addWidget(gui_device_combo_, 1);
    gui_guides_check_ = new QCheckBox(QStringLiteral("Guides"), panel);
    gui_guides_check_->setChecked(true);
    viewRow->addWidget(gui_guides_check_);
    root->addLayout(viewRow);
    connect(gui_device_combo_, &QComboBox::currentIndexChanged, this, [this](int idx) {
        if (idx < 0 || !gui_device_combo_) return;
        const QPoint p = gui_device_combo_->itemData(idx).toPoint();
        if (p.x() > 0 && p.y() > 0) {
            project.gui_device_w = p.x();
            project.gui_device_h = p.y();
            if (viewport_) viewport_->update();
        }
    });
    connect(gui_guides_check_, &QCheckBox::toggled, this, [this](bool on) {
        project.gui_show_guides = on;
        if (viewport_) viewport_->update();
    });

    // Live player-view preview + quick launch into Play Mode.
    auto* previewHead = new QHBoxLayout();
    previewHead->setSpacing(6);
    QLabel* previewTitle = new QLabel(QStringLiteral("Player view"), panel);
    previewTitle->setStyleSheet(QStringLiteral("color: #9A9AA5; font-size: 11px; font-weight: 600;"));
    previewHead->addWidget(previewTitle);
    previewHead->addStretch(1);
    gui_test_btn_ = new QPushButton(QStringLiteral("Test in Play Mode"), panel);
    gui_test_btn_->setObjectName(QStringLiteral("guiTestButton"));
    gui_test_btn_->setToolTip(QStringLiteral("Start Play Mode to try the GUI with the real client runtime"));
    previewHead->addWidget(gui_test_btn_);
    root->addLayout(previewHead);
    connect(gui_test_btn_, &QPushButton::clicked, this, [this]() {
        if (!session.is_playing.load()) startPlay();
    });
    gui_preview_ = new GuiPreviewWidget(panel);
    gui_preview_->setEmptyMessage(QStringLiteral("Create a ScreenGui to see a preview here."));
    gui_preview_->setMinimumHeight(130);
    gui_preview_->setMaximumHeight(200);
    gui_preview_->setDeviceSize(project.gui_device_w, project.gui_device_h);
    gui_preview_->setDocument(project.starter_gui, project.gui_selected_node);
    root->addWidget(gui_preview_);

    // StarterGui explorer.
    gui_tree_ = new GuiTreeWidget(panel);
    gui_tree_->setHeaderHidden(true);
    gui_tree_->setDragEnabled(true);
    gui_tree_->setAcceptDrops(true);
    gui_tree_->setDropIndicatorShown(true);
    gui_tree_->setDragDropMode(QAbstractItemView::DragDrop);
    gui_tree_->setDefaultDropAction(Qt::MoveAction);
    gui_tree_->setSelectionMode(QAbstractItemView::SingleSelection);
    gui_tree_->setMinimumHeight(120);
    if (auto* gt = static_cast<GuiTreeWidget*>(gui_tree_)) {
        gt->onReparent = [this](uint32_t src, uint32_t dst) { guiReparentNode(src, dst); };
    }
    root->addWidget(gui_tree_, 2);
    connect(gui_tree_, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem* item, QTreeWidgetItem*) {
        if (gui_tree_updating_ || !item) return;
        const uint32_t id = item->data(0, Qt::UserRole).toUInt();
        project.gui_selected_node = id;
        refreshGuiInspector();
        if (gui_preview_) gui_preview_->setDocument(project.starter_gui, project.gui_selected_node);
        if (gui_parent_label_) {
            gui_parent_label_->setText(QStringLiteral("Select parent: %1")
                .arg(qs(crumblt::studio_play::gui_node_path(project.starter_gui, id))));
        }
        refreshGuiIssue();
        if (viewport_) viewport_->update();
    });

    root->addWidget(new QLabel(QStringLiteral("Properties"), panel));
    gui_inspector_scroll_ = new QScrollArea(panel);
    gui_inspector_scroll_->setWidgetResizable(true);
    gui_inspector_body_ = new QWidget(gui_inspector_scroll_);
    gui_inspector_layout_ = new QVBoxLayout(gui_inspector_body_);
    gui_inspector_layout_->setContentsMargins(0, 0, 0, 0);
    gui_inspector_layout_->setSpacing(4);
    gui_inspector_layout_->setAlignment(Qt::AlignTop);
    gui_inspector_scroll_->setWidget(gui_inspector_body_);
    root->addWidget(gui_inspector_scroll_, 3);

    gui_status_ = new QLabel(panel);
    gui_status_->setObjectName(QStringLiteral("cardHint"));
    gui_status_->setWordWrap(true);
    gui_status_->hide();
    root->addWidget(gui_status_);

    // Friendly issue card: missing image / invalid parent with Fix + Help.
    gui_issue_card_ = new QFrame(panel);
    gui_issue_card_->setObjectName(QStringLiteral("guiIssueCard"));
    gui_issue_card_->setStyleSheet(QStringLiteral(
        "QFrame#guiIssueCard { background: #2A1A1C; border: 1px solid #B82630; border-radius: 3px; }"));
    auto* issueLay = new QVBoxLayout(gui_issue_card_);
    issueLay->setContentsMargins(8, 6, 8, 6);
    issueLay->setSpacing(4);
    gui_issue_label_ = new QLabel(gui_issue_card_);
    gui_issue_label_->setWordWrap(true);
    gui_issue_label_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    issueLay->addWidget(gui_issue_label_);
    auto* issueRow = new QHBoxLayout();
    issueRow->setSpacing(6);
    gui_issue_fix_btn_ = new QPushButton(QStringLiteral("Fix"), gui_issue_card_);
    gui_issue_help_btn_ = new QPushButton(QStringLiteral("Open Help"), gui_issue_card_);
    issueRow->addWidget(gui_issue_fix_btn_);
    issueRow->addWidget(gui_issue_help_btn_);
    issueRow->addStretch(1);
    issueLay->addLayout(issueRow);
    root->addWidget(gui_issue_card_);
    gui_issue_card_->hide();
    connect(gui_issue_help_btn_, &QPushButton::clicked, this, [this]() {
        openHelp(QStringLiteral("building-first-gui"));
    });
    connect(gui_issue_fix_btn_, &QPushButton::clicked, this, [this]() {
        using namespace crumblt::gui;
        GuiDocument& doc = project.starter_gui;
        const uint32_t node = gui_issue_node_;
        if (node == 0 || !doc.has(node)) { refreshGuiIssue(); return; }
        if (gui_issue_kind_ == QLatin1String("missing-image")) {
            const QString file = QFileDialog::getOpenFileName(
                this, QStringLiteral("Pick image asset"), QStringLiteral("assets"),
                QStringLiteral("Images (*.png *.jpg *.jpeg *.bmp)"));
            if (file.isEmpty()) return;
            QString rel = QDir(QDir::currentPath()).relativeFilePath(file);
            rel.replace(QLatin1Char('\\'), QLatin1Char('/'));
            guiPushUndo();
            std::string err;
            if (!doc.set_property(node, "Image", GuiValue::make_string(ss(rel)), &err)) {
                gui_undo_stack_.pop_back();
                if (gui_status_) { gui_status_->setText(QStringLiteral("Could not set the image: %1").arg(qs(err))); gui_status_->show(); }
                return;
            }
            guiCommitChange("Image updated", false);
            refreshGuiInspector();
            refreshGuiIssue();
        } else if (gui_issue_kind_ == QLatin1String("invalid-parent")) {
            uint32_t target = 0;
            for (uint32_t id : doc.preorder()) {
                const GuiNode* n = doc.find(id);
                if (n && n->cls == GuiClass::ScreenGui) { target = id; break; }
            }
            guiPushUndo();
            std::string err;
            if (target == 0) {
                target = doc.create(GuiClass::ScreenGui, doc.root(), 0, &err);
            }
            if (target == 0 || !doc.set_parent(node, target, &err)) {
                gui_undo_stack_.pop_back();
                if (gui_status_) { gui_status_->setText(QStringLiteral("Could not move this element: %1").arg(qs(err))); gui_status_->show(); }
                return;
            }
            project.gui_selected_node = node;
            guiCommitChange("Moved element under a ScreenGui", true);
            refreshGuiInspector();
            refreshGuiIssue();
        }
    });

    gui_dock_->setWidget(panel);
    gui_dock_->setMinimumWidth(300);
}

void StudioWindow::refreshGuiTree() {
    if (!gui_tree_) return;
    gui_tree_updating_ = true;
    gui_tree_->clear();
    using namespace crumblt::gui;
    GuiDocument& doc = project.starter_gui;
    std::function<void(QTreeWidgetItem*, uint32_t)> addNode = [&](QTreeWidgetItem* parentItem, uint32_t id) {
        const GuiNode* n = doc.find(id);
        if (!n) return;
        std::string name = doc.get_string(id, "Name");
        if (name.empty()) name = gui_class_name(n->cls);
        const QString text = QStringLiteral("%1  ·  %2%3")
            .arg(qs(name), qs(gui_class_name(n->cls)))
            .arg(n->owner_script != 0 ? QStringLiteral("  (from script)") : QString());
        QTreeWidgetItem* item = new QTreeWidgetItem();
        item->setText(0, text);
        item->setToolTip(0, QStringLiteral("%1  ·  %2  ·  node #%3")
            .arg(qs(name), qs(gui_class_name(n->cls))).arg(id));
        item->setData(0, Qt::UserRole, static_cast<uint>(id));
        if (parentItem) parentItem->addChild(item);
        else gui_tree_->addTopLevelItem(item);
        for (uint32_t c : n->children) addNode(item, c);
    };
    if (doc.root() != 0) addNode(nullptr, doc.root());
    gui_tree_->expandAll();
    QTreeWidgetItem* selected = nullptr;
    QTreeWidgetItemIterator it(gui_tree_);
    while (*it) {
        if ((*it)->data(0, Qt::UserRole).toUInt() == project.gui_selected_node) { selected = *it; break; }
        ++it;
    }
    if (selected) gui_tree_->setCurrentItem(selected);
    gui_tree_updating_ = false;

    if (gui_preview_) {
        gui_preview_->setDeviceSize(project.gui_device_w, project.gui_device_h);
        gui_preview_->setDocument(project.starter_gui, project.gui_selected_node);
    }
    if (gui_empty_label_) gui_empty_label_->setVisible(doc.children_of(doc.root()).empty());
    if (gui_parent_label_) {
        uint32_t sel = project.gui_selected_node;
        if (sel == 0 || !doc.has(sel)) sel = doc.root();
        gui_parent_label_->setText(QStringLiteral("Select parent: %1")
            .arg(qs(crumblt::studio_play::gui_node_path(doc, sel))));
    }
    refreshGuiIssue();
}

void StudioWindow::guiPushUndo() {
    const std::string snap = project.starter_gui.to_json();
    if (!gui_undo_stack_.empty() && gui_undo_stack_.back() == snap) return;
    gui_undo_stack_.push_back(snap);
    if (gui_undo_stack_.size() > 50) gui_undo_stack_.erase(gui_undo_stack_.begin());
    gui_redo_stack_.clear();
}

void StudioWindow::guiCommitChange(const std::string& status, bool rebuild_tree) {
    crumblt::studio_play::invalidate_gui_preview(project);
    markDirty(status);
    if (gui_status_ && !status.empty()) { gui_status_->setText(qs(status)); gui_status_->show(); }
    if (gui_preview_) {
        gui_preview_->setDeviceSize(project.gui_device_w, project.gui_device_h);
        gui_preview_->setDocument(project.starter_gui, project.gui_selected_node);
    }
    if (rebuild_tree) refreshGuiTree();
    refreshGuiIssue();
    if (viewport_) viewport_->update();
}

void StudioWindow::guiRestoreDoc(const std::string& json) {
    std::string err;
    if (!crumblt::studio_play::apply_starter_gui_json(project, json, err)) {
        if (gui_status_) gui_status_->setText(QStringLiteral("Restore failed: %1").arg(qs(err)));
        return;
    }
    refreshGuiTree();
    refreshGuiInspector();
    if (gui_preview_) gui_preview_->setDocument(project.starter_gui, project.gui_selected_node);
    refreshGuiIssue();
    if (viewport_) viewport_->update();
}

void StudioWindow::guiUndo() {
    if (gui_undo_stack_.empty()) return;
    gui_redo_stack_.push_back(project.starter_gui.to_json());
    const std::string snap = gui_undo_stack_.back();
    gui_undo_stack_.pop_back();
    guiRestoreDoc(snap);
    if (gui_status_) gui_status_->setText(QStringLiteral("Undid GUI edit"));
}

void StudioWindow::guiRedo() {
    if (gui_redo_stack_.empty()) return;
    gui_undo_stack_.push_back(project.starter_gui.to_json());
    const std::string snap = gui_redo_stack_.back();
    gui_redo_stack_.pop_back();
    guiRestoreDoc(snap);
    if (gui_status_) gui_status_->setText(QStringLiteral("Redid GUI edit"));
}

void StudioWindow::guiAddElement(const std::string& cls_name) {
    using namespace crumblt::gui;
    const GuiClass cls = gui_class_from_name(cls_name);
    if (cls == GuiClass::None || cls == GuiClass::Count || cls == GuiClass::StarterGui ||
        cls == GuiClass::PlayerGui) {
        if (gui_status_) gui_status_->setText(QStringLiteral("Cannot insert %1").arg(qs(cls_name)));
        return;
    }
    GuiDocument& doc = project.starter_gui;
    std::vector<uint32_t> candidates;
    if (cls == GuiClass::ScreenGui || gui_class_is_world(cls)) {
        candidates.push_back(doc.root());
    } else {
        const uint32_t sel = project.gui_selected_node;
        if (sel != 0 && doc.has(sel)) {
            candidates.push_back(sel);
            const GuiNode* sn = doc.find(sel);
            if (sn && sn->parent != 0) candidates.push_back(sn->parent);
        }
        candidates.push_back(doc.root());
        for (uint32_t id : doc.preorder()) {
            const GuiNode* n = doc.find(id);
            if (!n) continue;
            if (n->cls == GuiClass::ScreenGui || gui_class_is_element(n->cls) ||
                gui_class_is_container(n->cls)) {
                if (std::find(candidates.begin(), candidates.end(), id) == candidates.end())
                    candidates.push_back(id);
            }
        }
    }
    std::string last_err;
    uint32_t id = 0;
    const std::string snap = doc.to_json();
    for (uint32_t p : candidates) {
        std::string e;
        const uint32_t probe = doc.create(cls, p, 0, &e);
        if (probe != 0) { id = probe; break; }
        last_err = e;
    }
    if (id == 0) {
        // Failed create probes do not add nodes, but restore to be safe.
        guiRestoreDoc(snap);
        if (gui_status_) gui_status_->setText(QStringLiteral("Insert failed: %1").arg(qs(last_err)));
        return;
    }
    gui_undo_stack_.push_back(snap);
    if (gui_undo_stack_.size() > 50) gui_undo_stack_.erase(gui_undo_stack_.begin());
    gui_redo_stack_.clear();
    // Auto-name using friendly numbered names (Button1, Panel1, ...).
    auto friendlyBase = [&](GuiClass c) -> std::string {
        switch (c) {
            case GuiClass::TextButton: return "Button";
            case GuiClass::ImageButton: return "ImageButton";
            case GuiClass::TextLabel: return "Label";
            case GuiClass::TextBox: return "TextBox";
            case GuiClass::ImageLabel: return "Image";
            case GuiClass::Frame: return "Panel";
            case GuiClass::ScrollingFrame: return "ScrollingFrame";
            case GuiClass::CanvasGroup: return "CanvasGroup";
            case GuiClass::ViewportFrame: return "ViewportFrame";
            case GuiClass::ScreenGui: return "Screen";
            default: return gui_class_name(c);
        }
    };
    const std::string base = friendlyBase(cls);
    std::string auto_name;
    for (int n = 1; n < 10000; ++n) {
        const std::string candidate = base + std::to_string(n);
        bool used = false;
        for (uint32_t existing : doc.preorder()) {
            if (existing != id && doc.get_string(existing, "Name") == candidate) { used = true; break; }
        }
        if (!used) { auto_name = candidate; break; }
    }
    if (auto_name.empty()) auto_name = base;
    doc.set_string(id, "Name", auto_name);
    // Seed visible defaults: the GUI model leaves element Size at 0, so an
    // inserted Frame/TextLabel would otherwise be invisible until sized.
    std::string next_hint;
    if (gui_class_is_element(cls)) {
        GuiUDim2 size{GuiUDim{0.0f, 200.0f}, GuiUDim{0.0f, 40.0f}};
        const GuiUDim2 pos{GuiUDim{0.0f, 40.0f}, GuiUDim{0.0f, 40.0f}};
        switch (cls) {
            case GuiClass::Frame:
            case GuiClass::CanvasGroup:
            case GuiClass::ViewportFrame:
                size = GuiUDim2{GuiUDim{0.0f, 200.0f}, GuiUDim{0.0f, 120.0f}};
                break;
            case GuiClass::ScrollingFrame:
                size = GuiUDim2{GuiUDim{0.0f, 240.0f}, GuiUDim{0.0f, 160.0f}};
                break;
            case GuiClass::TextButton:
                size = GuiUDim2{GuiUDim{0.0f, 160.0f}, GuiUDim{0.0f, 44.0f}};
                break;
            case GuiClass::TextBox:
                size = GuiUDim2{GuiUDim{0.0f, 200.0f}, GuiUDim{0.0f, 36.0f}};
                break;
            case GuiClass::ImageLabel:
            case GuiClass::ImageButton:
                size = GuiUDim2{GuiUDim{0.0f, 120.0f}, GuiUDim{0.0f, 120.0f}};
                break;
            default:
                break;
        }
        std::string perr;
        doc.set_property(id, "Size", GuiValue::make_udim2(size), &perr);
        doc.set_property(id, "Position", GuiValue::make_udim2(pos), &perr);
        if (cls == GuiClass::TextLabel) {
            doc.set_property(id, "Text", GuiValue::make_string("Label"), &perr);
        } else if (cls == GuiClass::TextButton) {
            doc.set_property(id, "Text", GuiValue::make_string("Button"), &perr);
        } else if (cls == GuiClass::TextBox) {
            doc.set_property(id, "PlaceholderText", GuiValue::make_string("Enter text"), &perr);
        }
        next_hint = " - edit Size and Position under Properties";
    } else {
        next_hint = " - select it, then insert a Frame or TextLabel";
    }
    project.gui_selected_node = id;
    guiCommitChange("Added " + auto_name + next_hint);
    refreshGuiTree();
    refreshGuiInspector();
}

void StudioWindow::guiDeleteSelected() {
    using namespace crumblt::gui;
    GuiDocument& doc = project.starter_gui;
    const uint32_t id = project.gui_selected_node;
    if (id == 0 || id == doc.root()) {
        if (gui_status_) gui_status_->setText(QStringLiteral("Select a GUI node to delete"));
        return;
    }
    if (!doc.find(id) || doc.find(id)->owner_script != 0) {
        if (gui_status_) gui_status_->setText(QStringLiteral("Script-owned GUI nodes cannot be edited"));
        return;
    }
    guiPushUndo();
    std::string err;
    if (!doc.destroy(id, &err)) {
        gui_undo_stack_.pop_back();
        if (gui_status_) gui_status_->setText(QStringLiteral("Delete failed: %1").arg(qs(err)));
        return;
    }
    if (project.gui_selected_node == id || !doc.has(project.gui_selected_node))
        project.gui_selected_node = doc.root();
    guiCommitChange("Deleted GUI node");
    refreshGuiTree();
    refreshGuiInspector();
}

void StudioWindow::guiDuplicateSelected() {
    using namespace crumblt::gui;
    GuiDocument& doc = project.starter_gui;
    const uint32_t id = project.gui_selected_node;
    const GuiNode* n = id ? doc.find(id) : nullptr;
    if (!n || id == doc.root()) {
        if (gui_status_) gui_status_->setText(QStringLiteral("Select a GUI node to duplicate"));
        return;
    }
    guiPushUndo();
    std::string err;
    uint32_t copy = 0;
    if (!guiCopySubtree(doc, id, doc, n->parent, copy, err)) {
        gui_undo_stack_.pop_back();
        if (gui_status_) gui_status_->setText(QStringLiteral("Duplicate failed: %1").arg(qs(err)));
        return;
    }
    doc.set_string(copy, "Name", doc.get_string(id, "Name") + "Copy");
    project.gui_selected_node = copy;
    guiCommitChange("Duplicated GUI node");
    refreshGuiTree();
    refreshGuiInspector();
}

void StudioWindow::guiCopySelected() {
    const uint32_t id = project.gui_selected_node;
    if (id == 0 || id == project.starter_gui.root()) {
        if (gui_status_) gui_status_->setText(QStringLiteral("Select a GUI node to copy"));
        return;
    }
    gui_clipboard_doc_ = project.starter_gui.to_json();
    gui_clipboard_node_ = id;
    if (gui_status_) gui_status_->setText(QStringLiteral("Copied GUI node"));
}

void StudioWindow::guiPasteIntoSelected() {
    using namespace crumblt::gui;
    if (gui_clipboard_doc_.empty() || gui_clipboard_node_ == 0) {
        if (gui_status_) gui_status_->setText(QStringLiteral("Nothing copied"));
        return;
    }
    GuiDocument clip;
    std::string err;
    if (!GuiDocument::from_json(gui_clipboard_doc_, clip, &err)) return;
    GuiDocument& doc = project.starter_gui;
    uint32_t parent = project.gui_selected_node;
    if (parent == 0 || !doc.has(parent)) parent = doc.root();
    guiPushUndo();
    std::string perr;
    uint32_t out = 0;
    if (!guiCopySubtree(clip, gui_clipboard_node_, doc, parent, out, perr)) {
        gui_undo_stack_.pop_back();
        if (gui_status_) gui_status_->setText(QStringLiteral("Paste failed: %1").arg(qs(perr)));
        return;
    }
    project.gui_selected_node = out;
    guiCommitChange("Pasted GUI node");
    refreshGuiTree();
    refreshGuiInspector();
}

void StudioWindow::guiMoveSelected(int delta) {
    using namespace crumblt::gui;
    GuiDocument& doc = project.starter_gui;
    const uint32_t id = project.gui_selected_node;
    const GuiNode* n = id ? doc.find(id) : nullptr;
    if (!n || id == doc.root() || n->parent == 0) return;
    GuiNode* parent = doc.find(n->parent);
    if (!parent) return;
    auto it = std::find(parent->children.begin(), parent->children.end(), id);
    if (it == parent->children.end()) return;
    const int idx = static_cast<int>(it - parent->children.begin());
    const int dst = idx + delta;
    if (dst < 0 || dst >= static_cast<int>(parent->children.size())) return;
    guiPushUndo();
    std::swap(parent->children[idx], parent->children[dst]);
    guiCommitChange(delta < 0 ? "Moved GUI node up" : "Moved GUI node down");
    refreshGuiTree();
}

void StudioWindow::guiReparentNode(uint32_t node, uint32_t new_parent) {
    using namespace crumblt::gui;
    GuiDocument& doc = project.starter_gui;
    if (node == 0 || node == doc.root() || !doc.has(node)) return;
    if (!doc.has(new_parent) || node == new_parent) return;
    // Reject dropping a node into its own subtree.
    for (const GuiNode* p = doc.find(new_parent); p; p = p->parent ? doc.find(p->parent) : nullptr) {
        if (p->id == node) {
            if (gui_status_) gui_status_->setText(QStringLiteral("Cannot move a node into itself"));
            return;
        }
    }
    const GuiNode* src = doc.find(node);
    if (src && src->owner_script != 0) return;
    guiPushUndo();
    std::string err;
    if (!doc.set_parent(node, new_parent, &err)) {
        gui_undo_stack_.pop_back();
        if (gui_status_) gui_status_->setText(QStringLiteral("Reparent failed: %1").arg(qs(err)));
        return;
    }
    project.gui_selected_node = node;
    guiCommitChange("Reparented GUI node");
    refreshGuiTree();
    refreshGuiInspector();
}

void StudioWindow::refreshGuiInspector() {
    if (!gui_inspector_layout_) return;
    gui_inspector_updating_ = true;
    while (QLayoutItem* item = gui_inspector_layout_->takeAt(0)) {
        if (QWidget* w = item->widget()) w->deleteLater();
        delete item;
    }
    using namespace crumblt::gui;
    GuiDocument& doc = project.starter_gui;
    uint32_t id = project.gui_selected_node;
    if (id == 0 || !doc.has(id)) id = doc.root();
    const GuiNode* n = doc.find(id);
    if (!n) {
        gui_inspector_layout_->addWidget(new QLabel(QStringLiteral("No GUI node selected."), gui_inspector_body_));
        gui_inspector_updating_ = false;
        return;
    }
    const std::string node_name = doc.get_string(id, "Name");
    QLabel* head = new QLabel(QStringLiteral("%1  \u00b7  %2 #%3")
        .arg(qs(node_name.empty() ? gui_class_name(n->cls) : node_name), qs(gui_class_name(n->cls)))
        .arg(id), gui_inspector_body_);
    head->setStyleSheet(QStringLiteral("font-weight: 700; color: #F2F2F4;"));
    gui_inspector_layout_->addWidget(head);
    QLabel* path_label = new QLabel(qs(crumblt::studio_play::gui_node_path(doc, id)), gui_inspector_body_);
    path_label->setObjectName(QStringLiteral("cardHint"));
    path_label->setWordWrap(true);
    gui_inspector_layout_->addWidget(path_label);
    if (n->owner_script != 0) {
        gui_inspector_layout_->addWidget(new QLabel(
            QStringLiteral("Script-owned (read-only in the editor)"), gui_inspector_body_));
        gui_inspector_updating_ = false;
        return;
    }

    const GuiClass cls = n->cls;
    std::vector<std::pair<int, std::string>> props;
    for (int pid = 1; pid < 512; ++pid) {
        const char* pname = gui_property_name_by_id(cls, pid);
        if (!pname) continue;
        props.emplace_back(guiPropGroup(pname), pname);
    }
    if (props.empty()) {
        QLabel* hint = new QLabel(QStringLiteral("This root has no editable properties."), gui_inspector_body_);
        hint->setObjectName(QStringLiteral("cardHint"));
        gui_inspector_layout_->addWidget(hint);
        gui_inspector_updating_ = false;
        return;
    }
    std::stable_sort(props.begin(), props.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    const char* const kGroupNames[] = {"Transform", "Appearance", "Text", "Image", "Behavior", "Layout"};
    int last_group = -1;
    QWidget* form_host = nullptr;
    QFormLayout* form = nullptr;

    for (const auto& entry : props) {
        const int group = entry.first;
        const std::string& prop = entry.second;
        if (group != last_group) {
            last_group = group;
            QLabel* gh = new QLabel(qs(kGroupNames[std::clamp(group, 0, 5)]), gui_inspector_body_);
            gh->setStyleSheet(QStringLiteral("color: #8FB7FF; font-weight: 600; margin-top: 4px;"));
            gui_inspector_layout_->addWidget(gh);
            form_host = new QWidget(gui_inspector_body_);
            form = new QFormLayout(form_host);
            form->setContentsMargins(0, 0, 0, 0);
            form->setSpacing(4);
            form->setLabelAlignment(Qt::AlignLeft);
            gui_inspector_layout_->addWidget(form_host);
        }
        const auto kind_opt = gui_property_kind(cls, prop);
        if (!kind_opt) continue;
        const PropKind kind = *kind_opt;
        const GuiValue def = gui_property_default(cls, prop);
        const GuiValue cur = doc.get_property(id, prop);
        const GuiNode* cnode = doc.find(id);
        bool overridden = cnode && cnode->props.count(prop) != 0 && !(cnode->props.at(prop) == def);

        QLabel* label_widget = new QLabel(qs(prop), form_host);
        label_widget->setToolTip(qs(prop));
        guiStylePropLabel(label_widget, overridden);

        QWidget* row = new QWidget(form_host);
        QHBoxLayout* row_lay = new QHBoxLayout(row);
        row_lay->setContentsMargins(0, 0, 0, 0);
        row_lay->setSpacing(3);
        QPushButton* reset_btn = new QPushButton(QStringLiteral("x"), row);
        reset_btn->setFixedWidth(20);
        reset_btn->setToolTip(QStringLiteral("Reset to default"));
        reset_btn->setEnabled(overridden);

        auto applyValue = [this, id, prop, label_widget, reset_btn, def](const GuiValue& v) {
            guiPushUndo();
            std::string err;
            if (!project.starter_gui.set_property(id, prop, v, &err)) {
                gui_undo_stack_.pop_back();
                if (gui_status_) gui_status_->setText(QStringLiteral("%1: %2").arg(qs(prop), qs(err)));
                return;
            }
            const bool still_over = !(project.starter_gui.get_property(id, prop) == def);
            guiStylePropLabel(label_widget, still_over);
            if (reset_btn) reset_btn->setEnabled(still_over);
            guiCommitChange(prop + " changed", false);
            if (prop == "Name") refreshGuiTree();
        };
        connect(reset_btn, &QPushButton::clicked, this, [this, id, prop, def]() {
            guiPushUndo();
            std::string err;
            project.starter_gui.set_property(id, prop, def, &err);
            if (GuiNode* node = project.starter_gui.find(id)) node->props.erase(prop);
            guiCommitChange(prop + " reset", false);
            refreshGuiInspector();
            if (prop == "Name") refreshGuiTree();
        });

        if (kind == PropKind::Bool) {
            QCheckBox* box = new QCheckBox(row);
            box->setChecked(cur.kind == PropKind::Bool ? cur.b : false);
            row_lay->addWidget(box, 1);
            connect(box, &QCheckBox::toggled, this, [applyValue](bool on) {
                applyValue(GuiValue::make_bool(on));
            });
        } else if (kind == PropKind::Number) {
            const QStringList enums = guiEnumNames(prop);
            if (!enums.isEmpty()) {
                QComboBox* combo = new QComboBox(row);
                combo->addItems(enums);
                int idx = static_cast<int>(std::lround(cur.kind == PropKind::Number ? cur.n : def.n));
                if (idx < 0 || idx >= enums.size()) idx = 0;
                combo->setCurrentIndex(idx);
                row_lay->addWidget(combo, 1);
                connect(combo, &QComboBox::currentIndexChanged, this, [applyValue](int i) {
                    applyValue(GuiValue::make_number(static_cast<double>(i)));
                });
            } else {
                QDoubleSpinBox* spin = new QDoubleSpinBox(row);
                spin->setRange(-1000000.0, 1000000.0);
                spin->setDecimals(3);
                spin->setSingleStep(prop == "Rotation" ? 5.0 : 1.0);
                spin->setValue(cur.kind == PropKind::Number ? cur.n : def.n);
                row_lay->addWidget(spin, 1);
                connect(spin, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [applyValue](double v) {
                    applyValue(GuiValue::make_number(v));
                });
            }
        } else if (kind == PropKind::String) {
            const std::string text = cur.kind == PropKind::String ? cur.s : std::string();
            if (prop == "Text" || prop == "PlaceholderText") {
                QPlainTextEdit* edit = new QPlainTextEdit(row);
                edit->setPlainText(qs(text));
                edit->setFixedHeight(52);
                edit->setTabChangesFocus(true);
                row_lay->addWidget(edit, 1);
                connect(edit, &QPlainTextEdit::textChanged, this, [edit, applyValue]() {
                    applyValue(GuiValue::make_string(ss(edit->toPlainText())));
                });
            } else if (prop == "Adornee") {
                QLineEdit* edit = new QLineEdit(qs(text), row);
                edit->setPlaceholderText(QStringLiteral("entity name or #id (optionally Name:Bone)"));
                row_lay->addWidget(edit, 1);
                QPushButton* pick = new QPushButton(QStringLiteral("..."), row);
                pick->setFixedWidth(24);
                row_lay->addWidget(pick);
                connect(edit, &QLineEdit::editingFinished, this, [edit, applyValue]() {
                    applyValue(GuiValue::make_string(ss(edit->text().trimmed())));
                });
                connect(pick, &QPushButton::clicked, this, [this, edit, applyValue, row, pick]() {
                    QMenu menu(row);
                    std::unordered_map<std::string, int> name_counts;
                    std::vector<std::pair<std::string, std::string>> entries;
                    for (entt::entity e : collectSceneEntities(registry)) {
                        const uint32_t eid = static_cast<uint32_t>(e);
                        const std::string nm = studio_scene_fwd::entity_display_name(registry, e);
                        ++name_counts[nm];
                        entries.emplace_back(nm, std::to_string(eid));
                    }
                    for (const auto& ent : entries) {
                        const bool unique = !ent.first.empty() && name_counts[ent.first] == 1;
                        const std::string ref = unique ? ent.first : ("#" + ent.second);
                        QAction* act = menu.addAction(qs(ent.first.empty() ? ("#" + ent.second)
                                                                         : (ent.first + "  #" + ent.second)));
                        act->setData(qs(ref));
                    }
                    if (entries.empty()) menu.addAction(QStringLiteral("(no entities)"))->setEnabled(false);
                    QAction* chosen = menu.exec(pick->mapToGlobal(QPoint(0, pick->height())));
                    if (!chosen || chosen->data().toString().isEmpty()) return;
                    edit->setText(chosen->data().toString());
                    applyValue(GuiValue::make_string(ss(chosen->data().toString())));
                });
            } else if (prop == "AdorneeBone") {
                QLineEdit* edit = new QLineEdit(qs(text), row);
                edit->setPlaceholderText(QStringLiteral("Head / Torso (optional)"));
                row_lay->addWidget(edit, 1);
                connect(edit, &QLineEdit::editingFinished, this, [edit, applyValue]() {
                    applyValue(GuiValue::make_string(ss(edit->text().trimmed())));
                });
            } else if (prop == "Image") {
                QLineEdit* edit = new QLineEdit(qs(text), row);
                edit->setPlaceholderText(QStringLiteral("assets/... (no remote URLs)"));
                row_lay->addWidget(edit, 1);
                QPushButton* pick = new QPushButton(QStringLiteral("..."), row);
                pick->setFixedWidth(24);
                row_lay->addWidget(pick);
                connect(edit, &QLineEdit::editingFinished, this, [edit, applyValue]() {
                    applyValue(GuiValue::make_string(ss(edit->text().trimmed())));
                });
                connect(pick, &QPushButton::clicked, this, [this, edit, applyValue, row]() {
                    const QString file = QFileDialog::getOpenFileName(
                        row, QStringLiteral("Pick image asset"), QStringLiteral("assets"),
                        QStringLiteral("Images (*.png *.jpg *.jpeg *.bmp)"));
                    if (file.isEmpty()) return;
                    QString rel = QDir(QDir::currentPath()).relativeFilePath(file);
                    rel.replace(QLatin1Char('\\'), QLatin1Char('/'));
                    edit->setText(rel);
                    applyValue(GuiValue::make_string(ss(rel)));
                });
            } else {
                QLineEdit* edit = new QLineEdit(qs(text), row);
                row_lay->addWidget(edit, 1);
                connect(edit, &QLineEdit::editingFinished, this, [edit, applyValue]() {
                    applyValue(GuiValue::make_string(ss(edit->text())));
                });
            }
        } else if (kind == PropKind::Color3) {
            const GuiColor3 c = cur.kind == PropKind::Color3 ? cur.color : def.color;
            QLineEdit* edit = new QLineEdit(guiColorToHex(c), row);
            edit->setFixedWidth(78);
            row_lay->addWidget(edit, 1);
            QPushButton* pick = new QPushButton(QStringLiteral("..."), row);
            pick->setFixedWidth(24);
            row_lay->addWidget(pick);
            auto applyColor = [edit, applyValue]() {
                GuiColor3 col;
                if (guiParseHex(edit->text(), col)) applyValue(GuiValue::make_color(col));
            };
            connect(edit, &QLineEdit::editingFinished, this, applyColor);
            connect(pick, &QPushButton::clicked, this, [edit, applyValue, row]() {
                GuiColor3 parsed;
                guiParseHex(edit->text(), parsed);
                const QColor initial = QColor::fromRgbF(parsed.r, parsed.g, parsed.b);
                const QColor chosen = QColorDialog::getColor(initial, row, QStringLiteral("Pick color"));
                if (!chosen.isValid()) return;
                edit->setText(chosen.name(QColor::HexRgb).toUpper());
                GuiColor3 col;
                col.r = static_cast<float>(chosen.redF());
                col.g = static_cast<float>(chosen.greenF());
                col.b = static_cast<float>(chosen.blueF());
                applyValue(GuiValue::make_color(col));
            });
        } else if (kind == PropKind::Vector2) {
            const GuiVec2 v = cur.kind == PropKind::Vector2 ? cur.v2 : def.v2;
            QDoubleSpinBox* sx = new QDoubleSpinBox(row);
            QDoubleSpinBox* sy = new QDoubleSpinBox(row);
            for (QDoubleSpinBox* s : {sx, sy}) {
                s->setRange(-1000000.0, 1000000.0);
                s->setDecimals(3);
            }
            sx->setValue(v.x);
            sy->setValue(v.y);
            row_lay->addWidget(sx, 1);
            row_lay->addWidget(sy, 1);
            auto push = [applyValue, sx, sy]() {
                applyValue(GuiValue::make_vec2(GuiVec2{static_cast<float>(sx->value()),
                                                       static_cast<float>(sy->value())}));
            };
            connect(sx, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [push](double) { push(); });
            connect(sy, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [push](double) { push(); });
        } else if (kind == PropKind::UDim) {
            const GuiUDim u = cur.kind == PropKind::UDim ? cur.u : def.u;
            QDoubleSpinBox* scale_spin = new QDoubleSpinBox(row);
            QDoubleSpinBox* off_spin = new QDoubleSpinBox(row);
            for (QDoubleSpinBox* s : {scale_spin, off_spin}) {
                s->setRange(-1000000.0, 1000000.0);
                s->setDecimals(3);
                row_lay->addWidget(s, 1);
            }
            scale_spin->setPrefix(QStringLiteral("s "));
            off_spin->setPrefix(QStringLiteral("o "));
            scale_spin->setValue(u.scale);
            off_spin->setValue(u.offset);
            auto push = [applyValue, scale_spin, off_spin]() {
                applyValue(GuiValue::make_udim(GuiUDim{static_cast<float>(scale_spin->value()),
                                                       static_cast<float>(off_spin->value())}));
            };
            connect(scale_spin, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [push](double) { push(); });
            connect(off_spin, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [push](double) { push(); });
        } else if (kind == PropKind::UDim2) {
            const GuiUDim2 u = cur.kind == PropKind::UDim2 ? cur.u2 : def.u2;
            QWidget* grid_host = new QWidget(row);
            QGridLayout* grid = new QGridLayout(grid_host);
            grid->setContentsMargins(0, 0, 0, 0);
            grid->setSpacing(2);
            const char* const names[4] = {"X s", "X o", "Y s", "Y o"};
            const double vals[4] = {u.x.scale, u.x.offset, u.y.scale, u.y.offset};
            QDoubleSpinBox* spins[4] = {nullptr, nullptr, nullptr, nullptr};
            for (int i = 0; i < 4; ++i) {
                QLabel* mini = new QLabel(qs(names[i]), grid_host);
                mini->setStyleSheet(QStringLiteral("color:#9A9AA5;font-size:10px;"));
                grid->addWidget(mini, 0, i);
                spins[i] = new QDoubleSpinBox(grid_host);
                spins[i]->setRange(-1000000.0, 1000000.0);
                spins[i]->setDecimals(3);
                spins[i]->setValue(vals[i]);
                grid->addWidget(spins[i], 1, i);
            }
            row_lay->addWidget(grid_host, 1);
            auto push = [applyValue, spins]() {
                applyValue(GuiValue::make_udim2(GuiUDim2{
                    GuiUDim{static_cast<float>(spins[0]->value()), static_cast<float>(spins[1]->value())},
                    GuiUDim{static_cast<float>(spins[2]->value()), static_cast<float>(spins[3]->value())}}));
            };
            for (int i = 0; i < 4; ++i) {
                connect(spins[i], qOverload<double>(&QDoubleSpinBox::valueChanged), this,
                        [push](double) { push(); });
            }
        }
        row_lay->addWidget(reset_btn);
        form->addRow(label_widget, row);
    }
    gui_inspector_updating_ = false;
}
// ---------------------------------------------------------------------------
// GUI issue card + Create GUI wizard
// ---------------------------------------------------------------------------
void StudioWindow::refreshGuiIssue() {
    if (!gui_issue_card_) return;
    using namespace crumblt::gui;
    GuiDocument& doc = project.starter_gui;
    QString message;
    QString kind;
    QString fixText;
    uint32_t node = 0;

    auto checkNode = [&](uint32_t id) -> bool {
        const GuiNode* n = doc.find(id);
        if (!n || id == doc.root() || n->owner_script != 0) return false;
        if (n->cls == GuiClass::ImageLabel || n->cls == GuiClass::ImageButton) {
            const std::string image = doc.get_string(id, "Image");
            if (!image.empty()) {
                const QString qimage = qs(image);
                const bool remote = qimage.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive) ||
                                    qimage.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive) ||
                                    qimage.startsWith(QStringLiteral("rbxasset:"), Qt::CaseInsensitive);
                if (remote || !QFileInfo::exists(qimage)) {
                    node = id;
                    kind = QStringLiteral("missing-image");
                    fixText = QStringLiteral("Pick image...");
                    const QString nodeName = qs(doc.get_string(id, "Name"));
                    message = remote
                        ? QStringLiteral("The image on %1 uses a web address. GUI images must be local project files. Pick an image from assets/ instead.").arg(nodeName)
                        : QStringLiteral("The image file %1 on %2 was not found. Pick an existing image, or clear Image under Properties.").arg(qimage, nodeName);
                    if (show_developer_details_)
                        message += QStringLiteral("\nDetails: missing asset '%1' on node #%2").arg(qimage).arg(id);
                    return true;
                }
            }
        }
        if (gui_class_is_element(n->cls)) {
            const GuiNode* parent = n->parent ? doc.find(n->parent) : nullptr;
            const bool valid_parent = parent && (parent->cls == GuiClass::ScreenGui ||
                                                  gui_class_is_world(parent->cls) ||
                                                  gui_class_is_element(parent->cls));
            if (!valid_parent) {
                node = id;
                kind = QStringLiteral("invalid-parent");
                fixText = QStringLiteral("Move to screen");
                message = QStringLiteral("%1 (%2) needs a ScreenGui or Frame as its parent. Press Fix to move it under a screen.")
                    .arg(qs(doc.get_string(id, "Name")), qs(gui_class_name(n->cls)));
                if (show_developer_details_)
                    message += QStringLiteral("\nDetails: node #%1 parent #%2").arg(id).arg(n->parent);
                return true;
            }
        }
        return false;
    };

    bool found = false;
    const uint32_t sel = project.gui_selected_node;
    if (sel != 0 && doc.has(sel)) found = checkNode(sel);
    if (!found) {
        for (uint32_t id : doc.preorder()) {
            if (id == sel) continue;
            if (checkNode(id)) { found = true; break; }
        }
    }
    if (!found) {
        gui_issue_kind_.clear();
        gui_issue_node_ = 0;
        gui_issue_card_->hide();
        return;
    }
    gui_issue_kind_ = kind;
    gui_issue_node_ = node;
    gui_issue_label_->setText(message);
    gui_issue_fix_btn_->setText(fixText);
    gui_issue_help_btn_->setText(QStringLiteral("Open Help"));
    gui_issue_card_->show();
}

void StudioWindow::actionCreateGuiWizard() {
    if (session.is_playing.load()) {
        setStatus("Stop Play Mode before creating GUI.");
        return;
    }
    GuiWizardResult result;
    if (!runCreateGuiWizard(this, result)) return;
    using namespace crumblt::gui;
    GuiDocument& doc = project.starter_gui;
    const std::string snap = doc.to_json();
    std::string err;

    auto addNode = [&](GuiClass cls, uint32_t parent, const std::string& name) -> uint32_t {
        const uint32_t id = doc.create(cls, parent, 0, &err);
        if (id == 0) return 0;
        doc.set_string(id, "Name", name);
        return id;
    };
    auto setSize = [&](uint32_t id, GuiUDim2 v) {
        std::string e; doc.set_property(id, "Size", GuiValue::make_udim2(v), &e);
    };
    auto setPos = [&](uint32_t id, GuiUDim2 v) {
        std::string e; doc.set_property(id, "Position", GuiValue::make_udim2(v), &e);
    };
    auto setAnchor = [&](uint32_t id, float ax, float ay) {
        std::string e; doc.set_property(id, "AnchorPoint", GuiValue::make_vec2(GuiVec2{ax, ay}), &e);
    };
    auto setText = [&](uint32_t id, const std::string& text) {
        std::string e; doc.set_property(id, "Text", GuiValue::make_string(text), &e);
    };

    const std::string screenName = result.screen_name.trimmed().isEmpty()
        ? std::string("MainScreen") : ss(result.screen_name.trimmed());
    const uint32_t screen = addNode(GuiClass::ScreenGui, doc.root(), screenName);
    uint32_t selected = screen;
    bool built = screen != 0;
    const QString preset = result.preset;
    if (built && preset == QLatin1String("Button")) {
        const uint32_t b = addNode(GuiClass::TextButton, screen, "Button1");
        built = b != 0;
        if (built) {
            setSize(b, GuiUDim2{GuiUDim{0.0f, 180.0f}, GuiUDim{0.0f, 48.0f}});
            setPos(b, GuiUDim2{GuiUDim{0.5f, -90.0f}, GuiUDim{0.5f, -24.0f}});
            setAnchor(b, 0.5f, 0.5f);
            setText(b, "Click me");
            selected = b;
        }
    } else if (built && preset == QLatin1String("Label")) {
        const uint32_t l = addNode(GuiClass::TextLabel, screen, "Label1");
        built = l != 0;
        if (built) {
            setSize(l, GuiUDim2{GuiUDim{0.0f, 320.0f}, GuiUDim{0.0f, 48.0f}});
            setPos(l, GuiUDim2{GuiUDim{0.5f, -160.0f}, GuiUDim{0.15f, 0.0f}});
            setAnchor(l, 0.5f, 0.0f);
            setText(l, "Hello!");
            selected = l;
        }
    } else if (built && preset == QLatin1String("Panel")) {
        const uint32_t f = addNode(GuiClass::Frame, screen, "Panel1");
        built = f != 0;
        if (built) {
            setSize(f, GuiUDim2{GuiUDim{0.0f, 440.0f}, GuiUDim{0.0f, 280.0f}});
            setPos(f, GuiUDim2{GuiUDim{0.5f, -220.0f}, GuiUDim{0.5f, -140.0f}});
            setAnchor(f, 0.5f, 0.5f);
            selected = f;
        }
    } else if (built) {
        const uint32_t top = addNode(GuiClass::Frame, screen, "TopBar");
        const uint32_t bottom = addNode(GuiClass::Frame, screen, "BottomBar");
        built = top != 0 && bottom != 0;
        if (built) {
            setSize(top, GuiUDim2{GuiUDim{1.0f, 0.0f}, GuiUDim{0.0f, 56.0f}});
            setPos(top, GuiUDim2{GuiUDim{0.0f, 0.0f}, GuiUDim{0.0f, 0.0f}});
            const uint32_t title = addNode(GuiClass::TextLabel, top, "TitleLabel");
            if (title) {
                setSize(title, GuiUDim2{GuiUDim{0.0f, 240.0f}, GuiUDim{0.0f, 32.0f}});
                setPos(title, GuiUDim2{GuiUDim{0.5f, -120.0f}, GuiUDim{0.5f, -16.0f}});
                setAnchor(title, 0.5f, 0.5f);
                setText(title, "HUD");
            }
            setSize(bottom, GuiUDim2{GuiUDim{1.0f, 0.0f}, GuiUDim{0.0f, 72.0f}});
            setPos(bottom, GuiUDim2{GuiUDim{0.0f, 0.0f}, GuiUDim{1.0f, -72.0f}});
            const uint32_t b1 = addNode(GuiClass::TextButton, bottom, "Button1");
            const uint32_t b2 = addNode(GuiClass::TextButton, bottom, "Button2");
            if (b1) {
                setSize(b1, GuiUDim2{GuiUDim{0.0f, 150.0f}, GuiUDim{0.0f, 44.0f}});
                setPos(b1, GuiUDim2{GuiUDim{0.5f, -160.0f}, GuiUDim{0.5f, -22.0f}});
                setAnchor(b1, 0.5f, 0.5f);
                setText(b1, "Play");
            }
            if (b2) {
                setSize(b2, GuiUDim2{GuiUDim{0.0f, 150.0f}, GuiUDim{0.0f, 44.0f}});
                setPos(b2, GuiUDim2{GuiUDim{0.5f, 10.0f}, GuiUDim{0.5f, -22.0f}});
                setAnchor(b2, 0.5f, 0.5f);
                setText(b2, "Settings");
            }
            selected = b1 ? b1 : (b2 ? b2 : bottom);
        }
    }
    if (built && result.add_title && preset != QLatin1String("HUD layout") &&
        preset != QLatin1String("Label")) {
        const uint32_t t = addNode(GuiClass::TextLabel, screen, "TitleLabel");
        if (t) {
            setSize(t, GuiUDim2{GuiUDim{0.0f, 240.0f}, GuiUDim{0.0f, 36.0f}});
            setPos(t, GuiUDim2{GuiUDim{0.5f, -120.0f}, GuiUDim{0.0f, 12.0f}});
            setAnchor(t, 0.5f, 0.0f);
            setText(t, "Title");
        }
    }
    if (!built) {
        std::string restore_err;
        GuiDocument restored;
        if (GuiDocument::from_json(snap, restored, &restore_err)) doc = std::move(restored);
        if (gui_status_) {
            gui_status_->setText(QStringLiteral("Could not create the GUI: %1").arg(
                qs(err.empty() ? "the screen limit was reached" : err)));
            gui_status_->show();
        }
        refreshGuiIssue();
        return;
    }
    gui_undo_stack_.push_back(snap);
    if (gui_undo_stack_.size() > 50) gui_undo_stack_.erase(gui_undo_stack_.begin());
    gui_redo_stack_.clear();
    project.gui_selected_node = selected;
    guiCommitChange("Created " + result.preset.toStdString() + " screen '" + screenName + "'", true);
    refreshGuiTree();
    refreshGuiInspector();
    if (gui_dock_) { gui_dock_->show(); gui_dock_->raise(); }
}

