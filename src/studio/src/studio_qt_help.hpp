#pragma once
// Dedicated non-modal Help window for Crumblt Studio. Topics are plain
// step-by-step pages with copyable code snippets and links that open the
// relevant Studio panel or workflow.
#include <QDialog>
#include <QString>
#include <QStringList>
#include <functional>
#include <vector>

class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QTextBrowser;

class StudioHelpWindow : public QDialog {
public:
    explicit StudioHelpWindow(QWidget* parent = nullptr,
                              std::function<void(const QString&)> onAction = {});

    // Opens a topic by id (also accepts a few friendly aliases). Unknown ids
    // fall back to "getting-started".
    void showTopic(const QString& topicId);
    QString currentTopicId() const { return current_id_; }
    void focusSearch();

    // Links that are not topic: links are forwarded here (for example
    // action:open-scripting-ide).
    std::function<void(const QString&)> onAction;

private:
    struct Topic {
        QString id;
        QString title;
        QString keywords;
        QString html;
    };

    void buildUi();
    void buildTopics();
    void filterTopics(const QString& query);
    void selectTopicRow(const QString& topicId);

    std::vector<Topic> topics_;
    QString current_id_;
    QLineEdit* search_{nullptr};
    QListWidget* topic_list_{nullptr};
    QLabel* title_label_{nullptr};
    QTextBrowser* content_{nullptr};
    QPushButton* copy_button_{nullptr};
    QPushButton* close_button_{nullptr};
};