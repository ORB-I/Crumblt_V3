#pragma once
// Live player-view preview of the StarterGui document and the Create GUI
// wizard used by the GUI Editor dock. Both are plain Qt widgets with no GL
// dependency so they redraw immediately while editing.
#include <QWidget>
#include <QString>
#include "crumblt/core/gui.hpp"

class GuiPreviewWidget : public QWidget {
    Q_OBJECT
public:
    explicit GuiPreviewWidget(QWidget* parent = nullptr);

    void setDocument(const crumblt::gui::GuiDocument& doc, uint32_t selected_id = 0);
    void setDeviceSize(int width, int height);
    void setEmptyMessage(const QString& text) { empty_message_ = text; update(); }
    QSize sizeHint() const override { return QSize(280, 170); }
    QSize minimumSizeHint() const override { return QSize(160, 100); }

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    crumblt::gui::GuiDocument doc_;
    uint32_t selected_id_{0};
    int device_w_{1600};
    int device_h_{900};
    QString empty_message_;
};

struct GuiWizardResult {
    QString preset;
    QString screen_name;
    bool add_title{false};
};

bool runCreateGuiWizard(QWidget* parent, GuiWizardResult& out);