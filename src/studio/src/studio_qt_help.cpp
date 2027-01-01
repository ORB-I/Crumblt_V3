#include "studio_qt_help.hpp"

#include <QApplication>
#include <QClipboard>
#include <QHash>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTextBrowser>
#include <QTextDocumentFragment>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>

namespace {

QString pageStyle() {
    return QStringLiteral(
        "<style>"
        "body { color: #E6E6EA; font-size: 13px; line-height: 1.45; }"
        "h2 { color: #FFFFFF; font-size: 18px; margin: 0 0 6px 0; }"
        "h3 { color: #8FB7FF; font-size: 13px; margin: 14px 0 4px 0; }"
        "p { margin: 4px 0 8px 0; }"
        "ol, ul { margin: 4px 0 8px 18px; }"
        "li { margin: 3px 0; }"
        "pre { background: #17171D; color: #F2F2F4; border: 1px solid #2B2B35; padding: 8px; "
        "font-family: Consolas, 'Courier New', monospace; font-size: 12px; white-space: pre-wrap; }"
        "code { color: #F0B54A; font-family: Consolas, 'Courier New', monospace; }"
        "a { color: #8FB7FF; text-decoration: none; }"
        ".note { color: #A9A9B3; }"
        ".warn { color: #F0B54A; }"
        "</style>");
}

QString link(const QString& topic, const QString& label) {
    return QStringLiteral("<a href=\"topic:%1\">%2</a>").arg(topic, label);
}

QString action(const QString& name, const QString& label) {
    return QStringLiteral("<a href=\"action:%1\">%2</a>").arg(name, label);
}

QString page(const QString& title, const QString& body) {
    return pageStyle() + QStringLiteral("<h2>%1</h2>").arg(title) + body;
}

} // namespace

StudioHelpWindow::StudioHelpWindow(QWidget* parent, std::function<void(const QString&)> onAction_)
    : QDialog(parent), onAction(std::move(onAction_)) {
    setWindowTitle(QStringLiteral("Crumblt Studio Help"));
    setObjectName(QStringLiteral("studioHelpWindow"));
    setModal(false);
    setWindowModality(Qt::NonModal);
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    resize(920, 640);
    setMinimumSize(640, 420);
    buildTopics();
    buildUi();
    showTopic(QStringLiteral("getting-started"));
}

void StudioHelpWindow::buildUi() {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(10, 10, 10, 10);
    root->setSpacing(8);

    auto* top = new QHBoxLayout();
    top->setSpacing(6);
    search_ = new QLineEdit(this);
    search_->setObjectName(QStringLiteral("helpSearch"));
    search_->setPlaceholderText(QStringLiteral("Search help topics..."));
    search_->setClearButtonEnabled(true);
    top->addWidget(search_, 1);
    copy_button_ = new QPushButton(QStringLiteral("Copy page"), this);
    copy_button_->setObjectName(QStringLiteral("helpCopyPage"));
    copy_button_->setToolTip(QStringLiteral("Copy this page, including its code snippets, to the clipboard"));
    top->addWidget(copy_button_);
    close_button_ = new QPushButton(QStringLiteral("Close"), this);
    top->addWidget(close_button_);
    root->addLayout(top);

    auto* split = new QSplitter(Qt::Horizontal, this);
    split->setChildrenCollapsible(false);
    topic_list_ = new QListWidget(split);
    topic_list_->setObjectName(QStringLiteral("helpTopicList"));
    topic_list_->setMinimumWidth(190);
    topic_list_->setMaximumWidth(260);
    topic_list_->setAlternatingRowColors(true);
    for (const Topic& t : topics_) {
        auto* item = new QListWidgetItem(t.title, topic_list_);
        item->setData(Qt::UserRole, t.id);
        item->setToolTip(t.keywords);
    }
    split->addWidget(topic_list_);

    auto* right = new QWidget(split);
    auto* right_lay = new QVBoxLayout(right);
    right_lay->setContentsMargins(8, 0, 0, 0);
    right_lay->setSpacing(4);
    title_label_ = new QLabel(right);
    title_label_->setObjectName(QStringLiteral("helpTopicTitle"));
    title_label_->setStyleSheet(QStringLiteral("font-size: 17px; font-weight: 700; color: #F2F2F4;"));
    right_lay->addWidget(title_label_);
    content_ = new QTextBrowser(right);
    content_->setObjectName(QStringLiteral("helpContent"));
    content_->setOpenLinks(false);
    content_->setOpenExternalLinks(false);
    content_->setFrameShape(QFrame::NoFrame);
    content_->setStyleSheet(QStringLiteral("QTextBrowser { background: #111116; border: 1px solid #2B2B35; padding: 8px; }"));
    right_lay->addWidget(content_, 1);
    split->addWidget(right);
    split->setStretchFactor(0, 0);
    split->setStretchFactor(1, 1);
    split->setSizes({210, 680});
    root->addWidget(split, 1);

    connect(search_, &QLineEdit::textChanged, this, [this](const QString& text) { filterTopics(text); });
    connect(topic_list_, &QListWidget::currentItemChanged, this, [this](QListWidgetItem* current, QListWidgetItem*) {
        if (!current) return;
        showTopic(current->data(Qt::UserRole).toString());
    });
    connect(content_, &QTextBrowser::anchorClicked, this, [this](const QUrl& url) {
        const QString href = url.toString();
        if (href.startsWith(QStringLiteral("topic:"))) {
            showTopic(href.mid(6));
        } else if (href.startsWith(QStringLiteral("action:")) && onAction) {
            onAction(href.mid(7));
        }
    });
    connect(copy_button_, &QPushButton::clicked, this, [this]() {
        if (QClipboard* cb = QGuiApplication::clipboard()) cb->setText(content_->toPlainText());
    });
    connect(close_button_, &QPushButton::clicked, this, &QDialog::close);
}

void StudioHelpWindow::focusSearch() {
    if (!search_) return;
    search_->setFocus();
    search_->selectAll();
}

void StudioHelpWindow::filterTopics(const QString& query) {
    const QString needle = query.trimmed().toLower();
    for (int i = 0; i < topic_list_->count(); ++i) {
        QListWidgetItem* item = topic_list_->item(i);
        const QString id = item->data(Qt::UserRole).toString();
        const Topic* found = nullptr;
        for (const Topic& t : topics_) if (t.id == id) { found = &t; break; }
        bool match = needle.isEmpty();
        if (!match && found) {
            const QString body_text = QTextDocumentFragment::fromHtml(found->html).toPlainText();
            match = found->title.toLower().contains(needle) ||
                    found->keywords.toLower().contains(needle) ||
                    body_text.toLower().contains(needle);
        }
        item->setHidden(!match);
    }
}

void StudioHelpWindow::selectTopicRow(const QString& topicId) {
    for (int i = 0; i < topic_list_->count(); ++i) {
        QListWidgetItem* item = topic_list_->item(i);
        if (item->data(Qt::UserRole).toString() == topicId) {
            if (topic_list_->currentItem() != item) {
                const QSignalBlocker block(topic_list_);
                topic_list_->setCurrentItem(item);
            }
            topic_list_->scrollToItem(item);
            return;
        }
    }
}

void StudioHelpWindow::showTopic(const QString& topicId) {
    static const QHash<QString, QString> aliases = {
        {QStringLiteral("scripting"), QStringLiteral("scripting-basics")},
        {QStringLiteral("gui-first"), QStringLiteral("building-first-gui")},
        {QStringLiteral("gui-hierarchy"), QStringLiteral("gui-hierarchy-layout")},
        {QStringLiteral("plugins"), QStringLiteral("creating-plugin")},
        {QStringLiteral("exporting"), QStringLiteral("exporting-plugin")},
        {QStringLiteral("installing"), QStringLiteral("installing-plugins")},
        {QStringLiteral("errors"), QStringLiteral("troubleshooting")},
    };
    QString id = topicId.trimmed().toLower();
    if (aliases.contains(id)) id = aliases.value(id);
    const Topic* chosen = nullptr;
    for (const Topic& t : topics_) if (t.id == id) { chosen = &t; break; }
    if (!chosen) {
        for (const Topic& t : topics_) if (t.id == QStringLiteral("getting-started")) { chosen = &t; break; }
    }
    if (!chosen) return;
    current_id_ = chosen->id;
    if (title_label_) title_label_->setText(chosen->title);
    if (content_) {
        content_->setHtml(chosen->html);
        content_->verticalScrollBar()->setValue(0);
    }
    selectTopicRow(chosen->id);
}

void StudioHelpWindow::buildTopics() {
    auto add = [this](const QString& id, const QString& title, const QString& keywords, const QString& body) {
        topics_.push_back(Topic{id, title, keywords, page(title, body)});
    };

    add(QStringLiteral("getting-started"), QStringLiteral("Getting started"),
        QStringLiteral("start first open project play save controls overview"),
        QStringLiteral(
            "<p>Use the help links below to jump to a panel. Nothing in this window blocks the editor, "
            "so you can keep it open beside your work.</p>"
            "<h3>Make something in five steps</h3>"
            "<ol>"
            "<li><b>Scene:</b> use the Add buttons above the Hierarchy to place a Part, or click an object in the viewport.</li>"
            "<li><b>Script:</b> %1. Press <b>New Script</b>, keep <b>Luau</b>, then press <b>Run / Reload</b>.</li>"
            "<li><b>GUI:</b> %2. Pick a preset and press <b>Create</b>.</li>"
            "<li><b>Plugin:</b> %3. Enter a name, then press <b>Create Plugin</b>.</li>"
            "<li><b>Test:</b> press <b>F5</b> (or the Play toolbar button) to enter Play Mode, and <b>F5</b> again to stop.</li>"
            "</ol>"
            "<h3>Where things live</h3>"
            "<ul>"
            "<li><b>Hierarchy:</b> objects and services in the scene.</li>"
            "<li><b>Inspector:</b> properties of the selected object.</li>"
            "<li><b>GUI Editor:</b> screens, layout, and live preview.</li>"
            "<li><b>Plugins:</b> editor tools that stay with Studio, not with your room.</li>"
            "<li><b>Developer Console:</b> press <b>F12</b> or the backtick key for logs and commands.</li>"
            "</ul>"
            "<p class=\"note\">Press <b>F1</b> at any time to reopen this window. See also %4 and %5.</p>")
            .arg(action(QStringLiteral("open-scripting-ide"), QStringLiteral("Open the Scripting IDE")),
                 action(QStringLiteral("create-gui"), QStringLiteral("Open the Create GUI wizard")),
                 action(QStringLiteral("create-plugin"), QStringLiteral("Open the Create Plugin dialog")),
                 link(QStringLiteral("keyboard-shortcuts"), QStringLiteral("Keyboard shortcuts")),
                 link(QStringLiteral("troubleshooting"), QStringLiteral("Troubleshooting"))));

    add(QStringLiteral("scripting-basics"), QStringLiteral("Scripting basics (Luau/WASM)"),
        QStringLiteral("script editor luau wasm wasmtime new script run reload stop validate save module on_tick on_user_enter syntax error"),
        QStringLiteral(
            "<h3>Create and run a script</h3>"
            "<ol>"
            "<li>%1. With no scripts yet, the editor shows <b>New Script</b> and <b>Open Help</b>.</li>"
            "<li>Press <b>New Script</b>. <b>Luau (recommended)</b> is selected by default; choose <b>WASM (WAT text)</b> only if you need WebAssembly text format.</li>"
            "<li>Choose where it runs: <b>Server</b>, <b>Client</b>, or <b>Shared</b>. Tick <b>Attach to selected entity</b> to make it a child of the object selected in the Hierarchy.</li>"
            "<li>Edit the short starter template. It has two callbacks and a short comment on each.</li>"
            "<li>Press <b>Run / Reload</b>. Studio saves the file, checks it, and starts Play Mode. Press <b>Stop</b> to return to editing.</li>"
            "</ol>"
            "<h3>Minimal Luau template</h3>"
            "<pre>-- Server script\n"
            "function on_user_enter(user_id)\n"
            "  print('player joined:', user_id)\n"
            "end\n\n"
            "function on_tick(dt)\n"
            "  -- runs every frame while Play Mode is on\n"
            "end</pre>"
            "<p><b>on_user_enter(user_id)</b> runs when a player joins. <b>on_tick(dt)</b> runs every frame. "
            "<b>dt</b> is the time since the previous frame.</p>"
            "<h3>Editor buttons</h3>"
            "<ul>"
            "<li><b>Save to Module</b> writes the editor text to the script's file under <code>scripts/</code>.</li>"
            "<li><b>Validate</b> saves and checks for syntax errors and disallowed capabilities without starting Play Mode.</li>"
            "<li><b>Reload from Module</b> discards unsaved editor text and reads the file back.</li>"
            "<li><b>Run / Reload</b> saves, validates, and runs in Play Mode; while playing it reloads scripts.</li>"
            "<li><b>Stop</b> ends Play Mode and restores the edit scene.</li>"
            "</ul>"
            "<p>If something fails, the error panel shows the line number. Press <b>What does this mean?</b> "
            "to come back to this page or %2.</p>"
            "<p class=\"note\">Line numbers, syntax colors, auto-indent, and matching bracket highlights are built into the editor. "
            "There are no tutorial popups over your code.</p>")
            .arg(action(QStringLiteral("open-scripting-ide"), QStringLiteral("Open the Scripting IDE")),
                 link(QStringLiteral("capabilities-limits"), QStringLiteral("Capabilities & limits"))));

    add(QStringLiteral("capabilities-limits"), QStringLiteral("Capabilities & limits"),
        QStringLiteral("capability permissions denied err_capability allow list manifest spawn_prop set_transform limits fuel memory sandbox"),
        QStringLiteral(
            "<p>Scripts can only use features that the project allows. This keeps a script from doing unexpected things. "
            "If a script asks for a feature that is not allowed, Studio blocks it before Play Mode starts.</p>"
            "<h3>What a block looks like</h3>"
            "<p>The editor shows a banner such as <i>This script uses 'spawn_prop', which is not allowed in this project.</i> "
            "The list of allowed features lives in <code>scripts/script_manifest.json</code>.</p>"
            "<h3>Common script features</h3>"
            "<ul>"
            "<li><code>spawn_prop</code> creates props. It is normal for object-spawning scripts.</li>"
            "<li><code>set_transform</code> moves, rotates, or scales objects.</li>"
            "<li><code>read_transform</code> reads positions and rotations.</li>"
            "<li><code>hierarchy_read</code> and <code>hierarchy_write</code> inspect or change the object tree.</li>"
            "<li><code>call_scripts</code> lets one script call another.</li>"
            "<li><code>gui_read</code>, <code>gui_write</code>, and GUI features are for on-screen interfaces.</li>"
            "</ul>"
            "<h3>Limits</h3>"
            "<p>Every script has a time and memory budget per run so one script cannot freeze Studio. "
            "If a script hits a limit it stops and reports the reason in the Developer Console and the editor error panel.</p>"
            "<p class=\"note\">Capability names are hidden from beginner messages unless <b>View &gt; Show developer details</b> is turned on. "
            "See also %1 and %2.</p>")
            .arg(link(QStringLiteral("scripting-basics"), QStringLiteral("Scripting basics")),
                 link(QStringLiteral("troubleshooting"), QStringLiteral("Troubleshooting"))));

    add(QStringLiteral("building-first-gui"), QStringLiteral("Building your first GUI"),
        QStringLiteral("gui screen create wizard preset button label panel hud preview play mode parent"),
        QStringLiteral(
            "<h3>Create a GUI with the wizard</h3>"
            "<ol>"
            "<li>%1, or press <b>Create GUI...</b> at the top of the GUI Editor.</li>"
            "<li><b>Step 1 - Preset:</b> choose <b>Button</b>, <b>Label</b>, <b>Panel</b>, or <b>HUD layout</b>.</li>"
            "<li><b>Step 2 - Screen:</b> keep the suggested screen name or type your own. The wizard creates a working ScreenGui under StarterGui.</li>"
            "<li><b>Step 3 - Review:</b> check the summary and press <b>Create GUI</b>.</li>"
            "</ol>"
            "<p>The new screen is selected in the tree. Drag the divider to give the live preview more room; it redraws as you edit.</p>"
            "<h3>Preview and test</h3>"
            "<ul>"
            "<li>The <b>Player preview</b> in the GUI Editor shows the layout at the chosen device size.</li>"
            "<li>Press <b>Test in Play Mode</b> to start Play Mode and see the GUI in the real client view.</li>"
            "<li>Press <b>Stop</b> (or <b>F5</b>) to come back and keep editing.</li>"
            "</ul>"
            "<h3>Common fixes</h3>"
            "<p>If an image cannot be found, or an element is nested in the wrong place, a card appears under the preview. "
            "Press <b>Fix</b> to repair it or <b>Open Help</b> to read %2.</p>"
            "<p class=\"note\">The small <b>?</b> button in the GUI Editor opens this page directly.</p>")
            .arg(action(QStringLiteral("create-gui"), QStringLiteral("Open the Create GUI wizard")),
                 link(QStringLiteral("gui-hierarchy-layout"), QStringLiteral("GUI hierarchy & layout"))));

    add(QStringLiteral("gui-hierarchy-layout"), QStringLiteral("GUI hierarchy & layout"),
        QStringLiteral("parent child nesting size position udim scale offset preview screen frame label button image error missing asset"),
        QStringLiteral(
            "<h3>How nesting works</h3>"
            "<p>A <b>ScreenGui</b> is a screen. Inside it you place elements such as <b>Panel</b> (Frame), <b>Label</b> (TextLabel), "
            "<b>Button</b> (TextButton), and <b>Image</b> (ImageLabel). An element inside another element moves with its parent.</p>"
            "<h3>Add and select</h3>"
            "<ol>"
            "<li>Select the object that should contain the new element in the GUI tree.</li>"
            "<li>Look at <b>Select parent</b> above the tree. It shows exactly where <b>Add</b> will place the new element.</li>"
            "<li>Pick a class in <b>Insert</b> and press <b>Add</b>. New elements are named automatically, for example <b>Button1</b> or <b>Panel1</b>.</li>"
            "<li>Drag items in the tree to change their parent. The tree rejects moves into the item's own children.</li>"
            "</ol>"
            "<h3>Size and position</h3>"
            "<p>Open <b>Properties</b> for the selected item. <b>Size</b> and <b>Position</b> use two numbers for each axis:</p>"
            "<ul>"
            "<li><b>s</b> (scale): a fraction of the parent. <code>0.5</code> is half of the parent.</li>"
            "<li><b>o</b> (offset): a fixed number of pixels.</li>"
            "</ul>"
            "<pre>-- Example: a button that is half the screen wide and 60 px tall\n"
            "Size     = {0.5, 0}  by  {0, 60}\n"
            "Position = {0.25, 0} by  {0.8, 0}</pre>"
            "<p>Scale first, offset second. The preview updates immediately when a value changes.</p>"
            "<h3>Error cards</h3>"
            "<ul>"
            "<li><b>Missing image:</b> choose a local image under Properties &gt; Image, or press <b>Fix</b> to clear it.</li>"
            "<li><b>Invalid parent:</b> an element is nested inside a class that cannot hold it. Drag it onto a ScreenGui, Frame, or another container, or press <b>Fix</b> to select the item.</li>"
            "</ul>"
            "<p>See also %1 and %2.</p>")
            .arg(link(QStringLiteral("building-first-gui"), QStringLiteral("Building your first GUI")),
                 link(QStringLiteral("troubleshooting"), QStringLiteral("Troubleshooting"))));

    add(QStringLiteral("creating-plugin"), QStringLiteral("Creating a plugin"),
        QStringLiteral("plugin create scaffold manifest plugin.json entry main.luau capabilities studio_ui fields id version studio_api"),
        QStringLiteral(
            "<h3>Create a plugin</h3>"
            "<ol>"
            "<li>Open the <b>Plugins</b> menu and choose <b>Create Plugin...</b>, or press the button with the same name in the Plugins panel.</li>"
            "<li>Enter a display name. Studio turns it into a lowercase id such as <code>my-first-plugin</code> and fills in version <code>1.0.0</code>.</li>"
            "<li>Choose which capabilities the plugin needs. The dialog explains each one in plain language.</li>"
            "<li>Choose a folder. Studio creates a plugin folder there with <code>plugin.json</code>, an entry script <code>main.luau</code>, and a short working example.</li>"
            "<li>Open the folder in any text editor, change the example, then return to Studio to validate and export it.</li>"
            "</ol>"
            "<h3>Manifest fields (plugin.json)</h3>"
            "<ul>"
            "<li><b>id</b>: lowercase name used by Studio, for example <code>my-first-plugin</code>.</li>"
            "<li><b>name</b>: the name people see.</li>"
            "<li><b>version</b>: three numbers such as <code>1.0.0</code>.</li>"
            "<li><b>studio_api</b>: must be <code>\"1\"</code> for this version of Studio.</li>"
            "<li><b>entry</b>: the script Studio runs first, normally <code>main.luau</code>.</li>"
            "<li><b>capabilities</b>: the list of things the plugin is allowed to do. It may be empty.</li>"
            "<li><b>description</b>, <b>author</b>, <b>icon</b>: optional details for the Plugins list.</li>"
            "</ul>"
            "<pre>{\n"
            "  \"id\": \"my-first-plugin\",\n"
            "  \"name\": \"My First Plugin\",\n"
            "  \"version\": \"1.0.0\",\n"
            "  \"studio_api\": \"1\",\n"
            "  \"entry\": \"main.luau\",\n"
            "  \"capabilities\": [\"studio_ui\"]\n"
            "}</pre>"
            "<h3>Capabilities in plain language</h3>"
            "<ul>"
            "<li><b>studio_ui</b>: adds panels, toolbar buttons, menus, and notifications.</li>"
            "<li><b>studio_scene_read</b>: reads objects and properties in the scene.</li>"
            "<li><b>studio_scene_write</b>: moves, changes, or deletes objects in the scene.</li>"
            "<li><b>studio_files_read</b> / <b>studio_files_write</b>: reads or writes files you pick.</li>"
            "<li><b>studio_network</b>: makes web requests.</li>"
            "<li><b>studio_clipboard</b>: reads and changes the clipboard.</li>"
            "</ul>"
            "<p class=\"note\">A plugin only needs the capabilities it actually uses. Start with <b>studio_ui</b> for a panel plugin. "
            "See also %1 and %2.</p>")
            .arg(link(QStringLiteral("exporting-plugin"), QStringLiteral("Exporting a plugin")),
                 link(QStringLiteral("installing-plugins"), QStringLiteral("Installing plugins"))));

    add(QStringLiteral("exporting-plugin"), QStringLiteral("Exporting a plugin"),
        QStringLiteral("export validate checklist package zip crumblt-plugin manifest required files capability version success"),
        QStringLiteral(
            "<h3>Validate, then export</h3>"
            "<ol>"
            "<li>Select the plugin you created in the Plugins panel, or keep its folder open.</li>"
            "<li>Press <b>Validate</b> (or <b>Validate Plugin</b> in the Plugins menu). Studio checks four things and shows the checklist in the panel.</li>"
            "<li>Fix any failed item. Press its <b>Show me</b> link to open the matching help page.</li>"
            "<li>Press <b>Export Plugin</b> (or <b>Export Plugin...</b> in the Plugins menu). One click writes a <code>.crumblt-plugin</code> zip next to the plugin folder.</li>"
            "</ol>"
            "<h3>The checklist</h3>"
            "<ul>"
            "<li><b>Manifest valid:</b> <code>plugin.json</code> exists, is valid JSON, and uses known fields with valid values.</li>"
            "<li><b>Required files present:</b> the entry script named in the manifest is inside the plugin folder, and no forbidden files are included.</li>"
            "<li><b>Capability declarations:</b> every capability is a known name, and the dialog explains what it allows.</li>"
            "<li><b>Version:</b> the version has three numbers, for example <code>1.0.0</code>.</li>"
            "</ul>"
            "<h3>After export</h3>"
            "<p>A success screen shows the zip path. Press <b>Where do I install this?</b> to open %1.</p>"
            "<p class=\"warn\">Packages are limited to 2 MiB and 500 files. Executables, hidden files, symbolic links, and paths outside the plugin folder are rejected.</p>"
            "<p class=\"note\">See %2 for the manifest fields.</p>")
            .arg(link(QStringLiteral("installing-plugins"), QStringLiteral("Installing plugins")),
                 link(QStringLiteral("creating-plugin"), QStringLiteral("Creating a plugin"))));

    add(QStringLiteral("installing-plugins"), QStringLiteral("Installing plugins"),
        QStringLiteral("install plugin crumblt-plugin drag drop consent permissions enable disable remove user project scope"),
        QStringLiteral(
            "<h3>Install a plugin package</h3>"
            "<ol>"
            "<li>Open the <b>Plugins</b> panel and press <b>Install...</b>, or drag a <code>.crumblt-plugin</code> file onto the Studio window.</li>"
            "<li>Choose <b>User</b> to make it available in every project, or <b>This Project</b> to keep it with the current project.</li>"
            "<li>Select the plugin in the Plugins list and press <b>Enable</b>.</li>"
            "<li>Read the permission card. It describes what the plugin wants to do in plain language. Press <b>Yes</b> only if you trust it.</li>"
            "</ol>"
            "<h3>Managing plugins</h3>"
            "<ul>"
            "<li><b>Disable</b> stops the plugin without removing it.</li>"
            "<li><b>Reload</b> reruns the plugin, useful while developing.</li>"
            "<li><b>Remove</b> uninstalls the plugin. Room and project files are not changed.</li>"
            "<li><b>Open Plugins Folder</b> in the Plugins menu shows where the package was installed.</li>"
            "</ul>"
            "<p class=\"warn\">A plugin can only use the capabilities it asks for. If it asks to change your scene, read or write files, use the network, or use the clipboard, the request is described before you allow it.</p>"
            "<p class=\"note\">Plugins are editor tools only. They never ship inside your room or project. "
            "See also %1 and %2.</p>")
            .arg(link(QStringLiteral("creating-plugin"), QStringLiteral("Creating a plugin")),
                 link(QStringLiteral("exporting-plugin"), QStringLiteral("Exporting a plugin"))));

    add(QStringLiteral("troubleshooting"), QStringLiteral("Troubleshooting & errors"),
        QStringLiteral("error fix problem failed line number syntax capability missing image parent invalid manifest developer details logs console"),
        QStringLiteral(
            "<h3>Script errors</h3>"
            "<ul>"
            "<li><b>Line N message:</b> open the script and go to that line. The error panel shows the line number; press <b>What does this mean?</b> for the matching help page.</li>"
            "<li><b>Blocked capability:</b> the script uses a feature this project does not allow. See %1.</li>"
            "<li><b>File not found:</b> press <b>Save to Module</b> to write the script file, then press <b>Run / Reload</b> again.</li>"
            "</ul>"
            "<h3>GUI errors</h3>"
            "<ul>"
            "<li><b>Missing image:</b> press <b>Fix</b> on the error card to clear it, or pick a local image under Properties &gt; Image.</li>"
            "<li><b>Invalid parent:</b> press <b>Fix</b> to select the element, then drag it onto a valid container.</li>"
            "</ul>"
            "<h3>Plugin errors</h3>"
            "<ul>"
            "<li><b>Manifest invalid:</b> check <code>plugin.json</code> against %2.</li>"
            "<li><b>Required file missing:</b> make sure the file named by <code>entry</code> is inside the plugin folder.</li>"
            "<li><b>Capability denied:</b> add the capability the plugin needs, export it again, and re-enable it.</li>"
            "</ul>"
            "<h3>More detail</h3>"
            "<p>Turn on <b>View &gt; Show developer details</b> to add code-like details to error messages. "
            "The Developer Console (<b>F12</b>) keeps the full log.</p>"
            "<p class=\"note\">For a guided fix, open %3 or %4.</p>")
            .arg(link(QStringLiteral("capabilities-limits"), QStringLiteral("Capabilities & limits")),
                 link(QStringLiteral("creating-plugin"), QStringLiteral("Creating a plugin")),
                 link(QStringLiteral("scripting-basics"), QStringLiteral("Scripting basics")),
                 link(QStringLiteral("gui-hierarchy-layout"), QStringLiteral("GUI hierarchy & layout"))));

    add(QStringLiteral("keyboard-shortcuts"), QStringLiteral("Keyboard shortcuts"),
        QStringLiteral("keys shortcuts f1 f5 f12 backtick ctrl s n o delete duplicate focus"),
        QStringLiteral(
            "<h3>Help and testing</h3>"
            "<ul>"
            "<li><b>F1</b> - open this Help window.</li>"
            "<li><b>F5</b> - start or stop Play Mode.</li>"
            "<li><b>F12</b> or <b>backtick</b> - show or hide the Developer Console.</li>"
            "<li><b>F</b> - focus the viewport on the selected object.</li>"
            "</ul>"
            "<h3>Editing</h3>"
            "<ul>"
            "<li><b>1 / 2 / 3</b> - move, rotate, or scale gizmo.</li>"
            "<li>Move uses two-way arrows; Scale uses spheres on both faces of the matching axis and resizes only toward the side you drag (the opposite face stays put); Rotate uses axis rings.</li>"
            "<li><b>Delete</b> - delete the selected object (not a service).</li>"
            "<li><b>Ctrl+N / Ctrl+O / Ctrl+S / Ctrl+Shift+S</b> - new, open, save, save as.</li>"
            "<li><b>Ctrl+I</b> - import an asset.</li>"
            "<li><b>Ctrl+Q</b> - exit Studio.</li>"
            "</ul>"
            "<h3>In the code editor</h3>"
            "<ul>"
            "<li><b>Enter</b> keeps the indentation of the line above and adds two spaces after lines that open a block.</li>"
            "<li><b>Tab</b> inserts spaces; <b>Shift+Tab</b> or backspace at the start removes indentation.</li>"
            "<li>Move the caret beside a bracket to highlight its matching partner.</li>"
            "<li><b>Ctrl+S</b> saves the project.</li>"
            "</ul>"
            "<p class=\"note\">Buttons and menus can also be reached with the mouse. See %1.</p>")
            .arg(link(QStringLiteral("getting-started"), QStringLiteral("Getting started"))));
}