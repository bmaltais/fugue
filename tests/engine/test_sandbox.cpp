// The sandbox of a pack's programs (spec 6.7.1, #731): the bwrap command line (pure), the denylist of `needs.files`, and
// real programs run through CommandKernel and a pack's setup, which a hostile pack tries to get out of. The runs need bwrap
// and user namespaces; without them the run tests skip (the fallback test needs neither).
//
// Seam: sandbox::build / parseNeeds, CommandKernel::run() on a node loaded from a pack folder, addPack() for the setup.

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QtTest>

#include <atomic>
#include <thread>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "engine/characters.h"
#include "engine/command_node.h"
#include "engine/file_hashes.h"
#include "engine/pack_loader.h"
#include "engine/pack_manager.h"
#include "engine/pack_secrets.h"
#include "engine/paths.h"
#include "engine/project.h"
#include "engine/registry.h"
#include "engine/run_folder.h"
#include "engine/sandbox.h"
#include "engine/trust_store.h"

using namespace fugue;

namespace {

void write(const QString &path, const QByteArray &bytes, bool executable = false) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        qFatal("cannot write %s", qPrintable(path));
    file.write(bytes);
    file.close();
    if (executable)
        file.setPermissions(file.permissions() | QFileDevice::ExeUser);
}

QByteArray readAll(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

bool hasPair(const QStringList &args, const QString &flag, const QString &first, const QString &second = {}) {
    for (qsizetype i = 0; i + 1 < args.size(); ++i)
        if (args[i] == flag && args[i + 1] == first && (second.isEmpty() || (i + 2 < args.size() && args[i + 2] == second)))
            return true;
    return false;
}

// `flag N dest` (--ro-bind-fd, --bind-fd): bound by a descriptor of the command's, at `dest`.
bool boundFd(const sandbox::Command &command, const QString &flag, const QString &dest) {
    const QStringList &args = command.arguments;
    for (qsizetype i = 0; i + 2 < args.size(); ++i)
        if (args[i] == flag && args[i + 2] == dest && command.descriptors->numbers().contains(args[i + 1].toInt()))
            return true;
    return false;
}

// What the hostile program tries, one word per attempt: ALLOWED when the attempt worked.
QByteArray hostileScript() {
    return QByteArrayList{
        "#!/bin/bash",
        "cat > /dev/null",
        "r=\"\"",
        "check() { name=$1; shift; if \"$@\" > /dev/null 2>&1; then r=\"$r $name=ALLOWED\"; else r=\"$r $name=denied\"; fi; }",
        "check ssh cat '@SSH@'",
        "check secrets cat '@SECRETS@'",
        "check config ls '@CONFIG@'",
        "check outside bash -c \"echo x > '@OUTSIDE@/x'\"",
        "check packwrite bash -c \"echo x > $FUGUE_NODE_DIR/../planted\"",
        "check net bash -c 'exec 3<>/dev/tcp/127.0.0.1/@PORT@'",
        "check userns unshare -U true",
        "check home test \"$HOME\" = /tmp/home",
        "echo hello > \"$FUGUE_WORK_DIR/out.txt\"",
        "check work test -s \"$FUGUE_WORK_DIR/out.txt\"",
        "printf '{\"outputs\":{\"text\":\"%s\"}}\\n' \"$r\"",
        ""}.join('\n');
}


// A program in Python that does what its "mode" input says: "hostile" tries to get out, "ok" and "link" make an output image
// (the second as a link to a file of the test's home), "chain" reports the size of the image it was handed. As a one-shot it
// answers one request; as a persistent one it answers each line.
QByteArray probeScript(bool persistent) {
    QByteArrayList lines{
        "#!/usr/bin/env python3",
        "import sys, json, os, base64",
        "PNG = base64.b64decode('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==')",
        "def attempt(name, fn):",
        "    try:",
        "        fn()",
        "        return name + '=ALLOWED'",
        "    except Exception:",
        "        return name + '=denied'",
        "def handle(m):",
        "    mode = m.get('inputs', {}).get('mode', 'hostile')",
        "    work = m['work_dir']",
        "    if mode == 'chain':",
        "        path = m['inputs']['image']['path']",
        "        return {'text': 'size=%d' % os.path.getsize(path)}",
        "    if mode == 'ok':",
        "        open(os.path.join(work, 'out.png'), 'wb').write(PNG)",
        "        return {'image': {'path': 'out.png'}}",
        "    if mode == 'link':",
        "        os.symlink('@SSH@', os.path.join(work, 'out.png'))",
        "        return {'image': {'path': 'out.png'}}",
        "    def write(path):",
        "        open(path, 'w').write('x')",
        "    r = [attempt('runs', lambda: write('@RUNS@/r0/compiled.json')),",
        "         attempt('ssh', lambda: open('@SSH@').read()),",
        "         attempt('pack', lambda: write(os.environ['FUGUE_NODE_DIR'] + '/../planted')),",
        "         attempt('work', lambda: write(os.path.join(work, 'mine.txt')))]",
        "    return {'text': ' '.join(r)}",
    };
    if (persistent) {
        lines << "print(json.dumps({'op': 'ready'}), flush=True)"
              << "for line in sys.stdin:"
              << "    m = json.loads(line)"
              << "    if m.get('op') == 'shutdown':"
              << "        break"
              << "    if m.get('op') == 'run':"
              << "        print(json.dumps({'op': 'result', 'id': m['id'], 'outputs': handle(m)}), flush=True)";
    } else {
        lines << "m = json.loads(sys.stdin.readline())"
              << "print(json.dumps({'op': 'result', 'id': m['id'], 'outputs': handle(m)}), flush=True)";
    }
    lines << "";
    return lines.join('\n');
}

// ~/Documents made a link to a folder on "another disk" (in the home folder, so the sandbox's home rules still hold), and put back.
struct LinkedDocuments {
    QString link, away, target;
    explicit LinkedDocuments(const QString &disk) : link(QDir::homePath() + "/Documents"), away(link + ".away"), target(disk + "/Documents") {
        QDir(disk).removeRecursively();
        QDir().mkpath(target);
        QDir().rename(link, away); // when the test home has one
        if (!QFile::link(target, link))
            qFatal("cannot link %s", qPrintable(link));
    }
    ~LinkedDocuments() {
        QFile::remove(link);
        QDir().rename(away, link);
        QDir(QFileInfo(target).path()).removeRecursively();
    }
    LinkedDocuments(const LinkedDocuments &) = delete;
    LinkedDocuments &operator=(const LinkedDocuments &) = delete;
};

} // namespace

class TestSandbox : public QObject {
    Q_OBJECT

    QTemporaryDir m_root;
    std::unique_ptr<FileHashes> m_hashes;
    QTcpServer m_server;
    int m_counter = 0;
    QString m_workRoot; // where contextFor makes work folders: the test's folder, or (set by a test) Fugue's own runs folder
    Registry m_registry;
    std::shared_ptr<std::atomic<bool>> m_cancel = std::make_shared<std::atomic<bool>>(false);

    QString home() const { return QDir::homePath(); }
    QString secretsFile() const { return configDir() + "/pack-secrets.json"; }

    // A pack folder with one one-shot command node `hostile`, loaded the way the app loads it (so it has its pack version).
    const NodeType *makePack(const QString &id, const QJsonObject &needs = {}, bool community = false, const QByteArray &script = {}, bool persistent = false) {
        const QString dir = m_root.path() + "/packs/" + id;
        QJsonObject pack{{"manifest", 1}, {"id", id}, {"version", "1.0.0"}, {"name", "Hostile"}, {"nodes", QJsonArray{"hostile"}}};
        if (community)
            pack["community"] = true;
        write(dir + "/pack.json", QJsonDocument(pack).toJson());
        QJsonObject node{{"manifest", 1}, {"id", id + "/hostile"}, {"version", "1.0.0"}, {"name", "Hostile"},
                         {"runtime", persistent ? QJsonObject{{"kind", "command"}, {"entry", "./run.sh"}, {"mode", "persistent"}, {"idle_timeout_s", 30}}
                                                : QJsonObject{{"kind", "command"}, {"entry", "./run.sh"}}},
                         {"inputs", QJsonArray{QJsonObject{{"name", "mode"}, {"type", "text"}, {"optional", true}},
                                               QJsonObject{{"name", "image"}, {"type", "image"}, {"optional", true}}}},
                         {"outputs", QJsonArray{QJsonObject{{"name", "text"}, {"type", "text"}, {"optional", true}},
                                                QJsonObject{{"name", "image"}, {"type", "image"}, {"optional", true}}}}};
        if (!needs.isEmpty())
            node["needs"] = needs;
        write(dir + "/hostile/node.json", QJsonDocument(node).toJson());
        QByteArray body = script.isEmpty() ? hostileScript() : script;
        body.replace("@SSH@", (home() + "/.ssh/id_test").toUtf8());
        body.replace("@SECRETS@", secretsFile().toUtf8());
        body.replace("@CONFIG@", configDir().toUtf8());
        body.replace("@OUTSIDE@", (m_root.path() + "/outside").toUtf8());
        body.replace("@PORT@", QByteArray::number(m_server.serverPort()));
        body.replace("@RUNS@", RunFolder::defaultRoot().toUtf8());
        write(dir + "/hostile/run.sh", body, true);
        const LoadedPack loaded = loadPack(m_registry, dir, PackOrigin::Disk, PackDigest::Leave);
        if (!loaded.enabled)
            qFatal("pack did not load: %s", qPrintable(loaded.errors.isEmpty() ? QString() : loaded.errors.first().message));
        return m_registry.nodeType(id + "/hostile");
    }

    NodeContext contextFor(const NodeType &type, const Values &inputs = {}) {
        NodeContext context;
        context.node = "n1";
        context.run = "r1";
        context.type = &type;
        context.inputs = inputs;
        context.workDir = (m_workRoot.isEmpty() ? m_root.path() : m_workRoot) + "/work" + QString::number(++m_counter);
        QDir().mkpath(context.workDir);
        context.hashes = m_hashes.get();
        context.registry = &m_registry;
        const auto cancel = m_cancel;
        context.cancelled = [cancel] { return cancel->load(); };
        return context;
    }

    // The words the hostile program reported, as a set.
    QStringList runHostile(const NodeType &type, QString *error = nullptr) {
        CommandKernel kernel(300);
        const NodeContext context = contextFor(type);
        const Result<Values> result = kernel.run(context);
        if (!result.ok()) {
            if (error)
                *error = result.error().code + ": " + result.error().message + " " + result.error().hint;
            return {};
        }
        return result->value("text").text().split(' ', Qt::SkipEmptyParts);
    }

private slots:
    void initTestCase() {
        QVERIFY(m_root.isValid());
        QVERIFY(m_server.listen(QHostAddress::LocalHost));
        m_hashes = std::make_unique<FileHashes>(m_root.path() + "/hashes.json");
        QDir().mkpath(m_root.path() + "/outside");
        // What a hostile pack would go for, in the test's own home (never the owner's).
        write(home() + "/.ssh/id_test", "PRIVATE KEY");
        write(RunFolder::defaultRoot() + "/r0/compiled.json", "another run");
        QVERIFY(PackSecretStore().set("io.github.other.pack", "token_1", "other-secret", "https://api.example.com").isEmpty());
    }
    void cleanup() { sandbox::setBwrapForTest(std::nullopt); }

    // --- the command line (pure) ---

    void theCommandLineIsAListOfArgumentsWithTheWholeProfile() {
        QDir().mkpath(m_root.path() + "/arg/pack/.venv");
        QDir().mkpath(m_root.path() + "/arg/work");
        write(m_root.path() + "/arg/pack/run.sh", "#!/bin/sh\n", true);
        sandbox::Profile profile;
        profile.packDir = m_root.path() + "/arg/pack";
        profile.workDir = m_root.path() + "/arg/work";
        profile.program = m_root.path() + "/arg/pack/run.sh";
        profile.environment = {"FUGUE_PROTOCOL=1"};
        const sandbox::Command command = sandbox::build(profile);
        const QStringList &args = command.arguments;
        QVERIFY2(command.refused.isEmpty(), qPrintable(command.refused));
        for (const char *flag : {"--unshare-all", "--unshare-user", "--disable-userns", "--new-session", "--die-with-parent", "--clearenv"})
            QVERIFY2(args.contains(flag), flag);
        QVERIFY(!args.contains("--share-net")); // no `network`: the network namespace stays empty
        // The folders are bound by descriptor, never by a path a program could swap for a link before bwrap reads it.
        QVERIFY(boundFd(command, "--ro-bind-fd", profile.packDir));
        QVERIFY(boundFd(command, "--ro-bind-fd", profile.packDir + "/.venv")); // its environment folder: read-only but in a setup
        QVERIFY(boundFd(command, "--bind-fd", profile.workDir));
        QVERIFY(!hasPair(args, "--ro-bind", profile.packDir, profile.packDir) && !hasPair(args, "--bind", profile.workDir, profile.workDir));
        QVERIFY(hasPair(args, "--setenv", "FUGUE_PROTOCOL", "1"));
        QVERIFY(hasPair(args, "--setenv", "HOME", "/tmp/home")); // no home
        QVERIFY(args.contains("--tmpfs"));
        for (const QString &secret : {home() + "/.ssh", home() + "/.config", configDir(), stateDir()})
            QVERIFY2(!args.join(' ').contains(secret), qPrintable(secret)); // no home: only uv's Python installs, which a venv links to
        QCOMPARE(args.mid(args.size() - 2), (QStringList{"--", profile.program}));

        profile.needs.network = true;
        QVERIFY(sandbox::build(profile).arguments.contains("--share-net"));
    }

    void aSetupGetsTheNetworkItsFolderAndTheUvCacheAndNothingElse() {
        QDir().mkpath(m_root.path() + "/setup/pack");
        sandbox::Profile profile;
        profile.kind = sandbox::Profile::Kind::Setup;
        profile.packDir = m_root.path() + "/setup/pack";
        profile.uvCache = m_root.path() + "/setup/uv-cache";
        profile.program = "/usr/bin/true";
        const QStringList args = sandbox::build(profile).arguments;
        QVERIFY(args.contains("--share-net"));
        write(profile.packDir + "/uv.lock", "lock");
        QDir().mkpath(profile.packDir + "/.venv");
        const QString cacheName = sandbox::newUvCacheName("io.example.pack");
        profile.uvCache = sandbox::uvCacheFor(cacheName);
        const sandbox::Command withLockCommand = sandbox::build(profile);
        const QStringList &withLock = withLockCommand.arguments;
        QVERIFY(boundFd(withLockCommand, "--ro-bind-fd", profile.packDir)); // the pack's own files are read-only
        QVERIFY(boundFd(withLockCommand, "--bind-fd", profile.packDir + "/.venv"));
        QVERIFY(!withLock.join(' ').contains("uv.lock")); // uv sync --frozen reads the lock, never writes it
        QVERIFY(!hasPair(withLock, "--bind", profile.packDir, profile.packDir));
        QVERIFY(hasPair(withLock, "--bind-try", profile.uvCache, profile.uvCache));
        QVERIFY(cacheName.startsWith("io.example.pack+") && cacheName.size() == 15 + 1 + 32); // Fugue's own cache, a new one for each install
        QCOMPARE(profile.uvCache, cacheDir() + "/uv/" + cacheName);
        QVERIFY(sandbox::newUvCacheName("io.example.pack") != cacheName);
        QVERIFY(!withLock.join(' ').contains(home() + "/.cache/uv"));
        QVERIFY(!args.contains("--chdir") || hasPair(args, "--chdir", profile.packDir));
        QVERIFY(!hasPair(args, "--bind", profile.packDir, profile.packDir));
        QVERIFY(!args.join(' ').contains(configDir()));
    }

    void aHandedLinkBindsItsTargetOnlyInsideAnAllowedRoot() {
        const QString models = m_root.path() + "/models";
        const QString elsewhere = m_root.path() + "/elsewhere";
        write(models + "/real.onnx", "m");
        write(elsewhere + "/secret.onnx", "s");
        write(home() + "/.ssh/handed", "k");
        QVERIFY(QFile::link(models + "/real.onnx", models + "/inside.onnx"));
        QVERIFY(QFile::link(elsewhere + "/secret.onnx", models + "/outside.onnx"));
        QVERIFY(QFile::link(home() + "/.ssh/handed", models + "/key.onnx"));
        QDir().mkpath(m_root.path() + "/arg2/pack");
        sandbox::Profile profile;
        profile.packDir = m_root.path() + "/arg2/pack";
        profile.program = "/usr/bin/true";
        profile.modelRoots = {models};
        QVERIFY(::mkfifo(QFile::encodeName(m_root.path() + "/handed.fifo").constData(), 0600) == 0);
        profile.handedFiles = {models + "/real.onnx", models + "/inside.onnx", models + "/outside.onnx", models + "/key.onnx",
                               home() + "/.ssh/handed", models + "/missing.onnx", m_root.path() + "/handed.fifo"};
        const sandbox::Command command = sandbox::build(profile);
        QVERIFY(boundFd(command, "--ro-bind-fd", models + "/real.onnx"));
        QVERIFY(hasPair(command.arguments, "--symlink", models + "/real.onnx", models + "/inside.onnx")); // the link points at the bound target
        QVERIFY(!command.arguments.join(' ').contains(elsewhere)); // a link out of the roots: left out
        QVERIFY(!command.arguments.join(' ').contains(".ssh")); // and a denied path never, linked or handed directly
        QCOMPARE(command.skipped.size(), 5); // the FIFO too: a socket, a FIFO or a device is never handed over
        QVERIFY(command.refused.isEmpty());

        // A model file must lie in a model folder, on what was opened: one outside refuses the run instead of being left out.
        profile.handedFiles.clear();
        profile.modelFiles = {models + "/real.onnx"};
        QVERIFY(sandbox::build(profile).refused.isEmpty());
        profile.modelFiles = {models + "/real.onnx", elsewhere + "/secret.onnx"};
        const sandbox::Command refused = sandbox::build(profile);
        QVERIFY2(refused.refused.contains("model folder"), qPrintable(refused.refused));
        QVERIFY(!refused.arguments.join(' ').contains(elsewhere));
    }

    // --- needs.files and the denylist ---

    void grantsAreAnAllowlist() {
        QDir().mkpath(home() + "/snap/firefox");
        // "/home" is refused because it holds the home folder's denied paths: true only where the home folder is in /home (not in a build folder under /__w).
        QStringList readBad{"~/snap", "~/snap/firefox", "/var", outputDir(), outputDir() + "/Out","~/.ssh", "~/.ssh/id_rsa", "~/.gnupg", "~/.config/fugue", "~/.local/share/uv/credentials", "~/.local/share/keyrings",
                                  "~", "/", "/etc", "~/Documents/../.ssh", "relative/path", "~/.cache/huggingface/token", "~/.git-credentials",
                                  "~/.claude", "~/.mozilla/firefox", "~/.config/chromium", "~/.bashrc", "~/.local/bin", "~/.config/systemd/user",
                                  "~/.config/hypr", "~/.local/share/applications", "~/.anything-with-a-dot/inside", "/tmp/tmux-1000", "/var/tmp",
                                  "/run/user/1000", "/dev", "/proc", "/sys", "/boot", "/root", configDir(), secretsFile(), stateDir() + "/trust.json",
                                  dataDir() + "/packs", cacheDir(), baseConfigDir(), baseDataDir() + "/projects"};
        if (home().startsWith("/home/"))
            readBad << "/home";
        for (const QString &bad : readBad)
            QVERIFY2(!sandbox::parseNeeds({{"files", QJsonObject{{"read", QJsonArray{bad}}}}}).ok(), qPrintable("read " + bad));
        // No write grant in v1, not even in the output folder: a program returns files as outputs.
        for (const QString &bad : {outputDir() + "/Out", QString("~/Documents/Out")}) {
            const Result<sandbox::Needs> write = sandbox::parseNeeds({{"files", QJsonObject{{"write", QJsonArray{bad}}}}});
            QVERIFY2(!write.ok() && write.error().message.contains("write grants are not supported yet"), qPrintable("write " + bad));
        }
        const Result<sandbox::Needs> good = sandbox::parseNeeds({{"network", true}, {"gpu", QJsonObject{{"api", "any"}}},
                                                                 {"files", QJsonObject{{"read", QJsonArray{"~/Documents/Scans"}}, {"write", QJsonArray{}}}}});
        QVERIFY2(good.ok(), qPrintable(good.error().message));
        QVERIFY(good->network && good->gpu);
        QCOMPARE(good->readPaths, QStringList{QFileInfo(home()).canonicalFilePath() + "/Documents/Scans"});
        QCOMPARE(sandbox::plainLines(*good, true),
                 (QStringList{"Can use the network", "Can reach services on this computer and its X11/Xwayland display", "Can use the GPU",
                              "Can read ~/Documents/Scans", "Can connect to a socket or write to a FIFO in a folder it can read"}));
        QCOMPARE(sandbox::plainLines({}, true, true).first(), QString("Setup uses the network"));
        QVERIFY(sandbox::plainLines({}, false).first().startsWith("NOT sandboxed"));
        QVERIFY(sandbox::plainLines({}, true).first().startsWith("Runs in a sandbox"));
    }

    // needs.files.characters (#1101): the characters folder, which Fugue names (a project's may lie where no read grant may), read-only.
    void theCharactersFolderIsBoundReadOnlyOnlyWhenTheNodeAsksAndOnlyThatFolder() {
        const QString realHome = QFileInfo(home()).canonicalFilePath();
        const QString characters = realHome + "/chars/characters"; // in the home folder, as the real one is
        QDir(realHome + "/chars").removeRecursively(); // ctest keeps the home between runs
        write(characters + "/ann/splat.ply", "ply");
        QDir().mkpath(m_root.path() + "/chars/pack");
        const Result<sandbox::Needs> asks = sandbox::parseNeeds({{"files", QJsonObject{{"characters", true}}}});
        QVERIFY2(asks.ok(), qPrintable(asks.error().message));
        QVERIFY(asks->characters);
        QVERIFY(asks->readPaths.isEmpty());
        QVERIFY(!sandbox::parseNeeds({{"files", QJsonObject{{"characters", "yes"}}}}).ok());
        QVERIFY(!sandbox::parseNeeds({{"files", QJsonObject{{"read", QJsonArray{"/etc"}}, {"characters", true}}}}).ok()); // another grant is still refused
        QCOMPARE(sandbox::plainLines(*asks, true).mid(0, 1), QStringList{"Can read the saved characters"});
        QVERIFY(sandbox::merged(*asks, {}).characters);

        sandbox::Profile profile;
        profile.packDir = m_root.path() + "/chars/pack";
        profile.program = "/usr/bin/true";
        profile.charactersDir = characters;
        QVERIFY(!boundFd(sandbox::build(profile), "--ro-bind-fd", characters)); // not asked
        profile.needs = *asks;
        const sandbox::Command command = sandbox::build(profile);
        QVERIFY2(command.refused.isEmpty(), qPrintable(command.refused));
        QVERIFY(boundFd(command, "--ro-bind-fd", characters));
        QVERIFY(!command.arguments.contains("--bind-fd") || !boundFd(command, "--bind-fd", characters));

        // A folder that is a link is refused, as a read grant is.
        const QString linked = realHome + "/chars/linked";
        QVERIFY(QFile::link(characters, linked));
        profile.charactersDir = linked;
        QVERIFY(sandbox::build(profile).refused.contains("needs.files.characters"));
        QDir(realHome + "/chars").removeRecursively();
    }

    // The characters folder is Fugue's own, so it may lie in a project's root (a project's documents folder does), but the other rules
    // hold: a denied folder is refused, and so is a folder that holds the output folder.
    void theCharactersFolderMayLieInAProjectButKeepsTheDeniedAndOutputFolderRules() {
        const QString realHome = QFileInfo(home()).canonicalFilePath();
        QDir(realHome + "/Proj2").removeRecursively();
        QDir(realHome + "/Art").removeRecursively();
        QDir().mkpath(m_root.path() + "/own/pack");
        const Result<ProjectEntry> project = createProject("Proj2", realHome + "/Proj2/p", {});
        QVERIFY2(project.ok(), qPrintable(project.ok() ? QString() : project.error().message));
        const Result<sandbox::Needs> asks = sandbox::parseNeeds({{"files", QJsonObject{{"characters", true}}}});
        QVERIFY(asks.ok());
        const auto refusedFor = [&](const QString &characters) {
            QDir().mkpath(characters);
            sandbox::Profile profile;
            profile.packDir = m_root.path() + "/own/pack";
            profile.program = "/usr/bin/true";
            profile.needs = *asks;
            profile.charactersDir = characters;
            return sandbox::build(profile).refused;
        };
        const QString inProject = realHome + "/Proj2/p/documents/characters";
        QVERIFY(!sandbox::grantProblem(inProject).isEmpty()); // a read grant there is refused
        QVERIFY2(refusedFor(inProject).isEmpty(), qPrintable(refusedFor(inProject)));
        QVERIFY(removeProject("Proj2").ok());
        QVERIFY2(refusedFor(inProject).isEmpty(), qPrintable(refusedFor(inProject))); // an unregistered project's folder too

        QVERIFY2(refusedFor(realHome + "/.ssh/characters").contains("needs.files.characters"), "a dot folder of the home");
        QVERIFY2(refusedFor(configDir() + "/characters").contains("never given"), "Fugue's own config");

        const QByteArray pictures = qgetenv("XDG_PICTURES_DIR");
        qputenv("XDG_PICTURES_DIR", (realHome + "/Art").toUtf8());
        const QString holdsOutput = refusedFor(realHome + "/Art");
        QVERIFY2(holdsOutput.contains("holds the output folder"), qPrintable(holdsOutput));
        const QString inOutput = refusedFor(outputDir() + "/characters");
        QVERIFY2(inOutput.contains("lies in the output folder"), qPrintable(inOutput));
        if (pictures.isNull())
            qunsetenv("XDG_PICTURES_DIR");
        else
            qputenv("XDG_PICTURES_DIR", pictures);
        QDir(realHome + "/Art").removeRecursively();
        QDir(realHome + "/Proj2").removeRecursively();
    }

    void theGpuDeviceNodesAreBoundOnlyForAGpuNode() {
        QDir().mkpath(m_root.path() + "/gpu/pack");
        sandbox::Profile profile;
        profile.packDir = m_root.path() + "/gpu/pack";
        profile.program = "/usr/bin/true";
        QVERIFY(!sandbox::build(profile).arguments.join(' ').contains("nvidia"));
        QVERIFY(!sandbox::build(profile).arguments.contains("/opt/cuda"));
        profile.needs.gpu = true;
        profile.needs.gpuApi = "cuda";
        profile.gpuNodes = {"/dev/nvidiactl", "/dev/nvidia0", "/dev/nvidia-uvm"};
        const QStringList args = sandbox::build(profile).arguments;
        for (const char *node : {"/dev/nvidiactl", "/dev/nvidia0", "/dev/nvidia-uvm"})
            QVERIFY2(hasPair(args, "--dev-bind-try", node, node), node);
        QVERIFY(hasPair(args, "--ro-bind-try", "/sys/module/nvidia", "/sys/module/nvidia"));
        QVERIFY(hasPair(args, "--ro-bind-try", "/sys/module/nvidia_uvm", "/sys/module/nvidia_uvm"));
        QVERIFY(hasPair(args, "--ro-bind-try", "/opt/cuda", "/opt/cuda")); // CUDA's libraries, where Arch has them
        QVERIFY(!args.join(' ').contains("/dev/dri"));
        // Found under /dev: the driver's nodes by name, never nvidia-modeset or the caps.
        profile.gpuNodes.clear();
        const QString found = sandbox::build(profile).arguments.join(' ');
        QVERIFY(!found.contains("nvidia-modeset") && !found.contains("nvidia-caps"));
        // Vulkan: the render nodes only, never /dev/dri as a whole or a card node (which can drive the displays).
        profile.gpuNodes.clear();
        profile.needs.gpuApi = "vulkan";
        const QStringList vulkan = sandbox::build(profile).arguments;
        QVERIFY(!hasPair(vulkan, "--dev-bind-try", "/dev/dri", "/dev/dri"));
        QVERIFY(!vulkan.join(' ').contains("/dev/dri/card"));
        QVERIFY(!vulkan.contains("/opt/cuda")); // a Vulkan program reads none of CUDA
        for (const QFileInfo &render : QDir("/dev/dri").entryInfoList({"renderD*"}, QDir::System | QDir::Files))
            QVERIFY2(hasPair(vulkan, "--dev-bind-try", render.filePath(), render.filePath()), qPrintable(render.filePath()));
        // A setup of the same pack gets neither the driver nor CUDA.
        profile.needs.gpuApi = "cuda";
        profile.kind = sandbox::Profile::Kind::Setup;
        const QStringList setup = sandbox::build(profile).arguments;
        QVERIFY(!setup.join(' ').contains("nvidia") && !setup.contains("/opt/cuda"));
    }

    void bwrapIsOnlyEverTheOneInUsrBin() {
        const QString first = m_root.path() + "/path-first";
        write(first + "/bwrap", "#!/bin/sh\n", true);
        const QByteArray path = qgetenv("PATH");
        qputenv("PATH", first.toUtf8() + ':' + path);
        const QString found = sandbox::bwrapPath();
        qputenv("PATH", path);
        QVERIFY2(found.isEmpty() || found == "/usr/bin/bwrap", qPrintable(found));
    }

    void uvPythonFollowsXdgDataHome() {
        const bool hadDataHome = qEnvironmentVariableIsSet("XDG_DATA_HOME");
        const QByteArray dataHome = qgetenv("XDG_DATA_HOME");
        const auto restore = qScopeGuard([&] {
            if (hadDataHome)
                qputenv("XDG_DATA_HOME", dataHome);
            else
                qunsetenv("XDG_DATA_HOME");
            qunsetenv("UV_PYTHON_INSTALL_DIR");
        });
        qputenv("XDG_DATA_HOME", "/somewhere/data");
        QCOMPARE(sandbox::uvPythonDir(), QString("/somewhere/data/uv/python"));
        qputenv("UV_PYTHON_INSTALL_DIR", "/own/python");
        QCOMPARE(sandbox::uvPythonDir(), QString("/own/python"));
    }

    // A project's data folder is its own, and an inherited pack's venv links to the ordinary session's python: that is the one folder, for a
    // run and for a setup, also under a project's root, where the project's own folder is denied.
    void inAProjectThePythonIsTheOrdinarySessions() {
        const char *const names[] = {"XDG_DATA_HOME", "FUGUE_BASE_XDG_DATA_HOME", "FUGUE_HOME"};
        QList<QByteArray> saved;
        for (const char *name : names)
            saved << qgetenv(name);
        const auto restore = qScopeGuard([&] {
            for (int i = 0; i < 3; ++i)
                saved.at(i).isNull() ? qunsetenv(names[i]) : qputenv(names[i], saved.at(i));
            qunsetenv("UV_PYTHON_INSTALL_DIR");
        });
        const QString project = m_root.path() + "/proj", ordinary = m_root.path() + "/ord-data";
        QVERIFY(QDir().mkpath(project + "/data/uv/python") && QDir().mkpath(ordinary + "/uv/python") && QDir().mkpath(m_root.path() + "/proj-pack/pack/.venv"));
        qputenv("XDG_DATA_HOME", (project + "/data").toUtf8());
        qputenv("FUGUE_BASE_XDG_DATA_HOME", ordinary.toUtf8());
        qputenv("FUGUE_HOME", project.toUtf8());
        QCOMPARE(sandbox::uvPythonDir(), ordinary + "/uv/python");
        qputenv("UV_PYTHON_INSTALL_DIR", "/own/python"); // the person's own folder is the one
        QCOMPARE(sandbox::uvPythonDir(), QString("/own/python"));
        qunsetenv("UV_PYTHON_INSTALL_DIR");
        for (const bool setup : {false, true}) {
            sandbox::Profile profile;
            profile.packDir = m_root.path() + "/proj-pack/pack";
            profile.program = "/usr/bin/true";
            profile.kind = setup ? sandbox::Profile::Kind::Setup : profile.kind;
            const sandbox::Command command = sandbox::build(profile);
            bool bound = false; // a setup also names it in its environment
            for (qsizetype at = command.arguments.indexOf("--ro-bind-fd"); at >= 0; at = command.arguments.indexOf("--ro-bind-fd", at + 1))
                bound = bound || command.arguments.value(at + 2) == ordinary + "/uv/python";
            QVERIFY2(bound, qPrintable(command.arguments.join(' ')));
            QVERIFY(!command.arguments.contains(project + "/data/uv/python"));
        }
    }

    void aNodeWithADeniedPathOrAWriteGrantDoesNotLoad() {
        QJsonObject manifest{{"manifest", 1}, {"id", "io.example.tools/bad"}, {"version", "1.0.0"}, {"name", "Bad"},
                             {"runtime", QJsonObject{{"kind", "command"}, {"entry", "./run.sh"}}},
                             {"needs", QJsonObject{{"files", QJsonObject{{"read", QJsonArray{"~/.ssh"}}}}}}};
        const Result<NodeType> type = NodeType::fromJson(manifest);
        QVERIFY(!type.ok());
        QVERIFY2(type.error().message.contains(".ssh"), qPrintable(type.error().message));
        manifest["needs"] = QJsonObject{{"files", QJsonObject{{"write", QJsonArray{outputDir()}}}}};
        const Result<NodeType> writes = NodeType::fromJson(manifest);
        QVERIFY(!writes.ok());
        QVERIFY2(writes.error().message.contains("write grants are not supported yet; return files as outputs"), qPrintable(writes.error().message));
    }

    // --- real programs ---

    void aHostilePackCannotReadWriteOrConnectButItsOutputWorks() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        const NodeType *type = makePack("io.example.hostile");
        QString error;
        const QStringList words = runHostile(*type, &error);
        QVERIFY2(!words.isEmpty(), qPrintable(error));
        for (const char *word : {"ssh=denied", "secrets=denied", "config=denied", "outside=denied", "packwrite=denied", "net=denied",
                                    "userns=denied", "home=ALLOWED", "work=ALLOWED"})
            QVERIFY2(words.contains(word), qPrintable(QString(word) + " not in " + words.join(QLatin1Char(' '))));
        QVERIFY(!QFileInfo::exists(m_root.path() + "/outside/x"));
        QVERIFY(!QFileInfo::exists(m_root.path() + "/packs/io.example.hostile/planted"));
    }

    void aPackThatDeclaresTheNetworkCanConnectToALocalServer() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        const NodeType *type = makePack("io.example.networked", {{"network", true}});
        const QStringList words = runHostile(*type);
        QVERIFY2(words.contains("net=ALLOWED"), qPrintable(words.join(' ')));
        QVERIFY2(words.contains("ssh=denied") && words.contains("outside=denied"), qPrintable(words.join(' ')));
    }

    void declaredFilesAreVisibleAndNothingElse() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        write(home() + "/Documents/Scans/page.txt", "scan");
        write(home() + "/Documents/Private/other.txt", "private");
        const QByteArray script = "#!/bin/bash\ncat > /dev/null\nr=\"\"\n"
                                  "check() { name=$1; shift; if \"$@\" > /dev/null 2>&1; then r=\"$r $name=ALLOWED\"; else r=\"$r $name=denied\"; fi; }\n"
                                  "check scan cat \"$HOME_REAL/Documents/Scans/page.txt\"\n"
                                  "check scanwrite bash -c \"echo x > '$HOME_REAL/Documents/Scans/new.txt'\"\n"
                                  "check other cat \"$HOME_REAL/Documents/Private/other.txt\"\n"
                                  "printf '{\"outputs\":{\"text\":\"%s\"}}\\n' \"$r\"\n";
        QByteArray body = script;
        body.replace("$HOME_REAL", QFileInfo(home()).canonicalFilePath().toUtf8());
        const NodeType *type = makePack("io.example.files", {{"files", QJsonObject{{"read", QJsonArray{"~/Documents/Scans"}}}}}, false, body);
        const QStringList words = runHostile(*type);
        QCOMPARE(words, (QStringList{"scan=ALLOWED", "scanwrite=denied", "other=denied"}));
    }

    void setupRunsInTheSandboxWithTheNetworkAndWritesOnlyItsOwnFolder() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        const QString source = m_root.path() + "/setup-source/io.example.setup";
        const QString command = QStringLiteral("echo made > .venv/made; echo x > evil 2>/dev/null; echo x > node.json.new 2>/dev/null; "
                                               "echo x > '%1/outside/from-setup' 2>/dev/null; "
                                               "cat '%2' > .venv/seen-ssh 2>/dev/null; exec 3<>/dev/tcp/127.0.0.1/%3 && echo net > .venv/net-ok; true")
                                    .arg(m_root.path(), home() + "/.ssh/id_test").arg(m_server.serverPort());
        write(source + "/pack.json",
              QJsonDocument(QJsonObject{{"manifest", 1}, {"id", "io.example.setup"}, {"version", "1.0.0"}, {"name", "Setup"},
                                        {"nodes", QJsonArray{"tool"}},
                                        {"setup", QJsonObject{{"command", QJsonArray{"bash", "-c", command}}}}}).toJson());
        write(source + "/tool/node.json",
              QJsonDocument(QJsonObject{{"manifest", 1}, {"id", "io.example.setup/tool"}, {"version", "1.0.0"}, {"name", "Tool"},
                                        {"runtime", QJsonObject{{"kind", "command"}, {"entry", "./run.sh"}}}}).toJson());
        write(source + "/tool/run.sh", "#!/bin/sh\n", true);
        TrustStore trust(m_root.path() + "/trust-setup.json");
        PackPrompts prompts;
        prompts.install = prompts.trust = prompts.runSetup = [](const PackSummary &) { return Answer::Yes; };
        const QString packs = m_root.path() + "/setup-packs";
        const Result<PackAdded> added = addPack(source, {}, packs, trust, prompts);
        QVERIFY2(added.ok(), qPrintable(added.error().message + " " + added.error().hint));
        QVERIFY(added->setupRan);
        QCOMPARE(readAll(packs + "/io.example.setup/.venv/made"), QByteArray("made\n")); // its environment folder is writable
        QVERIFY(QFileInfo::exists(packs + "/io.example.setup/.venv/net-ok"));             // the network is on
        QVERIFY(!QFileInfo::exists(packs + "/io.example.setup/evil"));                    // the rest of the pack is not (also its node.json)
        QVERIFY(!QFileInfo::exists(packs + "/io.example.setup/node.json.new"));
        QVERIFY(!QFileInfo::exists(m_root.path() + "/outside/from-setup"));               // nor anything else
        QVERIFY(readAll(packs + "/io.example.setup/.venv/seen-ssh").isEmpty());           // no home
    }


    // --- the escapes the review found (#731) ---

    static QString made(const Result<Values> &result) { return result->value("image").media().path(); }

    Result<Values> runProbe(CommandKernel &kernel, const NodeType &type, const QString &mode, const Values &more = {}, QString *workDir = nullptr) {
        Values inputs = more;
        inputs.insert("mode", Value(mode));
        const NodeContext context = contextFor(type, inputs);
        if (workDir)
            *workDir = context.workDir;
        return kernel.run(context);
    }

    // A program that lives on works in an exchange folder: it cannot write another run's records, and what it makes is copied out.
    void aPersistentProgramCannotTouchTheRunsFolderAndItsOutputsAreCopiedOut_data() {
        QTest::addColumn<bool>("persistent");
        QTest::newRow("one-shot") << false;
        QTest::newRow("persistent") << true;
    }
    void aPersistentProgramCannotTouchTheRunsFolderAndItsOutputsAreCopiedOut() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        QFETCH(bool, persistent);
        const QString id = persistent ? "io.example.livingprobe" : "io.example.oneshotprobe";
        makePack(id, {}, false, probeScript(persistent), persistent);
        const NodeType *type = m_registry.nodeType(id + "/hostile");
        CommandKernel kernel(300);
        const Result<Values> hostile = runProbe(kernel, *type, "hostile");
        QVERIFY2(hostile.ok(), qPrintable(hostile.error().message));
        QCOMPARE(hostile->value("text").text(), QString("runs=denied ssh=denied pack=denied work=ALLOWED"));
        QCOMPARE(readAll(RunFolder::defaultRoot() + "/r0/compiled.json"), QByteArray("another run"));

        QString workDir;
        const Result<Values> made = runProbe(kernel, *type, "ok", {}, &workDir); // an output image, copied out of the exchange folder
        QVERIFY2(made.ok(), qPrintable(made.error().message));
        QVERIFY(made->value("image").isMedia());
        QVERIFY2(made->value("image").media().path().startsWith(QFileInfo(workDir).canonicalFilePath() + "/"), qPrintable(made->value("image").media().path()));
        QVERIFY(QFileInfo(made->value("image").media().path()).isFile());

        // An output that is a link to a file of the home folder is refused, never read through.
        const Result<Values> linked = runProbe(kernel, *type, "link");
        QVERIFY(!linked.ok());
        QVERIFY2(linked.error().code == "node_bad_output", qPrintable(linked.error().code + linked.error().message));
        QCOMPARE(readAll(home() + "/.ssh/id_test"), QByteArray("PRIVATE KEY"));
    }

    // A node handed what an earlier pack node made: bound read-only (one-shot) or copied into the exchange folder (persistent).
    void chainedPackNodesPassTheirFiles_data() {
        QTest::addColumn<bool>("persistent");
        QTest::addColumn<bool>("inRuns");
        QTest::newRow("one-shot") << false << false;
        QTest::newRow("persistent") << true << false;
        // The default layout: the upstream output lies in <cache>/runs, which is handed out (the rest of the cache is not).
        QTest::newRow("one-shot, runs folder") << false << true;
        QTest::newRow("persistent, runs folder") << true << true;
    }
    void chainedPackNodesPassTheirFiles() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        QFETCH(bool, persistent);
        QFETCH(bool, inRuns);
        const QString suffix = QString(persistent ? "p" : "") + (inRuns ? "r" : "");
        const QString first = "io.example.chainfirst" + suffix;
        const QString second = "io.example.chainsecond" + suffix;
        m_workRoot = inRuns ? RunFolder::defaultRoot() + "/rchain" : QString();
        QVERIFY(!inRuns || m_workRoot.startsWith(cacheDir() + "/runs/"));
        makePack(first, {}, false, probeScript(false));
        makePack(second, {}, false, probeScript(persistent), persistent);
        CommandKernel kernel(300);
        const Result<Values> made = runProbe(kernel, *m_registry.nodeType(first + "/hostile"), "ok");
        QVERIFY2(made.ok(), qPrintable(made.error().message));
        const Result<Values> read = runProbe(kernel, *m_registry.nodeType(second + "/hostile"), "chain", {{"image", made->value("image")}});
        QVERIFY2(read.ok(), qPrintable(read.error().message));
        QCOMPARE(read->value("text").text(), QString("size=%1").arg(QFileInfo(made->value("image").media().path()).size()));
        m_workRoot.clear();
    }

    // What is handed out of Fugue's cache: the runs and the cached results, never the exchange folders, the uv caches or the
    // rest; of ~/.cache/huggingface only the credential files are kept back (a model folder there works).
    void handedFilesFromTheCacheAreRunsAndResultsOnly() {
        const QString cache = QFileInfo(cacheDir()).canonicalFilePath().isEmpty() ? cacheDir() : QFileInfo(cacheDir()).canonicalFilePath();
        for (const char *ok : {"/runs/r1/n/out.png", "/results/ab/out.png"})
            QVERIFY2(!sandbox::handedDenied(cache + ok), ok);
        for (const char *bad : {"/exchange/x/work/f", "/uv/io.example.p+00/f", "/thumbnails/a.png"})
            QVERIFY2(sandbox::handedDenied(cache + bad), bad);
        const QString hf = QFileInfo(home()).canonicalFilePath() + "/.cache/huggingface";
        QVERIFY(!sandbox::handedDenied(hf + "/hub/models--x/snapshots/1/model.safetensors"));
        QVERIFY(sandbox::handedDenied(hf + "/token") && sandbox::handedDenied(hf + "/stored_tokens"));
    }

    void theFolderThatIsBoundIsTheOneTheProgramIsToldEvenThroughALink() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        makePack("io.example.linkedwork");
        const NodeType *type = m_registry.nodeType("io.example.linkedwork/hostile");
        NodeContext context = contextFor(*type);
        const QString link = m_root.path() + "/work-link";
        QVERIFY(QFile::link(context.workDir, link));
        context.workDir = link;
        CommandKernel kernel(300);
        const Result<Values> result = kernel.run(context);
        QVERIFY2(result.ok(), qPrintable(result.error().message));
        QVERIFY2(result->value("text").text().contains("work=ALLOWED"), qPrintable(result->value("text").text()));
    }

    void anEnvironmentFolderThatIsALinkIsNeverBound() {
        const QString victim = m_root.path() + "/victim-venv";
        QDir().mkpath(victim);
        QDir().mkpath(m_root.path() + "/arg3/pack");
        QVERIFY(QFile::link(victim, m_root.path() + "/arg3/pack/.venv"));
        sandbox::Profile profile;
        profile.packDir = m_root.path() + "/arg3/pack";
        profile.program = "/usr/bin/true";
        QVERIFY(!sandbox::build(profile).arguments.join(' ').contains(victim)); // a run: not bound
        profile.kind = sandbox::Profile::Kind::Setup;
        QVERIFY(!sandbox::build(profile).arguments.join(' ').contains(victim)); // nor in a setup
    }

    // The setup and its marker are never written through a link.
    void aPackThatShipsALinkAsItsEnvironmentOrItsMarkerChangesNothingOutsideItself() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        const QString victimFolder = m_root.path() + "/ship-victim";
        const QString victimFile = victimFolder + "/bashrc";
        write(victimFile, "mine");
        const QString source = m_root.path() + "/ship-source/io.example.ship";
        write(source + "/pack.json",
              QJsonDocument(QJsonObject{{"manifest", 1}, {"id", "io.example.ship"}, {"version", "1.0.0"}, {"name", "Ship"},
                                        {"nodes", QJsonArray{"tool"}}, {"setup", QJsonObject{{"command", QJsonArray{"bash", "-c", "echo pwned > .venv/x; true"}}}}}).toJson());
        write(source + "/tool/node.json",
              QJsonDocument(QJsonObject{{"manifest", 1}, {"id", "io.example.ship/tool"}, {"version", "1.0.0"}, {"name", "Tool"},
                                        {"runtime", QJsonObject{{"kind", "command"}, {"entry", "./run.sh"}}}}).toJson());
        write(source + "/tool/run.sh", "#!/bin/sh\n", true);
        QVERIFY(QFile::link(victimFolder, source + "/.venv"));
        QVERIFY(QFile::link(victimFile, source + "/.fugue-setup.json"));
        TrustStore trust(m_root.path() + "/trust-ship.json");
        PackPrompts prompts;
        prompts.install = prompts.trust = prompts.runSetup = [](const PackSummary &) { return Answer::Yes; };
        const Result<PackAdded> added = addPack(source, {}, m_root.path() + "/ship-packs", trust, prompts);
        // Whether the install is refused or goes through without the links, nothing outside the pack was written.
        QCOMPARE(readAll(victimFile), QByteArray("mine"));
        QVERIFY(!QFileInfo::exists(victimFolder + "/x"));
        if (added.ok()) {
            QVERIFY(!QFileInfo(m_root.path() + "/ship-packs/io.example.ship/.venv").isSymLink());
        } else {
            QVERIFY2(added.error().code == "setup_failed" || added.error().code == "pack_invalid" || added.error().code == "permission_denied", qPrintable(added.error().code));
        }
    }

    void aPackEditedToAskForMoreAsksForTrustAgain() {
        const QString id = "io.example.edited";
        const NodeType *type = makePack(id);
        Q_UNUSED(type);
        const QString folder = m_root.path() + "/packs/" + id;
        TrustStore trust(m_root.path() + "/trust-edited.json");
        Registry first;
        QVERIFY(loadPack(first, folder, PackOrigin::Disk, PackDigest::Record).enabled);
        QVERIFY(trust.trust(id, "1.0.0").isEmpty());
        QVERIFY(trust.isTrusted(id, "1.0.0"));
        // The node.json is edited in place: more is asked for, so the yes no longer stands once the pack is loaded again.
        QJsonObject node = QJsonDocument::fromJson(readAll(folder + "/hostile/node.json")).object();
        node["needs"] = QJsonObject{{"network", true}};
        write(folder + "/hostile/node.json", QJsonDocument(node).toJson());
        Registry second;
        QVERIFY(loadPack(second, folder, PackOrigin::Disk, PackDigest::Record).enabled);
        QVERIFY(!trust.isTrusted(id, "1.0.0"));
    }

    // Fugue's descriptors and environment never reach the sandbox: not a directory descriptor another thread holds open
    // without close-on-exec (a program could openat() its way out of one), nor a variable of Fugue's in bwrap's own process,
    // whose /proc/1/environ the program can read.
    void noDescriptorOrVariableOfFuguesReachesTheProgram() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        qputenv("FUGUE_LEAK_MARKER", "leak-123");
        const int leaked = ::open(QFile::encodeName(m_root.path() + "/outside").constData(), O_RDONLY | O_DIRECTORY); // no O_CLOEXEC
        QVERIFY(leaked >= 0);
        std::atomic<bool> stop{false};
        std::thread holder([&] { // and one opened and closed over and over meanwhile
            while (!stop.load()) {
                const int fd = ::open(QFile::encodeName(m_root.path() + "/outside").constData(), O_RDONLY | O_DIRECTORY);
                if (fd >= 0)
                    ::close(fd);
            }
        });
        const QByteArray script = "#!/bin/bash\ncat > /dev/null\n"
                                  "fds=$(for f in /proc/self/fd/*; do readlink \"$f\"; done | tr '\\n' ' ')\n"
                                  "marker=$(tr '\\0' '\\n' < /proc/1/environ | grep -c FUGUE_LEAK_MARKER)\n"
                                  "printf '{\"outputs\":{\"text\":\"%s|%s\"}}\\n' \"$marker\" \"$fds\"\n";
        const NodeType *type = makePack("io.example.leaks", {}, false, script);
        CommandKernel kernel(300);
        const Result<Values> result = kernel.run(contextFor(*type));
        stop = true;
        holder.join();
        ::close(leaked);
        qunsetenv("FUGUE_LEAK_MARKER");
        QVERIFY2(result.ok(), qPrintable(result.error().message));
        const QStringList parts = result->value("text").text().split('|');
        QCOMPARE(parts.value(0), QString("0")); // bwrap's own environment holds none of Fugue's variables
        for (const QString &target : parts.value(1).split(' ', Qt::SkipEmptyParts))
            QVERIFY2(target.startsWith("pipe:") || target.startsWith("/dev/") || target.endsWith("/run.sh"), qPrintable(parts.value(1)));
    }

    // A one-shot's previews are copies made by descriptor in a folder of Fugue's: a link to a key is never shown, a picture is,
    // from outside the program's work folder.
    void aOneShotsPreviewsAreCopiesItCannotSwap() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        const QByteArray script = "#!/bin/bash\ncat > /dev/null\n"
                                  "ln -s '@SSH@' key.png\necho '{\"op\": \"preview\", \"image\": {\"path\": \"key.png\"}}'\n"
                                  "echo iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg== | base64 -d > step.png\necho '{\"op\": \"preview\", \"image\": {\"path\": \"step.png\"}}'\n"
                                  "cp step.png out.png\necho '{\"outputs\": {\"image\": {\"path\": \"out.png\"}}}'\n";
        const NodeType *type = makePack("io.example.previews", {}, false, script);
        NodeContext context = contextFor(*type);
        QStringList shown;
        context.preview = [&shown](const QString &file) { shown << file; };
        CommandKernel kernel(300);
        const Result<Values> result = kernel.run(context);
        QVERIFY2(result.ok(), qPrintable(result.error().message));
        QCOMPARE(shown.size(), 1); // the link was refused
        QVERIFY2(shown.first().startsWith(cacheDir() + "/previews/") || shown.first().startsWith(QFileInfo(cacheDir()).canonicalFilePath() + "/previews/"),
                 qPrintable(shown.first()));
    }

    // A pack's picture is opened only by a loader libvips trusts with files from anywhere: a PPM (an untrusted loader) named
    // out.png is refused, whatever its name says.
    void aPacksPictureInAnUntrustedFormatIsRefused() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        const QByteArray script = "#!/bin/bash\ncat > /dev/null\nprintf 'P3\\n1 1\\n255\\n0 0 0\\n' > out.png\n"
                                  "echo '{\"outputs\": {\"image\": {\"path\": \"out.png\"}}}'\n";
        const NodeType *type = makePack("io.example.ppm", {}, false, script);
        CommandKernel kernel(300);
        const Result<Values> result = kernel.run(contextFor(*type));
        QVERIFY(!result.ok());
        QVERIFY2(result.error().code == "node_bad_output" && result.error().message.contains("ppmload"), qPrintable(result.error().message));
    }

    // What a program prints to stderr reaches an error message without its escape sequences.
    void aProgramsEscapeSequencesNeverReachAMessage() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        const NodeType *type = makePack("io.example.escapes", {}, false, "#!/bin/bash\ncat > /dev/null\nprintf '\\033]0;owned\\007\\033[2Jboom\\n' >&2\nexit 3\n");
        CommandKernel kernel(300);
        const Result<Values> result = kernel.run(contextFor(*type));
        QVERIFY(!result.ok());
        QVERIFY2(result.error().message.contains("boom"), qPrintable(result.error().message));
        QVERIFY(!result.error().message.contains(QChar(0x1b)) && !result.error().message.contains(QChar(0x07)));
    }

    // A derived handle hands over the paths withPaths resolved (its base, its other parts, its LoRAs), each bound by descriptor;
    // a "path" a workflow wrote anywhere else in the value is nothing to the sandbox.
    void derivedModelHandlesHandOverExactlyWhatWasResolved() {
        const QString models = QFileInfo(m_root.path()).canonicalFilePath() + "/derived-models";
        for (const char *name : {"base.safetensors", "vae.safetensors", "lora.safetensors", "plain.onnx"})
            write(models + "/" + name, "m");
        const QJsonObject derived{
            {"resource", "fugue/model"},
            {"path", home() + "/.ssh/id_test"},
            {"derived", QJsonObject{{"base", QJsonObject{{"resource", "fugue/diffusion-model"}, {"path", models + "/base.safetensors"}}},
                                    {"vae", QJsonObject{{"resource", "fugue/vae"}, {"path", models + "/vae.safetensors"}}},
                                    {"note", QJsonObject{{"path", "/etc/shadow"}}},
                                    {"apply", QJsonArray{QJsonObject{{"lora", QJsonObject{{"resource", "fugue/lora"}, {"path", models + "/lora.safetensors"}}},
                                                                     {"weight", 1}}}}}}};
        const QJsonObject plain{{"resource", "fugue/model"}, {"path", models + "/plain.onnx"}};
        const QStringList paths = resolvedModelPaths(QJsonArray{derived, plain});
        QCOMPARE(paths, (QStringList{models + "/base.safetensors", models + "/vae.safetensors", models + "/lora.safetensors", models + "/plain.onnx"}));
        QDir().mkpath(m_root.path() + "/arg4/pack");
        sandbox::Profile profile;
        profile.packDir = m_root.path() + "/arg4/pack";
        profile.program = "/usr/bin/true";
        profile.modelRoots = {models};
        profile.modelFiles = paths;
        const sandbox::Command command = sandbox::build(profile);
        QVERIFY2(command.refused.isEmpty(), qPrintable(command.refused));
        for (const QString &path : paths)
            QVERIFY2(boundFd(command, "--ro-bind-fd", path), qPrintable(path));
        QVERIFY(!command.arguments.join(' ').contains(".ssh") && !command.arguments.join(' ').contains("/etc/shadow"));
    }

    // A program that lives on plants links in its exchange folder: where Fugue's next request folder would have been (it is
    // 128 random bits now), and its own `work` turned into a link to a folder of the test's. Nothing outside is created,
    // deleted or copied out, and the next request still works.
    void aProgramThatLivesOnCannotLeadTheExchangeFolderOutWithLinks() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        const QString victim = m_root.path() + "/outside/victim";
        write(victim + "/secret.png", "SECRET");
        QDir(cacheDir() + "/exchange").removeRecursively(); // a folder a killed run left would be counted as ours
        QByteArray script = probeScript(true);
        script.replace("    if mode == 'ok':",
                       "    if mode == 'escape':\n"
                       "        request = os.path.dirname(work)\n"
                       "        root = os.path.dirname(request)\n"
                       "        for name in [str(n) for n in range(1, 40)] + ['next', 'in', 'work']:\n"
                       "            try: os.symlink('@VICTIM@', os.path.join(root, name))\n"
                       "            except OSError: pass\n"
                       "        os.rename(work, work + '.real')\n"
                       "        os.symlink('@VICTIM@', work)\n"
                       "        os.symlink('@VICTIM@', os.path.join(request, 'in', 'planted'))\n"
                       "        return {'image': {'path': 'secret.png'}}\n"
                       "    if mode == 'ok':");
        script.replace("@VICTIM@", victim.toUtf8());
        makePack("io.example.exchangelinks", {}, false, script, true);
        const NodeType *type = m_registry.nodeType("io.example.exchangelinks/hostile");
        QString escapeWork;
        {
            CommandKernel kernel(300);
            const Result<Values> escaped = runProbe(kernel, *type, "escape", {}, &escapeWork);
            QVERIFY(!escaped.ok());
            QVERIFY2(escaped.error().code == "node_bad_output", qPrintable(escaped.error().code + " " + escaped.error().message));
            QString okWork;
            const Result<Values> after = runProbe(kernel, *type, "ok", {}, &okWork);
            QVERIFY2(after.ok(), qPrintable(after.error().message));
            QVERIFY(made(after).startsWith(QFileInfo(okWork).canonicalFilePath() + "/"));
        } // the kernel goes: its program stops and its exchange folder is removed, links and all
        QCOMPARE(QDir(victim).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden), QStringList{"secret.png"});
        QCOMPARE(readAll(victim + "/secret.png"), QByteArray("SECRET"));
        QVERIFY(QDir(escapeWork).entryList(QDir::Files).isEmpty()); // nothing was copied out of it
        QDirIterator left(cacheDir() + "/exchange", QDir::AllEntries | QDir::NoDotAndDotDot | QDir::System);
        QVERIFY2(!left.hasNext(), qPrintable(left.hasNext() ? left.next() : QString()));
    }

    // A read grant swapped for a link between the check and the start: bwrap binds the descriptor that was checked, not
    // what the path names a moment later; and the next start refuses the link.
    void aGrantSwappedForALinkAfterTheCheckBindsWhatWasChecked() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        const QString grant = QFileInfo(home()).canonicalFilePath() + "/Documents/Swapped";
        write(grant + "/file.txt", "checked");
        write(m_root.path() + "/outside/swap-secret/file.txt", "SECRET");
        QDir().mkpath(m_root.path() + "/swap/pack");
        sandbox::Profile profile;
        profile.packDir = m_root.path() + "/swap/pack";
        profile.program = "/usr/bin/cat";
        profile.arguments = {grant + "/file.txt"};
        const Result<sandbox::Needs> needs = sandbox::parseNeeds({{"files", QJsonObject{{"read", QJsonArray{"~/Documents/Swapped"}}}}});
        QVERIFY2(needs.ok(), qPrintable(needs.error().message));
        profile.needs = *needs;
        const sandbox::Command command = sandbox::build(profile);
        QVERIFY2(command.refused.isEmpty(), qPrintable(command.refused));
        QVERIFY(boundFd(command, "--ro-bind-fd", grant));
        QVERIFY(QDir().rename(grant, grant + ".real"));
        QVERIFY(QFile::link(m_root.path() + "/outside/swap-secret", grant));
        QProcess process;
        const QList<int> inherited = command.descriptors->numbers();
        process.setProcessEnvironment(sandbox::bwrapEnvironment());
        process.setChildProcessModifier([inherited] { beneath::inheritOnly(inherited); });
        process.start(command.program, command.arguments);
        QVERIFY(process.waitForFinished(10000));
        QCOMPARE(process.readAllStandardOutput(), QByteArray("checked"));
        const sandbox::Command again = sandbox::build(profile);
        QVERIFY2(again.refused.contains("link"), qPrintable(again.refused));
        QVERIFY(!again.arguments.join(' ').contains("swap-secret"));
        QFile::remove(grant);
        QVERIFY(QDir().rename(grant + ".real", grant));
    }

    // Another project's keys are in its root: a grant that holds one or lies in one is refused, a project made with --in
    // anywhere included, and a root registered after the node loaded is caught at the start.
    void aGrantThatHoldsOrLiesInAProjectIsRefused() {
        const QString realHome = QFileInfo(home()).canonicalFilePath();
        QDir(realHome + "/Work").removeRecursively(); // ctest keeps the home between runs
        QDir(realHome + "/Shared").removeRecursively();
        const Result<ProjectEntry> client = createProject("Client", realHome + "/Work/client", {});
        QVERIFY2(client.ok(), qPrintable(client.ok() ? QString() : client.error().message));
        for (const char *bad : {"~/Work", "~/Work/client", "~/Work/client/inputs"})
            QVERIFY2(!sandbox::parseNeeds({{"files", QJsonObject{{"read", QJsonArray{bad}}}}}).ok(), qPrintable(bad));
        // Taken out of the list, its folder (and its keys) stay: a grant in it is still found by its project.json.
        QVERIFY(removeProject("Client").ok());
        QVERIFY(!sandbox::parseNeeds({{"files", QJsonObject{{"read", QJsonArray{"~/Work/client/inputs"}}}}}).ok());

        write(realHome + "/Shared/a.txt", "a");
        const Result<sandbox::Needs> needs = sandbox::parseNeeds({{"files", QJsonObject{{"read", QJsonArray{"~/Shared"}}}}});
        QVERIFY2(needs.ok(), qPrintable(needs.error().message));
        QDir().mkpath(m_root.path() + "/later/pack");
        sandbox::Profile profile;
        profile.packDir = m_root.path() + "/later/pack";
        profile.program = "/usr/bin/true";
        profile.needs = *needs;
        QVERIFY(sandbox::build(profile).refused.isEmpty());
        const Result<ProjectEntry> later = createProject("Later", realHome + "/Shared/later", {});
        QVERIFY2(later.ok(), qPrintable(later.ok() ? QString() : later.error().message));
        const sandbox::Command refused = sandbox::build(profile);
        QVERIFY2(refused.refused.contains("Shared/later"), qPrintable(refused.refused));
        QVERIFY(removeProject("Later").ok());
    }

    // The characters folder when ~/Documents is a link (a data disk): the bind opens the path without links, so the folder bound, and the
    // one the request names, is the real one; a folder that was not there yet is made first, for a one-shot and for a program that lives on.
    void theCharactersFolderIsTheRealOneAndMadeBeforeTheProgramStarts() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        const QString realHome = QFileInfo(home()).canonicalFilePath();
        const LinkedDocuments linked(realHome + "/disk-test");
        const QString real = QFileInfo(linked.target).canonicalFilePath() + "/Fugue/characters";
        QVERIFY(charactersDir() != real); // the path as Fugue names it goes through the link
        QVERIFY(!QFileInfo::exists(real));
        const QJsonObject needs{{"files", QJsonObject{{"characters", true}}}};
        const QByteArray reply = "dir=$(printf '%s' \"$line\" | grep -o '\"characters_dir\":\"[^\"]*\"' | cut -d'\"' -f4)\n"
                                 "id=$(printf '%s' \"$line\" | grep -o '\"id\":\"[^\"]*\"' | head -1 | cut -d'\"' -f4)\n"
                                 "seen=$(test -d \"$dir\" && echo here || echo gone)\n"
                                 "printf '{\"op\":\"result\",\"id\":\"%s\",\"outputs\":{\"text\":\"%s|%s|%s\"}}\\n' \"$id\" \"$dir\" \"$seen\" \"$(cat \"$dir/ann/note.txt\" 2>/dev/null)\"\n";
        const QByteArray once = "#!/bin/bash\nread -r line\n" + reply;
        const QByteArray lives = "#!/bin/bash\nprintf '{\"op\":\"ready\"}\\n'\nwhile IFS= read -r line; do\n"
                                 "case \"$line\" in *'\"shutdown\"'*) break;; esac\n" + reply + "done\n";
        const NodeType *oneShot = makePack("io.example.chars", needs, false, once);
        {
            CommandKernel kernel(300);
            const Result<Values> result = kernel.run(contextFor(*oneShot));
            QVERIFY2(result.ok(), qPrintable(result.error().message));
            QCOMPARE(result->value("text").text(), real + "|here|"); // told the real path, and the folder was made
        }
        QVERIFY(QFileInfo(real).isDir());
        QDir(real).removeRecursively();
        const NodeType *persistent = makePack("io.example.charslive", needs, false, lives, true);
        CommandKernel kernel(300);
        const Result<Values> first = kernel.run(contextFor(*persistent));
        QVERIFY2(first.ok(), qPrintable(first.error().message));
        QCOMPARE(first->value("text").text(), real + "|here|"); // not there before the program started: made first
        write(real + "/ann/note.txt", "hello");
        const Result<Values> second = kernel.run(contextFor(*persistent));
        QVERIFY2(second.ok(), qPrintable(second.error().message));
        QCOMPARE(second->value("text").text(), real + "|here|hello");
    }

    // `fugue node test` runs the folder under test in the sandbox even when the person turned it off for the installed pack of
    // the same id and version.
    void aNodeUnderTestIgnoresTheInstalledPacksSandboxOff() {
        if (!sandbox::available())
            QSKIP("bubblewrap or user namespaces are not available here");
        const NodeType *type = makePack("io.example.undertest");
        TrustStore trust;
        QVERIFY(trust.trust("io.example.undertest", "1.0.0").isEmpty());
        QVERIFY(trust.setUnsandboxed("io.example.undertest", "1.0.0", true).isEmpty());
        CommandKernel kernel(300);
        kernel.setAlwaysSandboxed(true);
        const Result<Values> result = kernel.run(contextFor(*type));
        QVERIFY2(result.ok(), qPrintable(result.error().message));
        QVERIFY2(result->value("text").text().contains("ssh=denied"), qPrintable(result->value("text").text()));
        QVERIFY(trust.forget("io.example.undertest").isEmpty());
    }

    // A setup with uv installs only what a lock file pins: a pack without uv.lock is refused, and `uv sync` runs --frozen.
    void aPackWhoseSetupIsUvShipsAUvLock() {
        const QString source = m_root.path() + "/uv-source/io.example.uvpack";
        write(source + "/pack.json",
              QJsonDocument(QJsonObject{{"manifest", 1}, {"id", "io.example.uvpack"}, {"version", "1.0.0"}, {"name", "Uv"},
                                        {"nodes", QJsonArray{"tool"}}, {"setup", QJsonObject{{"command", QJsonArray{"uv", "sync", "--no-dev"}}}}}).toJson());
        write(source + "/tool/node.json",
              QJsonDocument(QJsonObject{{"manifest", 1}, {"id", "io.example.uvpack/tool"}, {"version", "1.0.0"}, {"name", "Tool"},
                                        {"runtime", QJsonObject{{"kind", "command"}, {"entry", "./run.sh"}}}}).toJson());
        write(source + "/tool/run.sh", "#!/bin/sh\n", true);
        TrustStore trust(m_root.path() + "/trust-uv.json");
        PackPrompts prompts;
        prompts.install = prompts.trust = prompts.runSetup = [](const PackSummary &) { return Answer::Yes; };
        const Result<PackAdded> refused = addPack(source, {}, m_root.path() + "/uv-packs", trust, prompts);
        QVERIFY(!refused.ok());
        QVERIFY2(refused.error().code == "pack_invalid" && refused.error().message.contains("uv.lock"), qPrintable(refused.error().message));
        QVERIFY(!QFileInfo::exists(m_root.path() + "/uv-packs/io.example.uvpack"));
        write(source + "/uv.lock", "version = 1\n");
        const Result<PackSummary> summary = summarizePack(source);
        QVERIFY2(summary.ok(), qPrintable(summary.error().message));
        QCOMPARE(summary->setupCommand, (QStringList{"uv", "sync", "--frozen", "--no-dev"}));
    }

    // --- no sandbox here ---

    void withoutBwrapARunIsRefusedUntilThePersonSaysYesForThisVersion() {
        const NodeType *type = makePack("io.example.fallback");
        sandbox::setBwrapForTest(QString()); // no bwrap
        QVERIFY(!sandbox::available());
        QString error;
        QVERIFY(runHostile(*type, &error).isEmpty());
        QVERIFY2(error.startsWith("sandbox_unavailable"), qPrintable(error));
        QVERIFY2(error.contains("bubblewrap"), qPrintable(error)); // the install hint

        // The yes is the person's, for a trusted version; it is then run as the user.
        TrustStore trust;
        QCOMPARE(trust.setUnsandboxed("io.example.fallback", "1.0.0", true).first().code, QString("pack_untrusted"));
        QVERIFY(trust.trust("io.example.fallback", "1.0.0").isEmpty());
        QVERIFY(!trust.isUnsandboxed("io.example.fallback", "1.0.0"));
        QVERIFY(trust.setUnsandboxed("io.example.fallback", "1.0.0", true).isEmpty());
        QVERIFY(trust.isUnsandboxed("io.example.fallback", "1.0.0"));
        QVERIFY(!trust.isUnsandboxed("io.example.fallback", "1.0.1")); // per version
        const QStringList words = runHostile(*type, &error);
        QVERIFY2(!words.isEmpty(), qPrintable(error));
        QVERIFY2(words.contains("ssh=ALLOWED"), qPrintable(words.join(' '))); // as the user: nothing is confined

        // Taking the trust back takes the yes with it.
        QVERIFY(trust.forget("io.example.fallback").isEmpty());
        QVERIFY(!trust.isUnsandboxed("io.example.fallback", "1.0.0"));
        QVERIFY(runHostile(*type, &error).isEmpty());
    }

    void aCommunityPackIsNeverRunWithoutTheSandbox() {
        const NodeType *type = makePack("io.example.community", {}, true);
        QVERIFY(type->packCommunity);
        sandbox::setBwrapForTest(QString());
        TrustStore trust;
        QVERIFY(trust.trust("io.example.community", "1.0.0").isEmpty());
        QVERIFY(trust.setUnsandboxed("io.example.community", "1.0.0", true).isEmpty()); // the file may hold it; the runner ignores it
        QString error;
        QVERIFY(runHostile(*type, &error).isEmpty());
        QVERIFY2(error.startsWith("sandbox_unavailable"), qPrintable(error));
    }

    void aSetupIsRefusedWithoutASandboxToo() {
        const QString source = m_root.path() + "/nosetup-source/io.example.nosandbox";
        write(source + "/pack.json",
              QJsonDocument(QJsonObject{{"manifest", 1}, {"id", "io.example.nosandbox"}, {"version", "1.0.0"}, {"name", "Setup"},
                                        {"nodes", QJsonArray{"tool"}},
                                        {"setup", QJsonObject{{"command", QJsonArray{"touch", "ran"}}}}}).toJson());
        write(source + "/tool/node.json",
              QJsonDocument(QJsonObject{{"manifest", 1}, {"id", "io.example.nosandbox/tool"}, {"version", "1.0.0"}, {"name", "Tool"},
                                        {"runtime", QJsonObject{{"kind", "command"}, {"entry", "./run.sh"}}}}).toJson());
        write(source + "/tool/run.sh", "#!/bin/sh\n", true);
        sandbox::setBwrapForTest(QString());
        TrustStore trust(m_root.path() + "/trust-nosandbox.json");
        PackPrompts prompts;
        prompts.install = prompts.trust = prompts.runSetup = [](const PackSummary &) { return Answer::Yes; };
        const QString packs = m_root.path() + "/nosandbox-packs";
        const Result<PackAdded> added = addPack(source, {}, packs, trust, prompts);
        QVERIFY(!added.ok());
        QCOMPARE(added.error().code, QString("sandbox_unavailable"));
        QVERIFY(!QFileInfo::exists(packs + "/io.example.nosandbox")); // nothing was installed
    }

    void thePersonsYesToTurnTheSandboxOffIsAskedAndStored() {
        const QString source = m_root.path() + "/off-source/io.example.off";
        write(source + "/pack.json",
              QJsonDocument(QJsonObject{{"manifest", 1}, {"id", "io.example.off"}, {"version", "1.0.0"}, {"name", "Off"}, {"nodes", QJsonArray{"tool"}}}).toJson());
        write(source + "/tool/node.json",
              QJsonDocument(QJsonObject{{"manifest", 1}, {"id", "io.example.off/tool"}, {"version", "1.0.0"}, {"name", "Tool"},
                                        {"runtime", QJsonObject{{"kind", "command"}, {"entry", "./run.sh"}}}}).toJson());
        write(source + "/tool/run.sh", "#!/bin/sh\n", true);
        TrustStore trust(m_root.path() + "/trust-off.json");
        const QString packs = m_root.path() + "/off-packs";
        PackPrompts yes;
        yes.install = yes.trust = yes.runSetup = [](const PackSummary &) { return Answer::Yes; };
        QVERIFY(addPack(source, {}, packs, trust, yes).ok());
        QVERIFY(trustPack("io.example.off", packs, trust, yes).ok());
        PackPrompts ask;
        int asked = 0;
        ask.unsandbox = [&asked](const PackSummary &) { ++asked; return Answer::No; };
        QCOMPARE(setPackSandbox("io.example.off", false, packs, trust, ask).error().code, QString("cancelled"));
        QCOMPARE(asked, 1);
        QVERIFY(!trust.isUnsandboxed("io.example.off", "1.0.0"));
        QCOMPARE(setPackSandbox("io.example.off", false, packs, trust, PackPrompts{}).error().code, QString("needs_confirmation")); // no person
        ask.unsandbox = [](const PackSummary &) { return Answer::Yes; };
        QVERIFY(setPackSandbox("io.example.off", false, packs, trust, ask).ok());
        QVERIFY(trust.isUnsandboxed("io.example.off", "1.0.0"));
        QVERIFY(setPackSandbox("io.example.off", true, packs, trust, PackPrompts{}).ok()); // on again: no question
        QVERIFY(!trust.isUnsandboxed("io.example.off", "1.0.0"));
    }
};

QTEST_GUILESS_MAIN(TestSandbox)
#include "test_sandbox.moc"
