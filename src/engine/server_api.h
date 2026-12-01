#pragma once

// What the providers that talk to model servers over HTTP share: the omarchy adapter and the
// generic `http` provider (spec 8.7). Request bodies for the stable-diffusion.cpp native API
// (api.md "sdcpp API") and the OpenAI-compatible chat API, reading a job's status, a streamed
// chat answer, and the result of a finished image job. All of it is stateless: no network, no
// provider state.

#include <QByteArray>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonObject>
#include <QSize>
#include <QString>

#include "engine/provider.h"

class QNetworkReply;

namespace fugue::serverapi {

// The native API's root: the endpoint without its trailing /v1. Not the URL's origin, because a
// paired host's endpoint has a path (/local-ai/<recipe>/v1).
QString baseOf(const QString &endpoint);

QJsonObject jsonBody(QNetworkReply *reply);
int httpStatus(QNetworkReply *reply);

// Whether the server's img_gen has a feature (`mask_image`, `ref_images`):
// `features_by_mode.img_gen.<feature>`, else the deprecated `features` mirror, a flag that is
// true or a list that holds its name.
bool featureOf(const QJsonObject &capabilities, const char *feature);
// ... takes a mask.
bool maskImageOf(const QJsonObject &capabilities);
// Defaults (8.1 names) from sd-server's capabilities: defaults_by_mode.<mode> (img_gen or
// vid_gen), or the deprecated `defaults` mirror.
QJsonObject defaultsOf(const QJsonObject &capabilities, const char *modeName = "img_gen");
QJsonObject limitsOf(const QJsonObject &capabilities);

// A server's error text: {"error": "..."} or {"error": {"message": "..."}}.
QString serverMessage(const QJsonObject &body);
// `text`: a text model's job, whose way to need less memory is a shorter prompt or answer.
Error jobError(const QString &message, bool text = false);
// One sd-server job (async_jobs.cpp make_async_job_json) as a status (8.8). A completed job is
// reported as running until its result is on disk.
JobStatus statusOf(const QJsonObject &job);

// The file's bytes as base64, which every sd-server image field accepts. False, and an error
// in `errors`, when the file cannot be read.
bool encodeInput(const QJsonValue &input, QString *encoded, Errors *errors);
// The img_gen body for the standard parameters of 8.1. Parameters left out get the server's defaults.
QJsonObject imgGenBody(const JobRequest &request, Errors *errors);
// A seed in generation_info is a decimal string; a number is accepted too. Undefined when neither.
QJsonValue seedOf(const QJsonValue &seed);
// The chat request for text.generate (8.1) for the served model `model`.
QJsonObject chatBody(const QString &model, const JobRequest &request, Errors *errors);

// The picture's size from a PNG's header (8-byte signature, then IHDR: width and height as
// big-endian 32-bit numbers); 0 x 0 for any other file.
QSize pngSize(const QByteArray &bytes);
// The format of picture bytes ("png", "jpeg", "webp"), from their first bytes; empty when unknown.
QString formatOf(const QByteArray &bytes);

// The first object of an array, an empty one for an empty array.
QJsonObject firstObject(const QJsonArray &array);

// A multipart/form-data body. A part with a file name is a file; one without is a plain field.
struct FormPart {
    QByteArray name;
    QByteArray fileName;
    QByteArray type;
    QByteArray data;
};
// The body of `parts`; `boundary` is the one it uses (for the Content-Type header).
QByteArray multipartBody(const QList<FormPart> &parts, QByteArray *boundary);

// A streamed chat answer (server-sent events): feed it the bytes as they arrive.
class ChatStream {
public:
    // Reads the whole lines so far (the last line too when `atEnd`), so a character cut in two by the network is whole again
    // before it is read. Returns false when the server sent an error event, ended its answer with an error, sent a chunk that cannot be read
    // (words of the answer may have been in it), or more than Fugue reads (one line over kMaxLine, or the stream over kMaxBytes);
    // `error` then says it.
    bool feed(const QByteArray &bytes, bool atEnd);
    static constexpr qsizetype kMaxLine = 8 << 20;
    static constexpr qint64 kMaxBytes = 64LL << 20;

    // Puts the answer so far in a running job's status (JobStatus::text, reasoned, and the stage).
    void report(JobStatus &status) const;
    // The answer of a server that ignored `stream` (one JSON object). False as for feed().
    bool takeWhole(const QJsonObject &answer);
    // For JobResult::stats: `reasoned` and `cut` (below) when true, and what was measured of the writing, when enough was written to tell:
    // `tokens` (the server's own count, else the pieces that came) and `tokens_per_second` (its own, else the pieces over their time).
    QJsonObject stats() const;

    // Each `data:` line is a chunk whose delta adds to the answer. Reasoning is not part of it.
    QString text;
    int chunks = 0;
    bool finished = false; // [DONE] or a finish_reason came
    bool reasoned = false; // reasoning came in a field of its own
    bool cut = false;      // the answer ended at its longest (finish_reason "length")
    QString stage;         // "thinking" or "writing" once there is something to say
    QString error;         // why it failed: the server's own words when it sent an error event

private:
    bool line(const QByteArray &line);
    bool chunk(const QJsonObject &chunk);
    bool ending(const QJsonObject &choice);
    bool fail(const QString &why);

    QByteArray m_unread;
    QByteArray m_data;       // an event's data so far, when it is not whole yet
    int m_dataLines = 0;
    bool m_begun = false;
    qsizetype m_scanned = 0; // of m_unread, known to hold no line end
    qint64 m_bytes = 0;
    int m_pieces = 0;        // chunks that held words, reasoning included
    QElapsedTimer m_writing; // since the first of them
    qint64 m_wroteMs = 0;    // the last of them
    double m_tokens = 0;     // the server's own numbers, when it says
    double m_rate = 0;
};

// A finished sd-server image job (its whole answer): the first image written to
// `<request.outputDir>/image.<format>` and the values used (8.1). A value the server does not
// report is the one that was asked for. `who` names the server in messages.
Result<JobResult> imageJobResult(const QJsonObject &answer, const JobRequest &request, const QJsonObject &model,
                                 const QString &engine, const QString &who);

} // namespace fugue::serverapi
