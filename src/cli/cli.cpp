#include "fugue_version.h"
#include "cli/cli.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <cstdio>

#include "cli/args.h"
#include "cli/commands.h"
#include "cli/run_text.h"
#include "engine/helper_provider.h"
#include "engine/sandbox.h"
#include "engine/queue.h"
#include "engine/json.h"
#include "engine/remote_request.h"
#include "engine/run_folder.h"

namespace fugue::cli {

namespace {

void writeOut(const QByteArray &bytes) {
    std::fwrite(bytes.constData(), 1, size_t(bytes.size()), stdout);
    std::fflush(stdout);
}

void writeLine(const QByteArray &line) { writeOut(line + '\n'); }

// What reaches the terminal never drives it: a program's words (an error, a progress line, a setup's output) lose their
// control characters here too.
void logLine(const QString &text) {
    const QByteArray bytes = sandbox::printable(text, true).toUtf8() + '\n';
    std::fwrite(bytes.constData(), 1, size_t(bytes.size()), stderr);
    std::fflush(stderr);
}

// A model's words as they come (cli/run_text.h), with nothing in them that could drive a terminal.
void writeWords(const QString &text) {
    const QByteArray bytes = sandbox::printable(text, true).toUtf8();
    std::fwrite(bytes.constData(), 1, size_t(bytes.size()), stderr);
    std::fflush(stderr);
}

// One error as a person reads it (stderr, or stdout text without --json).
QString humanError(const Error &error) {
    QString text = QStringLiteral("%1[%2]: %3")
                       .arg(error.severity == Error::Severity::Warning ? "warning" : "error", error.code, error.message);
    // The same information as the JSON form (13.2): where, and what would be valid.
    QStringList where;
    if (!error.node.isEmpty())
        where << QStringLiteral("node %1").arg(error.node);
    if (!error.input.isEmpty())
        where << QStringLiteral("input %1").arg(error.input);
    if (!error.output.isEmpty())
        where << QStringLiteral("output %1").arg(error.output);
    if (!where.isEmpty())
        text += QStringLiteral(" (%1)").arg(where.join(", "));
    text = sandbox::printable(text, true);
    if (!error.valid.isEmpty()) {
        QStringList valid;
        for (const QJsonValue &option : error.valid)
            valid << option.toVariant().toString();
        text += QStringLiteral("\n  valid: %1").arg(valid.join(", "));
    }
    if (!error.hint.isEmpty())
        text += QStringLiteral("\n  hint: %1").arg(error.hint);
    return text;
}

const char *helpText =
    "usage: fugue <command> [--json]\n"
    "  run <file> [--wait] [--first] [--to <node>] [--provider <name>] [--on <name|local|auto>] [--fetch-missing] [--upload-missing] [--use-host-files] [--continue-pauses] [--allow-remote <provider>] [--over-budget <provider>] [--set <node>.<input>=<value>]\n"
    "  validate <file> | compile <file>\n"
    "  workflow new <file> [--template <id>] | workflow describe|export|run|validate|compile <file> | workflow prepare <file> [--on <name>]\n"
    "  runs list | runs status|events|result|cancel <run-id>\n"
    "  node list [--type <port type>] | node describe <type id>[@<major>]...\n"
    "  pack list (origin: own or inherited from Default, read-only there) | pack add <folder|git-url> [--ref <tag|commit>] | pack update [id] [--ref ...] | pack remove|trust <id>\n"
    "  model list [--type <resource type>] [--family <name>] [--host <name>] [--hash] [--refresh] | model find-folders [--only <place,...>] | model check-catalog <models folder> [--templates <folder>]\n"
    "  template list (origin: own, online, bundled or inherited from Default) | template update (fetch new templates now) | template prepare <id> [--on <name>]\n"
    "  settings list\n"
    "  project list | project show [name|path] | project new <name> [--in <dir>] [--inherits a,b] | project add <dir>\n"
    "  project remove <name|path> | project inherits <name|path> <items|none>\n"
    "  canvas new [--name <text>] [--size <w>x<h>] [--background transparent|white|black|#rrggbb] | canvas import <file.ora|psd|png|jpg|webp|fuguepack> [--name <text>] | canvas export <id[@rev]> <file.ora|psd|png|jpg|webp>\n"
    "      [--format png|jpg|webp|ora|psd] [--quality 1-100] [--lossless] [--scale 50%|0.5 | --size <w>x<h> | --width <px> | --height <px>] [--background transparent|white|black|#rrggbb] [--estimate]\n"
    "  canvas export <id[@rev]> <folder> --layers [--format png|webp] [--quality 1-100] [--lossless] [--only-visible] [--no-masks] [--prefix <text>]   (one picture per layer)\n"
    "  canvas export <id[@rev]> <file.fuguepack> [--history]   (a package to share: the head's layers, or with every revision)\n"
    "  canvas actions | canvas act --list   (the task bar's actions and what each needs)\n"
    "  canvas act <id[@rev]> <action> [--prompt <text>] [--seed <n>] [--count 1-4] [--layer <name|position>] [--rect x,y,w,h | --selection <mask.png>] [--selection-out <mask.png>]\n"
    "      [--point x,y]... [--box x1,y1,x2,y2] [--expand left|right|top|bottom --percent 25|50 | --pixels <n> | --ratio original|1:1|5:4|4:3|3:2|16:9 [--orientation landscape|portrait] | --margins <l,t,r,b>] [--set <input>=<value> | <node>.<input>=<value>]... [--use-on-disk | --no-use-on-disk] [--wait]   (run a canvas action as the bar's Generate does)\n"
    "      [--on <name|local|auto>] [--provider <name>] [--fetch-missing] [--upload-missing] [--use-host-files] [--allow-remote <provider>]... [--over-budget <provider>]...   (where it runs, and the yes to what that asks)\n"
    "  canvas places <action> [--set <input>=<value> | <node>.<input>=<value>]...   (where that action can run, with the values the run binds: this computer, each paired or SSH host and RunPod instance, a cloud service that can run all of it; whether each answers, has the models, what it would cost)\n"
    "  canvas log <id[@rev]> [--limit <n>] | canvas show <id[@rev]>   (the canvas revision store, spec 14.5)\n"
    "  canvas list | canvas candidates <id> [--all] | canvas accept|drop <id[@rev]> | canvas diff <id@rev> [<id@rev>]\n"
    "  canvas layer list <id[@rev]> | canvas layer set <id> <layer>... [--visible true|false] [--opacity 0-1] [--blend <mode>]\n"
    "      [--lock true|false] [--mask on|off|delete] | canvas layer rename <id> <layer> <name> | canvas layer rm|dup <id> <layer>...\n"
    "      | canvas layer move <id> <layer>... --to <position> | canvas undo|redo <id> | canvas rm <id>   (a layer is its position, 0 the bottom, or its name)\n"
    "  canvas resize <id> --to <x>,<y>,<w>,<h> [--fill edge-blur|edge|gray|transparent] [--blur <px>]   (grow, shift or cut the canvas; the rectangle is in the old canvas's pixels)\n"
    "  skill install|uninstall [--target agents|claude|all] [--dry-run] [--force]\n"
    "  app list | app info <id|file> | app run <id|file> [--input <key>=<value>|<key>=@<file>]... [--out <dir>] [--continue-pauses] [--allow-remote <provider>] [--over-budget <provider>]   (an app: a workflow with an app block; prints the files it made)\n"
    "  app export <id|file> <file.fugueapp>   (the app as a bundle: its packs and sample files in it, models as references)\n"
    "  cache status | cache clear [--kind results|thumbnails|runs|all] [--workflow <file>] [--node <id>]\n"
    "      [--older-than <age, 30d>] [--dry-run]\n"
    "  cache clear --kind canvas [--older-than <age, default 1d, at least 1h>] [--dry-run]   (the pictures no canvas names, left by deleted canvases; only when named, never in all;\n"
    "      it stops and removes nothing if any canvas cannot be read; a file younger than the age stays; --dry-run lists what would go)\n"
    "  cache frozen | cache release <key> [--force] [--dry-run]   (the frozen results and who holds them; free one nothing holds)\n"
    "  workflow freeze <file> <node> | workflow unfreeze <file> <node>   (keep the result the node shows, spec 10.4)\n"
    "  pair <ssh-host> [--port <n>] [--models <dir>[:<dir>...]] [--from-release | --from-main | --build [--dirty]] [--listen <address>] [--key-file <path>] [--name <name>]   (set up a paired host's helper over ssh; asks once)\n"
    "  pair <ssh-host> --remove [--forget-key] [--name <name>]   (stop and remove it, and the provider here)\n"
    "  pair --ssh <destination> [--name <name>] [--jump <hosts>] [--models <dir>[:<dir>...]] [--cache <dir>] [--from-release | --from-main | --build [--dirty]] [--upgrade]   (an SSH host: Fugue starts the helper for each session; asks once)\n"
    "  pair --ssh <destination> --remove [--uninstall] [--name <name>]   (remove the SSH host here; --uninstall also the helper on it)\n"
    "  runpod status|gpus|datacenters|start|stop [--provider <name>] | runpod terminate --pod <id> [--provider <name>]   (a GPU rented on RunPod; start asks first, with the price)\n"
    "  provider list   (the provider instances; a paid one with its monthly budget and this month's spend)\n"
    "  command (later releases)\n"
    "With no command, fugue opens the window.\n"
    "  --home <dir> (anywhere), or FUGUE_HOME: keep everything fugue writes in one folder (spec 1.4.1)\n"
    "  --project <name|path> (anywhere), or FUGUE_PROJECT: work in a project (spec 1.4.2); not with --home\n";

// The usage lines of one command word: each line of helpText whose alternatives (split at " | ") begin
// with it, and the indented lines that continue it. Everything when the word is on no line.
QByteArray usageFor(const QString &topic) {
    const QStringList lines = QString::fromUtf8(helpText).split('\n');
    QStringList shown;
    bool inBlock = false;
    for (int i = 1; i < lines.size(); ++i) { // line 0 is the general usage
        const QString &line = lines.at(i);
        if (line.startsWith("      ")) { // a continuation of the line before it
            if (inBlock)
                shown << line;
            continue;
        }
        inBlock = false;
        if (!line.startsWith("  ") || line.size() < 3 || line.at(2) == ' ')
            continue;
        for (const QString &part : line.trimmed().split(QStringLiteral(" | "))) {
            if (part == topic || part.startsWith(topic + ' ')) {
                inBlock = true;
                break;
            }
        }
        if (inBlock)
            shown << line;
    }
    if (shown.isEmpty())
        return QByteArray(helpText);
    return (QStringLiteral("usage: fugue %1 ... [--json]\n").arg(topic) + shown.join('\n') + QStringLiteral("\n  (fugue --help lists every command)\n")).toUtf8();
}

} // namespace

int run(int argc, char **argv, const Hooks &hooks) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName("fugue");
    // The helper a call starts stays after it for its idle timeout, and the next call uses it, models loaded (spec 8.10). The window's
    // helper is its own: only a command-line process says so.
    struct ShareHelper {
        ShareHelper() { HelperProvider::setSharedWithNextCommand(true); }
        ~ShareHelper() { HelperProvider::setSharedWithNextCommand(false); }
    } shareHelper;
    remote::installClearTextRuleForApplication(); // an http:// request never goes through a proxy (spec 8.7)
    QCoreApplication::setApplicationVersion(QStringLiteral(FUGUE_VERSION));

    const QStringList args = app.arguments().mid(1);
    if (args.value(0) == "--help" || args.value(0) == "-h") {
        writeOut(helpText);
        return 0;
    }
    if (args.value(0) == "--version") {
        writeLine(QCoreApplication::applicationVersion().toUtf8());
        return 0;
    }

    const bool json = args.contains("--json");
    auto fail = [json](const Errors &errors) {
        if (json) {
            writeLine(compactJson(errorEnvelope(errors)));
        } else {
            for (const Error &error : errors)
                logLine(humanError(error));
        }
        return 1;
    };

    const Result<Command> command = parseArguments(args);
    if (!command)
        return fail(command.errors());

    if (command->help) {
        writeOut(usageFor(command->topic));
        return 0;
    }

    Context context;
    context.runsRoot = RunFolder::defaultRoot();
    context.queueDir = Queue::defaultDir();
    context.lockPath = Queue::defaultLockPath();
    context.json = json;
    if (hooks.addNodeTypes)
        hooks.addNodeTypes(context.registry);
    if (hooks.addKernels)
        hooks.addKernels(context.kernels);
    context.line = writeLine;
    context.log = logLine;
    context.words = writeWords;

    const Reply reply = execute(*command, context);
    if (reply.streamed)
        return reply.exitCode;
    if (reply.failed())
        return fail(reply.errors);
    // Warnings that did not fail the command are diagnostics.
    for (const Error &warning : reply.errors)
        logLine(humanError(warning));
    if (json) {
        // 13.2's envelope plus an additive `warnings`, only when there are some.
        QJsonObject envelope = okEnvelope(reply.data);
        if (!reply.errors.isEmpty())
            envelope.insert("warnings", toJson(reply.errors));
        writeLine(terminalSafe(compactJson(envelope)));
    } else if (!reply.text.isEmpty()) {
        writeLine(reply.text.toUtf8());
    }
    return 0;
}

} // namespace fugue::cli
