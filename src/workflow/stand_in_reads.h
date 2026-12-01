#pragma once

// The files on disk a canvas action's runs use in place of missing models ("Use my file", spec 2.5; docs/canvas-actions-design.md), read before
// the runs start: a file never hashed is read whole, once, off the window's thread, and the run has to name its hash. One ask per run, in the
// order asked; `forget` drops one (its read goes on, so the hash is remembered, and nothing is told).

#include <QList>
#include <QObject>
#include <QString>

#include <functional>

#include "engine/model_use.h"

namespace fugue {

class Workflows;

class StandInReads : public QObject {
    Q_OBJECT
public:
    StandInReads(Workflows *workflows, QObject *parent = nullptr);

    // `failed` is the file that could not be read ("" for none: their hashes are remembered now).
    using Done = std::function<void(const QString &failed)>;
    void read(const QString &key, const QList<OnDiskUse> &uses, Done done);
    void forget(const QString &key);
    bool holds(const QString &key) const;
    // What is being read for the first ask: "Reading flux-2-klein-4b-Q8_0.gguf… 45%", "Waiting to read ..." while another read has the disk; ""
    // when nothing is.
    QString text() const;

signals:
    void changed();

private:
    struct Ask {
        int number = 0;
        QString key;
        QList<OnDiskUse> left;
        Done done;
    };
    void next(int number);
    qsizetype at(int number) const;

    Workflows *m_workflows;
    QList<Ask> m_asks;
    int m_number = 0;
    int m_percent = -1; // -1: the read of the first ask's file has not begun
};

} // namespace fugue
