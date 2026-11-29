#include "settings/provider_presets.h"

#include <QCoreApplication>
#include <QVariantMap>

namespace fugue {

QString providerPlacementText(const QString &placement) {
    if (placement == QLatin1String("cloud"))
        return QCoreApplication::translate("fugue::ProviderPresets", "Cloud");
    if (placement == QLatin1String("network"))
        return QCoreApplication::translate("fugue::ProviderPresets", "Your network");
    return QCoreApplication::translate("fugue::ProviderPresets", "This machine");
}

QList<ProviderPreset> knownProviderPresets() {
    QList<ProviderPreset> rows;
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
    // The addresses and key pages are the services' own documentation (checked 2026-11-25); fal's queue address is the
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
    // RunPod rents a GPU pod that runs the Fugue helper (the `runpod` type, spec 8.12): its address is the pod's, made up while it is up.
    cloud(QStringLiteral("runpod"), QStringLiteral("RunPod"), QStringLiteral("runpod"), {},
          QStringLiteral("https://console.runpod.io/user/settings"), QCoreApplication::translate("fugue::ProviderPresets", "Rent a GPU by the second, running Fugue's helper"),
          {QStringLiteral("gpu"), QStringLiteral("pod"), QStringLiteral("rent")});
    cloud(QStringLiteral("openai"), QStringLiteral("OpenAI"), QStringLiteral("http"), QStringLiteral("https://api.openai.com/v1"),
          QStringLiteral("https://platform.openai.com/settings/organization/api-keys"), QCoreApplication::translate("fugue::ProviderPresets", "GPT image and text models"),
          {QStringLiteral("gpt-image")});
    cloud(QStringLiteral("together"), QStringLiteral("Together AI"), QStringLiteral("http"), QStringLiteral("https://api.together.ai/v1"),
          QStringLiteral("https://api.together.ai/settings/api-keys"), QCoreApplication::translate("fugue::ProviderPresets", "Open image and text models, run in the cloud"));
    cloud(QStringLiteral("openrouter"), QStringLiteral("OpenRouter"), QStringLiteral("http"), QStringLiteral("https://openrouter.ai/api/v1"),
          QStringLiteral("https://openrouter.ai/settings/keys"), QCoreApplication::translate("fugue::ProviderPresets", "Text models from many makers through one key"), {}, true);

    ProviderPreset local;
    local.id = QStringLiteral("local-openai");
    local.name = QCoreApplication::translate("fugue::ProviderPresets", "Local server");
    local.group = QStringLiteral("own");
    local.type = QStringLiteral("http");
    local.address = QStringLiteral("http://localhost:1234/v1");
    local.description = QCoreApplication::translate("fugue::ProviderPresets", "LM Studio, llama.cpp or vLLM on this machine");
    local.keywords = {QStringLiteral("lm studio"), QStringLiteral("llama.cpp"), QStringLiteral("vllm")};
    rows.append(local);

    ProviderPreset omarchy;
    omarchy.id = QStringLiteral("omarchy-host");
    omarchy.name = QCoreApplication::translate("fugue::ProviderPresets", "Omarchy host");
    omarchy.group = QStringLiteral("own");
    omarchy.type = QStringLiteral("omarchy");
    omarchy.needsAddress = true;
    omarchy.description = QCoreApplication::translate("fugue::ProviderPresets", "Another Omarchy machine's model servers");
    rows.append(omarchy);

    ProviderPreset helper;
    helper.id = QStringLiteral("fugue-helper-host");
    helper.name = QCoreApplication::translate("fugue::ProviderPresets", "Fugue helper");
    helper.group = QStringLiteral("own");
    helper.type = QStringLiteral("fugue-helper");
    helper.needsKey = true;
    helper.needsAddress = true;
    helper.description = QCoreApplication::translate("fugue::ProviderPresets", "Fugue's helper on another machine");
    rows.append(helper);

    // The helper on any machine the person can ssh into (type `ssh`, spec 8.7): no key, the destination is the address. Any number of them.
    ProviderPreset ssh;
    ssh.id = QStringLiteral("ssh-host");
    ssh.name = QCoreApplication::translate("fugue::ProviderPresets", "SSH host");
    ssh.group = QStringLiteral("own");
    ssh.type = QStringLiteral("ssh");
    ssh.needsAddress = true;
    ssh.description = QCoreApplication::translate("fugue::ProviderPresets", "Fugue's helper on any machine you can ssh into");
    ssh.keywords = {QStringLiteral("ssh"), QStringLiteral("gpu"), QStringLiteral("server"), QStringLiteral("remote")};
    rows.append(ssh);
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
        // Where the service runs: a cloud one is sent your work, a local address stays on this machine, the rest is on the network.
        const QString placement = !p.privacy.isEmpty() ? QStringLiteral("cloud") : p.type == QLatin1String("http") ? QStringLiteral("machine") : QStringLiteral("network");
        list.append(QVariantMap{{"id", p.id},
                                {"name", p.name},
                                {"group", p.group},
                                {"groupTitle", p.group == QLatin1String("cloud") ? QCoreApplication::translate("fugue::ProviderPresets", "Cloud services") : QCoreApplication::translate("fugue::ProviderPresets", "Your own machines")},
                                {"type", p.type},
                                {"address", p.address},
                                {"needsKey", p.needsKey},
                                {"needsAddress", p.needsAddress},
                                {"keyUrl", p.keyUrl},
                                {"description", p.description},
                                {"privacy", p.privacy},
                                {"keywords", p.keywords},
                                {"freeTier", p.freeTier},
                                {"placement", placement},
                                {"placementText", providerPlacementText(placement)}});
    }
    return list;
}

} // namespace fugue
