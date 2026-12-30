// Shared Crumblt Qt 6 theme: mirrors the website V1 tokens (near-black
// surfaces, thin seams, red accent, 2px radius). Used by Studio and the Client.
#pragma once

#include <QApplication>
#include <QColor>
#include <QFont>
#include <QPalette>
#include <QPushButton>
#include <QString>
#include <QStyle>

namespace crumblt::qt_theme {

inline void apply_palette(QApplication* app) {
    if (!app) return;
    QPalette pal;
        pal.setColor(QPalette::Window, QColor(12, 12, 14));
        pal.setColor(QPalette::WindowText, QColor(242, 242, 244));
        pal.setColor(QPalette::Base, QColor(12, 12, 14));
        pal.setColor(QPalette::AlternateBase, QColor(20, 20, 22));
        pal.setColor(QPalette::Text, QColor(242, 242, 244));
        pal.setColor(QPalette::Button, QColor(38, 38, 43));
        pal.setColor(QPalette::ButtonText, QColor(242, 242, 244));
        pal.setColor(QPalette::BrightText, QColor(255, 255, 255));
        pal.setColor(QPalette::Highlight, QColor(230, 57, 70));
        pal.setColor(QPalette::HighlightedText, QColor(242, 242, 244));
        pal.setColor(QPalette::ToolTipBase, QColor(30, 30, 34));
        pal.setColor(QPalette::ToolTipText, QColor(242, 242, 244));
        pal.setColor(QPalette::PlaceholderText, QColor(138, 138, 148));
        pal.setColor(QPalette::Mid, QColor(51, 51, 58));
        pal.setColor(QPalette::Dark, QColor(12, 12, 14));
        pal.setColor(QPalette::Light, QColor(46, 46, 52));
        pal.setColor(QPalette::Disabled, QPalette::Text, QColor(138, 138, 148));
        pal.setColor(QPalette::Disabled, QPalette::ButtonText, QColor(138, 138, 148));
        pal.setColor(QPalette::Disabled, QPalette::WindowText, QColor(138, 138, 148));
        app->setPalette(pal);
}

inline const char* stylesheet() {
    return R"QSS(
* { outline: none; }
QMainWindow, QDialog { background: #0C0C0E; }
QWidget#panel, QWidget#inspectorBody { background: #141416; }
QWidget#viewportBar { background: #0C0C0E; border-bottom: 1px solid #33333A; }
QLabel { color: #B9B9C2; background: transparent; }
QLabel#viewportTitle { color: #8A8A94; font-weight: 600; font-size: 10px; letter-spacing: 1px; }
QLabel#playBadge { color: #0C0C0E; background: #3DDC84; font-weight: 700; font-size: 10px; padding: 3px 8px; border-radius: 2px; }
QLabel#cameraReadout { color: #8A8A94; font-family: "Cascadia Mono", "Consolas", monospace; font-size: 11px; border-left: 1px solid #33333A; padding-left: 10px; margin-left: 2px; }
QWidget#viewportBar QLabel#cardHint { padding-right: 10px; }
QLabel#cardTitle { color: #F2F2F4; font-weight: 600; font-size: 12px; }
QLabel#cardHint { color: #8A8A94; font-size: 11px; }
QLabel#sectionTitle { color: #8A8A94; font-weight: 700; font-size: 10px; letter-spacing: 1px; padding-top: 4px; }
QLabel#entityMeta { color: #8A8A94; font-size: 11px; }
QLabel#entityTitle { color: #F2F2F4; font-weight: 700; font-size: 15px; }
QLabel#warningText { color: #F0B54A; }
QLabel#feedbackOk { color: #64E08A; }
QLabel#feedbackBad { color: #FF6B72; }
QLabel#placeholderTitle { color: #B9B9C2; font-weight: 600; font-size: 13px; }

QMenuBar { background: #0C0C0E; color: #B9B9C2; border-bottom: 1px solid #33333A; padding: 1px 4px; }
QMenuBar::item { background: transparent; padding: 5px 10px; border-radius: 2px; }
QMenuBar::item:selected { background: #1E1E22; color: #F2F2F4; }
QMenu { background: #141416; color: #F2F2F4; border: 1px solid #33333A; padding: 4px; }
QMenu::item { padding: 5px 28px 5px 12px; border-radius: 2px; }
QMenu::item:selected { background: #2E2E34; }
QMenu::item:disabled { color: #8A8A94; }
QMenu::separator { height: 1px; background: #33333A; margin: 4px 6px; }
QMenu::indicator { width: 14px; height: 14px; }

QToolBar { background: #0C0C0E; border: none; border-bottom: 1px solid #33333A; padding: 5px 8px; spacing: 3px; }
QToolBar::separator { background: #33333A; width: 1px; margin: 4px 8px; }
QToolBar QToolButton { background: transparent; color: #B9B9C2; border: 1px solid transparent; border-radius: 2px; padding: 5px 9px; font-weight: 500; }
QToolBar QToolButton:hover { background: #1E1E22; color: #F2F2F4; }
QToolBar QToolButton:pressed { background: #26262B; }
QToolBar QToolButton:checked { background: #2C1619; color: #F2F2F4; border: 1px solid #E63946; }
QToolBar QToolButton:disabled { color: #5C5C66; }
QToolBar QToolButton#playButton { background: #E63946; color: #FFFFFF; border: 1px solid #E63946; font-weight: 700; padding: 5px 16px; }
QToolBar QToolButton#playButton:hover { background: #C1121F; border-color: #C1121F; }
QToolBar QToolButton#playButton:pressed { background: #9E0D18; }
QLabel#toolbarAccount { color: #8A8A94; padding: 0 8px; }

QDockWidget { color: #B9B9C2; font-weight: 600; font-size: 11px; titlebar-close-icon: none; titlebar-normal-icon: none; }
QDockWidget::title { background: #0C0C0E; color: #B9B9C2; text-align: left; padding: 7px 10px; border-bottom: 1px solid #33333A; }
QDockWidget::close-button, QDockWidget::float-button { background: transparent; border: none; icon-size: 12px; }
QMainWindow::separator { background: #0C0C0E; width: 4px; height: 4px; }
QMainWindow::separator:hover { background: #E63946; }
QMainWindow::tabifiedDockWidgets QTabBar { background: #0C0C0E; }

QTabBar { background: #0C0C0E; }
QTabBar::tab { background: #0C0C0E; color: #8A8A94; padding: 6px 16px; border: 1px solid #33333A; border-bottom: none; border-top-left-radius: 2px; border-top-right-radius: 2px; margin-right: 2px; font-weight: 600; font-size: 11px; }
QTabBar::tab:hover { color: #F2F2F4; }
QTabBar::tab:selected { background: #141416; color: #F2F2F4; border-top: 2px solid #E63946; padding-top: 5px; }
QTabWidget::pane { border: none; border-top: 1px solid #33333A; background: #141416; }

QLineEdit, QPlainTextEdit, QTextEdit, QSpinBox, QDoubleSpinBox, QComboBox {
    background: #0C0C0E; color: #F2F2F4; border: 1px solid #33333A; border-radius: 2px;
    padding: 4px 6px; selection-background-color: #C1121F; selection-color: #F2F2F4;
}
QLineEdit:focus, QPlainTextEdit:focus, QTextEdit:focus, QSpinBox:focus, QDoubleSpinBox:focus, QComboBox:focus { border: 1px solid #E63946; }
QLineEdit:disabled, QPlainTextEdit:disabled, QTextEdit:disabled, QSpinBox:disabled, QDoubleSpinBox:disabled, QComboBox:disabled { color: #8A8A94; background: #141416; }
QComboBox::drop-down { border: none; width: 20px; }
QComboBox QAbstractItemView { background: #141416; color: #F2F2F4; border: 1px solid #33333A; selection-background-color: #2E2E34; selection-color: #F2F2F4; outline: none; }
QSpinBox::up-button, QSpinBox::down-button, QDoubleSpinBox::up-button, QDoubleSpinBox::down-button { background: #1E1E22; border: none; width: 16px; }
QSpinBox::up-button:hover, QSpinBox::down-button:hover, QDoubleSpinBox::up-button:hover, QDoubleSpinBox::down-button:hover { background: #2E2E34; }

QPushButton { background: #26262B; color: #F2F2F4; border: 1px solid #33333A; border-radius: 2px; padding: 5px 12px; font-weight: 500; }
QPushButton:hover { background: #2E2E34; }
QPushButton:pressed { background: #33333A; }
QPushButton:disabled { color: #5C5C66; background: #1E1E22; }
QPushButton#accentButton { background: #E63946; border: 1px solid #E63946; color: #FFFFFF; font-weight: 700; }
QPushButton#accentButton:hover { background: #C1121F; border-color: #C1121F; }
QPushButton#accentButton:pressed { background: #9E0D18; }
QPushButton#panelButton { background: #1E1E22; padding: 4px 9px; }
QPushButton#panelButton:hover { background: #2E2E34; }
QPushButton#panelButton:checked { background: #2C1619; border-color: #E63946; color: #F2F2F4; }

QCheckBox { color: #B9B9C2; spacing: 6px; }
QCheckBox::indicator { width: 14px; height: 14px; background: #0C0C0E; border: 1px solid #3A3A42; border-radius: 2px; }
QCheckBox::indicator:hover { border-color: #5C5C66; }
QCheckBox::indicator:checked { background: #E63946; border-color: #E63946; }
QCheckBox::indicator:disabled { background: #141416; border-color: #2A2A30; }

QTreeWidget, QListWidget { background: #141416; color: #B9B9C2; border: none; alternate-background-color: #17171A; }
QTreeWidget::item, QListWidget::item { padding: 4px 4px; border-radius: 2px; }
QTreeWidget::item:hover, QListWidget::item:hover { background: #1E1E22; color: #F2F2F4; }
QTreeWidget::item:selected, QListWidget::item:selected { background: #2E1A1D; color: #F2F2F4; }
QTreeWidget::item:selected:active, QListWidget::item:selected:active { background: #3A1C20; }
QTreeWidget::item:selected:!active, QListWidget::item:selected:!active { background: #2E1A1D; }
QListWidget::item:disabled { color: #5C5C66; }

QFrame#card { background: #1E1E22; border: 1px solid #33333A; border-radius: 2px; }
QFrame#divider { background: #33333A; border: none; max-height: 1px; min-height: 1px; }
QScrollArea { border: none; background: #141416; }

QScrollBar:vertical { background: transparent; width: 10px; margin: 0; }
QScrollBar::handle:vertical { background: #2E2E34; min-height: 28px; border-radius: 2px; margin: 2px; }
QScrollBar::handle:vertical:hover { background: #3E3E46; }
QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }
QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical { background: transparent; }
QScrollBar:horizontal { background: transparent; height: 10px; margin: 0; }
QScrollBar::handle:horizontal { background: #2E2E34; min-width: 28px; border-radius: 2px; margin: 2px; }
QScrollBar::handle:horizontal:hover { background: #3E3E46; }
QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal { width: 0; }
QScrollBar::add-page:horizontal, QScrollBar::sub-page:horizontal { background: transparent; }

QStatusBar { background: #0C0C0E; border-top: 1px solid #33333A; color: #8A8A94; min-height: 24px; }
QStatusBar::item { border: none; }
QStatusBar QLabel { color: #8A8A94; font-size: 11px; padding: 0 10px; border-left: 1px solid #26262B; }
QStatusBar QLabel#statusPlay { font-weight: 700; letter-spacing: 1px; color: #8A8A94; }
QStatusBar QLabel#statusPlay[playing="true"] { color: #3DDC84; }
QStatusBar QLabel#statusProject { color: #F2F2F4; font-weight: 600; border-left: none; padding-left: 8px; }

QToolTip { background: #1E1E22; color: #F2F2F4; border: 1px solid #33333A; padding: 4px 6px; }
QMessageBox, QInputDialog { background: #141416; }
)QSS";
}

inline void apply(QApplication* app) {
    if (!app) return;
    apply_palette(app);
    app->setStyleSheet(QString::fromLatin1(stylesheet()));
    QFont uiFont(QStringLiteral("Segoe UI"), 9);
    app->setFont(uiFont);
}

// Primary dialog buttons are created by QDialogButtonBox (which polishes them
// before we can rename them), so re-polish after tagging them for the accent style.
inline void apply_accent_button(QPushButton* button) {
    if (!button) return;
    button->setObjectName(QStringLiteral("accentButton"));
    if (QStyle* st = button->style()) {
        st->unpolish(button);
        st->polish(button);
    }
    button->update();
}

} // namespace crumblt::qt_theme
