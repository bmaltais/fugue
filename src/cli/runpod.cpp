// `fugue runpod status|start|stop|terminate|gpus|datacenters` (spec 13.1, 8.12, epic #735): the pod a `runpod` provider
// instance rents, from the command line. The work is engine/runpod.h's; this reads the options, asks before it spends money, and prints.

#include <QElapsedTimer>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QTextStream>
#include <QThread>

#include <cstdio>

#include <unistd.h>

#include "cli/commands.h"
#include "engine/pairing.h"
#include "engine/paths.h"
#include "engine/providers.h"
#include "engine/runpod.h"
#include "engine/sandbox.h"

namespace fugue::cli {

namespace {

bool onTerminal() { return isatty(STDIN_FILENO) && isatty(STDERR_FILENO); }

// The runpod instance the command is for: --provider <name>, else the first enabled one.
Result<ProviderInstance> chosenInstance(const Command &command) {
    const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providersPath());
    if (!loaded)
        return Result<ProviderInstance>(loaded.errors());
    QJsonArray names;
    for (const ProviderInstance &instance : loaded.value()) {
        if (instance.type != QLatin1String("runpod"))
            continue;
        names.append(instance.name);
        if (command.has("provider") ? instance.name == command.value("provider") : instance.enabled)
            return Result<ProviderInstance>(instance);
    }
    Error error = makeError(QStringLiteral("usage"),
                            command.has("provider") ? QStringLiteral("\"%1\" is not a runpod provider.").arg(command.value("provider")) : QStringLiteral("No RunPod provider is set up."),
                            QStringLiteral("Add one in Settings > Providers > Add a computer or service > Rent a GPU."));
    error.valid = names;
    return Result<ProviderInstance>(error);
}

// Waits for the one reply of an operation that answers through `done`.
Result<QJsonObject> wait(const std::function<void(RunPod::Done)> &call) {
    QEventLoop loop;
    std::optional<Result<QJsonObject>> got;
    call([&](const Result<QJsonObject> &outcome) {
        got = outcome;
        loop.quit();
    });
    if (!got)
        loop.exec();
    return *got;
}

QString minutes(double seconds) { return QStringLiteral("%1 min").arg(qint64(seconds) / 60); }

QString statusText(const QJsonObject &s) {
    const QString state = s.value("state").toString();
    if (state != QLatin1String("ready") && state != QLatin1String("starting")) {
        QString text = QStringLiteral("%1: no pod is running.").arg(s.value("instance").toString());
        if (!s.value("end_reason").toString().isEmpty())
            text += QStringLiteral(" The last one ended (%1) and cost %2.").arg(s.value("end_reason").toString(), moneyText(s.value("last_cost_usd").toDouble()));
        return text;
    }
    QString text = QStringLiteral("%1: %2 on %3, pod %4. %5 per hour, %6 so far, %7 up.")
                       .arg(s.value("instance").toString(), state, s.value("gpu").toString(), s.value("pod_id").toString(),
                            moneyText(s.value("price_per_hour").toDouble()), moneyText(s.value("cost_usd").toDouble()), minutes(s.value("elapsed_s").toDouble()));
    if (s.value("budget_usd").toDouble() > 0)
        text += QStringLiteral(" Budget %1.").arg(moneyText(s.value("budget_usd").toDouble()));
    if (s.contains(QLatin1String("idle_in_s")))
        text += QStringLiteral(" Ends after %1 more idle.").arg(minutes(s.value("idle_in_s").toDouble()));
    if (!s.value("helper_warning").toString().isEmpty())
        text += QStringLiteral(" WARNING: the pod may not end itself: %1. Stop it yourself when you are done.").arg(s.value("helper_warning").toString());
    return text;
}

// The pod's log on the terminal: its lines as they come, and a download's one line (RunPod::progressInPlace) rewritten in place on a
// terminal, a plain line each otherwise.
class PodLog {
public:
    PodLog(RunPod &pod, Context &context) : m_context(context), m_tty(isatty(STDERR_FILENO)) {
        // Through m_guard: the connections end with this object, so ~RunPod's last lines (it outlives this) reach nothing gone.
        QObject::connect(&pod, &RunPod::progress, &m_guard, [this](const QString &text) { line(text); });
        QObject::connect(&pod, &RunPod::progressInPlace, &m_guard, [this](const QString &text) { inPlace(text); });
    }
    ~PodLog() { endLine(); }
    PodLog(const PodLog &) = delete;
    PodLog &operator=(const PodLog &) = delete;

    void line(const QString &text) {
        endLine();
        m_context.log(text);
    }

private:
    void inPlace(const QString &text) {
        if (!m_tty)
            return m_context.log(text);
        const QByteArray bytes = '\r' + sandbox::printable(text, true).toUtf8() + "\x1b[K";
        std::fwrite(bytes.constData(), 1, size_t(bytes.size()), stderr);
        std::fflush(stderr);
        m_open = true;
    }
    void endLine() {
        if (!m_open)
            return;
        std::fputc('\n', stderr);
        std::fflush(stderr);
        m_open = false;
    }

    QObject m_guard;
    Context &m_context;
    bool m_tty = false;
    bool m_open = false; // the in-place line is on the screen with no line end yet
};

// The ONNX CUDA add-on a start (or a look at a ready pod) began in the background (#997). This process must not end before it does: ~RunPod
// stops its worker, and a CLI-started pod never got the add-on. So it waits, the log showing the download, and says how it went. The pod is
// Ready whatever happens here: a failed add-on is a warning with the way to try again, never a failed start and never a stopped pod.
// An install another Fugue on this computer runs on the pod (the window's, #997) is waited for the same way, up to the add-on's own cap, by
// reading the pod's record each second until that process lets go of the pod's install lock.
QString waitForAddon(RunPod &pod, const std::function<void(const QString &)> &say) {
    const std::shared_ptr<HostAddon> addon = pod.addon();
    if (addon->state() == HostAddon::State::Installing && !addon->elsewhere()) {
        QEventLoop loop;
        QObject::connect(&pod, &RunPod::addonSettled, &loop, &QEventLoop::quit);
        if (addon->state() == HostAddon::State::Installing && !addon->elsewhere())
            loop.exec();
    }
    pod.followRecord(); // this one's install found another's going (or the record moved on meanwhile)
    if (addon->elsewhere()) {
        say(QStringLiteral("Another Fugue on this computer is installing the ONNX CUDA add-on on this pod; waiting for it."));
        QElapsedTimer clock;
        clock.start();
        const qint64 limit = qint64(PairOptions().addonMaxSeconds + 120) * 1000;
        const QString waitedOn = addon->pod();
        while (addon->elsewhere() && clock.elapsed() < limit) {
            QThread::msleep(1000);
            pod.followRecord();
            if (addon->pod() != waitedOn) // the record moved on: another Fugue stopped that pod (and maybe started another)
                return QStringLiteral("Pod %1 was stopped or replaced by another Fugue while its ONNX CUDA add-on installed: `fugue runpod status` says what runs now.").arg(waitedOn);
        }
        if (addon->elsewhere())
            return QStringLiteral("The ONNX CUDA add-on is still being installed on this pod by another Fugue; try again in a few minutes.");
    }
    switch (addon->state()) {
    case HostAddon::State::Installed:
        return QStringLiteral("The ONNX CUDA add-on is installed: ONNX steps (remove background, depth, find, ...) use the pod's GPU.");
    case HostAddon::State::Failed:
    case HostAddon::State::Skipped:
        if (addon->offerable())
            return QStringLiteral("WARNING: the ONNX CUDA add-on did not install (%1). The pod is up and ready, and still bills; its ONNX steps run on the processor "
                                  "(device cuda fails) until the add-on is there. Run `fugue runpod start` again to try again.")
                .arg(addon->reason());
        return QStringLiteral("The ONNX CUDA add-on cannot run on this pod (%1): its ONNX steps run on the processor.").arg(addon->reason());
    default:
        return {};
    }
}

Reply answer(const Result<QJsonObject> &result) {
    if (!result)
        return Reply::failure(result.errors());
    return Reply::success(result.value(), statusText(result.value()));
}

} // namespace

Reply runpodStatus(const Command &command, Context &context) {
    const Result<ProviderInstance> instance = chosenInstance(command);
    if (!instance)
        return Reply::failure(instance.errors());
    RunPod pod(instance.value());
    // Whoever looks also keeps the rules: a pod that was left idle or over its budget is ended now, one RunPod lost is forgotten.
    wait([&](RunPod::Done done) { pod.refresh(done); });
    QString reaped;
    QEventLoop loop;
    pod.reap([&](const QString &reason) {
        reaped = reason;
        loop.quit();
    });
    loop.exec();
    if (!reaped.isEmpty())
        context.log(QStringLiteral("The pod was ended (%1).").arg(reaped));
    QJsonObject status = pod.status();
    QString text = statusText(status);
    if (!status.value("state_problem").toString().isEmpty())
        text += QStringLiteral("\n") + status.value("state_problem").toString();
    // Pods on the account that nothing here records (a start that was cut short): listed, to end with `terminate --pod <id>`.
    const Result<QJsonObject> strays = wait([&](RunPod::Done done) { pod.strays(done); });
    if (strays) {
        status.insert("strays", strays->value("pods"));
        for (const QJsonValue &item : strays->value("pods").toArray())
            text += QStringLiteral("\nStray pod %1 (%2, %3): `fugue runpod terminate --pod %1` ends it.").arg(item.toObject().value("id").toString(), item.toObject().value("name").toString(), item.toObject().value("status").toString());
    }
    return Reply::success(status, text);
}

namespace {
// The data centers of an instance's account, waited for.
Result<QList<RunPodDataCenter>> waitDataCenters(RunPod &pod) {
    QEventLoop loop;
    std::optional<Result<QList<RunPodDataCenter>>> got;
    pod.dataCenters([&](const Result<QList<RunPodDataCenter>> &list) {
        got = list;
        loop.quit();
    });
    if (!got)
        loop.exec();
    return *got;
}
} // namespace

Reply runpodGpus(const Command &command, Context &) {
    const Result<ProviderInstance> instance = chosenInstance(command);
    if (!instance)
        return Reply::failure(instance.errors());
    RunPod pod(instance.value());
    QEventLoop loop;
    std::optional<Result<QList<RunPodGpu>>> got;
    pod.gpus([&](const Result<QList<RunPodGpu>> &list) {
        got = list;
        loop.quit();
    });
    if (!got)
        loop.exec();
    if (!*got)
        return Reply::failure(got->errors());
    // With a data center set, the availability is that data center's stock (a start there skips what has none).
    const RunPodSettings settings = RunPodSettings::fromInstance(instance.value());
    QList<RunPodGpu> list = got->value();
    QString note;
    if (!settings.dataCenter.isEmpty()) {
        const Result<QList<RunPodDataCenter>> centers = waitDataCenters(pod);
        const RunPodDataCenter *dc = centers ? findDataCenter(centers.value(), settings.dataCenter) : nullptr;
        if (!centers)
            note = QStringLiteral("RunPod did not give the data centers (%1): the availability is the global one.").arg(centers.errors().first().message);
        else if (dc)
            list = gpusAt(list, dc);
        else
            note = QStringLiteral("RunPod lists no data center %1: the availability is the global one.").arg(settings.dataCenter);
    }
    QJsonArray gpus;
    QStringList lines;
    for (const RunPodGpu &gpu : list) {
        gpus.append(QJsonObject{{"id", gpu.id}, {"name", gpu.name}, {"memory_gb", gpu.memoryGb}, {"price_per_hour", gpu.pricePerHour}, {"availability", gpu.availability}});
        lines << QStringLiteral("%1  %2 GB  %3/h  %4").arg(gpu.id, -32).arg(gpu.memoryGb, 3).arg(moneyText(gpu.pricePerHour), 7).arg(gpu.availability);
    }
    if (!note.isEmpty())
        lines << note;
    return Reply::success(QJsonObject{{"gpus", gpus}, {"cloud", settings.cloud}, {"datacenter", settings.dataCenter}}, lines.join(QLatin1Char('\n')));
}

// `runpod datacenters`: the valid ids for the provider's `datacenter`, with name, region, whether network volumes live there, and the stock of
// the GPUs the provider lists (all GPUs when it lists none: the count offered).
Reply runpodDataCenters(const Command &command, Context &) {
    const Result<ProviderInstance> instance = chosenInstance(command);
    if (!instance)
        return Reply::failure(instance.errors());
    RunPod pod(instance.value());
    const Result<QList<RunPodDataCenter>> centers = waitDataCenters(pod);
    if (!centers)
        return Reply::failure(centers.errors());
    const RunPodSettings settings = RunPodSettings::fromInstance(instance.value());
    QJsonArray list;
    QStringList lines;
    for (const RunPodDataCenter &dc : centers.value()) {
        QJsonObject stock;
        QStringList words;
        for (const QString &id : settings.gpus) {
            const QString level = dc.stockOf(id);
            stock.insert(id, level);
            words << QStringLiteral("%1 %2").arg(id, level.isEmpty() ? QStringLiteral("?") : level);
        }
        QJsonArray offered;
        for (const RunPodGpuStock &gpu : dc.gpus)
            offered.append(QJsonObject{{"id", gpu.id}, {"name", gpu.name}, {"availability", gpu.availability}});
        list.append(QJsonObject{{"id", dc.id}, {"name", dc.name}, {"region", dc.region}, {"compliance", QJsonArray::fromStringList(dc.compliance)},
                                {"network_volume_types", QJsonArray::fromStringList(dc.networkVolumeTypes)}, {"global_network", dc.globalNetwork},
                                {"stock", stock}, {"gpus", offered}, {"selected", dc.id.compare(settings.dataCenter, Qt::CaseInsensitive) == 0}});
        lines << QStringLiteral("%1%2  %3  %4  %5  %6")
                     .arg(dc.id.compare(settings.dataCenter, Qt::CaseInsensitive) == 0 ? QStringLiteral("* ") : QStringLiteral("  "), dc.id.leftJustified(10), (dc.name.compare(dc.id, Qt::CaseInsensitive) == 0 ? QString() : dc.name).leftJustified(20), dc.regionText().leftJustified(14),
                          dc.supportsVolumes() ? QStringLiteral("volumes") : QStringLiteral("no volumes"), words.isEmpty() ? QStringLiteral("%1 GPU types").arg(dc.gpus.size()) : words.join(QStringLiteral(", ")));
    }
    if (!settings.dataCenter.isEmpty() && !findDataCenter(centers.value(), settings.dataCenter))
        lines << QStringLiteral("RunPod lists no data center %1 (the provider's setting).").arg(settings.dataCenter);
    return Reply::success(QJsonObject{{"datacenters", list}, {"datacenter", settings.dataCenter}, {"gpus", QJsonArray::fromStringList(settings.gpus)}}, lines.join(QLatin1Char('\n')));
}

Reply runpodStart(const Command &command, Context &context) {
    const Result<ProviderInstance> instance = chosenInstance(command);
    if (!instance)
        return Reply::failure(instance.errors());
    RunPod pod(instance.value());
    if (const QString state = pod.status().value("state").toString(); state == QLatin1String("ready") || state == QLatin1String("starting")) {
        // One is recorded: ask RunPod first, because a pod that ended itself (its watchdog) must not be reported as running.
        wait([&](RunPod::Done done) { pod.refresh(done); });
        const QString now = pod.status().value("state").toString();
        if (now == QLatin1String("starting"))
            return Reply::success(pod.status(), statusText(pod.status())); // one is there: nothing is spent by asking again
        if (now == QLatin1String("ready")) {
            // A ready pod is not rented again, but it may lack the ONNX CUDA add-on (its install failed, or the process that started it ended
            // first): it is put on now, at no new rent. One known to be there, or known to be unusable, is not looked at again.
            const HostAddon::State addon = pod.addon()->state();
            if (addon == HostAddon::State::Installed || (addon == HostAddon::State::Skipped && !pod.addon()->offerable()))
                return Reply::success(pod.status(), statusText(pod.status()));
            // The pod is up whatever happens to the add-on: a failed look is a warning, and the answer is still the pod's status.
            PodLog log(pod, context);
            const Result<QJsonObject> looked = wait([&](RunPod::Done done) { pod.installAddon(done); });
            if (!looked) {
                const Error why = looked.errors().first();
                log.line(QStringLiteral("WARNING: %1%2 Its ONNX steps run on the processor (device cuda fails).").arg(why.message, why.hint.isEmpty() ? QString() : QLatin1Char(' ') + why.hint));
            } else if (const QString outcome = waitForAddon(pod, [&log](const QString &line) { log.line(line); }); !outcome.isEmpty()) {
                log.line(outcome);
            }
            return Reply::success(pod.status(), statusText(pod.status()));
        }
    }
    // Starting costs money: every GPU it may use in order with its price from the catalog as it is now, the credit rule and the budget,
    // then a person's yes. No flag answers for the person (13.6), and nothing remembers the yes.
    QEventLoop loop;
    std::optional<Result<RunPodQuote>> quoted;
    pod.quote([&](const Result<RunPodQuote> &quote) {
        quoted = quote;
        loop.quit();
    });
    if (!quoted)
        loop.exec();
    if (!*quoted)
        return Reply::failure(quoted->errors());
    const RunPodSettings settings = RunPodSettings::fromInstance(instance.value());
    const QString notice = QStringLiteral("%1: %2").arg(instance->name, (*quoted)->text);
    if (!onTerminal()) {
        Error error = makeError(QStringLiteral("needs_confirmation"), QStringLiteral("Starting a RunPod pod costs money and needs a person to agree, and there is no terminal to ask on."),
                                QStringLiteral("%1 Run the same command in a terminal; no flag answers for the person.").arg(notice));
        return Reply::failure(error);
    }
    QTextStream err(stderr);
    err << notice << "\nStart it? [y/N] ";
    err.flush();
    const QString line = QTextStream(stdin).readLine().trimmed().toLower();
    if (line != QLatin1String("y") && line != QLatin1String("yes"))
        return Reply::failure(makeError(QStringLiteral("cancelled"), QStringLiteral("Nothing was started.")));
    PodLog log(pod, context);
    const Result<QJsonObject> started = wait([&](RunPod::Done done) { pod.start(done, quoted->value()); });
    if (!started)
        return answer(started);
    // Before the add-on's wait: a Ctrl-C during the download must not hide that the pod bills.
    log.line(QStringLiteral("The pod bills until it is stopped. An open Fugue window (or `fugue runpod status`) ends it after %1 idle minutes, and a watchdog on the pod ends it that long after the last Fugue connection closes. Run `fugue runpod stop` when you are done.").arg(settings.idleMinutes));
    if (const QString outcome = waitForAddon(pod, [&log](const QString &line) { log.line(line); }); !outcome.isEmpty())
        log.line(outcome);
    return answer(Result<QJsonObject>(pod.status()));
}

Reply runpodStop(const Command &command, Context &context) {
    const Result<ProviderInstance> instance = chosenInstance(command);
    if (!instance)
        return Reply::failure(instance.errors());
    RunPod pod(instance.value());
    QObject::connect(&pod, &RunPod::progress, [&context](const QString &text) { context.log(text); });
    if (command.has("pod"))
        return answer(wait([&](RunPod::Done done) { pod.terminateId(command.value("pod"), done); }));
    return answer(wait([&](RunPod::Done done) { command.name == QLatin1String("runpod.terminate") ? pod.terminate(done) : pod.stop(done); }));
}

} // namespace fugue::cli
