#include "photocraft/photocraft_places.h"

#include <algorithm>
#include <cmath>

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QProcessEnvironment>

namespace fugue::photocraft {

namespace {

// `object[key]` as a string, a number or a bool, with a plain reason when it is there and of another type.
bool text(const QJsonObject &object, const char *key, QString *into, QString *why, bool required = false) {
    const QJsonValue value = object.value(QLatin1String(key));
    if (value.isUndefined() || value.isNull()) {
        if (required && why)
            *why = QStringLiteral("a place has no \"%1\"").arg(QLatin1String(key));
        return !required;
    }
    if (!value.isString()) {
        if (why)
            *why = QStringLiteral("\"%1\" is not text").arg(QLatin1String(key));
        return false;
    }
    *into = value.toString();
    return true;
}

bool number(const QJsonObject &object, const char *key, double *into, QString *why) {
    const QJsonValue value = object.value(QLatin1String(key));
    if (value.isUndefined() || value.isNull())
        return true;
    if (!value.isDouble()) {
        if (why)
            *why = QStringLiteral("\"%1\" is not a number").arg(QLatin1String(key));
        return false;
    }
    *into = value.toDouble();
    return true;
}

bool flag(const QJsonObject &object, const char *key, bool *into, QString *why) {
    const QJsonValue value = object.value(QLatin1String(key));
    if (value.isUndefined() || value.isNull())
        return true;
    if (!value.isBool()) {
        if (why)
            *why = QStringLiteral("\"%1\" is not true or false").arg(QLatin1String(key));
        return false;
    }
    *into = value.toBool();
    return true;
}

QStringList strings(const QJsonValue &value) {
    QStringList out;
    for (const QJsonValue &item : value.toArray())
        if (item.isString())
            out << item.toString();
    return out;
}

bool parseModels(const QJsonObject &json, PlaceModels *models, QString *why) {
    double total = 0, missing = 0, here = 0, fetchable = 0, unknown = 0;
    if (!number(json, "total", &total, why) || !number(json, "missing", &missing, why) || !number(json, "missing_here", &here, why) ||
        !number(json, "fetchable", &fetchable, why) || !number(json, "size_bytes", &models->sizeBytes, why) || !number(json, "unknown_sizes", &unknown, why))
        return false;
    models->total = int(total);
    models->missing = int(missing);
    models->missingHere = int(here);
    models->fetchable = int(fetchable);
    models->unknownSizes = int(unknown);
    models->licenses = strings(json.value(QStringLiteral("licenses")));
    models->problems = strings(json.value(QStringLiteral("problems")));
    const QJsonValue files = json.value(QStringLiteral("host_files")); // an older Fugue says none
    if (!files.isUndefined() && !files.isNull()) {
        if (!files.isArray()) {
            if (why)
                *why = QStringLiteral("\"host_files\" is not a list");
            return false;
        }
        for (const QJsonValue &row : files.toArray()) {
            HostFile file;
            if (!row.isObject() || !text(row.toObject(), "model", &file.model, why, true) || !text(row.toObject(), "file", &file.file, why, true) ||
                !number(row.toObject(), "size", &file.size, why)) {
                if (why && why->isEmpty())
                    *why = QStringLiteral("a host file is not an object");
                return false;
            }
            models->hostFiles.append(file);
        }
    }
    return true;
}

bool parseBudget(const QJsonObject &json, PlaceBudget *figure, QString *why) {
    double percent = 0;
    if (!text(json, "instance", &figure->instance, why, true) || !text(json, "state", &figure->state, why, true) ||
        !number(json, "budget_usd", &figure->budgetUsd, why) || !number(json, "estimate_usd", &figure->estimateUsd, why) ||
        !number(json, "remaining_usd", &figure->remainingUsd, why) || !flag(json, "at_least", &figure->atLeast, why) || !number(json, "percent", &percent, why))
        return false;
    double spent = 0, reserved = 0;
    if (!number(json, "spent_usd", &spent, why) || !number(json, "reserved_usd", &reserved, why))
        return false;
    figure->spentUsd = spent + reserved;
    figure->percent = int(percent);
    return true;
}

} // namespace

std::optional<PlaceList> parsePlaces(const QByteArray &output, QString *why) {
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(output, &error);
    const auto fail = [&](const QString &reason) -> std::optional<PlaceList> {
        if (why)
            *why = reason;
        return std::nullopt;
    };
    if (!document.isObject())
        return fail(output.trimmed().isEmpty() ? QStringLiteral("Fugue said nothing") : QStringLiteral("what Fugue said is not JSON"));
    const QJsonObject root = document.object();
    if (!root.value(QStringLiteral("ok")).toBool()) {
        const QJsonObject first = root.value(QStringLiteral("errors")).toArray().at(0).toObject();
        const QString message = first.value(QStringLiteral("message")).toString();
        return fail(message.isEmpty() ? QStringLiteral("Fugue refused") : message);
    }
    const QJsonObject data = root.value(QStringLiteral("data")).toObject();
    const QJsonValue rows = data.value(QStringLiteral("places"));
    if (!rows.isArray())
        return fail(QStringLiteral("no list of places"));
    PlaceList list;
    list.action = data.value(QStringLiteral("action")).toString();
    QString problem;
    for (const QJsonValue &row : rows.toArray()) {
        if (!row.isObject())
            return fail(QStringLiteral("a place is not an object"));
        const QJsonObject json = row.toObject();
        Place place;
        if (!json.contains(QStringLiteral("name")) || !json.value(QStringLiteral("name")).isString())
            return fail(QStringLiteral("a place has no name"));
        place.name = json.value(QStringLiteral("name")).toString();
        if (!text(json, "kind", &place.kind, &problem, true) || !text(json, "state", &place.state, &problem, true) ||
            !text(json, "reason", &place.reason, &problem) || !text(json, "default", &place.defaultPlace, &problem) || !text(json, "default_by", &place.defaultBy, &problem) || !flag(json, "billed", &place.billed, &problem) ||
            !flag(json, "off_machine", &place.offMachine, &problem) || !flag(json, "allowed", &place.allowed, &problem))
            return fail(problem);
        if (json.contains(QStringLiteral("models"))) {
            PlaceModels models;
            if (!json.value(QStringLiteral("models")).isObject() || !parseModels(json.value(QStringLiteral("models")).toObject(), &models, &problem))
                return fail(problem.isEmpty() ? QStringLiteral("a place's models are not an object") : problem);
            place.models = models;
        }
        if (json.contains(QStringLiteral("cost"))) {
            const QJsonObject cost = json.value(QStringLiteral("cost")).toObject();
            place.costKind = cost.value(QStringLiteral("kind")).toString();
            place.costAmount = cost.value(QStringLiteral("amount")).toString();
        }
        for (const QJsonValue &figure : json.value(QStringLiteral("budget")).toArray()) {
            PlaceBudget budget;
            if (!figure.isObject() || !parseBudget(figure.toObject(), &budget, &problem))
                return fail(problem.isEmpty() ? QStringLiteral("a budget is not an object") : problem);
            place.budget.append(budget);
        }
        list.places.append(place);
    }
    return list;
}

} // namespace fugue::photocraft

namespace fugue {

using namespace photocraft;

namespace {

// Dollars as the window writes them: cents, and a third decimal under ten cents.
QString usd(double amount) {
    if (amount <= 0)
        return QStringLiteral("$0");
    return amount < 0.1 ? QStringLiteral("$%1").arg(amount, 0, 'f', 3) : QStringLiteral("$%1").arg(amount, 0, 'f', 2);
}

QString sizeText(double bytes) {
    const double gb = bytes / 1e9;
    return gb >= 1 ? QStringLiteral("%1 GB").arg(gb, 0, 'f', 1) : QStringLiteral("%1 MB").arg(std::max<qint64>(1, qint64(std::llround(bytes / 1e6))));
}

// How big a host's own file is, as the window says it ("4.3 GB"); a size the host does not say is said so.
QString fileSizeText(double bytes) { return bytes > 0 ? sizeText(bytes) : QCoreApplication::translate("fugue::PhotoCraftPlaces", "size unknown"); }

const Place &automatic() {
    static const Place place{{}, QStringLiteral("auto"), QStringLiteral("unknown"), {}, false, false, true, std::nullopt, {}, {}, {}, {}, {}};
    return place;
}

} // namespace

PhotoCraftPlaces::PhotoCraftPlaces(QObject *parent) : QObject(parent) {
    m_limit.setSingleShot(true);
    m_limit.setInterval(kLimitMs);
    connect(&m_limit, &QTimer::timeout, this, [this] {
        if (!m_process)
            return;
        QProcess *late = m_process;
        m_process = nullptr;
        late->disconnect(this);
        late->kill();
        late->deleteLater();
        m_problem = tr("Fugue did not say where this can run in %n seconds.", "", kLimitMs / 1000);
        emit changed();
    });
    m_every.setInterval(kEveryMs);
    connect(&m_every, &QTimer::timeout, this, [this] {
        if (!m_busy)
            request();
    });
}

PhotoCraftPlaces::~PhotoCraftPlaces() {
    if (m_process) {
        m_process->disconnect(this);
        m_process->kill();
        m_process->waitForFinished(1000);
    }
}

void PhotoCraftPlaces::setAction(const QString &fugueAction, const QStringList &sets) {
    if (fugueAction == m_action && sets == m_sets)
        return;
    if (fugueAction != m_action) {
        m_list = {};
        m_listSets.clear();
    }
    m_action = fugueAction;
    m_sets = sets;
    m_problem.clear();
    request();
    emit changed();
}

void PhotoCraftPlaces::setActive(bool active) {
    if (active == m_active)
        return;
    m_active = active;
    if (active) {
        m_every.start();
        request();
    } else {
        m_every.stop();
    }
}

void PhotoCraftPlaces::refresh() { request(); }

void PhotoCraftPlaces::request() {
    if (m_program.isEmpty() || m_action.isEmpty() || !m_active)
        return;
    if (m_process) { // one question at a time: the answer to this one is asked again
        m_again = true;
        return;
    }
    m_again = false;
    auto *process = new QProcess(this);
    process->setStandardInputFile(QProcess::nullDevice());
    process->setProgram(m_program);
    QStringList arguments{QStringLiteral("canvas"), QStringLiteral("places"), m_action};
    for (const QString &set : std::as_const(m_sets))
        arguments << QStringLiteral("--set") << set;
    process->setArguments(arguments << QStringLiteral("--json"));
    connect(process, &QProcess::finished, this, [this, process, sets = m_sets](int code, QProcess::ExitStatus how) {
        if (process == m_process)
            end(sets, code, how);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart || process != m_process)
            return;
        m_process = nullptr;
        m_limit.stop();
        m_problem = tr("Fugue could not be asked where this can run: %1").arg(process->errorString());
        process->deleteLater();
        emit changed();
    });
    m_process = process;
    m_limit.start();
    process->start();
}

void PhotoCraftPlaces::end(const QStringList &sets, int exitCode, QProcess::ExitStatus how) {
    QProcess *process = m_process;
    m_process = nullptr;
    m_limit.stop();
    const QByteArray output = process->readAllStandardOutput();
    process->deleteLater();
    QString why;
    const std::optional<PlaceList> read = how == QProcess::NormalExit || exitCode == 0 ? parsePlaces(output, &why) : std::nullopt;
    if (!read && why.isEmpty())
        why = tr("Fugue stopped.");
    if (read && read->action == m_action && sets == m_sets) {
        m_list = *read;
        m_listSets = sets;
        m_problem.clear();
    } else if (!read) {
        m_problem = why;
    }
    emit changed();
    if (m_again)
        request();
}

const Place &PhotoCraftPlaces::chosen() const {
    for (const Place &place : m_list.places)
        if (place.value() == m_wanted)
            return place;
    return automatic();
}

const Place &PhotoCraftPlaces::runsOn() const {
    const Place &place = chosen();
    if (place.kind == QLatin1String("auto") && !place.defaultPlace.isEmpty())
        for (const Place &each : m_list.places)
            if (each.value() == place.defaultPlace)
                return each;
    return place;
}

void PhotoCraftPlaces::select(const QString &value) {
    if (value == m_wanted)
        return;
    m_wanted = value;
    m_question.clear();
    m_asked = {};
    emit changed();
}

bool PhotoCraftPlaces::shown() const {
    return std::any_of(m_list.places.cbegin(), m_list.places.cend(), [](const Place &place) { return place.away() || place.kind == QLatin1String("cloud"); });
}

QString PhotoCraftPlaces::placeText(const Place &place) const {
    if (place.kind == QLatin1String("auto")) {
        if (place.defaultPlace.isEmpty())
            return tr("Automatic");
        const QString where = place.defaultPlace == QLatin1String("local") ? tr("This computer") : place.defaultPlace;
        return place.defaultBy == QLatin1String("action") ? tr("%1 (the action's choice)").arg(where) : tr("%1 (your default)").arg(where);
    }
    if (place.kind == QLatin1String("local"))
        return tr("This computer");
    return place.name;
}

QVariantList PhotoCraftPlaces::options() const {
    QVariantList out;
    for (const Place &place : m_list.places)
        out.append(QVariantMap{{"value", place.value()}, {"text", placeText(place)}});
    return out;
}

QStringList PhotoCraftPlaces::sentences() const {
    const Place &place = runsOn();
    const QString name = placeText(place);
    QStringList out;
    if (place.state == QLatin1String("not_running")) {
        out << tr("%1 has no pod up. Start it first (Settings > Providers, or `fugue runpod start`).").arg(name);
    } else if (place.state == QLatin1String("no_helper") || (place.kind == QLatin1String("auto") && !place.reason.isEmpty())) {
        out << (place.reason.isEmpty() ? tr("This computer has no Fugue helper installed.") : place.reason); // where Automatic goes, and why
    } else if (place.state == QLatin1String("not_answering")) {
        out << tr("%1 is not answering.").arg(name);
        if (!place.reason.isEmpty())
            out << (place.reason.size() > 200 ? place.reason.left(200) + QChar(0x2026) : place.reason);
    } else if (place.away() && place.state == QLatin1String("ready") && place.models) {
        const PlaceModels &models = *place.models;
        const QString label = m_label.isEmpty() ? tr("this action") : m_label;
        if (!models.problems.isEmpty()) {
            out << models.problems.first();
        } else if (models.missing > models.fetchable + models.hostFiles.size()) {
            out << tr("%1 does not have %n of the models for %2, and cannot get all of them itself. Put them there, or run somewhere else.", "", models.missing)
                       .arg(name, label);
        } else if (models.missing > 0) {
            if (models.fetchable > 0) {
                out << tr("%1 does not have %n of the models for %2: %3. Generate gets them there first, from where they come from.", "", models.fetchable)
                           .arg(name, label, models.unknownSizes > 0 ? tr("size unknown") : sizeText(models.sizeBytes));
                out << (models.licenses.isEmpty() ? tr("License not stated.") : tr("License: %1.").arg(models.licenses.join(QStringLiteral(", "))));
            }
            for (const HostFile &file : models.hostFiles) // Fugue's window asks it as "Use it?" at Generate; the line says it is coming
                out << tr("%1 has a file named %2 (%3), not known to be the workflow's. Generate asks whether to use it.").arg(name, file.file, fileSizeText(file.size));
        } else if (models.missingHere == 0) {
            out << tr("%1 has the models for %2.").arg(name, label);
        }
    }
    if (place.billed)
        out << tr("RunPod bills while its pod is up.");
    if (place.offMachine)
        out << tr("Sends your picture and words to %1.").arg(name);
    const QString amount = place.costAmount;
    if (place.costKind == QLatin1String("exact") && !amount.isEmpty())
        out << tr("This run costs %1.").arg(amount);
    else if (place.costKind == QLatin1String("about") && !amount.isEmpty())
        out << tr("This run costs about %1.").arg(amount);
    else if (place.costKind == QLatin1String("at_least") && !amount.isEmpty())
        out << tr("This run costs at least %1.").arg(amount);
    else if (place.costKind == QLatin1String("unknown"))
        out << tr("No price is known for this run.");
    for (const PlaceBudget &figure : place.budget)
        if (figure.state == QLatin1String("ok") || figure.state == QLatin1String("near"))
            out << tr("%1 has used %2 of its %3 for the month; this run takes it to %4%.")
                       .arg(figure.instance, usd(figure.spentUsd), usd(figure.budgetUsd)).arg(figure.percent);
    return out;
}

QString PhotoCraftPlaces::line() const { return shown() ? sentences().join(QLatin1Char(' ')) : QString(); }

QString PhotoCraftPlaces::tone() const {
    const Place &place = runsOn();
    if (!shown())
        return {};
    if (place.state == QLatin1String("not_running") || place.state == QLatin1String("not_answering") || place.state == QLatin1String("no_helper"))
        return QStringLiteral("error");
    if (place.models && (!place.models->problems.isEmpty() || place.models->missing > place.models->fetchable + place.models->hostFiles.size()))
        return QStringLiteral("error");
    for (const PlaceBudget &figure : place.budget)
        if (figure.state != QLatin1String("ok"))
            return QStringLiteral("warn");
    if (place.models && place.models->missing > 0)
        return QStringLiteral("warn");
    return {};
}

bool PhotoCraftPlaces::fetchesOnRun() const {
    const Place &place = runsOn();
    return place.away() && place.state == QLatin1String("ready") && place.models && place.models->fetchable > 0 &&
           place.models->fetchable + place.models->hostFiles.size() >= place.models->missing;
}

QString PhotoCraftPlaces::blocker() const {
    // Automatic with a default is a place too: its lines and questions are that place's.
    if (m_process && (m_wanted != QLatin1String("auto") || !chosen().defaultPlace.isEmpty()) && (m_list.action != m_action || m_listSets != m_sets))
        return tr("Fugue is checking where this can run."); // the place chosen is not yet known for this action or model
    const Place &place = runsOn();
    if (!shown())
        return {};
    if (place.state == QLatin1String("not_running"))
        return tr("%1 has no pod up.").arg(placeText(place));
    if (place.state == QLatin1String("not_answering"))
        return tr("%1 is not answering.").arg(placeText(place));
    if (place.state == QLatin1String("no_helper"))
        return tr("This computer has no Fugue helper.");
    if (place.away() && place.models && place.models->missing > place.models->fetchable + place.models->hostFiles.size())
        return tr("%1 lacks models it cannot get.").arg(placeText(place));
    if (place.away() && place.models && !place.models->problems.isEmpty())
        return place.models->problems.first();
    return {};
}

bool PhotoCraftPlaces::localModelsMatter() const {
    const Place &place = runsOn();
    if (!place.away() || place.state != QLatin1String("ready") || !place.models)
        return place.kind != QLatin1String("cloud"); // a service runs no model of this computer's
    return place.models->missingHere > 0;
}

bool PhotoCraftPlaces::Consent::covers(const Consent &needed) const {
    const auto all = [](const QStringList &have, const QStringList &want) {
        return std::all_of(want.cbegin(), want.cend(), [&](const QString &name) { return have.contains(name); });
    };
    return all(allowRemote, needed.allowRemote) && all(overBudget, needed.overBudget) && all(hostFiles, needed.hostFiles);
}

PhotoCraftPlaces::Consent PhotoCraftPlaces::needed() const {
    const Place &place = runsOn();
    Consent out;
    if (place.offMachine && !place.allowed)
        out.allowRemote << place.name;
    for (const PlaceBudget &figure : place.budget)
        if ((figure.state == QLatin1String("over") || figure.state == QLatin1String("unpriced")) && !out.overBudget.contains(figure.instance))
            out.overBudget << figure.instance;
    if (place.away() && place.models)
        for (const HostFile &file : place.models->hostFiles)
            if (!out.hostFiles.contains(file.file))
                out.hostFiles << file.file;
    return out;
}

QStringList PhotoCraftPlaces::arguments() {
    const Place &place = chosen();
    QStringList out;
    if (place.kind == QLatin1String("local"))
        out << QStringLiteral("--on") << QStringLiteral("local");
    else if (place.away())
        out << QStringLiteral("--on") << place.name;
    else if (place.kind == QLatin1String("cloud"))
        out << QStringLiteral("--provider") << place.name;
    if (const Place &target = runsOn(); target.away() && target.models && target.models->fetchable > 0)
        out << QStringLiteral("--fetch-missing");
    // Only what the person said yes to in the question just answered, never a kept or a guessed yes.
    if (!m_granted.hostFiles.isEmpty())
        out << QStringLiteral("--use-host-files"); // the host's own files that were asked about, for this run
    for (const QString &name : std::as_const(m_granted.allowRemote))
        out << QStringLiteral("--allow-remote") << name;
    for (const QString &name : std::as_const(m_granted.overBudget))
        out << QStringLiteral("--over-budget") << name;
    m_granted = {}; // the yes was for this run
    return out;
}

bool PhotoCraftPlaces::mustAsk(const QString &actionLabel) {
    m_label = actionLabel;
    const Place &place = runsOn();
    const Consent need = needed();
    if (need.isEmpty() || m_granted.covers(need))
        return false;
    // Everything the run needs a yes for is in one question: a yes to a budget is never also a silent yes to sending the picture.
    QVariantList lines;
    QStringList advice;
    QString title;
    for (const PlaceBudget &figure : place.budget) {
        if (!need.overBudget.contains(figure.instance) || (figure.state != QLatin1String("over") && figure.state != QLatin1String("unpriced")))
            continue;
        const bool over = figure.state == QLatin1String("over");
        if (title.isEmpty())
            title = over ? tr("This run would go past a monthly budget") : tr("This run has a job nobody can price");
        lines.append(over ? tr("%1: this run costs %2%3, and %4 of the month's %5 is spent or held.")
                                .arg(figure.instance, figure.atLeast ? tr("at least ") : QString(), usd(figure.estimateUsd), usd(figure.spentUsd), usd(figure.budgetUsd))
                          : tr("%1 has a monthly budget of %2 and no price for a job of this run, so the run cannot be kept to it.")
                                .arg(figure.instance, usd(figure.budgetUsd)));
    }
    if (!lines.isEmpty())
        advice << tr("Fugue starts no paid job past a budget unless you say so; the budget stays as it is.");
    if (!need.allowRemote.isEmpty()) {
        if (title.isEmpty())
            title = tr("Send your picture to %1?").arg(place.name);
        lines.append(tr("%1 would send your picture and words to %2, which is not on this computer.").arg(actionLabel.isEmpty() ? tr("This action") : actionLabel, place.name));
        advice << tr("Fugue sends nothing off this computer unless you say so.");
    }
    if (!need.hostFiles.isEmpty() && place.models) { // the window's own question for a host's file of the model's name, in its words
        if (title.isEmpty())
            title = tr("Use the files %1 has?").arg(place.name);
        for (const HostFile &file : place.models->hostFiles)
            if (need.hostFiles.contains(file.file))
                lines.append(tr("%1 has a file named %2 (%3). Use it?").arg(place.name, file.file, fileSizeText(file.size)));
        advice << tr("The run reads the host's file, and its nodes say it is not the workflow's own.");
    }
    advice << tr("This yes is for this run only; the next one asks again.");
    m_asked = need;
    m_question = QVariantMap{{"title", title}, {"lines", lines}, {"advice", advice.join(QLatin1Char(' '))},
                             {"yes", !need.allowRemote.isEmpty() ? tr("Send and run") : !need.overBudget.isEmpty() ? tr("Run anyway") : tr("Use and run")}};
    emit changed();
    return true;
}

void PhotoCraftPlaces::answer(bool yes) {
    if (m_question.isEmpty())
        return;
    m_question.clear();
    m_granted = yes ? m_asked : Consent();
    m_asked = {};
    emit changed();
    emit answered(yes); // the panel starts the run again at once, and that run reads the yes
    m_granted = {};     // a run that could not start keeps no yes for a later one
}

} // namespace fugue
