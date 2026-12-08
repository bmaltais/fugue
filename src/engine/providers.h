#pragma once

// Provider instances (spec 8.2) and choosing one to serve a capability (8.3 to 8.5).
//
// Selection is a pure function over descriptions already fetched: the scheduler calls
// describe() on each instance, then selectProvider() for each provider node. When nothing can
// serve the node the error says what is missing and how to fix it (8.5).

#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>
#include <optional>

#include "engine/provider.h"

namespace fugue {

struct OmarchyPaths; // omarchy_provider.h

// One entry of ~/.config/fugue/providers.json.
struct ProviderInstance {
    QString name;         // unique; what pins name
    QString type;         // the provider module id, e.g. omarchy
    QString address;      // empty means the module's default (for omarchy: this machine)
    QString key;          // lives only in providers.json, never in a workflow or export
    bool enabled = true;  // absent means enabled
    QJsonObject settings; // every other field, as the module declares them
    QString pod;          // a RunPod instance's ready pod (resolveRunPodInstances), never saved: what is kept of a host is that pod's
};

// The standard path, $XDG_CONFIG_HOME/fugue/providers.json (~/.config/fugue/providers.json).
QString providersPath();

// The list in the user's order. Errors are invalid_document, one per bad entry.
Result<QList<ProviderInstance>> parseProviderInstances(const QJsonObject &document);

// Reads and parses a providers.json. A missing file gives defaultProviderInstances(), read
// from Omarchy's state in `omarchy` (OmarchyPaths::standard() when not given). A file that
// is there wins entirely: nothing is added to it. Nothing here writes the file.
Result<QList<ProviderInstance>> loadProviderInstances(const QString &path);
Result<QList<ProviderInstance>> loadProviderInstances(const QString &path, const OmarchyPaths &omarchy);

// What a machine with no providers.json gets (spec 8.2): "This machine" (type omarchy, no
// address), then one omarchy instance per host omarchy-local-ai's network.json says this
// machine is paired with, named after the host, at https://<its dns name> (what the omarchy
// provider matches a paired host's models by), in the hosts' name order. A paired host that
// is offline is kept, so its models show as offline and a pin on it stays valid. A
// network.json that is missing adds no host (none is paired); one that cannot be read adds
// none either, for now: pairedHostsProblem() says so. Last, when a fugue-helper is installed
// (helperProgram), "Fugue helper" (type fugue-helper): after the model servers, so "any ready
// model" stays theirs.
QList<ProviderInstance> defaultProviderInstances();
QList<ProviderInstance> defaultProviderInstances(const OmarchyPaths &omarchy);

// Why the paired hosts of defaultProviderInstances() are unknown right now: network.json is
// there but does not read (omarchy-agent-local may be rewriting it). Empty when it reads or
// is missing. Defaults made meanwhile lack the hosts, so they must not be written to
// providers.json, where a file that is there wins for good.
QString pairedHostsProblem();
QString pairedHostsProblem(const OmarchyPaths &omarchy);

// Every host network.json lists (omarchy-local-ai runs there), paired or not, by its short name; none when the file is missing or does
// not read.
QStringList omarchyNetworkHosts(const OmarchyPaths &omarchy);

// The names an instance may not be given: "local" and "auto" are what Run on and `--on` read as This computer and Automatic, so an
// instance of that name could never be chosen as a target (case ignored, so a name cannot read as one either).
bool isReservedInstanceName(const QString &name);
inline QString reservedInstanceNameMessage(const QString &name) {
    return QStringLiteral("\"%1\" is a name Run on uses (This computer, Automatic): choose another name for the provider.").arg(name.trimmed());
}

// A `fugue-helper` instance with an address is a helper on a paired host (8.10), reached over
// http: {"name": "gx10", "type": "fugue-helper", "address": "http://host:port", "key": "..."}.
// Without an address it is the helper on this machine.
//
// A helper on a paired host (#395): type `fugue-helper` (not an omarchy instance, which serves models by name, 8.7, nor a provider
// module) with an address that is not this machine's.
bool isPairedHelper(const ProviderInstance &instance);
// Asking this instance starts an ssh session: an `ssh` host, or a RunPod pod that is ready (its address is ssh://).
bool usesSshSession(const ProviderInstance &instance);
// The first enabled paired helper's name. Empty when there is none.
QString pairedHelperName(const QList<ProviderInstance> &instances);

// What a paired helper last said in `describe`, kept in <stateDir>/paired_helpers.json by the instance's name and address: its engine id
// (which is in every cache key made on it) and the capabilities it offered. A host that is down cannot be asked either, and a result
// that was made on it stays in the cache under that engine id (#492); the capabilities say that it could never serve some node (#491).
// Nothing is written when it is the same as before. Only a paired helper is remembered.
void rememberPairedHelper(const ProviderInstance &instance, const Description &description);
// Signal `changed()` whenever rememberPairedHelper wrote something new (a host said another build); on the application's thread.
QObject *pairedHelperNotifier();
std::optional<Description> rememberedPairedHelper(const ProviderInstance &instance);
// The same, only when the memo holds the helper's build (its describe's `build`, possibly empty for a helper older than the handshake);
// an entry remembered before builds were kept gives nothing: the build is not known (engine/helper_update.h).
std::optional<Description> rememberedPairedHelperBuild(const ProviderInstance &instance);

// Asks every enabled paired helper to describe itself (10 s at most each, in parallel; a test gives `make`): `done` gets the descriptions
// of those that answered, by instance name, once all have answered or given up. Each answer is remembered (rememberPairedHelper). Called
// once, from the event loop.
void probePairedHelpers(const QList<ProviderInstance> &instances, std::function<void(const QMap<QString, Description> &answered)> done,
                        std::function<Result<std::shared_ptr<Provider>>(const ProviderInstance &)> make = {});

// Makes the provider an instance is a use of: omarchy, http and fugue-helper are compiled in (8.7);
// any other type is a provider module (8.8) installed in `modulesRoot` (providerModulesDir() when
// not given) whose id it is: a stdio one is a HelperProvider that describes itself, an http one a
// RemoteHelperProvider. No other type is unknown_provider, with every module id as `valid`.
Result<std::shared_ptr<Provider>> createProvider(const ProviderInstance &instance);
Result<std::shared_ptr<Provider>> createProvider(const ProviderInstance &instance, const QString &modulesRoot);

// An instance with the outcome of its describe(). A disabled instance need not be described.
struct Candidate {
    ProviderInstance instance;
    Result<Description> description{Description{}};
    // A paired helper that does not answer now: what it said the last time it did (rememberedPairedHelper), so selection can
    // tell whether it could ever serve a node (#491) and the cache can be asked for its results (#492). Never used to run a job.
    std::optional<Description> remembered;
};

// What a provider node needs.
struct Requirement {
    QString capability;
    // Each must hold for the model: equal values, or for an array every item present.
    QJsonObject properties;
    // Like `properties`, but only a preference: with no model chosen, a ready model that has them
    // wins over one that has not, and none having them fails nothing. The node checks what it needs
    // in request() and says what else would do (Selection::preferredOffers). Generate Image: a mask.
    QJsonObject preferred;
    // The node's model input; empty means any ready model (8.4).
    QJsonObject model;
    // Pins are names only. The node's own pin wins over the workflow's (graph.provider);
    // `fugue run --provider` replaces the workflow's pin for that run.
    QString nodePin;
    QString workflowPin;
    // The node's model files are not on this machine (set by the scheduler for a node that takes
    // its model files in the job, #395): only a provider that does not share this machine's files
    // (a paired helper) can run it, and when none answers the error names the paired host that is
    // gone. A pin still wins. With no paired helper configured at all nothing changes: the node
    // reports its own model_missing.
    bool modelsElsewhere = false;
    // With `modelsElsewhere`: the paired hosts whose model list has every file the node needs (HostModelCache, #735). Of the helpers
    // that could take the node, those go first: a host that is known to have the model is chosen over one that is not asked or has not.
    QStringList hostsWithModel;
    // The workflow's "Run on: This computer" (#405): paired helpers and runpod instances are not candidates; this machine's instances are.
    bool runLocal = false;
};

struct Selection {
    QString instance;   // the instance name, which is not part of the cache key (8.3)
    QString engine;     // the engine id, which is (10.1)
    OfferedModel model; // the model resolved, with its limits and defaults
    // Whether the provider reads this machine's files (Description::sharesFilesystem): when not,
    // a stage sends model handles, not paths, and leaves the checks of the files to the host.
    bool sharesFilesystem = true;
    // "instance: model" of each ready model that has Requirement::preferred, for the node's message
    // when the one chosen does not (8.1, 14.4). Empty when nothing was preferred.
    QStringList preferredOffers;
};

// Chooses per 8.3: a pin when there is one, else the first enabled ready instance in the
// user's order. Errors: unknown_provider, capability_unavailable, model_not_running,
// model_missing, or a pinned instance's own describe error (provider_unreachable).
Result<Selection> selectProvider(const QList<Candidate> &candidates, const Requirement &requirement);

// The paired helpers among `candidates` that are enabled and do not answer, for a node whose model files are not on this machine
// (Requirement::modelsElsewhere): `couldServe` those that may still be able to serve `capability` (they never said they could not),
// in the user's order, the first being the one selectProvider names as not answering; `neverOffered` those that did not offer it when
// they last answered (#491), which are not why the node fails.
struct SilentHelpers {
    QList<const Candidate *> couldServe;
    QStringList neverOffered;
};
SilentHelpers silentPairedHelpers(const QList<Candidate> &candidates, const QString &capability);

// Whether an offered handle is the requested one: by hash when the request has one, else by
// name (a model a provider serves by name has no hash, 2.5).
bool sameModel(const QJsonObject &requested, const QJsonObject &offered);

} // namespace fugue
