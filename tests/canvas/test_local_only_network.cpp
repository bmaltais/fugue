// The network access manager of Fugue's windows refuses what is not local (local_only_network.h): a string that reaches an item that reads
// markup cannot make it fetch an address. A server on this machine counts the connections made to it.

#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTcpServer>
#include <QtTest>

#include "local_only_network.h"

namespace {

// A page with a Text that reads markup (the worst case: an `<img>` it is given is fetched), a StyledText one, a ToolTip, whose own Text
// guesses its format, and an Image. `address` is what the markup names. (Not a Button: the Text a Button makes for its own label has no QML
// context, and Qt dereferences it for an `<img>` in the label: a crash that no network manager can stop. Fugue's buttons draw their own
// contentItem, which bin/check-quick insists on.)
const char *page = R"(
import QtQuick
import QtQuick.Controls
Item {
    id: root
    property string address
    width: 400; height: 300
    Text { id: rich; width: 300; textFormat: Text.RichText; text: "<img src=\"" + root.address + "\">" }
    Text { y: 60; width: 300; textFormat: Text.StyledText; text: "<img src=\"" + root.address + "\">" }
    ToolTip { y: 120; visible: true; text: "<img src=\"" + root.address + "\">" }
    Image { y: 180; source: root.address }
}
)";

int connectionsMade(bool refuse) {
    QTcpServer server;
    if (!server.listen(QHostAddress::LocalHost))
        return -1;
    int connections = 0;
    QObject::connect(&server, &QTcpServer::newConnection, [&] {
        ++connections;
        while (QTcpSocket *socket = server.nextPendingConnection())
            socket->deleteLater();
    });
    QQmlEngine engine;
    if (refuse)
        fugue::useLocalOnlyNetwork(engine);
    QQuickWindow window; // before the page: the page, parented to it, goes with it
    QQmlComponent component(&engine);
    component.setData(page, QUrl(QStringLiteral("file:///fugue-test/page.qml")));
    QObject *root = component.create();
    if (!root)
        return -2;
    root->setProperty("address", QStringLiteral("http://127.0.0.1:%1/pixel.png").arg(server.serverPort()));
    qobject_cast<QQuickItem *>(root)->setParentItem(window.contentItem());
    window.resize(400, 300);
    window.show();
    QTest::qWait(600);
    return connections;
}

} // namespace

class LocalOnlyNetworkTest : public QObject {
    Q_OBJECT
private slots:
    // The control: without the guard the same page does connect, so the test below proves something.
    void withoutItAPageFetchesTheAddress() { QVERIFY2(connectionsMade(false) > 0, "the page did not fetch: the test proves nothing"); }
    void withItNothingIsFetched() { QCOMPARE(connectionsMade(true), 0); }

    void aDataAddressAndALocalFileStillLoad() {
        QTemporaryDir folder;
        QImage image(8, 8, QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(folder.filePath(QStringLiteral("a.png"))));
        QByteArray png;
        QBuffer buffer(&png);
        buffer.open(QIODevice::WriteOnly);
        image.save(&buffer, "PNG");
        QQmlEngine engine;
        fugue::useLocalOnlyNetwork(engine);
        for (const QString &source : {QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64()),
                                      QUrl::fromLocalFile(folder.filePath(QStringLiteral("a.png"))).toString()}) {
            QQmlComponent component(&engine);
            component.setData(QByteArrayLiteral("import QtQuick\nImage { asynchronous: true; cache: false }"), QUrl());
            std::unique_ptr<QObject> picture(component.create());
            QVERIFY(picture);
            picture->setProperty("source", source);
            QTRY_COMPARE_WITH_TIMEOUT(picture->property("status").toInt(), 1, 3000); // Image.Ready
        }
    }
};

QTEST_MAIN(LocalOnlyNetworkTest)
#include "test_local_only_network.moc"
