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
constexpr uint8_t kTopoFlagCpuDir          = 1u << 0; // /sys/devices/system/cpu 父目录整体绑定生效
constexpr uint8_t kTopoFlagBusDevs         = 1u << 1; // /sys/bus/cpu/devices 符号链接目录同步生效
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
    bool cpu_dir_overlay   = false;
    bool mount_bus_devices = false;
    uint32_t total_cores   = 0;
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

struct PendingLiveFreqFd {
    int fd        = -1;
    int32_t min_f = 0;
    int32_t max_f = 0;
};

// Tier 1 分离挂载描述符：在匿名 tmpfs 构树后经 open_tree 克隆，跨命名空间 move_mount 移入目标 App
struct DetachedTopoMounts {
    int cpu_dir_tree_fd    = -1;
    bool cpu_dir_ro        = false;
    int bus_devs_tree_fd   = -1;
    bool bus_devs_ro       = false;
    int cpufreq_fb_tree_fd = -1;
    bool cpufreq_fb_ro     = false;
    uint8_t built_cores    = 0;
    uint8_t built_pols     = 0;
    std::vector<PendingLiveFreqFd> pending_live;

    bool has_any_tree() const noexcept {
        return cpu_dir_tree_fd >= 0 || cpufreq_fb_tree_fd >= 0;
    }
};

// App 侧：根据目标核心数与集群规划整棵 /sys/devices/system/cpu (+ /sys/bus/cpu/devices) 合成方案
TopoMountPlan plan_cpu_topo_overlay(int cores);

// App <-> Companion 侧：拓扑计划 IPC 编解码
bool write_topo_plan_ipc(int fd, const TopoMountPlan &plan) noexcept;
bool read_topo_plan_ipc(int fd, TopoMountPlan *out_plan);

// Tier 1 阶段 A（throwaway ns）：在匿名 tmpfs 构树并克隆为只读分离挂载 FD
bool stage_cpu_topo_detached_in_worker(
    const char *stage_root,
    const TopoMountPlan &plan,
    bool is_force_ctx,
    DetachedTopoMounts *out_detached,
    int32_t *out_last_errno);

// Tier 1 阶段 B（目标 App ns）：通过 move_mount 移入 /sys/devices/system/cpu (+ /sys/bus/cpu/devices)
TopoMountResult attach_detached_cpu_topo_in_worker(
    DetachedTopoMounts &dm,
    LiveFdCollector *live_collector,
    int32_t *out_last_errno) noexcept;

void close_detached_cpu_topo(DetachedTopoMounts &dm) noexcept;

// Tier 2 降级路径（目标 App ns）：在私有 tmpfs 中构建并 MS_BIND 只读绑定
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
