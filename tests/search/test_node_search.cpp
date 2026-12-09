// Node search without a window (spec 12.8): ranking, filtering by a dragged link's port,
// and what accepting a result does to the canvas.

#include <QTemporaryDir>
#include <QtTest>

#include "canvas/canvas_model.h"
#include "engine/document.h"
#include "engine/pack_loader.h"
#include "engine/registry.h"
#include "nodes/builtin.h"
#include "search/node_search.h"

using namespace fugue;

namespace {

Document load(const QByteArray &json) {
    const Result<Document> loaded = Document::load(json);
    if (!loaded.ok())
        qFatal("fixture does not load: %s", qPrintable(loaded.error().message));
    return loaded.value();
}

const char *small = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a red fox"}},
    "save": {"type": "fugue/save-image", "version": "1.0.0", "inputs": {}}
  }},
  "layout": {"nodes": {"prompt": {"pos": [20, 100]}, "save": {"pos": [660, 300]}}}
})";

QStringList names(SearchResults *results) {
    QStringList out;
    for (int i = 0; i < results->rowCount(); ++i)
        out << results->data(results->index(i), SearchResults::Name).toString();
    return out;
}

} // namespace

class TestNodeSearch : public QObject {
    Q_OBJECT

    Registry registry;
    std::unique_ptr<CanvasModel> canvas;
    NodeSearch *search = nullptr;

private slots:
    void initTestCase() { nodes::addBuiltinNodeTypes(registry); }
    void init() {
        canvas = std::make_unique<CanvasModel>(&registry);
        canvas->setDocument(load(small));
        search = canvas->search();
    }

    // The #23 acceptance test: a pack of fake nodes on disk loads, validates and shows in search.
    void aNodeFromAPackOnDiskShowsInSearch() {
        QTemporaryDir root;
        const QString id = "io.github.alice.tools";
        QDir().mkpath(root.path() + "/io.github.alice.tools/sharpen");
        const auto put = [](const QString &path, const QByteArray &text) {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(text);
        };
        put(root.path() + "/io.github.alice.tools/pack.json", R"({"manifest": 1, "id": "io.github.alice.tools", "version": "1.2.0",
            "name": "Alice tools", "nodes": ["sharpen"]})");
        put(root.path() + "/io.github.alice.tools/sharpen/node.json", R"({"manifest": 1, "id": "io.github.alice.tools/sharpen",
            "version": "1.2.0", "name": "Sharpen Plus", "category": "Image/Filter", "keywords": ["unsharp-mask-plus"],
            "runtime": {"kind": "command", "entry": "./sharpen.sh"},
            "inputs": [{"name": "image", "type": "image"}], "outputs": [{"name": "image", "type": "image"}]})");
        Registry withPack;
        nodes::addBuiltinNodeTypes(withPack);
        QVERIFY(!loadPacks(withPack, {root.path()}).hasProblems());
        CanvasModel model(&withPack);
        model.setDocument(load(small));
        model.search()->openAt(10, 20);
        model.search()->setQuery("unsharp-mask-plus");
        QCOMPARE(names(model.search()->results()), QStringList{"Sharpen Plus"});
    }

    void emptyQueryListsEveryNodeTypeByCategory() {
        search->openAt(10, 20);
        QVERIFY(search->active());
        QCOMPARE(search->count(), int(registry.nodeTypes().size()));
        QStringList basic; // Basic first, then by name, whichever nodes that is
        for (const NodeType *type : registry.nodeTypes())
            if (type->category == QLatin1String("Basic"))
                basic << type->name;
        std::sort(basic.begin(), basic.end(), [](const QString &a, const QString &b) { return a.compare(b, Qt::CaseInsensitive) < 0; });
        QCOMPARE(names(search->results()).first(), basic.first());
    }

    void ranksNameBeforeKeywordBeforeDescription() {
        search->openAt(0, 0);
        search->setQuery("blend");
        QCOMPARE(names(search->results()).first(), QString("Blend"));
        search->setQuery("downscale"); // a keyword of Resize only
        QCOMPARE(names(search->results()).first(), QString("Resize"));
        search->setQuery("upscale"); // the name of Upscale Image beats Resize's keyword
        QCOMPARE(names(search->results()).first(), QString("Upscale Image"));
        search->setQuery("bright");
        QCOMPARE(names(search->results()).first(), QString("Brightness and Contrast"));
    }

    void matchesWordsInAnyOrderCaseInsensitively() {
        search->openAt(0, 0);
        search->setQuery("CROP image");
        QCOMPARE(names(search->results()).first(), QString("Crop"));
        search->setQuery("contrast bright");
        QCOMPARE(names(search->results()).first(), QString("Brightness and Contrast"));
    }

    void matchesLettersInOrderWhenNothingBetterDoes() {
        search->openAt(0, 0);
        search->setQuery("brct");
        QCOMPARE(names(search->results()), QStringList{"Brightness and Contrast"});
    }

    void matchesTheCategory() {
        search->openAt(0, 0);
        search->setQuery("transform");
        const QStringList found = names(search->results());
        QVERIFY(QSet<QString>(found.begin(), found.end()).contains(QSet<QString>{"Crop", "Resize", "Rotate"}) && !found.contains("Invert"));
    }

    void noMatchGivesNoResults() {
        search->openAt(0, 0);
        search->setQuery("zzzzqq");
        QCOMPARE(search->count(), 0);
    }

    void resultsCarryCategoryPortsAndVersion() {
        search->openAt(0, 0);
        search->setQuery("crop");
        auto *r = search->results();
        const QModelIndex i = r->index(0);
        QCOMPARE(r->data(i, SearchResults::Category).toString(), QString("Image/Transform"));
        QCOMPARE(r->data(i, SearchResults::Version).toString(), registry.nodeType("fugue/crop")->version.toString());
        const QVariantList inputs = r->data(i, SearchResults::Inputs).toList();
        QCOMPARE(inputs.first().toMap().value("type").toString(), QString("image"));
        const QVariantList outputs = r->data(i, SearchResults::Outputs).toList();
        QCOMPARE(outputs.size(), 5); // the cut picture, then the box as fractions: fx, fy, fw, fh (Crop 1.2.0)
        QCOMPARE(outputs.first().toMap().value("type").toString(), QString("image"));
    }

    // A repeating input shows as a new node's face does (6.1.2): the declared inputs and the empty row's key, "Add LoRA".
    void aRepeatingInputShowsItsEmptyRowOnTheCard() {
        search->openAt(0, 0);
        search->setQuery("apply loras");
        auto *r = search->results();
        QVERIFY(r->rowCount() > 0);
        QCOMPARE(r->data(r->index(0), SearchResults::Name).toString(), QString("Apply LoRAs"));
        QStringList inputs;
        for (const QVariant &input : r->data(r->index(0), SearchResults::Inputs).toList())
            inputs << input.toMap().value("name").toString() + "=" + input.toMap().value("label").toString();
        QCOMPARE(inputs, (QStringList{"model=Model", "lora_1=Add LoRA"}));
    }

    void aLinkFromAnOutputKeepsNodesWithACompatibleInput() {
        search->openFromLink({{"node", "prompt"}, {"port", "text"}, {"output", true}}, 300, 300);
        const QStringList found = names(search->results());
        QVERIFY(found.contains("Generate Image")); // a text prompt input
        QVERIFY(found.contains("Text Concat"));
        QVERIFY(found.contains("Preview")); // takes any
        QVERIFY(!found.contains("Brightness and Contrast")); // image and numbers only
        QVERIFY(search->filterText().contains("text"));
        // Nothing typed: Preview is pinned first (#943); below it the other ends (the Save nodes) come after every node
        // that carries the work on.
        const QStringList all = names(search->results());
        QCOMPARE(all.first(), QStringLiteral("Preview"));
        QVERIFY(all.indexOf("Pause") > all.indexOf("Text Concat"));
        QVERIFY(all.indexOf("Pause") > all.indexOf("Generate Image"));
        // Typing narrows within the filter.
        search->setQuery("preview");
        QCOMPARE(names(search->results()).first(), QStringLiteral("Preview")); // the node itself first; Find by Text has a Preview output too
        search->setQuery("brightness");
        QCOMPARE(search->count(), 0);
    }

    // The filter chip (docs/canvas-look.md 12): a few words, the dragged port's mark, and an
    // × that drops the filter.
    void theLinkFilterIsAChipThatCanBeRemoved() {
        search->openFromLink({{"node", "prompt"}, {"port", "text"}, {"output", true}}, 300, 300);
        QCOMPARE(search->filterChip(), QString("Takes text"));
        QCOMPARE(search->link().value("color").toString(), QString("text"));
        QCOMPARE(search->link().value("shape").toString(), QString("circle"));
        const int filtered = search->count();
        QVERIFY(filtered < search->total());
        search->clearFilter();
        QCOMPARE(search->filterChip(), QString());
        QVERIFY(search->link().isEmpty());
        QCOMPARE(search->count(), search->total());
        QVERIFY(search->active());
        // Accepted now, the node comes unlinked.
        const int links = canvas->links()->rowCount();
        search->setQuery("brightness");
        QVERIFY(!search->accept(0).isEmpty());
        QCOMPARE(canvas->links()->rowCount(), links);
    }

    // Dragging from a Switch: its value is whatever the linked side is (#591).
    void searchFromASwitchFollowsItsSides() {
        canvas->setDocument(load(R"({"fugue": 1, "graph": {"nodes": {
            "a": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "x"}},
            "n": {"type": "fugue/number", "version": "1.0.0", "inputs": {"value": 1}},
            "sw": {"type": "fugue/switch", "version": "1.0.0", "inputs": {}}}},
            "layout": {"nodes": {"a": {"pos": [0, 0]}, "n": {"pos": [0, 150]}, "sw": {"pos": [300, 0]}}}})"));
        search->openFromLink({{"node", "sw"}, {"port", "value"}, {"output", true}}, 300, 300);
        const int open = search->count();
        QVERIFY(names(search->results()).contains("Brightness and Contrast")); // a wildcard: every node with an input
        QVERIFY(canvas->connectPorts("a", "text", "sw", "on_true"));
        search->openFromLink({{"node", "sw"}, {"port", "value"}, {"output", true}}, 300, 300);
        const QStringList found = names(search->results());
        QVERIFY(found.contains("Text Concat"));
        QVERIFY(!found.contains("Brightness and Contrast"));
        QVERIFY(search->count() < open);
        QCOMPARE(search->filterChip(), QString("Takes text"));
        // The free side: only nodes that give the linked side's type.
        search->openFromLink({{"node", "sw"}, {"port", "on_false"}, {"output", false}}, 300, 300);
        QCOMPARE(search->filterChip(), QString("Gives text"));
        QVERIFY(names(search->results()).contains("Text"));
        QVERIFY(!names(search->results()).contains("Number"));
    }

    void aLinkFromAnInputKeepsNodesWithACompatibleOutput() {
        search->openFromLink({{"node", "save"}, {"port", "image"}, {"output", false}}, 300, 300);
        const QStringList found = names(search->results());
        QVERIFY(found.contains("Load Image"));
        QVERIFY(found.contains("Blend"));
        QVERIFY(!found.contains("Number"));
        QVERIFY(!found.contains("Text"));
        QVERIFY(!found.contains("Preview")); // no outputs
    }

    // #943: from a dropped output, Preview, then what was added lately and fits, then the rest with none of them again.
    void aDroppedOutputListsPreviewThenRecentThenTheRest() {
        const auto types = [this] {
            QStringList out;
            for (int i = 0; i < search->count(); ++i)
                out << search->results()->data(search->results()->index(i), SearchResults::TypeId).toString();
            return out;
        };
        const auto heading = [this](int row) {
            return search->results()->data(search->results()->index(row), SearchResults::Heading).toString();
        };
        const QVariantMap output{{"node", "prompt"}, {"port", "text"}, {"output", true}};
        search->openFromLink(output, 0, 0);
        const QStringList plain = types();
        QCOMPARE(plain.first(), QString("fugue/preview"));
        QCOMPARE(heading(0), QString());
        QVERIFY(heading(1) != "Recently used");

        QStringList fitting = plain.mid(1, 6); // six types that take text, the last one added last
        for (const QString &type : fitting)
            search->noteAdded(type);
        search->noteAdded("fugue/number"); // takes no text
        search->noteAdded("fugue/preview"); // already pinned
        search->openFromLink(output, 0, 0);
        std::reverse(fitting.begin(), fitting.end());
        QCOMPARE(types().mid(0, 6), QStringList{"fugue/preview"} + fitting.mid(0, 5));
        for (int row = 1; row <= 5; ++row)
            QCOMPARE(heading(row), QString("Recently used"));
        QVERIFY(heading(6) != "Recently used");
        const QStringList all = types();
        QCOMPARE(all.size(), plain.size());
        QCOMPARE(QSet<QString>(all.cbegin(), all.cend()).size(), plain.size()); // none twice

        search->setQuery("concat"); // typed words rank as ever
        QCOMPARE(types().first(), QString("fugue/text-concat"));
        QVERIFY(!types().contains("fugue/preview"));
        QVERIFY(heading(0) != "Recently used");

        search->openAt(0, 0); // no link: no picks
        QVERIFY(heading(0) != "Recently used");
        // From an input: no Preview, the same recent rule.
        search->noteAdded("fugue/text");
        search->openFromLink({{"node", "prompt"}, {"port", "text"}, {"output", false}}, 0, 0);
        QCOMPARE(types().first(), QString("fugue/text"));
        QCOMPARE(heading(0), QString("Recently used"));
    }

    // Added nodes are remembered across sessions; pasted and loaded ones are not.
    void onlyAddedNodesAreRememberedAndTheListIsKept() {
        QTemporaryDir dir;
        const QString file = dir.filePath("state/recent-nodes.json");
        search->setRecentFile(file);
        canvas->addNode("fugue/number", 0, 0);
        canvas->addNode("fugue/crop", 0, 0);
        canvas->addNode("fugue/number", 0, 0);
        canvas->addNode("no/such", 0, 0);
        canvas->select({"prompt"});
        QCOMPARE(canvas->paste(canvas->copySelection()).size(), 1);
        QCOMPARE(canvas->cloneSelection().size(), 1);
        canvas->setDocument(load(small));
        RecentNodes kept;
        kept.setPath(file);
        QCOMPARE(kept.list(), (QStringList{"fugue/number", "fugue/crop"}));
    }

    void aPlaceholdersPortFindsNothing() {
        search->openFromLink({{"node", "nobody"}, {"port", "x"}, {"output", true}}, 0, 0);
        QCOMPARE(search->count(), 0);
        QVERIFY(!search->filterText().isEmpty());
    }

    void acceptingAddsTheNodeAtThePointAndSelectsIt() {
        search->openAt(120, 340);
        search->setQuery("number");
        const int before = canvas->nodes()->rowCount();
        const QString id = search->accept(0);
        QVERIFY(!id.isEmpty());
        QVERIFY(!search->active());
        QCOMPARE(canvas->nodes()->rowCount(), before + 1);
        QCOMPARE(canvas->position(id), QPointF(120, 340));
        QCOMPARE(canvas->selectedIds(), QStringList{id});
        QCOMPARE(canvas->links()->rowCount(), 0);
    }

    void acceptingFromAnOutputLinksItToTheFirstCompatibleInput() {
        search->openFromLink({{"node", "prompt"}, {"port", "text"}, {"output", true}}, 300, 300);
        search->setQuery("text concat");
        const QString id = search->accept(0);
        QVERIFY(!id.isEmpty());
        QCOMPARE(canvas->links()->rowCount(), 1);
        const QModelIndex link = canvas->links()->index(0);
        QCOMPARE(canvas->links()->data(link, LinkList::FromNode).toString(), QString("prompt"));
        QCOMPARE(canvas->links()->data(link, LinkList::ToNode).toString(), id);
        QCOMPARE(canvas->links()->data(link, LinkList::ToPort).toString(), QString("a"));
        QCOMPARE(canvas->position(id), QPointF(300, 300));
    }

    void acceptingFromAnInputLinksTheNewNodesOutputAndPlacesItToTheLeft() {
        search->openFromLink({{"node", "save"}, {"port", "image"}, {"output", false}}, 500, 300);
        search->setQuery("load image");
        const QString id = search->accept(0);
        QVERIFY(!id.isEmpty());
        QCOMPARE(canvas->links()->rowCount(), 1);
        const QModelIndex link = canvas->links()->index(0);
        QCOMPARE(canvas->links()->data(link, LinkList::FromNode).toString(), id);
        QCOMPARE(canvas->links()->data(link, LinkList::ToNode).toString(), QString("save"));
        QCOMPARE(canvas->position(id).x(), 500 - canvas->defaultWidth());
    }

    void aRowThatIsNotThereAddsNothing() {
        search->openAt(0, 0);
        const int before = canvas->nodes()->rowCount();
        QVERIFY(search->accept(9999).isEmpty());
        QCOMPARE(canvas->nodes()->rowCount(), before);
        QVERIFY(search->active());
    }
};

QTEST_MAIN(TestNodeSearch)
#include "test_node_search.moc"
