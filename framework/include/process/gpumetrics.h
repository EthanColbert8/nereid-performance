#pragma once

#include "process/cpumetrics.h"

#include <cstdint>
#include <string>
#include <vector>

#include <nvml.h>

namespace process {

    // A GPU visible through NVML (the library nvidia-smi is built on). The sample cursors and buffers
    // carry state from one poll to the next.
    struct GpuDevice {
        nvmlDevice_t handle;
        unsigned int index; // NVML's index, which is the one nvidia-smi shows (not affected by CUDA_VISIBLE_DEVICES)
        std::string name;
        std::string uuid;
        uint64_t memory_total_bytes;

        // NVML keeps a short history of utilization samples (one every 1/6 s to 1 s, depending on the GPU),
        // each with a CPU timestamp in microseconds. These are the newest timestamps already read, so each
        // poll sees only the samples the driver took since the last one. Device-wide and per-process samples
        // get separate cursors so that neither can skip the other's samples if they are written at different times.
        unsigned long long device_samples_seen_us;
        unsigned long long process_samples_seen_us;

        // Reused between polls so polling doesn't allocate
        std::vector<nvmlProcessInfo_t> process_buf;
        std::vector<nvmlProcessUtilizationSample_t> process_util_buf;
        std::vector<nvmlSample_t> device_util_buf;
    };

    struct GpuDeviceMetrics {
        // Summed over every process in the tree with a CUDA context on this GPU: the GPU memory NVML says
        // each one uses (its context plus whatever it allocated, including memory a caching allocator holds
        // but isn't using right now)
        uint64_t tree_mem_bytes;
        uint64_t device_mem_used_bytes; // by every process, the tree's or not

        // Percent of the time in the interval that kernels from the tree (or from anyone, for the device)
        // were running on the GPU's SMs, averaged over the driver's samples in the interval. A kernel counts
        // as running however few SMs it occupies, so this is an upper bound on how much of the GPU's compute
        // was busy. The tree's figure is summed over its processes. Both are NaN if the driver took no
        // samples during the interval.
        double tree_sm_percent;
        double device_util_percent;

        bool valid;
    };

    // Initializes NVML and finds every GPU it lets this process see. A GPU NVML lists but won't give a
    // handle for (as for one not allocated to this job) is skipped. On failure, error says why. Each
    // successful call must be paired with a ShutdownGpuMonitoring call.
    bool InitGpuMonitoring(std::vector<GpuDevice>& devices, std::string& driver_version, std::string& error);
    void ShutdownGpuMonitoring();

    // Measures GPU use of the process tree in tree (as left by PollProcessCpuMetrics) on device since the
    // previous call for that device. The first call for a device reads all of the utilization history
    // NVML still holds, so its utilization figures should be discarded. Returns false, with metrics.valid
    // unset, if NVML could not be queried.
    bool PollGpuMetrics(GpuDevice& device, const ProcessTreeSample& tree, GpuDeviceMetrics& metrics);

} // namespace process
