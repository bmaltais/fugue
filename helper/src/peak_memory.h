#pragma once

// What the helper holds on its device (#602), told from the device's free memory, as no API names one process's use on
// every backend:
//   - PeakMeter: the most a job held, the job result's `stats.peak_vram_mb` (spec 7.2): what was free the last time the
//     helper held no model, less the least that was free while the job ran, sampled every 50 ms on a thread of its own.
//     The models a job finds loaded count, as they are held while it runs; the runtime's own context (CUDA's, about
//     0.3 GB) does not, as it is there before the first reading.
//   - HeldMemory: what the helper's loaded models take between jobs, `held_bytes` of describe's `gpu_memory` and
//     `stats.held_vram_mb`: the free memory before each job less after it, added up, and 0 whenever no model is loaded.
//     Only the job's own span is counted, when the helper is the one that moves the memory: another program that takes
//     or gives some back during a job moves it as much, one between jobs does not.
// A device whose free memory is not known (Vulkan without VK_EXT_memory_budget reports its whole heap free, always) gives
// neither: a reading of free >= total is no reading.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace fugue_helper {

// The device's free and total memory now; nothing when there is no device.
using DeviceReading = std::function<std::optional<std::pair<size_t, size_t>>()>;

// A reading's free memory, or nothing when it is not known (no device, or free >= total).
inline std::optional<size_t> knownFree(const std::optional<std::pair<size_t, size_t>> &reading) {
    if (!reading || reading->second == 0 || reading->first >= reading->second)
        return std::nullopt;
    return reading->first;
}

class PeakMeter {
public:
    explicit PeakMeter(DeviceReading read, std::chrono::milliseconds every = std::chrono::milliseconds(50))
        : m_read(std::move(read)), m_every(every) {}
    PeakMeter(const PeakMeter &) = delete;
    PeakMeter &operator=(const PeakMeter &) = delete;
    ~PeakMeter() { stop(); }

    // The helper holds no model now: what is free is the baseline.
    void idle() {
        if (const std::optional<size_t> free = knownFree(m_read()))
            m_baseline = free;
    }

    // A job starts: sampling begins.
    void start() {
        stop();
        if (!m_baseline)
            return;
        m_least = knownFree(m_read()).value_or(*m_baseline);
        m_stop = false;
        m_thread = std::thread([this] {
            std::unique_lock<std::mutex> lock(m_mutex);
            while (!m_wake.wait_for(lock, m_every, [this] { return m_stop; })) {
                lock.unlock();
                const std::optional<size_t> free = knownFree(m_read());
                lock.lock();
                if (free)
                    m_least = std::min(m_least, *free);
            }
        });
    }

    // The job ended: the most it held, in bytes, or nothing when there is no baseline (no device, a free memory that is
    // not known, or a model held since the helper started).
    std::optional<size_t> stop() {
        if (!m_thread.joinable())
            return std::nullopt;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_wake.notify_all();
        m_thread.join();
        const size_t least = std::min(m_least, knownFree(m_read()).value_or(m_least));
        return *m_baseline > least ? *m_baseline - least : 0;
    }

private:
    DeviceReading m_read;
    std::chrono::milliseconds m_every;
    std::optional<size_t> m_baseline;
    size_t m_least = std::numeric_limits<size_t>::max();
    bool m_stop = false;
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::thread m_thread;
};

// What the helper's loaded models take, and the device's figures as the last job left them, for describe: read on a
// request's thread, written by the worker. Describe never reads the device itself (on CUDA that makes a context of 0.3 to
// 0.5 GB on a helper that has run nothing).
class HeldMemory {
public:
    // Before a job, with the device as it is.
    void before(const std::optional<std::pair<size_t, size_t>> &reading) { m_before = knownFree(reading); }
    // After it, with the device as it is and whether any model is still loaded.
    void after(const std::optional<std::pair<size_t, size_t>> &reading, bool loaded) {
        const std::optional<size_t> free = knownFree(reading);
        if (reading && reading->second > 0) {
            m_total = reading->second;
            m_free = free.value_or(0);
            m_freeKnown = free.has_value();
        }
        if (!loaded || !free || !m_before) {
            m_held = 0; // nothing loaded, or nothing that can be told
            return;
        }
        // Signed: a job that freed models (to make room, or after running out) gives memory back.
        const long long moved = static_cast<long long>(*m_before) - static_cast<long long>(*free);
        m_held = static_cast<size_t>(std::clamp<long long>(static_cast<long long>(m_held.load()) + moved, 0, static_cast<long long>(m_total.load())));
    }

    size_t held() const { return m_held; }
    // The device's total memory, 0 before the first job; its free memory after the last job, when it is known.
    size_t total() const { return m_total; }
    std::optional<size_t> free() const { return m_freeKnown ? std::optional<size_t>(m_free.load()) : std::nullopt; }

private:
    std::optional<size_t> m_before; // the worker's own
    std::atomic<size_t> m_held{0};
    std::atomic<size_t> m_total{0};
    std::atomic<size_t> m_free{0};
    std::atomic<bool> m_freeKnown{false};
};

} // namespace fugue_helper
