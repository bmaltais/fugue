#pragma once

// The PhotoCraft panel's model (#847, docs/photocraft-panel.md): App.photoCraft in QML, `fugue photocraft` and File > PhotoCraft panel…
//
// A compact window that runs `fugue-photocraft` (the companion, which owns the PhotoCraft protocol) and shows what it says. This class owns the
// processes and the words; what the window knows at any moment is one `photocraft::State` (photocraft_state.h) changed only by `transition()`:
//
//  - `status --json`: asked once a second while the window is `active` (shown) and no fill or launch is going, never two at once (one process
//    at a time; a poll that finds one still running waits for the next tick), and once more as soon as a fill ends. A status that does not answer
//    in 5 seconds is ended and said.
//  - `launch --json`: Start PhotoCraft. Its answer is a pid and a port; the state then reads PhotoCraft's own status.
//  - `fill --prompt TEXT [--seed N] --json`: Generate. JSON lines on stdout become events; a line that cannot be read is said (`problem`) and the
//    fill goes on. Cancel (Escape) sends SIGINT to the companion's whole process group, as Ctrl+C in a terminal does, so a wrapper (`uv run`)
//    passes it on; a companion that has not ended 10 seconds later is killed.
//
// Every process gets `FUGUE_BIN` set to this program, so the companion uses this Fugue and not an older one on PATH. The companion is found by
// photocraft_companion.h each time it is run, so installing it while the window is open is enough.
//
// What Generate needs besides a Ready phase: the models of Generative fill. That is the Canvas task bar's own question, asked of the same
// store (CanvasActions) through `setReadiness()` and answered by the same download (`Get ready`, CanvasActions::download): the panel keeps
// no list of models.

#include <functional>
#include <QByteArray>
#include <QElapsedTimer>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

#include "photocraft/photocraft_companion.h"
#include "photocraft/photocraft_state.h"

namespace fugue {

class CanvasActions;

// Whether the models of the fill are here, as the panel says it.
struct ModelsReadiness {
    enum class Kind { Unknown, Ready, Missing, Downloading, Broken };
    Kind kind = Kind::Unknown; // Unknown: nothing was asked, nothing blocks
    int missing = 0;
    QString size;     // "8.9 GB", for a Missing
    QString license;  // a sentence on what the models may be used for ("License: Apache-2.0." or "License not stated."); empty: none to say
    QString progress; // "flux-2-klein-4b-Q8_0.gguf, 1 of 3 · 1.2 of 8.9 GB", for a Downloading
    QString reason;   // for a Broken: why the action cannot run (a pack missing, a file that does not read)
    bool canFetch = false; // there is something Get ready can download
};

// The models of `action` as the Canvas task bar asks for them (CanvasActions::actions(), downloading(), downloadLicense()).
ModelsReadiness readinessOfAction(CanvasActions &actions, const QString &action);

class PhotoCraftPanel : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
    // The phase by its name: checking, unavailable, not-running, starting, no-document, no-selection, ready, running, finished.
    Q_PROPERTY(QString phase READ phaseName NOTIFY changed)
    // The first line of the window: "PhotoCraft 0.23.1 · nook.jpg · selection 200 × 330", or the reason there is none.
    Q_PROPERTY(QString statusLine READ statusLine NOTIFY changed)
    // The status line is a problem to fix (no companion, a status that cannot be read, PhotoCraft not running), not a fact.
    Q_PROPERTY(bool statusIsProblem READ statusIsProblem NOTIFY changed)
    // What to install or do about it, a line under the status line for an Unavailable phase; empty otherwise.
    Q_PROPERTY(QString statusHint READ statusHint NOTIFY changed)
    Q_PROPERTY(bool canStart READ canStart NOTIFY changed)   // Start PhotoCraft is offered
    Q_PROPERTY(bool starting READ starting NOTIFY changed)   // `launch` is running
    // Generate: whether it may go, and when not, why in words (never empty then).
    Q_PROPERTY(bool canGenerate READ canGenerate NOTIFY changed)
    Q_PROPERTY(QString blocker READ blocker NOTIFY changed)
    Q_PROPERTY(QString prompt READ prompt WRITE setPrompt NOTIFY changed)
    // The seed: "random" (a new one each time, none sent) or "fixed" (the number is sent). seedSteps: {shown, down, up}, as the App view's.
    Q_PROPERTY(QString seedMode READ seedMode NOTIFY changed)
    Q_PROPERTY(QString seedText READ seedText NOTIFY changed)
    Q_PROPERTY(QVariantMap seedSteps READ seedSteps NOTIFY changed)
    // A fill is going: its state in words, the sampler's step (progress 0 to 1, -1 when it has none), the newest preview picture, Cancel.
    Q_PROPERTY(bool running READ running NOTIFY changed)
    Q_PROPERTY(QString runWords READ runWords NOTIFY changed)
    Q_PROPERTY(qreal progress READ progress NOTIFY changed)
    Q_PROPERTY(QUrl preview READ preview NOTIFY changed)
    Q_PROPERTY(bool cancelling READ cancelling NOTIFY changed)
    Q_PROPERTY(QString problem READ problem NOTIFY changed) // a line of the companion that could not be read
    // The last fill: "" (none), "done", "failed" or "cancelled", in words, and the file a failed one kept its result in.
    Q_PROPERTY(QString resultKind READ resultKind NOTIFY changed)
    Q_PROPERTY(QString resultText READ resultText NOTIFY changed)
    Q_PROPERTY(QString savedTo READ savedTo NOTIFY changed)
    // The models: "unknown", "ready", "missing", "downloading" or "broken", in words, with Get ready for a missing one.
    Q_PROPERTY(QString modelsKind READ modelsKind NOTIFY changed)
    Q_PROPERTY(QString modelsText READ modelsText NOTIFY changed)
    Q_PROPERTY(bool canGetReady READ canGetReady NOTIFY changed)
    // The window is shown: the poll runs only then.
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY changed)
    // The companion in use, as one line, or "" when none was found (the tip of the status line).
    Q_PROPERTY(QString companion READ companion NOTIFY changed)

public:
    explicit PhotoCraftPanel(QObject *parent = nullptr);
    ~PhotoCraftPanel() override;

    static constexpr int kStatusLimitMs = 5000;
    static constexpr int kLaunchLimitMs = 60000;
    static constexpr int kCancelLimitMs = 10000;

    // Where things come from, for a test or main(): the settings value of `photocraft_companion` (the environment variable is read at each run),
    // the PATH the companion is looked up on (empty: this process's), and what is set as FUGUE_BIN (empty: this program).
    void setSettingCommand(std::function<QString()> setting) { m_setting = std::move(setting); }
    void setSearchPaths(const QStringList &paths) { m_searchPaths = paths; }
    void setFugueBinary(const QString &path) { m_fugueBin = path; }
    void setPollInterval(int ms);
    // Opens a file's folder (Show file); the default is the desktop's.
    void setOpener(std::function<void(const QUrl &)> opener) { m_opener = std::move(opener); }
    // The models of the fill: `read` says whether they are here, `fetch` downloads what is missing. Without them nothing blocks. They are first
    // read when the panel becomes active.
    void setReadiness(std::function<ModelsReadiness()> read, std::function<void()> fetch);

    QString phaseName() const;
    photocraft::Phase phase() const { return m_state.phase; }
    const photocraft::State &state() const { return m_state; }
    QString statusLine() const;
    bool statusIsProblem() const;
    QString statusHint() const;
    bool canStart() const { return m_state.phase == photocraft::Phase::NotRunning || m_state.phase == photocraft::Phase::Starting; }
    bool starting() const { return m_state.phase == photocraft::Phase::Starting; }
    bool canGenerate() const { return blocker().isEmpty(); }
    QString blocker() const;
    QString prompt() const { return m_prompt; }
    void setPrompt(const QString &text);
    QString seedMode() const { return m_seedFixed ? QStringLiteral("fixed") : QStringLiteral("random"); }
    QString seedText() const;
    QVariantMap seedSteps() const;
    bool running() const { return m_state.phase == photocraft::Phase::Running; }
    QString runWords() const;
    qreal progress() const;
    QUrl preview() const;
    bool cancelling() const { return running() && m_state.run.cancelling; }
    QString problem() const { return m_state.run.problem; }
    QString resultKind() const;
    QString resultText() const;
    QString savedTo() const { return m_state.last.savedTo; }
    QString modelsKind() const;
    QString modelsText() const;
    bool canGetReady() const;
    bool active() const { return m_active; }
    void setActive(bool active);
    QString companion() const;

    // Reads the status now, unless one is being read or a fill or a launch is going. The timer calls it.
    Q_INVOKABLE void refresh();
    // Start PhotoCraft (`launch`). Only from NotRunning.
    Q_INVOKABLE void start();
    // Generate with the prompt: `fill`, with the seed when it is fixed. Only when canGenerate(); false (and nothing started) when not.
    Q_INVOKABLE bool generate();
    // Cancel the fill that is going (SIGINT). Nothing otherwise.
    Q_INVOKABLE void cancel();
    // Get ready: download the models the fill lacks, through the same download the task bar uses.
    Q_INVOKABLE void getReady();
    // Show file: the folder a failed fill kept its result in.
    Q_INVOKABLE void showSavedFile();
    // The seed (not while a fill goes). Random: a new number each time. Fixed: the shown number is used; the − and + step it by one.
    Q_INVOKABLE void setSeedMode(const QString &mode);
    Q_INVOKABLE void setSeedText(const QString &digits);
    Q_INVOKABLE void rollSeed();
    Q_INVOKABLE bool stepSeed(int steps);
    // The models changed (the actions were read again, a download moved): read them again and say so. Read the first time the window is shown.
    Q_INVOKABLE void readinessChanged();

signals:
    void changed();
    // A fill ended: "done", "failed" or "cancelled".
    void finished(const QString &outcome);

private:
    void dispatch(const photocraft::Event &event);
    void requestStatus();
    void abortStatus();
    void endStatus(int exitCode, QProcess::ExitStatus how);
    void endLaunch(int exitCode, QProcess::ExitStatus how);
    void readFillOutput();
    void endFill(int exitCode, QProcess::ExitStatus how);
    void handleFillLine(const QByteArray &line);
    void keepFrame(const QString &path);
    void dropFrames();
    QProcess *makeProcess(bool ownGroup);
    void dropProcess(QProcess *&process);
    bool askFor();
    QString whyNotFound(const photocraft::Lookup &lookup) const;
    QString hintToInstall(const photocraft::Lookup &lookup) const;

    photocraft::State m_state;
    photocraft::Lookup m_lookup; // the last companion looked for
    QString m_prompt;
    bool m_seedFixed = false;
    qint64 m_seed = 0;
    bool m_active = false;
    QTimer m_poll;
    std::function<QString()> m_setting;
    QStringList m_searchPaths;
    QString m_fugueBin;
    std::function<void(const QUrl &)> m_opener;
    std::function<ModelsReadiness()> m_readModels;
    std::function<void()> m_fetchModels;
    ModelsReadiness m_models;

    // One process per command: a status, a launch and a fill, made when they start and dropped when they end.
    QProcess *m_statusProcess = nullptr;
    QTimer m_statusLimit;
    QProcess *m_launchProcess = nullptr;
    QTimer m_launchLimit;
    QProcess *m_fillProcess = nullptr;
    QByteArray m_launchOut, m_launchErr;
    QByteArray m_fillBuffer, m_fillErr;
    QElapsedTimer m_startedAt; // since `launch` answered: PhotoCraft may take a while to open its control channel
    // The preview frames, copied the moment their line is read (the companion takes its own files away when the fill ends).
    QTemporaryDir m_frames;
    QString m_frameFile;
    int m_frameCount = 0;
    bool m_fillEnded = false;      // a done, failed or cancelled line was read
    bool m_cancelAsked = false;
    QTimer m_cancelLimit;
};

} // namespace fugue
