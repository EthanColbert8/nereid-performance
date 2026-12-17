#include "process/cpumetrics.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <unordered_map>
#include <utility>
#include <vector>
#include <dirent.h>
#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

namespace process {

    namespace {

        struct ProcStat {
            pid_t pid;
            pid_t ppid;
            int64_t cpu_ticks; // utime + stime, over all of the process's threads
            uint64_t start_ticks;
        };

        // Reads a procfs file into buf (NUL-terminated, truncated to fit). Returns false if it can't be opened or read.
        bool ReadProcFile(const char* path, char* buf, size_t size) {
            int fd = open(path, O_RDONLY | O_CLOEXEC);
            if (fd < 0) { return false; }

            size_t total = 0;
            while (total < size - 1) {
                ssize_t n = read(fd, buf + total, size - 1 - total);
                if (n < 0) {
                    if (errno == EINTR) { continue; }
                    close(fd);
                    return false;
                }
                if (n == 0) { break; }
                total += static_cast<size_t>(n);
            }

            close(fd);
            buf[total] = '\0';
            return true;
        }

        // Parses /proc/[pid]/stat; field numbers below are the ones in proc_pid_stat(5)
        bool ReadProcStat(pid_t pid, ProcStat& out) {
            char path[64];
            snprintf(path, sizeof(path), "/proc/%d/stat", static_cast<int>(pid));

            // Everything through field 22 fits in well under 1024 bytes; the rest isn't needed
            char buf[1024];
            if (!ReadProcFile(path, buf, sizeof(buf))) { return false; }

            // The command name (field 2) is in parentheses and may itself contain spaces or ')'
            const char* p = strrchr(buf, ')');
            if (p == nullptr) { return false; }
            p++;

            int64_t utime = 0, stime = 0;
            for (int field = 3; field <= 22; field++) {
                while (*p == ' ') { p++; }
                if (*p == '\0') { return false; }

                if (field == 4) { out.ppid = static_cast<pid_t>(strtol(p, nullptr, 10)); }
                else if (field == 14) { utime = strtoll(p, nullptr, 10); }
                else if (field == 15) { stime = strtoll(p, nullptr, 10); }
                else if (field == 22) { out.start_ticks = strtoull(p, nullptr, 10); }

                while (*p != ' ' && *p != '\0') { p++; }
            }

            out.pid = pid;
            out.cpu_ticks = utime + stime;
            return true;
        }

        // Finds a "Key:   <n> kB" line in a procfs file's contents. Absent keys give 0, since a zombie
        // process has no memory and so no memory lines.
        int64_t FindKbField(const char* buf, const char* key) {
            const size_t key_len = strlen(key);
            for (const char* line = buf; *line != '\0'; ) {
                if (strncmp(line, key, key_len) == 0) {
                    return strtoll(line + key_len, nullptr, 10);
                }
                const char* next = strchr(line, '\n');
                if (next == nullptr) { break; }
                line = next + 1;
            }
            return 0;
        }

        // VmRSS is a counter the kernel keeps, so reading it is cheap. PSS (from smaps_rollup) would split
        // pages shared between processes in the tree instead of counting them in each, but reading it
        // walks the process's page tables: ~50 ms for a 4 GB process, too slow to poll several times a
        // second without taking CPU from the benchmark's clients.
        bool ReadRssKb(pid_t pid, int64_t& kb) {
            char path[64];
            snprintf(path, sizeof(path), "/proc/%d/status", static_cast<int>(pid));

            char buf[4096];
            if (!ReadProcFile(path, buf, sizeof(buf))) { return false; }

            kb = FindKbField(buf, "VmRSS:");
            return true;
        }

        bool PollRawSample(pid_t root_pid, ProcessTreeSample& sample) {
            sample.valid = false;
            sample.timestamp = std::chrono::steady_clock::now();
            sample.cpu_times.clear();
            sample.mem_kb = 0;

            ProcStat root;
            if (!ReadProcStat(root_pid, root)) { return false; }

            // procfs has no list of a process's descendants, so read every process's parent and walk
            // down from the root. A process whose parent exits is moved to init (or a subreaper) and so
            // drops out of the tree.
            std::unordered_map<pid_t, std::vector<ProcStat>> children;
            DIR* proc_dir = opendir("/proc");
            if (proc_dir == nullptr) { return false; }

            while (const dirent* entry = readdir(proc_dir)) {
                if (entry->d_name[0] < '1' || entry->d_name[0] > '9') { continue; }

                char* end = nullptr;
                const long pid = strtol(entry->d_name, &end, 10);
                if (*end != '\0' || pid == root_pid) { continue; }

                ProcStat stat;
                if (ReadProcStat(static_cast<pid_t>(pid), stat)) {
                    children[stat.ppid].push_back(stat);
                }
            }
            closedir(proc_dir);

            std::vector<ProcStat> to_visit{root};
            while (!to_visit.empty()) {
                const ProcStat stat = to_visit.back();
                to_visit.pop_back();

                // Can only fail if PIDs were reused mid-scan in a way that makes a loop; don't follow it
                if (!sample.cpu_times.emplace(stat.pid, ProcessCpuTime{stat.start_ticks, stat.cpu_ticks}).second) {
                    continue;
                }

                // A process that exits between reading its stat and its memory counts as 0 memory
                int64_t kb = 0;
                if (ReadRssKb(stat.pid, kb)) { sample.mem_kb += kb; }

                const auto it = children.find(stat.pid);
                if (it != children.end()) {
                    to_visit.insert(to_visit.end(), it->second.begin(), it->second.end());
                }
            }

            sample.valid = true;
            return true;
        }

    } // namespace

    bool PollProcessCpuMetrics(pid_t root_pid, ProcessTreeSample& prev, ProcessCpuMetrics& metrics) {
        metrics.valid = false;

        ProcessTreeSample current;
        if (!PollRawSample(root_pid, current)) {
            prev.valid = false;
            return false;
        }

        if (!prev.valid) {
            prev = std::move(current);
            return false;
        }

        // CPU time used in this interval, process by process. A process that wasn't there last time (or
        // whose PID now belongs to a new process) started during the interval, so all of its CPU time
        // counts. A process that exited during the interval is missing from current, so the CPU time it
        // used between the last sample and exiting is lost: at most one interval's worth per process.
        int64_t interval_ticks = 0;
        for (const auto& [pid, now] : current.cpu_times) {
            const auto it = prev.cpu_times.find(pid);
            if (it != prev.cpu_times.end() && it->second.start_ticks == now.start_ticks) {
                const int64_t delta = now.cpu_ticks - it->second.cpu_ticks;
                if (delta > 0) { interval_ticks += delta; }
            }
            else {
                interval_ticks += now.cpu_ticks;
            }
        }

        static const int64_t ticks_per_sec = static_cast<int64_t>(sysconf(_SC_CLK_TCK));
        const double elapsed_sec = std::chrono::duration<double>(current.timestamp - prev.timestamp).count();
        const double cpu_secs_used = static_cast<double>(interval_ticks) / static_cast<double>(ticks_per_sec);

        metrics.cpu_percent = elapsed_sec > 0.0 ? (cpu_secs_used / elapsed_sec) * 100.0 : 0.0;
        metrics.ram_kb = current.mem_kb;
        metrics.num_processes = static_cast<int>(current.cpu_times.size());
        metrics.valid = true;

        prev = std::move(current);
        return true;
    }

} // namespace process
