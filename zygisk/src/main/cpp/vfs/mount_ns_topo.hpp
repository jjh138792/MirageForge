// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include "vfs/mount_ns_common.hpp"

namespace mirage {

constexpr uint32_t kMaxTopoTotalCores = 32;

// 拓扑目录级挂载完成位图
constexpr uint8_t kTopoFlagCpuDir    = 1u << 0; // /sys/devices/system/cpu 父目录整体绑定生效
constexpr uint8_t kTopoFlagBusDevs   = 1u << 1; // /sys/bus/cpu/devices 符号链接目录同步生效
constexpr uint8_t kTopoFlagCpufreqFallback = 1u << 2; // 极端回退：仅绑定 /sys/devices/system/cpu/cpufreq

struct TopoPolicyJob {
    int32_t policy_id    = 0;
    int32_t first_core   = 0;
    int32_t last_core    = 0;
    int32_t min_freq_khz = 0;
    int32_t max_freq_khz = 0;
    std::string opp_freqs;
    std::string time_in_state;
};

struct TopoCoreJob {
    int32_t core_id    = 0;
    int32_t policy_id  = -1; // < 0 表示该核无配置 cpufreq policy
    int32_t first_core = 0;
    int32_t last_core  = 0;
    int32_t capacity   = 0;
    std::string midr_el1;
};

struct TopoMountPlan {
    bool cpu_dir_overlay    = false;
    bool mount_bus_devices  = false;
    uint32_t total_cores    = 0;
    std::vector<TopoPolicyJob> policies;
    std::vector<TopoCoreJob> cores;

    bool has_policies() const noexcept { return !policies.empty(); }
    bool active() const noexcept { return cpu_dir_overlay && total_cores > 0; }

    uint32_t requested_units() const noexcept {
        if (!active()) return 0;
        return 1u + (mount_bus_devices ? 1u : 0u);
    }
};

struct TopoMountResult {
    uint8_t flags            = 0;
    uint8_t policies_mounted = 0;
    uint8_t cores_mounted    = 0;

    bool any_mounted() const noexcept { return flags != 0; }
};

// App 侧：根据目标核心数与集群规划整棵 /sys/devices/system/cpu (+ /sys/bus/cpu/devices) 合成方案
TopoMountPlan plan_cpu_topo_overlay(int cores);

// App <-> Companion 侧：拓扑计划 IPC 编解码
bool write_topo_plan_ipc(int fd, const TopoMountPlan &plan) noexcept;
bool read_topo_plan_ipc(int fd, TopoMountPlan *out_plan);

// Companion Worker 侧：在纯 RAM tmpfs 中一次性合成整棵 /sys/devices/system/cpu 与 /sys/bus/cpu/devices 并只读绑定
TopoMountResult apply_cpu_topo_overlay_in_worker(
    const char *pid_stage_dir,
    const TopoMountPlan &plan,
    bool is_force_ctx,
    LiveFdCollector *live_collector);

// App 侧：登记已生效的 CPU 父目录与路径别名
void register_topo_mounted_aliases(
    const TopoMountPlan &plan,
    uint8_t mounted_flags,
    uint32_t *out_alias_count);

} // namespace mirage
