#pragma once

// The one way a QML surface opens a web address that came from data (a template.json, a model catalog entry, a provider definition,
// a note): `WebLink.open(text)`. It opens `text` only when classifyNoteLink says it is a plain web address (http/https, a host, no user
// info), and opens the encoded form `address()` shows, so a person is shown what opens (the host in punycode). Anything else logs
// why and opens nothing. No state, so any window may call it, the apps window included. tests/qml_web_links.sh keeps every
// other QML file from calling `Qt.openUrlExternally` on anything but a local path.

#include <QObject>
#include <QString>
#include <QUrl>
#include <QtQmlIntegration/qqmlintegration.h>
#include <functional>

namespace fugue {

class WebLink : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    explicit WebLink(QObject *parent = nullptr) : QObject(parent) {}

    // The encoded address `text` opens, or "" when it is not a plain web address.
    Q_INVOKABLE static QString address(const QString &text);
    // Whether `text` is a plain web address: a caller hides or shows as plain text what is not.
    Q_INVOKABLE static bool isWeb(const QString &text) { return !address(text).isEmpty(); }
    // Opens the address, true when it did; false (and a logged reason) for anything else, nothing opened.
    Q_INVOKABLE static bool open(const QString &text);

    // Tests: where an address goes instead of the system's browser; an empty function restores it.
    static void setOpener(std::function<void(const QUrl &)> opener);
};

} // namespace fugue
