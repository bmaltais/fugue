#pragma once

#include <QQuickItem>
#include <QString>
#include <QtTest>

namespace test_support {

// An item the test needs: `lookup(name)` is retried for up to five seconds (the time QTRY_VERIFY waits), then
// the item is returned, never null. When it never shows, the test stops with its name: qFatal ends the binary
// at once and prints the name. A QTRY_VERIFY2 inside a helper only returns from the helper, and the caller
// then dereferences the null (#1114). Each window test makes its NEED(name) from this with its own finder:
//   #define NEED(name) test_support::needItem(name, [&](const QString &n) { return find(sw(app), n); })
template <typename Lookup>
QQuickItem *needItem(const QString &name, Lookup lookup) {
    QQuickItem *found = nullptr;
    QTest::qWaitFor([&] { return (found = lookup(name)) != nullptr; }, 5000);
    if (!found)
        qFatal("no item named \"%s\"", qPrintable(name));
    return found;
}

} // namespace test_support
