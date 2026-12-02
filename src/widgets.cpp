/**********************************************************************
 *  widgets.cpp
 **********************************************************************
 * Copyright (C) 2026 MX Authors
 *
 * Authors: Adrian
 *          MX Linux <http://mxlinux.org>
 *
 * This is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this package. If not, see <http://www.gnu.org/licenses/>.
 **********************************************************************/
#include "widgets.h"

#include <QApplication>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QStyle>
#include <QSyntaxHighlighter>
#include <QTextBlock>
#include <QTextCursor>
#include <QToolButton>
#include <QVBoxLayout>

#include "git.h"

namespace
{
const QChar locationMark(0x22EF); // ⋯
const QChar fileMark(0x25A0);     // ■

QColor mix(const QColor &a, const QColor &b, qreal ratio)
{
    return QColor::fromRgbF(a.redF() * (1 - ratio) + b.redF() * ratio, a.greenF() * (1 - ratio) + b.greenF() * ratio,
                            a.blueF() * (1 - ratio) + b.blueF() * ratio);
}

QColor addedColor()
{
    return isDarkPalette() ? QColor(0x1e, 0x44, 0x2c) : QColor(0xdc, 0xf5, 0xe1);
}

QColor removedColor()
{
    return isDarkPalette() ? QColor(0x55, 0x22, 0x26) : QColor(0xfb, 0xe0, 0xe0);
}

class DiffHighlighter : public QSyntaxHighlighter
{
public:
    using QSyntaxHighlighter::QSyntaxHighlighter;

protected:
    void highlightBlock(const QString &text) override
    {
        if (text.isEmpty()) {
            return;
        }
        QTextCharFormat format;
        const QChar first = text.at(0);
        if (first == locationMark) {
            format.setForeground(QApplication::palette().color(QPalette::Link));
            format.setFontItalic(true);
        } else if (first == fileMark) {
            format.setFontWeight(QFont::Bold);
        } else {
            return;
        }
        setFormat(0, int(text.length()), format);
    }
};
} // namespace

QColor mixColors(const QColor &a, const QColor &b, qreal ratio)
{
    return mix(a, b, ratio);
}

bool isDarkPalette()
{
    return QApplication::palette().color(QPalette::Window).lightness() < 128;
}

// ---------------------------------------------------------------------------
// ElidedLabel

void ElidedLabel::setFullText(const QString &text)
{
    fullText = text;
    setToolTip(text);
    updateText();
}

QSize ElidedLabel::minimumSizeHint() const
{
    return {40, QLabel::minimumSizeHint().height()};
}

QSize ElidedLabel::sizeHint() const
{
    return {qMin(fontMetrics().horizontalAdvance(fullText), 400), QLabel::sizeHint().height()};
}

void ElidedLabel::resizeEvent(QResizeEvent *event)
{
    QLabel::resizeEvent(event);
    updateText();
}

void ElidedLabel::updateText()
{
    QLabel::setText(fontMetrics().elidedText(fullText, Qt::ElideMiddle, width()));
}

// ---------------------------------------------------------------------------
// TimelineDelegate

QSize TimelineDelegate::sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    const QFontMetrics fm(option.font);
    if (TimelineType(index.data(TimelineRole::Type).toInt()) == TimelineType::Header) {
        return {200, fm.height() + 14};
    }
    QFont small = option.font;
    small.setPointSizeF(small.pointSizeF() * 0.9);
    return {200, fm.height() + QFontMetrics(small).height() + 18};
}

void TimelineDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    QStyleOptionViewItem opt(option);
    initStyleOption(&opt, index);
    const QWidget *widget = opt.widget;
    QStyle *style = widget ? widget->style() : QApplication::style();
    const auto type = TimelineType(index.data(TimelineRole::Type).toInt());
    if (type == TimelineType::Header && widget) {
        // Headings skip keyboard focus, but use the same palette group as the timeline itself.
        opt.palette.setCurrentColorGroup(widget->palette().currentColorGroup());
    }
    const QPalette &pal = opt.palette;
    const bool selected = opt.state & QStyle::State_Selected;
    const QRect rect = opt.rect;

    painter->save();
    painter->setRenderHint(QPainter::Antialiasing);

    // Selection / hover background
    if (type != TimelineType::Header) {
        QStyleOptionViewItem bg(opt);
        bg.text.clear();
        bg.icon = QIcon();
        style->drawControl(QStyle::CE_ItemViewItem, &bg, painter, widget);
    }

    const QColor textColor = pal.color(selected ? QPalette::HighlightedText : QPalette::Text);
    QColor dimColor = selected ? textColor : mix(pal.color(QPalette::Text), pal.color(QPalette::Base), 0.45);
    if (selected) {
        dimColor.setAlphaF(0.8);
    }
    const QColor lineColor = mix(pal.color(QPalette::Text), pal.color(QPalette::Base), 0.75);
    const QColor accent = pal.color(QPalette::Highlight);

    const int lineX = rect.left() + 20;
    const QFontMetrics fm(opt.font);
    const int dotY = type == TimelineType::Header ? rect.center().y() : rect.top() + 9 + fm.height() / 2;

    // The vertical line joining the dots
    int lineTop = rect.top();
    int lineBottom = rect.bottom() + 1;
    if (index.data(TimelineRole::IsFirst).toBool()) {
        lineTop = dotY;
    }
    if (index.data(TimelineRole::IsLast).toBool()) {
        lineBottom = dotY;
    }
    if (lineBottom > lineTop) {
        painter->setPen(QPen(lineColor, 2));
        painter->drawLine(QPointF(lineX, lineTop), QPointF(lineX, lineBottom));
    }

    const int textLeft = rect.left() + 40;
    const int textWidth = rect.right() - textLeft - 8;

    if (type == TimelineType::Header) {
        QFont font = opt.font;
        font.setBold(true);
        font.setPointSizeF(font.pointSizeF() * 0.85);
        painter->setFont(font);
        painter->setPen(mix(pal.color(QPalette::Text), pal.color(QPalette::Base), 0.35));
        const QString text = QFontMetrics(font).elidedText(index.data(Qt::DisplayRole).toString(), Qt::ElideRight,
                                                           textWidth);
        painter->drawText(QRect(textLeft, rect.top(), textWidth, rect.height()), Qt::AlignVCenter | Qt::AlignLeft,
                          text);
        painter->restore();
        return;
    }

    // The dot
    const QColor ring = pal.color(selected ? QPalette::Highlight : QPalette::Base);
    const QPointF center(lineX, dotY);
    if (type == TimelineType::Now) {
        const bool unsaved = index.data(TimelineRole::Highlight).toBool();
        if (unsaved) {
            painter->setPen(QPen(QColor(0xe0, 0x8e, 0x0b), 2.5));
            painter->setBrush(QColor(0xf6, 0xd3, 0x2d));
        } else if (selected) {
            painter->setPen(QPen(pal.color(QPalette::HighlightedText), 2.5));
            painter->setBrush(pal.color(QPalette::HighlightedText));
        } else {
            painter->setPen(QPen(accent, 2.5));
            painter->setBrush(pal.color(QPalette::Base));
        }
        painter->drawEllipse(center, 7, 7);
    } else {
        QColor fill;
        qreal radius = 6;
        bool hollow = false;
        switch (Checkpoint::Kind(index.data(TimelineRole::Kind).toInt())) {
        case Checkpoint::Kind::Manual:
            fill = accent;
            break;
        case Checkpoint::Kind::Scheduled:
            fill = mix(pal.color(QPalette::Text), pal.color(QPalette::Base), 0.5);
            radius = 5;
            break;
        case Checkpoint::Kind::Safety:
            fill = mix(pal.color(QPalette::Text), pal.color(QPalette::Base), 0.5);
            radius = 5;
            hollow = true;
            break;
        case Checkpoint::Kind::Restore:
            fill = QColor(0x26, 0xa2, 0x69);
            break;
        }
        if (selected && !hollow) {
            fill = pal.color(QPalette::HighlightedText);
        }
        painter->setPen(QPen(hollow ? fill : ring, hollow ? 2 : 1.5));
        painter->setBrush(hollow ? pal.color(QPalette::Base) : fill);
        painter->drawEllipse(center, radius, radius);
    }

    // Title and subtitle
    QFont titleFont = opt.font;
    if (type == TimelineType::Now) {
        titleFont.setBold(true);
    }
    QFont smallFont = opt.font;
    smallFont.setPointSizeF(smallFont.pointSizeF() * 0.9);
    const QFontMetrics titleMetrics(titleFont);
    const QFontMetrics smallMetrics(smallFont);

    painter->setFont(titleFont);
    painter->setPen(textColor);
    const QRect titleRect(textLeft, rect.top() + 8, textWidth, titleMetrics.height());
    painter->drawText(titleRect, Qt::AlignLeft | Qt::AlignVCenter,
                      titleMetrics.elidedText(index.data(Qt::DisplayRole).toString(), Qt::ElideRight, textWidth));

    painter->setFont(smallFont);
    painter->setPen(dimColor);
    const QRect subRect(textLeft, titleRect.bottom() + 2, textWidth, smallMetrics.height());
    painter->drawText(subRect, Qt::AlignLeft | Qt::AlignVCenter,
                      smallMetrics.elidedText(index.data(TimelineRole::Subtitle).toString(), Qt::ElideRight, textWidth));

    painter->restore();
}

// ---------------------------------------------------------------------------
// NotificationBar

NotificationBar::NotificationBar(QWidget *parent)
    : QFrame(parent),
      icon(new QLabel(this)),
      label(new QLabel(this)),
      actionButton(new QPushButton(this)),
      closeButton(new QToolButton(this))
{
    setObjectName(QStringLiteral("notificationBar"));
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(10, 6, 6, 6);
    layout->setSpacing(10);
    icon->setFixedSize(22, 22);
    label->setWordWrap(true);
    label->setTextFormat(Qt::RichText);
    label->setTextInteractionFlags(Qt::TextBrowserInteraction);
    label->setOpenExternalLinks(false);
    label->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    closeButton->setAutoRaise(true);
    closeButton->setText(QStringLiteral("✕"));
    closeButton->setToolTip(tr("Hide this message"));
    layout->addWidget(icon, 0, Qt::AlignTop);
    layout->addWidget(label, 1);
    layout->addWidget(actionButton);
    layout->addWidget(closeButton, 0, Qt::AlignTop);
    connect(closeButton, &QToolButton::clicked, this, &NotificationBar::clear);
    connect(actionButton, &QPushButton::clicked, this, [this] {
        const auto action = callback;
        clear();
        if (action) {
            action();
        }
    });
    hide();
}

void NotificationBar::showMessage(Type type, const QString &text, const QString &actionText,
                                  const std::function<void()> &action)
{
    QColor base;
    QStyle::StandardPixmap pixmap = QStyle::SP_MessageBoxInformation;
    switch (type) {
    case Type::Info:
        base = QColor(0x35, 0x84, 0xe4);
        break;
    case Type::Success:
        base = QColor(0x2e, 0xc2, 0x7e);
        pixmap = QStyle::SP_DialogApplyButton;
        break;
    case Type::Warning:
        base = QColor(0xe5, 0xa5, 0x0a);
        pixmap = QStyle::SP_MessageBoxWarning;
        break;
    case Type::Error:
        base = QColor(0xe0, 0x1b, 0x24);
        pixmap = QStyle::SP_MessageBoxCritical;
        break;
    }
    const QColor window = palette().color(QPalette::Window);
    const QColor background = mix(window, base, isDarkPalette() ? 0.30 : 0.16);
    setStyleSheet(QStringLiteral("#notificationBar { background: %1; border: 1px solid %2; border-radius: 6px; }")
                      .arg(background.name(), mix(window, base, 0.6).name()));
    icon->setPixmap(style()->standardIcon(pixmap).pixmap(22, 22));
    label->setText(text);
    callback = action;
    actionButton->setText(actionText);
    actionButton->setVisible(!actionText.isEmpty() && action);
    show();
}

void NotificationBar::clear()
{
    callback = nullptr;
    hide();
}

// ---------------------------------------------------------------------------
// CompareDialog

QString CompareDialog::readableDiff(const QString &diff)
{
    static const QRegularExpression hunk(QStringLiteral(R"(^@@ -\d+(?:,\d+)? \+(\d+)(?:,\d+)? @@ ?(.*)$)"));
    const QStringList lines = diff.split('\n');
    const bool manyFiles = diff.count(QLatin1String("\ndiff --git ")) + (diff.startsWith(QLatin1String("diff --git ")) ? 1 : 0) > 1;

    QStringList out;
    bool inHeader = false;
    QString oldPath;
    for (const QString &line : lines) {
        if (line.startsWith(QLatin1String("diff --git "))) {
            inHeader = true;
            if (!out.isEmpty()) {
                out << QString();
            }
            continue;
        }
        if (inHeader) {
            if (line.startsWith(QLatin1String("--- "))) {
                oldPath = line.mid(4);
                if (oldPath.startsWith(QLatin1String("a/"))) {
                    oldPath = oldPath.mid(2);
                }
            } else if (line.startsWith(QLatin1String("+++ "))) {
                QString path = line.mid(4);
                path = path == QLatin1String("/dev/null") ? oldPath : path.mid(2);
                if (manyFiles) {
                    out << fileMark + ' ' + path;
                }
            } else if (line.startsWith(QLatin1String("Binary files "))) {
                out << QStringLiteral("  ")
                           + tr("This file is not plain text, so the changes can't be shown here. "
                                "Use “Open checkpoint version” to look at the version from the checkpoint.");
            } else if (line.startsWith(QLatin1String("@@"))) {
                inHeader = false;
            }
            if (inHeader) {
                continue;
            }
        }
        if (line.startsWith(QLatin1String("@@"))) {
            const auto match = hunk.match(line);
            QString text = locationMark + ' ' + tr("Around line %1").arg(match.hasMatch() ? match.captured(1) : "?");
            if (match.hasMatch() && !match.captured(2).trimmed().isEmpty()) {
                text += QStringLiteral("   ") + match.captured(2).trimmed();
            }
            if (!out.isEmpty() && !out.last().isEmpty()) {
                out << QString();
            }
            out << text;
            continue;
        }
        if (line.startsWith(QLatin1String("\\ "))) { // "\ No newline at end of file"
            continue;
        }
        out << line;
    }
    while (!out.isEmpty() && out.last().isEmpty()) {
        out.removeLast();
    }
    return out.join('\n');
}

CompareDialog::CompareDialog(const QString &title, const QString &intro, const QString &diff, QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(title);
    resize(860, 620);
    auto *layout = new QVBoxLayout(this);

    auto *introLabel = new QLabel(this);
    introLabel->setWordWrap(true);
    introLabel->setTextFormat(Qt::RichText);
    const QString chip = QStringLiteral("<span style=\"background:%1; color:%2\">&nbsp;%3&nbsp;</span>");
    const QString text = palette().color(QPalette::Text).name();
    introLabel->setText(intro + QStringLiteral("<br>")
                        + chip.arg(removedColor().name(), text, tr("− only in the checkpoint")) + QStringLiteral("&nbsp;&nbsp;")
                        + chip.arg(addedColor().name(), text, tr("+ only in the current file")));
    layout->addWidget(introLabel);

    auto *view = new QPlainTextEdit(this);
    view->setReadOnly(true);
    view->setLineWrapMode(QPlainTextEdit::NoWrap);
    QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    view->setFont(mono);
    new DiffHighlighter(view->document());
    const QString readable = readableDiff(diff);
    view->setPlainText(readable.isEmpty() ? tr("The two versions are identical.") : readable);
    // Colour whole lines (not just the text) for added and removed lines
    QTextCursor cursor(view->document());
    cursor.beginEditBlock();
    for (QTextBlock block = view->document()->begin(); block.isValid(); block = block.next()) {
        const QString line = block.text();
        if (line.isEmpty() || (line.at(0) != '+' && line.at(0) != '-')) {
            continue;
        }
        QTextBlockFormat format;
        format.setBackground(line.at(0) == '+' ? addedColor() : removedColor());
        cursor.setPosition(block.position());
        cursor.setBlockFormat(format);
    }
    cursor.endEditBlock();
    layout->addWidget(view, 1);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
}
