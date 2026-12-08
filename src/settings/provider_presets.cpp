#include "settings/provider_presets.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QVariantMap>

namespace fugue {

QString providerPlacementText(const QString &placement, const QString &type) {
    if (type == QLatin1String("runpod")) // a pod rented at RunPod runs Fugue's own helper: not a cloud service's API (#1003)
        return QCoreApplication::translate("fugue::ProviderPresets", "Rented GPU");
    if (placement == QLatin1String("cloud"))
        return QCoreApplication::translate("fugue::ProviderPresets", "Cloud");
    if (placement == QLatin1String("network"))
        return QCoreApplication::translate("fugue::ProviderPresets", "Your network");
    return QCoreApplication::translate("fugue::ProviderPresets", "This computer");
}

QString providerGroupTitle(const QString &group) {
    if (group == QLatin1String("computer"))
        return QCoreApplication::translate("fugue::ProviderPresets", "Run AI models on another computer");
    if (group == QLatin1String("gpu"))
        return QCoreApplication::translate("fugue::ProviderPresets", "Rent a GPU");
    if (group == QLatin1String("cloud"))
        return QCoreApplication::translate("fugue::ProviderPresets", "A cloud service");
    return QCoreApplication::translate("fugue::ProviderPresets", "More ways to connect");
}

QString runPodEntryName(const QJsonObject &settings) {
    QString name = QStringLiteral("RunPod");
    const QJsonValue gpus = settings.value(QStringLiteral("gpus")); // as the GPU row writes it ("a,b") or as an array
    const QString first = (gpus.isArray() ? gpus.toArray().at(0).toString() : gpus.toString().section(QLatin1Char(','), 0, 0)).trimmed();
    if (first.isEmpty())
        return name;
    // A GPU id without the maker and the line: "NVIDIA GeForce RTX 3090" is 3090, "NVIDIA A40" A40, "NVIDIA H100 80GB HBM3" H100.
    static const QStringList filler = {QStringLiteral("NVIDIA"), QStringLiteral("AMD"), QStringLiteral("GeForce"), QStringLiteral("RTX"),
                                       QStringLiteral("Instinct"), QStringLiteral("Tesla")};
    for (const QString &word : first.split(QLatin1Char(' '), Qt::SkipEmptyParts))
        if (!filler.contains(word, Qt::CaseInsensitive)) {
            name += QLatin1Char(' ') + word;
            break;
        }
    // A data center's region is the start of its id: EU-RO-1 is EU.
    const QString region = settings.value(QStringLiteral("datacenter")).toString().trimmed().section(QLatin1Char('-'), 0, 0);
    if (!region.isEmpty())
        name += QLatin1Char(' ') + region;
    return name;
}

QList<ProviderPreset> knownProviderPresets() {
    QList<ProviderPreset> rows;

    // Run AI models on another computer: the helper on any machine the person can ssh into (type `ssh`, spec 8.7): no key, the
    // destination is the address. Any number of them. The sizes are the install's (the helper about 630 MB, the ONNX CUDA add-on
    // about 0.7 GB, as RunPod's price question says).
    ProviderPreset ssh;
    ssh.id = QStringLiteral("ssh-host");
    ssh.name = QCoreApplication::translate("fugue::ProviderPresets", "SSH host");
    ssh.group = QStringLiteral("computer");
    ssh.type = QStringLiteral("ssh");
    ssh.needsAddress = true;
    ssh.settings.insert(QStringLiteral("cache"), QStringLiteral("~/fugue-cache")); // so models can be fetched onto the host, as onto this computer; empty it to turn off
    ssh.description = QCoreApplication::translate("fugue::ProviderPresets", "A Linux computer you can ssh into. Test it, and with no Fugue helper there Fugue offers to install one: about 0.6 GB, plus the ONNX add-on (about 0.7 GB) when its GPU suits it.");
    ssh.keywords = {QStringLiteral("ssh"), QStringLiteral("gpu"), QStringLiteral("server"), QStringLiteral("remote")};
    rows.append(ssh);

    const auto cloud = [&](const QString &id, const QString &name, const QString &type, const QString &address,
                           const QString &keyUrl, const QString &description, const QStringList &keywords = {}, bool textOnly = false) {
        ProviderPreset p;
        p.id = id;
        p.name = name;
        p.group = QStringLiteral("cloud");
        p.type = type;
        p.address = address;
        p.needsKey = true;
        p.keyUrl = keyUrl;
        p.description = description;
        p.keywords = keywords;
        p.privacy = textOnly ? QCoreApplication::translate("fugue::ProviderPresets", "Runs in the cloud: your prompts go to %1").arg(name)
                             : QCoreApplication::translate("fugue::ProviderPresets", "Runs in the cloud: your prompts and pictures go to %1").arg(name);
        rows.append(p);
    };
    // Rent a GPU: RunPod rents a GPU pod that runs the Fugue helper (the `runpod` type, spec 8.12): its address is the pod's, made up
    // while it is up. Each Add makes one more entry (one account, one key for all); its first GPU is the default one
    // (SettingsModel::addPreset, from the catalog when it is loaded; else chosen once the key is there).
    cloud(QStringLiteral("runpod"), QStringLiteral("RunPod"), QStringLiteral("runpod"), {},
          QStringLiteral("https://console.runpod.io/user/settings"), QCoreApplication::translate("fugue::ProviderPresets", "A pod by the second, running Fugue's helper. Each Add is one more pod entry; nothing starts without your yes and the price."),
          {QStringLiteral("gpu"), QStringLiteral("pod"), QStringLiteral("rent")});
    rows.last().group = QStringLiteral("gpu");
    rows.last().privacy = QCoreApplication::translate("fugue::ProviderPresets", "Runs on a rented GPU: your prompts and pictures go to %1").arg(rows.last().name);

    // A cloud service. The addresses and key pages are the services' own documentation (checked 2026-11-25); fal's queue address is the
    // `fal` provider type's own default, so it stays empty here.
    cloud(QStringLiteral("fal"), QStringLiteral("fal.ai"), QStringLiteral("fal"), {},
          QStringLiteral("https://fal.ai/dashboard/keys"), QCoreApplication::translate("fugue::ProviderPresets", "Many image and video models, run in the cloud"),
          {QStringLiteral("flux"), QStringLiteral("kontext"), QStringLiteral("qwen")});
    // Gemini's API address is the `gemini` provider type's own default too. Its image models have no free quota (spec 8.7).
    cloud(QStringLiteral("gemini"), QStringLiteral("Google Gemini"), QStringLiteral("gemini"), {},
          QStringLiteral("https://aistudio.google.com/apikey"), QCoreApplication::translate("fugue::ProviderPresets", "Nano Banana image models, run in the cloud"),
          {QStringLiteral("nano banana"), QStringLiteral("imagen")});
    cloud(QStringLiteral("replicate"), QStringLiteral("Replicate"), QStringLiteral("replicate"), {},
          QStringLiteral("https://replicate.com/account/api-tokens"), QCoreApplication::translate("fugue::ProviderPresets", "Open image models, run in the cloud"),
          {QStringLiteral("flux"), QStringLiteral("qwen")});
    // Cloudflare's API address is the `cloudflare` provider type's own default too.
    cloud(QStringLiteral("cloudflare"), QStringLiteral("Cloudflare Workers AI"), QStringLiteral("cloudflare"), {},
          QStringLiteral("https://dash.cloudflare.com/profile/api-tokens"), QCoreApplication::translate("fugue::ProviderPresets", "FLUX image models on Cloudflare, with a free daily allowance"),
          {QStringLiteral("flux")});
    rows.last().freeTier = true;
    cloud(QStringLiteral("openai"), QStringLiteral("OpenAI"), QStringLiteral("http"), QStringLiteral("https://api.openai.com/v1"),
          QStringLiteral("https://platform.openai.com/settings/organization/api-keys"), QCoreApplication::translate("fugue::ProviderPresets", "GPT image and text models"),
          {QStringLiteral("gpt-image")});
    cloud(QStringLiteral("together"), QStringLiteral("Together AI"), QStringLiteral("http"), QStringLiteral("https://api.together.ai/v1"),
          QStringLiteral("https://api.together.ai/settings/api-keys"), QCoreApplication::translate("fugue::ProviderPresets", "Open image and text models, run in the cloud"));
    cloud(QStringLiteral("openrouter"), QStringLiteral("OpenRouter"), QStringLiteral("http"), QStringLiteral("https://openrouter.ai/api/v1"),
          QStringLiteral("https://openrouter.ai/settings/keys"), QCoreApplication::translate("fugue::ProviderPresets", "Text models from many makers through one key"), {}, true);

    // More ways to connect: by address.
    ProviderPreset helper;
    helper.id = QStringLiteral("fugue-helper-host");
    helper.name = QCoreApplication::translate("fugue::ProviderPresets", "Fugue helper");
    helper.group = QStringLiteral("more");
    helper.type = QStringLiteral("fugue-helper");
    helper.needsKey = true;
    helper.needsAddress = true;
    helper.addressFirst = true; // a helper with no address is this computer's own
    helper.description = QCoreApplication::translate("fugue::ProviderPresets", "Fugue's helper on another computer, by its address");
    rows.append(helper);

    ProviderPreset omarchy;
    omarchy.id = QStringLiteral("omarchy-host");
    omarchy.name = QCoreApplication::translate("fugue::ProviderPresets", "Omarchy host");
    omarchy.group = QStringLiteral("more");
    omarchy.type = QStringLiteral("omarchy");
    omarchy.needsAddress = true;
    omarchy.description = QCoreApplication::translate("fugue::ProviderPresets", "omarchy-local-ai on another computer, by its address");
    rows.append(omarchy);

    ProviderPreset local;
    local.id = QStringLiteral("local-openai");
    local.name = QCoreApplication::translate("fugue::ProviderPresets", "Local server");
    local.group = QStringLiteral("more");
    local.type = QStringLiteral("http");
    local.address = QStringLiteral("http://localhost:1234/v1");
    local.description = QCoreApplication::translate("fugue::ProviderPresets", "LM Studio, llama.cpp or vLLM on this computer");
    local.keywords = {QStringLiteral("lm studio"), QStringLiteral("llama.cpp"), QStringLiteral("vllm")};
    rows.append(local);

    return rows;
}

ProviderPreset providerPresetById(const QString &id) {
    for (const ProviderPreset &p : knownProviderPresets())
        if (p.id == id)
            return p;
    return {};
}

QVariantList providerPresetsVariant() {
    QVariantList list;
    for (const ProviderPreset &p : knownProviderPresets()) {
        // Where the service runs: a cloud one is sent your work, a local address stays on this computer, the rest is on the network.
        const QString placement = !p.privacy.isEmpty() ? QStringLiteral("cloud") : p.type == QLatin1String("http") ? QStringLiteral("machine") : QStringLiteral("network");
        list.append(QVariantMap{{"id", p.id},
                                {"name", p.name},
                                {"group", p.group},
                                {"groupTitle", providerGroupTitle(p.group)},
                                {"type", p.type},
                                {"address", p.address},
                                {"needsKey", p.needsKey},
                                {"needsAddress", p.needsAddress},
                                {"addressFirst", p.addressFirst},
                                {"keyUrl", p.keyUrl},
                                {"description", p.description},
                                {"privacy", p.privacy},
                                {"keywords", p.keywords},
                                {"freeTier", p.freeTier},
                                {"placement", placement},
                                {"placementText", providerPlacementText(placement, p.type)}});
    }
    return list;
}

} // namespace fugue
