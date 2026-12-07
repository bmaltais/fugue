#include "engine/host_fetch.h"

#include <algorithm>

#include <QEventLoop>
#include <QJsonArray>
#include <QPointer>
#include <QRegularExpression>
#include <QTimer>

#include "engine/paths.h"
#include "engine/remote_helper_provider.h"

namespace fugue {

bool isPinnedHubSource(const QUrl &source) {
    static const QRegularExpression path(QStringLiteral("^/[^/]+/[^/]+/resolve/[0-9a-f]{40}/.+$"));
    return source.scheme() == QLatin1String("https") && source.host().toLower() == QLatin1String("huggingface.co") && source.port() < 0 &&
           source.userInfo().isEmpty() && !source.hasQuery() && !source.hasFragment() && path.match(source.path(QUrl::FullyEncoded)).hasMatch();
}

bool isPinnedGithubReleaseSource(const QUrl &source) {
    // https://github.com/<owner>/<repo>/releases/download/<tag>/<asset>: the helper's rule (githubReleasePathOk in helper/src/fetch.h), a fixed tag.
    static const QRegularExpression path(QStringLiteral("^/[A-Za-z0-9._+~-]+/[A-Za-z0-9._+~-]+/releases/download/([A-Za-z0-9._+~-]+)/[A-Za-z0-9._+~-]+$"));
    if (source.scheme() != QLatin1String("https") || source.host().toLower() != QLatin1String("github.com") || source.port() >= 0 ||
        !source.userInfo().isEmpty() || source.hasQuery() || source.hasFragment())
        return false;
    const QRegularExpressionMatch match = path.match(source.path(QUrl::FullyEncoded));
    if (!match.hasMatch() || match.captured(1).compare(QLatin1String("latest"), Qt::CaseInsensitive) == 0)
        return false;
    for (const QString &part : source.path(QUrl::FullyEncoded).split(QLatin1Char('/')))
        if (part == QLatin1String(".") || part == QLatin1String(".."))
            return false;
    return true;
}

bool hostTakesFile(const QString &name) {
    static const QStringList taken{QStringLiteral(".safetensors"), QStringLiteral(".gguf"),      QStringLiteral(".sft"),
                                   QStringLiteral(".json"),        QStringLiteral(".onnx"),      QStringLiteral(".onnx.data"),
                                   QStringLiteral(".onnx_data"),   QStringLiteral(".zip")};
    const QString lower = name.toLower();
    return std::any_of(taken.cbegin(), taken.cend(), [&lower](const QString &ext) { return lower.endsWith(ext); });
}

QList<HostFetchOffer> hostFetchOffers(const QList<ProviderInstance> &instances, const HostModelCache &cache, const QUrl &source, qint64 size) {
    QList<HostFetchOffer> offers;
    if (size <= 0 || source.scheme() != QLatin1String("https") || source.port() >= 0 || !source.userInfo().isEmpty())
        return offers;
    const QString host = source.host().toLower();
    if (!hostTakesFile(source.path()))
        return offers;
    if (host == QLatin1String("huggingface.co") && !isPinnedHubSource(source))
        return offers; // a moving branch: what the host would get is not what the workflow's hash names
    if (host == QLatin1String("github.com") && !isPinnedGithubReleaseSource(source))
        return offers; // a page, a branch file or the moving "latest": not what the workflow's hash names
    for (const ProviderInstance &instance : instances) {
        if (!instance.enabled || !isPairedHelper(instance))
            continue;
        const HostModelList list = cache.cached(instance);
        if (!list.supported || !list.known() || !list.fetchEnabled || !list.fetchHosts.contains(host))
            continue;
        if (list.fetchFreeBytes >= 0 && list.fetchFreeBytes < size)
            continue; // would not fit: the row says only "Download here"
        offers.append({instance.name, list.fetchFreeBytes});
    }
    return offers;
}

HostFetchFn hostFetchFunction(const HostModelCache &cache) {
    QList<ProviderInstance> paired;
    if (const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providersPath()); loaded.ok())
        for (const ProviderInstance &instance : loaded.value())
            if (instance.enabled && isPairedHelper(instance))
                paired.append(instance);
    if (paired.isEmpty())
        return {};
    return [&cache, paired](const QUrl &source, qint64 size) { return hostFetchOffers(paired, cache, source, size); };
}

Errors fetchOnHost(const ProviderInstance &instance, const HostFetchJob &job, const std::function<void(qint64, qint64)> &progress,
                   const std::function<bool()> &cancelled, const HostModelCache::Make &make, int pollMs, HostModelCache *keepIn) {
    Result<std::shared_ptr<Provider>> made = make ? make(instance) : createProvider(instance);
    if (!made)
        return made.errors();
    const std::shared_ptr<Provider> provider = made.value();
    auto *remote = dynamic_cast<RemoteHelperProvider *>(provider.get());
    if (!remote)
        return Errors{makeError(QStringLiteral("download_failed"), QStringLiteral("%1 is not a Fugue helper on a paired host.").arg(instance.name))};
    const SshSession::Hold held = remote->holdSession(); // the host works between the polls: its session is not restarted under it

    QString hash = job.sha256;
    if (hash.startsWith(QLatin1String("sha256:")))
        hash = hash.mid(7);
    QEventLoop loop;
    Errors errors;
    bool finished = false;
    bool stopRequested = false;
    const auto end = [&](Errors result) {
        if (finished)
            return;
        finished = true;
        errors = std::move(result);
        loop.quit();
    };
    const auto failed = [&](const Error &error) {
        return Errors{makeError(error.code == QLatin1String("provider_unreachable") ? error.code : QStringLiteral("download_failed"),
                                QStringLiteral("%1 could not get %2: %3").arg(instance.name, job.name, error.message),
                                error.code == QLatin1String("not_found")
                                    ? QStringLiteral("Its helper is too old to fetch models; update it (`fugue pair`).")
                                : error.code == QLatin1String("fetch_disabled")
                                    ? QStringLiteral("Start its helper with --cache DIR to let it fetch models.")
                                    : QString())};
    };

    // After the file is in place: the host's list again, so readiness sees it.
    const auto refreshed = [&] {
        remote->listModels(false, {}, [&](const Result<QJsonObject> &answer) {
            if (answer)
                (keepIn ? *keepIn : HostModelCache::shared()).record(instance, answer.value());
            end({});
        });
    };

    bool polling = false;
    int stuck = 0; // polls, since a stop was asked, that found the last status request still unanswered
    int lost = 0; // status polls in a row that got no answer: a few are a hiccup of the line, not the end of the download
    QTimer poll;
    const auto ask = [&] {
        if (finished)
            return;
        // Asked on every poll until the host says it stopped: one cancel that did not arrive must not leave the download running.
        if (cancelled && cancelled()) {
            stopRequested = true;
            if (!polling || stuck == 0)
                remote->fetchCancel(job.name, [](const Result<QJsonObject> &) {});
            // A status request that never answers (a host that went away) must not hold the stop for its own timeout: after a few polls the
            // stop ends the wait. The provider and its pending requests go with this call; the host removes the part when it reads the cancel.
            if (polling && ++stuck >= 3)
                return end(Errors{makeError(QStringLiteral("cancelled"), QStringLiteral("Stopped. %1 did not answer; it removes what it had of %2 when it can.").arg(instance.name, job.name))});
        }
        if (polling)
            return;
        polling = true;
        remote->fetchStatus(job.name, [&](const Result<QJsonObject> &answer) {
            polling = false;
            if (finished)
                return;
            if (!answer) {
                if (++lost < 4 && answer.error().code != QLatin1String("not_found") && !answer.error().code.startsWith(QLatin1String("fetch_")))
                    return; // the next poll asks again
                return end(failed(answer.error()));
            }
            lost = 0;
            const QString state = answer->value("state").toString();
            const qint64 got = qint64(answer->value("received").toDouble());
            const qint64 all = qint64(answer->value("size").toDouble());
            if (progress)
                progress(got, all > 0 ? all : job.size);
            if (state == QLatin1String("done"))
                return refreshed();
            if (state == QLatin1String("cancelled"))
                return end(Errors{makeError(QStringLiteral("cancelled"), QStringLiteral("Stopped. %1 removed what it had of %2.").arg(instance.name, job.name))});
            if (state == QLatin1String("failed")) {
                const QJsonObject error = answer->value("error").toObject();
                return end(failed(makeError(error.value("code").toString(), error.value("message").toString(QStringLiteral("the download failed")))));
            }
        });
    };
    QObject::connect(&poll, &QTimer::timeout, &loop, ask);
    // Before the first poll (the fetch request itself has not answered) a stop is noticed too.
    QTimer watch;
    QObject::connect(&watch, &QTimer::timeout, &loop, [&] {
        if (!finished && !poll.isActive() && cancelled && cancelled())
            end(Errors{makeError(QStringLiteral("cancelled"), QStringLiteral("Stopped before %1 answered.").arg(instance.name))});
    });
    watch.start(pollMs);

    remote->fetchModel(QJsonObject{{"name", job.name}, {"sha256", hash}, {"size", double(job.size)}, {"source", job.source.toString(QUrl::FullyEncoded)}},
                       [&](const Result<QJsonObject> &answer) {
                           if (!answer)
                               return end(failed(answer.error()));
                           if (answer->value("state").toString() == QLatin1String("done"))
                               return refreshed(); // the host had it already
                           poll.start(pollMs);
                           ask();
                       });
    if (!finished)
        loop.exec();
    poll.stop();
    watch.stop();
    return errors;
}

Errors uploadOnHost(const ProviderInstance &instance, const HostUploadJob &job, const std::function<void(qint64, qint64)> &progress,
                    const std::function<bool()> &cancelled, const HostModelCache::Make &make, int pollMs, HostModelCache *keepIn) {
    Result<std::shared_ptr<Provider>> made = make ? make(instance) : createProvider(instance);
    if (!made)
        return made.errors();
    const std::shared_ptr<Provider> provider = made.value();
    auto *remote = dynamic_cast<RemoteHelperProvider *>(provider.get());
    if (!remote)
        return Errors{makeError(QStringLiteral("upload_failed"), QStringLiteral("%1 is not a Fugue helper on a paired host.").arg(instance.name))};
    const SshSession::Hold held = remote->holdSession(); // the host works between the polls: its session is not restarted under it

    QEventLoop loop;
    Errors errors;
    bool finished = false;
    const auto end = [&](Errors result) {
        if (finished)
            return;
        finished = true;
        errors = std::move(result);
        loop.quit();
    };
    const auto failed = [&](const Errors &why) {
        const Error error = why.value(0);
        if (error.code == QLatin1String("cancelled") || error.code == QLatin1String("provider_unreachable"))
            return why;
        return Errors{makeError(QStringLiteral("upload_failed"), QStringLiteral("%1 could not take %2: %3").arg(instance.name, job.name, error.message),
                                error.code == QLatin1String("not_found") ? QStringLiteral("Its helper is too old to take models by upload; update it (`fugue pair`).")
                                : error.code == QLatin1String("fetch_disabled") ? QStringLiteral("Start its helper with --cache DIR to let it keep models.")
                                : error.code == QLatin1String("fetch_exists") ? QStringLiteral("A different file of that name is on the host; it is not replaced.")
                                                                              : QString())};
    };

    // A stop is noticed on a timer; the provider then asks the host to drop the part and ends the upload as cancelled.
    std::function<void()> stop;
    QTimer watch;
    QObject::connect(&watch, &QTimer::timeout, &loop, [&] {
        if (!finished && stop && cancelled && cancelled()) {
            watch.stop();
            stop();
        }
    });
    watch.start(pollMs);
    stop = remote->uploadModel(job.path, job.name, job.sha256, job.size, [&](qint64 sent) {
        if (progress)
            progress(sent, job.size);
    }, [&](const Result<Nothing> &result) {
        if (!result)
            return end(failed(result.errors()));
        // After the file is in place: the host's list again, so readiness sees it.
        remote->listModels(false, {}, [&](const Result<QJsonObject> &answer) {
            if (answer)
                (keepIn ? *keepIn : HostModelCache::shared()).record(instance, answer.value());
            end({});
        });
    });
    if (!finished)
        loop.exec();
    watch.stop();
    return errors;
}

} // namespace fugue
