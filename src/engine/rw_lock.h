#pragma once

// A reader-writer lock on a file (flock), for a store several processes use at once (spec 10.6, 9.8): any
// number of holders share it, or one holds it alone. The result store's `store.lock` is one: every run holds
// it shared for as long as it uses the store, and what removes from the store (clear, cleaning, collecting
// garbage, an eviction) holds it alone, so it never takes a file from a run going on another lane.
//
// Each RwLock opens the file itself, so two of them conflict even in one process (the window's cache page
// beside its runs). Nothing ever waits for good: a try is made once, or for at most `waitMs`. The system lets
// a lock go when its process dies, so a killed holder blocks nobody; the file stays and holds nothing.
//
// A holder keeps its file open for as long as it lives, so a folder removed (a person's `rm -rf ~/.cache/fugue`) would leave its
// hold on a file nobody else can reach, and a process that came after would lock a new file. Each try therefore checks, once the
// lock is had, that the open file is still the one at the path, and else opens the path again and asks again (a few times at most).
// Not covered: the folder removed during a hold. That hold goes on guarding nothing, and the removal is the person's own.
//
// Not thread-safe: one RwLock belongs to one thread.
//
// The order of the locks of one run, for every process (nobody waits for a lock while holding another one, so
// the order is a rule of reading, not a guard against a deadlock):
//   1. engine.lock, and the cross-root GPU lock with it (Lock, queue.h): the run's turn.
//   2. store.lock: shared for a run, alone for what removes from the store. Also taken by what holds the
//      engine lock, in the same order, so an older Fugue that knows only the engine lock is kept out too.
//   3. the queue folder's own short `.lock` (Queue), the cache's keys and blobs, the run folder: inside.
// A caller that wants the store alone while it holds a shared hold of its own lets that go first.

#include <QString>

namespace fugue {

class RwLock {
public:
    enum class State { None, Shared, Exclusive };

    // `path` empty: no file, nothing to guard; every try succeeds. A file that cannot be opened, or a file system that cannot
    // lock, is the same for a share (it counts as held and guards nothing, so no run waits for ever for a store that cannot be
    // locked) and refuses what wants the store alone.
    explicit RwLock(const QString &path);
    ~RwLock();
    RwLock(const RwLock &) = delete;
    RwLock &operator=(const RwLock &) = delete;

    // The result store's lock for a result cache at `resultsRoot`: store.lock beside that folder
    // (~/.cache/fugue/store.lock). Empty for an empty root.
    static QString storePathFor(const QString &resultsRoot);

    // Shared with any other holder; refused (false) only while another holds it alone. Holding it already
    // (shared or alone) is true and changes nothing. `waitMs` bounds the polling; 0 tries once.
    bool tryShared(int waitMs = 0);
    // Alone. Refused while any other holder has it, shared or alone. Never from shared: flock converts a
    // lock by letting the old hold go first, then asking for the new one (not atomic, and a refusal leaves
    // no hold at all), so a holder lets its shared hold go (release) before it asks for the lock alone,
    // and the call refuses, touching nothing, when this holder still has one.
    bool tryExclusive(int waitMs = 0) { return tryAlone(waitMs) == Alone::Taken; }
    // The same, saying why it was refused: another holds the store (or this holder still has a share), which is a reason to try again
    // later, or the lock cannot be had at all (the file cannot be opened, the file system cannot lock), which no later try changes. What
    // waits for the store alone must not wait for ever on the second: nobody can hold such a store against anyone.
    enum class Alone { Taken, Held, Cannot };
    Alone tryAlone(int waitMs = 0);
    void release();

    State state() const { return m_state; }
    bool sharedHeld() const { return m_state == State::Shared; }
    bool exclusiveHeld() const { return m_state == State::Exclusive; }

private:
    // Yes: the lock is held now. Held: another holder has it (EWOULDBLOCK). Cannot: the file system cannot lock (any other error).
    enum class Got { Yes, Held, Cannot };
    Got attempt(int operation);
    void open();
    bool atPath() const;
    Got wait(int operation, int waitMs);

    QString m_path;
    int m_fd = -1;
    bool m_noFile = false; // an empty path: nothing to guard
    State m_state = State::None;
};

} // namespace fugue
