// Node help pages (spec 12.14, #946, engine/node_help.h): the generated page, the built-ins' help.md files, and a pack's help as
// untrusted text.

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/node_help.h"
#include "engine/registry.h"
#include "nodes/builtin.h"

using namespace fugue;

namespace {

void write(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(bytes);
}

NodeType packType(const QString &dir) {
    NodeType type;
    type.id = QStringLiteral("io.github.mallory.pack/evil");
    type.version = Version{1, 2, 3};
    type.packVersion = QStringLiteral("2.0.0");
    type.dir = dir;
    return type;
}

} // namespace

class TestNodeHelp : public QObject {
    Q_OBJECT

    Registry registry;

private slots:
    void initTestCase() { nodes::addBuiltinNodeTypes(registry); }

    void thePageIsMadeFromWhatTheNodeDeclares() {
        const NodeType *sampler = registry.nodeType("fugue/sampler");
        QVERIFY(sampler);
        const QString page = nodeHelpPage(*sampler);
        QVERIFY(page.startsWith("# Sampler\n"));
        QVERIFY(page.contains("`fugue/sampler` · version " + sampler->version.toString() + " · pack `fugue`"));
        QVERIFY(page.contains("- **Steps** `steps`: `number`, default `20`, 1 to 200\n"));
        QVERIFY(page.contains("- **Model** `model`: `fugue/model`, required\n"));
        QVERIFY(page.contains("- **Latent** `latent`: `fugue/latent`\n"));
        QVERIFY(page.indexOf("## Inputs") < page.indexOf("## Outputs"));
        QVERIFY(page.indexOf("## Outputs") < page.indexOf("## Guide"));
        // Repeating rows are said once.
        QVERIFY(nodeHelpPage(*registry.nodeType("fugue/apply-loras")).contains("`lora_1`"));
    }

    // Every help.md of the source tree is compiled in, and every built-in page fits what the window draws.
    void everyBuiltInGuideLoadsAndEveryPageFits() {
        const QDir source(QFileInfo(QFINDTESTDATA("../../src/nodes/manifests/pack.json")).absolutePath());
        int guides = 0;
        for (const QString &name : source.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            const NodeType *type = registry.nodeType("fugue/" + name);
            QVERIFY2(type, qPrintable(name));
            const QString page = nodeHelpPage(*type);
            QVERIFY2(page.size() < 20000, qPrintable(name));
            if (!source.exists(name + "/help.md"))
                continue;
            ++guides;
            QFile file(source.filePath(name + "/help.md"));
            QVERIFY(file.open(QIODevice::ReadOnly));
            QCOMPARE(nodeHelpGuide(*type), QString::fromUtf8(file.readAll()).trimmed());
        }
        QVERIFY(guides >= 15);
    }

    void aPacksStringsAreWordsAndItsGuideIsCleanedAndBounded() {
        QTemporaryDir dir;
        NodeType type = packType(dir.path());
        type.name = QStringLiteral("[click](http://evil.example) <img src=x>");
        type.description = QStringLiteral("# not a heading\n![x](http://evil.example/p.png)");
        InputSpec input;
        input.name = QStringLiteral("a");
        input.description = QStringLiteral("[here](file:///etc/passwd)");
        input.defaultValue = QStringLiteral("a`b <script>");
        type.inputs << input;
        const QString page = nodeHelpPage(type);
        QVERIFY2(page.startsWith("# \\[click\\](http\\://evil.example) \\<img src=x\\>\n"), qPrintable(page));
        QVERIFY(page.contains("\n\\# not a heading !\\[x\\]("));
        QVERIFY(page.contains("\\[here\\](file\\:///etc/passwd)"));
        QVERIFY(page.contains("default a\\`b \\<script\\>"));
        QVERIFY(page.contains("pack `io.github.mallory.pack 2.0.0`"));
        QVERIFY(nodeHelpGuide(type).isEmpty());

        write(dir.path() + "/help.md", QStringLiteral("safe \u202Eevil\u200B text\n").toUtf8());
        QCOMPARE(nodeHelpGuide(type), QStringLiteral("safe evil text"));
        write(dir.path() + "/help.md", "a" + QByteArray("é").repeated(int(kMaxNodeHelpBytes)));
        QVERIFY(!nodeHelpGuide(type).contains(QChar::ReplacementCharacter));
        write(dir.path() + "/help.md", QByteArray(int(kMaxNodeHelpBytes) * 2, 'a'));
        QVERIFY(nodeHelpGuide(type).size() < kMaxNodeHelpBytes + 8);
        QVERIFY(nodeHelpGuide(type).endsWith(QStringLiteral("…")));
    }

    // A pack cannot hand another file's text to the window or to an agent.
    void aGuideThatIsALinkIsNone() {
        QTemporaryDir dir;
        write(dir.path() + "/secret", "key");
        QVERIFY(QFile::link(dir.path() + "/secret", dir.path() + "/help.md"));
        QVERIFY(nodeHelpGuide(packType(dir.path())).isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestNodeHelp)
#include "test_node_help.moc"
