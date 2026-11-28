#include "cli/terminal.h"

#include <QByteArray>
#include <QTextStream>

#include <poll.h>
#include <cerrno>
#include <termios.h>
#include <unistd.h>

#include "cli/canvas_run.h"

namespace fugue::cli {

bool onTerminal() { return isatty(STDIN_FILENO) && isatty(STDERR_FILENO); }

void say(const QString &text) {
    QTextStream err(stderr);
    err << text << '\n';
    err.flush();
}

Answer yesNo(const QString &question, bool discardTypeAhead) {
    if (!onTerminal())
        return Answer::NoHuman;
    if (discardTypeAhead)
        tcflush(STDIN_FILENO, TCIFLUSH);
    QTextStream err(stderr);
    err << question << " [y/N] ";
    err.flush();
    // The line is read a byte at a time straight from the descriptor, so nothing is buffered out of sight of the poll: an answer
    // typed ahead is read at once, and a Ctrl-C or a TERM ends the wait (a read would retry after the signal) and counts as no.
    QByteArray bytes;
    for (;;) {
        if (stopRequested())
            return Answer::No;
        pollfd fd{STDIN_FILENO, POLLIN, 0};
        if (poll(&fd, 1, 100) <= 0)
            continue;
        char c = 0;
        const ssize_t got = read(STDIN_FILENO, &c, 1);
        if (got < 0 && errno == EINTR)
            continue;
        if (got != 1 || c == '\n')
            break;
        bytes.append(c);
    }
    const QString line = QString::fromUtf8(bytes).trimmed().toLower();
    if (line == QLatin1String("y") || line == QLatin1String("yes"))
        return Answer::Yes;
    return Answer::No;
}

} // namespace fugue::cli
