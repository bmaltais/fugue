#pragma once

// Include after <QtTest>. The QTRY_* macros (QTRY_VERIFY, QTRY_COMPARE and their _WITH_TIMEOUT forms) look again every 50 ms when the timeout
// is 350 ms or more (qtestcase.h, QTRY_IMPL), so each one costs up to 50 ms more than what it waits for: a window test with 60 of them spends
// 1.5 s there on average. Here they look every 5 ms. The timeouts are the same (they are counted in steps, as Qt counts them, so a
// loaded machine that sleeps longer than a step gives a longer wait, as it does with Qt's).
#include <QtTest>

#undef QTRY_IMPL
#define QTRY_IMPL(expr, timeoutAsGiven) \
    const auto qt_test_timeoutAsMs = std::chrono::milliseconds{timeoutAsGiven}; \
    const auto qt_test_step = qt_test_timeoutAsMs < std::chrono::milliseconds(35) ? qt_test_timeoutAsMs / 7 + std::chrono::milliseconds(1) \
                                                                                  : std::chrono::milliseconds(5); \
    { QTRY_LOOP_IMPL(expr, qt_test_timeoutAsMs, qt_test_step) } \
    QTRY_TIMEOUT_DEBUG_IMPL(expr, qt_test_timeoutAsMs, qt_test_step)
