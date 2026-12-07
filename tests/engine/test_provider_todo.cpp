// One cause, one action after a failed helper install (provider_todo.h).

#include <QtTest>

#include "engine/provider_todo.h"

using namespace fugue;

class TestProviderTodo : public QObject {
    Q_OBJECT
private slots:
    void aFailedInstallReplacesTheStaleTestAdvice() {
        const ToDo todo = whatToDo("error", "Install it there (fugue pair --ssh testhost).", "fugue pair --ssh testhost", 100, "error", "Set the Model folders of this provider.", 200);
        QCOMPARE(todo.text, QStringLiteral("Set the Model folders of this provider."));
        QCOMPARE(todo.command, QStringLiteral("fugue pair --ssh testhost")); // retry stays one click away
    }
    void aTestMadeAfterTheFailedInstallWins() {
        const ToDo todo = whatToDo("error", "Check that `ssh testhost` works.", "", 300, "error", "Set the Model folders of this provider.", 200);
        QCOMPARE(todo.text, QStringLiteral("Check that `ssh testhost` works."));
    }
    void theTestAdviceStandsWhenNoInstallFailed() {
        const ToDo todo = whatToDo("error", "Check that `ssh testhost` works.", "", 0, "", "", 0);
        QCOMPARE(todo.text, QStringLiteral("Check that `ssh testhost` works."));
        QVERIFY(todo.command.isEmpty());
    }
    void nothingIsSaidWhileAnInstallRunsOrAfterAnAnswer() {
        QVERIFY(whatToDo("error", "stale", "cmd", 1, "running", "", 2).text.isEmpty());
        QVERIFY(whatToDo("ok", "", "", 0, "", "", 0).text.isEmpty());
        QVERIFY(whatToDo("", "", "", 0, "error", "", 0).text.isEmpty()); // an error with no hint says nothing to do
    }
};

QTEST_GUILESS_MAIN(TestProviderTodo)
#include "test_provider_todo.moc"
