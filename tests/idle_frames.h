#pragma once

// The performance budget's measure (docs/canvas-look.md 20.17): a settled window swaps no frame.

#include <QElapsedTimer>
#include <QQuickWindow>
#include <QtTest>

namespace test_support {

// The window is let to settle (no frame swapped for `quietMs`; -1 if it never does within 10 s), then the frames it swaps in the next
// `countMs` are counted. Polled in 50 ms steps, not in fixed windows of `quietMs`: a window that settles at once costs `quietMs`, not
// a whole window more.
inline int framesOnceSettled(QQuickWindow *window, int quietMs = 300, int countMs = 500) {
    int frames = 0;
    const auto connection = QObject::connect(window, &QQuickWindow::frameSwapped, window, [&frames] { ++frames; });
    QElapsedTimer quietFor;
    quietFor.start();
    int seen = 0;
    bool settled = false;
    for (int waited = 0; waited < 10000 && !settled; waited += 50) {
        QTest::qWait(50);
        if (frames != seen) {
            seen = frames;
            quietFor.restart();
        }
        settled = quietFor.elapsed() >= quietMs;
    }
    int result = -1;
    if (settled) {
        frames = 0;
        QTest::qWait(countMs);
        result = frames;
    }
    QObject::disconnect(connection);
    return result;
}

} // namespace test_support
