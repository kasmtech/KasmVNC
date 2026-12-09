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

// The subset of libcpuid's interface that rfb/cpuid.h uses, for Windows
// builds where libcpuid is unavailable. Filled in by cpuid.cxx using the
// MSVC __cpuid intrinsics and GetLogicalProcessorInformationEx.

#pragma once

#ifndef _WIN32
#error "cpuid_win32.h is only for Windows builds"
#endif

enum cpu_feature_t {
    CPU_FEATURE_SSE2,
    CPU_FEATURE_SSE4_1,
    CPU_FEATURE_SSE4_2,
    CPU_FEATURE_SSE4A,
    CPU_FEATURE_AVX,
    CPU_FEATURE_AVX2,
    CPU_FEATURE_AVX512F,
    NUM_CPU_FEATURES
};

struct cpu_id_t {
    unsigned char flags[NUM_CPU_FEATURES];
    int num_cores;
    int total_logical_cpus;
};
