#include "open_outside.h"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QProcess>
#include <QStandardPaths>
#include <QUrl>

#include "engine/fugue_home.h"
#include "engine/project.h"

namespace fugue {

namespace {

// QDesktopServices calls a slot of an object for a scheme it was given.
class OutsideOpener : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;
public slots:
    void open(const QUrl &url) {
        // Called again from inside its handler, QDesktopServices goes straight to Qt's own opener.
        if (!openOutside(url))
            QDesktopServices::openUrl(url);
    }
};

} // namespace

bool openOutside(const QUrl &url) {
    const QString xdgOpen = QStandardPaths::findExecutable(QStringLiteral("xdg-open"));
    if (xdgOpen.isEmpty())
        return false;
    QProcess process;
    process.setProgram(xdgOpen);
    process.setArguments({url.isLocalFile() ? url.toLocalFile() : url.toString(QUrl::FullyEncoded)});
    process.setProcessEnvironment(userEnvironment());
    process.setStandardInputFile(QProcess::nullDevice());
    return process.startDetached();
}

void openOutsideInProjects() {
    if (fugueHome().isEmpty())
        return;
    static auto *opener = new OutsideOpener(QCoreApplication::instance());
    for (const char *scheme : {"file", "http", "https"})
        QDesktopServices::setUrlHandler(QString::fromLatin1(scheme), opener, "open");
}

} // namespace fugue

#include "open_outside.moc"
