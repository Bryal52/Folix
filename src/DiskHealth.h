#pragma once

#include "DiskHealthReader.h"

#include <QIcon>
#include <QList>
#include <QWidget>

class QFormLayout;
class QLabel;
class QListWidget;
class QPushButton;
class WearBar;

// "Износ диска": how worn every physical disk is (NVMe "Percentage Used") and its SMART health data.
class DiskHealth : public QWidget {
    Q_OBJECT
public:
    static void open();
    static QIcon icon();   // the toolbar button: a drive with a pulse line

private:
    DiskHealth();
    void reload();
    void showDisk(int row);
    void copyReport();

    QList<DiskHealthInfo> m_disks;
    quint64 m_gen = 0;

    QListWidget* m_list;
    QLabel* m_status;
    QWidget* m_page;
    QLabel* m_name;
    QLabel* m_sub;
    QWidget* m_wearBox;
    QLabel* m_wear;
    QLabel* m_verdict;
    WearBar* m_bar;
    QLabel* m_scale;
    QWidget* m_noData;
    QLabel* m_noDataNote;
    QFormLayout* m_form;
    QPushButton* m_reload;
    QPushButton* m_copy;
};
