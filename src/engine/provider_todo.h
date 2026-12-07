#pragma once

// What to do after an ssh host's helper did not come up: one cause, one action (the Providers detail page).
//
// A failed install leaves two answers: the Test before it ("no helper at ..."), which is stale once an install was tried, and the install's
// own reason ("testhost has no model folder"). Showing both gave two rows of different advice. The install's reason wins, because it is
// the newer and the more exact; the Test's stands when no install failed. The command to install by hand goes with either.

#include <QString>

namespace fugue {

struct ToDo {
    QString text;    // the one sentence; empty when there is nothing to do
    QString command; // `fugue pair --ssh <host>` to copy or to run from the window; empty when it would not help
    bool operator==(const ToDo &other) const { return text == other.text && command == other.command; }
};

// `testState` is "error" or something else; `updateState` is the host update's ("", "running", "done", "error").
inline ToDo whatToDo(const QString &testState, const QString &testHint, const QString &testCommand, const QString &updateState, const QString &updateHint) {
    if (updateState == QLatin1String("running"))
        return {};
    if (updateState == QLatin1String("error") && !updateHint.isEmpty())
        return {updateHint, testCommand};
    if (testState == QLatin1String("error") && !testHint.isEmpty())
        return {testHint, testCommand};
    return {};
}

} // namespace fugue
