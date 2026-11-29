// The guard for the owner's rule (2026-11-28): "We should only use v2 APIs." Every RunPod call goes to RunPod's v2 REST API,
// https://api.runpod.io/v2 (docs.runpod.io/api-reference-v2/openapi.json). No GraphQL, no rest.runpod.io, no v1, no other API host.
// This reads the sources (src/ and helper/src/) and fails on any RunPod host or path that is not that, so a new call cannot slip in.

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QRegularExpression>
#include <QtTest>

namespace {

struct Hit {
    QString file;
    int line;
    QString text;
};

QString sourceRoot() { return QDir::cleanPath(QFileInfo(QFINDTESTDATA("../../src/Main.qml")).absolutePath() + QStringLiteral("/..")); }

QStringList sourceFiles() {
    QStringList files;
    for (const QString &folder : {QStringLiteral("src"), QStringLiteral("helper/src")}) {
        QDirIterator it(QDir::cleanPath(sourceRoot() + QLatin1Char('/') + folder), {"*.cpp", "*.h", "*.qml", "*.js", "*.hpp", "*.cc"}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext())
            files << it.next();
    }
    return files;
}

// Every line of the sources that matches `pattern`.
QList<Hit> grep(const QRegularExpression &pattern) {
    QList<Hit> hits;
    for (const QString &path : sourceFiles()) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            continue;
        int number = 0;
        while (!file.atEnd()) {
            const QString line = QString::fromUtf8(file.readLine());
            ++number;
            if (pattern.match(line).hasMatch())
                hits.append({path.mid(sourceRoot().size()), number, line.trimmed().left(120)});
        }
    }
    return hits;
}

QString describe(const QList<Hit> &hits) {
    QStringList lines;
    for (const Hit &hit : hits)
        lines << QStringLiteral("%1:%2: %3").arg(hit.file).arg(hit.line).arg(hit.text);
    return lines.join(QLatin1Char('\n'));
}

// api.runpod.io followed by a path that is not /v2 (a quote, a space, a bracket or the end ends the host: a base the path is added to).
QList<Hit> notV2() { return grep(QRegularExpression(QStringLiteral("api\\.runpod\\.io/(?!v2(?:[/\"'\\x60\\s)\\\\]|$))"))); }
QList<Hit> v2Base() { return grep(QRegularExpression(QStringLiteral("https://api\\.runpod\\.io/v2\""))); }
QList<Hit> v2Pods() { return grep(QRegularExpression(QStringLiteral("\"/v2/pods/\""))); }

} // namespace

class TestRunPodV2Only : public QObject {
    Q_OBJECT

private slots:
    void theSourcesAreFound() { QVERIFY2(sourceFiles().size() > 100, qPrintable(sourceRoot())); }

    // The API host is api.runpod.io and only with /v2 after it (or nothing: a base the path is added to; a quote, a slash-less end).
    void everyApiHostPathIsV2() {
        const QList<Hit> bad = notV2();
        QVERIFY2(bad.isEmpty(), qPrintable("not /v2:\n" + describe(bad)));
    }

    // No other RunPod API: GraphQL, rest.runpod.io (the v1 REST host), api.runpod.ai (the serverless endpoints host), a /v1 or /graphql path.
    void noGraphqlNoRestHostNoV1() {
        for (const QString &pattern : {QStringLiteral(R"(graphql)"), QStringLiteral(R"(rest\.runpod\.io)"), QStringLiteral(R"(api\.runpod\.ai)"),
                                       QStringLiteral(R"(runpod\.(?:io|ai|net)/v1\b)"), QStringLiteral(R"(runpod\.io/v[013-9]\b)"), QStringLiteral(R"(runpod\.io/graphql)")}) {
            const QList<Hit> bad = grep(QRegularExpression(pattern, QRegularExpression::CaseInsensitiveOption));
            QVERIFY2(bad.isEmpty(), qPrintable(pattern + ":\n" + describe(bad)));
        }
    }

    // A RunPod host is api (v2), console and docs (links a person opens), or a pod's proxy; nothing else is called.
    void noOtherRunPodHost() {
        const QRegularExpression host(QStringLiteral(R"(([a-z0-9-]+(?:\.[a-z0-9-]+)*)\.runpod\.(?:io|ai|net)\b)"), QRegularExpression::CaseInsensitiveOption);
        QList<Hit> bad;
        for (const Hit &hit : grep(host)) {
            auto it = host.globalMatch(hit.text);
            while (it.hasNext()) {
                const QString name = it.next().captured(1).toLower();
                const bool pod = name.endsWith(QStringLiteral(".proxy")) || name == QStringLiteral("proxy") || name.contains(QStringLiteral("proxy"));
                if (name != QStringLiteral("api") && name != QStringLiteral("console") && name != QStringLiteral("docs") && !pod && name != QStringLiteral("www")) {
                    bad.append(hit);
                    break;
                }
            }
        }
        QVERIFY2(bad.isEmpty(), qPrintable("other host:\n" + describe(bad)));
    }

    // The manager and the helper build their paths on /v2: the real base and the helper's idle stop call.
    void theCallsThemselvesAreV2() {
        const QList<Hit> base = v2Base();
        QVERIFY2(!base.isEmpty(), "engine/runpod.cpp names the v2 base");
        const QList<Hit> idle = v2Pods();
        QVERIFY2(!idle.isEmpty(), "the helper's idle stop calls /v2/pods/<id>/action");
    }
};

QTEST_MAIN(TestRunPodV2Only)
#include "test_runpod_v2_only.moc"
