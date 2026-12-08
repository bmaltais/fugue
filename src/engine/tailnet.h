#pragma once

// The computers of this computer's Tailscale network, for the computer field of "Run AI models on another computer" (Settings >
// Providers > Add a computer or service, spec 8.7). `tailscale status --json` is run once when the field opens, with a 2 s limit,
// never in the background; what it says is shown and dropped: nothing is saved or sent anywhere. Tailscale is never required: without
// the command the field is a plain text box.

#include "engine/providers.h"

#include <QByteArray>
#include <QDateTime>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>

namespace fugue {

struct TailnetPeer {
    QString name;       // the MagicDNS short name, what ssh is given: "gx10-f5f4" (a phone's HostName can be "localhost")
    QString dns;        // "gx10-f5f4.taild10b64.ts.net", no final dot
    QString os;         // as tailscale says it: "linux", "macOS", "windows", "iOS", "android"
    bool online = false;
    QDateTime lastSeen; // invalid when tailscale has none (an online peer says year 1)
};

enum class TailnetState { Running, NotInstalled, LoggedOut, Failed };

struct Tailnet {
    TailnetState state = TailnetState::Failed;
    QList<TailnetPeer> peers; // every peer but this computer, by name
    QString detail;           // Failed: the raw error, for Details
};

// One run of `tailscale <arguments>`: `started` is false when there is no tailscale to run, `finished` false when it overran the limit.
struct TailnetRun {
    bool started = false;
    bool finished = false;
    int exitCode = -1;
    QByteArray out;
    QByteArray err;
};
using TailnetRunner = std::function<TailnetRun(const QStringList &arguments, int timeoutMs)>;

// The real one: `tailscale` from PATH, through QProcess.
TailnetRunner tailscaleRunner();
// Whether there is a `tailscale` on PATH (the field is a combobox only then). Runs nothing.
bool tailscaleInstalled();

// What `tailscale status --json` says (pure): Running with its peers, LoggedOut when BackendState is not Running, Failed when it is not
// that JSON.
Tailnet parseTailnetStatus(const QByteArray &json);

// Runs `tailscale status --json` through `runner` (2 s) and parses it.
Tailnet tailnetPeers(const TailnetRunner &runner);

// A peer as a row of the field.
struct TailnetChoice {
    TailnetPeer peer;
    bool choosable = false; // Linux; an offline one too (its Test says it is offline)
    QString line;           // "Linux · online", "Linux · offline, last seen 3 days ago", "macOS · the Fugue helper needs Linux"
    QString added;          // the entry already on that machine (machineOf), whose group "Added: show it" opens; empty when none
};

struct TailnetChoices {
    QList<TailnetChoice> rows; // online Linux, offline Linux, then the others, each by name
    int devices = 0;           // phones and tablets, not listed
};

// The rows of the field: `instances` marks the machines already added, `omarchyHosts` (omarchyNetworkHosts) those running
// omarchy-local-ai, `now` dates "last seen".
TailnetChoices tailnetChoices(const QList<TailnetPeer> &peers, const QList<ProviderInstance> &instances, const QStringList &omarchyHosts,
                              const QDateTime &now);

} // namespace fugue
