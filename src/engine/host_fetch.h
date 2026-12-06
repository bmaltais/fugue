#pragma once

// Getting a model on a paired host by its source (spec 8.7 "Fetching on a host", 6.6; #735 step 2): the host's helper downloads it
// into its own `--cache` (helper/README.md, "Fetching models"), checks the size and the sha256 the workflow names, and lists it. Fugue
// sends the name, the source, the size and the hash, polls the progress, and keeps the host's new list so readiness turns "on <host>".
// The person agreed to the download in Get ready (the same licence and size lines as a local one); the host decides what it fetches
// (https, an allow-list of sources, the quota): a refusal comes back as the download's error.

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QUrl>

#include <functional>

#include "engine/error.h"
#include "engine/host_models.h"

namespace fugue {

// Whether a host's helper takes a model file of this name or path, fetched or sent to it: its list (helper/src/fetch.h,
// fetchableName), which leaves out the pickle formats, whose loading can run code. ONNX graphs and their external weights
// (.onnx.data, .onnx_data) are trusted and in it (the owner's decision, 2026-12-05), and so is SAM 2.1's .zip bundle (image.segment
// unpacks two graphs from it by fixed names).
bool hostTakesFile(const QString &name);

// A paired host that can fetch this source: its last list (kept, never asked here) says it has a cache, the room for `size` and the
// source's host in its allow-list.
struct HostFetchOffer {
    QString host;
    qint64 freeBytes = -1;  // room left in the host's cache; -1 unknown
};

// The offers for one source of `size` bytes, from the kept lists of `instances` (paired, enabled helpers), in their order. Nothing for a
// source that cannot be fetched on a host at all (not https, a Hugging Face file named by a branch, no size).
QList<HostFetchOffer> hostFetchOffers(const QList<ProviderInstance> &instances, const HostModelCache &cache, const QUrl &source, qint64 size);
// The same over the providers.json of now; empty (asks nothing) when no paired helper is configured.
using HostFetchFn = std::function<QList<HostFetchOffer>(const QUrl &source, qint64 size)>;
HostFetchFn hostFetchFunction(const HostModelCache &cache);

// A Hugging Face source Fugue sends: https://huggingface.co/<owner>/<repo>/resolve/<40 hex>/<file> (a commit, not a branch).
bool isPinnedHubSource(const QUrl &source);
// A GitHub release asset at a fixed tag: https://github.com/<owner>/<repo>/releases/download/<tag>/<asset>, never "latest".
bool isPinnedGithubReleaseSource(const QUrl &source);

struct HostFetchJob {
    QString name;    // on the host: "<folder>/<file>", the folder as the host's layout names it ("diffusion_models/z.gguf")
    QString sha256;  // hex, with or without "sha256:"
    qint64 size = 0;
    QUrl source;
};

// Fetches on `instance`, blocking with its own event loop (call it from a thread that may block). `progress` hears received and total
// (at most every `pollMs`); `cancelled` is polled, and a stop asks the host to cancel (asked again on each poll until it says it stopped; the host removes the part). A status poll that gets no answer is asked again up to 3 times. On success the host's
// list is read again and kept (HostModelCache::record) so the file shows as there. Errors: download_failed with the host's words, cancelled,
// provider_unreachable. `make`, `pollMs` and `keepIn` (the cache the new list goes to; default the shared one) are for tests.
Errors fetchOnHost(const ProviderInstance &instance, const HostFetchJob &job, const std::function<void(qint64 received, qint64 total)> &progress,
                   const std::function<bool()> &cancelled, const HostModelCache::Make &make = {}, int pollMs = 500, HostModelCache *keepIn = nullptr);

// A model this computer sends the host itself, when no source is known for it (#756): the helper's `upload_*` operations with "kind": "model",
// chunked, resumable, checked against `sha256` by the host, into the same cache a fetch writes to.
struct HostUploadJob {
    QString name;    // on the host: "<folder>/<file>"
    QString sha256;  // hex, with or without "sha256:"; of the file at `path`
    qint64 size = 0;
    QString path;    // the file on this computer
};

// Uploads on `instance`, blocking with its own event loop, as fetchOnHost does: `progress` hears the bytes the host has and the total, `cancelled`
// is polled (a stop asks the host to drop the part), and on success the host's list is read again and kept so the file shows as there. Errors:
// upload_failed with the host's words, cancelled, provider_unreachable. `make` and `keepIn` are for tests.
Errors uploadOnHost(const ProviderInstance &instance, const HostUploadJob &job, const std::function<void(qint64 sent, qint64 total)> &progress,
                    const std::function<bool()> &cancelled, const HostModelCache::Make &make = {}, int pollMs = 250, HostModelCache *keepIn = nullptr);

} // namespace fugue
