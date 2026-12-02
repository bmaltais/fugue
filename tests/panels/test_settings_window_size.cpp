// What the Settings window remembers of its size (#748): kept between runs, never nonsense, and written only when it changes.

#include <QTemporaryDir>
#include <QtTest>

#include "settings/settings_window_size.h"

using namespace fugue;

class TestSettingsWindowSize : public QObject {
    Q_OBJECT

    static void put(const QString &path, const QByteArray &text) {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(text);
    }

private slots:
    void aSizeRememberedIsThereInTheNextRunAndAFreshOneHasNone() {
        QTemporaryDir dir;
        const QString path = dir.filePath("state/settings-window.json"); // the folder does not exist yet
        SettingsWindowSize first(path);
        QCOMPARE(first.width(), 0);
        QCOMPARE(first.height(), 0);
        first.remember(1010, 710);
        SettingsWindowSize again(path);
        QCOMPARE(again.width(), 1010);
        QCOMPARE(again.height(), 710);
    }

    void aFileThatIsNotASizeGivesNone() {
        QTemporaryDir dir;
        const QString path = dir.filePath("w.json");
        for (const QByteArray &text : {QByteArray("not json"), QByteArray("[]"), QByteArray(R"({"width": 900})"),
                                       QByteArray(R"({"width": -5, "height": 600})"), QByteArray(R"({"width": "wide", "height": 600})")}) {
            put(path, text);
            SettingsWindowSize size(path);
            QVERIFY2(size.width() == 0 && size.height() == 0, text.constData());
        }
    }

    void aSizeOutOfRangeIsKeptInside() {
        QTemporaryDir dir;
        const QString path = dir.filePath("w.json");
        put(path, R"({"width": 3, "height": 99999999})");
        SettingsWindowSize size(path);
        QCOMPARE(size.width(), int(SettingsWindowSize::kMin));
        QCOMPARE(size.height(), int(SettingsWindowSize::kMax));
        SettingsWindowSize other(dir.filePath("o.json"));
        other.remember(-1, 50000);
        SettingsWindowSize again(dir.filePath("o.json"));
        QCOMPARE(again.width(), int(SettingsWindowSize::kMin));
        QCOMPARE(again.height(), int(SettingsWindowSize::kMax));
    }

    void theSameSizeIsNotWrittenAgain() {
        QTemporaryDir dir;
        const QString path = dir.filePath("w.json");
        SettingsWindowSize size(path);
        size.remember(880, 600);
        QVERIFY(QFile::remove(path));
        size.remember(880, 600); // what it has: nothing to write
        QVERIFY(!QFile::exists(path));
        size.remember(881, 600);
        QVERIFY(QFile::exists(path));
    }
};

QTEST_MAIN(TestSettingsWindowSize)
#include "test_settings_window_size.moc"
