#pragma once

#include "logging/logger.h"

#include <atomic>
#include <chrono>
#include <string>
#include <vector>
#include <sys/types.h>

#include <nlohmann/json.hpp>

namespace process {

    // One GPU's series, sampled alongside (and indexed the same as) the CPU series. A figure is NaN (null
    // in the report) when there is no value for that sample: utilization when the driver took no samples
    // during the interval, and every figure when NVML couldn't be queried.
    struct GpuMetricsSeries {
        unsigned int index; // as nvidia-smi numbers GPUs
        std::string name;
        std::string uuid;
        double memory_total_mb;

        std::vector<double> sm_util;            // % of time the server tree's kernels ran, summed over its processes
        std::vector<double> mem_mb;             // GPU memory held by the server tree
        std::vector<double> device_util;        // % of time anyone's kernels ran
        std::vector<double> device_mem_used_mb; // GPU memory in use by everyone
    };

    struct HardwareMetrics {
        std::vector<double> cpu_util;
        std::vector<double> ram_mb;
        std::vector<int> num_processes; // the server process plus its descendants
        std::vector<double> elapsed_sec;
        std::chrono::steady_clock::time_point start;
        std::chrono::system_clock::time_point wall_start;
        int count;

        bool gpu_metrics_available; // NVML initialized; gpu_error says why not if unset
        std::string gpu_error;
        std::string gpu_driver_version;
        std::vector<GpuMetricsSeries> gpus;
    };

    struct HardwareMetricsContext {
        std::chrono::milliseconds interval;
        pid_t server_pid; // monitored together with all of its descendants

        // Reference time for elapsed_sec, shared with the benchmark report so the two line up
        std::chrono::steady_clock::time_point start;
        std::chrono::system_clock::time_point wall_start;
    };

    void ScrapeHardwareMetrics(std::atomic_bool& stop, const HardwareMetricsContext& context, HardwareMetrics& metrics);

    nlohmann::json GenerateHardwareMetricsReport(const HardwareMetrics& metrics, logging::Logger& logger);

} // namespace process
