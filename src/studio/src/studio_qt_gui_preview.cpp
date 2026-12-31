#include "studio_qt_gui_preview.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QFileInfo>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QVBoxLayout>
#include <QWizard>
#include <QWizardPage>

#include <algorithm>
#include <cmath>

namespace {

QColor guiColor(const crumblt::gui::GuiColor3& c, float alpha = 1.0f) {
    return QColor::fromRgbF(
        std::clamp(c.r, 0.0f, 1.0f), std::clamp(c.g, 0.0f, 1.0f), std::clamp(c.b, 0.0f, 1.0f),
        std::clamp(alpha, 0.0f, 1.0f));
}

QString className(crumblt::gui::GuiClass cls) {
    return QString::fromLatin1(crumblt::gui::gui_class_name(cls));
}

} // namespace

GuiPreviewWidget::GuiPreviewWidget(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("guiPreview"));
    setMinimumHeight(120);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
}

void GuiPreviewWidget::setDocument(const crumblt::gui::GuiDocument& doc, uint32_t selected_id) {
    doc_ = doc;
    selected_id_ = selected_id;
    update();
}

void GuiPreviewWidget::setDeviceSize(int width, int height) {
    device_w_ = std::max(1, width);
    device_h_ = std::max(1, height);
    update();
}

void GuiPreviewWidget::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.fillRect(rect(), QColor(0x0B, 0x0B, 0x0D));

    if (doc_.root() == 0 || doc_.children_of(doc_.root()).empty()) {
        p.setPen(QColor(0x9A, 0x9A, 0xA5));
        p.drawText(rect(), Qt::AlignCenter, empty_message_.isEmpty() ? QStringLiteral("No GUI yet") : empty_message_);
        return;
    }

    const double w = std::max(1, width());
    const double h = std::max(1, height());
    const double fit = std::min(w / device_w_, h / device_h_);
    const double disp_w = device_w_ * fit;
    const double disp_h = device_h_ * fit;
    const double ox = (w - disp_w) * 0.5;
    const double oy = (h - disp_h) * 0.5;
    const QRectF screen(ox, oy, disp_w, disp_h);
    p.fillRect(screen, QColor(0x16, 0x16, 0x1B));
    p.setPen(QPen(QColor(0x33, 0x33, 0x3D), 1));
    p.drawRect(screen);

    const crumblt::gui::GuiLayout layout = crumblt::gui::compute_layout(doc_, static_cast<float>(device_w_), static_cast<float>(device_h_));
    auto map_rect = [&](const crumblt::gui::GuiRect& r) -> QRectF {
        const double x = ox + (layout.viewport.offset_x + r.x * layout.viewport.scale) * fit;
        const double y = oy + (layout.viewport.offset_y + r.y * layout.viewport.scale) * fit;
        return QRectF(x, y, r.w * layout.viewport.scale * fit, r.h * layout.viewport.scale * fit);
    };

    for (uint32_t id : layout.draw_order) {
        const crumblt::gui::GuiLayoutEntry* e = layout.find(id);
        if (!e || e->is_root || e->is_screen_gui || e->is_world_gui) continue;
        const QRectF r = map_rect(e->rect);
        if (r.width() <= 0.01 || r.height() <= 0.01) continue;

        p.save();
        if (e->clip_active) {
            const QRectF clip = map_rect(e->clip_rect).intersected(screen);
            if (clip.isEmpty()) { p.restore(); continue; }
            p.setClipRect(clip, Qt::IntersectClip);
        }
        if (std::fabs(e->rotation) > 0.01f) {
            const QPointF pivot(ox + (layout.viewport.offset_x + e->pivot.x * layout.viewport.scale) * fit,
                                oy + (layout.viewport.offset_y + e->pivot.y * layout.viewport.scale) * fit);
            p.translate(pivot);
            p.rotate(e->rotation);
            p.translate(-pivot);
        }

        const auto& doc = doc_;
        const auto cls = e->cls;
        const bool is_text = crumblt::gui::gui_class_is_text(cls);
        const bool is_button = crumblt::gui::gui_class_is_button(cls);
        const bool is_image = crumblt::gui::gui_class_is_image(cls);

        if (crumblt::gui::gui_class_is_element(cls)) {
            const float bg_t = static_cast<float>(doc.get_number(id, "BackgroundTransparency", 0.0));
            QColor bg = guiColor(doc.get_color(id, "BackgroundColor3"), 1.0f - bg_t);
            if (bg.isValid() && bg.alpha() > 0) {
                p.setPen(Qt::NoPen);
                p.setBrush(bg);
                p.drawRoundedRect(r, 2.0, 2.0);
            }
            const int border = std::clamp(static_cast<int>(doc.get_number(id, "BorderSizePixel", 1.0)), 0, 8);
            if (border > 0) {
                p.setBrush(Qt::NoBrush);
                p.setPen(QPen(guiColor(doc.get_color(id, "BorderColor3"), 0.85f), std::max(1, border)));
                p.drawRect(r);
            }
            if (is_text) {
                QString text = QString::fromStdString(doc.get_string(id, "Text"));
                if (cls == crumblt::gui::GuiClass::TextBox && text.isEmpty()) {
                    text = QString::fromStdString(doc.get_string(id, "PlaceholderText"));
                }
                if (!text.isEmpty()) {
                    const float text_t = static_cast<float>(doc.get_number(id, "TextTransparency", 0.0));
                    p.setPen(guiColor(doc.get_color(id, "TextColor3"), 1.0f - text_t));
                    const int text_size = std::clamp(static_cast<int>(doc.get_number(id, "TextSize", 14.0)), 6, 96);
                    QFont f = p.font();
                    f.setPixelSize(std::max(6, static_cast<int>(std::lround(text_size * layout.viewport.scale * fit))));
                    p.setFont(f);
                    const int x_align = static_cast<int>(doc.get_number(id, "TextXAlignment", 2.0));
                    const int y_align = static_cast<int>(doc.get_number(id, "TextYAlignment", 1.0));
                    const Qt::Alignment qa = (x_align == 0 ? Qt::AlignLeft : x_align == 1 ? Qt::AlignRight : Qt::AlignHCenter) |
                                             (y_align == 0 ? Qt::AlignTop : y_align == 2 ? Qt::AlignBottom : Qt::AlignVCenter);
                    p.drawText(r.adjusted(4, 2, -4, -2), static_cast<int>(qa) | Qt::TextWordWrap, text);
                }
            }
            if (is_image && !is_text) {
                const QString path = QString::fromStdString(doc.get_string(id, "Image"));
                p.setPen(QColor(0x8F, 0xB7, 0xFF));
                p.setBrush(Qt::NoBrush);
                if (path.isEmpty()) {
                    p.drawLine(r.topLeft(), r.bottomRight());
                    p.drawLine(r.topRight(), r.bottomLeft());
                } else {
                    p.drawText(r, Qt::AlignCenter | Qt::TextWordWrap,
                               QStringLiteral("Image\n%1").arg(QFileInfo(path).fileName()));
                }
            } else if (is_image && is_text && !doc.get_string(id, "Image").empty()) {
                p.setPen(QPen(QColor(0x8F, 0xB7, 0xFF), 1, Qt::DotLine));
                p.setBrush(Qt::NoBrush);
                p.drawRect(r);
            }
        }

        if (id == selected_id_) {
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(QColor(0xFF, 0xD1, 0x66), 2, Qt::DashLine));
            p.drawRect(r.adjusted(-1, -1, 1, 1));
        }
        p.restore();
    }

    if (!empty_message_.isEmpty()) {
        p.setPen(QColor(0x9A, 0x9A, 0xA5));
        p.drawText(rect().adjusted(8, 8, -8, -8), Qt::AlignBottom | Qt::AlignHCenter | Qt::TextWordWrap, empty_message_);
    }
}

// ---------------------------------------------------------------------------
// Create GUI wizard
// ---------------------------------------------------------------------------
namespace {

class CreateGuiWizard : public QWizard {
public:
    explicit CreateGuiWizard(QWidget* parent) : QWizard(parent) {
        setWindowTitle(QStringLiteral("Create GUI"));
        setObjectName(QStringLiteral("createGuiWizard"));
        setWizardStyle(QWizard::ModernStyle);
        setOption(QWizard::NoBackButtonOnStartPage, true);
        setMinimumSize(560, 420);

        auto* preset_page = new QWizardPage(this);
        preset_page->setTitle(QStringLiteral("Step 1 - Choose a template"));
        preset_page->setSubTitle(QStringLiteral("Pick a starting layout. You can edit or add elements afterwards."));
        auto* pl = new QVBoxLayout(preset_page);
        auto* preset_label = new QLabel(QStringLiteral("What do you want to build?"), preset_page);
        pl->addWidget(preset_label);
        preset_ = new QComboBox(preset_page);
        preset_->setObjectName(QStringLiteral("guiWizardPreset"));
        preset_->addItem(QStringLiteral("Button"), QStringLiteral("Button"));
        preset_->addItem(QStringLiteral("Label"), QStringLiteral("Label"));
        preset_->addItem(QStringLiteral("Panel"), QStringLiteral("Panel"));
        preset_->addItem(QStringLiteral("HUD layout"), QStringLiteral("HUD layout"));
        pl->addWidget(preset_);
        desc_ = new QLabel(preset_page);
        desc_->setWordWrap(true);
        desc_->setObjectName(QStringLiteral("cardHint"));
        pl->addWidget(desc_);
        pl->addStretch(1);
        setPage(0, preset_page);

        auto* screen_page = new QWizardPage(this);
        screen_page->setTitle(QStringLiteral("Step 2 - Name the screen"));
        screen_page->setSubTitle(QStringLiteral("The screen will be added under StarterGui."));
        auto* fl = new QFormLayout(screen_page);
        screen_name_ = new QLineEdit(screen_page);
        screen_name_->setObjectName(QStringLiteral("guiWizardScreenName"));
        fl->addRow(QStringLiteral("Screen name:"), screen_name_);
        add_title_ = new QCheckBox(QStringLiteral("Also add a title label"), screen_page);
        fl->addRow(QString(), add_title_);
        setPage(1, screen_page);

        auto* review_page = new QWizardPage(this);
        review_page->setTitle(QStringLiteral("Step 3 - Review"));
        review_page->setSubTitle(QStringLiteral("Press Create GUI to add this hierarchy."));
        auto* rl = new QVBoxLayout(review_page);
        review_ = new QLabel(review_page);
        review_->setWordWrap(true);
        review_->setObjectName(QStringLiteral("guiWizardReview"));
        review_->setTextInteractionFlags(Qt::TextSelectableByMouse);
        rl->addWidget(review_);
        rl->addStretch(1);
        setPage(2, review_page);

        connect(preset_, &QComboBox::currentIndexChanged, this, [this](int) {
            updateDescription();
            if (!screen_name_->text().trimmed().isEmpty() || screen_name_->property("edited").toBool() == false) {
                screen_name_->setText(defaultScreenName());
            }
        });
        connect(screen_name_, &QLineEdit::textEdited, this, [this](const QString&) {
            screen_name_->setProperty("edited", true);
        });
        connect(this, &QWizard::currentIdChanged, this, [this](int) {
            if (currentId() == 2) updateReview();
            if (currentId() == 1) {
                screen_name_->setProperty("edited", !screen_name_->text().isEmpty() &&
                                                      screen_name_->text() != defaultScreenName());
            }
        });
        updateDescription();
        screen_name_->setText(defaultScreenName());
    }

    QString defaultScreenName() const {
        if (preset_->currentText() == QLatin1String("HUD layout")) return QStringLiteral("HudScreen");
        return QStringLiteral("MainScreen");
    }

    void updateDescription() {
        const QString p = preset_->currentText();
        if (p == QLatin1String("Button")) {
            desc_->setText(QStringLiteral("A screen with one centered button you can click."));
        } else if (p == QLatin1String("Label")) {
            desc_->setText(QStringLiteral("A screen with one short text label, good for titles and messages."));
        } else if (p == QLatin1String("Panel")) {
            desc_->setText(QStringLiteral("A screen with a rectangular panel for grouping other elements."));
        } else {
            desc_->setText(QStringLiteral("A HUD with a top bar showing one label and a bottom bar with two buttons."));
        }
    }

    void updateReview() {
        const QString p = preset_->currentText();
        const QString name = screen_name_->text().trimmed().isEmpty() ? defaultScreenName() : screen_name_->text().trimmed();
        QString tree;
        if (p == QLatin1String("Button")) {
            tree = QStringLiteral("ScreenGui \"%1\"\n  TextButton \"Button1\"").arg(name);
        } else if (p == QLatin1String("Label")) {
            tree = QStringLiteral("ScreenGui \"%1\"\n  TextLabel \"Label1\"").arg(name);
        } else if (p == QLatin1String("Panel")) {
            tree = QStringLiteral("ScreenGui \"%1\"\n  Frame \"Panel1\"").arg(name);
        } else {
            tree = QStringLiteral("ScreenGui \"%1\"\n  Frame \"TopBar\"\n    TextLabel \"TitleLabel\"\n  Frame \"BottomBar\"\n    TextButton \"Button1\"\n    TextButton \"Button2\"").arg(name);
        }
        if (add_title_->isChecked() && p != QLatin1String("HUD layout") && p != QLatin1String("Label")) {
            tree += QStringLiteral("\n  TextLabel \"TitleLabel\"");
        }
        review_->setText(QStringLiteral("Template: <b>%1</b><br>Screen name: <b>%2</b><br><br><pre style=\"font-family:Consolas,monospace;\">%3</pre>")
                             .arg(p.toHtmlEscaped(), name.toHtmlEscaped(), tree.toHtmlEscaped()));
    }

    GuiWizardResult result() const {
        GuiWizardResult out;
        out.preset = preset_->currentText();
        out.screen_name = screen_name_->text().trimmed().isEmpty() ? defaultScreenName() : screen_name_->text().trimmed();
        out.add_title = add_title_->isChecked();
        return out;
    }

private:
    QComboBox* preset_{nullptr};
    QLabel* desc_{nullptr};
    QLineEdit* screen_name_{nullptr};
    QCheckBox* add_title_{nullptr};
    QLabel* review_{nullptr};
};

} // namespace

bool runCreateGuiWizard(QWidget* parent, GuiWizardResult& out) {
    CreateGuiWizard wizard(parent);
    if (wizard.exec() != QDialog::Accepted) return false;
    out = wizard.result();
    return true;
}