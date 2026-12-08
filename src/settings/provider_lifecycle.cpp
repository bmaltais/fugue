#include "settings/provider_lifecycle.h"

#include <QCoreApplication>
#include <QVariantList>

namespace fugue {

namespace {

const auto tr = [](const char *text) { return QCoreApplication::translate("fugue::ProviderLifecycle", text); };


QString forgetQuestion(const LifecycleFacts &facts) {
    const QString name = facts.instance.name;
    const bool runpod = facts.instance.type == QLatin1String("runpod");
    QString lost;
    if (runpod)
        lost = facts.offMachine ? tr("Its GPU choice, data center, budget and idle settings go, and Fugue forgets you allowed sending pictures and prompts to it.")
                                : tr("Its GPU choice, data center, budget and idle settings go.");
    else if (facts.keySet)
        lost = facts.offMachine ? tr("Its saved key and settings go, and Fugue forgets you allowed sending pictures and prompts to it.") : tr("Its saved key and settings go.");
    else
        lost = facts.offMachine ? tr("Its settings go, and Fugue forgets you allowed sending pictures and prompts to it.") : tr("Its settings go.");
    QString text = tr("Remove %1 from the list?").arg(name) + QLatin1Char(' ') + lost;
    text += QLatin1Char(' ') + tr("Workflows set to %1 will not run until you choose another place for them.").arg(name);
    if (runpod) {
        // One key for every RunPod entry: it stays, and the others keep using it.
        text += QLatin1Char(' ') + (facts.otherEntries.isEmpty()      ? tr("Your RunPod key stays.")
                                    : facts.otherEntries.size() == 1 ? tr("The RunPod key stays: %1 uses it.").arg(facts.otherEntries.first())
                                                                  : tr("The RunPod key stays: %1 use it.").arg(facts.otherEntries.join(QStringLiteral(", "))));
        if (!facts.instance.settings.value(QStringLiteral("volume_id")).toString().isEmpty())
            text += QLatin1Char(' ') + tr("Its network volume is not deleted and keeps billing: delete it in the RunPod console.");
    }
    return text;
}

} // namespace

QVariantMap lifecycleOf(const LifecycleFacts &facts) {
    const QString name = facts.instance.name;
    const bool runpod = facts.instance.type == QLatin1String("runpod");
    QVariantMap out{{"kind", "routing"}, {"startLabel", QString()}, {"stopLabel", QString()}, {"state", "stopped"}, {"stateWord", QString()},
                    {"startLocked", QString()}, {"trashLocked", QString()}, {"trashLabel", QString()}, {"trashChoices", QVariantList()}, {"question", QString()}};
    if (facts.found) {
        out["kind"] = "none";
        return out;
    }
    out["trashLabel"] = tr("Remove %1 from the list").arg(name);
    QVariantList choices{QVariantMap{{"id", "forget"}, {"label", tr("Remove from the list")}}};
    QString question = forgetQuestion(facts);
    // The helper on the host stays unless asked: other computers may use it, and a Stop or a removal never touches a host.
    if (!facts.helperHost.isEmpty() && facts.uninstallable) {
        choices.append(QVariantMap{{"id", "uninstall"}, {"label", tr("Uninstall from %1 too").arg(facts.helperHost)}});
        question += QLatin1Char(' ') + tr("Fugue's helper stays installed on %1 unless you uninstall it from there too.").arg(facts.helperHost);
    } else if (!facts.helperHost.isEmpty()) {
        question += QLatin1Char(' ') + tr("Fugue's helper stays installed on %1.").arg(facts.helperHost);
    }
    out["trashChoices"] = choices;
    out["question"] = question;
    if (facts.hostBusy)
        out["trashLocked"] = tr("Wait for the helper's install, update or uninstall to end");
    if (runpod) {
        out["kind"] = "pod";
        out["startLabel"] = tr("Start %1").arg(name);
        out["stopLabel"] = tr("Stop %1").arg(name);
        out["state"] = facts.podUp ? "running" : "stopped";
        out["stateWord"] = facts.podUp ? tr("Running") : tr("Stopped");
        if (!facts.keySet)
            out["startLocked"] = tr("Paste your RunPod key first");
        else if (!facts.gpusChosen)
            out["startLocked"] = tr("Open it and choose a GPU first");
        if (facts.podRecorded)
            out["trashLocked"] = tr("Stop the pod first");
        return out;
    }
    out["startLabel"] = tr("Start using %1 for AI nodes").arg(name);
    out["stopLabel"] = tr("Stop using %1 for AI nodes").arg(name);
    out["state"] = facts.instance.enabled ? "running" : "stopped";
    out["stateWord"] = facts.instance.enabled ? tr("Used for AI nodes") : tr("Not used for AI nodes");
    if (!facts.instance.enabled && facts.keyMissing)
        out["startLocked"] = tr("Paste its key first");
    return out;
}

} // namespace fugue
