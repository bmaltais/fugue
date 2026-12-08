#pragma once

// What the Providers page needs of the RunPod provider (spec 8.12): the pod's state and cost for a row, the
// GPU list with prices (loaded as soon as there is a key, with a first GPU chosen), a summary of what Start starts, and Start, Stop and "create a volume". The work is engine/runpod.h's; this holds one RunPod per
// instance, ticks the display each second, and has each of them end an idle pod or one over its budget (every 30 s).

#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QTimer>
#include <QVariantList>
#include <QtQmlIntegration/qqmlintegration.h>
#include <QVariantMap>

#include <functional>
#include <map>
#include <set>
#include <memory>
#include <optional>

#include "engine/runpod.h"
#include "engine/runpod_log.h"
#include "settings/runpod_dc_picker.h"
#include "settings/runpod_gpu_picker.h"
#include "settings/runpod_log_model.h"

namespace fugue {

class RunPodModel : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through the settings")
    Q_PROPERTY(int tick READ tick NOTIFY ticked)             // changes every second while a pod is up, so a binding re-reads status()
    Q_PROPERTY(QVariantList gpus READ gpus NOTIFY gpusChanged) // {id, name, memoryGb, price, priceText, availability}
    Q_PROPERTY(QString gpusState READ gpusState NOTIFY gpusChanged) // "", "loading", "failed"
    Q_PROPERTY(QString startQuestion READ startQuestion NOTIFY questionChanged) // the question before a start, from the catalog as it is now
    Q_PROPERTY(QString startState READ startState NOTIFY questionChanged)       // "", "loading", "ready", "failed"
    Q_PROPERTY(QString questionFor READ questionFor NOTIFY questionChanged)     // the instance the open question is for ("" none)
    Q_PROPERTY(bool podRunning READ podRunning NOTIFY upChanged)           // any RunPod instance has a pod up: the window's quit asks first
    Q_PROPERTY(bool podStarting READ podStarting NOTIFY upChanged)         // a start is under way or a pod has not finished starting: it cannot be left running by quitting
    Q_PROPERTY(bool stopping READ stopping NOTIFY stoppingChanged)
    Q_PROPERTY(QString stopError READ stopError NOTIFY stoppingChanged)
    Q_PROPERTY(QString podRunningText READ podRunningText NOTIFY upChanged) // "A RunPod pod is running ($0.69/h, $0.14 so far)"
    Q_PROPERTY(bool volumeBusy READ volumeBusy NOTIFY questionChanged)
    Q_PROPERTY(bool keyChecking READ keyChecking NOTIFY keyCheckChanged) // a new key is being tried against the recorded pod(s)
    Q_PROPERTY(QString message READ message NOTIFY messageChanged)  // the last line of progress or the last failure, for the row
    Q_PROPERTY(QString dataCentersState READ dataCentersState NOTIFY dataCentersChanged) // "", "loading", "failed"
    Q_PROPERTY(int dataCenterCount READ dataCenterCount NOTIFY dataCentersChanged)
    Q_PROPERTY(bool pickerBusy READ pickerBusy NOTIFY dataCentersChanged)   // the GPU picker's refresh is asking RunPod
    Q_PROPERTY(QString pickerProblem READ pickerProblem NOTIFY dataCentersChanged) // what the last refresh could not get, plainly; empty when fine
    Q_PROPERTY(fugue::RunPodDataCenterPicker *dcPicker READ dcPicker CONSTANT) // the data center picker's list (DataCenterPickerDialog.qml)
    Q_PROPERTY(fugue::RunPodGpuPicker *picker READ picker CONSTANT) // the GPU picker's table and choice (RunPodGpuPicker.qml)
    Q_PROPERTY(fugue::RunPodLogModel *logLines READ logLines CONSTANT)  // the log view's lines: Fugue's progress of this start and the pod's, in time order
    Q_PROPERTY(bool logOpen READ logOpen NOTIFY logChanged)             // the log view is open: only then is the pod's stream read
    Q_PROPERTY(QString logState READ logState NOTIFY logChanged)        // "", "pending" (no pod id yet), "connecting", "streaming", "waiting", "refused", "ended"
    Q_PROPERTY(QString logProblem READ logProblem NOTIFY logChanged)    // a plain sentence for "waiting" and "refused"

public:
    // `instances` gives the providers as the page holds them; `http` and `options` are for a test.
    explicit RunPodModel(std::function<QList<ProviderInstance>()> instances, QObject *parent = nullptr);
    void setHttp(RunPodHttp *http) { m_http = http; }
    void setOptions(const RunPod::Options &options) { m_options = options; }
    // How to tell that a run is going or waiting: a ready pod whose helper is another build is updated only while it is false (spec 8.12).
    // Asked again here and at every refresh(); a pod is looked at once per process.
    void setBusy(std::function<bool()> busy);

    int tick() const { return m_tick; }
    QVariantList gpus() const { return m_gpus; }
    QString gpusState() const { return m_gpusState; }
    QString message() const { return m_message; }
    QString startQuestion() const { return m_question; }
    QString startState() const { return m_questionState; }
    QString questionFor() const { return m_questionFor; }
    bool podRunning() const;
    bool podStarting() const;
    bool stopping() const { return m_stopping; }
    bool keyChecking() const { return m_keyChecking; }
    QString stopError() const { return m_stopError; }
    QString podRunningText() const;
    bool volumeBusy() const { return m_volumeBusy; }
    RunPodGpuPicker *picker() { return &m_picker; }
    RunPodDataCenterPicker *dcPicker() { return &m_dcPicker; }
    QString dataCentersState() const { return m_dcState; }
    int dataCenterCount() const { return int(m_dataCenters.size()); }
    bool pickerBusy() const { return !m_pickerFor.isEmpty() && (m_gpusState == QLatin1String("loading") || m_dcState == QLatin1String("loading")); }
    QString pickerProblem() const;
    RunPodLogModel *logLines() { return &m_logLines; }
    bool logOpen() const { return !m_logName.isEmpty(); }
    QString logState() const;
    QString logProblem() const;
    // A test ticks faster, so what it writes in runpod.json shows without waiting a second.
    void setTickMs(int ms) { m_timer.setInterval(ms); }
    // A test gives the stream its own transport (and short waits).
    void setLogTransport(RunPodLog::TransportFactory factory, double timeScale = 1) { m_logFactory = std::move(factory); m_logScale = timeScale; }
    // The pod's stream, for a test to read its connections.
    const RunPodLog *logStream() const { return m_log.get(); }
    // A progress line of instance `name`'s start (RunPod::progress): kept for the log view, which shows this start's lines with the pod's.
    void progressed(const QString &name, const QString &line);
    // The same for a download's progress line: it replaces the last such line of this start instead of adding one (RunPod::progressInPlace).
    void progressedInPlace(const QString &name, const QString &line);

    // The instances changed: a RunPod is made for each runpod instance (and the ones that are gone dropped), and each begins its checks.
    void refresh();
    // {state, busy, up, line, cost, budget, ended, problem, cleanup}: what the rows show for the pod of instance `name`.
    Q_INVOKABLE QVariantMap status(const QString &name) const;
    // The dim line of instance `name`'s line, which tells two RunPod entries apart. Stopped: "RTX 3090 24 GB · any data center · Community ·
    // about $0.22/h · no volume · $2 a session at most" (VRAM and price once the catalog is loaded). Running: "A40 48 GB · EU-RO-1 · $0.40/h ·
    // up 1 h 03 min · $1.58 of $2 left (about 3 h 57 min) · idle stop in 26 min" (each part where it is known).
    Q_INVOKABLE QString podLine(const QString &name) const;
    QString podLine(const ProviderInstance &instance) const;
    // What the RunPod heading shows each second, for the one account every entry shares: {running (pods up), badge ("2 pods running ·
    // $0.62/h · $0.47 so far", empty when none runs), held (a pod is recorded: the key waits)}.
    Q_INVOKABLE QVariantMap group() const;
    // The network volumes the entries name, from their settings (nothing is asked of RunPod): [{id, dataCenter, usedBy}]. Apart from
    // group() so the heading's tray re-reads it only when the entries change, not each second.
    Q_INVOKABLE QVariantList volumes() const;
    // Asks the catalog for the prices and makes the question (every GPU in order with its price, the credit rule, the budget): startQuestion.
    Q_INVOKABLE void prepareStart(const QString &name);
    Q_INVOKABLE void cancelStart();
    // Ends every pod that is up (the quit question's Stop); allStopped says whether all were.
    Q_INVOKABLE void stopAll();
    // Ends the pods of a start that died or was uncertain.
    Q_INVOKABLE void cleanUp(const QString &name);
    // Asks RunPod for the catalog again (the GPU row's refresh).
    Q_INVOKABLE void loadGpus(const QString &name);
    // Loads the catalog unless it is loaded, or loading, for this key and the instance's cloud: the window calls it whenever the rows
    // are shown, so the GPUs are there as soon as the key is. A failure is not asked again until the key or the cloud changes, or a refresh.
    Q_INVOKABLE void ensureGpus(const QString &name);
    // The GPU a new entry starts on (defaultRunPodGpu) from the catalog loaded for the saved key and the Secure cloud (a new entry's);
    // empty while there is none.
    QString defaultGpu() const;
    // One line of what Start would start, from the settings and the catalog: "RTX 4090 at $0.69 per hour · ends at $2.00 or after 10 idle
    // minutes". Empty with no GPU chosen.
    Q_INVOKABLE QString startSummary(const QString &name) const;
    // The GPU row's line: the chosen GPUs in order with VRAM, and their price range (RunPodGpuPicker::summary).
    Q_INVOKABLE QString gpuSummary(const QString &name) const;
    // Fills the picker with the catalog and instance `name`'s choice, filters cleared. The GPUs' availability is the stock of the instance's data
    // center when it has one (and RunPod listed it), else RunPod's global one.
    Q_INVOKABLE void openPicker(const QString &name);
    // The dialog closed: a refresh no longer feeds the picker.
    Q_INVOKABLE void closePicker();
    // The dialog's Refresh: asks RunPod again for the GPUs and the data centers' stock, and puts them into the open picker; the choice, the
    // search and the filters stay. Errors are pickerProblem.
    Q_INVOKABLE void refreshPicker(const QString &name);
    // Asks RunPod for the data centers again (with the GPU refresh).
    Q_INVOKABLE void loadDataCenters(const QString &name);
    // Fills the data center picker: `volumeOnly` for a volume that is set or being made (no Any, only data centers that hold volumes).
    Q_INVOKABLE void openDataCenterPicker(const QString &name, bool volumeOnly);
    // Whether the instance's data center holds network volumes (true when RunPod's list does not name it).
    Q_INVOKABLE bool dataCenterHoldsVolumes(const QString &name) const;
    // The data center row's line: what is chosen, where, and the stock of the chosen GPUs there.
    Q_INVOKABLE QString dataCenterLine(const QString &name) const;
    // A problem with the chosen data center (RunPod does not list it; none of the chosen GPUs has stock there); empty when none.
    Q_INVOKABLE QString dataCenterProblem(const QString &name) const;
    Q_INVOKABLE void start(const QString &name);
    Q_INVOKABLE void stop(const QString &name);
    Q_INVOKABLE void createVolume(const QString &name, int sizeGb, const QString &dataCenter);
    // Sets the API key. With a pod recorded the new key first asks RunPod (GET /pods/<id>) for each recorded pod: Fugue ends the pod with
    // this key, so a key that cannot see it would leave the pod billing. Only a 200 for every pod saves it; otherwise the old key stays and
    // keyReplaced says why. An empty key is never taken here (clearing waits for the pod to stop).
    Q_INVOKABLE void replaceKey(const QString &key);
    // Opens the log of instance `name`'s pod: Fugue's lines of this start, then the pod's stream (500 lines of history, then live) for as long
    // as it is open. closeLog() ends the stream: nobody looking, nothing read.
    Q_INVOKABLE void openLog(const QString &name);
    Q_INVOKABLE void closeLog();

signals:
    void ticked();
    void gpusChanged();
    void dataCentersChanged();
    void messageChanged();
    // A volume was made for `name`: the page writes it into the instance's settings.
    void volumeCreated(const QString &name, const QString &volumeId, const QString &dataCenter);
    // The catalog answered and instance `name` has no GPU yet: the page writes `gpuId` (defaultRunPodGpu) as its first choice, once per instance.
    void defaultGpuChosen(const QString &name, const QString &gpuId);
    void questionChanged();
    void stateChanged(); // a start, stop or end finished
    void upChanged();
    void allStopped(bool ok);
    void stoppingChanged();    // a pod came up or went (a row's status changes)
    void logChanged();
    void keyCheckChanged();
    // replaceKey() finished: `problem` is empty when the key was saved, else a plain sentence and the old key is kept.
    void keyReplaced(const QString &problem);

private:
    void checkKey(const QString &key, QList<std::pair<QString, QString>> pods, quint64 ask);
    void keyDone(quint64 ask, const QString &problem);
    RunPodHttp *http();
    QList<RunPodGpu> catalogFor(const QString &name) const; // the GPUs with the stock of the instance's data center
    const RunPodDataCenter *dataCenterOf(const QString &name) const;

    RunPod *manager(const QString &name) const;
    // RunPod::status of entry `name` ({} with no pod manager): the one-second tick reads runpod.json once for every entry and keeps what
    // each status said; a change of the entry's record drops it, so the next look reads the file again.
    QJsonObject podStatus(const QString &name) const;
    // The sentence the start question of `name` adds when other entries' pods run (empty when none does).
    QString othersRunning(const QString &name) const;
    void say(const QString &text);
    void logSync();
    void finished(const Result<QJsonObject> &result);

    std::function<QList<ProviderInstance>()> m_instances;
    RunPodHttp *m_http = nullptr;
    std::unique_ptr<RunPodHttp> m_ownHttp;
    bool m_keyChecking = false;
    quint64 m_keyAsk = 0;
    RunPod::Options m_options;
    std::function<bool()> m_runsBusy;
    std::map<QString, std::unique_ptr<RunPod>> m_pods;
    QTimer m_timer;
    int m_tick = 0;
    mutable std::map<QString, QJsonObject> m_seen; // name -> its status this second (podStatus)
    QSet<QString> m_up;
    QVariantList m_gpus;
    QList<RunPodGpu> m_catalog; // the same, as the engine gives it
    RunPodGpuPicker m_picker;
    RunPodDataCenterPicker m_dcPicker;
    QList<RunPodDataCenter> m_dataCenters;
    QString m_dcState;
    QString m_dcAsked;        // the key the data centers were asked with
    QString m_dcMessage;
    QString m_pickerFor;      // the instance whose GPU picker is open ("" none): a reload feeds it
    QString m_gpusState;
    QString m_gpusAsked;      // the key and cloud the catalog was asked with: ensureGpus() asks again when either changes
    QSet<QString> m_defaulted; // the instances given their first GPU this session: one that clears its list keeps it empty
    QString m_message;
    QString m_question;
    QString m_questionState;
    QString m_questionFor;
    std::optional<RunPodQuote> m_quote;
    QJsonObject m_questionSettings; // the instance's settings when it was asked: an edit makes the question stale
    bool m_volumeBusy = false;
    bool m_stopping = false;
    QString m_stopError;
    RunPodLogModel m_logLines;
    std::unique_ptr<RunPodLog> m_log;
    RunPodLog::TransportFactory m_logFactory;
    double m_logScale = 1;
    QString m_logName; // the instance whose log is open; empty: none
    QString m_logPod;  // the pod id the stream was started for
    std::set<QString> m_liveFugue; // instances whose last progress line is a download's, still rewritten in place
    std::map<QString, QList<std::pair<QDateTime, QString>>> m_fugueLines; // each instance's progress lines since its last start
    void settleThenStop(RunPod *pod, int waitedMs, std::function<void(const Result<QJsonObject> &)> done);
};

} // namespace fugue
