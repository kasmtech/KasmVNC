/* Copyright (C) 2021 Kasm Web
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
 *
 * You should have received a copy of the GNU General Public License
 * along with this software; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307,
 * USA.
 */

#include "cpuid.h"
#include <cstdint>
#include "LogWriter.h"

#ifdef _MSC_VER
#include <intrin.h>
#include <vector>
#endif

static uint32_t cpuid[4] = {};
static uint32_t extcpuid[4] = {};

static void getcpuid() {
	if (cpuid[0])
		return;

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
	__cpuidex(reinterpret_cast<int *>(cpuid), 1, 0);
	__cpuidex(reinterpret_cast<int *>(extcpuid), 7, 0);
	return;
#endif

#if defined(__x86_64__) || defined(__i386__)
	uint32_t eax, ecx = 0;

	eax = 1; // normal feature bits

	__asm__ __volatile__(
		"cpuid\n\t"
		: "=a"(cpuid[0]), "=b"(cpuid[1]), "=c"(cpuid[2]), "=d"(cpuid[3])
		: "0"(eax), "2"(ecx)
	);

	eax = 7; // ext feature bits
	ecx = 0;

	__asm__ __volatile__(
		"cpuid\n\t"
		: "=a"(extcpuid[0]), "=b"(extcpuid[1]), "=c"(extcpuid[2]), "=d"(extcpuid[3])
		: "0"(eax), "2"(ecx)
	);
#endif
}

namespace rfb {

bool supportsSSE2() {
	getcpuid();
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
	#define bit_SSE2        (1 << 26)
	return cpuid[3] & bit_SSE2;
#endif
	return false;
}

bool supportsAVX512f() {
	getcpuid();
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
	#define bit_AVX512f        (1 << 16)
	return extcpuid[1] & bit_AVX512f;
#endif
	return false;
}

}; // namespace rfb

namespace cpu_info {
    static rfb::LogWriter log("CpuFeatures");
    inline CpuFeatures::CpuFeatures()
    {
#ifdef _WIN32
        int leaf1[4]{}, leaf7[4]{}, ext1[4]{}, maxLeaf[4]{}, maxExt[4]{};
        __cpuid(maxLeaf, 0);
        __cpuid(leaf1, 1);
        if (maxLeaf[0] >= 7)
            __cpuidex(leaf7, 7, 0);
        __cpuid(maxExt, 0x80000000);
        if (static_cast<unsigned>(maxExt[0]) >= 0x80000001)
            __cpuid(ext1, 0x80000001);

        // AVX also needs OS support for saving the YMM state (OSXSAVE + XCR0).
        const bool osxsave = leaf1[2] & (1 << 27);
        const bool ymmEnabled = osxsave && ((_xgetbv(0) & 0x6) == 0x6);
        const bool zmmEnabled = osxsave && ((_xgetbv(0) & 0xe6) == 0xe6);

        data.flags[CPU_FEATURE_SSE2] = (leaf1[3] >> 26) & 1;
        data.flags[CPU_FEATURE_SSE4_1] = (leaf1[2] >> 19) & 1;
        data.flags[CPU_FEATURE_SSE4_2] = (leaf1[2] >> 20) & 1;
        data.flags[CPU_FEATURE_SSE4A] = (ext1[2] >> 6) & 1;
        data.flags[CPU_FEATURE_AVX] = ymmEnabled && ((leaf1[2] >> 28) & 1);
        data.flags[CPU_FEATURE_AVX2] = ymmEnabled && ((leaf7[1] >> 5) & 1);
        data.flags[CPU_FEATURE_AVX512F] = zmmEnabled && ((leaf7[1] >> 16) & 1);

        DWORD len = 0;
        GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
        std::vector<char> buf(len);
        auto *info = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(buf.data());
        int cores = 0, logical = 0;
        if (len && GetLogicalProcessorInformationEx(RelationProcessorCore, info, &len)) {
            for (DWORD off = 0; off < len;) {
                auto *entry = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(buf.data() + off);
                cores++;
                for (WORD g = 0; g < entry->Processor.GroupCount; g++)
                    logical += __popcnt64(entry->Processor.GroupMask[g].Mask);
                off += entry->Size;
            }
        }
        data.num_cores = cores;
        data.total_logical_cpus = logical;
#else
        if (!cpuid_present())
        {
            log.error("CPU does not support CPUID.");
            return;
        }

        cpu_raw_data_t raw{};

        if (cpuid_get_raw_data(&raw) < 0)
        {
            log.error("Cannot get CPUID raw data.");
            return;
        }

        if (cpu_identify(&raw, &data) < 0)
        {
            log.error("Cannot identify CPU.");
        }
#endif
    }
} // namespace cpu_info
