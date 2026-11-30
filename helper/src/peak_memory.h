#pragma once

// The device memory a job held at its peak (#602): the job result's `stats.peak_vram_mb` (spec 7.2). No API names
// one process's use on every backend, so it is read from the device's free memory: what was free the last time the
// helper held no model, less the least that was free while the job ran, sampled every 50 ms on a thread of its own.
// The models a job finds loaded count, as they are held while it runs; the runtime's own context (CUDA's, about
// 0.3 GB) does not, as it is there before the first reading. Another program that takes or gives back memory meanwhile
// moves the figure by as much.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>

namespace fugue_helper {

class PeakMeter {
public:
    // `freeBytes`: the device's free memory now; SIZE_MAX means there is no device (a CPU build), and nothing is measured.
    explicit PeakMeter(std::function<size_t()> freeBytes, std::chrono::milliseconds every = std::chrono::milliseconds(50))
        : m_free(std::move(freeBytes)), m_every(every) {}
    PeakMeter(const PeakMeter &) = delete;
    PeakMeter &operator=(const PeakMeter &) = delete;
    ~PeakMeter() { stop(); }

    // The helper holds no model now: what is free is the baseline.
    void idle() {
        const size_t free = m_free();
        if (free != std::numeric_limits<size_t>::max())
            m_baseline = free;
    }

    // A job starts: sampling begins.
    void start() {
        stop();
        if (!m_baseline)
            return;
        m_least = m_free();
        m_stop = false;
        m_thread = std::thread([this] {
            std::unique_lock<std::mutex> lock(m_mutex);
            while (!m_wake.wait_for(lock, m_every, [this] { return m_stop; })) {
                lock.unlock();
                const size_t free = m_free();
                lock.lock();
                m_least = std::min(m_least, free);
            }
        });
    }

    // The job ended: the most it held, in bytes, or nothing when there is no baseline (no device, or a model was held
    // since the helper started).
    std::optional<size_t> stop() {
        if (!m_thread.joinable())
            return std::nullopt;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_wake.notify_all();
        m_thread.join();
        const size_t least = std::min(m_least, m_free());
        return *m_baseline > least ? *m_baseline - least : 0;
    }

private:
    std::function<size_t()> m_free;
    std::chrono::milliseconds m_every;
    std::optional<size_t> m_baseline;
    size_t m_least = std::numeric_limits<size_t>::max();
    bool m_stop = false;
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::thread m_thread;
};

} // namespace fugue_helper
