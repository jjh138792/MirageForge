// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#pragma once

#include <ctime>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>
#include "vfs/vfs_common.hpp"

namespace mirage {

inline std::vector<int> build_opp_steps(int min_khz, int max_khz) {
    std::vector<int> steps;
    if (max_khz <= min_khz) {
        steps.push_back(max_khz);
        return steps;
    }
    constexpr int kNumSteps = 8;
    for (int i = 0; i < kNumSteps; ++i) {
        long raw = min_khz + ((long)(max_khz - min_khz) * i) / (kNumSteps - 1);
        if (i > 0 && i < kNumSteps - 1) {
            raw = (raw / 19200L) * 19200L;
        }
        steps.push_back(static_cast<int>(raw));
    }
    return steps;
}

// 严格零捏造：仅按用户显式配置的 CPU_CLUSTERS 解析集群，不再凭空脑补骁龙/天玑拓扑
inline void init_vfs_clusters_lightweight() {
    g_cfg.vfs.clusters.clear();
    if (!g_cfg.vfs.enable_cpu && !g_cfg.vfs.enable_vfs_nodes) return;
    if (g_cfg.vfs.cpu_clusters_spec.empty()) return;

    auto segs = split_str(g_cfg.vfs.cpu_clusters_spec, ';');
    for (const auto &seg : segs) {
        auto parts = split_str(seg, ':');
        if (parts.size() >= 3) {
            auto range = split_str(parts[0], '-');
            int c_start = std::atoi(range[0].c_str());
            int c_end = (range.size() >= 2) ? std::atoi(range[1].c_str()) : c_start;
            int f_min = std::atoi(parts[1].c_str());
            int f_max = std::atoi(parts[2].c_str());
            if (c_start >= 0 && c_end >= c_start && f_max > 0) {
                CpuClusterSpec cl;
                cl.first_core = c_start;
                cl.last_core = c_end;
                cl.min_freq_khz = (f_min > 0 && f_min <= f_max) ? f_min : (f_max / 4);
                cl.max_freq_khz = f_max;
                cl.cpu_part = (c_end >= 6) ? 0xd87 : 0xd85;
                cl.capacity = (c_end >= 6) ? 1024 : 768;
                cl.opp_freqs_khz = build_opp_steps(cl.min_freq_khz, cl.max_freq_khz);
                g_cfg.vfs.clusters.push_back(cl);
            }
        }
    }
}

inline const CpuClusterSpec *find_cluster_for_core(int core_idx) noexcept {
    for (const auto &cl : g_cfg.vfs.clusters) {
        if (core_idx >= cl.first_core && core_idx <= cl.last_core) {
            return &cl;
        }
    }
    return nullptr;
}

inline int sample_live_core_freq_khz(int core_idx) noexcept {
    const CpuClusterSpec *cl = find_cluster_for_core(core_idx);
    if (!cl || cl->opp_freqs_khz.empty()) return 0;

    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t tick = static_cast<uint64_t>(ts.tv_sec) * 8ULL + static_cast<uint64_t>(ts.tv_nsec / 120000000L);
    uint64_t mix = (tick + static_cast<uint64_t>(core_idx) * 3ULL) ^ (tick >> 2);

    size_t n = cl->opp_freqs_khz.size();
    size_t idx = static_cast<size_t>((mix + static_cast<uint64_t>(core_idx)) % n);
    return cl->opp_freqs_khz[idx];
}

// 仅伪造与已配置集群直接相关的频点/关联核心节点；scaling_driver / scaling_governor 透传原生
inline bool synthesize_cpufreq_leaf(int core_id, const char *leaf, std::string *out_content, int *out_dyn_core) {
    const CpuClusterSpec *cl = find_cluster_for_core(core_id);
    if (!cl || !leaf || !out_content) return false;

    if (std::strcmp(leaf, "scaling_cur_freq") == 0 || std::strcmp(leaf, "cpuinfo_cur_freq") == 0) {
        int cur = sample_live_core_freq_khz(core_id);
        if (cur <= 0) return false;
        *out_content = std::to_string(cur) + "\n";
        if (out_dyn_core) *out_dyn_core = core_id;
        return true;
    }
    if (std::strcmp(leaf, "cpuinfo_max_freq") == 0 || std::strcmp(leaf, "scaling_max_freq") == 0 ||
        std::strcmp(leaf, "scaling_boost_frequencies") == 0) {
        *out_content = std::to_string(cl->max_freq_khz) + "\n";
        return true;
    }
    if (std::strcmp(leaf, "cpuinfo_min_freq") == 0 || std::strcmp(leaf, "scaling_min_freq") == 0) {
        *out_content = std::to_string(cl->min_freq_khz) + "\n";
        return true;
    }
    if (std::strcmp(leaf, "scaling_available_frequencies") == 0) {
        std::ostringstream ss;
        for (size_t i = 0; i < cl->opp_freqs_khz.size(); ++i) {
            if (i > 0) ss << " ";
            ss << cl->opp_freqs_khz[i];
        }
        ss << "\n";
        *out_content = ss.str();
        return true;
    }
    if (std::strcmp(leaf, "related_cpus") == 0 || std::strcmp(leaf, "affected_cpus") == 0) {
        std::ostringstream ss;
        for (int c = cl->first_core; c <= cl->last_core; ++c) {
            if (c > cl->first_core) ss << " ";
            ss << c;
        }
        ss << "\n";
        *out_content = ss.str();
        return true;
    }
    if (std::strcmp(leaf, "stats/time_in_state") == 0) {
        std::ostringstream ss;
        for (size_t i = 0; i < cl->opp_freqs_khz.size(); ++i) {
            ss << cl->opp_freqs_khz[i] << " " << ((i + 1) * 14200) << "\n";
        }
        *out_content = ss.str();
        return true;
    }
    return false;
}

inline int resolve_configured_cpu_cores() noexcept {
    if (g_cfg.vfs.cpu_cores > 0 && g_cfg.vfs.cpu_cores <= 32) {
        return g_cfg.vfs.cpu_cores;
    }
    int max_core = -1;
    for (const auto &cl : g_cfg.vfs.clusters) {
        if (cl.last_core > max_core) max_core = cl.last_core;
    }
    return (max_core >= 0 && max_core < 32) ? (max_core + 1) : 0;
}

inline bool synthesize_cpu_vfs_node(const std::string &norm, std::string *out_content, int *out_dyn_core) {
    const int cores = resolve_configured_cpu_cores();

    // 严格 0 改动：/proc/cpuinfo 仅在 enable_cpu 开启且已显式配置核数或 Hardware 时生效
    if (norm == "/proc/cpuinfo") {
        if (!g_cfg.vfs.enable_cpu) return false;
        if (cores <= 0 && g_cfg.vfs.cpu_hardware.empty()) return false;
        int eff_cores = cores > 0 ? cores : 8;
        std::ostringstream ss;
        ss << "Processor\t: AArch64 Processor rev 1 (aarch64)\n";
        for (int i = 0; i < eff_cores; ++i) {
            const CpuClusterSpec *cl = find_cluster_for_core(i);
            uint32_t part_id = cl ? cl->cpu_part : (i < 6 ? 0xd85 : 0xd87);
            ss << "processor\t: " << i << "\n"
               << "BogoMIPS\t: 38.40\n"
               << "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics fphp asimdhp cpuid asimdrdm jscvt fcma lrcpc dcpop sha3 sm3 sm4 asimddp sha512 sve asimdfhm dit uscat ilrcpc flagm ssbs sb paca pacg dcpodp sve2 sveaes svepmull svebitperm svesha3 svesm4 flagm2 frint svei8mm svebf16 i8mm bf16 dgh bti\n"
               << "CPU implementer\t: 0x41\n"
               << "CPU architecture: 8\n"
               << "CPU variant\t: 0x1\n"
               << "CPU part\t: 0x" << std::hex << part_id << std::dec << "\n"
               << "CPU revision\t: 1\n\n";
        }
        if (!g_cfg.vfs.cpu_hardware.empty()) {
            ss << "Hardware\t: " << g_cfg.vfs.cpu_hardware << "\n";
        }
        *out_content = ss.str();
        return true;
    }

    if (!g_cfg.vfs.enable_vfs_nodes) return false;

    const char *cpu_sub = nullptr;
    if (norm.rfind("/sys/devices/system/cpu/", 0) == 0) {
        cpu_sub = norm.c_str() + 24;
    } else if (norm.rfind("/sys/bus/cpu/devices/", 0) == 0) {
        cpu_sub = norm.c_str() + 21;
    }
    if (!cpu_sub || cores <= 0) return false;

    if (std::strcmp(cpu_sub, "present") == 0 ||
        std::strcmp(cpu_sub, "possible") == 0 ||
        std::strcmp(cpu_sub, "online") == 0) {
        *out_content = "0-" + std::to_string(cores - 1) + "\n";
        return true;
    }
    if (std::strcmp(cpu_sub, "offline") == 0) {
        *out_content = "\n";
        return true;
    }
    if (std::strcmp(cpu_sub, "kernel_max") == 0) {
        *out_content = std::to_string(cores - 1) + "\n";
        return true;
    }

    if (std::strncmp(cpu_sub, "cpu", 3) == 0 && cpu_sub[3] >= '0' && cpu_sub[3] <= '9') {
        char *endp = nullptr;
        int core_id = static_cast<int>(std::strtol(cpu_sub + 3, &endp, 10));
        if (core_id >= 0 && core_id < cores && endp && *endp == '/') {
            const char *rest = endp + 1;
            if (std::strncmp(rest, "cpufreq/", 8) == 0) {
                return synthesize_cpufreq_leaf(core_id, rest + 8, out_content, out_dyn_core);
            }
            const CpuClusterSpec *cl = find_cluster_for_core(core_id);
            if (std::strcmp(rest, "online") == 0) { *out_content = "1\n"; return true; }
            if (std::strcmp(rest, "cpu_capacity") == 0 && cl && cl->capacity > 0) {
                *out_content = std::to_string(cl->capacity) + "\n";
                return true;
            }
            if (std::strcmp(rest, "regs/identification/midr_el1") == 0 && !g_cfg.vfs.cpu_midr_el1.empty()) {
                *out_content = g_cfg.vfs.cpu_midr_el1 + "\n";
                return true;
            }
            if (std::strcmp(rest, "topology/core_id") == 0) { *out_content = std::to_string(core_id) + "\n"; return true; }
            if (std::strcmp(rest, "topology/cluster_id") == 0 && cl) { *out_content = std::to_string(cl->first_core) + "\n"; return true; }
            if (std::strcmp(rest, "topology/physical_package_id") == 0) { *out_content = "0\n"; return true; }
            if (std::strcmp(rest, "topology/core_cpus_list") == 0 && cl) {
                *out_content = std::to_string(cl->first_core) + "-" + std::to_string(cl->last_core) + "\n";
                return true;
            }
        }
    }

    if (std::strncmp(cpu_sub, "cpufreq/policy", 14) == 0 && cpu_sub[14] >= '0' && cpu_sub[14] <= '9') {
        char *endp = nullptr;
        int pol_id = static_cast<int>(std::strtol(cpu_sub + 14, &endp, 10));
        if (pol_id >= 0 && pol_id < cores && endp && *endp == '/') {
            return synthesize_cpufreq_leaf(pol_id, endp + 1, out_content, out_dyn_core);
        }
    }

    return false;
}

} // namespace mirage
