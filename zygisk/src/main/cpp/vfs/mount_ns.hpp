// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#pragma once

#include <cstdint>
#include <string>

namespace mirage {

struct MountNsExecSummary {
    uint32_t vfs_requested          = 0;
    uint32_t vfs_mounted            = 0;
    uint32_t prop_requested         = 0;
    uint32_t prop_vmas_ok           = 0;
    uint32_t prop_patched           = 0;
    uint32_t prop_inserted          = 0;
    uint32_t prop_verified          = 0;
    uint32_t prop_patch_only_skipped = 0;
    uint32_t live_nodes             = 0;
    std::string diag;
};

// 通用 SCM_RIGHTS 跨进程独立 FD 传递工具（用于将自建 socketpair 交给 App 进程）
bool send_fds_over_unix(int sock, uint8_t tag, const int *fds, int fd_count) noexcept;
int recv_fds_over_unix(int sock, uint8_t *out_tag, int *out_fds, int max_fds) noexcept;

// 统一 MountNS 入口（postAppSpecialize 单次 IPC / 单 Worker / 单暂存根，同步挂载属性区 + VFS 节点）
MountNsExecSummary request_unified_mount_ns_in_post_specialize(int ns_fd);
MountNsExecSummary companion_handle_unified_mount_ns_sync(int ns_fd, int32_t app_pid);

} // namespace mirage
