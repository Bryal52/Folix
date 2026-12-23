// For speed tests only: the same files without encryption, so a test never asks for the Keychain.
#include "SecureStore.h"

#include <QDir>
#include <QFile>
#include <QSaveFile>
#include <QStandardPaths>

namespace SecureStore {

QString directory()
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/cache");
    QDir().mkpath(dir);
    return dir;
}

bool save(const QString& name, const QByteArray& plain)
{
    QSaveFile f(directory() + QLatin1Char('/') + name);
    return f.open(QIODevice::WriteOnly) && f.write(plain) == plain.size() && f.commit();
}

QByteArray load(const QString& name)
{
    QFile f(directory() + QLatin1Char('/') + name);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

void remove(const QString& name) { QFile::remove(directory() + QLatin1Char('/') + name); }

} // namespace SecureStore
