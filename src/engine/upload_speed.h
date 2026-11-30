#pragma once

// How fast the last model upload to a host went (#756), kept in <stateDir>/upload_speeds.json by the host's name, so the next question
// can say how long sending a file will take. Only the last one is kept: a line's speed changes, and the last is the best guess.

#include <QString>

#include <optional>

#include "engine/paths.h"

namespace fugue {

QString uploadSpeedsPath();

// Bytes a second of the last upload to `host`; nullopt when none was measured.
std::optional<double> lastUploadSpeed(const QString &host, const QString &path = uploadSpeedsPath());
// Remembers a measured speed (bytes over seconds) for `host`; ignores one too short to mean anything.
void recordUploadSpeed(const QString &host, qint64 bytes, double seconds, const QString &path = uploadSpeedsPath());

// "about 20 minutes", "under a minute", "about 2 h 10 min": the time `bytes` take at `bytesPerSecond`.
QString uploadTimeText(qint64 bytes, double bytesPerSecond);

} // namespace fugue
