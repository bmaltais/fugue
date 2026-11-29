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
};

QTEST_GUILESS_MAIN(TestAppViewWaiting)
#include "test_app_view_waiting.moc"
