#pragma once
// Small code editor used by the Scripting IDE: line numbers, syntax
// highlighting (Luau and WAT), auto-indent, tab handling and matching bracket
// highlighting. Built on QPlainTextEdit so it stays a normal Qt widget.
#include <QPlainTextEdit>
#include <QString>

class QSyntaxHighlighter;

class ScriptCodeEditor : public QPlainTextEdit {
    Q_OBJECT
public:
    explicit ScriptCodeEditor(QWidget* parent = nullptr);

    void setLanguage(const QString& language);
    QString language() const { return language_; }

    int lineNumberAreaWidth() const;
    void lineNumberAreaPaintEvent(QPaintEvent* event);

    void setErrorLine(int line);
    void clearErrorLine();
    int errorLine() const { return error_line_; }

protected:
    void resizeEvent(QResizeEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    class LineNumberArea;
    void updateLineNumberAreaWidth();
    void updateLineNumberArea(const QRect& rect, int dy);
    void updateBracketHighlight();

    LineNumberArea* line_area_{nullptr};
    QSyntaxHighlighter* highlighter_{nullptr};
    QString language_{QStringLiteral("luau")};
    int error_line_{0};
};