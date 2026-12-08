#pragma once

// Where the PhotoCraft panel's action runs (#847 slice 6, docs/photocraft-panel.md "Run on"): the window's Run on, for an action sent from PhotoCraft.
//
// Fugue decides everything about a place and says it in `fugue canvas places <action> --json` (cli/canvas_act.cpp): the places (Automatic, This computer, each
// paired or SSH host and RunPod instance, a cloud service that can run the whole action), whether each answers, the models of the action it lacks and can get
// by itself, what the run would cost there and the month's budget against it. This class asks it, keeps the answer, and says it in words; the person's choice
// is one more flag of the run (`--on`, `--provider`, `--fetch-missing`, and the yes to a consent or a budget, `--allow-remote` and `--over-budget`) that the
// companion passes to `canvas act` as it is. The panel holds no placement rule of its own, so the window, the command line and the panel cannot disagree.
//
// Nothing is asked until `setProgram` names the `fugue` to ask (a test, or main()): a panel with no program shows no Run on and sends no flag.

#include <functional>
#include <optional>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

namespace fugue::photocraft {

// A file a host has of a model's name and another size (`models.host_files`): Fugue's window asks "Use it?", and the run reads it only on a yes.
struct HostFile {
    QString model; // the workflow's model, as its handle names it
    QString file;  // the host's own file
    double size = -1; // its bytes; -1 when the host does not say
};

// The models of the action that a place lacks (a host or a pod; the others have none to say).
struct PlaceModels {
    int total = 0;
    int missing = 0;     // the place lacks them
    int missingHere = 0; // read on this computer by nodes that stay here, and not here
    int fetchable = 0;   // of `missing`, the ones the place can get itself from the source
    double sizeBytes = 0;
    int unknownSizes = 0;
    QStringList licenses;
    QStringList problems;
    QList<HostFile> hostFiles; // of `missing`, the ones the host has its own file of the name for: the person's yes uses it
};

// A monthly budget against this run: Fugue's figure (engine/budget_check.h BudgetFigure::toJson).
struct PlaceBudget {
    QString instance;
    QString state; // ok, near, unpriced or over
    double budgetUsd = 0;
    double spentUsd = 0;    // spent this month and held by runs going
    double estimateUsd = 0; // this run
    double remainingUsd = 0;
    bool atLeast = false;
    int percent = 0; // of the budget, after this run
};

struct Place {
    QString name;  // "" Automatic, "local" This computer, else an instance's name
    QString kind;  // auto, local, host, runpod or cloud
    QString state; // unknown (Automatic), ready, not_running (a pod that is not up) or not_answering
    QString reason;
    bool billed = false;      // a RunPod pod bills while it is up
    bool offMachine = false;  // a cloud service: pictures and words leave this computer
    bool allowed = true;      // the person has said yes to that already (kept for the service)
    std::optional<PlaceModels> models;
    QString costKind;   // none, unknown, at_least, about or exact; empty: no estimate
    QString costAmount; // "$0.042"
    QList<PlaceBudget> budget;
    QString defaultPlace; // Automatic only: where it goes by the action's Run on or this computer's setting (#941); empty: Fugue picks
    QString defaultBy;    // who says so: "computer" (this computer's setting) or "action" (its own Run on)

    QString value() const { return name.isEmpty() ? QStringLiteral("auto") : name; } // what the chooser and the choice file say
    bool away() const { return kind == QLatin1String("host") || kind == QLatin1String("runpod"); }
};

struct PlaceList {
    QString action;
    QList<Place> places;
};

// `canvas places <action> --json`'s whole output. A wrong type, a missing key or output that is no JSON is `why`, never a guess.
std::optional<PlaceList> parsePlaces(const QByteArray &output, QString *why);

} // namespace fugue::photocraft

namespace fugue {

class PhotoCraftPlaces : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made by the panel")
    // The chooser shows only when there is a choice to make: a place besides Automatic and This computer.
    Q_PROPERTY(bool shown READ shown NOTIFY changed)
    // [{value, text}] for the chooser, `current` the chosen one's value ("auto" is Automatic).
    Q_PROPERTY(QVariantList options READ options NOTIFY changed)
    Q_PROPERTY(QString current READ current NOTIFY changed)
    Q_PROPERTY(QString kind READ kind NOTIFY changed) // of the chosen one: auto, local, host, runpod or cloud
    // What Fugue says of the chosen place, in words (empty when there is nothing to say), and how it should look: "", "warn" or "error".
    Q_PROPERTY(QString line READ line NOTIFY changed)
    Q_PROPERTY(QString tone READ tone NOTIFY changed)
    // The place gets models first: the primary then says "Download and run" (PhotoCraftPanel::primaryText).
    Q_PROPERTY(bool fetchesOnRun READ fetchesOnRun NOTIFY changed)
    // The question a run waits on (a monthly budget, sending the picture to a service, or using a host's own file of a model's name): {title, lines: [text], advice, yes}; empty when none is asked.
    Q_PROPERTY(QVariantMap question READ question NOTIFY changed)

public:
    explicit PhotoCraftPlaces(QObject *parent = nullptr);
    ~PhotoCraftPlaces() override;

    static constexpr int kLimitMs = 20000;
    static constexpr int kEveryMs = 30000;

    // The `fugue` to ask; empty (the default) asks nothing. For tests, a stand-in script.
    void setProgram(const QString &program) { m_program = program; }
    // The Fugue action whose places are shown (the one the chosen action runs) and the values its run binds (`canvas act`'s `--set`: the Model
    // chooser's file, "model=<name>"), so a place's models are those of the run that will go; asked at once when either changes, and again by `refresh`.
    void setAction(const QString &fugueAction, const QStringList &sets = {});
    // The window is shown: the places are read and read again every half minute, never while a run goes.
    void setActive(bool active);
    void setBusy(bool busy) { m_busy = busy; }
    // The chosen action's name, as the panel says it ("Generative fill"), for the sentences.
    void setLabel(const QString &label) { m_label = label; }
    // The chosen place's value ("auto", "local" or a name); one the list does not have is Automatic.
    Q_INVOKABLE void select(const QString &value);
    Q_INVOKABLE void refresh();
    // The person's answer to `question`: yes lets this run go (its flags carry it), no drops it.
    Q_INVOKABLE void answer(bool yes);

    bool shown() const;
    QVariantList options() const;
    QString current() const { return chosen().value(); }
    QString kind() const { return chosen().kind; }
    QString line() const;
    QString tone() const;
    bool fetchesOnRun() const;
    QVariantMap question() const { return m_question; }

    // Why Generate cannot go from here, in words, or empty: the place does not answer, lacks models it cannot get, or is being asked again for
    // another action or model.
    QString blocker() const;
    // Whether this computer's own models matter for the run: Automatic and This computer, and a place that leaves some node here.
    bool localModelsMatter() const;
    // The flags this run adds to `canvas act` (through the companion): no place for Automatic. A yes adds exactly what it answered, once.
    QStringList arguments();
    // True (and the question is set) when this run must be asked about first: what it needs (a service to send to, a budget to pass) is not
    // all covered by the yes being answered now.
    bool mustAsk(const QString &actionLabel);

    // The list as it was last read; empty before the first answer. `problem` is why it could not be read.
    const photocraft::PlaceList &list() const { return m_list; }
    QString problem() const { return m_problem; }

signals:
    void changed();
    // The person's answer to the question; the panel starts the run again on a yes.
    void answered(bool yes);

private:
    const photocraft::Place &chosen() const;
    // The row of where the run goes: the chosen one, or for Automatic with a default the default's, so its state, models, cost and consent
    // are said and asked as if it were chosen. The run's flags still name only what was chosen.
    const photocraft::Place &runsOn() const;
    // What a run on the chosen place needs a yes for: the services it would send to that the person has not allowed, the budgets it would pass, the
    // host files (their names) it would read in place of the workflow's.
    struct Consent {
        QStringList allowRemote;
        QStringList overBudget;
        QStringList hostFiles;
        bool isEmpty() const { return allowRemote.isEmpty() && overBudget.isEmpty() && hostFiles.isEmpty(); }
        bool covers(const Consent &needed) const;
    };
    Consent needed() const;
    void request();
    void end(const QStringList &sets, int exitCode, QProcess::ExitStatus how);
    QString placeText(const photocraft::Place &place) const;
    QStringList sentences() const;

    QString m_program;
    QString m_action;
    QStringList m_sets;     // the values the run binds now
    QStringList m_listSets; // those `m_list` was read for
    QString m_wanted = QStringLiteral("auto");
    QString m_label;
    photocraft::PlaceList m_list;
    QString m_problem;
    bool m_active = false;
    bool m_busy = false;
    bool m_again = false;
    Consent m_asked;   // what the open question asks
    Consent m_granted; // the yes being answered now: it lives only while that answer starts the run
    QProcess *m_process = nullptr;
    QTimer m_limit;
    QTimer m_every;
    QVariantMap m_question;
};

} // namespace fugue
