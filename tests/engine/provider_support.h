#pragma once

// Test helpers for providers: waiting for an asynchronous reply.

#include <QtTest>

#include <functional>
#include <optional>

#include "engine/provider.h"

namespace fugue::test {

// Spins the event loop until `done()` holds or `timeoutMs` pass. Qt's qWaitFor sleeps 10 ms between looks, and a reply that crosses a few
// event-loop turns (the network thread, a zero timer) then costs 10 ms each; this one looks again after 0.5 ms.
template <typename Done> bool waitUntil(Done &&done, int timeoutMs = 5000) {
    QElapsedTimer clock;
    clock.start();
    for (;;) {
        QCoreApplication::processEvents();
        if (done())
            return true;
        if (clock.elapsed() >= timeoutMs)
            return false;
        QThread::usleep(500);
    }
}

// QTRY_VERIFY and QTRY_COMPARE with waitUntil's wait: a QTRY_* looks every 50 ms (qWait), so each one costs up to 50 ms more than the
// thing it waits for. `actual` and `expected` are evaluated again after the wait, as the QTRY_* do.
#define FUGUE_WAIT_VERIFY(expr, timeoutMs) \
    do { \
        fugue::test::waitUntil([&] { return bool(expr); }, timeoutMs); \
        QVERIFY(expr); \
    } while (false)
#define FUGUE_WAIT_COMPARE(actual, expected, timeoutMs) \
    do { \
        fugue::test::waitUntil([&] { return (actual) == (expected); }, timeoutMs); \
        QCOMPARE(actual, expected); \
    } while (false)

// Calls an operation and spins the event loop until its reply arrives (or 5 seconds pass).
template <typename T> Result<T> await(std::function<void(Reply<T>)> call) {
    std::optional<Result<T>> got;
    call([&](const Result<T> &outcome) { got = outcome; });
    if (!waitUntil([&] { return got.has_value(); }, 5000))
        return Result<T>(makeError(QStringLiteral("internal"), QStringLiteral("No reply.")));
    return *got;
}

} // namespace fugue::test
