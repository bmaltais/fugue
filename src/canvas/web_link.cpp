#include "canvas/web_link.h"

#include <QDesktopServices>
#include <QLoggingCategory>

#include "canvas/note_markdown.h"

namespace fugue {

namespace {
Q_LOGGING_CATEGORY(webLinkLog, "fugue.weblink")
std::function<void(const QUrl &)> &opener() {
    static std::function<void(const QUrl &)> hook;
    return hook;
}
} // namespace

QString WebLink::address(const QString &text) {
    NoteLink link;
    if (!classifyNoteLink(text, link) || link.kind != NoteLink::Kind::Web)
        return {};
    return link.address;
}

bool WebLink::open(const QString &text) {
    const QString shown = address(text);
    if (shown.isEmpty()) {
        qCWarning(webLinkLog) << "not opened, not a plain web address (http or https, a host, no user info):" << text.left(200);
        return false;
    }
    // The address the person was shown, not the text the data wrote.
    const QUrl url = QUrl::fromEncoded(shown.toLatin1(), QUrl::StrictMode);
    if (opener())
        opener()(url);
    else
        QDesktopServices::openUrl(url);
    return true;
}

void WebLink::setOpener(std::function<void(const QUrl &)> hook) { opener() = std::move(hook); }

} // namespace fugue
