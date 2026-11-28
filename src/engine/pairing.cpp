#include "engine/pairing.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>

#include "engine/providers_file.h"
#include "engine/remote_consent.h"

namespace fugue {

namespace {

Error problem(const QString &code, const QString &message, const QString &hint = {}) { return makeError(code, message, hint); }

Error warning(const QString &message, const QString &hint = {}) {
    Error error = makeError(QStringLiteral("usage"), message, hint);
    error.severity = Error::Severity::Warning;
    return error;
}

// The last few lines of what a command said, for a message.
QString tail(const QString &text, int lines = 6) {
    QStringList all = text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    if (all.size() > lines)
        all = all.mid(all.size() - lines);
    return all.join(QLatin1Char('\n'));
}

// A folder the unit file and sh can carry as they are.
bool plainPath(const QString &path) {
    static const QRegularExpression ok(QStringLiteral("^/[A-Za-z0-9._+@,=/-]*$"));
    return ok.match(path).hasMatch();
}

QString cleanPath(QString path) {
    while (path.size() > 1 && path.endsWith(QLatin1Char('/')))
        path.chop(1);
    return path;
}

// `~/x` is the host's home; the rest must be absolute.
QString expandRoot(const QString &root, const QString &home) {
    if (root == QLatin1String("~"))
        return cleanPath(home);
    if (root.startsWith(QLatin1String("~/")))
        return cleanPath(home + root.mid(1));
    return cleanPath(root);
}

bool under(const QString &path, const QString &root) { return path == root || path.startsWith(root + QLatin1Char('/')); }

bool underAny(const QString &path, const QStringList &roots) {
    return std::any_of(roots.cbegin(), roots.cend(), [&](const QString &root) { return under(path, root); });
}

struct Paths {
    QString lib, bin, unit, key, build;
};

Paths pathsFor(const RemoteState &state, const QString &backend) {
    Paths paths;
    paths.lib = state.home + QStringLiteral("/.local/lib/fugue");
    paths.bin = paths.lib + QStringLiteral("/fugue-helper-") + backend;
    paths.unit = state.home + QStringLiteral("/.config/systemd/user/fugue-helper.service");
    paths.key = !state.unitKeyFile.isEmpty() ? state.unitKeyFile : state.home + QStringLiteral("/.config/fugue/helper.key");
    paths.build = state.home + QStringLiteral("/.cache/fugue-pair/build");
    return paths;
}

QString dirOf(const QString &path) { return path.left(path.lastIndexOf(QLatin1Char('/'))); }

PairStep remote(const QString &title, const QString &command, bool changes = true) {
    PairStep step;
    step.title = title;
    step.command = command;
    step.changes = changes;
    return step;
}

// Puts the binary at `bin` (the new one first beside it, then one rename) and keeps the one it replaces as `bin.prev`.
QString installBinary(const QString &source, const QString &bin) {
    const QString quotedBin = shellQuote(bin);
    return QStringLiteral("cp %1 %2.new && chmod 755 %2.new\n"
                          "if [ -e %2 ]; then ln -f %2 %2.prev; fi\n"
                          "mv -f %2.new %2")
        .arg(shellQuote(source), quotedBin);
}

// The bundled libraries of a CUDA tarball sit beside the binary (its rpath is $ORIGIN/lib).
QString installLibs(const QString &from, const QString &lib) {
    const QString to = shellQuote(lib + QStringLiteral("/lib"));
    return QStringLiteral("if [ -d %1 ]; then\n"
                          "  rm -rf %2.new %2.prev && cp -r %1 %2.new\n"
                          "  if [ -d %2 ]; then mv %2 %2.prev; fi\n"
                          "  mv %2.new %2\n"
                          "fi")
        .arg(shellQuote(from), to);
}

QString releaseInstallScript(const PairOptions &options, const QString &asset, const Paths &paths, const QString &backend) {
    const QString base = options.releaseBase;
    const QString quotedAsset = shellQuote(asset);
    QString script;
    script += QStringLiteral("set -e\n"
                             "d=$(mktemp -d \"${TMPDIR:-/tmp}/fugue-pair.XXXXXX\")\n"
                             "trap 'rm -rf \"$d\"' EXIT\n"
                             "cd \"$d\"\n");
    script += QStringLiteral("curl -fsSL -o SHA256SUMS %1\n").arg(shellQuote(base + QStringLiteral("/SHA256SUMS")));
    script += QStringLiteral("curl -fsSL -o %1 %2\n").arg(quotedAsset, shellQuote(base + QStringLiteral("/") + asset));
    script += QStringLiteral("want=$(awk -v n=%1 '{ f = $2; sub(/^\\*/, \"\", f); if (f == n) { print $1; exit } }' SHA256SUMS)\n").arg(quotedAsset);
    script += QStringLiteral("[ -n \"$want\" ] || { echo \"SHA256SUMS has no line for %1\" >&2; exit 3; }\n").arg(asset);
    script += QStringLiteral("got=$(sha256sum %1 | cut -d' ' -f1)\n").arg(quotedAsset);
    script += QStringLiteral("[ \"$want\" = \"$got\" ] || { echo \"sha256 of %1 is $got, SHA256SUMS says $want\" >&2; exit 4; }\n").arg(asset);
    script += QStringLiteral("mkdir x && tar --zstd -xf %1 -C x --strip-components=1\n").arg(quotedAsset);
    script += QStringLiteral("[ -f x/fugue-helper-%1 ] || { echo \"%2 holds no fugue-helper-%1\" >&2; exit 5; }\n").arg(backend, asset);
    script += installLibs(QStringLiteral("x/lib"), paths.lib) + QLatin1Char('\n');
    script += installBinary(QStringLiteral("x/fugue-helper-") + backend, paths.bin);
    return script;
}

} // namespace

QString shellQuote(const QString &text) {
    QString quoted = text;
    quoted.replace(QLatin1Char('\''), QStringLiteral("'\\''"));
    return QLatin1Char('\'') + quoted + QLatin1Char('\'');
}

bool bindableAddress(const QString &address) {
    const QString trimmed = address.trimmed();
    if (trimmed.isEmpty() || trimmed == QLatin1String("0.0.0.0") || trimmed == QLatin1String("::") || trimmed == QLatin1String("[::]"))
        return false;
    static const QRegularExpression plain(QStringLiteral("^[A-Za-z0-9.:_-]+$"));
    return plain.match(trimmed).hasMatch();
}

QString shortHostName(const QString &host) {
    QString name = host.mid(host.lastIndexOf(QLatin1Char('@')) + 1);
    static const QRegularExpression address(QStringLiteral("^[0-9.]+$"));
    if (name.contains(QLatin1Char(':')) || address.match(name).hasMatch())
        return name;
    return name.left(name.indexOf(QLatin1Char('.')) < 0 ? name.size() : name.indexOf(QLatin1Char('.')));
}

QString pairUnitText(const QString &binary, const QString &listen, int port, const QStringList &models, const QString &keyFile) {
    return QStringLiteral("# Written by `fugue pair` (helper/README.md, Pairing). Run it again to update; edit with care.\n"
                          "[Unit]\n"
                          "Description=Fugue helper (stable-diffusion.cpp stages over HTTP)\n"
                          "After=network-online.target tailscaled.service\n"
                          "Wants=network-online.target\n"
                          "\n"
                          "[Service]\n"
                          "ExecStart=%1 --serve-http --listen %2 --port %3 --key-file %4 --models %5\n"
                          "Restart=on-failure\n"
                          "RestartSec=5\n"
                          "\n"
                          "[Install]\n"
                          "WantedBy=default.target\n")
        .arg(binary, listen, QString::number(port), keyFile, models.join(QLatin1Char(':')));
}

QString releaseAssetFor(const RemoteState &state, QString *why) {
    if (state.os == QLatin1String("Linux") && state.nvidia && (state.arch == QLatin1String("aarch64") || state.arch == QLatin1String("x86_64")))
        return QStringLiteral("fugue-helper-cuda-%1-linux.tar.zst").arg(state.arch);
    if (why)
        *why = QStringLiteral("A release has the CUDA helper for aarch64 (a DGX Spark) and for x86_64, both for a host with an NVIDIA GPU; "
                              "this host is %1 %2, %3. Build there with --build instead.")
                   .arg(state.os.isEmpty() ? QStringLiteral("(unknown OS)") : state.os, state.arch.isEmpty() ? QStringLiteral("(unknown arch)") : state.arch,
                        state.nvidia ? state.gpu : QStringLiteral("no NVIDIA GPU"));
    return {};
}

UnitExec parseUnitExec(const QString &unitText, const QString &home) {
    UnitExec exec;
    for (const QString &raw : unitText.split(QLatin1Char('\n'))) {
        const QString line = raw.trimmed();
        if (!line.startsWith(QLatin1String("ExecStart=")))
            continue;
        QStringList tokens;
        QString current;
        bool quoted = false;
        for (const QChar c : line.mid(10)) {
            if (c == QLatin1Char('"')) {
                quoted = !quoted;
            } else if (c.isSpace() && !quoted) {
                if (!current.isEmpty())
                    tokens << current;
                current.clear();
            } else {
                current += c;
            }
        }
        if (!current.isEmpty())
            tokens << current;
        for (QString &token : tokens)
            token.replace(QStringLiteral("%h"), home);
        if (tokens.isEmpty())
            return exec;
        exec.binary = tokens.first();
        const QString leaf = QFileInfo(exec.binary).fileName();
        if (leaf.startsWith(QLatin1String("fugue-helper-")))
            exec.backend = leaf.mid(13);
        for (int i = 1; i + 1 < tokens.size(); ++i) {
            if (tokens.at(i) == QLatin1String("--listen"))
                exec.listen = tokens.at(i + 1);
            else if (tokens.at(i) == QLatin1String("--port"))
                exec.port = tokens.at(i + 1).toInt();
            else if (tokens.at(i) == QLatin1String("--key-file"))
                exec.keyFile = tokens.at(i + 1);
            else if (tokens.at(i) == QLatin1String("--models"))
                exec.models = tokens.at(i + 1).split(QLatin1Char(':'), Qt::SkipEmptyParts);
        }
        return exec;
    }
    return exec;
}

QString detectionScript() {
    return QStringLiteral(
        "echo \"home=$HOME\"\n"
        "echo \"arch=$(uname -m)\"\n"
        "echo \"os=$(uname -s)\"\n"
        "if command -v nvidia-smi >/dev/null 2>&1; then\n"
        "  g=$(nvidia-smi --query-gpu=name --format=csv,noheader 2>/dev/null | head -n 1)\n"
        "  if [ -n \"$g\" ]; then echo nvidia=1; echo \"gpu=$g\"; fi\n"
        "  c=$(nvidia-smi 2>/dev/null | sed -n 's/.*CUDA Version: *\\([0-9][0-9.]*\\).*/\\1/p' | head -n 1)\n"
        "  if [ -n \"$c\" ]; then echo \"cuda=$c\"; fi\n"
        "fi\n"
        "if command -v nvcc >/dev/null 2>&1 || [ -x /usr/local/cuda/bin/nvcc ]; then echo nvcc=1; fi\n"
        "if command -v tailscale >/dev/null 2>&1; then\n"
        "  t=$(tailscale ip -4 2>/dev/null | head -n 1)\n"
        "  if [ -n \"$t\" ]; then echo \"tailnet=$t\"; fi\n"
        "fi\n"
        "if systemctl --user show-environment >/dev/null 2>&1; then echo systemd=1; fi\n"
        "l=$(loginctl show-user \"$(id -un)\" -p Linger 2>/dev/null)\n"
        "if [ \"$l\" = Linger=yes ]; then echo linger=1; fi\n"
        "for t in curl zstd tar; do if command -v $t >/dev/null 2>&1; then echo \"$t=1\"; fi; done\n"
        "if [ -f \"$HOME/.config/fugue/helper.key\" ]; then echo key=1; fi\n"
        "for d in \"$HOME/ComfyUI/models\" \"$HOME/fugue-models\" \"$HOME/.local/share/omarchy/agent-local/models\"; do\n"
        "  if [ -d \"$d\" ]; then echo \"candidate=$d\"; fi\n"
        "done\n"
        "for b in cuda vulkan cpu; do if [ -x \"$HOME/.local/lib/fugue/fugue-helper-$b\" ]; then echo \"installed=$b\"; fi; done\n"
        "u=\"$HOME/.config/systemd/user/fugue-helper.service\"\n"
        "if [ -f \"$u\" ]; then echo unit_begin; cat \"$u\"; echo; echo unit_end; fi\n");
}

QString linkScanScript(const QStringList &roots) {
    QStringList quoted;
    for (const QString &root : roots)
        quoted << shellQuote(root);
    return QStringLiteral("for r in %1; do\n"
                          "  [ -d \"$r\" ] || continue\n"
                          "  printf 'root\\t%s\\t%s\\n' \"$r\" \"$(readlink -f \"$r\")\"\n"
                          "  find \"$r\" -type l 2>/dev/null | while IFS= read -r l; do\n"
                          "    t=$(readlink -f \"$l\" 2>/dev/null) || continue\n"
                          "    [ -n \"$t\" ] || continue\n"
                          "    if [ -d \"$t\" ]; then k=dir; else k=file; fi\n"
                          "    printf 'link\\t%s\\t%s\\t%s\\n' \"$l\" \"$t\" \"$k\"\n"
                          "  done\n"
                          "done\n")
        .arg(quoted.join(QLatin1Char(' ')));
}

RemoteState parseDetection(const QString &text) {
    RemoteState state;
    bool inUnit = false;
    for (const QString &line : text.split(QLatin1Char('\n'))) {
        if (inUnit) {
            if (line == QLatin1String("unit_end")) {
                inUnit = false;
            } else {
                state.unitText += line + QLatin1Char('\n');
            }
            continue;
        }
        if (line == QLatin1String("unit_begin")) {
            inUnit = true;
            state.hasUnit = true;
            continue;
        }
        const int equals = line.indexOf(QLatin1Char('='));
        if (equals <= 0)
            continue;
        const QString key = line.left(equals);
        const QString value = line.mid(equals + 1).trimmed();
        if (key == QLatin1String("home")) state.home = value;
        else if (key == QLatin1String("arch")) state.arch = value;
        else if (key == QLatin1String("os")) state.os = value;
        else if (key == QLatin1String("nvidia")) state.nvidia = value == QLatin1String("1");
        else if (key == QLatin1String("gpu")) state.gpu = value;
        else if (key == QLatin1String("cuda")) state.cudaVersion = value;
        else if (key == QLatin1String("nvcc")) state.nvcc = value == QLatin1String("1");
        else if (key == QLatin1String("tailnet")) state.tailnetIp = value;
        else if (key == QLatin1String("systemd")) state.systemdUser = value == QLatin1String("1");
        else if (key == QLatin1String("linger")) state.linger = value == QLatin1String("1");
        else if (key == QLatin1String("curl")) state.curl = value == QLatin1String("1");
        else if (key == QLatin1String("zstd")) state.zstd = value == QLatin1String("1");
        else if (key == QLatin1String("tar")) state.tar = value == QLatin1String("1");
        else if (key == QLatin1String("key")) state.keyExists = value == QLatin1String("1");
        else if (key == QLatin1String("candidate")) state.candidateFolders << value;
        else if (key == QLatin1String("installed")) state.installed << value;
    }
    if (state.hasUnit) {
        const UnitExec exec = parseUnitExec(state.unitText, state.home);
        state.unitBackend = exec.backend;
        state.unitListen = exec.listen;
        state.unitPort = exec.port;
        state.unitKeyFile = exec.keyFile;
        state.unitModels = exec.models;
    }
    return state;
}

QStringList rootsToScan(const QStringList &named, const RemoteState &state) {
    QStringList roots;
    for (const QString &root : !named.isEmpty() ? named : state.unitModels) {
        const QString expanded = expandRoot(root, state.home);
        if (plainPath(expanded) && !roots.contains(expanded))
            roots << expanded;
    }
    return roots;
}

Result<RemoteState> detectRemote(RemoteShell &shell, const QStringList &namedRoots, const std::function<void(const QString &)> &shown) {
    const QString script = detectionScript();
    if (shown)
        shown(script);
    const RemoteResult first = shell.run(script, {}, {});
    if (first.exitCode != 0 || first.out.isEmpty()) {
        const bool ssh = first.exitCode < 0 || first.exitCode == 255;
        return Result<RemoteState>(problem(QStringLiteral("provider_unreachable"),
                                           ssh ? QStringLiteral("ssh could not run a command on the host.") : QStringLiteral("The host's answer to the first check was not usable."),
                                           (first.err.isEmpty() ? QString() : tail(first.err) + QLatin1Char('\n')) +
                                               QStringLiteral("Check that `ssh <host>` works without a password (BatchMode: keys or an agent).")));
    }
    RemoteState state = parseDetection(QString::fromUtf8(first.out));
    if (state.home.isEmpty() || !state.home.startsWith(QLatin1Char('/')))
        return Result<RemoteState>(problem(QStringLiteral("provider_unreachable"), QStringLiteral("The host did not say where its home folder is.")));
    const QStringList roots = rootsToScan(namedRoots, state);
    if (roots.isEmpty())
        return Result<RemoteState>(state);
    const QString scan = linkScanScript(roots);
    if (shown)
        shown(scan);
    const RemoteResult second = shell.run(scan, {}, {});
    state.scannedRoots = roots;
    if (second.exitCode != 0)
        return Result<RemoteState>(state); // the scan is a courtesy: a failing one warns of nothing
    QStringList realRoots;
    QList<QStringList> links;
    for (const QString &line : QString::fromUtf8(second.out).split(QLatin1Char('\n'))) {
        const QStringList fields = line.split(QLatin1Char('\t'));
        if (fields.value(0) == QLatin1String("root") && fields.size() >= 3) {
            realRoots << cleanPath(fields.at(2).isEmpty() ? fields.at(1) : fields.at(2));
            realRoots << fields.at(1);
        } else if (fields.value(0) == QLatin1String("link") && fields.size() >= 4) {
            links << fields;
        }
    }
    for (const QStringList &link : std::as_const(links)) {
        const QString target = cleanPath(link.at(2));
        if (underAny(target, realRoots))
            continue;
        const QString folder = link.at(3) == QLatin1String("dir") ? target : dirOf(target);
        state.outsideLinks.append({link.at(1), folder.isEmpty() ? QStringLiteral("/") : folder});
    }
    return Result<RemoteState>(state);
}

PairPlan planPairing(const PairOptions &options, const RemoteState &state) {
    PairPlan plan;
    const QString name = options.name.isEmpty() ? shortHostName(options.host) : options.name;
    plan.provider.name = name;
    plan.provider.type = QStringLiteral("fugue-helper");
    if (name.isEmpty()) {
        plan.problems << problem(QStringLiteral("usage"), QStringLiteral("There is no name for the provider."), QStringLiteral("Give one with --name."));
        return plan;
    }
    if (state.home.isEmpty() || !plainPath(state.home)) {
        plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host's home folder (%1) has characters the helper's unit cannot carry.").arg(state.home));
        return plan;
    }
    const QString backend = QStringLiteral("cuda"); // the only backend a release asset or --build gives a paired host
    const Paths paths = pathsFor(state, backend);

    if (options.remove) {
        plan.mode = QStringLiteral("remove");
        plan.backend = state.unitBackend;
        const bool onHost = state.hasUnit || !state.installed.isEmpty();
        if (onHost && state.hasUnit && !state.systemdUser) {
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host has a helper unit but `systemctl --user` does not work there, so it cannot be stopped."),
                                     QStringLiteral("Log in on the host once (or enable lingering) and run it again."));
            return plan;
        }
        if (state.hasUnit) {
            plan.steps << remote(QStringLiteral("Stop and disable the helper"), QStringLiteral("systemctl --user disable --now fugue-helper.service"));
            plan.steps << remote(QStringLiteral("Remove the unit"), QStringLiteral("rm -f %1 && systemctl --user daemon-reload").arg(shellQuote(paths.unit)));
        }
        if (!state.installed.isEmpty()) {
            QStringList files;
            for (const QString &each : state.installed)
                files << shellQuote(paths.lib + QStringLiteral("/fugue-helper-") + each) << shellQuote(paths.lib + QStringLiteral("/fugue-helper-") + each + QStringLiteral(".prev"));
            plan.steps << remote(QStringLiteral("Remove the helper program"),
                                 QStringLiteral("rm -f %1 && rm -rf %2 %3 && rmdir %4 2>/dev/null || true")
                                     .arg(files.join(QLatin1Char(' ')), shellQuote(paths.lib + QStringLiteral("/lib")), shellQuote(paths.lib + QStringLiteral("/lib.prev")),
                                          shellQuote(paths.lib)));
        }
        if (options.forgetKey && state.keyExists)
            plan.steps << remote(QStringLiteral("Remove the key file"), QStringLiteral("rm -f %1").arg(shellQuote(paths.key)));
        else if (state.keyExists)
            plan.problems << warning(QStringLiteral("The key file on the host is kept (%1).").arg(paths.key), QStringLiteral("--forget-key removes it too."));
        PairStep local;
        local.kind = PairStep::Kind::RemoveProvider;
        local.title = QStringLiteral("Remove the provider \"%1\" here").arg(name);
        plan.steps << local;
        return plan;
    }

    plan.mode = state.hasUnit ? QStringLiteral("upgrade") : QStringLiteral("install");
    plan.backend = backend;
    if (!state.os.isEmpty() && state.os != QLatin1String("Linux"))
        plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host runs %1; the helper needs Linux.").arg(state.os));
    if (!state.systemdUser)
        plan.problems << problem(QStringLiteral("usage"), QStringLiteral("`systemctl --user` does not work on the host, so it cannot run the helper as a user service."),
                                 QStringLiteral("Log in on the host once so that a user session exists, then run `fugue pair` again."));

    // Where it listens: an address named, else the tailnet's, else the one the unit has now; never every interface.
    QString listen;
    if (!options.listen.isEmpty()) {
        if (!bindableAddress(options.listen))
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("%1 cannot be the helper's address: it would listen on every interface.").arg(options.listen),
                                     QStringLiteral("Use the host's tailnet address (`tailscale ip -4`)."));
        listen = options.listen;
    } else if (!state.tailnetIp.isEmpty()) {
        if (!bindableAddress(state.tailnetIp))
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("`tailscale ip -4` on the host answered %1, which is not an address the helper may bind.").arg(state.tailnetIp));
        listen = state.tailnetIp;
    } else if (bindableAddress(state.unitListen)) {
        listen = state.unitListen;
    } else {
        plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host has no tailnet address (`tailscale ip -4` gave none), and the helper must not listen on every interface."),
                                 QStringLiteral("Join the host to your tailnet, or name the address to bind with --listen <address>."));
    }
    const int port = options.port > 0 ? options.port : state.unitPort > 0 ? state.unitPort : kPairDefaultPort;
    if (port < 1 || port > 65535)
        plan.problems << problem(QStringLiteral("usage"), QStringLiteral("%1 is not a port.").arg(port));

    // The program.
    QString asset;
    if (options.source == PairOptions::Source::Release) {
        QString why;
        asset = releaseAssetFor(state, &why);
        if (asset.isEmpty())
            plan.problems << problem(QStringLiteral("usage"), why);
        else if (options.releaseBase.isEmpty())
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("There is no release to take the helper from."));
        for (const QString &tool : {QStringLiteral("curl"), QStringLiteral("zstd"), QStringLiteral("tar")}) {
            const bool have = tool == QLatin1String("curl") ? state.curl : tool == QLatin1String("zstd") ? state.zstd : state.tar;
            if (!have)
                plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host has no `%1`, which installing a release asset needs.").arg(tool));
        }
    } else {
        if (!state.nvidia)
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host has no NVIDIA GPU (nvidia-smi answers nothing); --build makes the CUDA helper."));
        else if (!state.nvcc)
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host has no CUDA toolkit (nvcc), which building the helper needs."), QStringLiteral("Install it there, or use --from-release."));
        if (options.sourceRoot.isEmpty())
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("--build needs the helper's sources, and this Fugue is not running from a checkout."), QStringLiteral("Use --from-release."));
        if (!state.tar)
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host has no `tar`."));
    }
    plan.asset = asset;

    // The model folders.
    QStringList roots;
    if (!options.models.isEmpty()) {
        for (const QString &root : options.models) {
            const QString expanded = expandRoot(root, state.home);
            if (!expanded.startsWith(QLatin1Char('/')) || !plainPath(expanded) || expanded == QLatin1String("/"))
                plan.problems << problem(QStringLiteral("usage"), QStringLiteral("\"%1\" cannot be a model folder: use an absolute path (or ~/...) of letters, digits and . _ + - @ , = /.").arg(root));
            else if (!roots.contains(expanded))
                roots << expanded;
        }
    } else if (!state.unitModels.isEmpty()) {
        roots = state.unitModels;
    } else if (!state.candidateFolders.isEmpty()) {
        plan.needsModels = true;
        plan.candidates = state.candidateFolders;
    } else {
        plan.problems << problem(QStringLiteral("usage"), QStringLiteral("No model folder is known on the host and none was found at the usual places."),
                                 QStringLiteral("Name them with --models <dir>[:<dir>...]."));
    }
    for (const QPair<QString, QString> &link : state.outsideLinks)
        if (!underAny(link.second, roots) && !plan.linkTargets.contains(link.second))
            plan.linkTargets << link.second;
    if (options.addLinkTargets) {
        for (const QString &target : std::as_const(plan.linkTargets))
            if (plainPath(target))
                roots << target;
            else
                plan.problems << warning(QStringLiteral("%1 is not added: its name has characters the unit cannot carry.").arg(target));
        plan.linkTargets.clear();
    } else if (!plan.linkTargets.isEmpty() && !roots.isEmpty()) {
        plan.problems << warning(QStringLiteral("%1 link(s) under the model folders lead outside them; the helper refuses them: %2.")
                                     .arg(state.outsideLinks.size()).arg(plan.linkTargets.join(QStringLiteral(", "))),
                                 QStringLiteral("Add those folders to --models to serve them."));
    }
    plan.roots = roots;

    if (hasErrors(plan.problems) || plan.needsModels)
        return plan;

    plan.unitText = pairUnitText(paths.bin, listen, port, roots, paths.key);
    const QString address = listen.contains(QLatin1Char(':')) ? QStringLiteral("[%1]").arg(listen) : listen;
    plan.provider.address = QStringLiteral("http://%1:%2").arg(address).arg(port);

    plan.steps << remote(QStringLiteral("Make the folders"),
                         QStringLiteral("mkdir -p %1 %2 && (umask 077 && mkdir -p %3)").arg(shellQuote(paths.lib), shellQuote(dirOf(paths.unit)), shellQuote(dirOf(paths.key))));
    if (options.source == PairOptions::Source::Release) {
        PairStep install = remote(QStringLiteral("Download %1, check its sha256 and install it").arg(asset), releaseInstallScript(options, asset, paths, backend));
        install.showOutput = true;
        plan.steps << install;
    } else {
        PairStep upload = remote(QStringLiteral("Copy helper/ and bin/build-helper to the host"),
                                 QStringLiteral("rm -rf %1/helper %1/bin && mkdir -p %1 && tar -xf - -C %1").arg(shellQuote(paths.build)));
        upload.localStdinArgv = {QStringLiteral("tar"), QStringLiteral("-cf"), QStringLiteral("-"), QStringLiteral("--exclude=helper/build*"), QStringLiteral("helper"), QStringLiteral("bin/build-helper")};
        upload.localStdinDir = options.sourceRoot;
        upload.stdinNote = QStringLiteral("helper/ and bin/build-helper as a tar");
        plan.steps << upload;
        PairStep build = remote(QStringLiteral("Build the CUDA helper (it can take an hour the first time)"),
                                QStringLiteral("cd %1 && %2bin/build-helper cuda").arg(shellQuote(paths.build), options.jobsNice ? QStringLiteral("nice -n 15 ") : QString()));
        build.showOutput = true;
        plan.steps << build;
        plan.steps << remote(QStringLiteral("Install the helper"),
                             QStringLiteral("set -e\n") + installBinary(paths.build + QStringLiteral("/build-helper-cuda/fugue-helper-cuda"), paths.bin));
    }
    plan.steps << remote(QStringLiteral("Make a key if the host has none"),
                         QStringLiteral("if [ -s %1 ]; then echo 'the key file is there'; else\n"
                                        "  (umask 077 && head -c 32 /dev/urandom | od -An -vtx1 | tr -d ' \\n' > %1.new) && mv -f %1.new %1\n"
                                        "fi\n"
                                        "chmod 600 %1")
                             .arg(shellQuote(paths.key)));
    PairStep readKey;
    readKey.kind = PairStep::Kind::ReadKey;
    readKey.title = QStringLiteral("Read the key back (it is not shown)");
    readKey.command = QStringLiteral("cat %1").arg(shellQuote(paths.key));
    readKey.changes = false;
    plan.steps << readKey;
    PairStep unit = remote(QStringLiteral("Write the unit"), QStringLiteral("cat > %1.new && mv -f %1.new %1").arg(shellQuote(paths.unit)));
    unit.stdinBytes = plan.unitText.toUtf8();
    unit.stdinNote = QStringLiteral("the unit file (%1 lines)").arg(plan.unitText.count(QLatin1Char('\n')));
    plan.steps << unit;
    if (options.enableLinger && !state.linger)
        plan.steps << remote(QStringLiteral("Let the helper run without a login session"), QStringLiteral("loginctl enable-linger \"$(id -un)\""));
    plan.steps << remote(QStringLiteral("Enable and start the helper"),
                         QStringLiteral("systemctl --user daemon-reload && systemctl --user enable fugue-helper.service && systemctl --user restart fugue-helper.service\n"
                                        "for i in 1 2 3 4 5 6; do systemctl --user is-active --quiet fugue-helper.service && break; sleep 1; done\n"
                                        "if ! systemctl --user is-active --quiet fugue-helper.service; then\n"
                                        "  journalctl --user -u fugue-helper.service -n 15 --no-pager >&2 || true\n"
                                        "  echo 'fugue-helper.service is not running' >&2\n"
                                        "  exit 1\n"
                                        "fi"));
    PairStep save;
    save.kind = PairStep::Kind::SaveProvider;
    save.title = QStringLiteral("Add or update the provider \"%1\" here (%2)").arg(name, plan.provider.address);
    plan.steps << save;
    return plan;
}

// --- ssh -------------------------------------------------------------------------------------------

SshShell::SshShell(QString host, std::function<bool()> cancelled) : m_host(std::move(host)), m_cancelled(std::move(cancelled)) {}

bool SshShell::validHost(const QString &host) {
    static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9_][A-Za-z0-9._@:%-]*$"));
    return ok.match(host).hasMatch();
}

QStringList SshShell::arguments(const QString &command) const {
    return {QStringLiteral("-o"), QStringLiteral("BatchMode=yes"), QStringLiteral("-o"), QStringLiteral("ConnectTimeout=15"),
            QStringLiteral("-o"), QStringLiteral("ServerAliveInterval=30"), QStringLiteral("--"), m_host, QStringLiteral("sh -c ") + shellQuote(command)};
}

namespace {

// Feeds bytes to `line` a complete line at a time.
struct LineSplitter {
    QByteArray pending;
    const std::function<void(const QString &)> *sink;
    void feed(const QByteArray &bytes) {
        pending += bytes;
        int newline;
        while ((newline = pending.indexOf('\n')) >= 0) {
            if (sink && *sink)
                (*sink)(QString::fromUtf8(pending.left(newline)));
            pending.remove(0, newline + 1);
        }
    }
    void finish() {
        if (!pending.isEmpty() && sink && *sink)
            (*sink)(QString::fromUtf8(pending));
        pending.clear();
    }
};

} // namespace

RemoteResult SshShell::run(const QString &command, const QByteArray &stdinBytes, const std::function<void(const QString &)> &line) {
    RemoteResult result;
    QProcess process;
    process.start(QStringLiteral("ssh"), arguments(command));
    if (!process.waitForStarted(10000)) {
        result.exitCode = -1;
        result.err = QStringLiteral("ssh could not be started: %1").arg(process.errorString());
        return result;
    }
    LineSplitter outLines{{}, &line};
    LineSplitter errLines{{}, &line};
    QByteArray errAll;
    const auto drain = [&] {
        const QByteArray out = process.readAllStandardOutput();
        result.out += out;
        outLines.feed(out);
        const QByteArray err = process.readAllStandardError();
        errAll += err;
        errLines.feed(err);
    };
    qint64 sent = 0;
    while (process.state() != QProcess::NotRunning) {
        if (m_cancelled && m_cancelled()) {
            process.kill();
            process.waitForFinished(2000);
            result.exitCode = -1;
            result.err = QStringLiteral("stopped");
            return result;
        }
        if (sent < stdinBytes.size()) {
            sent += process.write(stdinBytes.mid(sent, 65536));
            process.waitForBytesWritten(50);
        } else if (process.isWritable()) {
            process.closeWriteChannel();
        }
        process.waitForReadyRead(50);
        drain();
    }
    drain();
    outLines.finish();
    errLines.finish();
    result.exitCode = process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -1;
    result.err = QString::fromUtf8(errAll);
    return result;
}

// --- running -----------------------------------------------------------------------------------------

namespace {

Error stepFailed(const PairStep &step, const RemoteResult &result) {
    const bool ssh = result.exitCode < 0 || result.exitCode == 255;
    QString message = QStringLiteral("\"%1\" failed on the host (exit %2).").arg(step.title).arg(result.exitCode);
    if (step.kind != PairStep::Kind::ReadKey && !result.err.trimmed().isEmpty())
        message += QLatin1Char('\n') + tail(result.err);
    return problem(ssh ? QStringLiteral("provider_unreachable") : QStringLiteral("setup_failed"), message,
                   QStringLiteral("Nothing before this step is undone; run the same command again to continue, or add --remove to take it all away."));
}

Result<QList<ProviderInstance>> loadForWrite(const QString &path) {
    if (!QFileInfo::exists(path))
        if (const QString why = pairedHostsProblem(); !why.isEmpty())
            return Result<QList<ProviderInstance>>(problem(QStringLiteral("invalid_document"), QStringLiteral("Nothing was saved: your paired hosts cannot be read now (%1).").arg(why),
                                                          QStringLiteral("Try again in a moment.")));
    return loadProviderInstances(path);
}

} // namespace

PairOutcome runPairing(const PairPlan &plan, RemoteShell &shell, const QString &providersPath, const PairCallbacks &callbacks) {
    PairOutcome outcome;
    if (!plan.ok()) {
        outcome.errors = plan.problems;
        return outcome;
    }
    ProviderInstance provider = plan.provider;
    QString key;
    for (int index = 0; index < plan.steps.size(); ++index) {
        const PairStep &step = plan.steps.at(index);
        if (callbacks.cancelled && callbacks.cancelled()) {
            outcome.errors << problem(QStringLiteral("cancelled"), QStringLiteral("Stopped before \"%1\".").arg(step.title),
                                      QStringLiteral("Run the same command again to continue."));
            return outcome;
        }
        if (callbacks.stepStarted)
            callbacks.stepStarted(index, step);
        bool ok = true;
        switch (step.kind) {
        case PairStep::Kind::Remote:
        case PairStep::Kind::ReadKey: {
            QByteArray stdinBytes = step.stdinBytes;
            if (!step.localStdinArgv.isEmpty()) {
                QProcess local;
                local.setWorkingDirectory(step.localStdinDir);
                local.start(step.localStdinArgv.first(), step.localStdinArgv.mid(1));
                if (!local.waitForFinished(-1) || local.exitCode() != 0) {
                    outcome.errors << problem(QStringLiteral("setup_failed"), QStringLiteral("\"%1\" failed here: %2").arg(step.title, tail(QString::fromUtf8(local.readAllStandardError()))));
                    ok = false;
                    break;
                }
                stdinBytes = local.readAllStandardOutput();
            }
            // The key's own step must not hand what it reads to anything that shows lines.
            const RemoteResult result = shell.run(step.command, stdinBytes, step.kind == PairStep::Kind::ReadKey ? std::function<void(const QString &)>() : callbacks.line);
            if (result.exitCode != 0) {
                outcome.errors << stepFailed(step, result);
                ok = false;
            } else if (step.kind == PairStep::Kind::ReadKey) {
                key = QString::fromUtf8(result.out).trimmed();
                if (key.size() < 16 || key.contains(QLatin1Char('\n'))) {
                    outcome.errors << problem(QStringLiteral("setup_failed"), QStringLiteral("The key file on the host does not hold a key (it should be one line of hex)."));
                    ok = false;
                }
            }
            break;
        }
        case PairStep::Kind::SaveProvider:
        case PairStep::Kind::RemoveProvider: {
            Result<QList<ProviderInstance>> loaded = loadForWrite(providersPath);
            if (!loaded) {
                outcome.errors << loaded.errors();
                ok = false;
                break;
            }
            QList<ProviderInstance> instances = loaded.value();
            const auto same = [&](const ProviderInstance &each) { return each.name == provider.name; };
            const auto found = std::find_if(instances.begin(), instances.end(), same);
            if (step.kind == PairStep::Kind::SaveProvider) {
                provider.key = key;
                if (found != instances.end() && found->type != provider.type) {
                    outcome.errors << problem(QStringLiteral("invalid_document"), QStringLiteral("A provider named \"%1\" exists and is a %2, not a fugue-helper.").arg(provider.name, found->type),
                                              QStringLiteral("Pick another name with --name."));
                    ok = false;
                    break;
                }
                if (found != instances.end()) {
                    ProviderInstance updated = *found;
                    updated.address = provider.address;
                    updated.key = provider.key;
                    updated.enabled = true;
                    *found = updated;
                    provider = updated;
                } else {
                    instances.append(provider);
                }
            } else {
                if (found == instances.end())
                    break; // nothing here to remove
                if (found->type != QLatin1String("fugue-helper")) {
                    outcome.errors << problem(QStringLiteral("invalid_document"), QStringLiteral("\"%1\" is a %2, not a fugue-helper, so it is left alone.").arg(provider.name, found->type));
                    ok = false;
                    break;
                }
                instances.erase(found);
                outcome.removed = true;
            }
            const Errors saved = saveProviderInstances(providersPath, instances);
            if (!saved.isEmpty()) {
                outcome.errors << saved;
                ok = false;
                break;
            }
            RemoteConsent().prune(instances);
            break;
        }
        }
        if (callbacks.stepDone)
            callbacks.stepDone(index, step, ok);
        if (!ok)
            return outcome;
        ++outcome.stepsDone;
    }
    outcome.ok = true;
    outcome.provider = outcome.removed ? ProviderInstance() : provider;
    return outcome;
}

} // namespace fugue
