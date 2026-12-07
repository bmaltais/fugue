// Video Frame: the frame a position picks. The clips are three solid frames, red, green and blue, made
// with ffmpeg's lavfi sources, so the colour of the picture names the frame taken.

#include <QDir>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/file_hashes.h"
#include "engine/frame_pick.h"
#include "engine/media.h"
#include "engine/registry.h"
#include "engine/vips.h"
#include "nodes/builtin.h"
#include "nodes/kernels.h"

#include <vips/vips8>

using namespace fugue;

class TestVideoFrame : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    Registry m_registry;
    Kernels m_kernels;
    FileHashes m_hashes{m_dir.filePath("hashes.json")};

    // Red, green and blue, one frame each at 24 frames a second, in `container`.
    MediaHandle clip(const QString &container) {
        const QString path = m_dir.filePath("rgb." + container);
        QStringList args{"-nostdin", "-hide_banner", "-loglevel", "error", "-y"};
        for (const char *colour : {"red", "green", "blue"})
            args << "-f" << "lavfi" << "-i" << QStringLiteral("color=c=%1:s=32x32:r=1:d=1").arg(QLatin1String(colour));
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

    // The channel (0 red, 1 green, 2 blue) the frame taken at `position` is brightest in.
    int brightestChannel(const MediaHandle &video, double position) {
        NodeContext c;
        c.node = QStringLiteral("t");
        c.type = m_registry.nodeType("fugue/video-frame");
        c.inputs = {{"video", Value(video)}, {"position", position}};
        c.workDir = m_dir.filePath(QStringLiteral("work-%1-%2").arg(video.format()).arg(position));
        QDir().mkpath(c.workDir);
        c.cancelled = [] { return false; };
        c.hashes = &m_hashes;
        c.registry = &m_registry;
        const Result<Values> r = m_kernels.node("fugue/video-frame")->run(c);
        if (!r.ok())
            qFatal("video-frame failed: %s", qPrintable(r.errors().value(0).message));
        const vips::VImage image = r.value().value("image").media().image().value();
        int best = 0;
        for (int band = 1; band < 3; ++band)
            if (image.extract_band(band).avg() > image.extract_band(best).avg())
                best = band;
        return best;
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
};

QTEST_GUILESS_MAIN(TestVideoFrame)
#include "test_video_frame.moc"
