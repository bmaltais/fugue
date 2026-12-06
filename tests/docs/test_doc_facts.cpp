// The facts the user-facing docs state, held against the code and the source tree: links and anchors resolve, pictures exist,
// the README's template count, install.sh options and F1 sentence are still true. A doc that drifts fails here instead of
// misleading a reader. No window, no network.
//
// Seams: engine/templates.h (the bundled templates, as the Templates window lists them), commands/command_registry.h (the
// default key table), install.sh and the Markdown files as text.

#include <QtTest>

#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QSet>

#include "commands/command_registry.h"
#include "engine/templates.h"
#include "test_paths.h"

using namespace fugue;

namespace {

QString readText(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

QString root() { return fugueSourceDir(); }

// The user-facing docs, as paths relative to the repo root.
QStringList docFiles() {
    QStringList files{"README.md", "docs/apps.md", "docs/masking.md", "docs/canvas.md"};
    for (const QString &name : QDir(root() + "/docs/guide").entryList({"*.md"}, QDir::Files, QDir::Name))
        files << "docs/guide/" + name;
    return files;
}

// The Markdown outside fenced code blocks.
QString withoutFences(const QString &text) {
    QString out;
    bool fenced = false;
    for (const QString &line : text.split('\n')) {
        if (line.trimmed().startsWith("```")) {
            fenced = !fenced;
            continue;
        }
        if (!fenced)
            out += line + '\n';
    }
    return out;
}

// GitHub's heading anchors: lower case, markup dropped, punctuation dropped, spaces to hyphens, a repeat numbered.
QSet<QString> anchorsOf(const QString &text) {
    QSet<QString> anchors;
    QHash<QString, int> seen;
    static const QRegularExpression heading("^#{1,6}\\s+(.*?)\\s*#*\\s*$");
    for (const QString &line : withoutFences(text).split('\n')) {
        const auto match = heading.match(line);
        if (!match.hasMatch())
            continue;
        QString title = match.captured(1);
        title.replace(QRegularExpression("\\[([^\\]]*)\\]\\([^)]*\\)"), "\\1");
        title.remove(QRegularExpression("[`*_~](?=\\S)|(?<=\\S)[`*~]"));
        title.remove('`');
        QString slug;
        for (const QChar c : title.toLower()) {
            if (c.isLetterOrNumber() || c == '-' || c == '_')
                slug += c;
            else if (c == ' ')
                slug += '-';
        }
        const int n = seen[slug]++;
        anchors.insert(n == 0 ? slug : slug + "-" + QString::number(n));
    }
    return anchors;
}

struct Link {
    QString file;
    QString target;
    bool image = false;
};

QList<Link> linksOf(const QString &file) {
    QList<Link> links;
    QString text = withoutFences(readText(root() + "/" + file));
    text.remove(QRegularExpression("`[^`\n]*`")); // inline code is not a link
    static const QRegularExpression markdown("(!?)\\[[^\\]]*\\]\\(<?([^)\\s>]+)>?(?:\\s+\"[^\"]*\")?\\)");
    for (auto it = markdown.globalMatch(text); it.hasNext();) {
        const auto m = it.next();
        links.append({file, m.captured(2), !m.captured(1).isEmpty()});
    }
    static const QRegularExpression html("<img\\s[^>]*src=\"([^\"]+)\"");
    for (auto it = html.globalMatch(text); it.hasNext();)
        links.append({file, it.next().captured(1), true});
    return links;
}

bool isExternal(const QString &target) { return target.contains(QRegularExpression("^[a-zA-Z][a-zA-Z0-9+.-]*:")); }

} // namespace

class DocFacts : public QObject {
    Q_OBJECT

private slots:
    void sourceTreeIsThere() {
        QVERIFY(!readText(root() + "/README.md").isEmpty());
        QVERIFY(!readText(root() + "/install.sh").isEmpty());
        QVERIFY(docFiles().size() >= 5);
    }

    // 1. Every relative link, and every #anchor, lands somewhere.
    void relativeLinksAndAnchorsResolve() {
        QStringList broken;
        QHash<QString, QSet<QString>> anchorCache;
        const auto anchorsIn = [&](const QString &path) -> const QSet<QString> & {
            if (!anchorCache.contains(path))
                anchorCache.insert(path, anchorsOf(readText(path)));
            return anchorCache[path];
        };
        int checked = 0;
        for (const QString &file : docFiles())
            for (const Link &link : linksOf(file)) {
                if (isExternal(link.target))
                    continue;
                ++checked;
                const int hash = link.target.indexOf('#');
                const QString path = hash < 0 ? link.target : link.target.left(hash);
                const QString anchor = hash < 0 ? QString() : link.target.mid(hash + 1);
                const QString absolute = path.isEmpty() ? root() + "/" + file : QDir::cleanPath(QFileInfo(root() + "/" + file).absolutePath() + "/" + path);
                if (!QFileInfo::exists(absolute)) {
                    broken << file + ": " + link.target + " (no such file)";
                    continue;
                }
                if (!anchor.isEmpty() && absolute.endsWith(".md") && !anchorsIn(absolute).contains(anchor.toLower()))
                    broken << file + ": " + link.target + " (no such heading)";
            }
        QVERIFY2(checked > 20, "the docs have far fewer links than expected: did the link regex break?");
        QVERIFY2(broken.isEmpty(), qPrintable("Broken doc links:\n" + broken.join('\n')));
    }

    // 2. Every picture the docs show is in the tree.
    void imagesExist() {
        QStringList missing;
        int images = 0;
        for (const QString &file : docFiles())
            for (const Link &link : linksOf(file)) {
                if (!link.image || isExternal(link.target))
                    continue;
                ++images;
                const QString path = link.target.left(link.target.indexOf('#') < 0 ? link.target.size() : link.target.indexOf('#'));
                if (!QFileInfo(QFileInfo(root() + "/" + file).absolutePath() + "/" + path).isFile())
                    missing << file + ": " + link.target;
            }
        QVERIFY2(images > 0, "no pictures found in the docs: did the image regex break?");
        QVERIFY2(missing.isEmpty(), qPrintable("Missing doc images:\n" + missing.join('\n')));
    }

    // 3. "more than N come with Fugue": true, and not stale by more than 15. The count is what the Templates window lists:
    // the bundled templates, less the canvas actions that are not apps (TemplatesDialog.qml's showActions filter).
    void templateCountClaimHolds() {
        const QString readme = readText(root() + "/README.md");
        const auto claim = QRegularExpression("more than (\\d+) come with Fugue").match(readme);
        QVERIFY2(claim.hasMatch(), "the README no longer says 'more than N come with Fugue'");
        const int claimed = claim.captured(1).toInt();

        TemplateLibrary library({TemplateRoot{root() + "/templates", false, false}}, nullptr);
        int listed = 0;
        for (const Template &t : library.list())
            if (!t.canvasAction || t.app.has_value())
                ++listed;
        QVERIFY2(listed > claimed, qPrintable(QString("README says more than %1 templates, the Templates window lists %2").arg(claimed).arg(listed)));
        QVERIFY2(listed - claimed <= 15,
                 qPrintable(QString("README says more than %1 templates but there are %2: update the count").arg(claimed).arg(listed)));
    }

    // 4. Every install.sh option the README names is one install.sh parses.
    void installOptionsExist() {
        const QString readme = readText(root() + "/README.md");
        const auto paragraph = QRegularExpression("Useful options[^\n]*(?:\n[^\n]+)*").match(readme);
        QVERIFY2(paragraph.hasMatch(), "the README no longer has a 'Useful options' paragraph");
        QSet<QString> named;
        for (auto it = QRegularExpression("`(--[a-z][a-z-]*)").globalMatch(paragraph.captured(0)); it.hasNext();)
            named.insert(it.next().captured(1));
        QVERIFY2(named.size() >= 5, "found too few install options in the README: did the regex break?");

        const QString script = readText(root() + "/install.sh");
        QStringList unknown;
        for (const QString &option : named)
            if (!QRegularExpression("(^|[\\s|])" + QRegularExpression::escape(option) + "[|)]", QRegularExpression::MultilineOption).match(script).hasMatch())
                unknown << option;
        QVERIFY2(unknown.isEmpty(), qPrintable("README names install.sh options it does not parse: " + unknown.join(' ')));
    }

    // 5. F1: the README says it, and the default key table still binds it to the node help and the shortcuts overlay.
    void f1SentenceHolds() {
        const QString readme = readText(root() + "/README.md");
        QVERIFY2(readme.contains("F1"), "the README no longer mentions F1");
        CommandRegistry registry;
        registerDefaultCommands(registry);
        QVERIFY(registry.contains("node.help"));
        QVERIFY(registry.contains("app.shortcuts"));
        QVERIFY2(registry.spec("node.help")->keys.contains("F1"), "node.help no longer binds F1");
        QVERIFY2(registry.spec("app.shortcuts")->keys.contains("F1"), "app.shortcuts no longer binds F1");
        QVERIFY2(registry.spec("app.shortcuts")->keys.contains("?"), "app.shortcuts no longer binds ?");
        // F1 opens the node help only with exactly one node selected (the node-selected context); else the overlay.
        QCOMPARE(registry.spec("node.help")->context, QString("node-selected"));
    }
};

QTEST_GUILESS_MAIN(DocFacts)
#include "test_doc_facts.moc"
