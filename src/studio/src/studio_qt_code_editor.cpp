#include "studio_qt_code_editor.hpp"

#include <QFont>
#include <QFontDatabase>
#include <QKeyEvent>
#include <QPainter>
#include <QRegularExpression>
#include <QTextBlock>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QSyntaxHighlighter>
#include <QVector>

#include <algorithm>

namespace {

class ScriptCodeHighlighter : public QSyntaxHighlighter {
public:
    ScriptCodeHighlighter(QTextDocument* doc, const QString& language)
        : QSyntaxHighlighter(doc), language_(language) {
        rebuild();
    }

    void setLanguage(const QString& language) {
        language_ = language;
        rebuild();
        rehighlight();
    }

protected:
    void highlightBlock(const QString& text) override {
        for (const auto& rule : rules_) {
            auto it = rule.pattern.globalMatch(text);
            while (it.hasNext()) {
                const auto m = it.next();
                setFormat(static_cast<int>(m.capturedStart()), static_cast<int>(m.capturedLength()),
                          rule.format);
            }
        }
        if (!comment_.pattern.pattern().isEmpty()) {
            int start = 0;
            if (previousBlockState() == 1) start = static_cast<int>(text.size());
            if (previousBlockState() == 1) setCurrentBlockState(1);
            else setCurrentBlockState(0);
            int search_from = 0;
            while (true) {
                const int begin = text.indexOf(comment_start_, search_from);
                if (begin < 0) break;
                const int end = text.indexOf(comment_end_, begin + static_cast<int>(comment_start_.size()));
                int len = 0;
                if (end < 0) {
                    setCurrentBlockState(1);
                    len = static_cast<int>(text.size()) - begin;
                } else {
                    len = end - begin + static_cast<int>(comment_end_.size());
                }
                setFormat(begin, len, comment_.format);
                search_from = begin + len;
                if (end < 0 || search_from >= static_cast<int>(text.size())) break;
            }
            (void)start;
        }
    }

private:
    struct Rule { QRegularExpression pattern; QTextCharFormat format; };

    void rebuild() {
        rules_.clear();
        const bool wat = language_.compare(QStringLiteral("wasm"), Qt::CaseInsensitive) == 0;
        QTextCharFormat keyword;
        keyword.setForeground(QColor(0x8F, 0xB7, 0xFF));
        keyword.setFontWeight(QFont::Bold);
        QTextCharFormat number;
        number.setForeground(QColor(0xF0, 0xB5, 0x4A));
        QTextCharFormat string;
        string.setForeground(QColor(0x9C, 0xD6, 0x8A));
        QTextCharFormat comment;
        comment.setForeground(QColor(0x7A, 0x7A, 0x86));
        comment.setFontItalic(true);

        if (wat) {
            rules_.push_back({QRegularExpression(QStringLiteral("\\b(module|func|param|result|local|global|memory|export|import|table|type|mut|i32|i64|f32|f64|v128)\\b")), keyword});
            rules_.push_back({QRegularExpression(QStringLiteral("\"[^\"]*\"")), string});
            rules_.push_back({QRegularExpression(QStringLiteral("\\b-?\\d+(?:\\.\\d+)?\\b")), number});
            rules_.push_back({QRegularExpression(QStringLiteral(";;[^\n]*")), comment});
            comment_ = Rule{QRegularExpression(), comment};
            comment_start_ = QString();
            comment_end_ = QString();
        } else {
            rules_.push_back({QRegularExpression(QStringLiteral("\\b(local|function|end|if|then|else|elseif|for|while|do|return|true|false|nil|and|or|not|in|repeat|until|break|continue)\\b")), keyword});
            rules_.push_back({QRegularExpression(QStringLiteral("\"[^\"]*\"|'[^']*'")), string});
            rules_.push_back({QRegularExpression(QStringLiteral("\\b\\d+(?:\\.\\d+)?\\b")), number});
            rules_.push_back({QRegularExpression(QStringLiteral("--[^\n]*")), comment});
            comment_ = Rule{QRegularExpression(QStringLiteral("x")), comment};
            comment_start_ = QStringLiteral("--[[");
            comment_end_ = QStringLiteral("]]");
        }
    }

    QString language_;
    QVector<Rule> rules_;
    Rule comment_;
    QString comment_start_;
    QString comment_end_;
};

int bracketDelta(const QChar& c) {
    if (c == QLatin1Char('(') || c == QLatin1Char('[') || c == QLatin1Char('{')) return 1;
    if (c == QLatin1Char(')') || c == QLatin1Char(']') || c == QLatin1Char('}')) return -1;
    return 0;
}

QChar matchingClose(QChar c) {
    if (c == QLatin1Char('(')) return QLatin1Char(')');
    if (c == QLatin1Char('[')) return QLatin1Char(']');
    if (c == QLatin1Char('{')) return QLatin1Char('}');
    return QChar();
}

} // namespace

class ScriptCodeEditor::LineNumberArea : public QWidget {
public:
    explicit LineNumberArea(ScriptCodeEditor* editor) : QWidget(editor), editor_(editor) {}
    QSize sizeHint() const override { return QSize(editor_->lineNumberAreaWidth(), 0); }

protected:
    void paintEvent(QPaintEvent* event) override { editor_->lineNumberAreaPaintEvent(event); }

private:
    ScriptCodeEditor* editor_;
};

ScriptCodeEditor::ScriptCodeEditor(QWidget* parent) : QPlainTextEdit(parent) {
    const QString family = QFontDatabase::systemFont(QFontDatabase::FixedFont).family();
    QFont font(family.isEmpty() ? QStringLiteral("Consolas") : family);
    font.setStyleHint(QFont::Monospace);
    font.setPointSize(9);
    setFont(font);
    setLineWrapMode(QPlainTextEdit::NoWrap);
    setTabStopDistance(QFontMetricsF(font).horizontalAdvance(QLatin1Char(' ')) * 4.0);

    line_area_ = new LineNumberArea(this);
    highlighter_ = new ScriptCodeHighlighter(document(), language_);

    connect(this, &QPlainTextEdit::blockCountChanged, this, [this](int) { updateLineNumberAreaWidth(); });
    connect(this, &QPlainTextEdit::updateRequest, this, [this](const QRect& rect, int dy) {
        if (dy) line_area_->scroll(0, dy);
        else line_area_->update(0, rect.y(), line_area_->width(), rect.height());
        if (rect.contains(viewport()->rect())) updateLineNumberAreaWidth();
    });
    connect(this, &QPlainTextEdit::cursorPositionChanged, this, [this]() { updateBracketHighlight(); });
    connect(this, &QPlainTextEdit::textChanged, this, [this]() { updateBracketHighlight(); });
    updateLineNumberAreaWidth();
}

void ScriptCodeEditor::setLanguage(const QString& language) {
    language_ = language.compare(QStringLiteral("wasm"), Qt::CaseInsensitive) == 0
                    ? QStringLiteral("wasm") : QStringLiteral("luau");
    if (auto* h = static_cast<ScriptCodeHighlighter*>(highlighter_)) h->setLanguage(language_);
}

int ScriptCodeEditor::lineNumberAreaWidth() const {
    int digits = 1;
    int max_lines = std::max(1, blockCount());
    while (max_lines >= 10) { max_lines /= 10; ++digits; }
    const int digit_width = fontMetrics().horizontalAdvance(QLatin1Char('9'));
    return 12 + digit_width * (digits + 1);
}

void ScriptCodeEditor::updateLineNumberAreaWidth() {
    setViewportMargins(lineNumberAreaWidth(), 0, 0, 0);
}

void ScriptCodeEditor::updateLineNumberArea(const QRect& rect, int dy) {
    if (!line_area_) return;
    if (dy) line_area_->scroll(0, dy);
    else line_area_->update(0, rect.y(), line_area_->width(), rect.height());
}

void ScriptCodeEditor::resizeEvent(QResizeEvent* event) {
    QPlainTextEdit::resizeEvent(event);
    const QRect cr = contentsRect();
    if (line_area_) line_area_->setGeometry(QRect(cr.left(), cr.top(), lineNumberAreaWidth(), cr.height()));
}

void ScriptCodeEditor::lineNumberAreaPaintEvent(QPaintEvent* event) {
    if (!line_area_) return;
    QPainter painter(line_area_);
    painter.fillRect(event->rect(), QColor(0x14, 0x14, 0x18));
    QTextBlock block = firstVisibleBlock();
    int block_number = block.blockNumber();
    int top = static_cast<int>(blockBoundingGeometry(block).translated(contentOffset()).top());
    int bottom = top + static_cast<int>(blockBoundingRect(block).height());
    const int current_line = textCursor().blockNumber() + 1;
    while (block.isValid() && top <= event->rect().bottom()) {
        if (block.isVisible() && bottom >= event->rect().top()) {
            const int line_no = block_number + 1;
            if (line_no == error_line_) {
                painter.fillRect(0, top, line_area_->width(), bottom - top, QColor(0x5A, 0x22, 0x26));
            }
            painter.setPen(line_no == error_line_ ? QColor(0xFF, 0x8A, 0x90)
                          : line_no == current_line ? QColor(0xD8, 0xD8, 0xE0)
                                                    : QColor(0x70, 0x70, 0x7C));
            painter.drawText(0, top, line_area_->width() - 6, fontMetrics().height(),
                             Qt::AlignRight, QString::number(line_no));
        }
        block = block.next();
        top = bottom;
        bottom = top + static_cast<int>(blockBoundingRect(block).height());
        ++block_number;
    }
}

void ScriptCodeEditor::setErrorLine(int line) {
    error_line_ = std::max(0, line);
    if (line_area_) line_area_->update();
}

void ScriptCodeEditor::clearErrorLine() {
    if (error_line_ == 0) return;
    error_line_ = 0;
    if (line_area_) line_area_->update();
}

void ScriptCodeEditor::keyPressEvent(QKeyEvent* event) {
    const bool shift = (event->modifiers() & Qt::ShiftModifier) != 0;
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        QTextCursor cursor = textCursor();
        const QString line = cursor.block().text();
        const int pos_in_line = cursor.positionInBlock();
        const QString before = line.left(pos_in_line);
        QString indent;
        for (QChar c : before) {
            if (c == QLatin1Char(' ') || c == QLatin1Char('\t')) indent += c;
            else break;
        }
        const QString trimmed = before.trimmed();
        bool increase = trimmed.endsWith(QStringLiteral("then")) ||
                        trimmed.endsWith(QStringLiteral("do")) ||
                        trimmed.endsWith(QStringLiteral("else")) ||
                        trimmed.endsWith(QStringLiteral("repeat")) ||
                        trimmed.endsWith(QLatin1Char('{')) ||
                        trimmed.endsWith(QLatin1Char('(')) ||
                        trimmed.endsWith(QLatin1Char('['));
        static const QRegularExpression fn_re(QStringLiteral("^\\s*(local\\s+)?function\\b.*\\)\\s*(--.*)?$"));
        if (!increase && fn_re.match(trimmed).hasMatch()) increase = true;
        if (trimmed.endsWith(QStringLiteral("end")) || trimmed.endsWith(QLatin1Char('}'))) {
            // Keep the just-closed block's line from over-indenting.
            increase = false;
        }
        if (increase) indent += QStringLiteral("  ");
        cursor.beginEditBlock();
        cursor.insertText(QStringLiteral("\n") + indent);
        cursor.endEditBlock();
        setTextCursor(cursor);
        ensureCursorVisible();
        return;
    }
    if (event->key() == Qt::Key_Tab && !shift) {
        insertPlainText(QStringLiteral("  "));
        return;
    }
    if (event->key() == Qt::Key_Backtab ||
        (event->key() == Qt::Key_Tab && shift)) {
        QTextCursor cursor = textCursor();
        const QString line = cursor.block().text();
        int start = static_cast<int>(cursor.block().position());
        int remove = 0;
        while (remove < 2 && start + remove < start + line.size() &&
               line.at(remove) == QLatin1Char(' ')) {
            ++remove;
        }
        if (remove > 0) {
            cursor.beginEditBlock();
            cursor.setPosition(start);
            cursor.setPosition(start + remove, QTextCursor::KeepAnchor);
            cursor.removeSelectedText();
            cursor.endEditBlock();
        }
        return;
    }
    QPlainTextEdit::keyPressEvent(event);
}

void ScriptCodeEditor::updateBracketHighlight() {
    QList<QTextEdit::ExtraSelection> selections;
    const QString text = toPlainText();
    const int pos = textCursor().position();
    if (text.isEmpty()) {
        setExtraSelections(selections);
        return;
    }

    auto is_open = [](QChar c) { return c == QLatin1Char('(') || c == QLatin1Char('[') || c == QLatin1Char('{'); };
    auto opener_for = [](QChar c) {
        if (c == QLatin1Char(')')) return QLatin1Char('(');
        if (c == QLatin1Char(']')) return QLatin1Char('[');
        return QLatin1Char('{');
    };
    auto closer_for = [](QChar c) {
        if (c == QLatin1Char('(')) return QLatin1Char(')');
        if (c == QLatin1Char('[')) return QLatin1Char(']');
        return QLatin1Char('}');
    };
    auto scan_forward = [&](int start, QChar open_ch, QChar close_ch) -> int {
        int depth = 0;
        for (int i = start + 1; i < text.size(); ++i) {
            const QChar c = text.at(i);
            if (c == open_ch) ++depth;
            else if (c == close_ch) {
                if (depth == 0) return i;
                --depth;
            }
        }
        return -1;
    };
    auto scan_backward = [&](int start, QChar open_ch, QChar close_ch) -> int {
        int depth = 0;
        for (int i = start - 1; i >= 0; --i) {
            const QChar c = text.at(i);
            if (c == close_ch) ++depth;
            else if (c == open_ch) {
                if (depth == 0) return i;
                --depth;
            }
        }
        return -1;
    };

    int bracket = -1;
    int match = -1;
    if (pos > 0 && bracketDelta(text.at(pos - 1)) != 0) {
        bracket = pos - 1;
        const QChar c = text.at(bracket);
        match = is_open(c) ? scan_forward(bracket, c, closer_for(c))
                           : scan_backward(bracket, opener_for(c), c);
    } else if (pos < text.size() && bracketDelta(text.at(pos)) != 0) {
        bracket = pos;
        const QChar c = text.at(bracket);
        match = is_open(c) ? scan_forward(bracket, c, closer_for(c))
                           : scan_backward(bracket, opener_for(c), c);
    }

    auto make_sel = [](int p) {
        QTextEdit::ExtraSelection sel;
        sel.format.setBackground(QColor(0x3A, 0x2C, 0x4A));
        sel.format.setForeground(QColor(0xFF, 0xFF, 0xFF));
        QTextCursor c = QTextCursor();
        c.setPosition(p);
        c.setPosition(p + 1, QTextCursor::KeepAnchor);
        sel.cursor = c;
        return sel;
    };
    if (bracket >= 0) selections.append(make_sel(bracket));
    if (match >= 0) selections.append(make_sel(match));
    setExtraSelections(selections);
}
