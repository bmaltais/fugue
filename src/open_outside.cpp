#include "open_outside.h"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QFileInfo>
#include <QMimeDatabase>
#include <QProcess>
#include <QStandardPaths>
#include <QUrl>

#include "engine/fugue_home.h"
#include "engine/project.h"

namespace fugue {

namespace {

constexpr const char *kSchemes[] = {"file", "http", "https"};

QString g_xdgOpen; // set while the route is installed: the xdg-open it runs

// Starts xdg-open on `url` in the ordinary session's environment; false when it could not be started.
bool startXdgOpen(const QUrl &url) {
    QProcess process;
    process.setProgram(g_xdgOpen);
    // A plain local path as a path; anything more (a query, a fragment, a host) as the address, which xdg-open passes on whole.
    const bool plainFile = url.isLocalFile() && url.host().isEmpty() && !url.hasQuery() && !url.hasFragment();
    process.setArguments({plainFile ? url.toLocalFile() : url.toString(QUrl::FullyEncoded)});
    process.setProcessEnvironment(userEnvironment());
    process.setStandardInputFile(QProcess::nullDevice());
    return process.startDetached();
}

// Whether the person set a program to show the file: xdg-open and Qt's opener both start whether or not one is, so their answer
// alone is always yes. Asked of xdg-mime in the ordinary session's environment (where mimeapps.list is); yes when it cannot be asked.
bool hasProgramFor(const QString &file) {
    const QString xdgMime = QStandardPaths::findExecutable(QStringLiteral("xdg-mime"));
    if (xdgMime.isEmpty())
        return true;
    QProcess query;
    query.setProcessEnvironment(userEnvironment());
    query.setStandardInputFile(QProcess::nullDevice());
    query.start(xdgMime, {QStringLiteral("query"), QStringLiteral("default"), QMimeDatabase().mimeTypeForFile(file).name()});
    if (!query.waitForFinished(3000)) {
        query.kill();
        query.waitForFinished();
        return true;
    }
    return !query.readAllStandardOutput().trimmed().isEmpty();
}

// QDesktopServices calls a slot of an object for a scheme it was given. The slot cannot answer (openUrl then always says yes),
// so C++ that needs the answer calls openOutside(); this is for QML's Qt.openUrlExternally.
class OutsideOpener : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;
    ~OutsideOpener() override {
        // Taken back before the object goes, as Qt asks, however the application ends.
        for (const char *scheme : kSchemes)
            QDesktopServices::unsetUrlHandler(QString::fromLatin1(scheme));
        g_xdgOpen.clear();
    }
public slots:
    void open(const QUrl &url) {
        // Called again from inside its handler, QDesktopServices goes straight to Qt's own opener.
        if (!startXdgOpen(url))
            QDesktopServices::openUrl(url);
    }
};

} // namespace

bool openOutside(const QUrl &url) {
    if (url.isLocalFile() && QFileInfo(url.toLocalFile()).isFile() && !hasProgramFor(url.toLocalFile()))
        return false;
    return g_xdgOpen.isEmpty() ? QDesktopServices::openUrl(url) : startXdgOpen(url);
}

void openOutsideInProjects() {
    if (fugueHome().isEmpty() || !g_xdgOpen.isEmpty())
        return;
    g_xdgOpen = QStandardPaths::findExecutable(QStringLiteral("xdg-open"));
    if (g_xdgOpen.isEmpty())
        return; // Qt's own opener, as before
    auto *opener = new OutsideOpener(QCoreApplication::instance());
    for (const char *scheme : kSchemes)
        QDesktopServices::setUrlHandler(QString::fromLatin1(scheme), opener, "open");
}

} // namespace fugue

#include "open_outside.moc"
