// The compiled-in node manifests (src/nodes/manifests): every one loads cleanly,
// is a fugue/ node, and sits in the folder named after it.

#include <QDirIterator>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/file_hashes.h"
#include "engine/freeze.h"
#include "engine/json.h"
#include "engine/pack_loader.h"
#include "engine/registry.h"
#include "engine/result_cache.h"
#include "nodes/builtin.h"

using namespace fugue;

namespace {

QStringList manifestPaths() {
    QStringList paths;
    QDirIterator it(":/fugue/nodes", {"node.json"}, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext())
        paths << it.next();
    return paths;
}

} // namespace

class TestBuiltin : public QObject {
    Q_OBJECT

private slots:
    void everyManifestLoadsWithoutErrors() {
        for (const QString &path : manifestPaths()) {
            const Result<QJsonObject> manifest = readJsonObject(path);
            QVERIFY2(manifest.ok(), qPrintable(path));
            const QString id = manifest.value().value("id").toString();
            QVERIFY2(id.startsWith("fugue/"), qPrintable(path));
            QCOMPARE(id.mid(6), QFileInfo(path).dir().dirName());
        }
    }

    // The fugue pack loads through the pack loader: every node.json is listed in pack.json (an
    // unlisted one is a warning in `errors`), none is disabled, and the declared type is there.
    void theFuguePackLoadsWithoutProblems() {
        Registry registry;
        const LoadedPack pack = loadPack(registry, ":/fugue/nodes", PackOrigin::BuiltIn);
        QVERIFY2(pack.enabled, qPrintable(pack.errors.value(0).message));
        for (const Error &error : pack.errors)
            QFAIL(qPrintable(error.message));
        for (const PackProblem &node : pack.disabled)
            QFAIL(qPrintable(node.node + ": " + node.reason));
        QCOMPARE(pack.nodes.size(), manifestPaths().size());
        QVERIFY(!registry.packVersion("fugue").isEmpty());
        QVERIFY(registry.portType(*PortType::parse("fugue/image-model")) != nullptr);
    }

    void addBuiltinNodeTypesRegistersThemAll() {
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        QCOMPARE(registry.nodeTypes().size(), manifestPaths().size());
        QVERIFY(registry.nodeType("fugue/text") != nullptr);
    }

    // A sink with outputs (Save Image's `file`, Pause's `value`) is a sink all the same: a frozen one would write nothing.
    void aSinkThatHasOutputsIsNotFrozenEither() {
        Registry real;
        nodes::addBuiltinNodeTypes(real);
        QTemporaryDir dir;
        ResultCache cache(dir.filePath("results"));
        FileHashes hashes(dir.filePath("hashes.json"));
        const QString key = "sha256:" + QString(64, 'c');
        int sinks = 0;
        for (const NodeType *type : real.nodeTypes()) {
            if (!type->sink || type->outputs.isEmpty() || type->id.startsWith("fugue/canvas-"))
                continue;
            ++sinks;
            QVERIFY(cache.store(key, type->id, {{"file", Value(QString("x"))}}, dir.path(), {}, hashes).ok());
            Document document;
            Node node;
            node.type = type->id;
            node.version = type->version;
            document.graph.nodes.insert("n", node);
            const FreezeChoice choice = chooseFreeze({&document, "n", key, {}}, &real, cache);
            QVERIFY2(!choice.ok(), qPrintable(type->id));
            QCOMPARE(choice.code, QStringLiteral("freeze_no_outputs"));
        }
        QVERIFY(sinks >= 6); // save-image, save-video, save-audio, pause, choose-images, compare-images
    }
};

QTEST_GUILESS_MAIN(TestBuiltin)
#include "test_builtin.moc"
