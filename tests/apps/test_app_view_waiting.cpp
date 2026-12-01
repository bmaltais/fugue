// The App view and a run that ends at a Pause or Choose Images (#784, spec 9.10, 12.17): the node shows over the result, Repeat waits for the
// person, and Continue binds the form as it is now, with the seeds the paused run used and what it drew, and starts again from the node.
// A fake run, as test_app_view.cpp; no window. Seam: apps/app_view.h.

#include <QJsonDocument>
#include <QSignalSpy>
#include <QtTest>

#include "apps/app_view.h"
#include "engine/registry.h"
#include "nodes/builtin.h"
#include "run/run_service.h"

using namespace fugue;

namespace {

// A Sampler (a random seed), a Pause after it, a Resize after that (a field of the form sits there) and a Preview of it.
QJsonObject workflow() {
    return QJsonDocument::fromJson(R"({
      "fugue": 1,
      "app": {"format": 1, "title": "Look first",
              "inputs": [{"role": "prompt", "targets": ["encode.prompt"], "label": "Prompt"},
                         {"role": "seed", "targets": ["sample.seed"]},
                         {"name": "width", "targets": ["after.width"], "min": 1, "max": 4096}],
              "outputs": [{"node": "view"}]},
      "graph": {"nodes": {
        "encode": {"type": "fugue/text-encode", "version": "1.0.0", "inputs": {"prompt": "old words"}},
        "sample": {"type": "fugue/sampler", "version": "1.2.0", "inputs": {"conditioning": {"from": "encode.conditioning"}, "seed": {"auto": "random"}, "steps": 4}},
        "pause": {"type": "fugue/pause", "version": "1.0.0", "inputs": {"value": {"from": "sample.latent"}}},
        "after": {"type": "fugue/resize", "version": "1.0.0", "inputs": {"image": {"from": "pause.value"}, "width": 64, "height": 64}},
        "view": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "after.image"}}}
      }}
    })").object();
}

// Two pauses in a row after the Sampler.
QJsonObject twoPauses() {
    QJsonObject json = workflow();
    QJsonObject graph = json.value("graph").toObject();
    QJsonObject nodes = graph.value("nodes").toObject();
    nodes.insert("pause2", QJsonObject{{"type", "fugue/pause"}, {"version", "1.0.0"},
                                       {"inputs", QJsonObject{{"value", QJsonObject{{"from", "pause.value"}}}}}});
    QJsonObject after = nodes.value("after").toObject();
    QJsonObject inputs = after.value("inputs").toObject();
    inputs.insert("image", QJsonObject{{"from", "pause2.value"}});
    after.insert("inputs", inputs);
    nodes.insert("after", after);
    graph.insert("nodes", nodes);
    json.insert("graph", graph);
    return json;
}

Document load(const QJsonObject &json) {
    const Result<Document> loaded = Document::fromJson(json);
    if (!loaded)
        qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

QJsonObject evt(const char *kind, QJsonObject more = {}) {
    more.insert("event", QLatin1String(kind));
    return more;
}

} // namespace

class TestAppViewWaiting : public QObject {
    Q_OBJECT
    Registry m_registry;
    QList<RunRequest> m_started;
    std::unique_ptr<AppView> m_view;

    // A run of tab "a" that ended at the Pause, which drew seed 777 for the Sampler.
    QString pausedRun(const QString &started = {}) {
        const QString run = started.isEmpty() ? m_view->run() : started;
        m_view->onEvent(run, evt("run.started"));
        m_view->onEvent(run, evt("node.waiting", {{"node", "pause"}, {"held", QJsonArray{"sha256:h"}},
                                                  {"shown", QJsonObject{{"value", "words"}}},
                                                  {"auto", QJsonObject{{"sample", QJsonObject{{"seed", 777}}}}}}));
        m_view->onEvent(run, evt("run.done", {{"status", "ok"}}));
        return run;
    }
    void waitAt(const QString &run, const QString &node, const QString &hash) {
        m_view->onEvent(run, evt("node.waiting", {{"node", node}, {"held", QJsonArray{hash}}, {"shown", QJsonObject{{"value", "words"}}}}));
        m_view->onEvent(run, evt("run.done", {{"status", "ok"}}));
    }
    static QJsonValue overrideOf(const RunRequest &request, const QString &path, const QString &input) {
        for (const InputOverride &given : request.overrides)
            if (given.path == path && given.input == input)
                return given.value.toJson();
        return QJsonValue::Undefined;
    }

private slots:
    void initTestCase() { nodes::addBuiltinNodeTypes(m_registry); }

    void init() {
        m_started.clear();
        m_view = std::make_unique<AppView>(
            [this](const RunRequest &request) {
                m_started << request;
                return QStringLiteral("run%1").arg(m_started.size());
            },
            [](const QString &) {}, &m_registry);
        m_view->show("a", load(workflow()), {});
    }

    void aRunThatEndedAtAPauseShowsItOverTheResult() {
        pausedRun();
        const QVariantMap waiting = m_view->waiting();
        QCOMPARE(waiting.value("node").toString(), QStringLiteral("pause"));
        QCOMPARE(waiting.value("kind").toString(), QStringLiteral("pause"));
        QCOMPARE(waiting.value("text").toString(), QStringLiteral("words"));
        QCOMPARE(waiting.value("enabled").toBool(), true);
    }

    // The workflow's app block went (its file was read again, a paste over it) and the view is told only as Continue asks for it.
    void continueStartsNothingOnceTheWorkflowIsNoApp() {
        pausedRun();
        QJsonObject plain = workflow();
        plain.remove("app");
        connect(m_view.get(), &AppView::documentWanted, this, [this, plain] { m_view->show("a", load(plain), {}); });
        m_view->markStale();
        QVERIFY(m_view->continueWaiting().isEmpty());
        QVERIFY(!m_view->isApp());
        QCOMPARE(m_started.size(), 1);
    }

    void repeatDoesNotRunAgainWhileTheRunWaitsForYou() {
        m_view->setLiveMode(QStringLiteral("repeat")); // starts its first run
        QTest::qWait(50);
        QCOMPARE(m_started.size(), 1);
        pausedRun(QStringLiteral("run1"));
        QTest::qWait(100);
        QCOMPARE(m_started.size(), 1); // Repeat would have started another run, and the picker would never show
        QVERIFY(!m_view->waiting().isEmpty());
    }

    void continueBindsTheFormAsItIsNowWithTheSeedsAndWhatTheRunDrew() {
        pausedRun();
        const double seedUsed = m_started.first().document.graph.nodes.value("sample").inputs.value("seed").literal().toDouble();
        // After the pause: a field after the node (the width) and one before it (the prompt) are edited.
        m_view->setValue("width", 128);
        m_view->setValue("prompt", "new words");
        const QString run = m_view->continueWaiting();
        QCOMPARE(m_started.size(), 2);
        QVERIFY(!run.isEmpty());
        const RunRequest &again = m_started.last();
        QCOMPARE(again.from, QStringLiteral("pause"));
        // The edit after the node takes effect, and so does the one before it (the node will find its answer stale and wait again).
        QCOMPARE(again.document.graph.nodes.value("after").inputs.value("width").literal().toDouble(), 128.0);
        QCOMPARE(again.document.graph.nodes.value("encode").inputs.value("prompt").literal().toString(), QStringLiteral("new words"));
        // The seeds are the paused run's, and what it drew is written back; the node is told to use its answer.
        QCOMPARE(again.document.graph.nodes.value("sample").inputs.value("seed").literal().toDouble(), seedUsed);
        QCOMPARE(overrideOf(again, "sample", "seed").toInt(), 777);
        QCOMPARE(overrideOf(again, "pause", "approved").toString(), QStringLiteral("sha256:h"));
        QCOMPARE(overrideOf(again, "pause", "resume").toString(), QStringLiteral("stored"));
        QVERIFY(m_view->waiting().isEmpty()); // the question is answered
        QVERIFY(m_view->continueWaiting().isEmpty()); // and a second press starts nothing
        QCOMPARE(m_started.size(), 2);
    }

    // The answers are overrides for one run, in no document: the second wait must send the first answer again, or the run stops at the
    // first pause for ever.
    void theAnswersGivenInATakeAreSentOnEveryLaterContinue() {
        m_view->show("a", load(twoPauses()), {});
        const QString first = m_view->run();
        m_view->onEvent(first, evt("run.started"));
        waitAt(first, "pause", "sha256:one");
        QCOMPARE(m_view->continueWaiting(), QStringLiteral("run2"));
        QVERIFY(m_started.last().document.graph.nodes.value("pause").inputs.value("approved").isEmpty()); // not written in the document
        m_view->onEvent("run2", evt("run.started"));
        waitAt("run2", "pause2", "sha256:two");
        QCOMPARE(m_view->continueWaiting(), QStringLiteral("run3"));
        const RunRequest &third = m_started.last();
        QCOMPARE(third.from, QStringLiteral("pause2"));
        QCOMPARE(overrideOf(third, "pause", "approved").toString(), QStringLiteral("sha256:one"));
        QCOMPARE(overrideOf(third, "pause2", "approved").toString(), QStringLiteral("sha256:two"));
        QCOMPARE(overrideOf(third, "pause2", "resume").toString(), QStringLiteral("stored"));
        // A run of the person's own starts over.
        m_view->onEvent("run3", evt("run.done", {{"status", "ok"}}));
        m_view->run();
        QVERIFY(overrideOf(m_started.last(), "pause", "approved").isUndefined());
    }

    // Live: an edit after a pause reruns with the answers of this take and `resume` = `stored`, so a pause whose value is unchanged passes.
    void aLiveRerunAfterAPauseSendsTheAnswersGiven() {
        m_view->setLiveMode(QStringLiteral("live")); // its first run
        QTest::qWait(50);
        if (m_started.isEmpty())
            m_view->run();
        QCOMPARE(m_started.size(), 1);
        m_view->onEvent("run1", evt("run.started"));
        waitAt("run1", "pause", "sha256:h");
        QCOMPARE(m_view->continueWaiting(), QStringLiteral("run2"));
        m_view->onEvent("run2", evt("run.started"));
        m_view->onEvent("run2", evt("run.done", {{"status", "ok"}}));
        QTest::qWait(50);
        const int before = m_started.size();
        m_view->setValue("width", 200); // an edit
        QTRY_VERIFY_WITH_TIMEOUT(m_started.size() > before, 5000); // the Live debounce
        const RunRequest &live = m_started.last();
        QVERIFY(live.live);
        QCOMPARE(overrideOf(live, "pause", "approved").toString(), QStringLiteral("sha256:h"));
        QCOMPARE(overrideOf(live, "pause", "resume").toString(), QStringLiteral("stored"));
    }
};

QTEST_GUILESS_MAIN(TestAppViewWaiting)
#include "test_app_view_waiting.moc"
