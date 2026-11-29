#pragma once

// A stage file kept on the paired host that made it (#735, results by reference): a data handle (2.6) with no local "path" and a
// "remote" in its place, {"instance", "engine", "blob", "size"}. Its "hash" is the blob's sha256, the same content hash a downloaded
// file would have, so the cache keys of what reads it are the same either way (Value::identity leaves out "remote" and "path").
//
//   - A provider's result names such a file as {"remote": {"instance", "blob", "size"}, "format"} (RemoteHelperProvider, after a job
//     with JobRequest::keepOutputs); dataFromResult makes the handle, and the scheduler stamps the engine id of the host's selection.
//   - A job on the same host names it as {"blob"} (jobFileOf); anything else gets the file downloaded first (the scheduler).
//   - The result cache keeps the handle as it is; the scheduler checks, before it serves a cached one, that the host is the same
//     (engine id) and still has the blob (Provider::keepBlobs), and runs the node again when not.

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QString>

#include "engine/provider.h"
#include "engine/result.h"
#include "engine/value.h"

namespace fugue {

// A data handle whose file is on a host, not here.
bool isRemoteData(const QJsonObject &handle);
bool isRemoteData(const Value &value);

// A data handle that names the output of a job queued or running on a host, not yet a file (linked jobs, #735 step 3): {"remote": {"instance",
// "job", "output"}} with no blob and no hash. The scheduler builds one to predict what a stage will make (the descriptor in its meta is
// the kernel's own), so the stage after it can be sent before the first ends.
bool isJobOutput(const QJsonObject &handle);
// The `outputs` entry of a placeholder JobResult for `output` of `job` on `instance`: what dataFromResult makes such a handle from.
QJsonObject jobOutputFile(const QString &instance, const QString &job, const QString &output);

// The file of a data handle as a job input: {"job", "output"} for a job's output, {"blob": sha256} for one kept on the host, else {"path"}.
QJsonObject jobFileOf(const Value &data);

// The data handle of a job's `output` file, of data type `type`, with `meta` when not empty: {"path"} for a downloaded file,
// {"remote", "hash"} for one the host kept. node_failed when the result has neither.
Result<QJsonObject> dataFromResult(const JobResult &result, const QString &output, const QString &type, const QJsonObject &meta = {});

// Every remote data handle in `value` (a list item by item).
void remoteHandles(const Value &value, QList<QJsonObject> &out);

// `value` with the engine id of the host's selection put into each remote handle that has none.
Value stampedRemote(const Value &value, const QString &engine);

// `value` with each remote handle whose blob is in `files` (sha256 hex to a local path) made a local one at that path.
Value localized(const Value &value, const QHash<QString, QString> &files);

} // namespace fugue
