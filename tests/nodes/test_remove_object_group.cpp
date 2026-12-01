// The Remove Object group of the pack examples/packs/io.github.bmaltais.fugue-remove-object
// (remove-object/): it loads from the pack and compiles with the pack.
//
// Seam: the real pack folder through loadPack and the built-in registry; no helper is started, so
// nothing here runs the model (the node runs on the fake helper and in the pack's own pytest).

#include <QDir>
#include <QtTest>

#include "../test_paths.h"
#include "engine/compiler.h"
#include "engine/document.h"
#include "engine/group_library.h"
#include "engine/pack_loader.h"
#include "engine/registry.h"
#include "nodes/builtin.h"

using namespace fugue;

namespace {

const QString kPack = QStringLiteral("io.github.bmaltais.fugue-remove-object");
const QString kGroup = kPack + QStringLiteral("/remove-object");

Document instanceOf(const NodeType &group, const Registry &registry) {
    Document doc;
    Node instance;
    instance.type = group.id;
    instance.version = group.version;
    doc.graph.nodes.insert("cut", instance);
    embedGroupTypes(doc, registry);
    return doc;
}

} // namespace

class TestRemoveObjectGroup : public QObject {
    Q_OBJECT

    static LoadedPack loadInto(Registry &registry) {
        nodes::addBuiltinNodeTypes(registry);
        return loadPack(registry, (fugueSourceDir() + QStringLiteral("/examples/packs/")) + kPack);
    }

private slots:
    void thePackLoadsWithTheNodeAndTheGroup() {
        Registry registry;
        const LoadedPack pack = loadInto(registry);
        QVERIFY2(pack.enabled && pack.disabled.isEmpty(), qPrintable(pack.errors.value(0).message));
        QVERIFY(pack.nodes.contains(kGroup));
        QVERIFY(pack.nodes.contains(kPack + "/lama-fill"));
    }

    void theDefinitionLoadsAndItsNodesExist() {
        Registry registry;
        loadInto(registry);
        const NodeType *group = registry.nodeType(kGroup);
        const Result<Document> file = loadLibraryGroup(*group);
        QVERIFY2(file.ok(), qPrintable(file.errors().value(0).message));
        const GroupDefinition *definition = file->group(kGroup);
        QVERIFY(definition);
        QVERIFY(!definition->nodes.isEmpty());
        for (const Node &node : definition->nodes) {
            const NodeType *type = registry.nodeTypeAt(node.type, node.version.major);
            QVERIFY2(type && type->version.minor >= node.version.minor, qPrintable(node.type));
        }
    }

    void anInstanceCompilesWithThePackAndOnlyWantsItsImage() {
        Registry registry;
        loadInto(registry);
        Document doc = instanceOf(*registry.nodeType(kGroup), registry);
        QVERIFY(doc.group(kGroup));
        const Compilation compiled = compile(doc, registry);
        for (const Error &error : compiled.errors())
            QVERIFY2(error.severity != Error::Severity::Error || error.code == QLatin1String("missing_input"),
                     qPrintable(error.code + ": " + error.message));
    }
};

QTEST_GUILESS_MAIN(TestRemoveObjectGroup)
#include "test_remove_object_group.moc"
