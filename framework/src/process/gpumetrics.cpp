#include "process/gpumetrics.h"
#include "process/cpumetrics.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>
#include <sys/types.h>

#include <nvml.h>

namespace process {

    namespace {

        // NVML's list queries take a buffer and its size in entries. Called without a buffer, they give
        // the size needed in count (returning NVML_SUCCESS or NVML_ERROR_INSUFFICIENT_SIZE, depending on
        // the query). This grows buf to fit, then fills it, setting count to the number of entries written.
        // NVML_ERROR_NOT_FOUND, with count 0, means there was nothing to list (for the sample queries:
        // nothing newer than the cursor).
        template <typename T, typename Query>
        nvmlReturn_t ReadList(std::vector<T>& buf, unsigned int& count, Query query) {
            count = 0;
            nvmlReturn_t ret = query(nullptr, &count);
            if (ret != NVML_SUCCESS && ret != NVML_ERROR_INSUFFICIENT_SIZE) { return ret; }
            if (count == 0) { return NVML_ERROR_NOT_FOUND; }

            // More entries can appear between calls, so leave some room and retry a few times if needed
            for (int attempt = 0; attempt < 3; attempt++) {
                if (buf.size() < count + 8) { buf.resize(count + 8); }
                count = static_cast<unsigned int>(buf.size());
                ret = query(buf.data(), &count);
                if (ret != NVML_ERROR_INSUFFICIENT_SIZE) { break; }
            }

            if (ret != NVML_SUCCESS) { count = 0; }
            return ret;
        }

        double SampleValue(nvmlValueType_t type, const nvmlValue_t& value) {
            switch (type) {
                case NVML_VALUE_TYPE_DOUBLE:             return value.dVal;
                case NVML_VALUE_TYPE_UNSIGNED_LONG:      return static_cast<double>(value.ulVal);
                case NVML_VALUE_TYPE_UNSIGNED_LONG_LONG: return static_cast<double>(value.ullVal);
                case NVML_VALUE_TYPE_SIGNED_LONG_LONG:   return static_cast<double>(value.sllVal);
                default:                                 return static_cast<double>(value.uiVal);
            }
        }

        bool InTree(const ProcessTreeSample& tree, unsigned int pid) {
            return tree.cpu_times.find(static_cast<pid_t>(pid)) != tree.cpu_times.end();
        }

    } // namespace

    bool InitGpuMonitoring(std::vector<GpuDevice>& devices, std::string& driver_version, std::string& error) {
        devices.clear();

        nvmlReturn_t ret = nvmlInit();
        if (ret != NVML_SUCCESS) {
            error = std::string("nvmlInit failed: ") + nvmlErrorString(ret);
            return false;
        }

        char version[NVML_SYSTEM_DRIVER_VERSION_BUFFER_SIZE];
        if (nvmlSystemGetDriverVersion(version, sizeof(version)) == NVML_SUCCESS) {
            driver_version = version;
        }

        unsigned int count = 0;
        ret = nvmlDeviceGetCount(&count);
        if (ret != NVML_SUCCESS) {
            error = std::string("nvmlDeviceGetCount failed: ") + nvmlErrorString(ret);
            nvmlShutdown();
            return false;
        }

        for (unsigned int i = 0; i < count; i++) {
            GpuDevice device{};
            if (nvmlDeviceGetHandleByIndex(i, &device.handle) != NVML_SUCCESS) { continue; }
            device.index = i;

            char buf[256];
            if (nvmlDeviceGetName(device.handle, buf, sizeof(buf)) == NVML_SUCCESS) { device.name = buf; }
            if (nvmlDeviceGetUUID(device.handle, buf, sizeof(buf)) == NVML_SUCCESS) { device.uuid = buf; }

            nvmlMemory_t memory;
            if (nvmlDeviceGetMemoryInfo(device.handle, &memory) == NVML_SUCCESS) {
                device.memory_total_bytes = memory.total;
            }

            devices.push_back(std::move(device));
        }

        return true;
    }

    void ShutdownGpuMonitoring() {
        nvmlShutdown();
    }

    bool PollGpuMetrics(GpuDevice& device, const ProcessTreeSample& tree, GpuDeviceMetrics& metrics) {
        constexpr double NO_DATA = std::numeric_limits<double>::quiet_NaN();

        metrics.valid = false;
        metrics.tree_mem_bytes = 0;
        metrics.device_mem_used_bytes = 0;
        metrics.tree_sm_percent = NO_DATA;
        metrics.device_util_percent = NO_DATA;

        nvmlMemory_t memory;
        if (nvmlDeviceGetMemoryInfo(device.handle, &memory) != NVML_SUCCESS) { return false; }
        metrics.device_mem_used_bytes = memory.used;

        // --- GPU memory of the tree's processes ---
        unsigned int count = 0;
        nvmlReturn_t ret = ReadList(device.process_buf, count, [&](nvmlProcessInfo_t* buf, unsigned int* n) {
            return nvmlDeviceGetComputeRunningProcesses(device.handle, n, buf);
        });
        if (ret != NVML_SUCCESS && ret != NVML_ERROR_NOT_FOUND) { return false; }

        for (unsigned int i = 0; i < count; i++) {
            const nvmlProcessInfo_t& info = device.process_buf[i];
            // NVML_VALUE_NOT_AVAILABLE when the driver can't attribute memory to processes
            if (InTree(tree, info.pid) && info.usedGpuMemory != static_cast<unsigned long long>(NVML_VALUE_NOT_AVAILABLE)) {
                metrics.tree_mem_bytes += info.usedGpuMemory;
            }
        }

        // Memory is what matters most here, so from now on a failed query only leaves its figure as NaN

        // --- Device-wide utilization ---
        // Its samples say whether the driver sampled at all during the interval, which is what tells a
        // tree with no samples of its own (idle) apart from an interval with no samples (unknown).
        nvmlValueType_t value_type = NVML_VALUE_TYPE_UNSIGNED_INT;
        ret = ReadList(device.device_util_buf, count, [&](nvmlSample_t* buf, unsigned int* n) {
            return nvmlDeviceGetSamples(device.handle, NVML_GPU_UTILIZATION_SAMPLES, device.device_samples_seen_us, &value_type, n, buf);
        });
        if (ret == NVML_SUCCESS && count > 0) {
            double sum = 0.0;
            for (unsigned int i = 0; i < count; i++) {
                const nvmlSample_t& sample = device.device_util_buf[i];
                sum += SampleValue(value_type, sample.sampleValue);
                device.device_samples_seen_us = std::max(device.device_samples_seen_us, sample.timeStamp);
            }
            metrics.device_util_percent = sum / static_cast<double>(count);
        }

        // --- SM utilization of the tree's processes ---
        // The driver only records samples for processes that had work on the GPU, so a process with none
        // in the interval was idle. A process can have several samples in an interval; it gets the mean
        // of them, and the tree the sum of its processes' means.
        ret = ReadList(device.process_util_buf, count, [&](nvmlProcessUtilizationSample_t* buf, unsigned int* n) {
            return nvmlDeviceGetProcessUtilization(device.handle, buf, n, device.process_samples_seen_us);
        });
        if (ret == NVML_SUCCESS) {
            // The tree rarely has more than a few processes on a GPU, so a linear search is fine
            std::vector<std::pair<unsigned int, std::pair<double, int>>> per_pid; // pid -> (sum, count)
            for (unsigned int i = 0; i < count; i++) {
                const nvmlProcessUtilizationSample_t& sample = device.process_util_buf[i];
                device.process_samples_seen_us = std::max(device.process_samples_seen_us, sample.timeStamp);
                if (!InTree(tree, sample.pid)) { continue; }

                auto it = std::find_if(per_pid.begin(), per_pid.end(), [&](const auto& entry) { return entry.first == sample.pid; });
                if (it == per_pid.end()) {
                    per_pid.push_back({sample.pid, {0.0, 0}});
                    it = per_pid.end() - 1;
                }
                it->second.first += static_cast<double>(sample.smUtil);
                it->second.second++;
            }

            double tree_sm = 0.0;
            for (const auto& [pid, sum_count] : per_pid) {
                tree_sm += sum_count.first / static_cast<double>(sum_count.second);
            }
            metrics.tree_sm_percent = tree_sm;
        }
        else if (ret == NVML_ERROR_NOT_FOUND && !std::isnan(metrics.device_util_percent)) {
            // The driver sampled during the interval, but no process had work on the GPU
            metrics.tree_sm_percent = 0.0;
        }

        metrics.valid = true;
        return true;
    }

} // namespace process
