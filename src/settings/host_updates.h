#pragma once

// "Update <host>" in Settings > Providers, and the automatic updates of settings.json's update_hosts (spec 8.7, "Keeping managed hosts
// up to date"). The decisions are engine/helper_update.h's; this runs them for the window: one update at a time per host, off the
// window's thread (pairing's steps block on ssh), with its progress and errors as one line per host for QML.
//
// What a host's helper is comes from what it last said (rememberedPairedHelperBuild: a run, a Test, a probe), so opening Settings never
// opens an ssh session only to ask. An offer is made for a managed, enabled host whose last answer is another engine build; with
// update_hosts on, refresh() starts the update itself, once per host and build in a process, so a host whose update fails is not
// tried in a loop.

#include <QObject>
#include <QSet>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <functional>
#include <memory>
#include <optional>

#include "engine/helper_update.h"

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
        // The verified source, on the worker thread; default fetchHelperUpdateSource(thisFugueReleaseTag(), pins).
        std::function<Result<SignedRelease>(const std::function<bool()> &cancelled)> source;
        // The shell for a host, on the worker thread; default an SshShell (BatchMode, the entry's jump host).
        std::function<std::unique_ptr<RemoteShell>(const ManagedHost &, const std::function<bool()> &cancelled)> shell;
        // Whether the new helper answers, called on the window's thread (it may be asynchronous): default a describe of the entry as it
        // will be saved (a fresh ssh session for an ssh host), asked for up to a minute.
        std::function<void(const ProviderInstance &candidate, std::function<void(const Errors &)> done)> verify;
        QString providersPath; // empty: providersPath()
        std::optional<EnginePins> pins;
    };

    explicit HostUpdates(Seams seams, QObject *parent = nullptr);
    ~HostUpdates() override;

    QVariantMap hosts() const { return m_hosts; }
    // Reads the entries and what each host last said again; starts the automatic updates when update_hosts is on.
    Q_INVOKABLE void refresh();
    // Updates the host of this entry now (the person's click). Nothing for an entry that is not managed or already updating.
    Q_INVOKABLE void update(const QString &name);
    bool running() const;

signals:
    void changed();
    // An update ended; `ok` when the host now runs the new helper (the provider entry may have changed: reload it).
    void finished(const QString &name, bool ok);

private:
    void setHost(const QString &name, const QVariantMap &fields);
    void start(const ProviderInstance &instance, const ManagedHost &managed);

    Seams m_seams;
    QVariantMap m_hosts;
    QSet<QString> m_autoTried; // name + the build it reported, for the automatic updates
    QSet<QString> m_running;
    std::shared_ptr<std::atomic<bool>> m_stopping;
    QList<QThread *> m_threads;
};

} // namespace fugue
