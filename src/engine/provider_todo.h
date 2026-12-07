#pragma once

// What to do after an ssh host's helper did not come up: one cause, one action (the Providers detail page).
//
// A failed install leaves two answers: the Test before it ("no helper at ..."), which is stale once an install was tried, and the install's
// own reason ("testhost has no model folder"). Showing both gave two rows of different advice. The newer of the two wins (a Test made after
// the failed install is the truth now); on a tie the install's, which is the more exact. The command to install by hand goes with either.

#include <QString>

namespace fugue {

struct ToDo {
    QString text;    // the one sentence; empty when there is nothing to do
    QString command; // `fugue pair --ssh <host>` to copy or to run from the window; empty when it would not help
    bool operator==(const ToDo &other) const { return text == other.text && command == other.command; }
};

// `testState` is "error" or something else; `updateState` is the host update's ("", "running", "done", "error").
// `testAt` and `updateAt` are when each answered (ms since the epoch; 0 when unknown).
inline ToDo whatToDo(const QString &testState, const QString &testHint, const QString &testCommand, qint64 testAt, const QString &updateState, const QString &updateHint, qint64 updateAt) {
    if (updateState == QLatin1String("running"))
        return {};
    const bool updateSays = updateState == QLatin1String("error") && !updateHint.isEmpty();
    const bool testSays = testState == QLatin1String("error") && !testHint.isEmpty();
    if (updateSays && (!testSays || updateAt >= testAt))
        return {updateHint, testCommand};
    if (testSays)
        return {testHint, testCommand};
    return {};
}

} // namespace fugue
