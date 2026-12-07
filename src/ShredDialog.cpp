#include "ShredDialog.h"

#include "Dialogs.h"
#include "JobDialog.h"
#include "Shred.h"
#include "Tools.h"

#include <QByteArray>
#include <QCheckBox>
#include <QFile>
#include <QFileInfo>
#include <QMessageBox>
#include <QPushButton>
#include <QString>
#include <QStringList>

#include <memory>

#ifdef Q_OS_MACOS
#include <sys/mount.h>
#include <sys/param.h>
#endif

namespace {

QString plural(qint64 n, const char* one, const char* few, const char* many)
{
    const qint64 m10 = n % 10;
    const qint64 m100 = n % 100;
    const char* word = many;
    if (m10 == 1 && m100 != 11)
        word = one;
    else if (m10 >= 2 && m10 <= 4 && (m100 < 12 || m100 > 14))
        word = few;
    return QStringLiteral("%1 %2").arg(n).arg(QString::fromUtf8(word));
}

QString nameOf(const QString& path)
{
    return path.mid(path.lastIndexOf(QLatin1Char('/')) + 1);
}

// Short list of names for a dialog: "«a», «b», «c» и ещё 4".
QString names(const QStringList& paths)
{
    QStringList shown;
    for (int i = 0; i < paths.size() && i < 3; ++i)
        shown << QStringLiteral("«%1»").arg(nameOf(paths[i]));
    QString s = shown.join(QStringLiteral(", "));
    if (paths.size() > 3)
        s += QStringLiteral(" и ещё %1").arg(paths.size() - 3);
    return s;
}

QString ssdNote(const QString& dir)
{
#ifdef Q_OS_MACOS
    struct statfs fs;
    const bool startupDisk = ::statfs(QFile::encodeName(dir).constData(), &fs) == 0
        && (qstrcmp(fs.f_mntonname, "/") == 0 || qstrcmp(fs.f_mntonname, "/System/Volumes/Data") == 0);
    if (!startupDisk) {
        return QStringLiteral("На SSD накопитель может хранить старые копии блоков у себя внутри, "
                              "поэтому 100% гарантии там нет.");
    }
    QString text = QStringLiteral("Встроенный диск Mac — это SSD: он может хранить старые копии блоков у себя внутри, "
                                  "поэтому 100% гарантии нет. Настоящая защита здесь — FileVault.");
    const Tools::Result r = Tools::run(QStringLiteral("/usr/bin/fdesetup"), {QStringLiteral("isactive")}, 3000);
    const QByteArray out = r.out.trimmed();
    if (out == "true")
        text += QStringLiteral(" Сейчас FileVault включён — уцелевшие блоки зашифрованы.");
    else if (out == "false")
        text += QStringLiteral(" Сейчас FileVault выключен; включить: Системные настройки → "
                               "Конфиденциальность и безопасность → FileVault.");
    return text;
#else
    Q_UNUSED(dir);
    return QStringLiteral("На SSD накопитель может хранить старые копии блоков у себя внутри, "
                          "поэтому 100% гарантии там нет. Настоящая защита на SSD — шифрование диска BitLocker.");
#endif
}

// 0: cancelled, otherwise the number of passes.
int confirm(QWidget* parent, const QString& dir, const QList<Entry>& items, const Shred::Stats& s)
{
    const QString what = items.size() == 1 ? QStringLiteral("«%1»").arg(items.first().name)
                                           : QStringLiteral("выбранные объекты (%1)").arg(items.size());
    QString amount = plural(s.files, "файл", "файла", "файлов");
    if (s.folders > 0)
        amount += QStringLiteral(" и ") + plural(s.folders, "папка", "папки", "папок");
    amount += QStringLiteral(", всего ") + Tools::humanSize(s.bytes);

    const QString text = QStringLiteral("Будет уничтожено: %1. Отменить это нельзя.\n\n").arg(amount)
        + QStringLiteral("Файлы перезаписываются случайными данными и удаляются. На жёстких дисках, "
                         "большинстве флешек и SD-карт после этого данные не восстановить.\n\n")
        + ssdNote(dir);

    QMessageBox box(parent);
    box.setWindowModality(Qt::WindowModal);
    box.setIcon(QMessageBox::Warning);
    box.setText(QStringLiteral("Уничтожить %1 без возможности восстановления?").arg(what));
    box.setInformativeText(text);
    auto* three = new QCheckBox(QStringLiteral("3 прохода вместо одного (в 3 раза дольше)"));
    three->setFocusPolicy(Qt::NoFocus);
    three->setAttribute(Qt::WA_MacShowFocusRect, false);
    box.setCheckBox(three);
    QPushButton* ok = box.addButton(QStringLiteral("Уничтожить"), QMessageBox::DestructiveRole);
    QPushButton* cancel = box.addButton(QStringLiteral("Отмена"), QMessageBox::RejectRole);
    box.setDefaultButton(cancel);
    box.setEscapeButton(cancel);
    box.exec();
    if (box.clickedButton() != ok)
        return 0;
    return three->isChecked() ? 3 : 1;
}

void report(QWidget* parent, const QStringList& paths, const JobResult& r, const Shred::Report& rep)
{
    QStringList left;
    if (r.cancelled) {
        for (const QString& p : paths) {
            const QFileInfo fi(p);
            if (fi.exists() || fi.isSymLink())
                left << p;
        }
    }

    QStringList parts;
    QStringList details;
    if (!left.isEmpty()) {
        parts << QStringLiteral("Не обработано: %1 (папки — частично).").arg(names(left));
        for (const QString& p : left)
            details << QStringLiteral("Не обработано: ") + p;
    }
    for (const QString& p : rep.interrupted) {
        parts << QStringLiteral("«%1»: перезапись прервана на середине — файл уже испорчен, но не удалён.")
                     .arg(nameOf(p));
        details << QStringLiteral("Прервано: ") + p;
    }
    if (!r.errors.isEmpty()) {
        parts << (r.errors.size() == 1 ? r.errors.first()
                                       : QStringLiteral("Ошибок: %1 — подробности по кнопке ниже.").arg(r.errors.size()));
        details << r.errors;
    }
    if (!rep.hardLinks.isEmpty()) {
        parts << QStringLiteral("У %1 есть другие жёсткие ссылки, поэтому содержимое не перезаписано "
                                "(иначе пострадала бы другая ссылка) — удалена только эта ссылка.")
                     .arg(names(rep.hardLinks));
        for (const QString& p : rep.hardLinks)
            details << QStringLiteral("Только удалена ссылка: ") + p;
    }
    if (parts.isEmpty())
        return;

    const QString text = parts.join(QStringLiteral("\n\n"));
    if (r.cancelled)
        Dialogs::error(parent, QStringLiteral("Глубокая очистка остановлена"), text, details);
    else if (!r.errors.isEmpty())
        Dialogs::error(parent, QStringLiteral("Не всё удалось уничтожить"), text, details);
    else
        Dialogs::info(parent, QStringLiteral("Готово, но не всё перезаписано"), text);
}

} // namespace

namespace ShredDialog {

bool exec(QWidget* parent, const QString& dir, const QList<Entry>& items)
{
    QStringList paths;
    for (const Entry& e : items) {
        for (const QString& n : realNames(e))
            paths << joinPath(dir, n);
    }
    if (paths.isEmpty())
        return false;
    for (const QString& p : paths) {
        const QString why = Shred::refusal(p);
        if (!why.isEmpty()) {
            Dialogs::error(parent, QStringLiteral("Глубокая очистка недоступна"),
                           QStringLiteral("«%1»: %2").arg(nameOf(p), why));
            return false;
        }
    }

    auto stats = std::make_shared<Shred::Stats>();
    const JobResult counted = JobDialog::run(parent, QStringLiteral("Подсчёт"), [paths, stats](JobState& st) {
        st.setCurrent(QStringLiteral("Считаю, что будет уничтожено…"));
        *stats = Shred::count(paths, &st.cancel);
    });
    if (counted.cancelled)
        return false;

    const int passes = confirm(parent, dir, items, *stats);
    if (passes == 0)
        return false;

    auto rep = std::make_shared<Shred::Report>();
    const JobResult r = JobDialog::run(parent, QStringLiteral("Глубокая очистка"), [paths, passes, rep](JobState& st) {
        Shred::run(st, paths, passes, *rep);
    });
    report(parent, paths, r, *rep);
    return true;
}

} // namespace ShredDialog
