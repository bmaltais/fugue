#pragma once

// The node types a person added most recently (#943), newest first, for node search's "Recently used".
// Kept in one small file of the state folder (`{"types": [id, ...]}`), read again before each use, so
// two open windows share it. With no path it is kept in memory only.

#include <QString>
#include <QStringList>

namespace fugue {

class RecentNodes {
public:
    // More than are ever shown, since only the types that fit the dragged link are.
    static constexpr int limit = 40;

    void setPath(const QString &path) { m_path = path; }
    QStringList list() const;
    // Puts a type first. A blank id is ignored.
    void add(const QString &typeId);

private:
    QString m_path;
    QStringList m_memory;
};

} // namespace fugue
