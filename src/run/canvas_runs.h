#pragma once

// Runs from the canvas (spec 12.4, 12.7, 10.3): the window's runs, App.runs in QML.
//
// It starts runs of the workflow on the canvas through RunService (run/run_service.h) and
// shows what they do on the nodes, through CanvasModel::setRunState and setRunProgress:
//   - the state of 10.3 on every node: stale, cached, running, frozen, error, skipped. Before
//     and between runs it comes from RunService::check(), made 300 ms after the last edit and
//     when a workflow is shown; during a run from its events. A node's error stays until the
//     workflow is edited or run again;
//   - per node: progress (at most one canvas update per node per 33 ms), the time taken, the
//     last value on each output port (a number, a short text, a thumbnail of the last image),
//     and warnings;
//   - nodes inside a group (path ids "g7/first") show on the group's node on the canvas, with
//     the full path id in the error, and in `errors`, which lists every error of the last run
//     with its path id.
// What a tab's runs did is kept per tab and shown again when the tab comes back; a run
// started in one tab never paints another.
//
// Commands: run.start (Ctrl+Enter), run.start-first (Ctrl+Shift+Enter, ahead of the queue),
// run.to-here (Shift+Enter: up to the one selected node, adding no preview), run.from-here (that node and the sinks after it), run.cancel
// (Ctrl+Alt+Enter, and Escape while a run is going: the `run` context is on while one of the
// window's runs is waiting or active). Cancel takes the active run, else the last waiting.
// Each start takes the document as it is and then advances the seeds set to increment
// (WidgetEdit::advanceSeeds), so the run uses the number shown and the next run the next one.
// `batch` is how many runs one start makes (ComfyUI's batch count, #60): each takes the
// document as it is then, so a seed set to increment gives each its own number; they queue
// together, in order, also ahead of the queue with run.start-first. start() returns the first id.

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QPair>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QtQmlIntegration/qqmlintegration.h>

#include <functional>
#include <optional>

#include <memory>

#include "engine/live_text.h"
#include "canvas/widget_edit.h"
#include "run/question_ledger.h"
#include "run/run_clock.h"
#include "run/run_service.h"

class CanvasModel;

namespace fugue {

class CommandRegistry;
class Workflows;

class CanvasRuns : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
    // The run pill (docs/canvas-look.md 11): any run of the window waiting or active. Runs of different tabs may go at once (a run on a
    // RunPod pod or a paired helper beside one on this computer, spec 9.2): the pill, the toolbar's Cancel and its progress are those of
    // the shown tab's run; a tab with none going shows the first run going in the window.
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    // A run waits for the person's answer to a question (the off-machine service's, the monthly budget's, the models to download): the run pill says
    // so, not that it waits for the GPU.
    Q_PROPERTY(bool asking READ asking NOTIFY askingChanged)
    Q_PROPERTY(bool running READ running NOTIFY changed)      // the one the pill shows is active
    Q_PROPERTY(int count READ count NOTIFY changed)           // waiting and active, of every tab
    Q_PROPERTY(int otherRuns READ otherRuns NOTIFY changed)   // of those, the ones of the tabs that are not shown
    Q_PROPERTY(QString activeNode READ activeNode NOTIFY progressChanged) // its running node's title
    Q_PROPERTY(qreal progress READ progress NOTIFY progressChanged)       // that node's, or -1
    // A mapped node running (2.7): the item it is making (0-based) and how many it has, else -1 and 0. The run pill says "item 2 of 4".
    Q_PROPERTY(int activeItem READ activeItem NOTIFY progressChanged)
    Q_PROPERTY(int activeItems READ activeItems NOTIFY progressChanged)
    // What that node's provider says it is doing, when it says ("Sending 245 MB to RunPod…"), else empty.
    Q_PROPERTY(QString activeMessage READ activeMessage NOTIFY progressChanged)
    // The nodes of the shown workflow that are running now (their incoming wires show dots).
    Q_PROPERTY(QStringList runningNodes READ runningNodes NOTIFY runningNodesChanged)
    // Their incoming wires, for the running dots (docs/canvas-look.md 8.2): {path, color}.
    Q_PROPERTY(QVariantList runningWires READ runningWires NOTIFY runningNodesChanged)
    // The errors of the shown workflow's last run: {node (path id), shown (canvas node id),
    // message, code, hint}.
    Q_PROPERTY(QVariantList errors READ errors NOTIFY errorsChanged)
    // How the last run of the shown workflow ended: "", "ok", "failed" or "cancelled".
    Q_PROPERTY(QString lastStatus READ lastStatus NOTIFY errorsChanged)
    // The GPU memory the shown tab's workflow would hold at its peak, from the last check (#602), as the run toolbar shows it:
    // gpuMemoryView of it. Empty when nothing would run on a GPU.
    Q_PROPERTY(QVariantMap gpuMemory READ gpuMemory NOTIFY gpuMemoryChanged)
    // How long the shown tab's run takes (#603): {"text", "tip"}: "about 40 s" from the last check (the runs before it), "40 s left"
    // while the run goes (the clock moves it once a second), "cached" when nothing would run. Empty when no node that would run has a history.
    Q_PROPERTY(QVariantMap runTime READ runTime NOTIFY runTimeChanged)
    // What the shown tab's run would cost on its paid services (#403, spec 8.12), from the last check, as the run toolbar, the Run on list and Get ready
    // say it: runCostView of it. It follows the edits, as the time does, and stays what it was while a run goes. Empty when no paid node would run.
    Q_PROPERTY(QVariantMap runCost READ runCost NOTIFY runCostChanged)
    // The question a run waits on before it sends data to a service off this machine (8.2, #404): {run, services: [{instance, host,
    // text}]} (text: "pictures and prompts"), empty when none waits. The window shows it as a Question; answerRemote answers it.
    Q_PROPERTY(QVariantMap remoteQuestion READ remoteQuestion NOTIFY remoteQuestionChanged)
    // The question a run waits on when it would take a paid service past its monthly budget, or send a node nobody can price to a service that has
    // one (#403 part 4, spec 8.10): {run, title, services: [{instance, text}], advice}, empty when none waits. The window shows it as a Question;
    // answerBudget answers it.
    Q_PROPERTY(QVariantMap budgetQuestion READ budgetQuestion NOTIFY budgetQuestionChanged)
    // The question a run waits on when its host lacks models (spec 8.3, download on run): {run, models: [{model, size, source_host, host,
    // downloadable, why}], hosts, bytes, downloadable, downloading, index, count, stage, model, host, received, total}; empty when none waits.
    // `downloading` is set once the person said yes: the fields after it say how far the fetches are. downloadable false: some model has no
    // source, and only Cancel is offered. The window shows it as a Question; answerDownload answers it.
    Q_PROPERTY(QVariantMap downloadQuestion READ downloadQuestion NOTIFY downloadQuestionChanged)
    // How many runs one start makes, 1 to maxBatch (#60).
    Q_PROPERTY(int batch READ batch WRITE setBatch NOTIFY batchChanged)
    // How many nodes of the shown workflow the last run ended at (Pause, Choose Images: waiting for you, 9.10); the run pill says so.
    Q_PROPERTY(int waitingCount READ waitingCount NOTIFY waitingChanged)
    // Those nodes, [{node, title}] in the order the pill walks them (#1129): left to right, then top to bottom, as the canvas has them.
    Q_PROPERTY(QVariantList waitingNodes READ waitingNodes NOTIFY waitingChanged)
    // The shown workflow's run time (#792, run/run_clock.h): `clockTime` is m:ss while a run goes (it ticks once a second, from its
    // run.started), `clockLine` the words once it ended ("Done in 1:23", "Failed after 0:31", "Waiting for you · 0:42"), empty before the
    // first run and after the tab's run ends no more than until the next one starts.
    Q_PROPERTY(QString clockTime READ clockTime NOTIFY clockChanged)
    Q_PROPERTY(QString clockLine READ clockLine NOTIFY clockChanged)
    // The run state of every open workflow, for the tab strip (#841): {tab id: "running"|"waiting"|"done"|"failed"}, a tab with none
    // is not in it. Running: a run of the tab waits or goes. Waiting: it ended at a Pause or Choose Images that still waits for you.
    // Done and failed: how its last run ended, until the tab is shown (viewed) or its next run starts; a cancelled run leaves none.
    Q_PROPERTY(QVariantMap tabStates READ tabStates NOTIFY tabStatesChanged)

public:
    // `registry` tells which inputs are image files (a Load Image's) for their thumbnails.
    CanvasRuns(CanvasModel *canvas, Workflows *workflows, RunService *service, const Registry *registry = nullptr,
               QObject *parent = nullptr);
    ~CanvasRuns() override;

    void registerCommands(CommandRegistry &commands);
    // The node.freeze command (10.4): freezes the results the selected nodes show, or, when all that can be frozen are, unfreezes
    // them. One undo step; what cannot be frozen is said in words through the workflows' notice. The key of each is chooseFreeze's.
    Q_INVOKABLE void toggleFreeze();

    bool busy() const { return !m_order.isEmpty(); }
    bool asking() const { return m_questions.any(); }
    bool running() const { return pillRun() != nullptr; }
    int count() const { return int(m_order.size()); }
    // A run of any tab is going (what `running` meant before the pill was the shown tab's): the Escape key's reading of "a graph run goes".
    bool anyRunning() const { return !m_going.isEmpty(); }
    int otherRuns() const;
    QString activeNode() const { return pillRun() ? pillRun()->node : QString(); }
    qreal progress() const { return pillRun() ? pillRun()->progress : -1; }
    int activeItem() const { return pillRun() ? pillRun()->item : -1; }
    int activeItems() const { return pillRun() ? pillRun()->items : 0; }
    QString activeMessage() const { return pillRun() ? pillRun()->message : QString(); }
    QStringList runningNodes() const;
    int waitingCount() const;
    QVariantList waitingNodes() const;
    // The pill's click (#1129): selects the next waiting node after the selected one (the first when none of them is selected) and puts it
    // in the middle of the view. False when none waits.
    Q_INVOKABLE bool goToWaiting();
    QString clockTime() const { return m_tabs.value(m_shownTab).clock.running() ? m_tabs.value(m_shownTab).clock.time() : QString(); }
    QString clockLine() const;
    // The time the clocks read (milliseconds since the epoch); the tests give a fake one, before the first run.
    void setClockSource(RunClock::Now now);
    QVariantList runningWires() const;
    QVariantList errors() const;
    QVariantMap gpuMemory() const;
    QVariantMap runTime() const;
    // What the run toolbar says of a check's time estimate (RunTimeEstimate::toJson) with `elapsed` seconds of a run gone by
    // (negative: none goes): {} when it is not known, else {"text", "tip"}.
    static QVariantMap runTimeView(const QJsonObject &time, double elapsed = -1);
    QVariantMap runCost() const;
    // What the window says of a check's cost estimate (CostEstimate::toJson): {} when no paid node would run (a cached one costs nothing), else
    // {"text": "about $0.04" | "at least $0.13" | "$0.042" | "price unknown", "tip": the reasons, "services": [{"name", "text", "tip"}]}: the same
    // words for each paid service, for what that service alone would charge. `runs`: a click of Run starts that many runs alike, and the figure is
    // theirs together ("$0.12 for 3 runs"). With a monthly budget (#403 part 4) the text goes on with "80% of budget", "over budget", "budget can't be kept"
    // or "budget can't be read" (the ledger's own words in the tip), and "tone" is "" | "warn" | "error" (the memory readout's own).
    static QVariantMap runCostView(const QJsonObject &cost, int runs = 1);
    // What the run toolbar says of a check's estimate (engine/gpu_estimate.h gpuEstimateJson): {} when it has no place, else
    // {"text": "19 / 24 GB", "tone": "" | "warn" | "error", "tip": a sentence a place, "node": the path of the stage to show}.
    // The place shown is the one that fits worst. `title` names a node by its path.
    static QVariantMap gpuMemoryView(const QJsonObject &gpu, const std::function<QString(const QString &)> &title = {});
    // What a node's footer says (docs/canvas-look.md 4.8, #758): its state in a word, then what is known of its work, each only when known.
    struct FooterFacts {
        QString state;            // the state the card shows: cached, stale, running, frozen, skipped, error, waiting; empty for none
        double seconds = -1;      // its last run's time; negative when it has not run in this session
        std::optional<double> expected; // what it would take, from the runs before it (#603); none when it never ran
        bool expectedAtLeast = false;   // `expected` leaves some of its work out (an inner node that never ran, items not counted)
        QString size;             // its picture's size where the picture's chip does not say it ("1024 × 1024")
        qint64 heldMb = 0;        // the GPU memory its place holds while it runs (#602); 0 when it runs on no GPU
        qint64 modelMb = 0;       // the model files it reads
        std::optional<qint64> measuredMb; // what the last run of the same work held
        QString place;            // where that memory is: "This computer (NVIDIA GeForce RTX 3090)", a host's name
        QString saved;            // the file a Save node wrote, its whole path
    };
    // {"parts": [words], "tip": the same in sentences, one a line}; {} when there is nothing to say. Parts are joined by " · ".
    static QVariantMap footerView(const FooterFacts &facts);
    // What the last check says of the footers (#758), added up by every level of each path once per check, so a group card's is its inside's
    // and a node's footer is a lookup. `nodes` is the check's {path: {state, ...}}, `time` RunTimeEstimate::toJson (or its node_seconds),
    // `gpu` gpuEstimateJson.
    struct FooterSums {
        double seconds = 0;      // the times of the nodes with a history
        double staleSeconds = 0; // of those, the ones that would run
        bool timed = false;
        bool staleTimed = false;
        bool missing = false;    // a node that would run has no history, or its items are not counted
        qint64 heldMb = 0;       // the most a stage holds
        std::optional<qint64> measuredMb;
        QMap<QString, qint64> files; // model files read, MB by name, each once
        QString place;
    };
    static QHash<QString, FooterSums> footerSums(const QJsonObject &nodes, const QJsonObject &time, const QJsonObject &gpu);
    // A time a run took, as a node's footer says it: "6.2 s", "42 s", "1.5 min"; empty under a tenth of a second.
    static QString tookText(double seconds);
    QString lastStatus() const;
    QVariantMap remoteQuestion() const;
    QVariantMap budgetQuestion() const;
    QVariantMap downloadQuestion() const;
    // The services off this machine the shown workflow's nodes are routed to, "<service> (<host>)" each, joined by ", " (#404); empty for none.
    QString runsOn() const;
    // Yes keeps the answer for the services asked about and the run goes on; no cancels it. The next waiting question, if any, shows.
    Q_INVOKABLE void answerRemote(bool allow);
    // Yes lets the run go past the budgets the question named, for that run alone; no cancels it. The next waiting question, if any, shows.
    Q_INVOKABLE void answerBudget(bool allow);
    // Yes has the hosts fetch the models and then starts the run; no, or a cancel while they download, stops them and ends the run.
    // `remember` (with a yes only): the host's own files the question offered are always used from now on (#997).
    Q_INVOKABLE void answerDownload(bool allow, bool remember = false);
    // Chooses the version of model `item` of the question to download (models[item].variants[variant]); the question says it again.
    Q_INVOKABLE void chooseDownloadVariant(int item, int variant);
    static constexpr int maxBatch = 99;
    int batch() const { return m_batch; }
    void setBatch(int batch);

    // The run ids started here, waiting or active, in the order they were started (a run started first goes ahead of the waiting ones).
    QStringList runs() const { return m_order; }
    // The run the pill and Cancel are about now: the shown tab's going run, else (the shown tab having no run at all) the first going; empty
    // for none.
    QString pillRunId() const { return pillRun() ? pillRun()->run : QString(); }

    Q_INVOKABLE QString start(bool first = false);
    Q_INVOKABLE QString runToSelected();
    // Run from here (spec 3.4): the selected node and the sinks after it, the nodes before it held as their shown results.
    Q_INVOKABLE QString runFromSelected();
    // A click on picture `index` of a waiting Choose Images node's strip (#784): picks it, or takes the pick back. The pick is written in the
    // node (`picks`, by the picture's content hash), so it is in the file and a rerun that makes the same pictures keeps it. False when
    // the node is not waiting or has no such picture.
    Q_INVOKABLE bool togglePick(const QString &node, int index);
    // Continue (9.10): the answer is written in the waiting node (Pause: the hash of what it shows; Choose Images: the picks, or the one
    // picture there is; Video Frame, "Use this frame": the hash of its video, the frame being its `position`), and Run from here is queued on it with the answer used for that run. Everything before the node is the cache, and
    // the seeds before it are held at the values they had. Returns the run id; empty when the node is not waiting or has no answer.
    Q_INVOKABLE QString continueNode(const QString &node);
    Q_INVOKABLE void cancel();
    // Shows the results of a run that ended on the nodes of the shown workflow, as they were when it
    // ended (the Queue area's history): `workflow` is the file the run started from. False,
    // and nothing shown, when that is not the file of the shown tab (a run's node ids mean
    // something only in its own workflow) or the tab is not a saved one.
    Q_INVOKABLE bool showResults(const QString &run, const QString &workflow);
    // A check now rather than after the edit pause (tests).
    Q_INVOKABLE void checkNow();
    // The registry was filled again, or trust given (#70): the run thread reloads too, and the
    // nodes are checked again against the new types (a placeholder that turned real can run).
    void refreshNodeTypes();
    // Checks the workflow again, though it did not change: what the check reads outside it did (this computer's Run AI nodes on, #941).
    void recheck() { scheduleCheck(false); }
    // The full image file of the node's picture slot (its last result, else the file its input
    // names), for Open, Copy and Save Image; empty when it shows none or the file is gone.
    // Never the thumbnail, which is a 512 px copy.
    Q_INVOKABLE QString imageFile(const QString &node) const;
    // 360 View's face looks into the picture arriving at its input, whatever the node made of it (imageFile gives the view for the
    // actions); empty when there is none or the file is gone.
    Q_INVOKABLE QString panoramaSource(const QString &node) const;
    // The same as a file URL, for QML (empty without one).
    Q_INVOKABLE QUrl imageUrl(const QString &node) const;
    // What the mask and crop editors of a node work on: {url, width, height}, empty when there is nothing. Over the node's own
    // file (Load Image) that is the file at its own size, whatever the node made of it (`crop`, `resize`); else the node's slot.
    // {reshapedLink: true} when there is none because the node crops or resizes a file that comes from a link.
    Q_INVOKABLE QVariantMap filePicture(const QString &node) const;
    // While the slot of a group around a cropping Load Image shows a result: the part of the file it is, {x, y, width, height,
    // fileWidth, fileHeight}, for a mask drawn over it. Empty when the slot shows the whole file, as a Load Image's always does.
    Q_INVOKABLE QVariantMap slotCrop(const QString &node) const;
    // The picture arriving at an input of a node (the paint window's, #181): {file, width, height} of the
    // full file of what the linked node shows (its result, else its file's image); empty when the input
    // is not linked, the node has not run, or the file is gone.
    Q_INVOKABLE QVariantMap inputPicture(const QString &node, const QString &input) const;
    // The file an input-file literal names (a painted mask, `inputs/x.png`), as the run reads it: a
    // relative path is the workflow folder's. Empty when the literal is empty or the file is not there.
    Q_INVOKABLE QString inputFile(const QString &literal) const;
    // The full file of one picture of a Compare Images node ("a", "b", "difference" or
    // "composite"), empty when there is none or the file is gone.
    Q_INVOKABLE QString compareFile(const QString &node, const QString &which) const;
    // The picture the shown workflow last made, for a shared package's preview (#91): the newest
    // result a Save Image or Preview shows; empty when none shows one.
    Q_INVOKABLE QString lastPicture() const;
    // Selects the canvas node an error is shown on and puts it in view (the error list).
    Q_INVOKABLE void showError(const QString &node);
    QVariantMap tabStates() const { return m_tabStates; }
    // The tab's tooltip words for its state: "Running, 40 s left", "Done", "Failed: <first error>", "Waiting for your pick"; with where it
    // runs when that is not this computer. Empty when it has no state.
    Q_INVOKABLE QString tabTip(const QString &tab) const;
    // The tab strip's click on a failed tab: shows the first node that failed in the shown tab.
    Q_INVOKABLE void revealFailure();

signals:
    void changed();
    void batchChanged();
    void progressChanged();
    void runningNodesChanged();
    void errorsChanged();
    void gpuMemoryChanged();
    void runTimeChanged();
    void runCostChanged();
    void remoteQuestionChanged();
    void askingChanged();
    void budgetQuestionChanged();
    void downloadQuestionChanged();
    void runsOnChanged();
    void finished(const QString &run, const QString &status);
    void checkApplied();
    void inputPreviewed(const QString &node);
    void waitingChanged();
    // A node of this tab started to wait for you (#1129; a run's node.waiting event, also of a tab that is not shown): the window asks for
    // attention when it is not the active one.
    void waitingStarted(const QString &tab, const QString &node);
    void clockChanged();
    void tabStatesChanged();

private:
    // One item of a node whose result is a list (2.7, 12.7): what its thumbnail strip and its slot show.
    struct ItemView {
        QString state = QStringLiteral("pending"); // pending, running, cached or done
        QString thumbnail;  // its thumbnail's URL
        QString imagePath;  // the full file behind it
        QString file;       // the file a sink wrote for it, named under the picture
        QString text;       // a text, a number or a media label, when it has no picture
        QString hash;       // its content hash, when the node it belongs to is waiting (what a pick is written as)
        int width = 0;
        int height = 0;
        QVariantMap media;  // a video or a sound: its player
    };
    struct NodeView {
        QString state;
        QString key;      // the cache key of the result the node last ended with (node.done, node.cached): what Freeze keeps (10.4)
        qreal progress = -1;
        qreal seconds = -1;
        QString error;
        QString errorDetail; // the whole text when `error` is the short form (a missing pack's words); else empty
        QVariantMap pack;    // that missing pack: {id, name, text, installable}; else empty (#264)
        QStringList warnings;
        QString notice; // a check's word on why the node cannot run now, and the fix (8.5)
        QString runsOn; // "<service> (<host>)" when a check routed the node off this machine (#404)
        QString predictedSize; // "1024 × 1024": the size its picture will have, from the check (#601); empty when not known
        QJsonObject sent;      // a waiting node: the seed literals (Increment, fixed) the paused run was started with, {node: {input: value}}
        QJsonObject atPause;   // and the document's seed literals when it paused (after Increment advanced them): unchanged means held
        QString continuing;    // the run a Continue started from this node, until an event of the node says where it is
        QJsonObject resolved;  // a waiting node (9.10): what the run drew before it, {path: {input: value}} (node.waiting's `auto`)
        QStringList held;      // a waiting node (9.10): the content hashes of what it holds, in item order
        QList<ItemView> items; // the items of a list result, or empty for a single value; the strip needs two or more
        bool itemsStale = false; // `items` are the last run's: the first item event or progress of this run makes them placeholders
        int runningItem = -1;    // the item being made now, or -1
        QString thumbnail;
        int thumbnailWidth = 0;
        int thumbnailHeight = 0;
        QVariantMap values;
        QVariantMap texts; // output -> its whole text, from the last run (CanvasModel::runTexts)
        QString textKey;   // the key in `texts` of the text the card's excerpt shows (a sink's shown value has no output), or empty
        QString thumbnailFile; // the file a sink wrote, named under its picture
        QString imagePath;     // the full image behind `thumbnail`, for Open, Copy and Save Image
        QVariantMap media;     // a video or sound result's player: type, url, label, width, height, duration, file
        QString points;        // a 3D view's last point cloud or splat (spec 14.6): the file of that output, else empty
        QVariantMap splatPose; // a splat's: the fitted pose of its meta (canvas/splat_data.h's SplatSpec keys); empty for a cloud
        QString cloudSource;   // the photo that cloud was made from (spec 14.6): the link's "node.port" (path id), its picture's id
        QString cloudPicture;  // (empty while not known: the first time it is, it is taken as the cloud's) and its file's path
        QString cloudFile;
        QString cloudPhoto;    // the photo's identity as the node said it with the cloud (the points' meta); empty: no reset
        bool replayed = false; // its result is an old run's, shown again: no new picture for a frame or a camera (12.7, 14.6)
        int cloudRuns = 0;     // how many results of it this session showed: a new one of the same photo is told from the old one
        QVariantMap compare;   // Compare Images: a, b, difference, composite ({url, source, width, height})
        bool live = false;     // `thumbnail` is a preview of the run going on now (9.4)
        QString text;          // a text, number or media label shown in the slot
        qreal textAspect = 0.5;
        QString inputThumbnail; // the image of the node's input file, before it runs
        int inputWidth = 0;
        int inputHeight = 0;
        bool inputMissing = false;
        QVariantMap inputMedia; // a Load Video's file before it runs: its player (playerOf), for the Video Frame it feeds
        QHash<QString, QString> inner; // a group's nodes: path id -> state
        QHash<QString, qreal> innerSeconds;
        bool fromCheck = false; // `error` is a kernel's check() error (#600), not a run's: the next check decides it
        void clearError() { error.clear(); errorDetail.clear(); pack.clear(); fromCheck = false; }
    };
    struct TabRuns {
        QHash<QString, NodeView> nodes; // by path id: every node, and each group instance holding one
        QVariantList errors;
        QVariantList checkErrors; // the last check's kernel errors (#600), listed after `errors`; each check replaces them
        QString lastStatus;
        int busy = 0;   // its runs waiting or active
        int epoch = 0;  // runs started, so an older check does not undo a run's states
        int edits = 0;  // and edits made, so an older check does not name the keys of another document
        QHash<QString, QString> checkKeys; // the key the last check made for each node, by path id (GraphCheck::keys)
        RunClock clock; // the last run's wall-clock time (#792)
        QJsonObject gpu; // the last check's memory estimate (#602)
        QJsonObject time; // the last check's run time estimate (#603)
        QJsonObject cost; // the last check's cost estimate (#403)
        QJsonObject timeAtStart; // the estimate the running run began with: what the time left counts down from
        QHash<QString, FooterSums> footer; // the last check's footer sums (footerSums), by path id of every level
        LiveTexts writing; // the answers its text nodes are writing (#837)
    };

    // What node.freeze would do to the selection.
    struct FreezePlan {
        QMap<QString, QString> freeze; // the nodes that can be frozen now and are not (or whose frozen result is gone), and to which key
        QStringList frozen;            // the nodes that are frozen
        QStringList refused;           // why the others cannot be, in words
        bool thaws() const { return freeze.isEmpty() && !frozen.isEmpty(); }
    };
    FreezePlan freezePlan() const;
    bool freezeThaws() const;
    QString tabId(int index) const;
    // The document of the tab takes hold of these results in the cache (10.4).
    void holdFrozen(int index, const QSet<QString> &keys) const;

    // Path ids and the level shown: a path's card (empty when the level has none for it), and
    // the path of a card.
    QString rowFor(const QString &key) const;
    QString keyFor(const QString &node) const;
    static qreal progressOf(const NodeView &view);
    QString startRun(const QString &target, bool first, const QString &from = {}, const QList<fugue::InputOverride> &extra = {},
                     const QJsonObject &resolved = {}, bool once = false);
    QString startOne(const QString &tab, const QString &target, bool first, const QString &from,
                     const WidgetEdit::HeldSeeds &toHold, const QList<fugue::InputOverride> &extra = {}, const QString &batch = {}, int batchRuns = 1);
    // The hashes picked on a waiting node, read from its `picks` input.
    QStringList picksOf(const QString &row) const;
    QVariantList m_waitingTold; // what waitingNodes said last, so waitingChanged is told once per change
    bool m_collecting = false;                 // showTab: show() collects the states here and the model takes them at once
    QHash<QString, QVariantMap> m_collected;   // by row
    bool m_startingContinue = false;
    QHash<QString, QJsonObject> m_sentSeeds; // run id -> the seed literals it was started with
    QSet<QString> m_continueRuns;            // the runs a Continue started
    QHash<QString, bool> m_continued;         // tab -> the last run there was a Continue that ended ok: its check uses the same answers
    void noteWaiting();
    QString currentTab() const;
    void onEvent(const QString &run, const QJsonObject &event);
    void onChecked(int ticket, const QJsonObject &nodes, const QJsonArray &problems, const QJsonArray &checkErrors, const QJsonObject &gpu = {},
                   const QJsonObject &runTime = {}, const QJsonObject &cost = {});
    void scheduleCheck(bool edit);
    void showTab();
    void show(const QString &tab, const QString &node);
    // The picture the node shows when it crops: what its image input receives, from the node linked
    // to it (its last result, else its input file's image). Empty `thumbnail` without one.
    struct Picture {
        QString thumbnail, path;
        int width = 0, height = 0;
        QString id; // the picture's identity (its thumbnail's hash); empty for a live frame
    };
    static QString pictureId(const QString &thumbnailUrl);
    Picture cropSource(const QString &tab, const QString &node) const;
    static QString existingFile(const QString &path); // `path` when it is an absolute path to a file, else empty
    Picture pictureOf(const QString &tab, const QString &from) const;
    // The video a node `from` gives (its result, else a Load Video's file before it runs): its player (playerOf), else empty.
    QVariantMap videoOf(const QString &tab, const QString &from) const;
    // The photo a 3D view reads now (spec 14.6): its link's source, the picture's id and the file of a Load Image there.
    struct Photo {
        QString source, picture, file;
        bool stale = false; // the node feeding it will run (or runs): its picture may change
    };
    Photo photoOf(const QString &tab, const QString &node) const;
    // Whether the cloud the view holds was made from the photo it reads now; adopts the picture's id the first time it is known.
    static bool cloudMatches(NodeView &view, const Photo &now);
    void flushProgress();
    void flushText();
    void setContext();
    void readNodes();
    void refreshInputs();
    void requestInputPreview(const QString &node);
    void onFilePreviewed(const QString &token, const QString &path, const QJsonObject &thumbnail);
    void updateRunning();
    QString nodeTitle(const QString &tab, const QString &path) const;
    static QString aggregate(const NodeView &view);
    // What one item shows, from its thumbnail object (empty: none) and its value (a text or a number shows as its excerpt).
    // The item the card `row` has selected (the view has two or more).
    const ItemView &selectedItem(const NodeView &view, const QString &row) const;
    static ItemView itemOf(const QJsonObject &thumbnail, const QJsonValue &value);
    // Takes a mapped node's item events, progress and the lists of its end into `view` (2.7); true when the strip changed.
    bool takeItems(NodeView &view, const QString &top, const QString &kind, const QJsonObject &event) const;

    CanvasModel *m_canvas;
    // Puts `error` on `view`: its message, and for a node of a pack that is not installed the words of
    // "Needs the X pack" with the full text kept for the tooltip (#264). `path` names an inner node.
    void setError(NodeView &view, const Error &error, const QString &path, bool inner) const;
    Workflows *m_workflows;
    RunService *m_service;
    const Registry *m_registry;
    struct NodeInfo {
        bool picture = true;      // the node shows its picture now (#263): the mode, its type and its override say so
        bool hideOverride = false; // the node's own Hide picture: no live frame either
        bool showsResult = false; // Preview, Save Image: a placeholder until a result comes
        bool savesFile = false;   // Save Image, Save Video, Save Audio: its chip or player names the file it wrote
        bool compares = false;    // Compare Images: its slot is a viewer of A and B (#62)
        QString labelA, labelB;   // what produced A and B: the linked node's title
        QString imageFile;        // the image file its file input names
        QString videoFile;        // Load Video: the video file its file input names
        bool picksFrame = false;  // Video Frame: its face shows the video at its input to pick a frame of
        QString videoFrom;        // and the path id of the node that feeds that input, if one does
        bool loadsImage = false;  // Load Image: its own result is that file, cropped and resized
        bool reshapes = false;    // Load Image with `resize` on or a crop: its file is not the picture it gives
        QString crop;             // its crop as written ("linked" when linked), for a group the one its inner Load Image gets
        QString resultFrom;       // a group instance: the path id of the inner node whose image output it shows
        QString waits;            // Pause ("pause"), Choose Images ("choose") or Video Frame ("frame"): the run can end at it (#784)
        bool crops = false;       // Crop (#73) and Rotate (#953): its slot shows the picture arriving at its input, under the frame or the level line
        bool panorama = false;    // 360 View (#1132): crops-like, its face looks around the picture at its `picture` input
        QString paintsOver;       // a node with a mask widget over an image input (Paint Mask): that input's name
        QString cropFrom;         // the path id of the node that feeds the followed input, if one does
        bool views = false;       // a 3D view (spec 14.6): an output of type fugue/points or fugue/splat; its face is a viewport
        bool splats = false;      // and it is a splat's
        QString overlayFrom;      // and the path id of the node that feeds its image input: the photo over the view
        QString overlayPort;      // and the output of that node the link comes from
        // The slot shows the picture arriving at an input of the node, not its own result.
        bool followsInput() const { return crops || !paintsOver.isEmpty(); }
    };
    static QString inputFileOf(const NodeInfo &info);
    // The nodes of the shown level whose pictures are not made: hidden ones that no shown Crop or Paint Mask, and no Video Frame, follows (#263).
    QSet<QString> noPictures() const;
    QHash<QString, NodeInfo> m_nodeInfo; // of the shown workflow
    QSet<QString> m_rowsMade;            // its nodes whose cards made their rows
    CommandRegistry *m_commands = nullptr;
    QHash<QString, TabRuns> m_tabs;
    // How the last run of a tab ended, "done" or "failed", until it is viewed (tabStates).
    QHash<QString, QString> m_endedMark;
    QVariantMap m_tabStates;
    QString stateOfTab(const QString &tab) const;
    void noteTabStates();
    QString m_runsOn;                                // the last runsOn() told
    void noteRunsOn();
    QuestionLedger m_questions; // the remote, budget and download questions the runs wait on
    QHash<QString, QString> m_tabOf; // run id -> tab id
    QHash<QString, QString> m_endedTabOf; // the same for runs that ended, for a warning said later (`run.warnings`, #814); the last few
    QStringList m_order;
    QSet<QString> m_first; // the waiting runs started ahead of the queue (they keep their order)
    int m_batch = 1;
    // A run that started (run.started) and has not ended: what it is doing now. One for each run going, whatever its lane, found by
    // the run's id: an event of one run never changes another's, whatever the nodes' path ids.
    struct Going {
        QString run;
        QString tab;
        QString node;     // the title of its running node
        QString nodePath; // and its path id
        qreal progress = -1;
        int item = -1;
        int items = 0;
        QString message;
    };
    QList<Going> m_going; // in the order they started
    Going *goingOf(const QString &run);
    const Going *goingOfTab(const QString &tab) const;
    // What the pill shows: the shown tab's run when it has one going; else, when the shown tab has runs waiting, none (they wait: nothing
    // of another tab's progress is theirs); else the first going of the window.
    const Going *pillRun() const;
    bool hasRuns(const QString &tab) const;
    QString m_shownTab;
    QTimer m_checkTimer;
    QSet<QString> m_countdown; // the runs whose time left counts down: plain full runs of the graph the shown estimate was checked on (#603)
    QTimer m_progressTimer;
    QSet<QString> m_pendingText; // the levels of the nodes whose text grew since the last flush
    QTimer m_textTimer;
    QTimer m_clockTimer; // once a second while a run of the shown tab goes: the pill's clock
    RunClock::Now m_clockNow;
    void tickClock();
    QHash<QString, qreal> m_pendingProgress; // canvas node id -> progress, of the shown tab
    QStringList m_running; // runningNodes() as last announced
    QHash<QString, QVariantMap> m_shown;     // what each node of the shown tab was last given
    // The latest check asked (m_ticket), the only one the run thread answers and the only
    // one applied: a newer one replaces it, taking over its edit.
    int m_ticket = 0;
    struct Ticket {
        QString tab;
        int epoch = 0;
        int edits = 0;
        bool edit = false; // asked after an edit: the last run's errors go
    };
    Ticket m_asked;
    bool m_checkFromEdit = false;
};

} // namespace fugue
