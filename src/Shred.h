#pragma once

#include <QString>
#include <QStringList>
#include <QtGlobal>

#include <atomic>
#include <functional>

class Backend;
class JobState;

// Deep cleaning: files are overwritten with random data, their names are hidden by renaming,
// then they are deleted. Symlinks are never followed (only the link itself is removed) and
// the walk never leaves the volume it started on. Only for files on this computer.
namespace Shred {

bool supported(const Backend* b);

// Why a selected path must not be shredded (system folder, the home folder, a whole drive), or empty.
QString refusal(const QString& path);

struct Stats {
    qint64 files = 0;      // everything that is not a folder (links included)
    qint64 folders = 0;
    qint64 bytes = 0;      // logical size of the regular files
    qint64 wipeBytes = 0;  // what one overwrite pass writes
};
// Throws Cancelled if `cancel` becomes true.
Stats count(const QStringList& paths, const std::atomic_bool* cancel);

enum class Wipe { Done, HardLink, Skipped };
// Overwrites a regular file in place with random data `passes` times and flushes it to the disk.
// Does not truncate, rename or delete it. A file with other hard links is left untouched (HardLink).
// onBytes(written so far) returns false to stop (throws Cancelled). Errors throw FsError.
Wipe overwrite(const QString& path, int passes, const std::function<bool(qint64)>& onBytes = {});

struct Report {
    QStringList hardLinks;    // only unlinked: overwriting would destroy the other link's data
    QStringList interrupted;  // overwrite stopped half-way by Cancel; the file is damaged but still there
};
// The whole job. Errors go to st.addError; throws Cancelled when the user stops it.
void run(JobState& st, const QStringList& paths, int passes, Report& report);

} // namespace Shred
