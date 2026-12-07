// Video Frame: one frame of a video as a picture. The position is a fraction of the frames, not
// seconds, because a generated clip's length is rounded and its seconds are not known when the
// workflow is written. ffmpeg seeks to half a frame before the chosen frame, so the first frame at
// or after that time is the chosen one even when the container rounds its timestamps; the last
// frame is then sought before the end, where a seek to the length itself finds nothing. The frame
// is written as PNG, which keeps it exact. Picking by hand is Pause's mechanism (9.10): the run waits until the video's hash is approved.

#include <QDir>
#include <QFileInfo>

#include "engine/ffmpeg.h"
#include "engine/file_hashes.h"
#include "engine/media.h"
#include "engine/frame_pick.h"
#include "nodes/kernels.h"

namespace fugue::nodes {

namespace {

class VideoFrameKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        // Picking by hand (9.10): the run ends here until the person has picked a frame of this video (Use this frame). The node
        // holds one answer, a video's hash and one position, so it picks from one video: a list would wait at every item but one.
        const QString mode = context.input("mode").text();
        const bool keeps = mode == QLatin1String("Keep last pick");
        if (keeps || mode == QLatin1String("Pick by hand")) {
            if (context.item.count > 1)
                return makeInputError(QStringLiteral("input_invalid"), QStringLiteral("video"),
                                      QStringLiteral("%1 picks one frame of one video, and this node gets a list of %2.").arg(mode).arg(context.item.count),
                                      QStringLiteral("Set Mode to Use position, or give it one video."));
            if (const auto waits = approval(context, context.input("video"), keeps, QStringLiteral("pick a frame of its video"), QStringLiteral("Use this frame")))
                return Result<Values>(*waits);
        }
        const MediaHandle input = context.input("video").media();
        const Result<MediaHandle> source = input.plainFile(context.workDir, QStringLiteral("source"), *context.hashes);
        if (!source)
            return source.errors();
        if (!QFileInfo(source->path()).isFile())
            return makeInputError(QStringLiteral("file_not_found"), QStringLiteral("video"),
                                  QStringLiteral("The video file is gone: %1.").arg(source->path()),
                                  QStringLiteral("Run the node that makes it again."));
        const double fps = source->fps();
        const qint64 frames = framepick::count(source->frames(), source->duration(), fps);
        if (fps <= 0 || frames <= 0)
            return makeInputError(QStringLiteral("media_unreadable"), QStringLiteral("video"),
                                  QStringLiteral("The video has no frames to take: %1.").arg(source->path()));
        const qint64 frame = framepick::at(context.input("position").number(), frames);

        const QString out = QDir(context.workDir).filePath(QStringLiteral("frame.png"));
        QStringList args{"-nostdin", "-hide_banner", "-loglevel", "error", "-y"};
        if (frame > 0)
            args << "-ss" << QString::number(framepick::time(double(frame) - 0.5, fps), 'f', 6);
        args << "-i" << source->path() << "-map" << "0:v:0" << "-frames:v" << "1" << "-f" << "image2" << "-c:v" << "png" << out;
        const Result<QByteArray> done = ffmpeg::runWatched(args, QStringLiteral("node_failed"), {}, context.cancelled);
        if (!done)
            return done.errors();
        if (!QFileInfo(out).isFile())
            return makeError(QStringLiteral("node_failed"), QStringLiteral("ffmpeg made no picture of frame %1 of %2.").arg(frame + 1).arg(frames));
        const Result<MediaHandle> image = MediaHandle::probe(MediaType::Image, out, *context.hashes);
        if (!image)
            return image.errors();
        return Values{{"image", Value(image.value())}};
    }
};

} // namespace

void addVideoFrameKernels(Kernels &kernels) { kernels.add("fugue/video-frame", std::make_shared<VideoFrameKernel>()); }

} // namespace fugue::nodes
