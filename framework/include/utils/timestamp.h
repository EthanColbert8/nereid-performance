#pragma once

#include <cstdio>
#include <cstring>
#include <chrono>
#include <ctime>

namespace utils {

    // Formats a wall-clock time as "YYYY-MM-DD HH:MM:SS.t" (local time, tenths of a second)
    inline size_t FormatTimestamp(char* out, size_t out_size, std::chrono::system_clock::time_point when) {
        time_t when_time_t = std::chrono::system_clock::to_time_t(when);

        auto ms_since_epoch = std::chrono::duration_cast<std::chrono::milliseconds>(when.time_since_epoch()).count();
        long long sec_fraction = static_cast<long long>((ms_since_epoch % 1000) / 100); // tenths of a second

        struct tm local_tm;
        localtime_r(&when_time_t, &local_tm);

        size_t n = strftime(out, out_size, "%Y-%m-%d %H:%M:%S", &local_tm);
        n += snprintf(out + n, out_size - n, ".%1lld", sec_fraction);
        return n;
    }

    inline size_t FormatTimestamp(char* out, size_t out_size) {
        return FormatTimestamp(out, out_size, std::chrono::system_clock::now());
    }

} // namespace utils
