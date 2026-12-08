#include "engine/tailnet.h"

#include "engine/provider_machine.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>

#include <algorithm>

namespace fugue {

namespace {

constexpr int kTimeoutMs = 2000;

TailnetPeer peerOf(const QJsonObject &node) {
    TailnetPeer peer;
    peer.dns = node.value("DNSName").toString();
    if (peer.dns.endsWith(QLatin1Char('.')))
        peer.dns.chop(1);
    // The MagicDNS name, not HostName: an iPhone's HostName is "localhost", and ssh is given the name the tailnet resolves.
    peer.name = peer.dns.isEmpty() ? node.value("HostName").toString() : peer.dns.section(QLatin1Char('.'), 0, 0);
    peer.os = node.value("OS").toString();
    peer.online = node.value("Online").toBool();
    const QDateTime seen = QDateTime::fromString(node.value("LastSeen").toString(), Qt::ISODateWithMs);
    if (seen.isValid() && seen.date().year() > 1) // an online peer says 0001-01-01
        peer.lastSeen = seen;
    return peer;
}

bool isLinux(const QString &os) { return os.compare(QLatin1String("linux"), Qt::CaseInsensitive) == 0; }

bool isDevice(const QString &os) {
    for (const char *each : {"iOS", "android", "tvOS", "iPadOS"})
        if (os.compare(QLatin1String(each), Qt::CaseInsensitive) == 0)
            return true;
    return false;
}

QString osTitle(const QString &os) {
    if (isLinux(os))
        return QStringLiteral("Linux");
    if (os.compare(QLatin1String("windows"), Qt::CaseInsensitive) == 0)
        return QStringLiteral("Windows");
    if (os.compare(QLatin1String("freebsd"), Qt::CaseInsensitive) == 0)
        return QStringLiteral("FreeBSD");
    return os.isEmpty() ? QCoreApplication::translate("fugue::Tailnet", "Unknown system") : os;
}

QString ago(const QDateTime &when, const QDateTime &now) {
    const qint64 minutes = std::max<qint64>(1, when.secsTo(now) / 60);
    if (minutes < 60)
        return QCoreApplication::translate("fugue::Tailnet", "%1 min ago").arg(minutes);
    if (minutes < 24 * 60)
        return QCoreApplication::translate("fugue::Tailnet", "%1 h ago").arg(minutes / 60);
    return QCoreApplication::translate("fugue::Tailnet", "%n days ago", nullptr, int(minutes / (24 * 60)));
}

QString lineOf(const TailnetPeer &peer, const QDateTime &now) {
    const QString os = osTitle(peer.os);
    if (!isLinux(peer.os))
        return QCoreApplication::translate("fugue::Tailnet", "%1 · the Fugue helper needs Linux").arg(os);
    if (peer.online)
        return QCoreApplication::translate("fugue::Tailnet", "%1 · online").arg(os);
    return peer.lastSeen.isValid() ? QCoreApplication::translate("fugue::Tailnet", "%1 · offline, last seen %2").arg(os, ago(peer.lastSeen, now)) : QCoreApplication::translate("fugue::Tailnet", "%1 · offline").arg(os);
}

// The order of the rows: online Linux, offline Linux, the rest.
int rank(const TailnetPeer &peer) { return !isLinux(peer.os) ? 2 : peer.online ? 0 : 1; }

} // namespace

TailnetRunner tailscaleRunner() {
    return [](const QStringList &arguments, int timeoutMs) {
        TailnetRun run;
        const QString program = QStandardPaths::findExecutable(QStringLiteral("tailscale"));
        if (program.isEmpty())
            return run;
        QProcess process;
        process.start(program, arguments);
        run.started = process.waitForStarted(timeoutMs);
        if (!run.started)
            return run;
        run.finished = process.waitForFinished(timeoutMs);
        if (!run.finished) {
            process.kill();
            process.waitForFinished(100);
            return run;
        }
        run.exitCode = process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -1;
        run.out = process.readAllStandardOutput();
        run.err = process.readAllStandardError();
        return run;
    };
}

bool tailscaleInstalled() { return !QStandardPaths::findExecutable(QStringLiteral("tailscale")).isEmpty(); }

Tailnet parseTailnetStatus(const QByteArray &json) {
    Tailnet tailnet;
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(json, &error);
    const QJsonObject status = document.object();
    if (error.error != QJsonParseError::NoError || !status.contains(QLatin1String("BackendState"))) {
        tailnet.detail = error.error != QJsonParseError::NoError ? error.errorString() : QStringLiteral("no BackendState in tailscale's answer");
        return tailnet;
    }
    if (status.value("BackendState").toString() != QLatin1String("Running")) {
        tailnet.state = TailnetState::LoggedOut;
        return tailnet;
    }
    tailnet.state = TailnetState::Running;
    const TailnetPeer self = peerOf(status.value("Self").toObject());
    const QJsonObject peers = status.value("Peer").toObject();
    for (auto it = peers.begin(); it != peers.end(); ++it) {
        const TailnetPeer peer = peerOf(it.value().toObject());
        if (!peer.name.isEmpty() && peer.dns != self.dns) // this computer is never listed
            tailnet.peers << peer;
    }
    std::sort(tailnet.peers.begin(), tailnet.peers.end(), [](const TailnetPeer &a, const TailnetPeer &b) { return a.name < b.name; });
    return tailnet;
}

Tailnet tailnetPeers(const TailnetRunner &runner) {
    const TailnetRun run = runner({QStringLiteral("status"), QStringLiteral("--json")}, kTimeoutMs);
    Tailnet tailnet;
    if (!run.started) {
        tailnet.state = TailnetState::NotInstalled;
        return tailnet;
    }
    if (!run.finished) {
        tailnet.detail = QStringLiteral("tailscale status did not answer within 2 s");
        return tailnet;
    }
    // A stopped tailscale still answers with its BackendState; a daemon that is not running exits 1 with a line on stderr.
    tailnet = parseTailnetStatus(run.out);
    if (tailnet.state == TailnetState::Failed && run.exitCode != 0)
        tailnet.detail = QString::fromUtf8(run.err).trimmed();
    return tailnet;
}

TailnetChoices tailnetChoices(const QList<TailnetPeer> &peers, const QList<ProviderInstance> &instances, const QStringList &omarchyHosts,
                              const QDateTime &now) {
    TailnetChoices choices;
    for (const TailnetPeer &peer : peers) {
        if (isDevice(peer.os)) {
            ++choices.devices;
            continue;
        }
        TailnetChoice choice;
        choice.peer = peer;
        choice.choosable = isLinux(peer.os);
        choice.line = lineOf(peer, now);
        if (omarchyHosts.contains(peer.name, Qt::CaseInsensitive))
            choice.line = QCoreApplication::translate("fugue::Tailnet", "%1 · omarchy-local-ai found there").arg(choice.line);
        // The machine an ssh entry to this peer would be on: the same rule as the list's groups, so "Added" is the group it opens.
        ProviderInstance probe;
        probe.type = QStringLiteral("ssh");
        probe.address = QStringLiteral("ssh://") + peer.name;
        const Machine machine = machineOf(probe);
        const auto found = std::find_if(instances.cbegin(), instances.cend(), [&](const ProviderInstance &each) { return machineOf(each) == machine; });
        if (found != instances.cend())
            choice.added = found->name;
        choices.rows << choice;
    }
    std::stable_sort(choices.rows.begin(), choices.rows.end(), [](const TailnetChoice &a, const TailnetChoice &b) { return rank(a.peer) < rank(b.peer); });
    return choices;
}

} // namespace fugue
