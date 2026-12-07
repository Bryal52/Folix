#include "DiskHealth.h"

#include <QAbstractFileIconProvider>
#include <QClipboard>
#include <QColor>
#include <QFileIconProvider>
#include <QFont>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QLocale>
#include <QPaintEvent>
#include <QPainter>
#include <QPalette>
#include <QPen>
#include <QPair>
#include <QPixmap>
#include <QPointF>
#include <QPointer>
#include <QPushButton>
#include <QRectF>
#include <QSignalBlocker>
#include <QSize>
#include <QStringList>
#include <QVBoxLayout>
#include <QtConcurrent>

#include <algorithm>

namespace {

// Verdict thresholds for "Percentage Used" (the share of the rated write endurance already used):
// up to 19 % "Отлично", up to 69 % "Хорошо", up to 89 % "Внимание", from 90 % "Заменить".
// SMART critical warnings and media errors make the verdict worse whatever the percentage.
struct Verdict {
    QString text;
    QColor color;
};

const QColor kGreen(52, 199, 89);
const QColor kBlue(10, 132, 255);
const QColor kOrange(255, 159, 10);
const QColor kRed(255, 69, 58);

Verdict verdictFor(const DiskHealthInfo& d)
{
    int level = d.percentUsed < 20 ? 0 : d.percentUsed < 70 ? 1 : d.percentUsed < 90 ? 2 : 3;
    const int w = std::max(0, d.criticalWarning);
    if (w & (0x01 | 0x04 | 0x08))   // spare below threshold, reliability degraded, read-only
        level = 3;
    else if (w != 0 || d.mediaErrors > 0)
        level = std::max(level, 2);
    switch (level) {
    case 0: return {QStringLiteral("Отлично"), kGreen};
    case 1: return {QStringLiteral("Хорошо"), kBlue};
    case 2: return {QStringLiteral("Внимание"), kOrange};
    default: return {QStringLiteral("Заменить"), kRed};
    }
}

const QLocale& ru()
{
    static const QLocale l(QLocale::Russian);
    return l;
}

// Disk makers count in powers of ten, as Finder does.
QString decimalSize(double bytes)
{
    if (bytes < 0)
        return QStringLiteral("—");
    if (bytes >= 1e12)
        return ru().toString(bytes / 1e12, 'f', 2) + QStringLiteral(" ТБ");
    if (bytes >= 1e9)
        return ru().toString(bytes / 1e9, 'f', bytes < 1e10 ? 1 : 0) + QStringLiteral(" ГБ");
    return ru().toString(bytes / 1e6, 'f', 0) + QStringLiteral(" МБ");
}

QString count(qint64 n)
{
    return n < 0 ? QStringLiteral("—") : ru().toString(n);
}

QString smartStatus(const DiskHealthInfo& d)
{
    if (d.criticalWarning <= 0)
        return QStringLiteral("В норме");
    QStringList w;
    if (d.criticalWarning & 0x01)
        w << QStringLiteral("мало резервных блоков");
    if (d.criticalWarning & 0x02)
        w << QStringLiteral("температура вне нормы");
    if (d.criticalWarning & 0x04)
        w << QStringLiteral("надёжность снижена");
    if (d.criticalWarning & 0x08)
        w << QStringLiteral("диск только для чтения");
    if (d.criticalWarning & 0x10)
        w << QStringLiteral("сбой резервной памяти");
    if (w.isEmpty())
        w << QStringLiteral("код 0x%1").arg(d.criticalWarning, 0, 16);
    return QStringLiteral("Предупреждение: ") + w.join(QStringLiteral(", "));
}

QString connection(const DiskHealthInfo& d)
{
    QString s = d.interconnect.isEmpty() ? QStringLiteral("неизвестно") : d.interconnect;
    return s + (d.internal ? QStringLiteral(", внутренний") : QStringLiteral(", внешний"));
}

QString diskName(const DiskHealthInfo& d)
{
    return d.model.isEmpty() ? d.device : d.model;
}

// Label and value pairs for the details list and the copied report.
QList<QPair<QString, QString>> details(const DiskHealthInfo& d)
{
    QList<QPair<QString, QString>> rows;
    auto add = [&rows](const char* label, const QString& value) {
        rows.append({QString::fromUtf8(label), value.isEmpty() ? QStringLiteral("—") : value});
    };
    add("Модель:", d.model);
    add("Серийный номер:", d.serial);
    add("Прошивка:", d.firmware);
    add("Ёмкость:", d.capacity > 0 ? decimalSize(double(d.capacity)) : QString());
    add("Подключение:", connection(d));
    add("Устройство:", d.device);
    if (!d.hasHealth)
        return rows;
    add("Температура:", d.hasTemperature ? QStringLiteral("%1 °C").arg(d.temperature) : QString());
    add("Время работы:", d.powerOnHours < 0 ? QString()
                                            : QStringLiteral("%1 ч (≈ %2 дн.)")
                                                  .arg(count(d.powerOnHours), count(d.powerOnHours / 24)));
    add("Включений:", count(d.powerCycles));
    add("Записано:", decimalSize(d.bytesWritten));
    add("Прочитано:", decimalSize(d.bytesRead));
    add("Резерв:", d.availableSpare < 0 ? QString()
                                        : QStringLiteral("%1 % (порог %2 %)").arg(d.availableSpare).arg(d.spareThreshold));
    add("Аварийные выключения:", count(d.unsafeShutdowns));
    add("Ошибки носителя:", count(d.mediaErrors));
    add("Состояние SMART:", smartStatus(d));
    return rows;
}

QPointer<DiskHealth> g_window;

} // namespace

// A rounded bar like the ones in "Анализ места", coloured by the verdict.
class WearBar : public QWidget {
public:
    explicit WearBar(QWidget* parent) : QWidget(parent) { setFixedHeight(10); }
    void set(int percent, const QColor& color)
    {
        m_percent = percent;
        m_color = color;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        const QRectF track(0, 0, width(), height());
        QColor trackColor = palette().color(QPalette::PlaceholderText);
        trackColor.setAlpha(45);
        p.setBrush(trackColor);
        p.drawRoundedRect(track, 5, 5);
        if (m_percent > 0) {
            QRectF fill = track;
            fill.setWidth(std::max(10.0, track.width() * std::min(m_percent, 100) / 100.0));
            p.setBrush(m_color);
            p.drawRoundedRect(fill, 5, 5);
        }
    }

private:
    int m_percent = 0;
    QColor m_color = kGreen;
};

QIcon DiskHealth::icon()
{
    QIcon icon;
    for (int px : {16, 32, 48}) {
        QPixmap pm(px, px);
        pm.fill(Qt::transparent);
        QPainter p(&pm);
        p.setRenderHint(QPainter::Antialiasing);
        p.scale(px / 16.0, px / 16.0);
        // The drive: a grey box that reads on light and dark bars alike.
        p.setPen(QPen(QColor(142, 142, 147), 1.2));
        p.setBrush(QColor(142, 142, 147, 60));
        p.drawRoundedRect(QRectF(1.1, 3.6, 13.8, 8.8), 2, 2);
        // The pulse line across it.
        QPen pulse(kRed, 1.4);
        pulse.setCapStyle(Qt::RoundCap);
        pulse.setJoinStyle(Qt::RoundJoin);
        p.setPen(pulse);
        const QPointF line[] = {{2.6, 8.4}, {5.2, 8.4}, {6.6, 5.6}, {8.6, 11.0}, {10.0, 8.4}, {13.4, 8.4}};
        p.drawPolyline(line, 6);
        p.end();
        icon.addPixmap(pm);
    }
    return icon;
}

void DiskHealth::open()
{
    if (!g_window)
        g_window = new DiskHealth;
    else
        g_window->reload();
    g_window->show();
    g_window->raise();
    g_window->activateWindow();
}

DiskHealth::DiskHealth()
{
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle(QStringLiteral("Износ диска"));
    resize(720, 600);

    m_list = new QListWidget(this);
    m_list->setFixedWidth(220);
    m_list->setIconSize(QSize(32, 32));
    m_list->setSpacing(2);
    m_list->setWordWrap(true);
    m_list->setFocusPolicy(Qt::NoFocus);
    m_list->setAttribute(Qt::WA_MacShowFocusRect, false);

    m_status = new QLabel(this);
    m_status->setForegroundRole(QPalette::PlaceholderText);
    m_status->setWordWrap(true);

    m_page = new QWidget(this);
    m_name = new QLabel(m_page);
    QFont nf = m_name->font();
    nf.setBold(true);
    nf.setPointSizeF(nf.pointSizeF() + 3);
    m_name->setFont(nf);
    m_name->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_sub = new QLabel(m_page);
    m_sub->setForegroundRole(QPalette::PlaceholderText);

    m_wearBox = new QWidget(m_page);
    m_wear = new QLabel(m_wearBox);
    QFont wf = m_wear->font();
    wf.setBold(true);
    wf.setPointSizeF(wf.pointSizeF() + 14);
    m_wear->setFont(wf);
    m_verdict = new QLabel(m_wearBox);
    QFont vf = m_verdict->font();
    vf.setBold(true);
    vf.setPointSizeF(vf.pointSizeF() + 4);
    m_verdict->setFont(vf);
    m_bar = new WearBar(m_wearBox);
    m_scale = new QLabel(QStringLiteral("Износ — доля ресурса записи, заложенного производителем. "
                                        "Отлично — до 19 %, хорошо — до 69 %, внимание — до 89 %, "
                                        "от 90 % диск пора менять."),
                         m_wearBox);
    m_scale->setForegroundRole(QPalette::PlaceholderText);
    m_scale->setWordWrap(true);
    auto* wearRow = new QHBoxLayout;
    wearRow->setSpacing(14);
    wearRow->addWidget(m_wear, 0, Qt::AlignBaseline);
    wearRow->addWidget(m_verdict, 0, Qt::AlignBaseline);
    wearRow->addStretch();
    auto* wearLayout = new QVBoxLayout(m_wearBox);
    wearLayout->setContentsMargins(0, 6, 0, 0);
    wearLayout->setSpacing(8);
    wearLayout->addLayout(wearRow);
    wearLayout->addWidget(m_bar);
    wearLayout->addWidget(m_scale);

    m_noData = new QWidget(m_page);
    auto* noTitle = new QLabel(QStringLiteral("Этот диск не сообщает данные об износе"), m_noData);
    QFont ntf = noTitle->font();
    ntf.setBold(true);
    ntf.setPointSizeF(ntf.pointSizeF() + 2);
    noTitle->setFont(ntf);
    noTitle->setWordWrap(true);
    m_noDataNote = new QLabel(m_noData);
    m_noDataNote->setForegroundRole(QPalette::PlaceholderText);
    m_noDataNote->setWordWrap(true);
    auto* noLayout = new QVBoxLayout(m_noData);
    noLayout->setContentsMargins(0, 10, 0, 0);
    noLayout->setSpacing(4);
    noLayout->addWidget(noTitle);
    noLayout->addWidget(m_noDataNote);

    m_form = new QFormLayout;
    m_form->setHorizontalSpacing(12);
    m_form->setVerticalSpacing(6);
    m_form->setLabelAlignment(Qt::AlignRight);
    m_form->setFormAlignment(Qt::AlignLeft | Qt::AlignTop);
    m_form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    auto* pageLayout = new QVBoxLayout(m_page);
    pageLayout->setContentsMargins(0, 0, 0, 0);
    pageLayout->setSpacing(4);
    pageLayout->addWidget(m_name);
    pageLayout->addWidget(m_sub);
    pageLayout->addWidget(m_wearBox);
    pageLayout->addWidget(m_noData);
    pageLayout->addSpacing(14);
    pageLayout->addLayout(m_form);
    pageLayout->addStretch();

    auto* right = new QVBoxLayout;
    right->setSpacing(8);
    right->addWidget(m_status);
    right->addWidget(m_page, 1);

    auto* top = new QHBoxLayout;
    top->setSpacing(18);
    top->addWidget(m_list);
    top->addLayout(right, 1);

    m_reload = new QPushButton(QStringLiteral("Обновить"), this);
    m_copy = new QPushButton(QStringLiteral("Копировать сведения"), this);
    for (QPushButton* b : {m_reload, m_copy}) {
        b->setAutoDefault(false);
        b->setFocusPolicy(Qt::NoFocus);
        b->setMinimumWidth(b->sizeHint().width() + 8);
    }
    auto* buttons = new QHBoxLayout;
    buttons->addWidget(m_reload);
    buttons->addStretch();
    buttons->addWidget(m_copy);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(18, 16, 18, 14);
    layout->setSpacing(12);
    layout->addLayout(top, 1);
    layout->addLayout(buttons);

    connect(m_list, &QListWidget::currentRowChanged, this, &DiskHealth::showDisk);
    connect(m_reload, &QPushButton::clicked, this, &DiskHealth::reload);
    connect(m_copy, &QPushButton::clicked, this, &DiskHealth::copyReport);

    reload();
}

void DiskHealth::reload()
{
    const quint64 gen = ++m_gen;
    m_reload->setEnabled(false);
    if (m_disks.isEmpty()) {
        m_page->setVisible(false);
        m_status->setText(QStringLiteral("Читаю данные дисков…"));
        m_status->setVisible(true);
    }
    auto* watcher = new QFutureWatcher<QList<DiskHealthInfo>>(this);
    connect(watcher, &QFutureWatcher<QList<DiskHealthInfo>>::finished, this, [this, watcher, gen] {
        const QList<DiskHealthInfo> disks = watcher->result();
        watcher->deleteLater();
        if (gen != m_gen)
            return;
        m_reload->setEnabled(true);
        const QString was = m_list->currentRow() >= 0 && m_list->currentRow() < m_disks.size()
                                ? m_disks[m_list->currentRow()].device
                                : QString();
        m_disks = disks;
        const QSignalBlocker block(m_list);
        m_list->clear();
        const QIcon driveIcon = QFileIconProvider().icon(QAbstractFileIconProvider::Drive);
        int select = 0;
        for (int i = 0; i < m_disks.size(); ++i) {
            const DiskHealthInfo& d = m_disks[i];
            const QString size = d.capacity > 0 ? decimalSize(double(d.capacity)) : QStringLiteral("—");
            const QString wear = d.hasHealth ? QStringLiteral("износ %1 %").arg(d.percentUsed)
                                             : QStringLiteral("нет данных");
            auto* item = new QListWidgetItem(driveIcon, diskName(d) + QLatin1Char('\n') + size + QStringLiteral(" · ") + wear,
                                             m_list);
            item->setToolTip(diskName(d));
            if (d.device == was)
                select = i;
        }
        if (m_disks.isEmpty()) {
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
            m_status->setText(QStringLiteral("Не нашёл ни одного диска."));
#else
            m_status->setText(QStringLiteral("Пока доступно только на Mac и Windows."));
#endif
            m_status->setVisible(true);
            m_page->setVisible(false);
            m_copy->setEnabled(false);
            return;
        }
        m_status->setVisible(false);
        m_page->setVisible(true);
        m_copy->setEnabled(true);
        m_list->setCurrentRow(select);
        showDisk(select);
    });
    watcher->setFuture(QtConcurrent::run(&DiskHealthReader::readAll));
}

void DiskHealth::showDisk(int row)
{
    if (row < 0 || row >= m_disks.size())
        return;
    const DiskHealthInfo& d = m_disks[row];
    m_name->setText(diskName(d));
    QStringList sub;
    if (d.capacity > 0)
        sub << decimalSize(double(d.capacity));
    sub << connection(d);
    if (!d.device.isEmpty())
        sub << d.device;
    m_sub->setText(sub.join(QStringLiteral(" · ")));

    m_wearBox->setVisible(d.hasHealth);
    m_noData->setVisible(!d.hasHealth);
    if (d.hasHealth) {
        const Verdict v = verdictFor(d);
        m_wear->setText(QStringLiteral("Износ: %1 %").arg(d.percentUsed));
        m_verdict->setText(v.text);
        QPalette pal = m_verdict->palette();
        pal.setColor(QPalette::WindowText, v.color);
        m_verdict->setPalette(pal);
        m_bar->set(d.percentUsed, v.color);
    } else {
        m_noDataNote->setText(d.note);
    }

    while (m_form->rowCount() > 0)
        m_form->removeRow(0);
    for (const auto& [label, value] : details(d)) {
        auto* l = new QLabel(label);
        l->setForegroundRole(QPalette::PlaceholderText);
        auto* v = new QLabel(value);
        v->setTextInteractionFlags(Qt::TextSelectableByMouse);
        v->setWordWrap(true);
        if (label == QStringLiteral("Состояние SMART:")) {
            QPalette pal = v->palette();
            pal.setColor(QPalette::WindowText, d.criticalWarning > 0 ? kRed : kGreen);
            v->setPalette(pal);
        }
        m_form->addRow(l, v);
    }
}

void DiskHealth::copyReport()
{
    const int row = m_list->currentRow();
    if (row < 0 || row >= m_disks.size())
        return;
    const DiskHealthInfo& d = m_disks[row];
    QStringList lines{diskName(d)};
    if (d.hasHealth)
        lines << QStringLiteral("Износ: %1 % — %2").arg(d.percentUsed).arg(verdictFor(d).text);
    else
        lines << QStringLiteral("Этот диск не сообщает данные об износе. ") + d.note;
    for (const auto& [label, value] : details(d))
        lines << label + QLatin1Char(' ') + value;
    QGuiApplication::clipboard()->setText(lines.join(QLatin1Char('\n')));
}
