#pragma once

// What a process needs to run graphs, built once from the user's files: the provider
// instances (spec 8.2), which go into the registry, and the result cache and the
// file-hash memo. The worker and `fugue validate` use the same ones.

#include "cli/commands.h"
#include "engine/file_hashes.h"
#include "engine/run_times.h"
#include "engine/gpu_memory.h"
#include "engine/result_cache.h"
#include "engine/scheduler.h"

namespace fugue::cli {

// Puts the configured provider instances (providers.json, or the default "This machine")
// into the registry (6.12), each with the provider made for it. Returns:
//   - errors when providers.json cannot be used; the registry's providers are then left
//     as they were, and the caller must not go on as if there were none;
//   - a warning for each instance whose provider cannot be made (an unknown type). The
//     instance is still registered, without a provider, so a pin to it resolves.
// An instance already in the registry, unchanged, keeps its provider (and the helper or
// server it started), so the window's runs share the models it holds (spec 9.3).
Errors registerProviders(Registry &registry);

// Needs the registry's providers set (registerProviders).
struct Process {
    explicit Process(const Context &context);
    // The same with the result store and the file-hash memo somewhere else (the window's
    // tests keep them in a temporary folder).
    Process(const Context &context, const QString &cacheRoot, const QString &hashesPath);

    ResultCache cache;
    FileHashes hashes;
    RunTimes times; // how long each kind of node took (run_times.json beside the hashes), for the run time estimate (#603)
    GpuMemoryProbe gpu; // free GPU memory (8.10) for environment.freeGpuMemoryMb
    RunEnvironment environment;
};

// Garbage collection of 10.5 (the result store at `resultsRoot`, and run folders 7 days after they
// ended), at most once an hour: a stamp file in the state folder remembers when. Called with the engine
// lock held, and before the caller takes its shared hold of the result store (rw_lock.h): it takes the
// store alone, once, so while a run goes on another lane it does nothing and is tried again at the next call.
void collectGarbageIfDue(const Context &context, const QString &resultsRoot);

// What a run in an instance's lane meets before it starts (run_lane.h): the file `evict.due` of a store that a run that ended while another
// held it left far over its limit (ResultCache::evictAtRunEnd). Takes the store alone, once, evicts to the limit of the settings and
// removes the file: true. False when another holds the store: the run waits and tries again. True at once without the file.
bool settleEvictionDue(const QString &resultsRoot);

} // namespace fugue::cli
