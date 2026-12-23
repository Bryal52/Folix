#pragma once

#include "Trash.h"

#include <QList>
#include <QString>
#include <QWidget>

#include <functional>

class QLabel;
class QPushButton;
class QTreeWidget;
class QWidget;

// "Корзина": what was deleted recently, with "Восстановить", "Удалить навсегда" and "Очистить корзину".
class TrashWindow : public QWidget {
    Q_OBJECT
public:
    using OpenInPanel = std::function<void(const QString& dir, const QString& selectName)>;
    static void open(OpenInPanel openInPanel);
    static void eraseInBackground();   // also finishes what the last session left

private:
    explicit TrashWindow(OpenInPanel openInPanel);
    void reload();
    void fill(const Trash::Listing& listing);
    void updateButtons();
    void updateStatus();
    QList<Trash::Item> selectedItems() const;
    void restoreSelected();
    void deleteSelected();
    void emptyTrash();
    void showInPanel();
    void removeItems(const QList<Trash::Item>& items, const QString& doneText);
    void setBusy(bool busy, const QString& text = {});

    OpenInPanel m_openInPanel;
    QList<Trash::Item> m_items;
    quint64 m_gen = 0;
    bool m_busy = false;
    QString m_lastAction;   // "Восстановлено: 2", shown before the counts

    QLabel* m_title;
    QWidget* m_notice;
    QLabel* m_noticeText;
    QTreeWidget* m_list;
    QLabel* m_status;
    QPushButton* m_refresh;
    QPushButton* m_show;
    QPushButton* m_delete;
    QPushButton* m_empty;
    QPushButton* m_restore;
};
