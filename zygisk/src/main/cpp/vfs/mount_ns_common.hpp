// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <sys/types.h>
#include <utility>
#include <vector>
#include "prop/cow_prop.hpp"
#include "vfs/mount_ns.hpp"

namespace mirage {

// Tier 2 私有 tmpfs 暂存根（仅降级时创建，0700 且挂载后 MNT_DETACH 销毁）
constexpr const char *PRIVATE_STAGE_ROOT = "/data/adb/mirage_forge/.run";
// Tier 3 去特征化实体 bind 暂存根（仅极端无 tmpfs 时创建，不含 mirage/adb 特征且严禁 unlink）
constexpr const char *TIER3_STAGE_ROOT   = "/data/local/tmp/.rt_s";
// 历史遗留路径（仅用于清理旧版空目录，新代码绝不再创建）
constexpr const char *LEGACY_STAGE_ROOT  = "/data/local/tmp/.st_ns";

constexpr uint32_t kMaxVfsMountJobs      = 192;
constexpr uint32_t kMaxPropMountJobs     = 64;
constexpr uint32_t kMaxLiveUpdateNodes   = 12;
constexpr uint32_t kMaxTopoPolicies      = 8;
constexpr uint32_t kMaxTopoMismatchCores = 16;

enum : uint8_t {
    STAGE_MODE_NONE        = 0,
    STAGE_MODE_ANON_XATTR  = 1, // Tier 1: fsopen/fsmount/open_tree/move_mount + xattr（零落盘）
    STAGE_MODE_ANON_CTX    = 2, // Tier 1: fsopen/fsmount/open_tree/move_mount + context=（零落盘）
    STAGE_MODE_TMPFS_XATTR = 3, // Tier 2: 私有 .run/<pid> tmpfs + xattr
    STAGE_MODE_TMPFS_CTX   = 4, // Tier 2: 私有 .run/<pid> tmpfs + context=
    STAGE_MODE_DATA_XATTR  = 5, // Tier 3: .rt_s/<pid> 实体只读 bind（不 unlink，无 deleted）
};

inline bool is_tier1_anon_mode(uint8_t mode) noexcept {
    return mode == STAGE_MODE_ANON_XATTR || mode == STAGE_MODE_ANON_CTX;
}

inline bool is_tmpfs_stage_mode(uint8_t mode) noexcept {
    return mode >= STAGE_MODE_ANON_XATTR && mode <= STAGE_MODE_TMPFS_CTX;
}

inline bool is_force_ctx_stage_mode(uint8_t mode) noexcept {
    return mode == STAGE_MODE_ANON_CTX || mode == STAGE_MODE_TMPFS_CTX;
}

enum : uint8_t {
    LIVE_NODE_NONE    = 0,
    LIVE_NODE_MEMINFO = 1,
    LIVE_NODE_CPUFREQ = 2,
};

struct LiveVfsItem {
    int fd = -1;
    uint8_t kind = LIVE_NODE_NONE;
    int32_t param_a = 0;
    int32_t param_b = 0;
};

struct LiveFdCollector {
    int *fds = nullptr;
    uint8_t *kinds = nullptr;
    int32_t *param_a = nullptr;
    int32_t *param_b = nullptr;
    uint8_t *count = nullptr;
    uint8_t capacity = kMaxLiveUpdateNodes;

    bool try_push(int fd, uint8_t kind, int32_t pa, int32_t pb) noexcept {
        if (!fds || !kinds || !param_a || !param_b || !count || fd < 0) return false;
        if (*count >= capacity) return false;
        uint8_t slot = (*count)++;
        fds[slot] = fd;
        kinds[slot] = kind;
        param_a[slot] = pa;
        param_b[slot] = pb;
        return true;
    }
};

// 属性区 MountNS 合并任务（显式区分 patch_only 只修不插与 insertable 可尾插两段）
struct PropMountAppJob {
    PropAreaVmaInfo vma;
    std::string mount_target;
    std::vector<std::pair<std::string, std::string>> patch_only_kvs;
    std::vector<std::pair<std::string, std::string>> insertable_kvs;
};

struct PropMountCompJob {
    std::string tgt_path;
    std::vector<std::pair<std::string, std::string>> patch_only_kvs;
    std::vector<std::pair<std::string, std::string>> insertable_kvs;
};

// Tier 1 分离挂载描述符（在私有 throwaway ns 克隆完成后跨命名空间 move_mount 移入目标 App）
struct DetachedPropMount {
    size_t job_idx       = 0;
    const char *tgt_path = nullptr;
    int tree_fd          = -1;
    bool ro_preapplied   = false;
    uint32_t patched     = 0;
    uint32_t inserted    = 0;
};

// Companion IPC 挂载目标路径白名单（禁止 ..、// 与任意非白名单路径）
bool is_safe_prop_mount_target(const char *path) noexcept;
bool is_safe_vfs_mount_target(const char *path) noexcept;

std::string format_meminfo_fixed_width(int ram_gb, int jitter_permille);
const char *stage_mode_to_str(uint8_t mode) noexcept;

void cleanup_stale_stage_dirs_throttled();
void remove_dir_recursive_shallow(const std::string &path, int depth = 0);

bool apply_cloned_selinux_label(const char *src_path, const char *tgt_path, bool force_ctx_mounted) noexcept;
bool apply_vfs_readable_selinux_label(const char *src_path, bool force_ctx_mounted) noexcept;
bool mkdir_vfs_labeled(const char *path, bool force_ctx_mounted) noexcept;
bool write_vfs_small_file(const char *path, const char *data, size_t len, bool force_ctx_mounted) noexcept;
bool read_sysfs_small_file(const char *path, char *out_buf, size_t out_cap, size_t *out_len) noexcept;
void snapshot_sysfs_subdir_shallow(const char *src_dir, const char *dst_dir, bool force_ctx_mounted, int depth = 0) noexcept;

// Tier 1 新挂载 API（GKI 5.10+ 匿名零落盘 tmpfs + 分离挂载克隆 + 原子只读移挂）
uint8_t try_prepare_tier1_anon_stage(
    char *out_anchor_buf,
    size_t anchor_cap,
    uint8_t *out_fail_stage,
    int32_t *out_errno) noexcept;

bool open_tree_clone_ro(
    const char *src_path,
    int *out_tree_fd,
    bool *out_ro_preapplied,
    int32_t *out_errno = nullptr) noexcept;

bool attach_detached_mount_ro(
    int tree_fd,
    const char *tgt_path,
    bool ro_preapplied,
    int32_t *out_errno = nullptr) noexcept;

// Tier 2 / Tier 3 降级暂存目录准备（仅在 Tier 1 不可用或移挂失败时按需调用）
uint8_t prepare_fallback_stage_dir_in_worker(
    int32_t app_pid,
    bool root_slave,
    char *out_stage_dir,
    size_t out_cap,
    bool *out_need_umount,
    uint8_t *out_fail_stage,
    int32_t *out_errno) noexcept;

// 优先通过 pidfd_open(app_pid) + setns(pidfd, CLONE_NEWNS) 切入目标挂载命名空间并校验隔离性，
// 全程零触碰 /proc/<app_pid>/ns/mnt；低版本内核自动回退至 /proc/<app_pid>/ns/mnt
int open_target_mnt_ns_handle(
    int32_t app_pid,
    bool *out_is_pidfd,
    int32_t *out_errno) noexcept;

bool enter_and_verify_target_mnt_ns(
    int32_t app_pid,
    int32_t ppid,
    int ns_handle,
    bool is_pidfd,
    uint8_t *out_fail_stage,
    int32_t *out_errno) noexcept;

// 交由 Companion 单线程 epoll + pidfd + timerfd 事件环统一托管活体节点与 Tier 3 退出清理；
// 无论成功与否均由本函数接管 items 中所有 FD 的生命周期，返回已托管的活体节点数
uint32_t register_companion_mount_session(
    pid_t app_pid,
    std::vector<LiveVfsItem> items,
    const std::string &tier3_cleanup_dir = "");

// 属性 MountNS 协同接口（由 mount_ns_prop.cpp 实现，供统一 MountNS 入口与 Worker 复用）
std::vector<PropMountAppJob> plan_prop_mount_ns_jobs(uint32_t *out_patch_only_skipped);
bool write_prop_jobs_ipc(int fd, const std::vector<PropMountAppJob> &jobs) noexcept;
bool read_prop_jobs_ipc(int fd, std::vector<PropMountCompJob> *out_jobs);

void stage_prop_mounts_detached_in_worker(
    const char *stage_root,
    bool is_force_ctx,
    const std::vector<PropMountCompJob> &jobs,
    std::vector<DetachedPropMount> *out_detached,
    int32_t *out_last_errno);

uint32_t attach_detached_prop_mounts_in_worker(
    std::vector<DetachedPropMount> &detached,
    uint8_t *out_results,
    uint32_t *out_patched,
    uint32_t *out_inserted,
    int32_t *out_last_errno) noexcept;

void close_detached_prop_mounts(std::vector<DetachedPropMount> &detached) noexcept;

void execute_prop_mounts_in_worker(
    const char *pid_stage_dir,
    uint8_t stage_mode,
    bool is_force_ctx,
    const std::vector<PropMountCompJob> &jobs,
    uint8_t *out_results,
    uint32_t *out_patched,
    uint32_t *out_inserted,
    int32_t *out_last_errno) noexcept;

uint32_t remap_and_verify_mounted_prop_vmas(
    const std::vector<PropMountAppJob> &jobs,
    const std::vector<uint8_t> &results,
    uint32_t *out_verified,
    int *out_last_errno);

} // namespace mirage
