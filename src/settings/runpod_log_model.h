#pragma once

// The lines of the RunPod log view (spec 8.12): Fugue's own progress lines of the current start and the pod's, in time order, at most
// `maxLines` (the oldest go first). Plain text only: a line is shown as text and copied as text.

#include <QAbstractListModel>
#include <QDateTime>
#include <QString>
#include <QtQmlIntegration/qqmlintegration.h>

#include <vector>

namespace fugue {

class RunPodLogModel : public QAbstractListModel {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through the RunPodModel")
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
    Q_PROPERTY(int podCount READ podCount NOTIFY countChanged) // the lines that came from the pod (not Fugue's own)

public:
    enum Role { TimeRole = Qt::UserRole + 1, SourceRole, TextRole };
    static constexpr int kMaxLines = 5000;

    explicit RunPodLogModel(QObject *parent = nullptr) : QAbstractListModel(parent) {}
    int rowCount(const QModelIndex &parent = {}) const override { return parent.isValid() ? 0 : int(m_lines.size()); }
    int podCount() const { return m_podCount; }
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    // `source`: "fugue", "system" or "container". Put after the last line that is not newer.
    void add(const QDateTime &time, const QString &source, const QString &text);
    // One Fugue line that is rewritten as it goes (a download's progress): addLive puts it, updateLive changes its text in place until
    // the next add() of any other line ends it (a later updateLive then puts a new one).
    void addLive(const QDateTime &time, const QString &text);
    void updateLive(const QDateTime &time, const QString &text);
    void markLive(const QDateTime &time) { m_liveTime = time; } // the line just added with that time is the live one
    void clear();
    // Every line as "HH:mm:ss source text", one per line, for the clipboard.
    Q_INVOKABLE QString plainText() const;

signals:
    void countChanged();

private:
    struct Line {
        QDateTime time;
        QString source;
        QString text;
    };
    std::vector<Line> m_lines;
    QDateTime m_liveTime; // the time of the live line; invalid when there is none
    int m_podCount = 0;
};

} // namespace fugue
