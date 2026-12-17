#pragma once

#include <cstdint>
#include <chrono>
#include <unordered_map>
#include <sys/types.h>

namespace process {

    // CPU time a process has used so far. start_ticks (when the process started) tells a reused PID
    // apart from the process that had it before.
    struct ProcessCpuTime {
        uint64_t start_ticks;
        int64_t cpu_ticks;
    };

    // One reading of a process and all of its descendants
    struct ProcessTreeSample {
        std::chrono::steady_clock::time_point timestamp;
        std::unordered_map<pid_t, ProcessCpuTime> cpu_times; // every process in the tree, by PID
        int64_t mem_kb; // RSS summed over the tree, so pages shared between its processes count once per process
        bool valid;
    };

    struct ProcessCpuMetrics {
        double cpu_percent; // summed over the tree, so can exceed 100
        int64_t ram_kb;
        int num_processes;
        bool valid;
    };

    // Measures CPU and memory use of root_pid together with all of its descendants (child processes,
    // their children, etc.) since the sample in prev, then replaces prev with the new sample. Returns
    // false, with metrics.valid unset, if prev was not valid (as on the first call) or root_pid is gone.
    bool PollProcessCpuMetrics(pid_t root_pid, ProcessTreeSample& prev, ProcessCpuMetrics& metrics);

} // namespace process
