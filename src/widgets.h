/**********************************************************************
 *  widgets.h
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
#ifndef WIDGETS_H
#define WIDGETS_H

#include <QDialog>
#include <QFrame>
#include <QLabel>
#include <QStyledItemDelegate>
#include <functional>

class QPushButton;
class QToolButton;

// Item data roles used by the timeline list
namespace TimelineRole
{
enum : int {
    Type = Qt::UserRole,     // TimelineType
    Subtitle,                // second line of text
    Kind,                    // Checkpoint::Kind as int
    Index,                   // index into the list of checkpoints
    Highlight,               // "Now" has unsaved changes
    IsFirst,                 // first dot of the timeline
    IsLast                   // last dot of the timeline
};
}
enum class TimelineType { Now, Header, Checkpoint };

// Draws the history as a vertical timeline: a dot per checkpoint with its
// name and time, and small headings such as "Today" or "Yesterday".
class TimelineDelegate : public QStyledItemDelegate
{
    Q_OBJECT
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    [[nodiscard]] QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override;
};

// A coloured message strip shown at the top of the window, with an optional
// action such as "Undo".
class NotificationBar : public QFrame
{
    Q_OBJECT
public:
    enum class Type { Info, Success, Warning, Error };
    explicit NotificationBar(QWidget *parent = nullptr);
    void showMessage(Type type, const QString &text, const QString &actionText = {},
                     const std::function<void()> &action = {});
    void clear();

private:
    QLabel *icon;
    QLabel *label;
    QPushButton *actionButton;
    QToolButton *closeButton;
    std::function<void()> callback;
};

// Shows the differences in a text file between a checkpoint and now, in plain
// words and colours instead of the raw diff format.
class CompareDialog : public QDialog
{
    Q_OBJECT
public:
    CompareDialog(const QString &title, const QString &intro, const QString &diff, QWidget *parent = nullptr);
    [[nodiscard]] static QString readableDiff(const QString &diff);
};

// A one-line label that shortens long text with "…" instead of widening the window
class ElidedLabel : public QLabel
{
    Q_OBJECT
public:
    using QLabel::QLabel;
    void setFullText(const QString &text);
    [[nodiscard]] QSize minimumSizeHint() const override;
    [[nodiscard]] QSize sizeHint() const override;

protected:
    void resizeEvent(QResizeEvent *event) override;

private:
    QString fullText;
    void updateText();
};

[[nodiscard]] bool isDarkPalette();
[[nodiscard]] QColor mixColors(const QColor &a, const QColor &b, qreal ratio);

#endif // WIDGETS_H
