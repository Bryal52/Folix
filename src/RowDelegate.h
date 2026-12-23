#pragma once

#include <QCache>
#include <QStaticText>
#include <QStyledItemDelegate>

// Draws the cells of the file list exactly like the standard one, but remembers how each text is
// laid out: that is most of the work when scrolling, and the same texts come back all the time.
class RowDelegate : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    void paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const override;

private:
    struct Text {
        QStaticText text;
        qreal width = 0;
    };
    struct Key {
        QString text;
        int width;
        bool operator==(const Key&) const = default;
        friend size_t qHash(const Key& k, size_t seed = 0) { return qHashMulti(seed, k.text, k.width); }
    };
    mutable QCache<Key, Text> m_texts{4000};
    mutable QFont m_font;
};
