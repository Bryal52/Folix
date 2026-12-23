#include "RowDelegate.h"

#include <QApplication>
#include <QPainter>
#include <QStyle>
#include <QWidget>

void RowDelegate::paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    QStyleOptionViewItem opt = option;
    initStyleOption(&opt, index);
    // Anything unusual is left to the standard code.
    if (opt.text.contains(QLatin1Char('\n')) || opt.text.contains(QChar::LineSeparator)
        || opt.direction != Qt::LeftToRight || opt.text.isRightToLeft()) {
        QStyledItemDelegate::paint(p, option, index);
        return;
    }
    const QStyle* style = opt.widget ? opt.widget->style() : QApplication::style();
    const QRect iconRect = style->subElementRect(QStyle::SE_ItemViewItemDecoration, &opt, opt.widget);
    const QRect textRect = style->subElementRect(QStyle::SE_ItemViewItemText, &opt, opt.widget);

    p->save();
    p->setClipRect(opt.rect);
    style->drawPrimitive(QStyle::PE_PanelItemViewItem, &opt, p, opt.widget);
    const bool selected = opt.state & QStyle::State_Selected;
    if (opt.features & QStyleOptionViewItem::HasDecoration)
        opt.icon.paint(p, iconRect, opt.decorationAlignment, selected ? QIcon::Selected : QIcon::Normal);

    if (!opt.text.isEmpty()) {
        if (m_font != opt.font) {
            m_font = opt.font;
            m_texts.clear();
        }
        const int margin = style->pixelMetric(QStyle::PM_FocusFrameHMargin, &opt, opt.widget) + 1;
        const QRect r = textRect.adjusted(margin, 0, -margin, 0);
        const Key key{opt.text, r.width()};
        Text* t = m_texts.object(key);
        if (!t) {
            t = new Text;
            QString shown = opt.text;
            const QFontMetricsF metrics(opt.font);
            t->width = metrics.horizontalAdvance(shown);
            if (t->width > r.width()) {
                shown = opt.fontMetrics.elidedText(shown, opt.textElideMode, r.width());
                t->width = metrics.horizontalAdvance(shown);
            }
            t->text.setTextFormat(Qt::PlainText);
            t->text.setText(shown);
            t->text.prepare({}, opt.font);
            m_texts.insert(key, t);
        }
        const QPalette::ColorGroup group = !(opt.state & QStyle::State_Enabled) ? QPalette::Disabled
            : opt.state & QStyle::State_Active ? QPalette::Normal : QPalette::Inactive;
        p->setPen(opt.palette.color(group, selected ? QPalette::HighlightedText : QPalette::Text));
        p->setFont(opt.font);
        const qreal x = opt.displayAlignment & Qt::AlignRight ? r.x() + r.width() - t->width : r.x();
        p->drawStaticText(QPointF(x, r.y() + (r.height() - opt.fontMetrics.height()) / 2), t->text);
    }
    p->restore();
}
