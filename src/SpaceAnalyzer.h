#pragma once

#include "Backend.h"

#include <QWidget>

#include <functional>

class QLabel;
class QProgressBar;
class QPushButton;
class QTreeWidget;

// "Анализ места": scans a whole disk or device, then lists what takes the space, folder by folder.
// The sizes it learns go into SizeIndex, so the panels show them too.
class SpaceAnalyzer : public QWidget {
    Q_OBJECT
public:
    using OpenInPanel = std::function<void(const QString& path)>;
    static void open(const BackendPtr& b, const QString& startDir, OpenInPanel openInPanel);

    // What gets scanned for a place: the whole Mac, a drive, a Windows disk or a device.
    static QString scanRoot(const BackendPtr& b, const QString& dir);

private:
    SpaceAnalyzer(const BackendPtr& b, const QString& root, OpenInPanel openInPanel);
    void start(bool force);
    void updateState();
    void showFolder(const QString& dir);
    void fillList(const QString& dir, const QList<Entry>& entries, const QStringList& apps);
    void fillApps(const QStringList& apps);
    QString selectedPath() const;
    void copyPath();

    BackendPtr m_backend;
    QString m_root;
    QString m_dir;
    OpenInPanel m_openInPanel;
    quint64 m_listGen = 0;

    QLabel* m_title;
    QLabel* m_disk;
    QProgressBar* m_diskBar;
    QLabel* m_status;
    QProgressBar* m_scanBar;
    QLabel* m_path;
    QPushButton* m_up;
    QTreeWidget* m_list;
    QPushButton* m_open;
    QPushButton* m_reveal;
    QPushButton* m_rescan;
    QPushButton* m_copy;
};
