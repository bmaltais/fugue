#pragma once

// Where the ONNX CUDA add-on stands on one host while it installs in the background (#997): a host is Ready when its helper answers, and the
// add-on arrives afterwards. This is the state a start, the providers list and a run that needs the add-on share. No ssh of its own: the
// installer is handed in, so it is tested with fakes.
//
//   Idle        nothing started (a host that has not been asked yet)
//   Installing  the download is going on; progress() is its one line (download_progress.h)
//   Installed   the add-on is in place
//   Failed      the install ran and did not work: reason() says why; a run that needs it offers the install again
//   Skipped     it was not tried: reason() says why; offerable() tells whether a person's yes could still install it
//               (too little start time: yes; no NVIDIA card or a driver too old: no)
//
// A pod's add-on belongs to that pod (pod()): follow() with another pod's id forgets what was known, so a window that outlived its pod (another
// process stopped it and started a new one) never takes the old pod's add-on for the new one's. Installing elsewhere() is an install another
// process runs on the host (it holds the host's install lock): this process waits or says so, and a look at the record ends it.

#include <QString>

#include <atomic>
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
        Unusable   // cannot be installed on this host (no card, driver too old): a node told to use CUDA fails; with device auto the run goes
                   // on and the helper falls back to the CPU as it did before the add-on
    };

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
    // The install expectInstall() announced will not run after all (the pod cannot be reached to install it): back to Idle (not known),
    // unless an install of this object is going. The retry is kept.
    void cancelExpected();
    // The install expectInstall() announced will not run here because another process holds the host's install lock: Installing elsewhere()
    // from now (a run keeps waiting, as for installingElsewhere()), unless an install of this object is going. The retry is kept.
    void expectedElsewhere();
    void markInstalled();                                   // it was there already
    void skip(const QString &reason, bool offerable);       // not tried
    void reset();                                           // the host went away: back to Idle, the retry forgotten, an install under way told to stop
                                                            // (abortFlag) and its end ignored; a later install starts at once
    // The pod this state is of ("" for none known, and for an ssh host): another pod's id, or "" after a pod, reset()s it first. True when it did.
    bool follow(const QString &pod);
    QString pod() const;
    // Another process installs it (its lock is held): Installing, elsewhere() true, nothing to wait on here but the next look. Not while this
    // object's own install goes. elsewhereOver(): that install is over, back to Idle so the record it left is read.
    void installingElsewhere();
    void elsewhereOver();
    bool elsewhere() const;
    bool hasRetry() const;
    // True once reset() ran after this call: an install job's `cancelled` reads it.
    std::function<bool()> abortFlag() const;

    // What a run that needs the add-on is told right now, without waiting: nothing while it installs (still going; the run looks again).
    std::optional<Gate> gate() const;

    // How an install is started again (a person's yes to the offer): set by whoever started it, called from any thread. It starts the install
    // on its own worker and returns at once. retry() is false when there is none, or when the add-on is installing or installed.
    void setRetry(std::function<void()> again);
    bool retry();

private:
    void resetLocked();
    mutable std::mutex m_mutex;
    State m_state = State::Idle;
    QString m_reason, m_progress;
    bool m_offerable = false;
    bool m_running = false; // install() is going
    bool m_elsewhere = false; // Installing by another process (installingElsewhere)
    QString m_pod;
    int m_generation = 0;   // reset() makes it the next: an install of an earlier one ends without a word
    std::shared_ptr<std::atomic<bool>> m_abort = std::make_shared<std::atomic<bool>>(false);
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
