// The guard for the owner's rule (2026-11-28): "We should only use v2 APIs." Every RunPod call goes to RunPod's v2 REST API,
// https://api.runpod.io/v2 (docs.runpod.io/api-reference-v2/openapi.json). No GraphQL, no rest.runpod.io, no v1, no other API host.
// It reads src/, helper/src/ and packaging/ (sources, json, shell, templates) line by line and fails on any RunPod host that is not the v2 API,
// a link a person opens (console, docs) or a pod's proxy; on a GraphQL endpoint or query; and, in a file that talks to RunPod, on a path
// literal that is not /v2 (a bare base such as "https://api.runpod.io" gets its path added in code, so the paths are checked too).
// plantedViolationsAreCaught proves each kind is caught and that a comment merely saying "no GraphQL" is not.

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QRegularExpression>
#include <QtTest>

namespace {

struct Hit {
    QString file;
    int line;
    QString why;
    QString text;
};

QString sourceRoot() { return QDir::cleanPath(QFileInfo(QFINDTESTDATA("../../src/Main.qml")).absolutePath() + QStringLiteral("/..")); }

const QRegularExpression::PatternOption kI = QRegularExpression::CaseInsensitiveOption;

// Why a line is not allowed, one reason each; empty when it is fine. `runpodFile`: the file talks to RunPod (named for it, or mentions its API host).
QStringList lineViolations(const QString &line, bool runpodFile) {
    QStringList why;
    static const QRegularExpression host(QStringLiteral("((?:[a-z0-9-]+\\.)*)runpod\\.(io|ai|net)\\b(.{0,12})"), kI);
    auto hosts = host.globalMatch(line);
    while (hosts.hasNext()) {
        const QRegularExpressionMatch m = hosts.next();
        const QString name = (m.captured(1) + QStringLiteral("runpod.") + m.captured(2)).toLower();
        const QString after = m.captured(3);
        if (name == QStringLiteral("api.runpod.io")) {
            static const QRegularExpression ok(QStringLiteral("^(?:/v2(?:[^a-z0-9_.-]|$)|[^/a-z0-9_.-]|$)"), kI);
            if (!ok.match(after).hasMatch())
                why << QStringLiteral("api.runpod.io is v2 only (%1)").arg(after);
        } else if (name == QStringLiteral("runpod.io")) {
            if (!after.isEmpty() && after.startsWith(QLatin1Char('/')) && !after.startsWith(QStringLiteral("/console")))
                why << QStringLiteral("runpod.io path other than /console (%1)").arg(after);
        } else if (name != QStringLiteral("console.runpod.io") && name != QStringLiteral("docs.runpod.io") && name != QStringLiteral("proxy.runpod.net")
                   && !name.endsWith(QStringLiteral(".proxy.runpod.net"))) {
            why << QStringLiteral("RunPod host %1 is not the v2 API, console, docs or a pod proxy").arg(name);
        }
    }
    static const QRegularExpression graphql(QStringLiteral("/graphql\\b|graphql\\s*\\(|graphql\\?|\\b(?:query|mutation)\\s*\\{"), kI);
    if (graphql.match(line).hasMatch())
        why << QStringLiteral("a GraphQL endpoint or query");
    static const QRegularExpression path(QStringLiteral("[\"'\\x60]/(?:v(?!2\\b)\\d+|graphql|rest)\\b"), kI);
    if (runpodFile && path.match(line).hasMatch())
        why << QStringLiteral("a path literal that is not /v2");
    return why;
}

QList<Hit> scan() {
    QList<Hit> hits;
    const QStringList filters{"*.cpp", "*.h", "*.hpp", "*.cc", "*.qml", "*.js", "*.json", "*.sh", "*.in", "*.yml", "*.yaml", "*.cmake", "*.txt", "*.service",
                              "*.desktop", "PKGBUILD", "Dockerfile*", "*.md"};
    for (const QString &folder : {QStringLiteral("src"), QStringLiteral("helper/src"), QStringLiteral("packaging")}) {
        QDirIterator it(QDir::cleanPath(sourceRoot() + QLatin1Char('/') + folder), filters, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString path = it.next();
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly))
                continue;
            const QString text = QString::fromUtf8(file.readAll());
            const QString relative = path.mid(sourceRoot().size() + 1);
            const bool runpodFile = relative.contains(QStringLiteral("runpod"), Qt::CaseInsensitive) || text.contains(QStringLiteral("runpod.io"), Qt::CaseInsensitive);
            const QStringList lines = text.split(QLatin1Char('\n'));
            for (int i = 0; i < lines.size(); ++i)
                for (const QString &why : lineViolations(lines.at(i), runpodFile))
                    hits.append({relative, i + 1, why, lines.at(i).trimmed().left(160)});
        }
    }
    return hits;
}

bool caught(const QString &line, bool runpodFile = true) { return !lineViolations(line, runpodFile).isEmpty(); }

} // namespace

class TestRunPodV2Only : public QObject {
    Q_OBJECT

private slots:
    void theSourcesAreScanned() {
        QDirIterator it(sourceRoot() + QStringLiteral("/src"), {"*.cpp"}, QDir::Files, QDirIterator::Subdirectories);
        QVERIFY2(it.hasNext(), qPrintable(sourceRoot()));
        QVERIFY(QFileInfo(sourceRoot() + QStringLiteral("/helper/src/runpod_idle.h")).exists());
    }

    void theSourcesCallOnlyTheV2Api() {
        QStringList lines;
        for (const Hit &hit : scan())
            lines << QStringLiteral("%1:%2: %3: %4").arg(hit.file).arg(hit.line).arg(hit.why, hit.text);
        QVERIFY2(lines.isEmpty(), qPrintable(lines.join(QLatin1Char('\n'))));
    }

    // Each kind of violation, planted in a line of code, is caught; the words of a comment and the allowed hosts are not.
    void plantedViolationsAreCaught() {
        QVERIFY(caught(QStringLiteral("const auto url = \"https://api.runpod.io/v1/pods\";")));
        QVERIFY(caught(QStringLiteral("const auto url = \"https://api.runpod.io/graphql?api_key=\" + key;")));
        QVERIFY(caught(QStringLiteral("QUrl(\"https://api.runpod.io/rest/pods\")")));
        QVERIFY(caught(QStringLiteral("QUrl(\"https://rest.runpod.io/v1/pods\")")));
        QVERIFY(caught(QStringLiteral("host = \"api.runpod.ai\"")));
        QVERIFY(caught(QStringLiteral("QUrl(\"https://evil.runpod.io/x\")")));
        QVERIFY(caught(QStringLiteral("https://x-8765.notproxy.runpod.net/")));
        QVERIFY(caught(QStringLiteral("https://x.runpod.net/")));
        QVERIFY(caught(QStringLiteral("https://runpod.io/api/v1")));
        // A bare base with the version added in code.
        QVERIFY(caught(QStringLiteral("const std::string base = \"https://api.runpod.io\"; target = \"/v1/pods\";")));
        QVERIFY(caught(QStringLiteral("target = \"/v1/pods/\" + id;")));
        QVERIFY(caught(QStringLiteral("target = \"/graphql\";")));
        QVERIFY(!caught(QStringLiteral("target = \"/v1/models\";"), false)); // another provider's file
        // A GraphQL body.
        QVERIFY(caught(QStringLiteral("body = R\"({\"query\": \"query { myself { id } }\"})\";")));
        QVERIFY(caught(QStringLiteral("runpodGraphql(\"x\")")));
        // A violation far past 120 characters is still seen.
        QVERIFY(caught(QString(200, QLatin1Char(' ')) + QStringLiteral("\"https://api.runpod.io/v1/pods\"")));
        // What is fine.
        QVERIFY(!caught(QStringLiteral("// no GraphQL and no v1: v2 only (https://api.runpod.io/v2)")));
        QVERIFY(!caught(QStringLiteral("// RunPod has a GraphQL API too; Fugue does not use it")));
        QVERIFY(!caught(QStringLiteral("static const QString kApiDefault = \"https://api.runpod.io/v2\";")));
        QVERIFY(!caught(QStringLiteral("std::string apiBase = \"https://api.runpod.io\";")));
        QVERIFY(!caught(QStringLiteral("options.target = \"/v2/pods/\" + id + \"/action\";")));
        QVERIFY(!caught(QStringLiteral("https://<podId>-8765.proxy.runpod.net")));
        QVERIFY(!caught(QStringLiteral("https://console.runpod.io/user/settings, runpod.io/console/pods, docs.runpod.io/pods/troubleshooting")));
        QVERIFY(!caught(QStringLiteral("target = \"/fugue/v1/describe\";")));
    }
};

QTEST_MAIN(TestRunPodV2Only)
#include "test_runpod_v2_only.moc"
