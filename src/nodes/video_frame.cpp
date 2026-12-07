// Video Frame: one frame of a video as a picture. The position is a fraction of the frames, not
// seconds, because a generated clip's length is rounded and its seconds are not known when the
// workflow is written. ffmpeg seeks to half a frame before the chosen frame, so the first frame at
// or after that time is the chosen one even when the container rounds its timestamps; the last
// frame is then sought before the end, where a seek to the length itself finds nothing. The frame
// is written as PNG, which keeps it exact.

#include <QDir>
#include <QFileInfo>

#include <algorithm>
#include <cmath>

#include "engine/ffmpeg.h"
#include "engine/file_hashes.h"
#include "engine/media.h"
#include "nodes/kernels.h"

namespace fugue::nodes {

namespace {

class VideoFrameKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const MediaHandle input = context.input("video").media();
        const Result<MediaHandle> source = input.plainFile(context.workDir, QStringLiteral("source"), *context.hashes);
        if (!source)
            return source.errors();
        if (!QFileInfo(source->path()).isFile())
            return makeInputError(QStringLiteral("file_not_found"), QStringLiteral("video"),
                                  QStringLiteral("The video file is gone: %1.").arg(source->path()),
                                  QStringLiteral("Run the node that makes it again."));
        const double fps = source->fps();
        const qint64 frames = source->frames() > 0 ? source->frames() : std::llround(source->duration() * fps);
        if (fps <= 0 || frames <= 0)
            return makeInputError(QStringLiteral("media_unreadable"), QStringLiteral("video"),
                                  QStringLiteral("The video has no frames to take: %1.").arg(source->path()));
        const double position = std::clamp(context.input("position").number(), 0.0, 1.0);
        const qint64 frame = std::llround(position * double(frames - 1));

        const QString out = QDir(context.workDir).filePath(QStringLiteral("frame.png"));
        QStringList args{"-nostdin", "-hide_banner", "-loglevel", "error", "-y"};
        if (frame > 0)
            args << "-ss" << QString::number((double(frame) - 0.5) / fps, 'f', 6);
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
