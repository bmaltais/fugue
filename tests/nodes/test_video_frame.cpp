// Video Frame: the frame a position picks, and picking it by hand (spec 9.10): the run waits at the node, and Use this frame (Continue,
// compiled as the canvas starts it: from the node, the seed before it held, `approved` and `resume` = stored) goes on with the frame
// at `position` while the video comes from the cache. The clips are three solid frames, red, green and blue (or blue, green, red),
// made with ffmpeg's lavfi sources, so the colour of the picture names the frame taken.

#include <QDir>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include "../engine/scheduler_support.h"
#include "engine/file_hashes.h"
#include "engine/frame_pick.h"
#include "engine/media.h"
#include "engine/registry.h"
#include "engine/vips.h"
#include "nodes/builtin.h"
#include "nodes/kernels.h"

#include <vips/vips8>

using namespace fugue;
using namespace fugue::test;

namespace {

// The channel (0 red, 1 green, 2 blue) a picture is brightest in.
int brightest(const vips::VImage &image) {
    int best = 0;
    for (int band = 1; band < 3; ++band)
        if (image.extract_band(band).avg() > image.extract_band(best).avg())
            best = band;
    return best;
}

// Video before a Video Frame picking by hand, and what follows it. `clip` stands for a generator with a randomized seed (MiniMax's
// orbit): seed 1000 makes `first`, any other `second`. `eye` says which colour the frame is.
const QByteArray kPick =
    "{'clip': {'type': 'fugue/clip', 'version': '1.0.0', 'inputs': {'seed': {'auto': 'random'}}},"
    " 'frame': {'type': 'fugue/video-frame', 'version': '1.0.0', 'inputs': {'video': {'from': 'clip.video'}, 'position': 0, 'mode': 'Pick by hand'}},"
    " 'eye': {'type': 'fugue/eye', 'version': '1.0.0', 'inputs': {'image': {'from': 'frame.image'}}},"
    " 'out': {'type': 'fugue/save', 'version': '1.0.0', 'inputs': {'value': {'from': 'eye.text'}}}}";

void addTypes(World &world, const MediaHandle &first, const MediaHandle &second) {
    QFile file(QStringLiteral(":/fugue/nodes/video-frame/node.json"));
    if (!file.open(QIODevice::ReadOnly))
        qFatal("the video-frame manifest is not in the resources");
    if (const Errors errors = world.registry.addManifest(QJsonDocument::fromJson(file.readAll()).object()); hasErrors(errors))
        qFatal("bad video-frame manifest: %s", qPrintable(World::dump(errors)));
    nodes::addVideoFrameKernels(world.kernels);
    world.type("fugue/clip",
               "'inputs': [{'name': 'seed', 'type': 'number', 'integer': true, 'widget': 'seed', 'min': 0, 'max': 9999}],"
               "'outputs': [{'name': 'video', 'type': 'video'}]",
               [first, second](const NodeContext &context) -> Result<Values> {
                   return Values{{"video", Value(context.input("seed").number() == 1000 ? first : second)}};
               });
    world.type("fugue/eye", "'inputs': [{'name': 'image', 'type': 'image'}], 'outputs': [{'name': 'text', 'type': 'text'}]",
               [](const NodeContext &context) -> Result<Values> {
                   return Values{{"text", Value(QString::number(brightest(context.input("image").media().image().value())))}};
               });
}

CompiledGraph compiled(World &world, const CompileOptions &options = {}) {
    const Result<Document> document = Document::fromJson(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", json(kPick)}}}});
    if (!document)
        qFatal("test document is invalid: %s", qPrintable(World::dump(document.errors())));
    const Compilation compilation = compile(*document, world.registry, options);
    if (!compilation.ok())
        qFatal("test graph does not compile: %s", qPrintable(World::dump(compilation.errors())));
    return *compilation;
}

QStringList heldBy(const Ran &ran, const QString &node) {
    for (const QJsonObject &event : ran.events)
        if (event.value("event").toString() == QLatin1String("node.waiting") && event.value("node").toString() == node) {
            QStringList held;
            for (const QJsonValue &hash : event.value("held").toArray())
                held << hash.toString();
            return held;
        }
    return {};
}

// Use this frame as the canvas starts it: Run from here on the node, the seed before it held, the video approved, the frame at `position`.
CompileOptions useThisFrame(const QJsonValue &seed, const QString &approved, double position) {
    CompileOptions options;
    options.from = QStringLiteral("frame");
    options.overrides = {InputOverride{"clip", "seed", InputValue::literal(seed)}, InputOverride{"frame", "approved", InputValue::literal(approved)},
                         InputOverride{"frame", "position", InputValue::literal(position)},
                         InputOverride{"frame", "resume", InputValue::literal(QStringLiteral("stored"))}};
    return options;
}

} // namespace

class TestVideoFrame : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    Registry m_registry;
    Kernels m_kernels;
    FileHashes m_hashes{m_dir.filePath("hashes.json")};

    // Red, green and blue (or `reversed`), one frame each at 24 frames a second, in `container`.
    MediaHandle clip(const QString &container, bool reversed = false) {
        const QString path = m_dir.filePath(QLatin1String(reversed ? "bgr." : "rgb.") + container);
        QStringList args{"-nostdin", "-hide_banner", "-loglevel", "error", "-y"};
        QStringList colours{"red", "green", "blue"};
        if (reversed)
            std::reverse(colours.begin(), colours.end());
        for (const QString &colour : colours)
            args << "-f" << "lavfi" << "-i" << QStringLiteral("color=c=%1:s=32x32:r=1:d=1").arg(colour);
        args << "-filter_complex" << "[0][1][2]concat=n=3,settb=1/24,setpts=N,fps=24[v]"
             << "-map" << "[v]" << "-c:v" << "libx264" << "-pix_fmt" << "yuv420p" << path;
        QProcess ffmpeg;
        ffmpeg.start(QStringLiteral("ffmpeg"), args);
        if (!ffmpeg.waitForFinished(30000) || ffmpeg.exitCode() != 0)
            qFatal("cannot make %s: %s", qPrintable(path), ffmpeg.readAllStandardError().constData());
        const Result<MediaHandle> probed = MediaHandle::probe(MediaType::Video, path, m_hashes);
        if (!probed)
            qFatal("cannot probe %s", qPrintable(path));
        return probed.value();
    }

    // The kernel's call on `video` at `position` in `mode`.
    Result<Values> take(const MediaHandle &video, double position, const QString &mode = QStringLiteral("Use position")) {
        NodeContext c;
        c.node = QStringLiteral("t");
        c.type = m_registry.nodeType("fugue/video-frame");
        c.inputs = {{"video", Value(video)}, {"position", position}, {"mode", Value(mode)}};
        c.workDir = m_dir.filePath(QStringLiteral("work-%1-%2").arg(video.format()).arg(position));
        QDir().mkpath(c.workDir);
        c.cancelled = [] { return false; };
        c.hashes = &m_hashes;
        c.registry = &m_registry;
        return m_kernels.node("fugue/video-frame")->run(c);
    }

    // The channel (0 red, 1 green, 2 blue) the frame taken at `position` is brightest in.
    int brightestChannel(const MediaHandle &video, double position) {
        const Result<Values> r = take(video, position);
        if (!r.ok())
            qFatal("video-frame failed: %s", qPrintable(r.errors().value(0).message));
        return brightest(r.value().value("image").media().image().value());
    }

private slots:
    void initTestCase() {
        initVips();
        nodes::addBuiltinNodeTypes(m_registry);
        nodes::addBuiltinKernels(m_kernels);
    }

    // 0 is the first frame, 0.5 the middle one and 1 the true last one, in a container that counts its
    // frames (mp4) and one where they are counted by reading the packets (Matroska).
    void positionPicksTheNearestFrame_data() {
        QTest::addColumn<QString>("container");
        QTest::newRow("mp4") << QStringLiteral("mp4");
        QTest::newRow("mkv") << QStringLiteral("mkv");
    }
    void positionPicksTheNearestFrame() {
        QFETCH(QString, container);
        const MediaHandle video = clip(container);
        QCOMPARE(video.frames(), qint64(3));
        QCOMPARE(brightestChannel(video, 0.0), 0);
        QCOMPARE(brightestChannel(video, 0.5), 1);
        QCOMPARE(brightestChannel(video, 1.0), 2);
        QCOMPARE(brightestChannel(video, 0.8), 2); // 1.6 frames in: the nearest is the last
    }

    // The face writes a frame's position as framepick::position and the kernel reads it back with framepick::at: every frame of
    // every length comes back as itself, also where the fraction is not a whole number of the input's 0.05 steps.
    void aFramesPositionPicksThatFrame() {
        for (qint64 count = 1; count <= 2000; ++count)
            for (qint64 frame = 0; frame < count; ++frame)
                QCOMPARE(framepick::at(framepick::position(frame, count), count), frame);
        QCOMPARE(framepick::count(0, 2.0, 24), qint64(48)); // no count in the container: its length times its rate
        QCOMPARE(framepick::count(47, 2.0, 24), qint64(47));
        QCOMPARE(framepick::at(-1, 10), qint64(0));
        QCOMPARE(framepick::at(2, 10), qint64(9));
        const MediaHandle video = clip(QStringLiteral("mp4"));
        QCOMPARE(brightestChannel(video, framepick::position(1, 3)), 1);
    }

    // The owner's case: the run stops at the frame with the video made, the person steps to the middle frame, and Use this frame
    // goes on with it. The video is not made again and its randomized seed is the one the paused run drew.
    void pickByHandWaitsAndUseThisFrameGoesOnFromTheCache() {
        World world;
        addTypes(world, clip(QStringLiteral("mp4")), clip(QStringLiteral("mp4"), true));
        const Ran paused = world.run(compiled(world));
        QCOMPARE(paused.outcome.status, RunStatus::Ok);
        QCOMPARE(paused.outcome.waiting, QStringList{QStringLiteral("frame")});
        QCOMPARE(traceOf(paused.events, {"eye"}), QStringList{QStringLiteral("node.skipped eye waiting_for_you")});
        const QJsonValue seed = paused.state.value("auto").toObject().value("clip").toObject().value("seed");
        QCOMPARE(seed.toInteger(), qint64(1000));
        const QStringList held = heldBy(paused, "frame");
        QCOMPARE(held.size(), 1);

        world.nextSeed = 5000; // a plain run would draw another seed: another video
        const Ran resumed = world.run(compiled(world, useThisFrame(seed, held.first(), framepick::position(1, 3))));
        QCOMPARE(resumed.outcome.status, RunStatus::Ok);
        QVERIFY(resumed.outcome.waiting.isEmpty());
        QCOMPARE(resumed.outcome.outputs.value("eye").value("text").text(), QStringLiteral("1")); // green: the middle frame
        QCOMPARE(world.calls.count("clip"), 1); // the video from the cache
        QVERIFY(traceOf(resumed.events, {"clip"}).contains(QStringLiteral("node.cached clip")));

        // An approval of another video (an edit upstream made a new one) is stale: it waits again, and nothing after it runs.
        const Ran stale = world.run(compiled(world, useThisFrame(1, held.first(), 0)));
        QCOMPARE(stale.outcome.waiting, QStringList{QStringLiteral("frame")});
        QCOMPARE(world.calls.count("eye"), 1);
    }

    // Picking by hand holds one answer (a video's hash, one position), so a list of videos, which runs the node once a video, is
    // refused at once instead of waiting at every video but the approved one. Waiting, the hint names the node's own button.
    void pickByHandTakesOneVideoAndNamesItsButton() {
        const MediaHandle first = clip(QStringLiteral("mp4")), second = clip(QStringLiteral("mp4"), true);
        World world;
        addTypes(world, first, second);
        world.type("fugue/clips", "'inputs': [], 'outputs': [{'name': 'videos', 'type': 'video', 'list': true}]",
                   [first, second](const NodeContext &) -> Result<Values> { return Values{{"videos", Value::list({Value(first), Value(second)})}}; });
        const Result<Document> document = Document::fromJson(QJsonObject{
            {"fugue", 1},
            {"graph", QJsonObject{{"nodes", json("{'clips': {'type': 'fugue/clips', 'version': '1.0.0'},"
                                                 " 'frame': {'type': 'fugue/video-frame', 'version': '1.0.0', 'inputs': {'video': {'from': 'clips.videos'}, 'mode': 'Pick by hand'}},"
                                                 " 'eye': {'type': 'fugue/eye', 'version': '1.0.0', 'inputs': {'image': {'from': 'frame.image'}}},"
                                                 " 'out': {'type': 'fugue/save', 'version': '1.0.0', 'inputs': {'value': {'from': 'eye.text'}}}}")}}}});
        QVERIFY(document.ok());
        const Compilation compilation = compile(*document, world.registry, {});
        QVERIFY(compilation.ok());
        const Ran ran = world.run(*compilation);
        QVERIFY2(ran.outcome.status == RunStatus::Failed, qPrintable(traceOf(ran.events, {"frame"}).join('\n')));
        QVERIFY(ran.outcome.waiting.isEmpty());
        QCOMPARE(ran.outcome.errors.first().code, QStringLiteral("input_invalid"));
        QCOMPARE(ran.outcome.errors.first().input, QStringLiteral("video"));

        const Result<Values> waits = take(first, 0, QStringLiteral("Pick by hand"));
        QVERIFY(!waits.ok());
        QCOMPARE(waits.errors().first().code, QStringLiteral("waiting_for_you"));
        QCOMPARE(waits.errors().first().hint, QStringLiteral("Press Use this frame on the node."));
    }

    // No person on the command line: Pick by hand fails with needs_person, --continue-pauses takes the frame at Position, and the
    // default mode never waits.
    void aCommandLineNeedsAPersonOrTakesThePosition() {
        World world;
        addTypes(world, clip(QStringLiteral("mp4")), clip(QStringLiteral("mp4"), true));
        CompileOptions fail;
        fail.pauses = QStringLiteral("fail");
        const Ran failed = world.run(compiled(world, fail));
        QCOMPARE(failed.outcome.status, RunStatus::Failed);
        QCOMPARE(failed.outcome.errors.first().code, QStringLiteral("needs_person"));
        QCOMPARE(failed.outcome.errors.first().node, QStringLiteral("frame"));

        CompileOptions all;
        all.pauses = QStringLiteral("continue");
        world.nextSeed = 1000; // the first video again
        const Ran passed = world.run(compiled(world, all));
        QCOMPARE(passed.outcome.status, RunStatus::Ok);
        QCOMPARE(passed.outcome.outputs.value("eye").value("text").text(), QStringLiteral("0")); // red: position 0

        fail.overrides = {InputOverride{"frame", "mode", InputValue::literal(QStringLiteral("Use position"))}};
        const Ran plain = world.run(compiled(world, fail));
        QCOMPARE(plain.outcome.status, RunStatus::Ok);
        QVERIFY(plain.outcome.waiting.isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestVideoFrame)
#include "test_video_frame.moc"
