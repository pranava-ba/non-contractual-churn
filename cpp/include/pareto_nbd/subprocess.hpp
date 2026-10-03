#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace pareto_nbd {

struct SubprocessResult {
    bool launched = false;   // false: the process could not be started at all
    bool timed_out = false;  // true: killed after exceeding timeout_seconds
    int exit_code = -1;      // valid only when launched && !timed_out
};

// Converts a timeout in seconds to the millisecond wait handed to the OS (a uint32_t, like
// the Windows DWORD). Computed in 64-bit and clamped to 0xFFFFFFFE (one below INFINITE).
uint32_t ClampTimeoutMs(int seconds);

// Runs argv[0] with argv[1..] (resolved via PATH), waits up to timeout_seconds, kills the
// process if it is still running, and reports what happened. stdout/stderr are inherited.
SubprocessResult RunWithTimeout(const std::vector<std::string>& argv, int timeout_seconds);

}  // namespace pareto_nbd
