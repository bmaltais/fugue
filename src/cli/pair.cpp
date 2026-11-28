// `fugue pair <ssh-host> [...]` (spec 8.7, 13.1, epic #735): sets a paired host's helper up over ssh. The work is in
// engine/pairing.h; this is the terminal side: the options, the one question, the progress and the check at the end.

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>

#include "cli/canvas_run.h"
#include "cli/commands.h"
#include "cli/terminal.h"
#include "engine/host_models.h"
#include "engine/pairing.h"
#include "engine/providers.h"

namespace fugue::cli {

namespace {

// A checkout this binary runs from (build/fugue in it): the sources --build copies to the host.
QString sourceCheckout() {
    QDir dir(QCoreApplication::applicationDirPath());
    for (int up = 0; up < 6; ++up) {
        if (QFileInfo::exists(dir.filePath(QStringLiteral("helper/CMakeLists.txt"))) && QFileInfo::exists(dir.filePath(QStringLiteral("bin/build-helper"))))
            return dir.absolutePath();
        if (!dir.cdUp())
            break;
    }
    return {};
}

QString indented(const QString &text) {
    QStringList lines = text.split(QLatin1Char('\n'));
    while (!lines.isEmpty() && lines.last().isEmpty())
        lines.removeLast();
    for (QString &line : lines)
        line = QStringLiteral("      ") + line;
    return lines.join(QLatin1Char('\n'));
}

QString planText(const PairPlan &plan, const QString &host) {
    QStringList lines;
    lines << QStringLiteral("On %1 (%2):").arg(host, plan.mode);
    int number = 0;
    for (const PairStep &step : plan.steps) {
        ++number;
        QString line = QStringLiteral("  %1. %2").arg(number).arg(step.title);
        if (step.kind == PairStep::Kind::Remote || step.kind == PairStep::Kind::ReadKey) {
            line += QStringLiteral("\n") + indented(step.command);
            if (!step.stdinNote.isEmpty())
                line += QStringLiteral("\n      (stdin: %1)").arg(step.stdinNote);
        }
        lines << line;
    }
    return lines.join(QLatin1Char('\n'));
}

QJsonObject planJson(const PairPlan &plan) {
    QJsonArray steps;
    for (const PairStep &step : plan.steps) {
        QJsonObject entry{{"title", step.title}, {"where", step.kind == PairStep::Kind::Remote || step.kind == PairStep::Kind::ReadKey ? "host" : "here"}};
        if (step.kind == PairStep::Kind::Remote || step.kind == PairStep::Kind::ReadKey)
            entry.insert("command", step.command);
        if (!step.stdinNote.isEmpty())
            entry.insert("stdin", step.stdinNote);
        steps.append(entry);
    }
    return QJsonObject{{"mode", plan.mode}, {"steps", steps}, {"models", QJsonArray::fromStringList(plan.roots)}, {"address", plan.provider.address}, {"name", plan.provider.name}};
}

// What the host offers, asked here: describe, then the list of its model files.
QJsonObject checkHost(const ProviderInstance &instance, QStringList &lines, Errors &warnings) {
    QJsonObject result;
    QMap<QString, Description> answered;
    QEventLoop loop;
    probePairedHelpers({instance}, [&](const QMap<QString, Description> &got) {
        answered = got;
        loop.quit();
    });
    loop.exec();
    if (!answered.contains(instance.name)) {
        Error error = makeError(QStringLiteral("provider_unreachable"), QStringLiteral("The helper does not answer at %1 yet.").arg(instance.address),
                                QStringLiteral("It may still be starting: try `fugue model list --host %1 --refresh` in a minute. On the host: journalctl --user -u fugue-helper.").arg(instance.name));
        error.severity = Error::Severity::Warning;
        warnings << error;
        result.insert("answers", false);
        return result;
    }
    const Description description = answered.value(instance.name);
    QJsonArray capabilities;
    for (const CapabilityOffer &offer : description.capabilities)
        capabilities.append(offer.capability);
    result.insert("answers", true);
    result.insert("engine", description.engine);
    result.insert("capabilities", capabilities);
    lines << QStringLiteral("The helper answers: engine %1; %2.").arg(description.engine, capabilities.isEmpty() ? QStringLiteral("no capabilities") : [&] {
        QStringList names;
        for (const QJsonValue &value : std::as_const(capabilities))
            names << value.toString();
        return names.join(QStringLiteral(", "));
    }());
    HostModelList list;
    QEventLoop modelsLoop;
    HostModelCache::shared().refresh(instance, false, {}, [&](const HostModelList &got) {
        list = got;
        modelsLoop.quit();
    });
    modelsLoop.exec();
    result.insert("models", int(list.models.size()));
    if (!list.supported)
        lines << QStringLiteral("Its models are unknown: this helper has no `models` operation (older than this Fugue).");
    else if (!list.error.isEmpty())
        lines << QStringLiteral("Its model list could not be read: %1").arg(list.error);
    else
        lines << QStringLiteral("It offers %1 model file(s) under its model folders.").arg(list.models.size());
    return result;
}

} // namespace

Reply pairHost(const Command &command, Context &context) {
    const QString host = command.positionals.at(0);
    if (!SshShell::validHost(host))
        return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("\"%1\" is not a host name ssh would take.").arg(host),
                                        QStringLiteral("Use the name your ssh config gives it, such as `gx10`.")));
    if (command.has("from-release") && command.has("build"))
        return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("--from-release and --build are two ways to get the helper: use one.")));
    if (command.has("remove") && (command.has("from-release") || command.has("build") || command.has("models") || command.has("port") || command.has("listen")))
        return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("--remove takes only --name and --forget-key.")));
    if (command.has("forget-key") && !command.has("remove"))
        return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("--forget-key goes with --remove.")));

    PairOptions options;
    options.host = host;
    options.name = command.value("name");
    options.listen = command.value("listen");
    options.remove = command.has("remove");
    options.forgetKey = command.has("forget-key");
    if (command.has("port")) {
        bool ok = false;
        options.port = command.value("port").toInt(&ok);
        if (!ok || options.port < 1 || options.port > 65535)
            return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("--port takes a port number, not \"%1\".").arg(command.value("port"))));
    }
    for (const QString &value : command.options.value("models"))
        options.models << value.split(QLatin1Char(':'), Qt::SkipEmptyParts);
    const QString checkout = sourceCheckout();
    options.sourceRoot = checkout;
    options.source = command.has("build") ? PairOptions::Source::Build
                     : command.has("from-release") ? PairOptions::Source::Release
                     : !checkout.isEmpty()         ? PairOptions::Source::Build
                                                   : PairOptions::Source::Release;
    options.releaseBase = QStringLiteral("https://github.com/bmaltais/fugue/releases/download/v") + QCoreApplication::applicationVersion();
    installStopHandlers();
    SshShell shell(host, [] { return stopRequested(); });
    const auto showRead = [&context](const QString &script) {
        if (context.log)
            context.log(QStringLiteral("Reading the host (nothing is changed):\n%1").arg(indented(script)));
    };

    // Read the host, plan, and settle what the plan needs the person for (the model folders, the links), then ask once.
    PairPlan plan;
    RemoteState state;
    for (int round = 0; round < 3; ++round) {
        const Result<RemoteState> detected = detectRemote(shell, options.models, showRead);
        if (!detected)
            return Reply::failure(detected.errors());
        state = detected.value();
        plan = planPairing(options, state);
        if (plan.needsModels) {
            if (!onTerminal())
                return Reply::failure(makeError(QStringLiteral("needs_confirmation"),
                                                QStringLiteral("The host's model folders are not known and need a person to choose them."),
                                                QStringLiteral("Found at the usual places: %1. Name the folders with --models <dir>[:<dir>...], or run this in a terminal.").arg(plan.candidates.join(QStringLiteral(", ")))));
            say(QStringLiteral("The host's model folders are not set. Found on %1:").arg(host));
            for (const QString &folder : std::as_const(plan.candidates))
                say(QStringLiteral("  %1").arg(folder));
            if (yesNo(QStringLiteral("Serve these folders?")) != Answer::Yes)
                return Reply::failure(makeError(QStringLiteral("cancelled"), QStringLiteral("Nothing was changed."), QStringLiteral("Name the folders with --models <dir>[:<dir>...].")));
            options.models = plan.candidates;
            continue;
        }
        if (!options.addLinkTargets && !plan.linkTargets.isEmpty() && onTerminal() && plan.ok()) {
            say(QStringLiteral("Links under the model folders lead outside them. The helper refuses a file reached that way:"));
            for (const QString &folder : std::as_const(plan.linkTargets))
                say(QStringLiteral("  %1").arg(folder));
            if (yesNo(QStringLiteral("Add these folders as model folders too?")) == Answer::Yes) {
                options.addLinkTargets = true;
                if (options.models.isEmpty())
                    options.models = plan.roots;
                continue;
            }
        }
        break;
    }
    if (!plan.ok())
        return Reply::failure(plan.problems);
    Errors warnings = plan.problems; // only warnings are left

    // The one question.
    if (!onTerminal()) {
        Error error = makeError(QStringLiteral("needs_confirmation"),
                                QStringLiteral("Pairing %1 changes the host and needs a person to agree, and there is no terminal to ask on.").arg(host),
                                QStringLiteral("The plan:\n%1\nRun the same command in a terminal; no flag answers for the person.").arg(planText(plan, host)));
        return Reply::failure(Errors{error} + warnings);
    }
    say(planText(plan, host));
    for (const Error &warning : std::as_const(warnings))
        say(QStringLiteral("Note: %1").arg(warning.message));
    if (!options.remove && !state.linger && plan.ok())
        say(QStringLiteral("Note: lingering is off on the host, so the helper stops when its last login ends."));
    if (yesNo(QStringLiteral("Run these steps on %1 and here?").arg(host)) != Answer::Yes)
        return Reply::failure(makeError(QStringLiteral("cancelled"), QStringLiteral("Nothing was changed.")));
    if (!options.remove && !state.linger) {
        say(QStringLiteral("Without lingering the helper runs only while someone is logged in on the host. `loginctl enable-linger` needs no sudo."));
        if (yesNo(QStringLiteral("Also enable lingering for the user on %1?").arg(host)) == Answer::Yes) {
            options.enableLinger = true;
            plan = planPairing(options, state);
            if (!plan.ok())
                return Reply::failure(plan.problems);
        }
    }

    PairCallbacks callbacks;
    callbacks.cancelled = [] { return stopRequested(); };
    callbacks.stepStarted = [](int index, const PairStep &step) { say(QStringLiteral("[%1] %2").arg(index + 1).arg(step.title)); };
    callbacks.line = [](const QString &line) { say(QStringLiteral("    %1").arg(line)); };
    const PairOutcome outcome = runPairing(plan, shell, providersPath(), callbacks);
    if (!outcome.ok)
        return Reply::failure(outcome.errors);

    QJsonObject data = planJson(plan);
    data.insert("host", host);
    QStringList lines;
    if (options.remove) {
        lines << QStringLiteral("%1: the helper is removed%2.").arg(host, outcome.removed ? QStringLiteral(" and so is the provider \"%1\" here").arg(plan.provider.name) : QString());
        data.insert("removed", true);
    } else {
        lines << QStringLiteral("%1 is paired as \"%2\" at %3 (%4).").arg(host, outcome.provider.name, outcome.provider.address, plan.mode);
        data.insert("check", checkHost(outcome.provider, lines, warnings));
    }
    Reply reply = Reply::success(data, lines.join(QLatin1Char('\n')));
    reply.errors = warnings;
    return reply;
}

} // namespace fugue::cli
