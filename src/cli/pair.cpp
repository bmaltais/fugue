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
#include "fugue_version.h"
#include "engine/sandbox.h"
#include <QElapsedTimer>
#include <QProcess>
#include <algorithm>
#include <QTimer>
#include "engine/helper_update.h"
#include "engine/host_models.h"
#include "engine/pairing.h"
#include "engine/providers.h"
#include "engine/release_signing.h"
#include "engine/ssh_check.h"
#include "engine/ssh_session.h"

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

// Everything that came from the host is made printable before it reaches a terminal.
QString safe(const QString &text) { return sandbox::printable(text); }

// Whether helper/ and bin/build-helper differ from HEAD in the checkout, and whether it is a git checkout at all.
void checkSources(PairOptions &options) {
    if (options.sourceRoot.isEmpty())
        return;
    QProcess git;
    git.setWorkingDirectory(options.sourceRoot);
    git.start(QStringLiteral("git"), {QStringLiteral("status"), QStringLiteral("--porcelain"), QStringLiteral("--"), QStringLiteral("helper"), QStringLiteral("bin/build-helper")});
    options.sourceIsGit = git.waitForFinished(15000) && git.exitCode() == 0;
    options.sourceDirty = !options.sourceIsGit || !git.readAllStandardOutput().trimmed().isEmpty();
}

QString indented(const QString &text) {
    QStringList lines = text.split(QLatin1Char('\n'));
    while (!lines.isEmpty() && lines.last().isEmpty())
        lines.removeLast();
    for (QString &line : lines)
        line = QStringLiteral("      ") + safe(line);
    return lines.join(QLatin1Char('\n'));
}

QString planText(const PairPlan &plan, const QString &host) {
    QStringList lines;
    lines << QStringLiteral("On %1 (%2):").arg(safe(host), plan.mode);
    int number = 0;
    for (const PairStep &step : plan.steps) {
        ++number;
        QString line = QStringLiteral("  %1. %2").arg(number).arg(safe(step.title));
        if (step.kind == PairStep::Kind::Remote || step.kind == PairStep::Kind::ReadKey) {
            line += QStringLiteral("\n") + indented(step.command);
            if (!step.stdinNote.isEmpty())
                line += QStringLiteral("\n      (stdin: %1)").arg(step.stdinNote);
        }
        lines << line;
    }
    if (!plan.unitText.isEmpty())
        lines << QStringLiteral("The unit file written in step %1:").arg(plan.rollbackFrom + 2) + QLatin1Char('\n') + indented(plan.unitText);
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
    return QJsonObject{{"mode", plan.mode}, {"steps", steps}, {"unit", plan.unitText}, {"models", QJsonArray::fromStringList(plan.roots)}, {"address", plan.provider.address}, {"name", plan.provider.name}};
}

// Where the ONNX CUDA add-on stands, as the result carries it: a stable word, the sentence a person reads, and the note when there is one.
QJsonObject onnxAddonJson(const OnnxAddonDecision &decision) {
    QJsonObject json{{"state", onnxAddonStateName(decision.state)}, {"text", onnxAddonStatusText(decision)}};
    if (!decision.version.isEmpty() && decision.state != OnnxAddonState::DriverTooOld)
        json.insert("version", decision.version);
    if (!decision.note.isEmpty())
        json.insert("note", decision.note);
    return json;
}

// What the host offers, asked here: describe, then the list of its model files.
QJsonObject checkHost(const ProviderInstance &instance, QStringList &lines, Errors &warnings) {
    QJsonObject result;
    QMap<QString, Description> answered;
    // It may still be starting (a first start loads nothing, but the service can be slow to bind): ask for up to a minute, backing off.
    QElapsedTimer waited;
    waited.start();
    int pause = 1000;
    for (int attempt = 0; !answered.contains(instance.name) && !stopRequested() && (attempt == 0 || waited.elapsed() < 60000); ++attempt) {
        if (attempt > 0) {
            say(QStringLiteral("  the helper does not answer yet, asking again in %1 s").arg(pause / 1000));
            QEventLoop wait;
            QTimer::singleShot(pause, &wait, &QEventLoop::quit);
            wait.exec();
            pause = std::min(pause * 2, 10000);
        }
        QEventLoop loop;
        probePairedHelpers({instance}, [&](const QMap<QString, Description> &got) {
            answered = got;
            loop.quit();
        });
        loop.exec();
    }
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
    // Linked jobs (spec 8.7) need this helper to be this Fugue's engine build: say so when they would be off.
    if (const QString off = description.linkedJobsOffReason(instance.name); !off.isEmpty()) {
        result.insert("linked_jobs", false);
        lines << QStringLiteral("Linked jobs are off: %1. Its stages run one at a time. %2").arg(off, helperUpdateHint(instance));
    } else {
        result.insert("linked_jobs", true);
    }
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
    if (int(command.has("from-release")) + int(command.has("from-main")) + int(command.has("build")) > 1)
        return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("--from-release, --from-main and --build are ways to get the helper: use one.")));
    const bool ssh = command.has("ssh");
    if (command.has("remove") && (command.has("from-release") || command.has("from-main") || command.has("build") || command.has("models") || command.has("port") || command.has("listen") || command.has("dirty") ||
                                  (!ssh && command.has("jump")) || command.has("cache") || command.has("upgrade")))
        return Reply::failure(makeError(QStringLiteral("usage"), ssh ? QStringLiteral("--ssh --remove takes only --name, --jump and --uninstall.")
                                                                      : QStringLiteral("--remove takes only --name, --key-file and --forget-key.")));
    if (ssh && (command.has("listen") || command.has("port") || command.has("key-file") || command.has("forget-key")))
        return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("--ssh sets up no unit, address, port or key: Fugue starts the helper itself for each session.")));
    if (!ssh && (command.has("jump") || command.has("cache") || command.has("upgrade") || command.has("uninstall")))
        return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("--jump, --cache, --upgrade and --uninstall go with --ssh.")));
    if (command.has("uninstall") && !command.has("remove"))
        return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("--uninstall goes with --remove.")));
    if (ssh && command.has("jump") && !validSshJump(command.value("jump")))
        return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("\"%1\" is not a jump host ssh would take.").arg(command.value("jump")),
                                        QStringLiteral("Use ssh's -J syntax: host, user@host or a comma list.")));
    if (ssh && !validSshDestination(host))
        return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("\"%1\" is not a destination ssh would take.").arg(host)));
    if (command.has("dirty") && (command.has("from-release") || command.has("from-main")))
        return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("--dirty is for --build.")));
    if (command.has("forget-key") && !command.has("remove"))
        return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("--forget-key goes with --remove.")));

    PairOptions options;
    options.host = host;
    options.name = command.value("name");
    options.listen = command.value("listen");
    options.remove = command.has("remove");
    options.forgetKey = command.has("forget-key");
    options.keyFile = command.value("key-file");
    options.allowDirty = command.has("dirty");
    options.ssh = ssh;
    options.uninstall = command.has("uninstall");
    options.jump = command.value("jump");
    options.cache = command.value("cache");
    {
        // Before the host is touched, on every path (install, upgrade and remove, plain and --ssh): a name another type holds is refused (a
        // refusal after the host changed would leave it changed), an upgrade needs an entry, and an ssh entry's jump host is how to reach it.
        const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providersPath());
        if (!loaded)
            return Reply::failure(loaded.errors());
        const QString name = !options.name.isEmpty() ? options.name : ssh ? host : shortHostName(host);
        const QString wanted = ssh ? QStringLiteral("ssh") : QStringLiteral("fugue-helper");
        bool exists = false;
        for (const ProviderInstance &each : loaded.value()) {
            if (each.name != name)
                continue;
            if (each.type != wanted)
                return Reply::failure(makeError(QStringLiteral("invalid_document"),
                                                QStringLiteral("A provider named \"%1\" exists and is a %2, not %3.").arg(safe(name), safe(each.type), ssh ? QStringLiteral("an ssh host") : QStringLiteral("a paired fugue-helper")),
                                                QStringLiteral("Nothing was changed on %1. Pick another name with --name, or use %2.").arg(safe(host), each.type == QLatin1String("ssh") ? QStringLiteral("--ssh") : QStringLiteral("the command without --ssh"))));
            exists = true;
            if (ssh && options.jump.isEmpty())
                options.jump = each.settings.value(QStringLiteral("jump")).toString();
        }
        if (command.has("upgrade") && !exists)
            return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("There is no ssh host named \"%1\" to upgrade.").arg(safe(name)),
                                            QStringLiteral("Run `fugue pair --ssh %1` to add it.").arg(safe(host))));
    }
    if (command.has("port")) {
        bool ok = false;
        options.port = command.value("port").toInt(&ok);
        if (!ok || options.port < 1 || options.port > 65535)
            return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("--port takes a port number, not \"%1\".").arg(command.value("port"))));
    }
    for (const QString &value : command.options.value("models"))
        options.models << value.split(QLatin1Char(':'), Qt::SkipEmptyParts);
    // Where the program comes from (fugue_version.h is the one version source). A release (this build's tag) or the rolling helper-main
    // build: its SHA256SUMS is downloaded here and its signature verified with the key compiled in before the plan is made; the host
    // then checks the tarball against its line. A release build installs from its release by default, a development build builds.
    const bool fromMain = command.has("from-main");
    options.source = command.has("from-release") || fromMain ? PairOptions::Source::Release
                     : command.has("build")                  ? PairOptions::Source::Build
                     : FUGUE_RELEASE_BUILD_FLAG              ? PairOptions::Source::Release
                                                             : PairOptions::Source::Build;
    if (options.source == PairOptions::Source::Build && !options.remove) {
        options.sourceRoot = sourceCheckout();
        checkSources(options);
    }
    installStopHandlers();
    // One pairing or update of this host at a time on this machine (a window's automatic update takes the same lock).
    const PairHostLock hostLock(host);
    if (!hostLock.locked())
        return Reply::failure(hostLock.busy());
    Errors sourceWarnings;
    if (options.source == PairOptions::Source::Release && !options.remove) {
        const QString tag = !thisFugueReleaseTag().isEmpty() ? thisFugueReleaseTag() : QStringLiteral("v") + QStringLiteral(FUGUE_VERSION);
        if (context.log)
            context.log(fromMain ? QStringLiteral("Checking the signature of the helper-main build's SHA256SUMS...")
                                 : QStringLiteral("Checking the signature of release %1's SHA256SUMS...").arg(tag));
        const Result<SignedRelease> signedSums = fromMain ? fetchHelperMain(thisFugueEnginePins(), false, releasePublicKeyPem(), [] { return stopRequested(); })
                                                          : fetchSignedRelease(releaseDownloadBase(tag), tag, QStringLiteral("release %1").arg(tag), false, releasePublicKeyPem(),
                                                                               [] { return stopRequested(); });
        if (!signedSums)
            return Reply::failure(signedSums.errors());
        sourceWarnings = signedSums.warnings();
        options.releaseBase = signedSums.value().base;
        options.releaseLabel = signedSums.value().label;
        options.assetSha256 = signedSums.value().sha256;
    }
    SshShell shell(host, [] { return stopRequested(); }, options.jump);
    const auto showRead = [&context](const QString &script) {
        if (context.log)
            context.log(QStringLiteral("Reading the host (nothing is changed):\n%1").arg(indented(script)));
    };

    // Read the host, plan, and settle what the plan needs the person for (the model folders, the links), then ask once.
    PairPlan plan;
    RemoteState state;
    for (int round = 0; round < 6; ++round) {
        if (ssh && options.remove && !options.uninstall) {
            plan = planPairing(options, state); // only the entry goes: the host is not read
            break;
        }
        const Result<RemoteState> detected = detectRemote(shell, options.models, showRead);
        if (!detected)
            return Reply::failure(detected.errors());
        state = detected.value();
        plan = planPairing(options, state);
        if (plan.needsModels) {
            if (!onTerminal())
                return Reply::failure(makeError(QStringLiteral("needs_confirmation"),
                                                QStringLiteral("The host's model folders are not known and need a person to choose them."),
                                                QStringLiteral("Found at the usual places: %1. Name the folders with --models <dir>[:<dir>...], or run this in a terminal.").arg(safe(plan.candidates.join(QStringLiteral(", "))))));
            say(QStringLiteral("The host's model folders are not set. Found on %1:").arg(safe(host)));
            for (const QString &folder : std::as_const(plan.candidates))
                say(QStringLiteral("  %1").arg(safe(folder)));
            if (yesNo(QStringLiteral("Serve these folders?")) != Answer::Yes)
                return Reply::failure(makeError(QStringLiteral("cancelled"), QStringLiteral("Nothing was changed."), QStringLiteral("Name the folders with --models <dir>[:<dir>...].")));
            options.models = plan.candidates;
            continue;
        }
        if (!plan.confirmAddress.isEmpty()) {
            if (!onTerminal())
                return Reply::failure(makeError(QStringLiteral("needs_confirmation"),
                                                QStringLiteral("%1 is not a tailnet or loopback address: the key and the pictures would cross the network in clear over http.").arg(safe(plan.confirmAddress)),
                                                QStringLiteral("Run this in a terminal to agree, or use the host's tailnet address (--listen).")));
            say(QStringLiteral("The helper would listen on %1, which is not on the tailnet (100.64.0.0/10, fd7a:115c:a1e0::/48) or this host. The key and all data cross the network unencrypted over http.").arg(safe(plan.confirmAddress)));
            if (yesNo(QStringLiteral("Listen there anyway?"), true) != Answer::Yes)
                return Reply::failure(makeError(QStringLiteral("cancelled"), QStringLiteral("Nothing was changed."), QStringLiteral("Join the host to your tailnet and run it again.")));
            options.allowOtherAddress = true;
            options.listen = plan.confirmAddress;
            continue;
        }
        if (!options.addLinkTargets && !plan.linkTargets.isEmpty() && onTerminal() && plan.ok()) {
            say(QStringLiteral("Links under the model folders lead outside them. The helper refuses a file reached that way:"));
            for (const QString &folder : std::as_const(plan.linkTargets))
                say(QStringLiteral("  %1").arg(safe(folder)));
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
    if (plan.needsModels || !plan.confirmAddress.isEmpty() || (!options.remove && plan.steps.isEmpty()))
        return Reply::failure(makeError(QStringLiteral("usage"), QStringLiteral("The plan could not be settled: the answers keep changing what it needs."),
                                        QStringLiteral("Name the folders (--models) and the address (--listen) explicitly.")));
    Errors warnings = sourceWarnings + plan.problems; // only warnings are left

    // Lingering is its own question (it lets the helper run with nobody logged in), asked before the plan so the plan shows it.
    if (!ssh && !options.remove && !state.linger && onTerminal()) {
        say(QStringLiteral("Without lingering the helper runs only while someone is logged in on the host. `loginctl enable-linger` needs no sudo."));
        if (yesNo(QStringLiteral("Also enable lingering for the user on %1?").arg(safe(host))) == Answer::Yes) {
            options.enableLinger = true;
            plan = planPairing(options, state);
            if (!plan.ok())
                return Reply::failure(plan.problems);
            warnings = sourceWarnings + plan.problems;
        }
    }

    // The one question.
    if (!onTerminal()) {
        Error error = makeError(QStringLiteral("needs_confirmation"),
                                QStringLiteral("Pairing %1 changes the host and needs a person to agree, and there is no terminal to ask on.").arg(safe(host)),
                                QStringLiteral("The plan:\n%1\nRun the same command in a terminal; no flag answers for the person.").arg(planText(plan, host)));
        return Reply::failure(Errors{error} + warnings);
    }
    say(planText(plan, host));
    for (const Error &warning : std::as_const(warnings))
        say(QStringLiteral("Note: %1").arg(safe(warning.message)));
    if (!ssh && !options.remove && !state.linger && !options.enableLinger)
        say(QStringLiteral("Note: lingering is off on the host, so the helper stops when its last login ends."));
    // What was typed while the plan scrolled by is not an answer to it.
    if (yesNo(QStringLiteral("Run these steps on %1 and here?").arg(safe(host)), true) != Answer::Yes)
        return Reply::failure(makeError(QStringLiteral("cancelled"), QStringLiteral("Nothing was changed.")));

    PairCallbacks callbacks;
    callbacks.cancelled = [] { return stopRequested(); };
    callbacks.stepStarted = [](int index, const PairStep &step) { say(index < 0 ? QStringLiteral("[rollback] %1").arg(step.title) : QStringLiteral("[%1] %2").arg(index + 1).arg(step.title)); };
    callbacks.line = [](const QString &line) { say(QStringLiteral("    %1").arg(line)); };
    // The helper must answer before the entry here is written; if not, the host goes back to what it had (a person is asked first).
    QStringList checkLines;
    Errors checkWarnings;
    QJsonObject check;
    if (!options.remove && ssh) {
        // A real session, as a run would open it: Fugue starts the helper over ssh, describes it, and says what answered.
        callbacks.verify = [&](const ProviderInstance &candidate) {
            SshCheck result;
            bool answered = false;
            QEventLoop loop;
            checkSshHost(candidate, [&](const SshCheck &got) {
                result = got;
                answered = true;
                loop.quit();
            });
            if (!answered)
                loop.exec();
            check = QJsonObject{{"answers", result.ok}, {"text", result.text}};
            if (!result.ok)
                return Errors{makeError(QStringLiteral("provider_unreachable"), QStringLiteral("The helper was installed on %1 but a session does not answer: %2").arg(safe(host), safe(result.text)),
                                        (result.hint.isEmpty() ? QString() : safe(result.hint) + QLatin1Char(' ')) + QStringLiteral("The entry here was not written."))};
            checkLines << safe(result.text);
            if (!result.warning.isEmpty()) {
                check.insert("warning", result.warning);
                Error warned = makeError(QStringLiteral("shared_gpu"), safe(result.warning));
                warned.severity = Error::Severity::Warning;
                checkWarnings << warned;
            }
            return Errors();
        };
        callbacks.confirmRollback = [] {
            if (!onTerminal())
                return true;
            say(QStringLiteral("The new helper does not answer."));
            return yesNo(QStringLiteral("Put the previous helper back (no leaves the new one in place to look at)?"), true) == Answer::Yes;
        };
    } else if (!options.remove) {
        callbacks.verify = [&](const ProviderInstance &candidate) {
            check = checkHost(candidate, checkLines, checkWarnings);
            if (check.value("answers").toBool())
                return Errors();
            return Errors{makeError(QStringLiteral("provider_unreachable"), QStringLiteral("The helper started on %1 but does not answer at %2.").arg(safe(host), candidate.address),
                                    QStringLiteral("See: journalctl --user -u fugue-helper on the host. The entry here was not written."))};
        };
        callbacks.confirmRollback = [] {
            if (!onTerminal())
                return true;
            say(QStringLiteral("The new helper does not answer."));
            return yesNo(QStringLiteral("Put the previous helper back (no leaves the new one running to look at)?"), true) == Answer::Yes;
        };
    }
    const PairOutcome outcome = runPairing(plan, shell, providersPath(), callbacks);
    if (!outcome.ok)
        return Reply::failure(outcome.errors);
    QJsonObject data = planJson(plan);
    data.insert("host", host);
    QStringList lines;
    if (options.remove && ssh) {
        lines << QStringLiteral("The provider \"%1\" is %2.").arg(plan.provider.name, outcome.removed ? QStringLiteral("removed") : QStringLiteral("not there (nothing to remove)"))
                     + (options.uninstall ? QStringLiteral(" The helper is removed from %1.").arg(safe(host)) : QStringLiteral(" The helper stays on %1 (--uninstall removes it).").arg(safe(host)));
        data.insert("removed", true);
    } else if (options.remove) {
        lines << QStringLiteral("%1: the helper is removed%2.").arg(safe(host), outcome.removed ? QStringLiteral(" and so is the provider \"%1\" here").arg(plan.provider.name) : QString());
        data.insert("removed", true);
    } else {
        for (const QString &note : outcome.notes) {
            Error kept = makeError(note.startsWith(QLatin1String("The ONNX CUDA add-on")) ? QStringLiteral("onnx_addon_failed") : QStringLiteral("kept_setting"), safe(note));
            kept.severity = Error::Severity::Warning;
            warnings << kept;
        }
        lines << QStringLiteral("%1 is paired as \"%2\" at %3 (%4).").arg(safe(host), outcome.provider.name, outcome.provider.address, plan.mode);
        lines << checkLines;
        if (options.source == PairOptions::Source::Release) {
            lines << onnxAddonStatusText(outcome.onnxAddon);
            data.insert("onnx_cuda_addon", onnxAddonJson(outcome.onnxAddon));
        }
        for (const Error &each : std::as_const(checkWarnings))
            if (std::none_of(warnings.cbegin(), warnings.cend(), [&](const Error &have) { return have.message == each.message; }))
                warnings << each; // the plan may have said it already (the host's service, seen while reading it)
        data.insert("check", check);
    }
    Reply reply = Reply::success(data, lines.join(QLatin1Char('\n')));
    reply.errors = warnings;
    return reply;
}

} // namespace fugue::cli
