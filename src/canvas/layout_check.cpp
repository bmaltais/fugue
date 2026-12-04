#include "canvas/layout_check.h"

#include "canvas/canvas_model.h"
#include "canvas/layout_font.h"
#include "engine/document.h"
#include "engine/pack_loader.h"
#include "engine/registry.h"
#include "nodes/builtin.h"

#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>

#include <algorithm>

#include <cstdio>
#include <cstring>

namespace fugue {

bool wantsLayoutCheck(int argc, char **argv) {
    return argc > 2 && std::strcmp(argv[1], "layout") == 0 && std::strcmp(argv[2], "check") == 0;
}

namespace {

QString title(const CanvasModel &canvas, const QString &node) {
    const QString shown = canvas.nodeTitle(node);
    return shown.isEmpty() || shown == node ? node : QStringLiteral("%1 (%2)").arg(shown, node);
}

QJsonArray rectJson(const QRectF &rect) {
    return {qRound64(rect.x()), qRound64(rect.y()), qCeil(rect.width()), qCeil(rect.height())};
}

QString line(const CanvasModel &canvas, const CanvasModel::LayoutProblem &problem) {
    const QRectF need = problem.need;
    if (problem.code == QLatin1String("frame_too_small"))
        return QStringLiteral("frame %1 (%2) does not hold %3 with its largest picture: it needs [%4, %5, %6, %7]")
            .arg(problem.frame, problem.frameTitle, title(canvas, problem.node)).arg(qRound64(need.x())).arg(qRound64(need.y()))
            .arg(qCeil(need.width())).arg(qCeil(need.height()));
    return QStringLiteral("%1 and %2 overlap with their largest pictures, by %3 x %4")
        .arg(title(canvas, problem.node), title(canvas, problem.other)).arg(qCeil(need.width())).arg(qCeil(need.height()));
}

} // namespace

int runLayoutCheck(int argc, char **argv) {
    // The card's size follows the font: a GUI application, but never a display (a command line has none). Offscreen whatever the
    // session says (a Wayland session sets QT_QPA_PLATFORM), so every machine measures alike.
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    bool json = false;
    QStringList files;
    for (int i = 3; i < argc; ++i) {
        if (std::strcmp(argv[i], "--json") == 0)
            json = true;
        else
            files << QString::fromLocal8Bit(argv[i]);
    }
    if (files.isEmpty()) {
        std::fprintf(stderr, "usage: fugue layout check [--json] <workflow.fugue>...\n");
        return 2;
    }
    const LayoutFont font; // not the system's: the same answer on every machine
    if (const QString why = LayoutFont::error(); !why.isEmpty()) {
        std::fprintf(stderr, "%s\n", qPrintable(why));
        if (json)
            std::printf("%s\n", QJsonDocument(QJsonObject{{"ok", false}, {"errors", QJsonArray{QJsonObject{{"code", "internal"}, {"message", why}}}}})
                                    .toJson(QJsonDocument::Compact).constData());
        return 2;
    }
    Registry registry;
    nodes::addBuiltinNodeTypes(registry);
    loadInstalledPacks(registry);
    QJsonArray reports;
    int count = 0, status = 0;
    for (const QString &file : files) {
        const Result<Document> loaded = Document::loadFile(file);
        if (!loaded) {
            std::fprintf(stderr, "%s: %s\n", qPrintable(file), qPrintable(loaded.error().message));
            status = 2;
            continue;
        }
        // Both faces (Look::nodeStyle: Compact is the default, Flat is a setting and a preset): a Frame holds its nodes in each, the
        // rectangle that would the union of what each needs.
        CanvasModel canvas(&registry);
        QList<CanvasModel::LayoutProblem> found;
        for (const char *face : {"compact", "flat"}) {
            canvas.setNodeStyle(QString::fromLatin1(face));
            canvas.setDocument(loaded.value());
            for (CanvasModel::LayoutProblem problem : canvas.layoutProblems()) {
                const auto same = std::find_if(found.begin(), found.end(), [&](const CanvasModel::LayoutProblem &p) {
                    return p.code == problem.code && p.frame == problem.frame && p.node == problem.node && p.other == problem.other;
                });
                if (same != found.end())
                    same->need = same->need.united(problem.need);
                else
                    found.append(problem);
            }
        }
        QJsonArray problems;
        for (const CanvasModel::LayoutProblem &problem : std::as_const(found)) {
            ++count;
            const QString text = line(canvas, problem);
            QJsonObject entry{{"code", problem.code}, {"message", text}, {"node", problem.node}, {"need", rectJson(problem.need)}};
            if (!problem.frame.isEmpty())
                entry.insert("frame", problem.frame);
            if (!problem.other.isEmpty())
                entry.insert("other", problem.other);
            problems.append(entry);
            if (!json)
                std::printf("%s: %s: %s\n", qPrintable(file), qPrintable(problem.code), qPrintable(text));
        }
        reports.append(QJsonObject{{"file", file}, {"problems", problems}});
    }
    if (json)
        std::printf("%s\n", QJsonDocument(QJsonObject{{"ok", count == 0 && status == 0}, {"files", reports}}).toJson(QJsonDocument::Compact).constData());
    else if (count == 0 && status == 0)
        std::printf("%lld layouts hold their nodes' largest pictures.\n", qint64(files.size()));
    return status ? status : count ? 1 : 0;
}

} // namespace fugue
