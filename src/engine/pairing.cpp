#include "engine/pairing.h"

#include "engine/download_progress.h"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QCryptographicHash>
#include <QHostAddress>
#include <QLockFile>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QSysInfo>
#include <QUuid>

#include <algorithm>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <csignal>
#endif

#include "engine/paths.h"
#include "engine/providers_file.h"
#include "engine/remote_consent.h"
#include "engine/sandbox.h"
#include "engine/ssh_session.h"

namespace fugue {

namespace {

constexpr const char *kKeyMarker = "FUGUE-PAIR-KEY";

Error problem(const QString &code, const QString &message, const QString &hint = {}) { return makeError(code, message, hint); }

QString releaseLabel(const PairOptions &options) { return options.releaseLabel.isEmpty() ? QStringLiteral("release") : options.releaseLabel; }

Error warning(const QString &message, const QString &hint = {}) {
    Error error = makeError(QStringLiteral("usage"), message, hint);
    error.severity = Error::Severity::Warning;
    return error;
}

// The last few lines of what a command said, for a message. Everything a host says is made printable first: it must not drive a
// terminal (sandbox::printable, as for a program's words anywhere else).
QString tail(const QString &text, int lines = 6) {
    QStringList all = sandbox::printable(text, true).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    if (all.size() > lines)
        all = all.mid(all.size() - lines);
    return all.join(QLatin1Char('\n'));
}

QString show(const QString &text) { return sandbox::printable(text); }

// Where a step's output lines go: a download's progress line (download_progress.h) becomes one formatted text for callbacks.progress, with
// the speed over the last few seconds, and is never shown as a line (nothing, when no one asked); any other line goes to callbacks.line.
std::function<void(const QString &)> lineSink(const PairCallbacks &callbacks) {
    struct Meter {
        QElapsedTimer clock;
        DownloadRate rate;
        QString label;
        Meter() { clock.start(); }
    };
    const auto meter = std::make_shared<Meter>();
    return [&callbacks, meter](const QString &text) {
        if (const std::optional<DownloadSample> sample = parseDownloadProgressLine(text)) {
            if (sample->label != meter->label) {
                meter->label = sample->label;
                meter->rate.reset();
            }
            meter->rate.add(meter->clock.elapsed(), sample->done);
            if (callbacks.progress)
                callbacks.progress(formatDownloadProgress(show(sample->label), sample->done, sample->total, meter->rate.bytesPerSecond()));
        } else if (text.startsWith(QLatin1String("fugue-progress:"))) {
            return; // a progress line that cannot be read is never shown as a line
        } else if (callbacks.line) {
            callbacks.line(show(text));
        }
    };
}

// A folder the unit file and sh can carry as they are: no space, quote, `$`, `%`, backslash or newline.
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
    QString base = home; // "/" or "/home/me/" joins as "/x" and "/home/me/x", never "//x"
    while (base.endsWith(QLatin1Char('/')))
        base.chop(1);
    if (root == QLatin1String("~"))
        return base.isEmpty() ? QStringLiteral("/") : base;
    if (root.startsWith(QLatin1String("~/")))
        return cleanPath(base + root.mid(1));
    return cleanPath(root);
}

bool under(const QString &path, const QString &root) { return path == root || path.startsWith(root + QLatin1Char('/')); }

bool underAny(const QString &path, const QStringList &roots) {
    return std::any_of(roots.cbegin(), roots.cend(), [&](const QString &root) { return under(path, root); });
}

bool dirOfEmpty(const QString &path) { return path.lastIndexOf(QLatin1Char('/')) <= 0; }

// A model folder this tool writes into a unit: absolute, plain, not "/" and with no `..`.
bool safeRoot(const QString &path) {
    return plainPath(path) && path != QLatin1String("/") && !path.contains(QStringLiteral("//")) && !path.split(QLatin1Char('/')).contains(QStringLiteral(".."));
}

// A folder found on the host that the person is offered to serve: also not the home, and no dot folder (~/.ssh, ~/.config...).
bool offerableRoot(const QString &path, const QString &home) {
    if (!safeRoot(path) || path == home || home.startsWith(path + QLatin1Char('/')))
        return false;
    for (const QString &part : path.split(QLatin1Char('/')))
        if (part.startsWith(QLatin1Char('.')))
            return false;
    return !dirOfEmpty(path);
}

struct Paths {
    // download and stage: where a release's tarball is downloaded and unpacked, beside the helper (one filesystem, never a tmpfs /tmp).
    // marker: what this run's switch did, for its rollback alone.
    QString lib, bin, unit, key, build, download, stage, marker;
};

Paths pathsFor(const RemoteState &state, const QString &backend, const QString &libDir = {}) {
    Paths paths;
    paths.lib = libDir.isEmpty() ? state.home + QStringLiteral("/.local/lib/fugue") : libDir;
    paths.bin = paths.lib + QStringLiteral("/fugue-helper-") + backend;
    paths.unit = state.home + QStringLiteral("/.config/systemd/user/fugue-helper.service");
    paths.key = state.home + QStringLiteral("/.config/fugue/helper.key");
    paths.download = paths.lib + QStringLiteral("/.download");
    paths.stage = paths.lib + QStringLiteral("/.stage");
    paths.marker = paths.lib + QStringLiteral("/.switch-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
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

// The curl of a download: https only (also after a redirect), a time limit and a few retries. A test's file:// release uses file.
QString curlCommand(const QString &base, int maxSeconds = 1800) {
    // A test's fake GitHub is plain http on loopback (fetchSignedRelease takes only that, too); everything else is https.
    static const QRegularExpression loopback(QStringLiteral("^http://(127\\.0\\.0\\.1|localhost)(:[0-9]+)?/"));
    const QString proto = base.startsWith(QLatin1String("file://")) ? QStringLiteral("=file")
                          : loopback.match(base).hasMatch()         ? QStringLiteral("=http")
                                                                    : QStringLiteral("=https");
    return QStringLiteral("curl --proto '%1' --proto-redir '%1' --max-time %2 --retry 3 -fsSL").arg(proto).arg(maxSeconds);
}

// Parallel download: a file of at least kDownloadMinParallelBytes from a server that answers a range request with 206 is fetched in
// kDownloadParts ranged parts at once (a single stream reaches ~13 MB/s on a pod, four ranges about seven times that).
constexpr int kDownloadParts = 4;
constexpr qint64 kDownloadMinParallelBytes = 32LL * 1024 * 1024;
// The free space a helper tarball needs where it is downloaded and unpacked: the download, what it unpacks to (under twice its size: the
// CUDA one is 1.2 GB and unpacks to 2.2 GB; the small ones unpack to 3.5 times, which the margin covers) and a margin. install.sh asks the same.
constexpr int kUnpackedPerDownloaded = 2;
constexpr qint64 kFreeSpaceMarginBytes = 256LL * 1024 * 1024;

// The one free-space check of a script that writes beside the helper: `fugue_room <label> <dir> <KB needed> <what>` fails with exit 7
// and the line stepFailed reads (the two change together) when <dir> has less free space; a full disk's 0 is refused too, and only a df
// that prints no number skips the check.
QString freeSpaceFunction() {
    return QStringLiteral("fugue_room() {\n"
                          "  local free\n"
                          "  free=$(df -Pk \"$2\" 2>/dev/null | awk 'NR==2 {print $4}')\n"
                          "  if [ \"$free\" -lt \"$3\" ] 2>/dev/null; then echo \"$1: not enough free space in $2: it needs about $(($3 / 1024 + 1)) MB there ($4), and $((free / 1024)) MB are free\" >&2; return 7; fi\n"
                          "}\n");
}

// The shell function every download uses: it runs curl in the background and prints `fugue-progress: <total> <done> <label>` once a second
// (stat of the growing part files and sleep: no new dependency). The total comes from the Content-Range of a one-byte range request (the probe,
// which also proves the server answers 206 to a range); the fallback is the last Content-Length of a HEAD that follows the redirects (the
// redirect's own is 0); 0 when the server says neither. A big file is fetched in kDownloadParts parts (`curl -r a-b` into <file>.part<i>). Each
// part starts from the original URL, and `curl -L` follows the redirect itself, so a part that retries late gets a fresh signature (a signed URL
// lasts a limited time); each has curl's own --retry. Then the parts are appended in order to <file>. An unknown total, a server that does not
// answer 206, or a small file uses one stream (the same code with one part). A host with too little free space in <file>'s folder for the download
// and what it unpacks to (kUnpackedPerDownloaded) fails first (fugue_room, exit 7), saying how much is needed there. A failing
// part stops the others and fails the step with curl's status (curl's message is on stderr). `maxSeconds` caps the whole download, retries
// included (curl's --max-time bounds one attempt, and --retry retries a timeout): past it every curl is stopped and the step fails (exit 28),
// so an install never outlives the age its lock is trusted for (#1029). A broken connection (curl 16, 18, 35, 52, 55, 56 or 92: an HTTP/2
// stream or TLS reset, a short read, as a CDN does now and then) is tried again from the start, three tries in all, inside that cap; any
// other failure is final. The script's traps (progressTraps) kill every background curl when the connection or the script ends, so a
// cancel leaves no curl behind. Every variable of these functions is `local` (dash, bash and busybox sh have it) but `c`, which the traps read.
// $FUGUE_DL_MIN_PARALLEL overrides the size threshold and $FUGUE_DL_POLL the seconds between progress lines (tests). Plain POSIX sh. Usage: fugue_dl <label> <file> <url>
QString downloadFunction(const QString &base, int maxSeconds) {
    const QString get = curlCommand(base, maxSeconds);
    const QString shortCurl = curlCommand(base, 20).replace(QStringLiteral("--max-time 20"), QStringLiteral("-m 20")).replace(QStringLiteral("--retry 3"), QStringLiteral("--retry 1"));
    const QString head = shortCurl + QStringLiteral(" -I");
    // One byte from the start: prints the headers (-D -), and `fugue-code=<status>` last. A server that ignores the range answers 200 with the
    // whole body, which --max-filesize 1 refuses at once (curl exit 63, not retried).
    const QString probe = shortCurl + QStringLiteral(" -r 0-0 --max-filesize 1 -D - -o /dev/null -w '\\nfugue-code=%{http_code}\\n'");
    return freeSpaceFunction() + QStringLiteral("fugue_dl_done() {\n"
                          "  local fd=0 fk=0 fs\n"
                          "  while [ \"$fk\" -lt \"$2\" ]; do\n"
                          "    fs=$(stat -c %s \"$1.part$fk\" 2>/dev/null || { wc -c < \"$1.part$fk\"; } 2>/dev/null || echo 0)\n"
                          "    fd=$((fd + ${fs:-0})); fk=$((fk + 1))\n"
                          "  done\n"
                          "  echo \"$fd\"\n"
                          "}\n"
                          "fugue_dl_abort() {\n"
                          "  kill $c 2>/dev/null || true\n"
                          "  wait $c 2>/dev/null || true\n"
                          "  c=\n"
                          "  rm -f \"$1\".part*\n"
                          "}\n"
                          "fugue_dl_try() {\n"
                          "  local pr code total dir np run i size a b got left p fst\n"
                          "  pr=$(%3 \"$3\" 2>/dev/null | tr -d '\\r') || pr=\n"
                          "  code=$(echo \"$pr\" | sed -n 's/^fugue-code=//p' | tail -n 1)\n"
                          "  total=$(echo \"$pr\" | awk 'tolower($1)==\"content-range:\" {v=$3} END {sub(/.*\\//, \"\", v); if (v ~ /^[0-9]+$/) printf \"%.0f\", v}')\n"
                          "  [ -n \"$total\" ] || total=$(%1 \"$3\" 2>/dev/null | tr -d '\\r' | awk 'tolower($1)==\"content-length:\" {v=$2} END {if (v != \"\") printf \"%.0f\", v}')\n"
                          "  dir=$(cd \"$(dirname \"$2\")\" && pwd)\n"
                          "  if [ \"${total:-0}\" -gt 0 ] 2>/dev/null; then fugue_room \"$1\" \"$dir\" $(((total * %7 + %8) / 1024)) 'the download and what it unpacks to' || return 7; fi\n"
                          "  np=1\n"
                          "  if [ \"${total:-0}\" -ge \"${FUGUE_DL_MIN_PARALLEL:-%5}\" ] 2>/dev/null && [ \"$code\" = 206 ]; then np=%4; fi\n"
                          "  rm -f \"$2\" \"$2\".part*\n"
                          "  run=; i=0\n"
                          "  if [ \"$np\" -le 1 ]; then\n"
                          "    %2 -o \"$2.part0\" \"$3\" &\n"
                          "    run=$!; c=$run\n"
                          "  else\n"
                          "    size=$(((total + np - 1) / np)); a=0\n"
                          "    while [ \"$a\" -lt \"$total\" ]; do\n"
                          "      b=$((a + size - 1)); [ \"$b\" -lt \"$total\" ] || b=$((total - 1))\n"
                          "      %2 -r \"$a-$b\" --max-filesize $((b - a + 1)) -o \"$2.part$i\" \"$3\" &\n"
                          "      run=\"$run $!\"; c=$run\n"
                          "      a=$((b + 1)); i=$((i + 1))\n"
                          "    done\n"
                          "    np=$i\n"
                          "  fi\n"
                          "  while [ -n \"$run\" ]; do\n"
                          "    left=\n"
                          "    for p in $run; do\n"
                          "      if kill -0 \"$p\" 2>/dev/null; then left=\"$left $p\"; else wait \"$p\" || { fst=$?; fugue_dl_abort \"$2\"; echo \"$1 failed (curl status $fst)\" >&2; return $fst; }; fi\n"
                          "    done\n"
                          "    run=$left; c=$run\n"
                          "    if [ -n \"$run\" ] && [ \"$(date +%s)\" -ge \"$4\" ]; then fugue_dl_abort \"$2\"; echo \"$1 took longer than %6 s\" >&2; return 28; fi\n"
                          "    echo \"fugue-progress: ${total:-0} $(fugue_dl_done \"$2\" \"$np\") $1\"\n"
                          "    [ -z \"$run\" ] || sleep \"${FUGUE_DL_POLL:-1}\"\n"
                          "  done\n"
                          "  if [ \"$np\" -le 1 ]; then\n"
                          "    mv \"$2.part0\" \"$2\" || return 23\n"
                          "  else\n"
                          "    i=0; a=0\n"
                          "    : > \"$2\"\n"
                          "    while [ \"$i\" -lt \"$np\" ]; do\n"
                          "      b=$((a + size - 1)); [ \"$b\" -lt \"$total\" ] || b=$((total - 1))\n"
                          "      got=$(stat -c %s \"$2.part$i\" 2>/dev/null || { wc -c < \"$2.part$i\"; } 2>/dev/null || echo 0)\n"
                          "      if [ \"$((got + 0))\" -ne \"$((b - a + 1))\" ]; then rm -f \"$2\" \"$2\".part*; echo \"$1: part $i has $got bytes, expected $((b - a + 1))\" >&2; return 22; fi\n"
                          "      cat \"$2.part$i\" >> \"$2\" || { rm -f \"$2\" \"$2\".part*; echo \"joining part $i of $1 failed\" >&2; return 23; }\n"
                          "      rm -f \"$2.part$i\"\n"
                          "      a=$((b + 1)); i=$((i + 1))\n"
                          "    done\n"
                          "  fi\n"
                          "  echo \"fugue-progress: ${total:-0} $(stat -c %s \"$2\" 2>/dev/null || echo 0) $1\"\n"
                          "}\n"
                          "fugue_dl() {\n"
                          "  local end try=1 st\n"
                          "  end=$(($(date +%s) + %6)) # the cap counts from here: the probe, the HEAD and every try are inside it\n"
                          "  while :; do\n"
                          "    st=0; fugue_dl_try \"$1\" \"$2\" \"$3\" \"$end\" || st=$?\n"
                          "    case $st in 16|18|35|52|55|56|92) ;; *) return $st ;; esac\n"
                          "    if [ \"$try\" -ge 3 ] || [ \"$(date +%s)\" -ge \"$end\" ]; then return $st; fi\n"
                          "    echo \"$1: the connection broke (curl status $st), trying again\" >&2\n"
                          "    sleep \"$try\"; try=$((try + 1))\n"
                          "  done\n"
                          "}\n")
        .arg(head, get, probe, QString::number(kDownloadParts), QString::number(kDownloadMinParallelBytes), QString::number(maxSeconds),
             QString::number(1 + kUnpackedPerDownloaded), QString::number(kFreeSpaceMarginBytes));
}

// The traps of a script that downloads with fugue_dl: whatever ends it (also a closed ssh: a hangup or a broken pipe) ends every curl too
// (`c` is the list of the running curl pids), then `cleanup` runs (it removes the folder the part files are in).
QString progressTraps(const QString &cleanup) {
    return QStringLiteral("c=\n"
                          "trap '{ [ -z \"$c\" ] || kill $c 2>/dev/null || true; }; %1' EXIT\n"
                          "trap 'exit 1' HUP INT TERM PIPE\n")
        .arg(cleanup);
}

// Downloads the asset, checks its sha256 against the literal from the release's signed SHA256SUMS (verified here before the plan) and
// unpacks it into the stage folder. Both folders sit beside the helper, so the free-space check of fugue_dl covers the two, and a tmpfs /tmp
// holds none of it. Nothing live is touched. The download goes in any case, the stage folder unless it was made whole.
QString releaseStageScript(const PairOptions &options, const QString &asset, const QString &sha256, const Paths &paths, const QString &backend) {
    const QString quotedAsset = shellQuote(asset);
    QString script;
    script += QStringLiteral("set -e\n"
                             "d=%1; s=%2; staged=\n"
                             "rm -rf \"$d\" && mkdir -p \"$d\"\n"
                             "cd \"$d\"\n")
                  .arg(shellQuote(paths.download), shellQuote(paths.stage));
    script += progressTraps(QStringLiteral("rm -rf \"$d\"; [ -n \"$staged\" ] || rm -rf \"$s\""));
    script += downloadFunction(options.releaseBase, options.downloadMaxSeconds);
    script += QStringLiteral("fugue_dl 'Download Fugue helper' %1 %2\n").arg(quotedAsset, shellQuote(options.releaseBase + QStringLiteral("/") + asset));
    script += QStringLiteral("got=$(sha256sum %1 | cut -d' ' -f1)\n").arg(quotedAsset);
    script += QStringLiteral("[ \"$got\" = %1 ] || { echo \"sha256 of %2 is $got, expected %3\" >&2; exit 4; }\n").arg(shellQuote(sha256), asset, sha256);
    script += QStringLiteral("rm -rf %1 && mkdir -p %1\n").arg(shellQuote(paths.stage));
    script += QStringLiteral("tar --zstd -xf %1 -C %2 --strip-components=1\n").arg(quotedAsset, shellQuote(paths.stage));
    script += QStringLiteral("[ -f %1/fugue-helper-%2 ] || { echo \"%3 holds no fugue-helper-%2\" >&2; exit 5; }\n").arg(shellQuote(paths.stage), backend, asset);
    script += QStringLiteral("staged=1");
    return script;
}

// For --build: the ONNX Runtime the release's CUDA tarball carries, from the same list bin/package-helper bundles (helper/onnxruntime.pins,
// uploaded with the sources; this host's `uname -m` lines and the `any` ones): the headers the helper builds against into onnxruntime/include,
// the GPU build and cuRAND, NVRTC and cuDNN 9 into onnxruntime/lib, which the stage step puts beside the program as lib/. A download is
// kept in onnxruntime-downloads while its sha256 matches (a file the list no longer names goes), and each fetch has fugue_dl's free-space
// check. Unlike the tarball, nothing is patched (no patchelf on the host): the CUDA provider has no RUNPATH, and finds cuRAND because the
// helper loads cuRAND, NVRTC and cuDNN from lib/ by full path before it (helper/src/ops/onnx_support.h cudaLibrariesWhy). The CUDA runtime
// and cuBLAS are the host's CUDA 13, which the helper links, as on aarch64 packaging.
QString onnxRuntimeFetchScript(const PairOptions &options, const Paths &paths) {
    QString script = QStringLiteral("set -e\n"
                                    "ob=%1; o=\"$ob/onnxruntime\"; d=\"$ob/onnxruntime-downloads\"; oa=$(uname -m)\n"
                                    "mkdir -p \"$d\"\n")
                         .arg(shellQuote(paths.build));
    script += progressTraps(QStringLiteral("rm -f \"$d\"/*.part*"));
    script += downloadFunction(options.releaseBase, options.downloadMaxSeconds);
    script += QStringLiteral(
        "rm -rf \"$o\" && mkdir -p \"$o/include\" \"$o/lib\" \"$o/x\"\n"
        "keep=\n"
        "while read -r pa name version sha url <&3; do\n"
        "  case \"$pa\" in ''|'#'*) continue ;; esac\n"
        "  [ \"$pa\" = any ] || [ \"$pa\" = \"$oa\" ] || continue\n"
        "  f=\"$d/${url##*/}\"; keep=\"$keep $f\"\n"
        "  if ! { [ -f \"$f\" ] && echo \"$sha  $f\" | sha256sum -c - >/dev/null 2>&1; }; then\n"
        "    fugue_dl \"Download $name $version\" \"$f\" \"$url\"\n"
        "    osum=$(sha256sum \"$f\" | cut -d' ' -f1)\n"
        "    if [ \"$osum\" != \"$sha\" ]; then rm -f \"$f\"; echo \"sha256 of ${url##*/} is $osum, expected $sha (helper/onnxruntime.pins)\" >&2; exit 4; fi\n"
        "  fi\n"
        "  case \"$name\" in\n"
        "    onnxruntime) unzip -q -j -o \"$f\" 'build/native/include/*' -d \"$o/include\" ;;\n"
        "    onnxruntime-gpu)\n"
        // The NuGet package names its core library libonnxruntime.so, the wheel libonnxruntime.so.<version>.
        "      unzip -q -j -o \"$f\" '*/libonnxruntime.so*' '*/libonnxruntime_providers_cuda.so' '*/libonnxruntime_providers_shared.so' -d \"$o/x\"\n"
        "      if [ -f \"$o/x/libonnxruntime.so.$version\" ]; then mv \"$o/x/libonnxruntime.so.$version\" \"$o/lib/libonnxruntime.so.1\"; else mv \"$o/x/libonnxruntime.so\" \"$o/lib/libonnxruntime.so.1\"; fi\n"
        "      mv \"$o/x\"/libonnxruntime_providers_*.so \"$o/lib/\" ;;\n"
        // Only the versioned shared libraries (soname links included): no headers, static libraries or development links.
        "    *) tar --no-same-owner -xJf \"$f\" -C \"$o/x\" --strip-components=1 --wildcards '*/lib/lib*.so.*'\n"
        "       cp -a \"$o/x/lib\"/lib*.so.* \"$o/lib/\"\n"
        "       rm -rf \"$o/x/lib\" ;;\n"
        "  esac\n"
        "done 3< \"$ob/helper/onnxruntime.pins\"\n"
        // As package-helper's bundle_onnx_cuda: cuDNN's RNN and attention part, which no op of the helper loads, is left out.
        "rm -rf \"$o/x\" \"$o/lib\"/libcudnn_adv.so*\n"
        "for f in \"$d\"/*; do case \" $keep \" in *\" $f \"*) ;; *) rm -f \"$f\" ;; esac; done\n"
        "for f in include/onnxruntime_cxx_api.h lib/libonnxruntime.so.1 lib/libonnxruntime_providers_cuda.so lib/libonnxruntime_providers_shared.so lib/libcurand.so.10 lib/libnvrtc.so.13 lib/libcudnn.so.9; do\n"
        "  [ -e \"$o/$f\" ] || { echo \"helper/onnxruntime.pins gives no $f for $oa\" >&2; exit 5; }\n"
        "done");
    return script;
}

// For --build: copies the built program and ONNX Runtime's lib/ into the stage folder, once fugue_room finds room for them there (with
// fugue_dl's margin), then removes the unpacked onnxruntime folder (about 1.4 GB): the next run unpacks it again from the kept downloads.
QString buildStageScript(const Paths &paths) {
    return QStringLiteral("set -e\n") + freeSpaceFunction() +
           QStringLiteral("s=%1; b=%2\n"
                          "rm -rf \"$s\" && mkdir -p \"$s\"\n"
                          "fugue_room 'Stage the built helper' \"$s\" $(($(du -sk \"$b/build-helper-cuda/fugue-helper-cuda\" \"$b/onnxruntime/lib\" | awk '{k += $1} END {print k}') + %3)) "
                          "'the built helper and its libraries'\n"
                          "cp \"$b/build-helper-cuda/fugue-helper-cuda\" \"$s/\"\n"
                          "cp -a \"$b/onnxruntime/lib\" \"$s/lib\"\n"
                          "rm -rf \"$b/onnxruntime\"")
               .arg(shellQuote(paths.stage), shellQuote(paths.build), QString::number(kFreeSpaceMarginBytes / 1024));
}

// The folders the ONNX CUDA add-on of older releases left beside the helper (the add-on and what an interrupted install left), as one word
// list for an rm. The helper carries those libraries itself now: an install or update reclaims the space, a removal takes them too.
QString leftoverOnnxFolders(const Paths &paths) {
    return shellQuote(paths.lib + QStringLiteral("/onnx-cuda")) + QLatin1Char(' ') + shellQuote(paths.lib + QStringLiteral("/onnx-cuda.tmp.")) + QLatin1Char('*');
}

// Removes the helper programs of the `installed` backends, their `.prev`, the libraries, what an interrupted install or switch left beside them
// (the download, the stage, a switch marker, the old add-on folders), and the folder when that empties it.
PairStep removeProgramStep(const Paths &paths, const QStringList &installed) {
    QStringList files;
    for (const QString &each : installed)
        files << shellQuote(paths.lib + QStringLiteral("/fugue-helper-") + each) << shellQuote(paths.lib + QStringLiteral("/fugue-helper-") + each + QStringLiteral(".prev"));
    return remote(QStringLiteral("Remove the helper program"),
                  QStringLiteral("set -e\nrm -f %1 %2/.switch-*\nrm -rf %3 %4 %5 %6 %7\nrmdir %2 2>/dev/null || true")
                      .arg(files.join(QLatin1Char(' ')), shellQuote(paths.lib), shellQuote(paths.lib + QStringLiteral("/lib")), shellQuote(paths.lib + QStringLiteral("/lib.prev")),
                           shellQuote(paths.download), shellQuote(paths.stage), leftoverOnnxFolders(paths)));
}

// Puts the staged program and libraries live. What this run is about to replace is saved first, as `.prev`, after any `.prev` of an
// earlier run is deleted. Each thing the switch does is written to this run's marker file as it is done (bin: the program was saved,
// lib: the libraries were moved aside, unit: the unit's text was copied, created: there was no program before, newlib: no libraries),
// and the rollback undoes exactly what the marker lists: with no marker the switch never ran, and nothing is touched.
QString switchScript(const Paths &paths, const QString &backend, bool withUnit = true) {
    const QString stage = shellQuote(paths.stage), bin = shellQuote(paths.bin), lib = shellQuote(paths.lib + QStringLiteral("/lib")),
                  libPrev = shellQuote(paths.lib + QStringLiteral("/lib.prev")), unit = shellQuote(paths.unit), marker = shellQuote(paths.marker);
    QString script = QStringLiteral("set -e\n"
                                    "m=%1\n"
                                    "rm -f %2/.switch-*\n"
                                    ": > \"$m\"\n"
                                    "rm -f %3.prev\n")
                         .arg(marker, shellQuote(paths.lib), bin);
    if (withUnit)
        script += QStringLiteral("rm -f %1.prev\n").arg(unit);
    script += QStringLiteral("rm -rf %1\n"
                             "if [ -e %2 ]; then ln -f %2 %2.prev; echo bin >> \"$m\"; else echo created >> \"$m\"; fi\n")
                  .arg(libPrev, bin);
    if (withUnit)
        script += QStringLiteral("if [ -e %1 ]; then cp -p %1 %1.prev; echo unit >> \"$m\"; fi\n").arg(unit);
    script += QStringLiteral("if [ -d %1/lib ]; then\n"
                             "  if [ -d %2 ]; then mv %2 %3; echo lib >> \"$m\"; else echo newlib >> \"$m\"; fi\n"
                             "  mv %1/lib %2\n"
                             "fi\n"
                             "chmod 755 %1/fugue-helper-%4\n"
                             "mv -f %1/fugue-helper-%4 %5\n"
                             "rm -rf %1 %6")
                  .arg(stage, lib, libPrev, backend, bin, leftoverOnnxFolders(paths));
    return script;
}

// Puts back what this run's switch did (the marker), and restarts. With no marker the switch never ran: nothing is touched. A first
// install (`created`) is stopped and disabled; for an ssh host (no service) the program and libraries it put there are removed.
QString rollbackScript(const Paths &paths, bool withUnit = true) {
    const QString bin = shellQuote(paths.bin), lib = shellQuote(paths.lib + QStringLiteral("/lib")), libPrev = shellQuote(paths.lib + QStringLiteral("/lib.prev")),
                  unit = shellQuote(paths.unit), marker = shellQuote(paths.marker);
    QString script = QStringLiteral("set -e\n"
                                    "m=%1\n"
                                    "if [ ! -e \"$m\" ]; then echo 'nothing to go back to: the switch of this run never started'; exit 0; fi\n"
                                    "did=0\n"
                                    "if grep -qx bin \"$m\"; then\n"
                                    "  if [ %2.prev -ef %2 ]; then rm -f %2.prev; else mv -f %2.prev %2; fi\n"
                                    "  did=1\n"
                                    "fi\n"
                                    "if grep -qx lib \"$m\"; then rm -rf %3 && mv %4 %3; did=1; fi\n")
                         .arg(marker, bin, lib, libPrev);
    if (withUnit) {
        script += QStringLiteral("if grep -qx unit \"$m\"; then mv -f %1.prev %1; did=1; fi\n"
                                 "created=0; if grep -qx created \"$m\"; then created=1; fi\n"
                                 "rm -f \"$m\"\n"
                                 "if [ $did = 0 ]; then\n"
                                 "  if [ $created = 1 ]; then\n"
                                 "    systemctl --user disable --now fugue-helper.service || true\n"
                                 "    echo 'nothing to go back to: this was a first install, so the new helper is stopped and disabled'\n"
                                 "  else\n"
                                 "    echo 'nothing to go back to: the switch had changed nothing'\n"
                                 "  fi\n"
                                 "  exit 0\n"
                                 "fi\n"
                                 "systemctl --user daemon-reload\n"
                                 "systemctl --user restart fugue-helper.service")
                      .arg(unit);
    } else {
        script += QStringLiteral("if grep -qx created \"$m\"; then rm -f %1; first=1; else first=0; fi\n"
                                 "if grep -qx newlib \"$m\"; then rm -rf %2; fi\n"
                                 "rm -f \"$m\"\n"
                                 "if [ $did = 0 ]; then\n"
                                 "  if [ $first = 1 ]; then echo 'nothing to go back to: this was a first install, so the new helper is removed'\n"
                                 "  else echo 'nothing to go back to: the switch had changed nothing'; fi\n"
                                 "fi")
                      .arg(bin, lib);
    }
    return script;
}

} // namespace

QString shellQuote(const QString &text) {
    QString quoted = text;
    quoted.replace(QLatin1Char('\''), QStringLiteral("'\\''"));
    return QLatin1Char('\'') + quoted + QLatin1Char('\'');
}

AddressKind classifyAddress(const QString &address) {
    const QString text = address.trimmed();
    static const QRegularExpression v4(QStringLiteral("^(0|[1-9][0-9]{0,2})(\\.(0|[1-9][0-9]{0,2})){3}$"));
    static const QRegularExpression v6(QStringLiteral("^[0-9A-Fa-f:.]+$"));
    const bool dotted = v4.match(text).hasMatch();
    if (!dotted && !(text.contains(QLatin1Char(':')) && v6.match(text).hasMatch()))
        return AddressKind::Refused; // a hostname, brackets, a zone, a number like "0" or "00.0.0.0"
    QHostAddress parsed;
    if (!parsed.setAddress(text) || parsed.isNull())
        return AddressKind::Refused;
    quint32 four = 0;
    bool isFour = false;
    if (parsed.protocol() == QAbstractSocket::IPv4Protocol) {
        four = parsed.toIPv4Address();
        isFour = true;
    } else {
        const Q_IPV6ADDR bytes = parsed.toIPv6Address();
        bool zero12 = true, zero10 = true;
        for (int i = 0; i < 12; ++i)
            zero12 = zero12 && bytes[i] == 0;
        for (int i = 0; i < 10; ++i)
            zero10 = zero10 && bytes[i] == 0;
        const quint32 last = (quint32(bytes[12]) << 24) | (quint32(bytes[13]) << 16) | (quint32(bytes[14]) << 8) | quint32(bytes[15]);
        if (zero10 && bytes[10] == 0xff && bytes[11] == 0xff) { // ::ffff:a.b.c.d is a.b.c.d
            four = last;
            isFour = true;
        } else if (zero12) { // ::, ::1, and the old IPv4-compatible form
            if (last == 1)
                return AddressKind::Trusted;
            return AddressKind::Refused;
        } else {
            if (bytes[0] == 0xff || (bytes[0] == 0xfe && (bytes[1] & 0xc0) == 0x80))
                return AddressKind::Refused; // multicast, link-local (needs a zone)
            const bool tailnet = bytes[0] == 0xfd && bytes[1] == 0x7a && bytes[2] == 0x11 && bytes[3] == 0x5c && bytes[4] == 0xa1 && bytes[5] == 0xe0;
            return tailnet ? AddressKind::Trusted : AddressKind::Other;
        }
    }
    if (isFour) {
        if ((four >> 24) == 0 || four == 0xffffffffu || (four >> 28) >= 0xe || (four >> 16) == 0xa9fe)
            return AddressKind::Refused; // 0.0.0.0/8, broadcast, multicast and the reserved class
        if ((four >> 24) == 127 || (four & 0xffc00000u) == 0x64400000u)
            return AddressKind::Trusted; // loopback, 100.64.0.0/10
    }
    return AddressKind::Other;
}

bool bindableAddress(const QString &address) { return classifyAddress(address) != AddressKind::Refused; }

QString shortHostName(const QString &host) {
    QString name = host.mid(host.lastIndexOf(QLatin1Char('@')) + 1);
    static const QRegularExpression address(QStringLiteral("^[0-9.]+$"));
    if (name.contains(QLatin1Char(':')) || address.match(name).hasMatch())
        return name;
    return name.left(name.indexOf(QLatin1Char('.')) < 0 ? name.size() : name.indexOf(QLatin1Char('.')));
}

QString pairUnitText(const QString &binary, const QString &listen, int port, const QStringList &models, const QString &keyFile, const QStringList &kept) {
    return QStringLiteral("# Written by `fugue pair` (helper/README.md, Pairing). Run it again to update; edit with care.\n"
                          "[Unit]\n"
                          "Description=Fugue helper (stable-diffusion.cpp stages over HTTP)\n"
                          "After=network-online.target tailscaled.service\n"
                          "Wants=network-online.target\n"
                          "\n"
                          "[Service]\n"
                          "ExecStart=%1 --serve-http --listen %2 --port %3 --key-file %4 --models %5%6\n"
                          "Restart=on-failure\n"
                          "RestartSec=5\n"
                          "\n"
                          "[Install]\n"
                          "WantedBy=default.target\n")
        .arg(binary, listen, QString::number(port), keyFile, models.join(QLatin1Char(':')),
             kept.isEmpty() ? QString() : QLatin1Char(' ') + kept.join(QLatin1Char(' ')));
}

int driverMajorOf(const QString &text) {
    static const QRegularExpression version(QStringLiteral("^([0-9]{1,4})(\\.[0-9.]*)?$"));
    for (const QString &line : text.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        const QString trimmed = line.trimmed();
        if (trimmed.isEmpty())
            continue;
        const QRegularExpressionMatch match = version.match(trimmed);
        return match.hasMatch() ? match.captured(1).toInt() : 0;
    }
    return 0;
}

QString releaseBackendFor(const RemoteState &state) {
    const int driver = driverMajorOf(state.driver);
    const bool oldDriver = driver > 0 && driver < kCudaMinDriver; // unknown (0) is given the benefit of the doubt
    return oldDriver && state.arch == QLatin1String("x86_64") ? QStringLiteral("vulkan") : QStringLiteral("cuda");
}

QString releaseAssetFor(const RemoteState &state, QString *why) {
    const bool linuxNvidia = state.os == QLatin1String("Linux") && state.nvidia;
    const int driver = driverMajorOf(state.driver);
    if (linuxNvidia && state.arch == QLatin1String("aarch64") && driver > 0 && driver < kCudaMinDriver) {
        if (why)
            *why = QStringLiteral("The NVIDIA driver on the host is %1; the CUDA helper (CUDA 13.0) needs %2 or newer, and a release has no other "
                                  "helper for aarch64. Update the driver, or build there with --build.")
                       .arg(driver)
                       .arg(kCudaMinDriver);
        return {};
    }
    if (linuxNvidia && (state.arch == QLatin1String("aarch64") || state.arch == QLatin1String("x86_64")))
        return QStringLiteral("fugue-helper-%1-%2-linux.tar.zst").arg(releaseBackendFor(state), state.arch);
    if (why)
        *why = QStringLiteral("A release has the CUDA helper for aarch64 (a DGX Spark) and for x86_64, both for a host with an NVIDIA GPU; "
                              "this host is %1 %2, %3. Build there with --build instead.")
                   .arg(state.os.isEmpty() ? QStringLiteral("(unknown OS)") : state.os, state.arch.isEmpty() ? QStringLiteral("(unknown arch)") : state.arch,
                        state.nvidia ? state.gpu : QStringLiteral("no NVIDIA GPU"));
    return {};
}

namespace {

// systemd's own splitting of one command line: whitespace separates, single and double quotes group, a backslash takes the next
// character literally (outside single quotes).
QStringList splitCommandLine(const QString &text) {
    QStringList tokens;
    QString current;
    bool started = false;
    QChar quote;
    for (int i = 0; i < text.size(); ++i) {
        const QChar c = text.at(i);
        if (!quote.isNull()) {
            if (c == quote)
                quote = QChar();
            else if (c == QLatin1Char('\\') && quote == QLatin1Char('"') && i + 1 < text.size())
                current += text.at(++i);
            else
                current += c;
        } else if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
            quote = c;
            started = true;
        } else if (c == QLatin1Char('\\') && i + 1 < text.size()) {
            current += text.at(++i);
            started = true;
        } else if (c.isSpace()) {
            if (started)
                tokens << current;
            current.clear();
            started = false;
        } else {
            current += c;
            started = true;
        }
    }
    if (started)
        tokens << current;
    return tokens;
}

} // namespace

UnitExec parseUnitExec(const QString &unitText, const QString &home) {
    UnitExec exec;
    // Lines continued with a trailing backslash are one line; `ExecStart=` with nothing resets, and the last one stands.
    QStringList lines;
    QString joined;
    for (const QString &raw : unitText.split(QLatin1Char('\n'))) {
        if (raw.endsWith(QLatin1Char('\\'))) {
            joined += raw.chopped(1) + QLatin1Char(' ');
            continue;
        }
        lines << joined + raw;
        joined.clear();
    }
    QString value;
    bool have = false;
    for (const QString &raw : std::as_const(lines)) {
        const QString line = raw.trimmed();
        if (!line.startsWith(QLatin1String("ExecStart=")))
            continue;
        value = line.mid(10).trimmed();
        have = !value.isEmpty();
    }
    if (!have)
        return exec;
    QStringList tokens = splitCommandLine(value);
    if (tokens.isEmpty())
        return exec;
    bool atSign = false;
    while (!tokens.first().isEmpty() && QStringLiteral("-@:+!").contains(tokens.first().at(0))) {
        atSign = atSign || tokens.first().at(0) == QLatin1Char('@');
        tokens.first().remove(0, 1);
    }
    if (atSign && tokens.size() > 1)
        tokens.removeAt(1); // `@` gives the next word as argv[0]
    for (QString &token : tokens)
        token.replace(QStringLiteral("%h"), home);
    exec.binary = tokens.first();
    const QString leaf = QFileInfo(exec.binary).fileName();
    if (leaf.startsWith(QLatin1String("fugue-helper-")))
        exec.backend = leaf.mid(13);
    for (int i = 1; i < tokens.size(); ++i) {
        const QString &flag = tokens.at(i);
        const bool hasValue = i + 1 < tokens.size();
        if (flag == QLatin1String("--serve-http")) {
            continue;
        } else if (flag == QLatin1String("--listen") && hasValue) {
            exec.listen = tokens.at(++i);
        } else if (flag == QLatin1String("--port") && hasValue) {
            exec.port = tokens.at(++i).toInt();
        } else if (flag == QLatin1String("--key-file") && hasValue) {
            exec.keyFile = tokens.at(++i);
        } else if (flag == QLatin1String("--models") && hasValue) {
            exec.models = tokens.at(++i).split(QLatin1Char(':'), Qt::SkipEmptyParts);
        } else if ((flag == QLatin1String("--cache") || flag == QLatin1String("--cache-max") || flag == QLatin1String("--fetch-hosts")) && hasValue
                   && !tokens.at(i + 1).isEmpty() && !tokens.at(i + 1).contains(QRegularExpression(QStringLiteral("[\\s\"'\\\\%$]")))) {
            // The helper's fetch cache (helper/README.md, Fetching models): a rewrite of the unit keeps it. A value that would need quoting stays in extra.
            exec.kept << flag << tokens.at(++i);
        } else {
            exec.extra << flag;
        }
    }
    return exec;
}

QString detectionScript(const QString &libDir) {
    // The word that names a helper program in the folder: the default is the one this script always had, byte for byte.
    const QString program = libDir.isEmpty() ? QStringLiteral("\"$HOME/.local/lib/fugue/fugue-helper-$b\"") : shellQuote(libDir) + QStringLiteral("\"/fugue-helper-$b\"");
    return QStringLiteral(
        "echo \"home=$HOME\"\n"
        "echo \"arch=$(uname -m)\"\n"
        "echo \"os=$(uname -s)\"\n"
        "if command -v nvidia-smi >/dev/null 2>&1; then\n"
        "  g=$(nvidia-smi --query-gpu=name --format=csv,noheader 2>/dev/null | head -n 1)\n"
        "  if [ -n \"$g\" ]; then echo nvidia=1; echo \"gpu=$g\"; fi\n"
        "  c=$(nvidia-smi 2>/dev/null | sed -n 's/.*CUDA Version: *\\([0-9][0-9.]*\\).*/\\1/p' | head -n 1)\n"
        "  if [ -n \"$c\" ]; then echo \"cuda=$c\"; fi\n"
        "  d=$(nvidia-smi --query-gpu=driver_version --format=csv,noheader 2>/dev/null | head -n 1)\n"
        "  if [ -n \"$d\" ]; then echo \"driver=$d\"; fi\n"
        "fi\n"
        "if command -v nvcc >/dev/null 2>&1 || [ -x /usr/local/cuda/bin/nvcc ]; then echo nvcc=1; fi\n"
        "if command -v tailscale >/dev/null 2>&1; then\n"
        "  t=$(tailscale ip -4 2>/dev/null | head -n 1)\n"
        "  if [ -n \"$t\" ]; then echo \"tailnet=$t\"; fi\n"
        "fi\n"
        "if systemctl --user show-environment >/dev/null 2>&1; then echo systemd=1; fi\n"
        "l=$(loginctl show-user \"$(id -un)\" -p Linger 2>/dev/null)\n"
        "if [ \"$l\" = Linger=yes ]; then echo linger=1; fi\n"
        "for t in curl zstd tar bash cmake unzip xz; do if command -v $t >/dev/null 2>&1; then echo \"$t=1\"; fi; done\n"
        // A Vulkan loader, found as install.sh finds it: what the Vulkan helper needs on a host whose driver is too old for CUDA 13.0.
        "vk=; for f in /usr/lib*/libvulkan.so.1 /usr/lib/*-linux-gnu/libvulkan.so.1; do if [ -e \"$f\" ]; then vk=1; fi; done\n"
        "if [ -z \"$vk\" ] && \"$(command -v ldconfig || echo /sbin/ldconfig)\" -p 2>/dev/null | grep -q 'libvulkan\\.so\\.1'; then vk=1; fi\n"
        "if [ -n \"$vk\" ]; then echo vulkan=1; fi\n"
        "if [ -f \"$HOME/.config/fugue/helper.key\" ]; then echo key=1; fi\n"
        "if systemctl --user is-active --quiet fugue-helper.service 2>/dev/null; then echo service=1; fi\n"
        "for b in cuda vulkan cpu; do\n"
        "  p=") + program + QStringLiteral("\n"
        "  [ -x \"$p\" ] || continue\n"
        // One readlink over every process (GNU readlink takes many files; unreadable ones are skipped), not a fork per process.
        // BusyBox's readlink takes one file and prints nothing then: the loop is the fallback.
        "  s=$(readlink /proc/[0-9]*/exe 2>/dev/null)\n"
        "  if [ -n \"$s\" ]; then\n"
        "    if printf '%s\\n' \"$s\" | grep -qxF -- \"$p\"; then echo \"running=$b\"; fi\n"
        "  else\n"
        "    for e in /proc/[0-9]*/exe; do\n"
        "      if [ \"$(readlink \"$e\" 2>/dev/null)\" = \"$p\" ]; then echo \"running=$b\"; break; fi\n"
        "    done\n"
        "  fi\n"
        "done\n"
        "for d in \"$HOME/ComfyUI/models\" \"$HOME/fugue-models\" \"$HOME/.local/share/omarchy/agent-local/models\"; do\n"
        "  if [ -d \"$d\" ]; then echo \"candidate=$d\"; fi\n"
        "done\n"
        "for b in cuda vulkan cpu; do if [ -x ") + program + QStringLiteral(" ]; then echo \"installed=$b\"; fi; done\n"
        "u=\"$HOME/.config/systemd/user/fugue-helper.service\"\n"
        "if [ -f \"$u\" ]; then echo unit_begin; cat \"$u\"; echo; echo unit_end; fi\n"
        "c=$(systemctl --user cat fugue-helper.service 2>/dev/null) && { echo cat_begin; printf '%s\\n' \"$c\"; echo cat_end; }\n"
        "true\n");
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
    enum class Mode { None, Unit, Cat } mode = Mode::None;
    QString cat;
    for (const QString &line : text.split(QLatin1Char('\n'))) {
        if (mode == Mode::Unit) {
            if (line == QLatin1String("unit_end"))
                mode = Mode::None;
            else
                state.unitText += line + QLatin1Char('\n');
            continue;
        }
        if (mode == Mode::Cat) {
            if (line == QLatin1String("cat_end"))
                mode = Mode::None;
            else
                cat += line + QLatin1Char('\n');
            continue;
        }
        if (line == QLatin1String("unit_begin")) {
            mode = Mode::Unit;
            state.hasUnit = true;
            continue;
        }
        if (line == QLatin1String("cat_begin")) {
            mode = Mode::Cat;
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
        else if (key == QLatin1String("driver")) state.driver = value;
        else if (key == QLatin1String("nvcc")) state.nvcc = value == QLatin1String("1");
        else if (key == QLatin1String("tailnet")) state.tailnetIp = value;
        else if (key == QLatin1String("systemd")) state.systemdUser = value == QLatin1String("1");
        else if (key == QLatin1String("linger")) state.linger = value == QLatin1String("1");
        else if (key == QLatin1String("curl")) state.curl = value == QLatin1String("1");
        else if (key == QLatin1String("zstd")) state.zstd = value == QLatin1String("1");
        else if (key == QLatin1String("tar")) state.tar = value == QLatin1String("1");
        else if (key == QLatin1String("bash")) state.bash = value == QLatin1String("1");
        else if (key == QLatin1String("cmake")) state.cmake = value == QLatin1String("1");
        else if (key == QLatin1String("unzip")) state.unzip = value == QLatin1String("1");
        else if (key == QLatin1String("xz")) state.xz = value == QLatin1String("1");
        else if (key == QLatin1String("key")) state.keyExists = value == QLatin1String("1");
        else if (key == QLatin1String("running")) state.running << value;
        else if (key == QLatin1String("service")) state.serviceActive = value == QLatin1String("1");
        else if (key == QLatin1String("candidate")) state.candidateFolders << value;
        else if (key == QLatin1String("installed")) state.installed << value;
        else if (key == QLatin1String("vulkan")) state.vulkanLoader = value == QLatin1String("1");
    }
    if (state.hasUnit) {
        const UnitExec exec = parseUnitExec(state.unitText, state.home);
        state.unitBackend = exec.backend;
        state.unitListen = exec.listen;
        state.unitPort = exec.port;
        state.unitKeyFile = exec.keyFile;
        state.unitModels = exec.models;
        state.unitExtra = exec.extra;
        state.unitKept = exec.kept;
    }
    state.catText = cat;
    // `systemctl --user cat` shows the unit, then each drop-in under a "# /path" header; one that sets ExecStart changes what runs.
    bool first = true;
    QString section;
    QString header;
    const auto endSection = [&] {
        if (header.isEmpty() || first)
            return;
        state.dropIns << header;
        for (const QString &line : section.split(QLatin1Char('\n')))
            if (line.trimmed().startsWith(QLatin1String("ExecStart=")))
                state.dropInExec = true;
    };
    for (const QString &line : cat.split(QLatin1Char('\n'))) {
        if (line.startsWith(QLatin1String("# /")) && (header.isEmpty() || line.contains(QLatin1String(".d/")))) {
            endSection();
            if (!header.isEmpty())
                first = false;
            header = line.mid(2);
            section.clear();
            continue;
        }
        section += line + QLatin1Char('\n');
    }
    endSection();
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

Result<RemoteState> detectRemote(RemoteShell &shell, const QStringList &namedRoots, const std::function<void(const QString &)> &shown, const QString &libDir) {
    const QString script = detectionScript(libDir);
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
    const QString name = !options.name.isEmpty() ? options.name : options.ssh ? options.host : shortHostName(options.host);
    plan.provider.name = name;
    plan.provider.type = options.ssh ? QStringLiteral("ssh") : QStringLiteral("fugue-helper");
    if (name.isEmpty()) {
        plan.problems << problem(QStringLiteral("usage"), QStringLiteral("There is no name for the provider."), QStringLiteral("Give one with --name."));
        return plan;
    }
    if (isReservedInstanceName(name)) {
        plan.problems << problem(QStringLiteral("usage"), reservedInstanceNameMessage(name), QStringLiteral("Give another with --name."));
        return plan;
    }
    if (options.ssh && options.remove && !options.uninstall) {
        // Only the entry here: the host is not touched (and not even asked).
        plan.mode = QStringLiteral("remove");
        PairStep local;
        local.kind = PairStep::Kind::RemoveProvider;
        local.title = QStringLiteral("Remove the provider \"%1\" here (the helper stays on the host; --uninstall removes it too)").arg(name);
        plan.steps << local;
        return plan;
    }
    if (state.home.isEmpty() || !plainPath(state.home)) {
        plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host's home folder (%1) has characters the helper's unit cannot carry.").arg(show(state.home)));
        return plan;
    }
    // CUDA, which --build always makes; a release gives Vulkan to an x86_64 card whose driver is too old for CUDA 13.0 (releaseBackendFor).
    const QString backend = options.source == PairOptions::Source::Release ? releaseBackendFor(state) : QStringLiteral("cuda");
    if (!options.libDir.isEmpty() && (!options.libDir.startsWith(QLatin1Char('/')) || !safeRoot(options.libDir))) {
        plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The install folder %1 is not a plain absolute path.").arg(show(options.libDir)));
        return plan;
    }
    Paths paths = pathsFor(state, backend, options.libDir);
    // The key file: named, else the unit's, else the default. A value the host's unit gave must be one the new unit can carry.
    const auto keyProblem = [&](const QString &where) {
        return problem(QStringLiteral("usage"), QStringLiteral("The key file %1 (%2) is not a plain absolute path.").arg(where, show(paths.key)), QStringLiteral("Name another with --key-file <path>."));
    };
    const bool keyMatters = !options.remove || options.forgetKey;
    if (!keyMatters) {
        if (state.hasUnit && !state.unitKeyFile.isEmpty())
            paths.key = state.unitKeyFile;
    } else if (!options.keyFile.isEmpty()) {
        paths.key = expandRoot(options.keyFile, state.home);
        if (!safeRoot(paths.key) || paths.key.endsWith(QLatin1Char('/')))
            plan.problems << keyProblem(QStringLiteral("named"));
    } else if (state.hasUnit && !state.unitKeyFile.isEmpty()) {
        paths.key = state.unitKeyFile;
        if (!safeRoot(paths.key) || paths.key.endsWith(QLatin1Char('/')))
            plan.problems << keyProblem(QStringLiteral("of the existing unit"));
    }

    if (options.remove && options.ssh) {
        // --uninstall: the program, its libraries and the build folder, and the entry. A helper service of the host's own that uses the
        // program keeps it: `fugue pair <host> --remove` (without --ssh) is what takes that away.
        plan.mode = QStringLiteral("remove");
        // In doubt, refuse: a service that runs now, a unit (in the person's folder or anywhere systemd finds it) whose program is a Fugue
        // helper or unknown, or a drop-in that sets ExecStart. %h and the other forms of the path are read as systemd reads them.
        QString reason;
        const auto looksLikeHelper = [&](const UnitExec &exec) { return exec.binary.isEmpty() || exec.binary.contains(QStringLiteral("fugue-helper")) || exec.binary.startsWith(paths.lib + QLatin1Char('/')); };
        if (state.serviceActive)
            reason = QStringLiteral("fugue-helper.service is running on the host");
        else if (!state.running.isEmpty())
            reason = QStringLiteral("a process on the host is running the helper program (%1)").arg(show(state.running.join(QStringLiteral(", "))));
        else if (state.dropInExec)
            reason = QStringLiteral("a drop-in sets ExecStart of fugue-helper.service (%1)").arg(show(state.dropIns.join(QStringLiteral(", "))));
        else if (state.hasUnit && looksLikeHelper(parseUnitExec(state.unitText, state.home)))
            reason = QStringLiteral("fugue-helper.service (in ~/.config/systemd/user) runs a Fugue helper");
        else if (!state.catText.trimmed().isEmpty() && looksLikeHelper(parseUnitExec(state.catText, state.home)))
            reason = QStringLiteral("systemd has a fugue-helper.service that runs a Fugue helper");
        if (!reason.isEmpty()) {
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The helper program on %1 is not removed: %2.").arg(show(options.host), reason),
                                     QStringLiteral("Stop and disable that service on the host first (`systemctl --user disable --now fugue-helper.service`), or drop --uninstall to remove only the entry here."));
            return plan;
        }
        if (!state.installed.isEmpty())
            plan.steps << removeProgramStep(paths, state.installed);
        plan.steps << remote(QStringLiteral("Remove the build folder (if there is one)"),
                             QStringLiteral("set -e\nrm -rf %1\nrmdir %2 2>/dev/null || true").arg(shellQuote(paths.build), shellQuote(dirOf(paths.build))));
        PairStep local;
        local.kind = PairStep::Kind::RemoveProvider;
        local.title = QStringLiteral("Remove the provider \"%1\" here").arg(name);
        plan.steps << local;
        return plan;
    }
    if (options.remove) {
        plan.mode = QStringLiteral("remove");
        plan.backend = state.unitBackend;
        if (state.hasUnit && !state.systemdUser) {
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host has a helper unit but `systemctl --user` does not work there, so it cannot be stopped."),
                                     QStringLiteral("Log in on the host once (or enable lingering) and run it again."));
            return plan;
        }
        if (hasErrors(plan.problems))
            return plan;
        // Each step stands alone and any failure ends it: nothing is hidden behind `|| true` but an rmdir of a folder that is not empty.
        if (state.hasUnit) {
            plan.steps << remote(QStringLiteral("Stop and disable the helper"), QStringLiteral("systemctl --user disable --now fugue-helper.service"));
            plan.steps << remote(QStringLiteral("Remove the unit"), QStringLiteral("set -e\nrm -f %1 %1.prev\nsystemctl --user daemon-reload").arg(shellQuote(paths.unit)));
        }
        if (!state.installed.isEmpty())
            plan.steps << removeProgramStep(paths, state.installed);
        plan.steps << remote(QStringLiteral("Remove the build folder (if there is one)"),
                             QStringLiteral("set -e\nrm -rf %1\nrmdir %2 2>/dev/null || true").arg(shellQuote(paths.build), shellQuote(dirOf(paths.build))));
        if (options.forgetKey) {
            plan.steps << remote(QStringLiteral("Remove the key file"), QStringLiteral("rm -f %1").arg(shellQuote(paths.key)));
        } else if (state.keyExists || (state.hasUnit && !state.unitKeyFile.isEmpty())) {
            plan.problems << warning(QStringLiteral("The key file on the host is kept (%1).").arg(show(paths.key)), QStringLiteral("--forget-key removes it too."));
        }
        PairStep local;
        local.kind = PairStep::Kind::RemoveProvider;
        local.title = QStringLiteral("Remove the provider \"%1\" here").arg(name);
        plan.steps << local;
        return plan;
    }

    plan.mode = (options.ssh ? !state.installed.isEmpty() : state.hasUnit) ? QStringLiteral("upgrade") : QStringLiteral("install");
    plan.backend = backend;
    if (backend == QLatin1String("vulkan")) {
        const int driver = driverMajorOf(state.driver);
        if (state.installed.contains(QLatin1String("cuda")))
            // Its CUDA helper works on this driver today; switching it to Vulkan would leave the entry and the unit on a CUDA program
            // whose libraries are gone. Only a new pair picks Vulkan.
            plan.problems << problem(QStringLiteral("usage"),
                                     QStringLiteral("%1's NVIDIA driver is %2; this Fugue's CUDA helper needs %3 or newer. The helper there is left as it is.")
                                         .arg(show(options.host))
                                         .arg(driver)
                                         .arg(kCudaMinDriver),
                                     QStringLiteral("Update the driver, or remove and pair it again to use the Vulkan helper."));
        else if (!state.vulkanLoader)
            plan.problems << problem(QStringLiteral("usage"),
                                     QStringLiteral("%1's NVIDIA driver is %2, older than the %3 the CUDA helper (CUDA 13.0) needs, and the host has no Vulkan loader "
                                                    "(libvulkan.so.1) for the Vulkan helper.")
                                         .arg(show(options.host))
                                         .arg(driver)
                                         .arg(kCudaMinDriver),
                                     QStringLiteral("Update the driver to %1 or newer, or install the Vulkan loader there (vulkan-icd-loader or libvulkan1).").arg(kCudaMinDriver));
        else
            plan.problems << warning(QStringLiteral("The NVIDIA driver on the host is %1, older than the %2 the CUDA helper (CUDA 13.0) needs: the Vulkan helper is installed instead, which is slower.")
                                         .arg(driver)
                                         .arg(kCudaMinDriver),
                                     QStringLiteral("Update the driver to %1 or newer and pair again for the CUDA helper.").arg(kCudaMinDriver));
    }
    if (!state.os.isEmpty() && state.os != QLatin1String("Linux"))
        plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host runs %1; the helper needs Linux.").arg(show(state.os)));
    if (options.ssh && state.serviceActive)
        plan.problems << warning(QStringLiteral("%1 also runs Fugue's helper service; two helpers share its GPU memory").arg(options.host),
                                 QStringLiteral("The service keeps running its old program until it restarts."));
    if (!options.ssh && !state.systemdUser)
        plan.problems << problem(QStringLiteral("usage"), QStringLiteral("`systemctl --user` does not work on the host, so it cannot run the helper as a user service."),
                                 QStringLiteral("Log in on the host once so that a user session exists, then run `fugue pair` again."));
    if (options.ssh) {
        // Nothing of the unit matters here.
    } else if (state.dropInExec)
        plan.problems << problem(QStringLiteral("usage"), QStringLiteral("A drop-in on the host sets ExecStart for fugue-helper.service (%1), which would override what is written here.").arg(show(state.dropIns.join(QStringLiteral(", ")))),
                                 QStringLiteral("Remove that drop-in (or its ExecStart), then run `fugue pair` again."));
    else if (!state.dropIns.isEmpty())
        plan.problems << warning(QStringLiteral("Drop-ins also apply to fugue-helper.service: %1.").arg(show(state.dropIns.join(QStringLiteral(", ")))));
    if (!options.ssh && !state.unitExtra.isEmpty())
        plan.problems << warning(QStringLiteral("The existing unit has arguments this command does not keep: %1.").arg(show(state.unitExtra.join(QLatin1Char(' ')))));

    // Where it listens: an address named, else the tailnet's, else the one the unit has now; a literal IP, never every interface.
    QString listen;
    const auto chooseListen = [&](const QString &address, const QString &from) {
        const AddressKind kind = classifyAddress(address);
        if (kind == AddressKind::Refused) {
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("%1 (%2) cannot be the helper's address: it must be one literal IP address, never every interface.").arg(from, show(address)),
                                     QStringLiteral("Use the host's tailnet address (`tailscale ip -4`) with --listen."));
            return;
        }
        listen = address.trimmed();
        if (kind == AddressKind::Other && !options.allowOtherAddress)
            plan.confirmAddress = listen;
    };
    // An ssh host has no address, port or tailnet: Fugue starts the helper per session on the host's loopback.
    if (!options.ssh) {
        if (!options.listen.isEmpty())
            chooseListen(options.listen, QStringLiteral("--listen"));
        else if (!state.tailnetIp.isEmpty())
            chooseListen(state.tailnetIp, QStringLiteral("The host's `tailscale ip -4`"));
        else if (!state.unitListen.isEmpty())
            chooseListen(state.unitListen, QStringLiteral("The existing unit's address"));
        else
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host has no tailnet address (`tailscale ip -4` gave none), and the helper must not listen on every interface."),
                                     QStringLiteral("Join the host to your tailnet, or name the address to bind with --listen <address>."));
    }
    const int port = options.port > 0 ? options.port : state.unitPort > 0 ? state.unitPort : kPairDefaultPort;
    if (!options.ssh && (port < 1 || port > 65535))
        plan.problems << problem(QStringLiteral("usage"), QStringLiteral("%1 is not a port.").arg(port));

    // The program.
    QString asset, sha256;
    if (options.source == PairOptions::Source::Release) {
        QString why;
        asset = releaseAssetFor(state, &why);
        if (asset.isEmpty()) {
            plan.problems << problem(QStringLiteral("usage"), show(why));
        } else if (options.releaseBase.isEmpty()) {
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("There is no release to take the helper from."));
        } else {
            sha256 = options.assetSha256.value(asset);
            if (sha256.isEmpty())
                plan.problems << problem(QStringLiteral("release_unverified"), QStringLiteral("The signed SHA256SUMS of the %1 lists no %2.").arg(releaseLabel(options), asset),
                                         QStringLiteral("Nothing was changed. The asset may not be built yet; use --build to build it on the host."));
        }
        for (const QString &tool : {QStringLiteral("curl"), QStringLiteral("zstd"), QStringLiteral("tar")}) {
            const bool have = tool == QLatin1String("curl") ? state.curl : tool == QLatin1String("zstd") ? state.zstd : state.tar;
            if (!have)
                plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host has no `%1`, which installing a release asset needs.").arg(tool));
        }
    } else {
        if (!state.nvidia)
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host has no NVIDIA GPU (nvidia-smi answers nothing); --build makes the CUDA helper."));
        else if (!state.nvcc)
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host has no CUDA toolkit (nvcc), which building the helper needs."), QStringLiteral("Install it there."));
        // curl, unzip and xz fetch and unpack ONNX Runtime's CUDA bundle (onnxRuntimeFetchScript).
        const QList<QPair<QString, bool>> tools{{QStringLiteral("bash"), state.bash}, {QStringLiteral("cmake"), state.cmake}, {QStringLiteral("tar"), state.tar},
                                                {QStringLiteral("curl"), state.curl}, {QStringLiteral("unzip"), state.unzip}, {QStringLiteral("xz"), state.xz}};
        for (const auto &[tool, have] : tools)
            if (!have)
                plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The host has no `%1`, which building the helper needs.").arg(tool));
        if (options.sourceRoot.isEmpty())
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("--build needs the helper's sources, and this Fugue is not running from a checkout."));
        else if (!options.allowDirty && (!options.sourceIsGit || options.sourceDirty))
            plan.problems << problem(QStringLiteral("usage"),
                                     options.sourceIsGit ? QStringLiteral("helper/ or bin/build-helper have changes that are not committed, and --build sends what is committed (HEAD).")
                                                         : QStringLiteral("The sources are not a git checkout, so there is no HEAD to send."),
                                     QStringLiteral("Commit them, or add --dirty to send the files as they are."));
    }
    plan.asset = asset;

    // The model folders.
    QStringList roots;
    if (options.ssh) {
        // Optional: an ssh host's own default is the usual folders that exist. Named ones are kept in the entry.
        for (const QString &root : options.models) {
            const QString expanded = expandRoot(root, state.home);
            if (!expanded.startsWith(QLatin1Char('/')) || !safeRoot(expanded))
                plan.problems << problem(QStringLiteral("usage"), QStringLiteral("\"%1\" cannot be a model folder: use an absolute path (or ~/...) of letters, digits and . _ + - @ , = / , not / itself.").arg(show(root)));
            else if (!roots.contains(expanded))
                roots << expanded;
        }
    } else if (!options.models.isEmpty()) {
        for (const QString &root : options.models) {
            const QString expanded = expandRoot(root, state.home);
            if (!expanded.startsWith(QLatin1Char('/')) || !safeRoot(expanded))
                plan.problems << problem(QStringLiteral("usage"), QStringLiteral("\"%1\" cannot be a model folder: use an absolute path (or ~/...) of letters, digits and . _ + - @ , = / , not / itself.").arg(show(root)));
            else if (!roots.contains(expanded))
                roots << expanded;
        }
    } else if (!state.unitModels.isEmpty()) {
        for (const QString &root : state.unitModels) {
            if (!safeRoot(root))
                plan.problems << problem(QStringLiteral("usage"), QStringLiteral("The existing unit's model folder \"%1\" is not one this command can write back safely.").arg(show(root)),
                                         QStringLiteral("Name the folders with --models <dir>[:<dir>...]."));
            else if (!roots.contains(root))
                roots << root;
        }
    } else if (!state.candidateFolders.isEmpty()) {
        for (const QString &folder : state.candidateFolders)
            if (safeRoot(folder))
                plan.candidates << folder;
        plan.needsModels = !plan.candidates.isEmpty();
        if (!plan.needsModels)
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("No model folder is known on the host."), QStringLiteral("Name them with --models <dir>[:<dir>...]."));
    } else {
        plan.problems << problem(QStringLiteral("usage"), QStringLiteral("No model folder is known on the host and none was found at the usual places."),
                                 QStringLiteral("Name them with --models <dir>[:<dir>...]."));
    }
    for (const QPair<QString, QString> &link : state.outsideLinks)
        if (!options.ssh && !underAny(link.second, roots) && !plan.linkTargets.contains(link.second))
            plan.linkTargets << link.second;
    QStringList offerable, refused;
    for (const QString &target : std::as_const(plan.linkTargets))
        (offerableRoot(target, state.home) ? offerable : refused) << target;
    if (options.addLinkTargets) {
        roots << offerable;
        plan.linkTargets.clear();
        if (!refused.isEmpty())
            plan.problems << warning(QStringLiteral("Not added (the host's home, a folder of dot files or a name the unit cannot carry): %1.").arg(show(refused.join(QStringLiteral(", ")))));
    } else {
        plan.linkTargets = offerable;
        if (!plan.linkTargets.isEmpty() && !roots.isEmpty())
            plan.problems << warning(QStringLiteral("%1 link(s) under the model folders lead outside them; the helper refuses them: %2.")
                                         .arg(state.outsideLinks.size()).arg(show(plan.linkTargets.join(QStringLiteral(", ")))),
                                     QStringLiteral("Add those folders to --models to serve them."));
        if (!refused.isEmpty())
            plan.problems << warning(QStringLiteral("Links also lead to folders that are not offered (the host's home, dot folders): %1.").arg(show(refused.join(QStringLiteral(", ")))));
    }
    plan.roots = roots;

    if (hasErrors(plan.problems) || plan.needsModels || !plan.confirmAddress.isEmpty())
        return plan;

    if (options.ssh) {
        plan.provider.address = QStringLiteral("ssh://") + options.host;
        plan.provider.settings.insert(QStringLiteral("helper"), paths.bin);
        if (!options.jump.isEmpty())
            plan.provider.settings.insert(QStringLiteral("jump"), options.jump);
        if (!roots.isEmpty())
            plan.provider.settings.insert(QStringLiteral("models"), roots.join(QLatin1Char(':')));
        // A NEW ssh entry with no cache of its own gets one, so "Get it on <host>" and uploads are offered as they are on this computer.
        // The default is only a proposal: the save step drops it for an entry that exists (one whose cache was emptied stays empty), and
        // it is left out quietly when it is unsafe (a home of "/") or would sit inside or around a model folder, which the helper refuses.
        plan.cacheDefaulted = options.cache.isEmpty();
        const QString cache = expandRoot(plan.cacheDefaulted ? QStringLiteral("~/fugue-cache") : options.cache, state.home);
        const bool usable = cache.startsWith(QLatin1Char('/')) && safeRoot(cache);
        const bool overlaps = plan.cacheDefaulted && std::any_of(roots.cbegin(), roots.cend(), [&](const QString &root) {
            return cache == root || cache.startsWith(root + QLatin1Char('/')) || root.startsWith(cache + QLatin1Char('/'));
        });
        if (!usable && !plan.cacheDefaulted)
            plan.problems << problem(QStringLiteral("usage"), QStringLiteral("\"%1\" cannot be a cache folder: use an absolute path (or ~/...) of letters, digits and . _ + - @ , = / , not / itself.").arg(show(options.cache)));
        else if (usable && !overlaps)
            plan.provider.settings.insert(QStringLiteral("cache"), cache);
        if (hasErrors(plan.problems))
            return plan;
        plan.steps << remote(QStringLiteral("Make the folders"), QStringLiteral("mkdir -p %1").arg(shellQuote(paths.lib)));
    } else {
        plan.unitText = pairUnitText(paths.bin, listen, port, roots, paths.key, state.unitKept);
        const QString address = listen.contains(QLatin1Char(':')) ? QStringLiteral("[%1]").arg(listen) : listen;
        plan.provider.address = QStringLiteral("http://%1:%2").arg(address).arg(port);
        plan.steps << remote(QStringLiteral("Make the folders"),
                             QStringLiteral("mkdir -p %1 %2 && (umask 077 && mkdir -p %3)").arg(shellQuote(paths.lib), shellQuote(dirOf(paths.unit)), shellQuote(dirOf(paths.key))));
    }
    // `fugue pair` installed it, so Fugue may keep it up to date (engine/helper_update.h); a hand-made entry has no such mark and is
    // never touched. The ssh host is how to reach it again (a paired entry's address is the helper's, not ssh's).
    // `source` says where the program came from: an automatic update never replaces a build of the person's own (helperUpdateOffer).
    plan.provider.settings.insert(QStringLiteral("managed"), QJsonObject{{"by", "fugue pair"},
                                                                         {"host", options.host},
                                                                         {"source", options.source == PairOptions::Source::Build ? "build" : "release"}});
    if (options.source == PairOptions::Source::Release) {
        PairStep stageStep = remote(QStringLiteral("Download %1 from the %2 and check it against its signed SHA256SUMS (sha256 %3)").arg(asset, releaseLabel(options), sha256.left(12) + QStringLiteral("...")),
                                    releaseStageScript(options, asset, sha256, paths, backend));
        stageStep.showOutput = true;
        plan.steps << stageStep;
    } else {
        PairStep upload = remote(QStringLiteral("Copy helper/ and bin/build-helper to the host (the build folder %1 stays, so the next upgrade builds incrementally)").arg(show(paths.build)),
                                 QStringLiteral("rm -rf %1/helper %1/bin && mkdir -p %1 && tar -xf - -C %1").arg(shellQuote(paths.build)));
        if (options.allowDirty) {
            upload.localStdinArgv = {QStringLiteral("tar"), QStringLiteral("-cf"), QStringLiteral("-"), QStringLiteral("--exclude=helper/build*"), QStringLiteral("helper"), QStringLiteral("bin/build-helper")};
            upload.stdinNote = QStringLiteral("helper/ and bin/build-helper as they are on disk (tar)");
        } else {
            upload.localStdinArgv = {QStringLiteral("git"), QStringLiteral("archive"), QStringLiteral("--format=tar"), QStringLiteral("HEAD"), QStringLiteral("--"), QStringLiteral("helper"), QStringLiteral("bin/build-helper")};
            upload.stdinNote = QStringLiteral("helper/ and bin/build-helper at HEAD (git archive)");
        }
        upload.localStdinDir = options.sourceRoot;
        plan.steps << upload;
        PairStep fetch = remote(QStringLiteral("Download ONNX Runtime's CUDA build and the NVIDIA libraries it loads, as the release tarball carries them "
                                               "(helper/onnxruntime.pins, each checked against its sha256; kept in %1 for the next upgrade)")
                                    .arg(show(paths.build + QStringLiteral("/onnxruntime-downloads"))),
                                onnxRuntimeFetchScript(options, paths));
        fetch.showOutput = true;
        plan.steps << fetch;
        // Against the pinned headers, never the host's own: the bundled library must be at least their version (helper/CMakeLists.txt).
        PairStep build = remote(QStringLiteral("Build the CUDA helper (it can take an hour the first time)"),
                                QStringLiteral("cd %1 && %2bin/build-helper cuda -DFUGUE_HELPER_ONNXRUNTIME=ON -DFUGUE_ONNXRUNTIME_INCLUDE=%3")
                                    .arg(shellQuote(paths.build), options.jobsNice ? QStringLiteral("nice -n 15 ") : QString(),
                                         shellQuote(paths.build + QStringLiteral("/onnxruntime/include"))));
        build.showOutput = true;
        plan.steps << build;
        plan.steps << remote(QStringLiteral("Stage the built helper and ONNX Runtime's CUDA libraries (lib/)"),
                             buildStageScript(paths));
    }
    if (options.ssh) {
        // From here on a failure puts the old program and libraries back (or, on a first install, removes what was put there).
        plan.rollbackFrom = plan.steps.size();
        plan.steps << remote(QStringLiteral("Switch to the new program (what it replaces is kept as .prev; a failure from here on, or a helper that does not answer, puts it back)"),
                             switchScript(paths, backend, false));
        plan.rollback = remote(QStringLiteral("Put the previous helper back"), rollbackScript(paths, false));
        plan.cleanup = remote(QStringLiteral("Remove this run's marker"), QStringLiteral("rm -f %1").arg(shellQuote(paths.marker)));
    } else {
        plan.steps << remote(QStringLiteral("Make a key if the host has none"),
                             QStringLiteral("if [ -s %1 ]; then echo 'the key file is there'; else\n"
                                            "  (umask 077 && head -c 32 /dev/urandom | od -An -vtx1 | tr -d ' \\n' > %1.new) && mv -f %1.new %1\n"
                                            "fi\n"
                                            "chmod 600 %1")
                                 .arg(shellQuote(paths.key)));
        PairStep readKey;
        readKey.kind = PairStep::Kind::ReadKey;
        readKey.title = QStringLiteral("Read the key back (it is not shown)");
        readKey.command = QStringLiteral("echo %1\nhead -n 1 %2").arg(shellQuote(QString::fromLatin1(kKeyMarker)), shellQuote(paths.key));
        readKey.changes = false;
        plan.steps << readKey;
        // From here on a failure puts the old program, libraries and unit back.
        plan.rollbackFrom = plan.steps.size();
        plan.steps << remote(QStringLiteral("Switch to the new program (what it replaces is kept as .prev; a failure from here on, or a helper that does not answer, puts it back)"), switchScript(paths, backend));
        PairStep unit = remote(QStringLiteral("Write the unit"),
                               QStringLiteral("set -e\ncat > %1.new\nmv -f %1.new %1").arg(shellQuote(paths.unit)));
        unit.stdinBytes = plan.unitText.toUtf8();
        unit.stdinNote = QStringLiteral("the unit file below (%1 lines)").arg(plan.unitText.count(QLatin1Char('\n')));
        plan.steps << unit;
        if (options.enableLinger && !state.linger)
            plan.steps << remote(QStringLiteral("Let the helper run without a login session"), QStringLiteral("loginctl enable-linger \"$(id -un)\""));
        plan.steps << remote(QStringLiteral("Enable and start the helper"),
                             QStringLiteral("set -e\nsystemctl --user daemon-reload\nsystemctl --user enable fugue-helper.service\nsystemctl --user restart fugue-helper.service\n"
                                            "for i in $(seq 1 30); do systemctl --user is-active --quiet fugue-helper.service && break; sleep 1; done\n"
                                            "if ! systemctl --user is-active --quiet fugue-helper.service; then\n"
                                            "  journalctl --user -u fugue-helper.service -n 15 --no-pager >&2 || true\n"
                                            "  echo 'fugue-helper.service is not running' >&2\n"
                                            "  exit 1\n"
                                            "fi"));
        plan.rollback = remote(QStringLiteral("Put the previous helper back"), rollbackScript(paths));
        plan.cleanup = remote(QStringLiteral("Remove this run's marker"), QStringLiteral("rm -f %1").arg(shellQuote(paths.marker)));
    }
    PairStep save;
    save.kind = PairStep::Kind::SaveProvider;
    save.title = QStringLiteral("Add or update the provider \"%1\" here (%2)").arg(name, plan.provider.address);
    plan.steps << save;
    return plan;
}

// --- ssh -------------------------------------------------------------------------------------------

SshShell::SshShell(QString host, std::function<bool()> cancelled, QString jump) : m_cancelled(std::move(cancelled)) {
    m_target.destination = std::move(host);
    m_target.jump = std::move(jump);
}

SshShell::SshShell(SshHost host, std::function<bool()> cancelled) : m_target(std::move(host)), m_cancelled(std::move(cancelled)) {}

bool SshShell::validHost(const QString &host) {
    static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9_][A-Za-z0-9._@:-]*$"));
    return ok.match(host).hasMatch();
}

QStringList SshShell::arguments() const {
    QStringList arguments{QStringLiteral("-o"), QStringLiteral("BatchMode=yes"), QStringLiteral("-o"), QStringLiteral("ConnectTimeout=15"),
                          QStringLiteral("-o"), QStringLiteral("ServerAliveInterval=30")};
    arguments << sshTargetArguments(m_target);
    return arguments << QStringLiteral("--") << m_target.destination << QStringLiteral("/bin/sh -s");
}

QByteArray SshShell::scriptFor(const QString &command, const QByteArray &payload) {
    // A delimiter that no line of the command has.
    QString tag = QStringLiteral("FUGUE_PAIR_EOF");
    for (int n = 0; command.contains(QLatin1Char('\n') + tag + QLatin1Char('\n')) || command.startsWith(tag + QLatin1Char('\n')) || command.endsWith(QLatin1Char('\n') + tag); ++n)
        tag = QStringLiteral("FUGUE_PAIR_EOF_%1").arg(n);
    QByteArray out = "set -e\n";
    out += "d=$(mktemp -d \"${TMPDIR:-/tmp}/fugue-pair-run.XXXXXX\") || exit 1\n"
           "trap 'rm -rf \"$d\"' EXIT\n";
    out += "cat > \"$d/script\" <<'" + tag.toUtf8() + "'\n" + command.toUtf8() + "\n" + tag.toUtf8() + "\n";
    if (!payload.isEmpty())
        out += "base64 -d > \"$d/stdin\" <<'FUGUE_PAIR_PAYLOAD'\n" + payload.toBase64(QByteArray::Base64Encoding) + "\nFUGUE_PAIR_PAYLOAD\n";
    else
        out += ": > \"$d/stdin\"\n";
    out += "/bin/sh \"$d/script\" < \"$d/stdin\"\n";
    return out;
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
    if (!validSshTarget(m_target)) {
        result.exitCode = -1;
        result.err = QStringLiteral("the ssh port, key or known_hosts file is not one ssh can take");
        return result;
    }
    QProcess process;
    process.start(sshProgram(), arguments());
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
    const QByteArray sendBytes = scriptFor(command, stdinBytes);
    qint64 sent = 0;
    while (process.state() != QProcess::NotRunning) {
        if (m_cancellable && m_cancelled && m_cancelled()) {
            process.kill();
            process.waitForFinished(2000);
            result.exitCode = -1;
            result.err = QStringLiteral("stopped");
            return result;
        }
        if (sent < sendBytes.size()) {
            sent += process.write(sendBytes.mid(sent, 65536));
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
    // fugue_room's refusal for want of room (exit 7; curl's own 7 lacks the line): what to do, not the step's title, its exit code or the rerun hint.
    static const QRegularExpression noRoom(
        QStringLiteral("not enough free space in (.+): it needs about (\\d+) MB there \\([^)]*\\), and (\\d+) MB are free"));
    if (result.exitCode == 7)
        if (const QRegularExpressionMatch room = noRoom.match(result.err); room.hasMatch())
            return problem(QStringLiteral("setup_failed"),
                           QStringLiteral("The host has too little free space for the helper: it needs about %1 MB in %2 and has %3 MB free there, so free some space there and try again.")
                               .arg(room.captured(2), show(room.captured(1)), room.captured(3)));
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

namespace {

// The entry's settings with what this run gives over them. A `helper` path the person set by hand stays (the program was installed at the
// default place; a note says so), so an upgrade never points the entry somewhere the person did not choose. A path that is Fugue's own
// install of another backend (a fugue-helper-<backend> in the folder this run installs to) is not the person's: it follows the new program,
// or an install that switched backend (CUDA to Vulkan below the driver floor) would check a program that is gone.
bool ownInstallOfAnotherBackend(const QString &kept, const QString &installed) {
    const QFileInfo was(kept), now(installed);
    return was.path() == now.path() && was.fileName().startsWith(QLatin1String("fugue-helper-")) && !was.fileName().endsWith(QLatin1String(".prev"));
}

QJsonObject mergedSettings(QJsonObject kept, const QJsonObject &given, QStringList *notes, bool keepCache = false) {
    for (auto it = given.constBegin(); it != given.constEnd(); ++it) {
        if (keepCache && it.key() == QLatin1String("cache"))
            continue; // the cache here was only the default for a new entry: an existing entry's own stays, an emptied one too
        if (it.key() == QLatin1String("helper") && !kept.value(it.key()).toString().isEmpty() && kept.value(it.key()).toString() != it.value().toString()
            && !ownInstallOfAnotherBackend(kept.value(it.key()).toString(), it.value().toString())) {
            if (notes)
                *notes << QStringLiteral("The entry's helper path %1 is kept; the program was installed at %2.").arg(kept.value(it.key()).toString(), it.value().toString());
            continue;
        }
        kept.insert(it.key(), it.value());
    }
    return kept;
}

} // namespace

PairOutcome rollbackPairing(const PairPlan &plan, RemoteShell &shell, const PairCallbacks &callbacks) {
    PairOutcome outcome;
    if (plan.rollback.command.isEmpty())
        return outcome;
    if (callbacks.stepStarted)
        callbacks.stepStarted(-1, plan.rollback);
    std::function<void(const QString &)> shown;
    if (callbacks.line || callbacks.progress)
        shown = lineSink(callbacks);
    shell.setCancellable(false);
    const RemoteResult result = shell.run(plan.rollback.command, {}, shown);
    shell.setCancellable(true);
    if (result.exitCode != 0) {
        outcome.errors << stepFailed(plan.rollback, result);
        return outcome;
    }
    outcome.rolledBack = !QString::fromUtf8(result.out).contains(QStringLiteral("nothing to go back to"));
    outcome.ok = true;
    return outcome;
}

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
            if (plan.rollbackFrom >= 0 && index > plan.rollbackFrom) { // the switch happened: leave nothing half done
                const PairOutcome back = rollbackPairing(plan, shell, callbacks);
                outcome.rolledBack = back.rolledBack;
                outcome.errors << back.errors;
            }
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
            std::function<void(const QString &)> shown;
            if (step.kind != PairStep::Kind::ReadKey && (callbacks.line || callbacks.progress))
                shown = lineSink(callbacks);
            const RemoteResult result = shell.run(step.command, stdinBytes, shown);
            if (result.exitCode != 0) {
                outcome.errors << stepFailed(step, result);
                ok = false;
            } else if (step.kind == PairStep::Kind::ReadKey) {
                // After the marker, whatever a login banner printed before it: one line of at least 32 lowercase hex digits.
                static const QRegularExpression hex(QStringLiteral("^[0-9a-f]{32,}$"));
                const QStringList lines = QString::fromUtf8(result.out).split(QLatin1Char('\n'));
                const int marker = lines.indexOf(QString::fromLatin1(kKeyMarker));
                key = marker >= 0 ? lines.value(marker + 1).trimmed() : QString();
                if (!hex.match(key).hasMatch()) {
                    key.clear();
                    outcome.errors << problem(QStringLiteral("setup_failed"), QStringLiteral("The key file on the host does not hold a key of 32 or more hex digits on its first line."),
                                              QStringLiteral("Move it away and run `fugue pair` again to have one made (the helper's other users would need the new key)."));
                    ok = false;
                }
            }
            break;
        }
        case PairStep::Kind::SaveProvider:
        case PairStep::Kind::RemoveProvider: {
            if (step.kind == PairStep::Kind::SaveProvider) {
                // A provider of another type with this name is never overwritten: said before the helper is asked to answer.
                const Result<QList<ProviderInstance>> existing = loadProviderInstances(providersPath);
                const auto other = existing ? std::find_if(existing.value().cbegin(), existing.value().cend(),
                                                           [&](const ProviderInstance &each) { return each.name == provider.name && each.type != provider.type; })
                                            : QList<ProviderInstance>::const_iterator();
                if (existing && other != existing.value().cend()) {
                    outcome.errors << problem(QStringLiteral("invalid_document"), QStringLiteral("A provider named \"%1\" exists and is a %2, not a %3.").arg(provider.name, other->type, provider.type),
                                              QStringLiteral("Pick another name with --name."));
                    ok = false;
                    break;
                }
            }
            if (step.kind == PairStep::Kind::SaveProvider && callbacks.verify) {
                // The helper must answer before the entry is written, so the entry here always matches the helper that runs.
                // The candidate is the entry as it will be saved: an ssh host's kept settings (its jump host) are needed to reach it.
                ProviderInstance candidate = provider;
                candidate.key = key;
                if (const Result<QList<ProviderInstance>> existing = loadProviderInstances(providersPath); existing)
                    for (const ProviderInstance &each : existing.value())
                        if (each.name == provider.name) {
                            candidate.settings = mergedSettings(each.settings, provider.settings, nullptr, plan.cacheDefaulted);
                        }
                const Errors verdict = callbacks.verify(candidate);
                if (hasErrors(verdict)) {
                    outcome.errors << verdict;
                    if (!callbacks.confirmRollback || callbacks.confirmRollback()) {
                        const PairOutcome back = rollbackPairing(plan, shell, callbacks);
                        outcome.rolledBack = back.rolledBack;
                        outcome.errors << back.errors;
                    }
                    ok = false;
                    break;
                }
            }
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
                    outcome.errors << problem(QStringLiteral("invalid_document"), QStringLiteral("A provider named \"%1\" exists and is a %2, not a %3.").arg(provider.name, found->type, provider.type),
                                              QStringLiteral("Pick another name with --name."));
                    ok = false;
                    break;
                }
                if (found != instances.end()) {
                    ProviderInstance updated = *found;
                    updated.address = provider.address;
                    updated.key = provider.key;
                    updated.enabled = true;
                    updated.settings = mergedSettings(found->settings, provider.settings, &outcome.notes, plan.cacheDefaulted); // what was given; the rest of the entry stays
                    *found = updated;
                    provider = updated;
                } else {
                    instances.append(provider);
                }
            } else {
                if (found == instances.end())
                    break; // nothing here to remove
                if (found->type != provider.type) {
                    outcome.errors << problem(QStringLiteral("invalid_document"), QStringLiteral("\"%1\" is a %2, not a %3, so it is left alone.").arg(provider.name, found->type, provider.type));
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
        if (!ok) {
            const bool remoteStep = step.kind == PairStep::Kind::Remote || step.kind == PairStep::Kind::ReadKey;
            if (remoteStep && plan.rollbackFrom >= 0 && index >= plan.rollbackFrom) {
                const PairOutcome back = rollbackPairing(plan, shell, callbacks);
                outcome.rolledBack = back.rolledBack;
                outcome.errors << back.errors;
                if (back.rolledBack)
                    outcome.errors << problem(QStringLiteral("setup_failed"), QStringLiteral("The previous helper was put back."));
            }
            return outcome;
        }
        ++outcome.stepsDone;
    }
    if (!plan.cleanup.command.isEmpty())
        shell.run(plan.cleanup.command, {}, {}); // best effort: a marker left over is removed by the next switch
    outcome.ok = true;
    outcome.provider = outcome.removed ? ProviderInstance() : provider;
    return outcome;
}

namespace {
QString pairHostLockPath(const QString &host) {
    const QString dir = stateDir() + QStringLiteral("/pair-locks");
    QDir().mkpath(dir);
    const QString name = QString::fromLatin1(QCryptographicHash::hash(host.toUtf8(), QCryptographicHash::Sha256).toHex().left(16));
    return dir + QLatin1Char('/') + name + QStringLiteral(".lock");
}
} // namespace

PairHostLock::PairHostLock(const QString &host, int waitMs) : m_host(host) {
    m_file = std::make_unique<QLockFile>(pairHostLockPath(host));
    m_file->setStaleLockTime(0); // only a dead process's lock is stale: a pairing can take an hour (a build on the host)
    m_locked = m_file->tryLock(std::max(0, waitMs));
}

qint64 PairHostLock::holder(const QString &host, qint64 maxAgeMs) {
    const QString path = pairHostLockPath(host);
    const QLockFile file(path);
    qint64 pid = 0;
    QString hostname, appname;
    if (!file.getLockInfo(&pid, &hostname, &appname))
        return 0; // no lock file, or one that does not read (QLockFile takes that over too)
    if (maxAgeMs > 0 && QFileInfo(path).lastModified().msecsTo(QDateTime::currentDateTime()) > maxAgeMs)
        return 0; // older than any holder may take
    if (!hostname.isEmpty() && hostname != QSysInfo::machineHostName())
        return -1; // another computer's (a shared home): QLockFile never judges it stale either
#ifdef Q_OS_UNIX
    if (pid <= 0 || (::kill(pid_t(pid), 0) == -1 && errno == ESRCH))
        return 0;
#endif
#ifdef Q_OS_LINUX
    // The pid may be another program's now: QLockFile compares the program's name with the one it wrote.
    // An unreadable link is a gone process to it, and an exe replaced since it started ends in " (deleted)".
    QString exe = QFile::symLinkTarget(QStringLiteral("/proc/%1/exe").arg(pid));
    if (exe.isEmpty())
        return 0;
    if (exe.endsWith(QLatin1String(" (deleted)")))
        exe.chop(10);
    QFileInfo app(appname);
    if (app.isSymLink())
        app.setFile(app.symLinkTarget());
    if (QFileInfo(exe).fileName() != app.fileName())
        return 0;
#endif
    return pid;
}

PairHostLock::~PairHostLock() {
    if (m_locked)
        m_file->unlock();
}

Error PairHostLock::busy() const {
    return problem(QStringLiteral("host_busy"), QStringLiteral("Another `fugue pair` or update of %1 is running on this computer.").arg(show(m_host)),
                   QStringLiteral("Nothing was changed. Wait for it to end, then run this again."));
}

} // namespace fugue
