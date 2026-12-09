/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

// Windows implementation of SystemStats (the Linux build uses libstatgrab).

#include <os/SystemStats.h>

#include <winioctl.h>
#include <psapi.h>

#include <map>
#include <mutex>
#include <string>

namespace {
    uint64_t filetime_to_u64(const FILETIME &ft) {
        return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    }

    struct disk_sample_t {
        uint64_t bytes_read{};
        uint64_t bytes_written{};
        int64_t query_time{}; // 100ns units
    };

    std::mutex stats_mutex;
    uint64_t prev_idle{}, prev_kernel{}, prev_user{};
    std::map<std::string, disk_sample_t> prev_disks;
} // namespace

double SystemStats::get_cpu_usage() {
    FILETIME idle_ft, kernel_ft, user_ft;
    if (!GetSystemTimes(&idle_ft, &kernel_ft, &user_ft))
        return 0.0;

    const uint64_t idle = filetime_to_u64(idle_ft);
    const uint64_t kernel = filetime_to_u64(kernel_ft); // includes idle time
    const uint64_t user = filetime_to_u64(user_ft);

    std::lock_guard lock(stats_mutex);

    const uint64_t d_idle = idle - prev_idle;
    const uint64_t d_total = (kernel - prev_kernel) + (user - prev_user);
    const bool first = prev_kernel == 0;

    prev_idle = idle;
    prev_kernel = kernel;
    prev_user = user;

    if (first || d_total == 0)
        return 0.0;

    const double busy = static_cast<double>(d_total - std::min(d_idle, d_total));
    return 100.0 * busy / static_cast<double>(d_total);
}

mem_stats_t SystemStats::get_mem_stats() {
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status))
        return {};

    // Standby (cached) pages are counted as available by Windows; report them
    // via the performance API so "cached" means the same as on Linux.
    uint64_t cached = 0;
    PERFORMANCE_INFORMATION perf{};
    perf.cb = sizeof(perf);
    if (GetPerformanceInfo(&perf, sizeof(perf)))
        cached = static_cast<uint64_t>(perf.SystemCache) * perf.PageSize;

    return {
        .total = status.ullTotalPhys,
        .free = status.ullAvailPhys,
        .used = status.ullTotalPhys - status.ullAvailPhys,
        .cached = cached
    };
}

std::vector<disk_stats_t> SystemStats::get_io_stats() {
    std::vector<disk_stats_t> stats;

    // Physical drives are numbered contiguously from 0; stop at the first gap
    // after a reasonable bound. Opening with no access rights does not need
    // administrator privileges for IOCTL_DISK_PERFORMANCE.
    for (int i = 0; i < 32; i++) {
        const std::string path = "\\\\.\\PhysicalDrive" + std::to_string(i);
        HANDLE h = CreateFileA(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_NOT_FOUND)
                break;
            continue;
        }

        DISK_PERFORMANCE perf{};
        DWORD returned = 0;
        const BOOL ok = DeviceIoControl(h, IOCTL_DISK_PERFORMANCE, nullptr, 0, &perf, sizeof(perf), &returned, nullptr);
        CloseHandle(h);
        if (!ok)
            continue;

        const std::string name = "PhysicalDrive" + std::to_string(i);
        disk_sample_t sample{
            static_cast<uint64_t>(perf.BytesRead.QuadPart),
            static_cast<uint64_t>(perf.BytesWritten.QuadPart),
            perf.QueryTime.QuadPart
        };

        double read_per_sec = 0.0, write_per_sec = 0.0;
        {
            std::lock_guard lock(stats_mutex);
            if (const auto it = prev_disks.find(name); it != prev_disks.end()) {
                const double secs = static_cast<double>(sample.query_time - it->second.query_time) / 1e7;
                if (secs > 0) {
                    read_per_sec = static_cast<double>(sample.bytes_read - it->second.bytes_read) / secs;
                    write_per_sec = static_cast<double>(sample.bytes_written - it->second.bytes_written) / secs;
                }
            }
            prev_disks[name] = sample;
        }

        // Windows has no iowait equivalent.
        stats.emplace_back(name, sample.bytes_read, sample.bytes_written, read_per_sec, write_per_sec, 0.0);
    }

    return stats;
}
