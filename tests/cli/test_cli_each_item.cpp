// Each item from the command line (#1138, spec 2.7): three pictures through Choose Images (which passes every picture on as a list under
// --continue-pauses) and Each item into an Image Grid make three grids of one picture each, where the same workflow without Each item makes
// one grid of three. Seam: the real `fugue` subprocess with an empty HOME and its real nodes.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"

namespace {

// Three pictures, a Choose Images that passes them on, an Image Grid with no gap, and a Save Image; `gridImages` is the JSON the Image Grid's
// `images` input holds, `between` the nodes put before it.
QByteArray workflow(const QByteArray &gridImages, const QByteArray &between) {
    return R"({"fugue": 1, "graph": {"nodes": {
      "a": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "pics/a.png"}},
      "b": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "pics/b.png"}},
      "c": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "pics/c.png"}},
      "style": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "pics/a.png"}},
      "pick": {"type": "fugue/choose-images", "version": "1.0.0", "inputs": {"images": [{"from": "a.image"}, {"from": "b.image"}, {"from": "c.image"}]}},
      )" + between + R"(
      "grid": {"type": "fugue/image-grid", "version": "1.0.0", "inputs": {"images": )" + gridImages + R"(, "gap": 0}},
      "save": {"type": "fugue/save-image", "version": "1.1.0", "inputs": {"image": {"from": "grid.image"}, "name": "each"}}}}})";
}

// A 1x1 PNG of each colour (red, green, blue): real pictures through the real loader.
const char *kPictures[][2] = {{"a", "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGP4z8AAAAMBAQDJ/pLvAAAAAElFTkSuQmCC"},
                              {"b", "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGNg+M8AAAICAQB7CYF4AAAAAElFTkSuQmCC"},
                              {"c", "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGNgYPgPAAEDAQAIicLsAAAAAElFTkSuQmCC"}};

const char *kEach = R"("each": {"type": "fugue/each-item", "version": "1.0.0", "inputs": {"list": {"from": "pick.images"}}},)";

// The size a PNG file says in its header.
QSize pngSize(const QString &file) {
    QFile in(file);
    if (!in.open(QIODevice::ReadOnly))
        return {};
    const QByteArray head = in.read(24);
    const auto be32 = [&](int at) { return int(quint8(head[at]) << 24 | quint8(head[at + 1]) << 16 | quint8(head[at + 2]) << 8 | quint8(head[at + 3])); };
    return head.size() == 24 ? QSize(be32(16), be32(20)) : QSize();
}

} // namespace

class TestCliEachItem : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString path(const QString &name) const { return m_dir.filePath(name); }

    int fugue(const QStringList &args) const {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (const char *variable : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR", "XDG_PICTURES_DIR", "TMPDIR",
                                     "FUGUE_HOME", "FUGUE_PROJECT", "FUGUE_BASE_XDG_CONFIG_HOME", "FUGUE_BASE_XDG_DATA_HOME", "FUGUE_BASE_XDG_STATE_HOME",
                                     "FUGUE_BASE_XDG_RUNTIME_DIR", "QT_QPA_PLATFORM", "DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS"})
            env.remove(QString::fromLatin1(variable));
        env.insert("HOME", path("home"));
        env.insert("FUGUE_HELPER", "");
        QProcess process;
        process.setProcessEnvironment(env);
        process.setWorkingDirectory(path("home"));
        process.start(fugueBinary(), args);
        if (!process.waitForFinished(120000)) {
            process.kill();
            process.waitForFinished();
            return -1;
        }
        return process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -2;
    }

    void write(const QString &file, const QByteArray &bytes) const {
        QFile out(file);
        QVERIFY(out.open(QIODevice::WriteOnly));
        out.write(bytes);
    }

    QStringList saved() const { return QDir(path("home/Pictures/Fugue")).entryList({"*.png"}, QDir::Files, QDir::Name); }

private slots:
    void init() {
        QVERIFY(m_dir.isValid());
        QVERIFY(QDir().mkpath(path("home/pics")));
        for (const auto &picture : kPictures)
            write(path(QStringLiteral("home/pics/%1.png").arg(picture[0])), QByteArray::fromBase64(picture[1]));
        write(path("home/each.fugue"),
              workflow(R"({"from": "each.items"})", kEach));
        // Each item on one link and a picture on the other: every run gets its shot and the picture.
        write(path("home/mixed.fugue"), workflow(R"([{"from": "each.items"}, {"from": "style.image"}])", kEach));
        write(path("home/plain.fugue"), workflow(R"({"from": "pick.images"})", ""));
    }
    void cleanup() { QDir(path("home")).removeRecursively(); }

    void withoutEachItemTheThreePicturesMakeOneGrid() {
        QCOMPARE(fugue({"run", "plain.fugue", "--wait", "--json", "--continue-pauses"}), 0);
        QCOMPARE(saved(), QStringList{"each.png"});
        QCOMPARE(pngSize(path("home/Pictures/Fugue/each.png")), QSize(2, 2)); // three pictures in a square of four
    }

    void eachItemMakesOneGridOfOnePerPicture() {
        QCOMPARE(fugue({"run", "each.fugue", "--wait", "--json", "--continue-pauses"}), 0);
        QCOMPARE(saved(), (QStringList{"each-2.png", "each-3.png", "each.png"}));
        for (const QString &name : saved())
            QCOMPARE(pngSize(path("home/Pictures/Fugue/" + name)), QSize(1, 1)); // each a grid of one picture
    }

    // Only the link from Each item maps: the picture on the other link goes to every run, so each grid has two pictures, not five joined into one list of
    // five that maps into five runs.
    void aPictureLinkedBesideEachItemGoesToEveryRun() {
        QCOMPARE(fugue({"run", "mixed.fugue", "--wait", "--json", "--continue-pauses"}), 0);
        QCOMPARE(saved(), (QStringList{"each-2.png", "each-3.png", "each.png"}));
        for (const QString &name : saved()) {
            const QSize size = pngSize(path("home/Pictures/Fugue/" + name));
            QCOMPARE(size.width() * size.height(), 2); // each a grid of two pictures
        }
    }
};

QTEST_GUILESS_MAIN(TestCliEachItem)
#include "test_cli_each_item.moc"
