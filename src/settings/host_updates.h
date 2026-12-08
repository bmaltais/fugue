#pragma once

// "Update <host>" in Settings > Providers, and the automatic updates of settings.json's update_hosts (spec 8.7, "Keeping managed hosts
// up to date"). The decisions are engine/helper_update.h's; this runs them for the window: one update at a time per host, off the
// window's thread (pairing's steps block on ssh), with its progress and errors as one line per host for QML.
//
// What a host's helper is comes from what it last said (rememberedPairedHelperBuild: a run, a Test, a probe), so opening Settings never
// opens an ssh session only to ask. An offer is made for a managed, enabled host whose last answer is another engine build; with
// update_hosts on, refresh() starts the update itself, once per host and build in a process, so a host whose update fails is not
// tried in a loop, and only while this Fugue has no run going or waiting (`busy`; until the window says how to know, it is never
// idle, so nothing starts before the run queue is read). An update holds the host's PairHostLock, so it never overlaps a `fugue
// pair`, and it counts as done only when the new helper answers with this build's pins; another build is put back.

#include <QObject>
#include <QSet>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <functional>
#include <memory>
#include <optional>

#include "engine/helper_update.h"
#include "engine/host_addon.h"

namespace fugue {

class HostUpdates : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through the settings")
    // By instance name, for each managed host: {offered, reason, state ("" | "running" | "done" | "error"), text, hint}. `text` is the
    // step that runs, or how it ended; `hint` what to do after an error.
    Q_PROPERTY(QVariantMap hosts READ hosts NOTIFY changed)

public:
    // What the updates use; a test gives fakes. Every member has a working default but `instances`.
    struct Seams {
        std::function<QList<ProviderInstance>()> instances;
        std::function<std::optional<Description>(const ProviderInstance &)> known; // what it last said; default rememberedPairedHelperBuild
        std::function<bool()> automatic;                                            // settings.json's update_hosts
        std::function<bool()> busy; // a run is going or waiting (any host: the queue does not say which); default: always busy
        // The verified source, on the worker thread; default fetchHelperUpdateSource(thisFugueReleaseTag(), pins).
        std::function<Result<SignedRelease>(const std::function<bool()> &cancelled)> source;
        // The shell for a host, on the worker thread; default an SshShell (BatchMode, the entry's jump host).
        std::function<std::unique_ptr<RemoteShell>(const ManagedHost &, const std::function<bool()> &cancelled)> shell;
        // What the new helper answers, called on the window's thread (it may be asynchronous): default a describe of the entry as it
        // will be saved (a fresh ssh session for an ssh host), asked for up to a minute. Its build must then be `pins`.
        std::function<void(const ProviderInstance &candidate, std::function<void(const Result<Description> &)> done)> verify;
        QString providersPath; // empty: providersPath()
        // The ONNX CUDA add-on of each host (engine/host_addon.h): installed in the background once the helper answers. Default: the process's.
        std::shared_ptr<HostAddons> addons;
        std::optional<EnginePins> pins;
        // Ends this Fugue's own session to the host of an entry, calling `done` on the window's thread once it is gone (or after a limit);
        // default: an ssh host's SshSession::stopAndWait, up to 15 s; at once for any other entry.
        std::function<void(const ProviderInstance &, std::function<void()> done)> endSession;
    };

    explicit HostUpdates(Seams seams, QObject *parent = nullptr);
    ~HostUpdates() override;

    QVariantMap hosts() const { return m_hosts; }
    // Updates the host of this entry now (the person's click). Nothing for an entry that is not managed or already updating.
    Q_INVOKABLE void update(const QString &name);
    // Installs the helper on the ssh host of this entry now (Settings' "Install helper", when a Test said there is none): the same run as
    // update(), in pairing's install mode (engine/helper_update.h UpdateMode::Install), with the host's own model folders. Nothing for an
    // entry that is not an ssh host, or already running. On success the entry is managed, so updates are offered for it from then on.
    Q_INVOKABLE void install(const QString &name);
    // The first Test of a host found no helper: installs it on its own, once per host in a process (a failure shows its error and the
    // chip stays for a retry; it is not tried again). Returns whether an install was started.
    bool installAutomatically(const QString &name);
    // Takes the helper off the host of this managed entry (Settings' trash, "Uninstall"; engine/helper_update.h uninstallHelper), once
    // this Fugue's own ssh session to it has ended (a program in use is not removed). The row's line says each step and how it ended;
    // `uninstalled` says how it ended, and the entry is then the caller's to remove. False, and nothing done, for an entry Fugue did not
    // install, or one already busy.
    bool uninstall(const QString &name);
    bool running() const;
public slots:
    // Reads the entries and what each host last said again; starts the automatic updates when update_hosts is on.
    void refresh();
public:
    // How to tell that a run is going or waiting (the window's run queue); refresh() follows.
    void setBusy(std::function<bool()> busy);

signals:
    void changed();
    // An update ended; `ok` when the host now runs the new helper (the provider entry may have changed: reload it).
    void finished(const QString &name, bool ok, bool install);
    // An install or update began (the row's Test line is stale from here on).
    void started(const QString &name, bool install);
    // An update or install that Fugue started on its own (update_hosts, or the first Test of a host with no helper) ended: one line for
    // the window's notice ("Updated gx10's helper to this Fugue's build." or why it did not).
    void automaticNotice(const QString &line);
    // An uninstall ended (`ok`: the helper is off the host); the entry is still in the list.
    void uninstalled(const QString &name, bool ok);

private:
    void setHost(const QString &name, const QVariantMap &fields);
    void installAddonAfter(const QString &name, const ManagedHost &managed, const PairOutcome &outcome);
    void start(const ProviderInstance &instance, const ManagedHost &managed, bool install = false, bool automatic = false);
    void runOnWorker(std::function<void()> work); // on a thread of its own, waited for when this object goes

    Seams m_seams;
    QVariantMap m_hosts;
    QSet<QString> m_autoTried; // name + the build it reported, for the automatic updates
    std::shared_ptr<std::atomic<bool>> m_busyNow = std::make_shared<std::atomic<bool>>(true); // the last answer of `busy`, read by the worker
    QSet<QString> m_installTried; // hosts whose helper was installed on its own once in this process
    QSet<QString> m_running;
    std::shared_ptr<std::atomic<bool>> m_stopping;
    QList<QThread *> m_threads;
};

} // namespace fugue
