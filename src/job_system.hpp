#pragma once

#include <cstddef>
#include <functional>
#include <limits>

namespace nane {

// Synchronous indexed jobs on the shared Windows thread pool (per-call helper
// threads on POSIX). The caller participates and all callbacks finish before
// captures may go out of scope.
void parallel_for_jobs(std::size_t count, const std::function<void(std::size_t)>& job,
                       std::size_t concurrency_limit = std::numeric_limits<std::size_t>::max());

// Run a coarse loading batch while its owner services the window. The callback
// runs only on the calling thread and the batch has joined on every return path.
void run_loading_job(const std::function<void()>& job, void (*pump)() noexcept);

} // namespace nane
