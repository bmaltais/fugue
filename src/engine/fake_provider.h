#pragma once

// A provider for tests (spec 8.11): it serves a fixed description, and its jobs move only when
// the test says so. Results are written to the request's outputDir, as a real provider does.

#include <QHash>
#include <QMap>

#include "engine/provider.h"

namespace fugue {

class FakeProvider : public Provider {
    Q_OBJECT

public:
    explicit FakeProvider(Description description, QObject *parent = nullptr);

    void setDescription(const Description &description);
    // describe() fails with these until cleared, as an unreachable provider does.
    void setDescribeErrors(const Errors &errors);

    void describe(Reply<Description> reply) override;
    // How many times describe() was asked (a host is asked only when a node may go there).
    int describes() const { return m_describes; }
    void submit(const JobRequest &request, Reply<QString> reply) override;
    void status(const QString &job, Reply<JobStatus> reply) override;
    void cancel(const QString &job, Reply<QString> reply) override;
    void result(const QString &job, Reply<JobResult> reply) override;
    void shutdown(Reply<Nothing> reply) override;

    // From now on submit() makes the job as it did (it is in `jobs()`) and keeps the reply instead of delivering it, as a provider that has taken
    // the request and not yet said so; `releaseSubmitReplies` delivers them. A run closed in between never hears.
    void holdSubmitReplies(bool hold) { m_holdSubmits = hold; }
    void releaseSubmitReplies();

    // What the engine sent for a job, and every job id in submission order.
    JobRequest submitted(const QString &job) const;
    QStringList jobs() const;
    // How many times shutdown() was called.
    int shutdowns() const { return m_shutdowns; }

    // Moves a job, emitting statusChanged.
    void progress(const QString &job, double value, const QString &stage);
    // Reports a running job with a preview frame (PNG bytes).
    void preview(const QString &job, const QByteArray &frame);
    // Writes each file (name -> bytes) into outputDir; each becomes an output named by the
    // file's base name, e.g. image.png -> outputs.image.
    // `used` is the result's values used (8.1: width, height, steps, megapixels, input_pictures: what the cost of the job is worked out from, #403)
    // and `stats` what the provider measured (usage: Gemini's tokens).
    void finish(const QString &job, const QMap<QString, QByteArray> &files,
                const QJsonObject &used = {}, const QJsonObject &stats = {});
    // `notBilled`: a failure the vendor does not bill (JobStatus::notBilled).
    void fail(const QString &job, const Error &error, bool notBilled = false);

private:
    struct Job {
        JobRequest request;
        JobStatus status;
        JobResult result;
    };

    void change(const QString &job, const JobStatus &status);

    Description m_description;
    Errors m_describeErrors;
    int m_describes = 0;
    QHash<QString, Job> m_jobs;
    QStringList m_order;
    int m_shutdowns = 0;
    bool m_holdSubmits = false;
    QList<std::function<void()>> m_heldSubmits;
};

} // namespace fugue
