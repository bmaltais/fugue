// The well-known services of Settings > Providers > "Add a computer or service" (spec 8.2): one table, here and nowhere else,
// grouped by what the person wants (another computer, a rented GPU, a cloud service, more ways to connect). A preset is only a
// starting point for an instance (name, type, address, settings); the person adds the key. Choosing one writes the same
// providers.json entry as typing it in would. Nothing here talks to a network: `keyUrl` is only opened by the person's click on
// "Get a key". Found services (omarchy-local-ai's own, this computer's helper) are never here: Fugue lists them by itself.
#pragma once

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <QVariantList>

namespace fugue {

struct ProviderPreset {
    QString id;          // stable, lowercase: "fal", "openai"
    QString name;        // the instance's first name; a second one is "<name> 2"
    QString group;       // the goal it serves, in the table's order: "computer", "gpu", "cloud" or "more" (providerGroupTitle)
    QString type;        // a provider module id
    QString address;     // empty: the type's own default, or one the person must fill (needsAddress)
    bool needsKey = false;
    bool needsAddress = false; // the address is the person's own, so the card opens with it focused
    bool addressFirst = false; // an empty address means something else (this computer's helper), so Add asks for it before the entry exists
    QJsonObject settings; // what a new entry starts with besides its address (an ssh host's fetch cache)
    QString keyUrl;      // where the service hands out a key; empty for none
    QString description; // one line, translated
    QString privacy;     // what leaves the machine, translated; empty for a service on the person's own network
    QStringList keywords; // model families the search finds it by (spec 8.7's default lists), never translated
    bool freeTier = false; // the service has a free allowance; the search finds it by "free tier"
};

// The word for where a service runs: "cloud", "network" or anything else (this computer), translated. A RunPod pod (`type`
// "runpod") is a rented GPU, whatever its placement.
QString providerPlacementText(const QString &placement, const QString &type = {});
// The title of a group, translated: "Run AI models on another computer", "Rent a GPU", "A cloud service", "More ways to connect".
QString providerGroupTitle(const QString &group);
// The rows in the order the catalogue shows them, each group's together and the groups in their order.
QList<ProviderPreset> knownProviderPresets();
// The name Add suggests for a RunPod entry, from its first GPU and its data center's region: "RunPod A40 EU", "RunPod 3090" with any
// data center, "RunPod" with no GPU. Several entries offer the same work, so the name tells them apart (it is never changed later:
// workflows pin it).
QString runPodEntryName(const QJsonObject &settings);
// The row with this id; an empty id in the result when there is none.
ProviderPreset providerPresetById(const QString &id);
// The rows as QML reads them: the fields above plus `groupTitle` and `placementText` (translated; where it runs: Cloud,
// Rented GPU, This computer or Your network).
QVariantList providerPresetsVariant();

} // namespace fugue
