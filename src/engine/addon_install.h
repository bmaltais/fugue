#pragma once

// The ONNX CUDA add-on's install in the background (#997), the one way a host gets it after its helper answers: a RunPod pod once it is Ready,
// and an ssh host once its helper was installed or updated. The caller defers the optional steps (PairCallbacks::deferOptional) and hands them
// here with the host's HostAddon; the install runs on a worker the caller owns (`spawn`), under its own cap and no start limit. Its state is
// the HostAddon's, and a person's yes to the offer starts the same install again (HostAddon::retry). `fugue pair` has no window and stays inline.

#include <QList>
#include <QString>

#include <functional>
#include <memory>

#include "engine/host_addon.h"
#include "engine/onnx_addon.h"
#include "engine/pairing.h"
#include "engine/ssh_session.h"

namespace fugue {

struct AddonInstallJob {
    QList<PairStep> steps;   // PairOutcome::deferred
    PairOutcome seed;        // the outcome of the install that deferred them (its onnxAddon decision)
    SshHost host;            // also names the host's helper session (SshSession::forHost), restarted before its next job once the add-on is in
    std::function<std::unique_ptr<RemoteShell>(const SshHost &, std::function<bool()>)> shell; // empty: ssh
    std::function<bool()> cancelled;                       // the host's end, or this object's
    std::function<void(const QString &)> say;              // a line for the host's log
    std::function<void(const QString &)> sayInPlace;       // the one download line, rewritten as it goes
    QString where = QStringLiteral("the pod");             // for the log's sentence
    int capSeconds = PairOptions().addonMaxSeconds;        // its own hard cap, whatever the start's limit was
};

// The installer's body (HostAddon::Installer): "" for success, else why not. Blocking.
QString runAddonInstall(const AddonInstallJob &job, const std::function<void(const QString &)> &progress);

// Marks `addon` Installing at once (a run that looks before the worker gets going waits), keeps the job for a later retry, and hands the work
// to `spawn`, which runs it on a thread of its own and returns at once.
void startAddonInstall(const std::shared_ptr<HostAddon> &addon, const AddonInstallJob &job, const std::function<void(std::function<void()>)> &spawn);

// Where the add-on stands on a host whose helper was installed with no add-on step to defer: Installed, or why it cannot be (driver too
// old, none in this release). A host with no NVIDIA card needs none and is left as it is.
void noteAddonDecision(HostAddon &addon, const OnnxAddonDecision &decision);

} // namespace fugue
