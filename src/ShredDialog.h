#pragma once

#include "Backend.h"

#include <QList>
#include <QString>

class QWidget;

// «Глубокая очистка»: counts the selection, asks for confirmation (with an honest note about SSDs
// and FileVault / BitLocker), runs the job with progress and reports what was not done.
namespace ShredDialog {

// Returns true if anything may have changed on disk (the panel should reload).
bool exec(QWidget* parent, const QString& dir, const QList<Entry>& items);

} // namespace ShredDialog
