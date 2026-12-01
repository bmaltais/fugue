// A run's text on the command line (#837, cli/run_text.h): what a follower prints of live.jsonl and events.jsonl, pass by pass, and what a
// killed process leaves (cli::sweepLive).
//
// Seam: RunText on a run folder the test writes, as a worker does, in the orders a 50 ms poll can meet. No process, no model.

#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>

#include <sys/stat.h>

#include "cli/run_text.h"
#include "cli/runs.h"
#include "engine/json.h"
#include "engine/queue.h"
#include "engine/run_folder.h"

using namespace fugue;
using namespace fugue::cli;

namespace {

QList<QJsonObject> g_lines;
QString g_words;

struct Follower {
    explicit Follower(bool json) {
        g_lines.clear();
        g_words.clear();
        context.json = json;
        context.line = [](const QByteArray &line) { g_lines << QJsonDocument::fromJson(line).object(); };
        context.words = [](const QString &words) { g_words += words; };
        text = std::make_unique<RunText>(folder, context, false);
    }
    void event(const char *kind, QJsonObject more = {}) {
        more.insert("event", kind);
        folder.appendEvent(more);
    }
    void live(const QString &words, QJsonObject more = {}) {
        more.insert("event", "node.text");
        more.insert("node", "w");
        more.insert("text", words);
        folder.appendLive(more);
    }
    // One pass of a follower (cli/runs.cpp streamEvents).
    void pass() {
        text->read();
        const QList<QJsonObject> events = folder.events();
        for (; printed < events.size(); ++printed)
            if (text->event(events.at(printed)))
                context.line(compactJson(events.at(printed)));
        text->show();
    }
    // The words of item `item` as a script that follows the events has them, and every event's name in order.
    static QString wordsOf(int item) {
        QString words;
        for (const QJsonObject &line : std::as_const(g_lines))
            if (line.value("event") == QLatin1String("node.text") && line.value("item").toInt(-1) == item)
                words = (line.value("reset").toBool() ? QString() : words) + line.value("text").toString();
        return words;
    }
    static QStringList names() {
        QStringList names;
        for (const QJsonObject &line : std::as_const(g_lines))
            names << line.value("event").toString() + (line.contains("item") ? QStringLiteral(" %1").arg(line.value("item").toInt()) : QString());
        return names;
    }

    QTemporaryDir dir;
    RunFolder folder = RunFolder::create(dir.path()).value();
    Context context;
    std::unique_ptr<RunText> text;
    int printed = 0;
};

QJsonObject item(int index, const QString &text) {
    return {{"node", "w"}, {"item", index}, {"items", 3}, {"outputs", QJsonObject{{"text", text}}}};
}

// A mapped node of three items: the first ends with its last words unread, the second starts and ends between two passes, the third goes on.
void mapped(Follower &f) {
    f.event("node.running", {{"node", "w"}});
    f.live("one ", {{"item", 0}});
    f.pass();
    f.live("and two", {{"item", 0}});
    f.event("node.item", item(0, "one and two"));
    f.live("second ", {{"item", 1}, {"reset", true}});
    f.live("item", {{"item", 1}});
    f.event("node.item", item(1, "second item"));
    f.live("third", {{"item", 2}, {"reset", true}});
    f.pass();
    f.live(" time", {{"item", 2}});
    f.pass();
    f.event("node.item", item(2, "third time"));
    f.event("node.done", {{"node", "w"}, {"outputs", QJsonObject{{"text", QJsonArray{"one and two", "second item", "third time"}}}}});
    f.event("run.done", {{"status", "ok"}});
    f.pass();
}

} // namespace

class TestRunText : public QObject {
    Q_OBJECT

private slots:
    void aMappedNodesItemsAreEachSaidOnceWithJson() {
        Follower f(true);
        mapped(f);
        QCOMPARE(Follower::wordsOf(0), QStringLiteral("one and two"));
        QCOMPARE(Follower::wordsOf(2), QStringLiteral("third time"));
        // No words of an item after its end, and none of it twice.
        QStringList names = Follower::names();
        QCOMPARE(names, (QStringList{"node.running", "node.text 0", "node.text 0", "node.item 0", "node.item 1", "node.text 2", "node.text 2", "node.item 2",
                                     "node.done", "run.done"}));
        QVERIFY(g_words.isEmpty());
    }

    void aMappedNodesItemsAreEachSaidOnceToAPerson() {
        Follower f(false);
        mapped(f);
        QCOMPARE(g_words, QStringLiteral("[w #1]\none and two\n[w #3]\nthird time\n"));
        QVERIFY(!Follower::names().filter("node.text").size());
    }

    // Words of an attempt that ended are not said after the node has started again; a held answer comes whole at its end.
    void anOlderAttemptsWordsAreDropped() {
        Follower f(true);
        f.event("node.running", {{"node", "w"}});
        f.pass();
        f.live("first try");
        QTest::qWait(5); // the times of the lines are milliseconds
        f.event("node.running", {{"node", "w"}});
        QTest::qWait(5);
        f.live("", {{"stage", "writing"}});
        f.pass();
        f.live("", {{"stage", "writing"}});
        f.event("node.done", {{"node", "w"}, {"outputs", QJsonObject{{"text", "second"}}}});
        f.pass();
        QCOMPARE(Follower::wordsOf(-1), QStringLiteral("second"));
        for (const QJsonObject &line : std::as_const(g_lines))
            QVERIFY(line.value("text").toString() != QLatin1String("first try"));
    }

    // A killed worker leaves its live.jsonl: only its user could read it, and the next start removes it. One of a run that goes stays.
    void whatAKilledProcessLeftIsSweptAtTheNextStart() {
        QTemporaryDir dir;
        Context context;
        context.runsRoot = dir.filePath("runs");
        context.queueDir = dir.filePath("queue");
        context.lockPath = dir.filePath("engine.lock");
        const RunFolder dead = RunFolder::create(context.runsRoot).value(), going = RunFolder::create(context.runsRoot).value();
        QVERIFY(QDir().mkpath(context.queueDir));
        for (const RunFolder *folder : {&dead, &going}) {
            QVERIFY(folder->appendLive({{"event", "node.text"}, {"node", "w"}, {"text", "half an ans"}}));
            struct stat made {};
            QCOMPARE(::stat(QFile::encodeName(folder->livePath()).constData(), &made), 0);
            QCOMPARE(int(made.st_mode & 0777), 0600);
        }
        const Queue queue(context.queueDir);
        QVERIFY(queue.enqueueForThisProcess(going.id(), {}, false));
        sweepLive(context);
        QVERIFY(!QFileInfo::exists(dead.livePath()));
        QVERIFY(QFileInfo::exists(going.livePath()));
    }

    void everyEventLineIsSafeToLookAt() {
        const QJsonObject event{{"text", QStringLiteral("a\x1b[2J\u009b1m\u007f\u202eb\u2066c é")}};
        const QByteArray safe = terminalSafe(compactJson(event));
        for (const char c : safe)
            QVERIFY(uchar(c) >= 0x20 && uchar(c) != 0x7f);
        QVERIFY(!safe.contains("\xc2\x9b") && !safe.contains("\xe2\x80\xae") && !safe.contains("\xe2\x81\xa6"));
        QCOMPARE(QJsonDocument::fromJson(safe).object(), event); // and means the same
    }
};

QTEST_GUILESS_MAIN(TestRunText)
#include "test_run_text.moc"
