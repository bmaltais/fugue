// WebLink (canvas/web_link.h): the one opener a QML surface uses for an address that came from data. It opens a plain web address in its
// encoded form and nothing else. Model level: the system's browser is replaced by a recording function.

#include <QtTest>

#include "canvas/web_link.h"

using fugue::WebLink;

class TestWebLink : public QObject {
    Q_OBJECT

    QList<QUrl> opened;

private slots:
    void init() {
        opened.clear();
        WebLink::setOpener([this](const QUrl &url) { opened << url; });
    }
    void cleanup() { WebLink::setOpener({}); }

    void aPlainHttpsAddressOpensAsItIs() {
        QVERIFY(WebLink::open(QStringLiteral("https://example.org/license?a=1")));
        QCOMPARE(opened, QList<QUrl>{QUrl(QStringLiteral("https://example.org/license?a=1"))});
        QCOMPARE(WebLink::address(QStringLiteral("https://example.org/license?a=1")), QStringLiteral("https://example.org/license?a=1"));
        QVERIFY(WebLink::isWeb(QStringLiteral("http://example.org")));
    }

    void aLookAlikeHostIsShownAndOpenedAsPunycode() {
        const QString text = QString::fromUtf8("https://аpple.com/a"); // a Cyrillic "a"
        const QString shown = WebLink::address(text);
        QVERIFY(shown.startsWith(QStringLiteral("https://xn--")));
        QVERIFY(shown.endsWith(QStringLiteral(".com/a")));
        QVERIFY(shown.toLatin1() == shown.toUtf8()); // ASCII only
        QVERIFY(WebLink::open(text));
        QCOMPARE(opened.size(), 1);
        QCOMPARE(QString::fromLatin1(opened.first().toEncoded()), shown);
    }

    void anythingElseOpensNothing_data() {
        QTest::addColumn<QString>("text");
        QTest::newRow("javascript") << QStringLiteral("javascript:alert(1)");
        QTest::newRow("file") << QStringLiteral("file:///etc/passwd");
        QTest::newRow("a path") << QStringLiteral("/etc/passwd");
        QTest::newRow("user info") << QStringLiteral("https://user:pw@example.org/");
        QTest::newRow("user only") << QStringLiteral("https://example.org@evil.example/");
        QTest::newRow("no host") << QStringLiteral("https:///path");
        QTest::newRow("mailto") << QStringLiteral("mailto:a@example.org");
        QTest::newRow("node link") << QStringLiteral("node:gen");
        QTest::newRow("a space") << QStringLiteral("https://example.org/a b");
        QTest::newRow("empty") << QString();
    }
    void anythingElseOpensNothing() {
        QFETCH(QString, text);
        QVERIFY(!WebLink::isWeb(text));
        QCOMPARE(WebLink::address(text), QString());
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("not opened")));
        QVERIFY(!WebLink::open(text));
        QVERIFY(opened.isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestWebLink)
#include "test_web_link.moc"
