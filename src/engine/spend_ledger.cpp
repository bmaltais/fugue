#include "engine/spend_ledger.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QUuid>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <limits>
#include <unistd.h>

#include "engine/json.h"
#include "engine/paths.h"
#include "engine/rw_lock.h"

namespace fugue {

namespace {

constexpr int kWaitMs = 5000;
constexpr double kMostBudgetUsd = 1e9; // a budget above a billion dollars is a typing mistake

NanoUsd nanoOf(const QJsonValue &value) {
    if (value.isString()) {
        bool ok = false;
        const qint64 number = value.toString().toLongLong(&ok);
        return ok && number > 0 ? number : 0;
    }
    return value.isDouble() && value.toDouble() > 0 ? NanoUsd(value.toDouble()) : 0;
}

NanoUsd added(NanoUsd a, NanoUsd b) { return a > std::numeric_limits<NanoUsd>::max() - b ? std::numeric_limits<NanoUsd>::max() : a + b; }

// The start time of a process in clock ticks since boot, and whether it is a zombie: the 22nd field of /proc/<pid>/stat, counted after the
// ")" that closes the command name (a name may hold spaces and parentheses). Zero when it cannot be read.
struct ProcessFacts {
    qint64 started = 0;
    bool gone = false;
};
ProcessFacts factsOf(qint64 pid) {
    QFile file(QStringLiteral("/proc/%1/stat").arg(pid));
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const QByteArray text = file.readAll();
    const qsizetype close = text.lastIndexOf(')');
    if (close < 0)
        return {};
    const QList<QByteArray> fields = text.mid(close + 2).split(' '); // field 3 is the first
    ProcessFacts facts;
    facts.gone = !fields.isEmpty() && (fields.first() == "Z" || fields.first() == "X");
    if (fields.size() > 19)
        facts.started = fields.at(19).toLongLong();
    return facts;
}

QJsonObject emptyMonth(const QString &month) {
    return {{"month", month}, {"spent", QStringLiteral("0")}, {"unknown", 0}, {"reservations", QJsonObject()}};
}

// The month rolled over and the reservations of processes that are gone kept as spent (a job of unknown cost). Forward only: a file whose month
// is later than the reader's (a clock stepped back, a process with another time zone) is kept as it is, never reset for a month that has not come.
QJsonObject normalised(QJsonObject instance, const QString &month, const SpendLedger::Alive &alive) {
    const QString stored = instance.value(QLatin1String("month")).toString();
    static const QRegularExpression monthText(QStringLiteral("^\\d{4}-\\d{2}$"));
    if (stored < month || !monthText.match(stored).hasMatch()) { // "yyyy-MM" sorts as time does; a month that reads as no month is none
        instance.insert(QStringLiteral("month"), month);
        instance.insert(QStringLiteral("spent"), QStringLiteral("0"));
        instance.insert(QStringLiteral("unknown"), 0);
    }
    NanoUsd spent = nanoOf(instance.value(QLatin1String("spent")));
    int unknown = instance.value(QLatin1String("unknown")).toInt();
    QJsonObject kept;
    const QJsonObject reservations = instance.value(QLatin1String("reservations")).toObject();
    for (auto it = reservations.cbegin(); it != reservations.cend(); ++it) {
        const QJsonObject held = it.value().toObject();
        if (alive(held.value(QLatin1String("pid")).toInteger(), held.value(QLatin1String("started")).toInteger())) {
            kept.insert(it.key(), held);
        } else {
            spent = added(spent, nanoOf(held.value(QLatin1String("nano"))));
            ++unknown;
        }
    }
    instance.insert(QStringLiteral("spent"), QString::number(spent));
    instance.insert(QStringLiteral("unknown"), unknown);
    instance.insert(QStringLiteral("reservations"), kept);
    return instance;
}

Spend spendOf(const QJsonObject &instance) {
    Spend spend;
    spend.month = instance.value(QLatin1String("month")).toString();
    spend.spent = nanoOf(instance.value(QLatin1String("spent")));
    spend.unknown = instance.value(QLatin1String("unknown")).toInt();
    const QJsonObject reservations = instance.value(QLatin1String("reservations")).toObject();
    for (auto it = reservations.cbegin(); it != reservations.cend(); ++it)
        spend.reserved = added(spend.reserved, nanoOf(it.value().toObject().value(QLatin1String("nano"))));
    return spend;
}

// Why the file cannot be used: it is there and does not read. It is copied aside the first time, never overwritten.
Errors unusable(const QString &path, const Errors &read) {
    const QString backup = path + QStringLiteral(".corrupt");
    if (!QFileInfo::exists(backup))
        QFile::copy(path, backup);
    Error error = makeError(QStringLiteral("invalid_json"),
                            QStringLiteral("%1 does not read (%2); a copy is in %3.").arg(path, read.first().message, backup),
                            QStringLiteral("Fix or remove the file: until then no monthly budget can be kept."));
    return {error};
}

// Reads the file; an absent one is empty, one that does not read is refused (and copied aside).
Result<QJsonObject> load(const QString &path) {
    if (!QFileInfo::exists(path))
        return QJsonObject();
    const Result<QJsonObject> read = readJsonObject(path);
    if (!read)
        return unusable(path, read.errors());
    return read.value();
}

// Reads the file under the lock, lets `change` edit the instances (each already normalised), writes it back.
Errors transact(const QString &path, const Clock &clock, const SpendLedger::Alive &alive,
                const std::function<void(QJsonObject &instances, const QString &month)> &change) {
    if (!QDir().mkpath(QFileInfo(path).path()))
        return {makeError(QStringLiteral("permission_denied"), QStringLiteral("The folder of %1 cannot be made.").arg(path))};
    RwLock lock(path + QStringLiteral(".lock"));
    if (!lock.tryExclusive(kWaitMs))
        return {makeError(QStringLiteral("internal"), QStringLiteral("The spend ledger %1 is held by another Fugue process.").arg(path),
                          QStringLiteral("Try again in a moment."))};
    const Result<QJsonObject> all = load(path);
    if (!all)
        return all.errors();
    const QString month = monthOf(utcNow(clock));
    QJsonObject instances = all->value(QLatin1String("instances")).toObject();
    for (const QString &name : instances.keys())
        instances.insert(name, normalised(instances.value(name).toObject(), month, alive));
    change(instances, month);
    QJsonObject out = *all;
    out.insert(QStringLiteral("format"), 1);
    out.insert(QStringLiteral("instances"), instances);
    return writeJsonFile(path, out);
}

} // namespace

QString monthOf(const QDateTime &time) { return time.toLocalTime().toString(QStringLiteral("yyyy-MM")); }

std::optional<NanoUsd> budgetFromText(const QString &text, QString *problem) {
    QString body = text.trimmed();
    if (body.startsWith(QLatin1Char('$')))
        body = body.mid(1).trimmed();
    if (body.isEmpty())
        return std::nullopt;
    static const QRegularExpression pattern(QStringLiteral("^(\\d{1,10})(?:\\.(\\d{1,9}))?$"));
    const QRegularExpressionMatch match = pattern.match(body);
    if (!match.hasMatch() || match.captured(1).toDouble() > kMostBudgetUsd) {
        if (problem)
            *problem = QStringLiteral("a sum of money in dollars, such as 5 or 5.50");
        return std::nullopt;
    }
    QString cents = match.captured(2);
    cents = cents.leftJustified(9, QLatin1Char('0'));
    return match.captured(1).toLongLong() * kNanoPerUsd + cents.toLongLong();
}

std::optional<NanoUsd> monthlyBudget(const ProviderInstance &instance) {
    const QJsonValue value = instance.settings.value(QLatin1String("monthly_budget_usd"));
    if (value.isString())
        return budgetFromText(value.toString());
    if (value.isDouble()) {
        const double usd = value.toDouble();
        if (std::isfinite(usd) && usd >= 0 && usd <= kMostBudgetUsd)
            return NanoUsd(std::llround(usd * double(kNanoPerUsd)));
    }
    return std::nullopt;
}

QString monthlyBudgetProblem(const ProviderInstance &instance) {
    const QJsonValue value = instance.settings.value(QLatin1String("monthly_budget_usd"));
    if (value.isUndefined() || value.isNull() || monthlyBudget(instance))
        return {};
    if (value.isString()) {
        if (value.toString().trimmed().isEmpty())
            return {}; // empty is none
        return QStringLiteral("monthly_budget_usd of %1 is \"%2\": it must be %3, so the service has no monthly budget.")
            .arg(instance.name, value.toString(), QStringLiteral("a sum of money in dollars, such as 5 or 5.50"));
    }
    return QStringLiteral("monthly_budget_usd of %1 is not a sum of money in dollars between 0 and %2, so the service has no monthly budget.")
        .arg(instance.name).arg(int(kMostBudgetUsd));
}

QString SpendLedger::defaultPath() { return stateDir() + QStringLiteral("/spend.json"); }

SpendLedger::SpendLedger(QString path, Clock clock, Alive alive)
    : m_path(std::move(path)), m_clock(std::move(clock)), m_alive(alive ? std::move(alive) : Alive(&SpendLedger::processAlive)) {}

SpendLedger::Holder SpendLedger::thisProcess() {
    // Not kept: a forked child is another process with the same memory.
    return Holder{qint64(::getpid()), factsOf(qint64(::getpid())).started};
}

bool SpendLedger::processAlive(qint64 pid, qint64 started) {
    if (pid <= 0)
        return false;
    if (::kill(pid_t(pid), 0) != 0 && errno != EPERM)
        return false;
    const ProcessFacts facts = factsOf(pid);
    if (facts.gone)
        return false;
    return started == 0 || facts.started == 0 || facts.started == started; // a pid another process has taken is not the holder
}

QString SpendLedger::problem() const {
    if (!QFileInfo::exists(m_path))
        return {};
    const Result<QJsonObject> read = readJsonObject(m_path);
    return read ? QString() : read.errors().first().message;
}

Spend SpendLedger::spend(const QString &instance) const {
    const Result<QJsonObject> all = readJsonObject(m_path);
    const QString month = monthOf(utcNow(m_clock));
    if (!all)
        return Spend{month};
    const QJsonObject found = all->value(QLatin1String("instances")).toObject().value(instance).toObject();
    return spendOf(found.isEmpty() ? emptyMonth(month) : normalised(found, month, m_alive));
}

Result<SpendLedger::Reserved> SpendLedger::reserve(const QString &instance, NanoUsd estimate, std::optional<NanoUsd> budget, bool allowOver,
                                                   const QString &run) {
    Reserved reserved;
    const Holder holder = thisProcess();
    const Errors failed = transact(m_path, m_clock, m_alive, [&](QJsonObject &instances, const QString &month) {
        QJsonObject record = instances.contains(instance) ? instances.value(instance).toObject() : emptyMonth(month);
        reserved.now = spendOf(record);
        using Wide = __int128;
        if (budget && !allowOver && Wide(reserved.now.taken()) + Wide(estimate) > Wide(*budget))
            return;
        const QString token = QUuid::createUuid().toString(QUuid::WithoutBraces);
        QJsonObject reservations = record.value(QLatin1String("reservations")).toObject();
        QJsonObject held{{"nano", QString::number(estimate)}, {"pid", holder.pid}, {"started", holder.started}, {"at", isoTime(utcNow(m_clock))}};
        if (!run.isEmpty())
            held.insert(QStringLiteral("run"), run);
        reservations.insert(token, held);
        record.insert(QStringLiteral("reservations"), reservations);
        instances.insert(instance, record);
        reserved.granted = true;
        reserved.token = token;
        reserved.now = spendOf(record);
    });
    if (!failed.isEmpty())
        return failed;
    return reserved;
}

Result<bool> SpendLedger::settle(const QString &token, NanoUsd spent, int unknown) {
    bool found = false;
    const Errors failed = transact(m_path, m_clock, m_alive, [&](QJsonObject &instances, const QString &) {
        for (const QString &name : instances.keys()) {
            QJsonObject record = instances.value(name).toObject();
            QJsonObject reservations = record.value(QLatin1String("reservations")).toObject();
            if (!reservations.contains(token))
                continue;
            reservations.remove(token);
            record.insert(QStringLiteral("reservations"), reservations);
            record.insert(QStringLiteral("spent"), QString::number(added(nanoOf(record.value(QLatin1String("spent"))), std::max<NanoUsd>(0, spent))));
            if (unknown > 0)
                record.insert(QStringLiteral("unknown"), record.value(QLatin1String("unknown")).toInt() + unknown);
            instances.insert(name, record);
            found = true;
            return;
        }
    });
    if (!failed.isEmpty())
        return failed;
    return found;
}

} // namespace fugue
