#pragma once

// Where the ONNX CUDA add-on stands on one host while it installs in the background (#997): a host is Ready when its helper answers, and the
// add-on arrives afterwards. This is the state a start, the providers list and a run that needs the add-on share. No ssh and no clock of
// its own: the installer and the clock are handed in, so it is tested with fakes.
//
//   Idle        nothing started (a host that has not been asked yet)
//   Installing  the download is going on; progress() is its one line (download_progress.h)
//   Installed   the add-on is in place
//   Failed      the install ran and did not work: reason() says why; a run that needs it offers the install again
//   Skipped     it was not tried: reason() says why; offerable() tells whether a person's yes could still install it
//               (too little start time: yes; no NVIDIA card or a driver too old: no)

#include <QString>

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>

namespace fugue {

class HostAddon {
public:
    enum class State { Idle, Installing, Installed, Failed, Skipped };

    // What a run that needs the add-on is told.
    enum class Gate {
        Ready,     // installed (or never needed here): go on
        Offer,     // failed or skipped but installable: ask the person (the usual question)
        Unusable,  // cannot be installed on this host (no card, driver too old): the run goes on as the helper does without it
        Cancelled, // the run was cancelled while it waited
        TimedOut   // the install is still going after the limit
    };

    // The clock: now in ms, and a pause of ms. The defaults are the real ones.
    struct Clock {
        std::function<qint64()> nowMs;
        std::function<void(int)> sleepMs;
    };
    HostAddon();
    explicit HostAddon(Clock clock);

    State state() const;
    QString reason() const;   // Failed and Skipped
    QString progress() const; // Installing: the live line, "" before the first byte
    bool offerable() const;   // Failed, or Skipped with a cause a yes can mend

    // Words for the providers list: "Installing add-on... Download ONNX CUDA add-on  412 / 1,200 MB ...", "", or why it is not there.
    QString statusText() const;

    // The installer: runs the install, calling `progress` with each line, and returns "" for success or why it failed. begin() runs on the
    // caller's thread (a start's background worker): this call returns when the install is over.
    using Installer = std::function<QString(const std::function<void(const QString &)> &progress)>;
    void install(const Installer &installer);

    // An install is about to start on another thread: the state is Installing from now, so a run that looks before that thread does waits.
    void expectInstall();
    void markInstalled();                                   // it was there already
    void skip(const QString &reason, bool offerable);       // not tried
    void reset();                                           // the host went away: back to Idle, and the retry forgotten

    // What a run that needs the add-on is told right now, without waiting: nothing while it installs (still going), else the verdict wait() would give.
    std::optional<Gate> gate() const;

    // How an install is started again (a person's yes to the offer): set by whoever started it, called from any thread. It starts the install
    // on its own worker and returns at once. retry() is false when there is none, or when the add-on is installing or installed.
    void setRetry(std::function<void()> again);
    bool retry();

    // For a run that needs the add-on: waits (polling every 200 ms) while it installs; `shows` gets the progress line as it changes, for the
    // run's status. `timeoutMs` is the longest it waits. Never waits for any state but Installing.
    Gate wait(qint64 timeoutMs, const std::function<bool()> &cancelled, const std::function<void(const QString &)> &shows);

private:
    Clock m_clock;
    mutable std::mutex m_mutex;
    State m_state = State::Idle;
    QString m_reason, m_progress;
    bool m_offerable = false;
    bool m_running = false; // install() is going
    std::function<void()> m_retry;
};

// The add-on of each host by the instance's name, one for the process: what the providers list, a start and a run share. A host's entry is
// made when first asked for and stays until forget().
class HostAddons {
public:
    std::shared_ptr<HostAddon> get(const QString &name);
    std::shared_ptr<HostAddon> find(const QString &name) const; // null when never asked for
    void forget(const QString &name);
    static std::shared_ptr<HostAddons> shared();

private:
    mutable std::mutex m_mutex;
    std::map<QString, std::shared_ptr<HostAddon>> m_hosts;
};

} // namespace fugue
