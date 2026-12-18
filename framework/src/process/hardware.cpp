#include "process/hardware.h"
#include "process/cpumetrics.h"
#include "process/gpumetrics.h"
#include "logging/logger.h"

#include <thread>
#include <atomic>
#include <chrono>
#include <ctime>
#include <limits>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace process {

    namespace {

        constexpr double BYTES_PER_MB = 1024.0 * 1024.0;

        void RecordGpuSample(GpuMetricsSeries& series, const GpuDeviceMetrics& gpu_metrics) {
            if (!gpu_metrics.valid) {
                constexpr double NO_DATA = std::numeric_limits<double>::quiet_NaN();
                series.sm_util.push_back(NO_DATA);
                series.mem_mb.push_back(NO_DATA);
                series.device_util.push_back(NO_DATA);
                series.device_mem_used_mb.push_back(NO_DATA);
                return;
            }

            series.sm_util.push_back(gpu_metrics.tree_sm_percent);
            series.mem_mb.push_back(static_cast<double>(gpu_metrics.tree_mem_bytes) / BYTES_PER_MB);
            series.device_util.push_back(gpu_metrics.device_util_percent);
            series.device_mem_used_mb.push_back(static_cast<double>(gpu_metrics.device_mem_used_bytes) / BYTES_PER_MB);
        }

    } // namespace

    void ScrapeHardwareMetrics(std::atomic_bool& stop, const HardwareMetricsContext& context, HardwareMetrics& metrics) {
        metrics.cpu_util.reserve(1000);
        metrics.ram_mb.reserve(1000);
        metrics.num_processes.reserve(1000);
        metrics.elapsed_sec.reserve(1000);
        metrics.count = 0;

        std::vector<GpuDevice> gpu_devices;
        metrics.gpu_metrics_available = InitGpuMonitoring(gpu_devices, metrics.gpu_driver_version, metrics.gpu_error);
        metrics.gpus.clear();
        for (const GpuDevice& device : gpu_devices) {
            GpuMetricsSeries series;
            series.index = device.index;
            series.name = device.name;
            series.uuid = device.uuid;
            series.memory_total_mb = static_cast<double>(device.memory_total_bytes) / BYTES_PER_MB;
            series.sm_util.reserve(1000);
            series.mem_mb.reserve(1000);
            series.device_util.reserve(1000);
            series.device_mem_used_mb.reserve(1000);
            metrics.gpus.push_back(std::move(series));
        }

        ProcessTreeSample prev_sample{};
        ProcessCpuMetrics cpu_metrics{};
        GpuDeviceMetrics gpu_metrics{};

        // Just gets us valid metrics on first loop iteration, can be skipped. For the GPUs, this moves
        // the utilization cursors past the history NVML already held.
        PollProcessCpuMetrics(context.server_pid, prev_sample, cpu_metrics);
        for (GpuDevice& device : gpu_devices) {
            PollGpuMetrics(device, prev_sample, gpu_metrics);
        }

        metrics.start = context.start;
        metrics.wall_start = context.wall_start;

        auto next_tick = std::chrono::steady_clock::now();
        while (!stop.load()) {
            next_tick += context.interval;

            // First poll is valid since earlier call set prev_sample to a valid state
            if (PollProcessCpuMetrics(context.server_pid, prev_sample, cpu_metrics)) {
                // prev_sample now holds the tree just read, so this is the same set of processes as the CPU figures
                for (size_t i = 0; i < gpu_devices.size(); i++) {
                    PollGpuMetrics(gpu_devices[i], prev_sample, gpu_metrics);
                    RecordGpuSample(metrics.gpus[i], gpu_metrics);
                }

                metrics.cpu_util.push_back(cpu_metrics.cpu_percent);
                metrics.ram_mb.push_back(static_cast<double>(cpu_metrics.ram_kb) / 1024.0); // Store RAM usage in MB
                metrics.num_processes.push_back(cpu_metrics.num_processes);
                metrics.elapsed_sec.push_back(std::chrono::duration<double>(std::chrono::steady_clock::now() - metrics.start).count());
                metrics.count++;
            }

            std::this_thread::sleep_until(next_tick);
        }

        if (metrics.gpu_metrics_available) {
            ShutdownGpuMonitoring();
        }
    }

    nlohmann::json GenerateHardwareMetricsReport(const HardwareMetrics& metrics, logging::Logger& logger) {
        time_t start_time_t = std::chrono::system_clock::to_time_t(metrics.wall_start);

        auto start_ms_since_epoch = std::chrono::duration_cast<std::chrono::milliseconds>(metrics.wall_start.time_since_epoch()).count();
        auto start_sec_fraction = (start_ms_since_epoch % 1000) / 100; // tenths of a second

        struct tm local_tm;
        localtime_r(&start_time_t, &local_tm);

        char start_time_str[32];
        size_t n = strftime(start_time_str, sizeof(start_time_str), "%Y-%m-%d %H:%M:%S", &local_tm);
        n += snprintf(start_time_str + n, sizeof(start_time_str) - n, ".%1lld", start_sec_fraction);
        
        if (n >= sizeof(start_time_str)) {
            logger.warning("Start time string truncated somehow");
        }

        bool cpu_util_ok = metrics.cpu_util.size() == metrics.count;
        bool ram_mb_ok = metrics.ram_mb.size() == metrics.count;
        bool num_processes_ok = metrics.num_processes.size() == metrics.count;
        bool elapsed_sec_ok = metrics.elapsed_sec.size() == metrics.count;
        if (!(cpu_util_ok && ram_mb_ok && num_processes_ok && elapsed_sec_ok)) {
            logger.error("Metrics data corrupted! Size mismatch: cpu_util=%zu, ram_mb=%zu, num_processes=%zu, elapsed_sec=%zu, recorded count=%d",
                         metrics.cpu_util.size(), metrics.ram_mb.size(), metrics.num_processes.size(), metrics.elapsed_sec.size(), metrics.count);
        }

        nlohmann::json gpu_report = nlohmann::json::object();
        gpu_report["available"] = metrics.gpu_metrics_available;
        if (metrics.gpu_metrics_available) {
            gpu_report["driver_version"] = metrics.gpu_driver_version;
            logger.info("GPU metrics collected for %zu GPU(s)", metrics.gpus.size());
        }
        else {
            gpu_report["error"] = metrics.gpu_error;
            logger.warning("No GPU metrics collected: %s", metrics.gpu_error.c_str());
        }

        gpu_report["devices"] = nlohmann::json::array();
        for (const GpuMetricsSeries& series : metrics.gpus) {
            const size_t expected = static_cast<size_t>(metrics.count);
            if (series.sm_util.size() != expected || series.mem_mb.size() != expected ||
                series.device_util.size() != expected || series.device_mem_used_mb.size() != expected) {
                logger.error("GPU %u metrics data corrupted! Size mismatch: sm_util=%zu, mem_mb=%zu, device_util=%zu, device_mem_used_mb=%zu, recorded count=%d",
                             series.index, series.sm_util.size(), series.mem_mb.size(), series.device_util.size(), series.device_mem_used_mb.size(), metrics.count);
            }

            // NaN values are written as null
            nlohmann::json device = nlohmann::json::object();
            device["index"] = series.index;
            device["name"] = series.name;
            device["uuid"] = series.uuid;
            device["memory_total_mb"] = series.memory_total_mb;
            device["sm_util"] = series.sm_util;
            device["mem_mb"] = series.mem_mb;
            device["device_util"] = series.device_util;
            device["device_mem_used_mb"] = series.device_mem_used_mb;
            gpu_report["devices"].push_back(std::move(device));
        }

        nlohmann::json report = nlohmann::json::object();
        report["cpu_util"] = metrics.cpu_util;
        report["ram_mb"] = metrics.ram_mb;
        report["num_processes"] = metrics.num_processes;
        report["elapsed_sec"] = metrics.elapsed_sec;
        report["start_time"] = std::string(start_time_str);
        report["gpu"] = std::move(gpu_report);
        return report;
    }

} // namespace process
