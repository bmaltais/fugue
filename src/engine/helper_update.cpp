#include "engine/helper_update.h"

#include <QJsonObject>

#include "engine/sandbox.h"
#include "engine/ssh_session.h"
#include "fugue_version.h"

namespace fugue {

std::optional<ManagedHost> managedHost(const ProviderInstance &instance) {
    if (instance.type != QLatin1String("fugue-helper") && instance.type != QLatin1String("ssh"))
        return std::nullopt;
    const QJsonObject mark = instance.settings.value(QStringLiteral("managed")).toObject();
    if (mark.value("by").toString() != QLatin1String("fugue pair"))
        return std::nullopt;
    ManagedHost managed;
    managed.host = mark.value("host").toString();
    managed.ssh = instance.type == QLatin1String("ssh");
    managed.built = mark.value("source").toString() == QLatin1String("build");
    if (managed.ssh)
        managed.jump = instance.settings.value(QStringLiteral("jump")).toString();
    // The host is checked as `fugue pair` checks it: a mark that names something ssh would take for an option is no mark.
    if (managed.host.isEmpty() || !SshShell::validHost(managed.host) || (managed.ssh && !validSshDestination(managed.host)))
        return std::nullopt;
    return managed;
}

EnginePins thisFugueEnginePins() { return {QStringLiteral(FUGUE_ENGINE_FORK), QStringLiteral(FUGUE_ENGINE_GGML)}; }

HelperUpdateOffer helperUpdateOffer(const ProviderInstance &instance, const Description *described, const EnginePins &pins) {
    HelperUpdateOffer offer;
    const std::optional<ManagedHost> managed = managedHost(instance);
    if (!managed) {
        offer.reason = QStringLiteral("%1 was not set up by `fugue pair`, so Fugue leaves its helper alone.").arg(instance.name);
        return offer;
    }
    if (!instance.enabled) {
        offer.reason = QStringLiteral("%1 is turned off.").arg(instance.name);
        return offer;
    }
    if (pins.fork.isEmpty()) {
        offer.reason = QStringLiteral("This Fugue build does not know its engine build, so it cannot tell whether %1 differs.").arg(instance.name);
        return offer;
    }
    if (!described) {
        offer.reason = QStringLiteral("%1 has not answered yet, so its helper's build is not known.").arg(instance.name);
        return offer;
    }
    const bool samePins = described->engineFork == pins.fork && described->engineGgml == pins.ggml;
    if (samePins && !helperLacksOnnxCuda(*described)) {
        offer.reason = QStringLiteral("%1's helper is this Fugue's engine build.").arg(instance.name);
        return offer;
    }
    offer.offered = true;
    offer.automatic = !samePins && !managed->built;
    if (samePins)
        offer.reason = QStringLiteral("%1's helper is older than this Fugue: the update runs its ONNX nodes on the GPU.").arg(instance.name);
    else if (described->engineFork.isEmpty())
        offer.reason = QStringLiteral("%1's helper is older than this Fugue (it reports no engine build).").arg(instance.name);
    else if (described->engineFork != pins.fork)
        offer.reason = QStringLiteral("%1's helper is engine build %2; this Fugue expects %3.").arg(instance.name, described->engineFork.left(7), pins.fork.left(7));
    else
        offer.reason = QStringLiteral("%1's helper is built with ggml %2; this Fugue expects %3.").arg(instance.name, described->engineGgml.left(7), pins.ggml.left(7));
    if (managed->built)
        offer.reason += QStringLiteral(" It was built on the host, so Fugue never replaces it on its own: Update puts the prebuilt helper in its place, "
                                       "and `fugue pair %1%2 --build` builds it again instead.")
                            .arg(managed->ssh ? QStringLiteral("--ssh ") : QString(), managed->host);
    return offer;
}

bool helperLacksOnnxCuda(const Description &described) { return described.engineBackend == QLatin1String("cuda") && !described.onnxRuntimeCuda; }

QString helperUpdateHint(const ProviderInstance &instance) {
    const std::optional<ManagedHost> managed = managedHost(instance);
    if (!managed)
        return QStringLiteral("Upgrade its helper by hand: %1 was not set up by `fugue pair`, so Fugue does not change it.").arg(instance.name);
    if (managed->ssh)
        return QStringLiteral("Run `fugue pair --ssh %1 --upgrade`, or Update %2 in Settings > Providers.").arg(managed->host, instance.name);
    return QStringLiteral("Run `fugue pair %1`, or Update %2 in Settings > Providers.").arg(managed->host, instance.name);
}

Result<SignedRelease> fetchHelperMain(const EnginePins &pins, bool requireMatch, const QByteArray &publicKeyPem, const std::function<bool()> &cancelled, const QString &base) {
    Result<SignedRelease> main = fetchSignedRelease(base.isEmpty() ? releaseDownloadBase(QString::fromLatin1(kHelperMainTag)) : base, QString::fromLatin1(kHelperMainTag),
                                                    QStringLiteral("helper-main pre-release"), true, publicKeyPem, cancelled);
    if (!main)
        return main;
    SignedRelease release = main.value();
    const HelperMainManifest &built = *release.main;
    release.label = QStringLiteral("helper-main pre-release (commit %1)").arg(built.commit.left(7));
    if (!pins.fork.isEmpty() && built.fork == pins.fork && built.ggml == pins.ggml)
        return release;
    Error differs = makeError(QStringLiteral("no_prebuilt_helper"),
                              QStringLiteral("helper-main (commit %1) is engine %2 with ggml %3; this Fugue expects %4 with %5.")
                                  .arg(built.commit.left(7), built.fork.left(7), built.ggml.left(7), pins.fork.left(7).isEmpty() ? QStringLiteral("(unknown)") : pins.fork.left(7),
                                       pins.ggml.left(7)),
                              QStringLiteral("Wait for the helper-main build of this Fugue's commit, or build on the host: `fugue pair <host> --build`."));
    if (requireMatch)
        return Result<SignedRelease>(differs);
    differs.message += QStringLiteral(" Linked jobs stay off with it.");
    differs.severity = Error::Severity::Warning;
    return Result<SignedRelease>(release, Errors{differs});
}

Result<SignedRelease> fetchHelperUpdateSource(const QString &releaseTag, const EnginePins &pins, const QByteArray &publicKeyPem, const std::function<bool()> &cancelled,
                                              const QString &mainBase, const QString &releaseBase) {
    if (!releaseTag.isEmpty())
        return fetchSignedRelease(releaseBase.isEmpty() ? releaseDownloadBase(releaseTag) : releaseBase, releaseTag, QStringLiteral("release %1").arg(releaseTag), false, publicKeyPem,
                                  cancelled);
    return fetchHelperMain(pins, true, publicKeyPem, cancelled, mainBase);
}

QString thisFugueReleaseTag() {
    if (!FUGUE_RELEASE_BUILD_FLAG)
        return {};
    const QString tag = QStringLiteral(FUGUE_RELEASE_TAG);
    return tag.isEmpty() ? QStringLiteral("v") + QStringLiteral(FUGUE_VERSION) : tag;
}

PairOptions helperUpdateOptions(const ProviderInstance &instance, const ManagedHost &managed, const SignedRelease &source) {
    PairOptions options;
    options.host = managed.host;
    options.name = instance.name;
    options.ssh = managed.ssh;
    options.jump = managed.jump;
    options.source = PairOptions::Source::Release;
    options.releaseBase = source.base;
    options.releaseLabel = source.label;
    options.assetSha256 = source.sha256;
    return options;
}

std::optional<ManagedHost> installTarget(const ProviderInstance &instance) {
    if (instance.type != QLatin1String("ssh"))
        return std::nullopt;
    ManagedHost target;
    target.host = sshDestinationOf(instance.address);
    target.ssh = true;
    target.jump = instance.settings.value(QStringLiteral("jump")).toString();
    if (target.host.isEmpty() || !SshShell::validHost(target.host) || !validSshDestination(target.host))
        return std::nullopt;
    if (!target.jump.isEmpty() && !validSshJump(target.jump))
        return std::nullopt;
    return target;
}

PairOptions helperInstallOptions(const ProviderInstance &instance, const ManagedHost &target, const SignedRelease &source) {
    PairOptions options = helperUpdateOptions(instance, target, source);
    for (const QString &root : instance.settings.value(QStringLiteral("models")).toString().split(QLatin1Char(':'), Qt::SkipEmptyParts))
        options.models << root;
    return options;
}

PairOptions podInstallOptions(const RunPodState &state, const SignedRelease &source) {
    PairOptions options;
    options.host = QStringLiteral("runpod-") + state.podId;
    options.name = options.host;
    options.ssh = true;
    options.source = PairOptions::Source::Release;
    options.releaseBase = source.base;
    options.releaseLabel = source.label;
    options.assetSha256 = source.sha256;
    if (state.volumeId.isEmpty()) {
        options.models << QStringLiteral("~/fugue/models");
        options.cache = QStringLiteral("~/fugue/cache");
    } else {
        options.libDir = QStringLiteral("/workspace/fugue/lib");
        options.models << QStringLiteral("/workspace/models");
        options.cache = QStringLiteral("/workspace/cache");
    }
    return options;
}

PairOutcome runPodInstall(const QString &podId, const PairOptions &options, RemoteShell &shell, const PodDescribe &describe, const EnginePins &expected,
                          PairCallbacks callbacks) {
    PairOutcome refused;
    if (podId.isEmpty() || !options.ssh || options.source != PairOptions::Source::Release || options.remove) {
        refused.errors << makeError(QStringLiteral("usage"), QStringLiteral("A pod's helper is only installed from a release, over ssh."),
                                    QStringLiteral("Nothing was changed."));
        return refused;
    }
    const PairHostLock lock(QStringLiteral("runpod-") + podId);
    if (!lock.locked()) {
        refused.errors << lock.busy();
        return refused;
    }
    const Result<RemoteState> detected = detectRemote(shell, options.models, {}, options.libDir);
    if (!detected) {
        refused.errors = detected.errors();
        return refused;
    }
    // A pod always runs the CUDA helper (runpod.cpp names fugue-helper-cuda; the pod is asked for minCudaVersion 13.0): a driver too old
    // for it ends the start here, rather than planPairing giving the pod the Vulkan helper.
    if (const int driver = driverMajorOf(detected.value().driver); driver > 0 && driver < kCudaMinDriver) {
        refused.errors << makeError(QStringLiteral("setup_failed"),
                                    QStringLiteral("The pod's NVIDIA driver is %1; this Fugue's CUDA helper (CUDA 13.0) needs %2 or newer.").arg(driver).arg(kCudaMinDriver),
                                    QStringLiteral("Start a pod again: it asks RunPod for a host with CUDA 13.0, which has a newer driver."));
        return refused;
    }
    PairPlan plan = planPairing(options, detected.value());
    if (!plan.ok()) {
        refused.errors = plan.problems;
        return refused;
    }
    if (plan.needsModels || !plan.confirmAddress.isEmpty()) {
        refused.errors << makeError(QStringLiteral("usage"), QStringLiteral("The pod's install needs a person to choose its model folders."), QStringLiteral("Nothing was changed."));
        return refused;
    }
    // No provider entry, so no save step (the verify of runPairing lives there): the check runs here, and the marker of this run stays
    // until it passed, so a failed check can still put the previous helper back.
    const PairStep cleanup = plan.cleanup;
    plan.cleanup = {};
    plan.steps.removeIf([](const PairStep &step) { return step.kind == PairStep::Kind::SaveProvider; });
    callbacks.verify = nullptr;
    callbacks.confirmRollback = nullptr;
    PairOutcome outcome = runPairing(plan, shell, QString(), callbacks);
    if (!outcome.ok)
        return outcome;
    const Result<Description> described = describe(plan.provider);
    const Errors problems = described ? updatedBuildProblems(options.name, described.value(), expected) : described.errors();
    if (hasErrors(problems)) {
        outcome.ok = false;
        outcome.errors << problems;
        const PairOutcome back = rollbackPairing(plan, shell, callbacks);
        outcome.rolledBack = back.rolledBack;
        outcome.errors << back.errors;
        return outcome;
    }
    if (!cleanup.command.isEmpty())
        shell.run(cleanup.command, {}, {}); // best effort: a marker left over is removed by the next switch
    return outcome;
}

PairOutcome uninstallHelper(const ProviderInstance &instance, const ManagedHost &target, RemoteShell &shell, const PairCallbacks &callbacks) {
    PairOutcome refused;
    const PairHostLock lock(target.host);
    if (!lock.locked()) {
        refused.errors << lock.busy();
        return refused;
    }
    PairOptions options;
    options.host = target.host;
    options.name = instance.name;
    options.ssh = target.ssh;
    options.jump = target.jump;
    options.remove = true;
    options.uninstall = target.ssh;
    const Result<RemoteState> detected = detectRemote(shell, {}, {}, options.libDir);
    if (!detected) {
        refused.errors = detected.errors();
        return refused;
    }
    PairPlan plan = planPairing(options, detected.value());
    if (!plan.ok()) {
        refused.errors = plan.problems;
        return refused;
    }
    plan.steps.removeIf([](const PairStep &step) { return step.kind == PairStep::Kind::RemoveProvider; });
    PairOutcome outcome = runPairing(plan, shell, QString(), callbacks);
    if (outcome.ok)
        outcome.errors << plan.problems; // its warnings (a key file kept on the host)
    return outcome;
}

PairOutcome updateManagedHelper(const ProviderInstance &instance, const PairOptions &options, RemoteShell &shell, const QString &providersPath,
                                PairCallbacks callbacks, UpdateMode mode) {
    PairOutcome refused;
    const PairHostLock lock(options.host);
    if (!lock.locked()) {
        refused.errors << lock.busy();
        return refused;
    }
    const auto refuse = [&](const QString &message) {
        refused.errors << makeError(QStringLiteral("needs_confirmation"), message,
                                    QStringLiteral("Nothing was changed. Run `fugue pair %1%2` in a terminal to settle it.").arg(options.ssh ? QStringLiteral("--ssh ") : QString(), options.host));
        return refused;
    };
    const Result<RemoteState> detected = detectRemote(shell, {}, {}, options.libDir);
    if (!detected) {
        refused.errors = detected.errors();
        return refused;
    }
    const RemoteState &state = detected.value();
    if (!options.ssh && !state.unitExtra.isEmpty())
        return refuse(QStringLiteral("The unit on %1 has arguments `fugue pair` does not keep: %2.").arg(options.host, sandbox::printable(state.unitExtra.join(QLatin1Char(' ')))));
    const PairPlan plan = planPairing(options, state);
    if (!plan.ok()) {
        refused.errors = plan.problems;
        return refused;
    }
    if (plan.needsModels || !plan.confirmAddress.isEmpty())
        return refuse(mode == UpdateMode::Install
                          ? QStringLiteral("%1 has none of the usual model folders: set this provider's Model folders first, then install.").arg(options.host)
                          : QStringLiteral("Updating %1 needs a person to choose its model folders or its address.").arg(options.host));
    if (mode == UpdateMode::Install && plan.mode != QLatin1String("install"))
        return refuse(QStringLiteral("Fugue's helper is already installed on %1: use Update, or Test to see why it is not used.").arg(options.host));
    if (mode == UpdateMode::Upgrade && plan.mode != QLatin1String("upgrade"))
        return refuse(QStringLiteral("Fugue's helper is not installed on %1 any more, so there is nothing to update.").arg(options.host));
    if (plan.provider.address != instance.address)
        return refuse(QStringLiteral("%1's address here (%2) is not the one an update would write (%3): it was changed after `fugue pair` set it up.")
                          .arg(instance.name, sandbox::printable(instance.address), plan.provider.address));
    callbacks.confirmRollback = nullptr; // a helper that does not answer is always put back
    return runPairing(plan, shell, providersPath, callbacks);
}

Errors updatedBuildProblems(const QString &name, const Description &described, const EnginePins &expected) {
    if (!expected.fork.isEmpty() && described.engineFork == expected.fork && described.engineGgml == expected.ggml)
        return {};
    return {makeError(QStringLiteral("setup_failed"),
                      QStringLiteral("After the update %1's helper reports engine %2 with ggml %3, not %4 with %5.")
                          .arg(name, described.engineFork.isEmpty() ? QStringLiteral("(none)") : described.engineFork.left(7), described.engineGgml.left(7),
                               expected.fork.left(7), expected.ggml.left(7)),
                      QStringLiteral("The previous helper is put back. Run `fugue pair` for the host in a terminal to look at it."))};
}

} // namespace fugue
