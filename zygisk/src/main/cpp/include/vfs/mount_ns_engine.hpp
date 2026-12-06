// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#pragma once

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sstream>
#include <string>
#include <vector>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <atomic>
#include <dirent.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <sched.h>
#include <pthread.h>
#include <sys/mount.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include "bionic_prop_engine.hpp"
#include "vfs/io_hooks.hpp"

#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0x40000000
#endif

namespace mirage {

constexpr const char *NEUTRAL_STAGE_ROOT = "/data/local/tmp/.st_ns";
constexpr uint32_t kMaxVfsMountJobs      = 192;
constexpr uint32_t kMaxPropMountJobs     = 64;
constexpr uint32_t kMaxLiveUpdateNodes   = 12;
constexpr uint32_t kMaxTopoPolicies      = 8;
constexpr uint32_t kMaxTopoMismatchCores = 16;

enum : uint8_t {
    LIVE_NODE_NONE    = 0,
    LIVE_NODE_MEMINFO = 1,
    LIVE_NODE_CPUFREQ = 2,
};

struct MountNsExecSummary {
    uint32_t vfs_requested  = 0;
    uint32_t vfs_mounted    = 0;
    uint32_t prop_vmas_ok   = 0;
    uint32_t prop_patched   = 0;
    uint32_t prop_inserted  = 0;
    uint32_t prop_verified  = 0;
    uint32_t live_nodes     = 0;
    std::string diag;
};

struct MountNsPropChildReport {
    uint8_t mode;       // 0=fail, 1=tmpfs-xattr, 2=tmpfs-ctx, 3=data-xattr
    uint8_t fail_stage; // 0=ok, 1=open_ns, 2=setns, 3=priv, 4=stage_label
    int32_t last_errno;
    uint32_t prop_patched;
    uint32_t prop_inserted;
    uint8_t prop_results[kMaxPropMountJobs];
};

struct MountNsVfsChildReport {
    uint8_t mode;       // 0=fail, 1=tmpfs-xattr, 2=tmpfs-ctx, 3=data-xattr
    uint8_t fail_stage; // 0=ok, 1=open_ns, 2=setns, 3=priv, 4=stage_label
    int32_t last_errno;
    uint8_t live_count;
    uint8_t topo_policy_mounted;
    uint8_t topo_core_mounted;
    uint8_t live_kinds[kMaxLiveUpdateNodes];
    int32_t live_param_a[kMaxLiveUpdateNodes];
    int32_t live_param_b[kMaxLiveUpdateNodes];
    uint8_t vfs_results[kMaxVfsMountJobs];
};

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
    int32_t policy_id  = 0;
    int32_t first_core = 0;
    int32_t last_core  = 0;
    int32_t capacity   = 0;
    std::string midr_el1;
};

// ============================================================================
// 通用 SCM_RIGHTS 跨进程独立 FD 传递工具（用于将自建 socketpair 交给 App 进程）
// ============================================================================
inline bool send_fds_over_unix(int sock, uint8_t tag, const int *fds, int fd_count) noexcept {
    if (sock < 0 || fd_count < 0 || fd_count > 4) return false;

    struct msghdr msg{};
    struct iovec iov{};
    iov.iov_base = &tag;
    iov.iov_len  = sizeof(tag);
    msg.msg_iov    = &iov;
    msg.msg_iovlen = 1;

    union {
        char buf[CMSG_SPACE(sizeof(int) * 4)];
        struct cmsghdr align;
    } cmsg_u{};

    if (fd_count > 0 && fds != nullptr) {
        msg.msg_control = cmsg_u.buf;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * static_cast<size_t>(fd_count));
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type  = SCM_RIGHTS;
        cmsg->cmsg_len   = CMSG_LEN(sizeof(int) * static_cast<size_t>(fd_count));
        std::memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * static_cast<size_t>(fd_count));
    }

    ssize_t n;
    do {
        n = sendmsg(sock, &msg, MSG_NOSIGNAL);
    } while (n == -1 && errno == EINTR);
    return n == static_cast<ssize_t>(sizeof(tag));
}

inline int recv_fds_over_unix(int sock, uint8_t *out_tag, int *out_fds, int max_fds) noexcept {
    if (sock < 0 || !out_tag) return -1;
    for (int i = 0; i < max_fds; ++i) out_fds[i] = -1;

    uint8_t tag = 0;
    struct msghdr msg{};
    struct iovec iov{};
    iov.iov_base = &tag;
    iov.iov_len  = sizeof(tag);
    msg.msg_iov    = &iov;
    msg.msg_iovlen = 1;

    union {
        char buf[CMSG_SPACE(sizeof(int) * 4)];
        struct cmsghdr align;
    } cmsg_u{};
    msg.msg_control = cmsg_u.buf;
    msg.msg_controllen = sizeof(cmsg_u.buf);

    ssize_t n;
    do {
        n = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
    } while (n == -1 && errno == EINTR);
    if (n != static_cast<ssize_t>(sizeof(tag))) return -1;

    *out_tag = tag;
    int got = 0;
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            size_t data_len = cmsg->cmsg_len - CMSG_LEN(0);
            int total = static_cast<int>(data_len / sizeof(int));
            int tmp[8];
            if (total > 8) total = 8;
            std::memcpy(tmp, CMSG_DATA(cmsg), static_cast<size_t>(total) * sizeof(int));
            for (int i = 0; i < total; ++i) {
                if (got < max_fds) {
                    out_fds[got++] = tmp[i];
                } else if (tmp[i] >= 0) {
                    close(tmp[i]);
                }
            }
        }
    }
    return got;
}

// ============================================================================
// 固定等宽字节长度的 /proc/meminfo 格式化器（严禁截断、0 读端撕裂）
// ============================================================================
inline std::string format_meminfo_fixed_width(int ram_gb, int jitter_permille) {
    uint64_t total_kb = calc_realistic_memtotal_kb(ram_gb);
    int64_t delta_avail = (static_cast<int64_t>(total_kb) * jitter_permille) / 1000LL;
    uint64_t avail_kb   = static_cast<uint64_t>(static_cast<int64_t>((total_kb * 57ULL) / 100ULL) + delta_avail);
    uint64_t free_kb    = static_cast<uint64_t>(static_cast<int64_t>((total_kb * 23ULL) / 100ULL) + (delta_avail / 2));
    uint64_t cached_kb  = (total_kb * 28ULL) / 100ULL;
    uint64_t active_kb  = static_cast<uint64_t>(static_cast<int64_t>((total_kb * 36ULL) / 100ULL) - (delta_avail / 2));
    uint64_t inactive_kb = (total_kb * 22ULL) / 100ULL;
    uint64_t sreclaim_kb = (total_kb * 4ULL) / 100ULL;
    uint64_t sunreclaim_kb = (total_kb * 3ULL) / 100ULL;
    uint64_t mapped_kb  = (total_kb * 8ULL) / 100ULL;
    uint64_t shmem_kb   = (total_kb * 2ULL) / 100ULL;

    char buf[1024];
    int n = std::snprintf(
        buf, sizeof(buf),
        "MemTotal:     %10llu kB\n"
        "MemFree:      %10llu kB\n"
        "MemAvailable: %10llu kB\n"
        "Buffers:          184320 kB\n"
        "Cached:       %10llu kB\n"
        "SwapCached:            0 kB\n"
        "Active:       %10llu kB\n"
        "Inactive:     %10llu kB\n"
        "Shmem:        %10llu kB\n"
        "KReclaimable: %10llu kB\n"
        "Slab:         %10llu kB\n"
        "SReclaimable: %10llu kB\n"
        "SUnreclaim:   %10llu kB\n"
        "Mapped:       %10llu kB\n"
        "SwapTotal:       8388608 kB\n"
        "SwapFree:        8126464 kB\n",
        static_cast<unsigned long long>(total_kb),
        static_cast<unsigned long long>(free_kb),
        static_cast<unsigned long long>(avail_kb),
        static_cast<unsigned long long>(cached_kb),
        static_cast<unsigned long long>(active_kb),
        static_cast<unsigned long long>(inactive_kb),
        static_cast<unsigned long long>(shmem_kb),
        static_cast<unsigned long long>(sreclaim_kb),
        static_cast<unsigned long long>(sreclaim_kb + sunreclaim_kb),
        static_cast<unsigned long long>(sreclaim_kb),
        static_cast<unsigned long long>(sunreclaim_kb),
        static_cast<unsigned long long>(mapped_kb)
    );
    return (n > 0) ? std::string(buf, static_cast<size_t>(n)) : "";
}

// 哨兵节点物理自检（以 untrusted_app 身份仅检 /proc 与 /sys 各 1 个哨兵，耗时 < 0.1ms）
inline bool verify_vfs_sentinel_as_app(const std::string &path, size_t expected_len, int *out_err, long long *out_sz) noexcept {
    if (out_err) *out_err = 0;
    if (out_sz) *out_sz = -1;
    if (path.empty() || expected_len == 0) return false;

    int fd = orig_open ? orig_open(path.c_str(), O_RDONLY | O_CLOEXEC, 0)
                       : open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (out_err) *out_err = errno;
        return false;
    }

    struct stat st{};
    bool ok = false;
    if (fstat(fd, &st) == 0) {
        if (out_sz) *out_sz = static_cast<long long>(st.st_size);
        bool size_distinguished = (st.st_size > 0);
        if (path.rfind("/sys/", 0) == 0 && expected_len != 4096 && st.st_size == 4096) {
            size_distinguished = false;
        }
        long long diff = static_cast<long long>(st.st_size) - static_cast<long long>(expected_len);
        if (diff < 0) diff = -diff;

        if (size_distinguished && diff <= 32) {
            char probe_ch = 0;
            ssize_t nr = read(fd, &probe_ch, 1);
            if (nr == 1) {
                ok = true;
            } else if (out_err) {
                *out_err = (nr < 0) ? errno : EIO;
            }
        }
    } else if (out_err) {
        *out_err = errno;
    }

    if (orig_close) orig_close(fd); else close(fd);
    return ok;
}

// ============================================================================
// Phase 1 (App 侧，preAppSpecialize)：挂载系统属性区并立即 MAP_SHARED 钉入地址空间
// ============================================================================
inline MountNsExecSummary request_prop_mount_ns_in_pre_specialize(int fd) {
    MountNsExecSummary summary{};
    auto send_skip = [&](const std::string &reason) -> MountNsExecSummary {
        uint8_t zero = 0;
        write_full(fd, &zero, sizeof(zero));
        summary.diag = reason;
        return summary;
    };

    bool want_prop_ns = (g_cfg.build.enabled && g_cfg.build.prop_mode == PropSpoofMode::MOUNT_NS);
    if (fd < 0 || !want_prop_ns || !orig_system_property_find || g_cfg.build.prop_map.empty()) {
        return send_skip("prop_ns_disabled");
    }

    pid_t ppid = getppid();
    if (ppid <= 1) {
        return send_skip("skip=ppid_is_init");
    }

    struct PropMountJob {
        PropAreaVmaInfo vma;
        std::string mount_target;
        std::vector<std::pair<std::string, std::string>> kvs;
    };
    std::vector<PropMountJob> prop_jobs;

    struct ExistingEntry {
        uintptr_t pi_addr;
        std::string key;
        std::string val;
    };
    std::vector<ExistingEntry> existing;
    std::vector<std::pair<std::string, std::string>> missing;
    existing.reserve(g_cfg.build.prop_map.size());

    for (const auto &kv : g_cfg.build.prop_map) {
        if (kv.first.empty()) continue;
        const prop_info *pi = orig_system_property_find(kv.first.c_str());
        if (pi) {
            existing.push_back({reinterpret_cast<uintptr_t>(pi), kv.first, kv.second});
        } else {
            missing.emplace_back(kv.first, kv.second);
        }
    }

    std::vector<PropAreaVmaInfo> vmas = scan_self_prop_area_vmas(orig_fopen, orig_fclose);
    std::unordered_map<std::string, size_t> ctx_to_idx;
    for (size_t i = 0; i < vmas.size(); ++i) {
        ctx_to_idx[vmas[i].ctx_name] = i;
    }
    std::vector<std::vector<std::pair<std::string, std::string>>> grouped(vmas.size());

    for (const auto &ex : existing) {
        for (size_t i = 0; i < vmas.size(); ++i) {
            if (ex.pi_addr >= vmas[i].start + sizeof(PropAreaHeaderRaw) && ex.pi_addr < vmas[i].end) {
                grouped[i].emplace_back(ex.key, ex.val);
                break;
            }
        }
    }

    if (!missing.empty() && !vmas.empty()) {
        PropertyInfoContextResolver resolver;
        bool has_res = resolver.load_and_verify();
        size_t def_idx = vmas.size();
        for (const char *dc : {"u:object_r:default_prop:s0", "u:object_r:exported_default_prop:s0"}) {
            auto it = ctx_to_idx.find(dc);
            if (it != ctx_to_idx.end()) {
                def_idx = it->second;
                break;
            }
        }
        for (const auto &mk : missing) {
            size_t ti = vmas.size();
            if (has_res) {
                std::string ctx = resolver.resolve_context(mk.first);
                if (!ctx.empty()) {
                    auto it = ctx_to_idx.find(ctx);
                    if (it != ctx_to_idx.end()) ti = it->second;
                } else if (def_idx < vmas.size()) {
                    ti = def_idx;
                }
            } else if (def_idx < vmas.size()) {
                ti = def_idx;
            }
            if (ti < vmas.size()) {
                grouped[ti].emplace_back(mk.first, mk.second);
            }
        }
    }

    for (size_t i = 0; i < vmas.size() && prop_jobs.size() < kMaxPropMountJobs; ++i) {
        if (grouped[i].empty()) continue;
        std::string tgt = vmas[i].vma_path;
        if (access(tgt.c_str(), F_OK) != 0 && tgt.rfind("/__properties__/", 0) == 0) {
            std::string dev_p = "/dev" + tgt;
            if (access(dev_p.c_str(), F_OK) == 0) tgt = dev_p;
        }
        if (access(tgt.c_str(), F_OK) != 0) continue;
        prop_jobs.push_back({vmas[i], std::move(tgt), std::move(grouped[i])});
    }

    if (prop_jobs.empty()) {
        return send_skip("prop_ns_no_vmas");
    }

    if (unshare(CLONE_NEWNS) != 0) {
        return send_skip("prop_unshare_failed(errno=" + std::to_string(errno) + ")");
    }

    uint8_t want_flag = 1;
    int32_t ppid_i32 = static_cast<int32_t>(ppid);
    uint32_t prop_count = static_cast<uint32_t>(prop_jobs.size());

    if (!write_full(fd, &want_flag, sizeof(want_flag)) ||
        !write_full(fd, &ppid_i32, sizeof(ppid_i32)) ||
        !write_full(fd, &prop_count, sizeof(prop_count))) {
        summary.diag = "prop_ipc_write_hdr_failed";
        return summary;
    }

    for (const auto &pjob : prop_jobs) {
        uint32_t kvc = static_cast<uint32_t>(pjob.kvs.size());
        if (!write_str(fd, pjob.mount_target) || !write_full(fd, &kvc, sizeof(kvc))) {
            summary.diag = "prop_ipc_write_job_failed";
            return summary;
        }
        for (const auto &kv : pjob.kvs) {
            if (!write_str(fd, kv.first) || !write_str(fd, kv.second)) {
                summary.diag = "prop_ipc_write_kv_failed";
                return summary;
            }
        }
    }

    std::vector<uint8_t> prop_results(prop_count, 0);
    if (!read_full(fd, prop_results.data(), prop_results.size()) ||
        !read_full(fd, &summary.prop_patched, sizeof(summary.prop_patched)) ||
        !read_full(fd, &summary.prop_inserted, sizeof(summary.prop_inserted))) {
        summary.diag = "prop_ipc_read_res_failed";
        return summary;
    }
    summary.diag = read_str(fd);

    for (size_t i = 0; i < prop_jobs.size(); ++i) {
        if (prop_results[i] != 1) continue;
        const auto &pj = prop_jobs[i];
        size_t vma_len = static_cast<size_t>(pj.vma.end - pj.vma.start);
        int pfd = open(pj.mount_target.c_str(), O_RDONLY | O_CLOEXEC);
        if (pfd < 0) continue;

        struct stat st{};
        bool ok_map = false;
        if (fstat(pfd, &st) == 0 && st.st_size >= static_cast<off_t>(vma_len)) {
            void *m = mmap(
                reinterpret_cast<void *>(pj.vma.start),
                vma_len,
                PROT_READ,
                MAP_SHARED | MAP_FIXED,
                pfd,
                static_cast<off_t>(pj.vma.offset)
            );
            if (m != MAP_FAILED && reinterpret_cast<uintptr_t>(m) == pj.vma.start) {
                ok_map = true;
            }
        }
        close(pfd);
        if (ok_map) {
            g_ns_mounted_prop_paths.insert(pj.mount_target);
            ++summary.prop_vmas_ok;
        }
    }

    if (summary.prop_vmas_ok > 0) {
        g_prop_ns_mounted.store(true, std::memory_order_release);
        summary.prop_verified = verify_native_prop_spoof(
            orig_system_property_find,
            orig_system_property_read_callback,
            orig_system_property_get
        );
    }
    return summary;
}

// ============================================================================
// Phase 2 (App 侧，postAppSpecialize)：发起 VFS 挂载 + 异构拓扑目录解耦 + 2 哨兵自检
// ============================================================================
inline MountNsExecSummary request_vfs_mount_ns_in_post_specialize(int vfs_fd) {
    MountNsExecSummary summary{};
    auto send_skip = [&](const std::string &reason) -> MountNsExecSummary {
        uint8_t zero = 0;
        if (vfs_fd >= 0) write_full(vfs_fd, &zero, sizeof(zero));
        summary.diag = reason;
        return summary;
    };

    if (vfs_fd < 0 || !g_cfg.vfs.any_enabled() || !g_cfg.vfs.enable_mount_ns) {
        return send_skip("vfs_ns_disabled");
    }

    pid_t ppid = getppid();
    if (ppid <= 1) {
        return send_skip("vfs_skip=ppid_is_init");
    }

    struct VfsMountJob {
        std::string path;
        std::string content;
        uint8_t live_kind = LIVE_NODE_NONE;
        int32_t param_a   = 0;
        int32_t param_b   = 0;
        std::vector<std::string> aliases;
    };
    std::vector<VfsMountJob> vfs_jobs;
    std::unordered_map<std::string, size_t> canonical_to_idx;
    vfs_jobs.reserve(64);

    auto add_vfs_node = [&](const std::string &path, uint8_t live_kind = LIVE_NODE_NONE, int32_t pa = 0, int32_t pb = 0) {
        std::string content;
        if (live_kind == LIVE_NODE_MEMINFO && g_cfg.vfs.ram_gb > 0) {
            content = format_meminfo_fixed_width(g_cfg.vfs.ram_gb, 0);
        } else {
            int dyn = -1;
            if (!synthesize_vfs_node_on_demand(path, &content, &dyn) || content.empty()) {
                return;
            }
        }
        if (access(path.c_str(), F_OK) != 0 && errno == ENOENT) {
            return;
        }

        char resolved[PATH_MAX];
        std::string canonical = (realpath(path.c_str(), resolved) != nullptr) ? std::string(resolved) : path;

        auto it = canonical_to_idx.find(canonical);
        if (it != canonical_to_idx.end()) {
            VfsMountJob &existing = vfs_jobs[it->second];
            bool compatible = (live_kind == LIVE_NODE_CPUFREQ && existing.live_kind == LIVE_NODE_CPUFREQ &&
                               existing.param_a == pa && existing.param_b == pb) ||
                              (live_kind == LIVE_NODE_NONE && existing.content == content);
            if (compatible && path != canonical) {
                existing.aliases.push_back(path);
            }
            return;
        }

        if (vfs_jobs.size() >= kMaxVfsMountJobs) return;

        VfsMountJob job{};
        job.path = canonical;
        job.content = std::move(content);
        job.live_kind = live_kind;
        job.param_a = pa;
        job.param_b = pb;
        job.aliases.push_back(canonical);
        if (path != canonical) {
            job.aliases.push_back(path);
        }

        canonical_to_idx[canonical] = vfs_jobs.size();
        vfs_jobs.push_back(std::move(job));
    };

    if (g_cfg.vfs.enable_cpu) {
        add_vfs_node("/proc/cpuinfo");
    }
    if (g_cfg.vfs.enable_mem) {
        add_vfs_node("/proc/meminfo", LIVE_NODE_MEMINFO, g_cfg.vfs.ram_gb, 0);
        add_vfs_node("/proc/ddr_info");
        add_vfs_node("/sys/devices/system/chip-info/ddr_info");
        add_vfs_node("/sys/devices/system/chip-info/ddr_type");
        add_vfs_node("/sys/devices/system/chip-info/ddr_size");
        add_vfs_node("/sys/firmware/devicetree/base/memory/ddr_device_type");
    }

    // 异构 CPU 拓扑目录级解耦计划（解决宿主机 4+2+2 的 cpu6/cpu7 共享 policy6 串频问题）
    std::vector<TopoPolicyJob> topo_policies;
    std::vector<TopoCoreJob> topo_cores;
    std::unordered_set<int> decoupled_core_set;
    uint32_t topo_total_cores = 0;

    if (g_cfg.vfs.enable_vfs_nodes) {
        static const char *const kSysNodes[] = {
            "/proc/version",
            "/proc/sys/kernel/osrelease",
            "/sys/class/kgsl/kgsl-3d0/gpu_model",
            "/sys/devices/soc0/soc_id",
            "/sys/devices/soc0/family",
            "/sys/devices/soc0/machine",
            "/sys/devices/system/cpu/present",
            "/sys/devices/system/cpu/possible",
            "/sys/devices/system/cpu/online",
            "/sys/devices/system/cpu/offline",
            "/sys/devices/system/cpu/kernel_max",
        };
        for (const char *p : kSysNodes) add_vfs_node(p);

        int cores = (g_cfg.vfs.cpu_cores > 0 && g_cfg.vfs.cpu_cores <= 32) ? g_cfg.vfs.cpu_cores : 0;
        if (cores == 0) {
            for (const auto &cl : g_cfg.vfs.clusters) {
                if (cl.last_core + 1 > cores && cl.last_core + 1 <= 32) {
                    cores = cl.last_core + 1;
                }
            }
        }
        topo_total_cores = static_cast<uint32_t>(cores);

        bool can_topo_overlay = (cores > 0) &&
                                !g_cfg.vfs.clusters.empty() &&
                                (access("/sys/devices/system/cpu/cpufreq", F_OK) == 0);

        if (can_topo_overlay) {
            for (const auto &cl : g_cfg.vfs.clusters) {
                if (topo_policies.size() >= kMaxTopoPolicies) break;
                if (cl.first_core < 0 || cl.last_core < cl.first_core || cl.max_freq_khz <= 0) continue;

                TopoPolicyJob pj{};
                pj.policy_id    = cl.first_core;
                pj.first_core   = cl.first_core;
                pj.last_core    = cl.last_core;
                pj.min_freq_khz = cl.min_freq_khz > 0 ? cl.min_freq_khz : (cl.max_freq_khz / 4);
                pj.max_freq_khz = cl.max_freq_khz;

                std::ostringstream opp_ss;
                std::ostringstream tis_ss;
                if (!cl.opp_freqs_khz.empty()) {
                    for (size_t k = 0; k < cl.opp_freqs_khz.size(); ++k) {
                        if (k > 0) opp_ss << " ";
                        opp_ss << cl.opp_freqs_khz[k];
                        tis_ss << cl.opp_freqs_khz[k] << " " << ((k + 1) * 14200) << "\n";
                    }
                } else {
                    opp_ss << pj.min_freq_khz << " " << pj.max_freq_khz;
                    tis_ss << pj.min_freq_khz << " 14200\n" << pj.max_freq_khz << " 28400\n";
                }
                opp_ss << "\n";
                pj.opp_freqs     = opp_ss.str();
                pj.time_in_state = tis_ss.str();
                topo_policies.push_back(std::move(pj));
            }

            if (!topo_policies.empty()) {
                for (int i = 0; i < cores && topo_cores.size() < kMaxTopoMismatchCores; ++i) {
                    const CpuClusterSpec *cl = find_cluster_for_core(i);
                    if (!cl) continue;

                    std::string cpu_dir = "/sys/devices/system/cpu/cpu" + std::to_string(i);
                    if (access(cpu_dir.c_str(), F_OK) != 0) continue;

                    std::string link_path = cpu_dir + "/cpufreq";
                    char link_target[128] = {0};
                    ssize_t rlen = orig_readlink
                                       ? orig_readlink(link_path.c_str(), link_target, sizeof(link_target) - 1)
                                       : readlink(link_path.c_str(), link_target, sizeof(link_target) - 1);
                    if (rlen <= 0) continue;
                    link_target[rlen] = '\0';

                    std::string expected_rel = "../cpufreq/policy" + std::to_string(cl->first_core);
                    if (expected_rel != link_target) {
                        TopoCoreJob cj{};
                        cj.core_id    = i;
                        cj.policy_id  = cl->first_core;
                        cj.first_core = cl->first_core;
                        cj.last_core  = cl->last_core;
                        cj.capacity   = cl->capacity;
                        cj.midr_el1   = g_cfg.vfs.cpu_midr_el1;
                        topo_cores.push_back(std::move(cj));
                        decoupled_core_set.insert(i);
                    }
                }
            }
        }

        // 未被目录整体覆盖的核心继续挂载独立叶节点；已走拓扑目录覆盖时不再重复提交单文件 cpufreq 任务
        for (int i = 0; i < cores; ++i) {
            if (decoupled_core_set.find(i) != decoupled_core_set.end()) {
                continue;
            }
            std::string pfx = "/sys/devices/system/cpu/cpu" + std::to_string(i) + "/";
            add_vfs_node(pfx + "online");
            add_vfs_node(pfx + "cpu_capacity");
            add_vfs_node(pfx + "regs/identification/midr_el1");
            add_vfs_node(pfx + "topology/core_cpus_list");
            add_vfs_node(pfx + "topology/cluster_id");

            if (topo_policies.empty()) {
                const CpuClusterSpec *cl = find_cluster_for_core(i);
                if (cl && cl->max_freq_khz > 0) {
                    int min_f = cl->min_freq_khz > 0 ? cl->min_freq_khz : (cl->max_freq_khz / 4);
                    add_vfs_node(pfx + "cpufreq/scaling_cur_freq", LIVE_NODE_CPUFREQ, min_f, cl->max_freq_khz);
                    add_vfs_node(pfx + "cpufreq/cpuinfo_cur_freq");
                    add_vfs_node(pfx + "cpufreq/cpuinfo_max_freq");
                    add_vfs_node(pfx + "cpufreq/cpuinfo_min_freq");
                    add_vfs_node(pfx + "cpufreq/scaling_max_freq");
                    add_vfs_node(pfx + "cpufreq/scaling_min_freq");
                }
            }
        }
    }

    uint32_t topo_req_units = (!topo_policies.empty() ? 1u : 0u) + static_cast<uint32_t>(topo_cores.size());
    summary.vfs_requested = static_cast<uint32_t>(vfs_jobs.size()) + topo_req_units;
    if (summary.vfs_requested == 0) {
        return send_skip("vfs_no_nodes");
    }

    uint8_t want_flag = 1;
    int32_t ppid_i32 = static_cast<int32_t>(ppid);
    uint32_t vfs_count = static_cast<uint32_t>(vfs_jobs.size());
    uint32_t topo_pol_cnt = static_cast<uint32_t>(topo_policies.size());
    uint32_t topo_core_cnt = static_cast<uint32_t>(topo_cores.size());

    if (!write_full(vfs_fd, &want_flag, sizeof(want_flag)) ||
        !write_full(vfs_fd, &ppid_i32, sizeof(ppid_i32)) ||
        !write_full(vfs_fd, &vfs_count, sizeof(vfs_count))) {
        summary.diag = "vfs_ipc_write_hdr_failed(errno=" + std::to_string(errno) + ")";
        return summary;
    }

    for (const auto &job : vfs_jobs) {
        if (!write_str(vfs_fd, job.path) ||
            !write_str(vfs_fd, job.content) ||
            !write_full(vfs_fd, &job.live_kind, sizeof(job.live_kind)) ||
            !write_full(vfs_fd, &job.param_a, sizeof(job.param_a)) ||
            !write_full(vfs_fd, &job.param_b, sizeof(job.param_b))) {
            summary.diag = "vfs_ipc_write_body_failed(errno=" + std::to_string(errno) + ")";
            return summary;
        }
    }

    if (!write_full(vfs_fd, &topo_pol_cnt, sizeof(topo_pol_cnt))) {
        summary.diag = "vfs_ipc_write_topo_hdr_failed";
        return summary;
    }
    for (const auto &tp : topo_policies) {
        if (!write_full(vfs_fd, &tp.policy_id, sizeof(tp.policy_id)) ||
            !write_full(vfs_fd, &tp.first_core, sizeof(tp.first_core)) ||
            !write_full(vfs_fd, &tp.last_core, sizeof(tp.last_core)) ||
            !write_full(vfs_fd, &tp.min_freq_khz, sizeof(tp.min_freq_khz)) ||
            !write_full(vfs_fd, &tp.max_freq_khz, sizeof(tp.max_freq_khz)) ||
            !write_str(vfs_fd, tp.opp_freqs) ||
            !write_str(vfs_fd, tp.time_in_state)) {
            summary.diag = "vfs_ipc_write_topo_pol_failed";
            return summary;
        }
    }
    if (!write_full(vfs_fd, &topo_core_cnt, sizeof(topo_core_cnt)) ||
        !write_full(vfs_fd, &topo_total_cores, sizeof(topo_total_cores))) {
        summary.diag = "vfs_ipc_write_topo_core_hdr_failed";
        return summary;
    }
    for (const auto &tc : topo_cores) {
        if (!write_full(vfs_fd, &tc.core_id, sizeof(tc.core_id)) ||
            !write_full(vfs_fd, &tc.policy_id, sizeof(tc.policy_id)) ||
            !write_full(vfs_fd, &tc.first_core, sizeof(tc.first_core)) ||
            !write_full(vfs_fd, &tc.last_core, sizeof(tc.last_core)) ||
            !write_full(vfs_fd, &tc.capacity, sizeof(tc.capacity)) ||
            !write_str(vfs_fd, tc.midr_el1)) {
            summary.diag = "vfs_ipc_write_topo_core_failed";
            return summary;
        }
    }

    std::vector<uint8_t> vfs_results(vfs_count, 0);
    uint8_t topo_pol_mounted = 0;
    uint8_t topo_core_mounted = 0;

    if ((vfs_count > 0 && !read_full(vfs_fd, vfs_results.data(), vfs_results.size())) ||
        !read_full(vfs_fd, &topo_pol_mounted, sizeof(topo_pol_mounted)) ||
        !read_full(vfs_fd, &topo_core_mounted, sizeof(topo_core_mounted)) ||
        !read_full(vfs_fd, &summary.live_nodes, sizeof(summary.live_nodes))) {
        summary.diag = "vfs_ipc_read_res_failed(errno=" + std::to_string(errno) + ")";
        return summary;
    }
    std::string comp_diag = read_str(vfs_fd);

    // 极速 2 哨兵物理自检：分别抽检 1 个 /proc 哨兵与 1 个 /sys 哨兵（总耗时 < 0.1ms）
    size_t proc_sentinel = vfs_jobs.size();
    size_t sys_sentinel  = vfs_jobs.size();
    for (size_t i = 0; i < vfs_jobs.size(); ++i) {
        if (vfs_results[i] != 1) continue;
        const std::string &p = vfs_jobs[i].path;
        if (p.rfind("/proc/", 0) == 0) {
            if (p == "/proc/cpuinfo" || proc_sentinel == vfs_jobs.size()) proc_sentinel = i;
        } else if (p.rfind("/sys/", 0) == 0) {
            if (p == "/sys/devices/system/cpu/present" || sys_sentinel == vfs_jobs.size()) sys_sentinel = i;
        }
    }

    bool proc_ok = true;
    bool sys_ok  = true;
    std::string sentinel_note;

    if (proc_sentinel < vfs_jobs.size()) {
        int err = 0;
        long long sz = -1;
        proc_ok = verify_vfs_sentinel_as_app(vfs_jobs[proc_sentinel].path, vfs_jobs[proc_sentinel].content.size(), &err, &sz);
        if (!proc_ok) {
            sentinel_note += " proc_fail(err=" + std::to_string(err) + ",sz=" + std::to_string(sz) + ")";
        }
    }
    if (sys_sentinel < vfs_jobs.size()) {
        int err = 0;
        long long sz = -1;
        sys_ok = verify_vfs_sentinel_as_app(vfs_jobs[sys_sentinel].path, vfs_jobs[sys_sentinel].content.size(), &err, &sz);
        if (!sys_ok) {
            sentinel_note += " sys_fail(err=" + std::to_string(err) + ",sz=" + std::to_string(sz) + ")";
        }
    }

    uint32_t verified_ok = 0;
    uint32_t alias_total = 0;
    for (size_t i = 0; i < vfs_jobs.size(); ++i) {
        if (vfs_results[i] != 1) continue;
        bool is_proc = (vfs_jobs[i].path.rfind("/proc/", 0) == 0);
        if ((is_proc && !proc_ok) || (!is_proc && !sys_ok)) continue;

        for (const auto &alias : vfs_jobs[i].aliases) {
            g_ns_mounted_paths.insert(alias);
            ++alias_total;
        }
        ++verified_ok;
    }

    if (sys_ok && topo_pol_mounted > 0) {
        static const char *const kFreqLeaves[] = {
            "scaling_cur_freq",
            "cpuinfo_cur_freq",
            "cpuinfo_max_freq",
            "cpuinfo_min_freq",
            "scaling_max_freq",
            "scaling_min_freq",
            "related_cpus",
            "affected_cpus",
            "scaling_available_frequencies",
            "scaling_governor",
            "scaling_available_governors",
            "scaling_driver",
            "stats/time_in_state",
        };
        for (const auto &tp : topo_policies) {
            std::string pol_pfx = "/sys/devices/system/cpu/cpufreq/policy" + std::to_string(tp.policy_id) + "/";
            for (const char *leaf : kFreqLeaves) {
                g_ns_mounted_paths.insert(pol_pfx + leaf);
                ++alias_total;
            }
            for (int c = tp.first_core; c <= tp.last_core; ++c) {
                std::string cpu_pfx = "/sys/devices/system/cpu/cpu" + std::to_string(c) + "/cpufreq/";
                for (const char *leaf : kFreqLeaves) {
                    g_ns_mounted_paths.insert(cpu_pfx + leaf);
                    ++alias_total;
                }
            }
        }
        verified_ok += 1u + static_cast<uint32_t>(topo_core_mounted);

        for (const auto &tc : topo_cores) {
            std::string pfx = "/sys/devices/system/cpu/cpu" + std::to_string(tc.core_id) + "/";
            g_ns_mounted_paths.insert(pfx + "online");
            g_ns_mounted_paths.insert(pfx + "cpu_capacity");
            g_ns_mounted_paths.insert(pfx + "regs/identification/midr_el1");
            g_ns_mounted_paths.insert(pfx + "topology/core_id");
            g_ns_mounted_paths.insert(pfx + "topology/cluster_id");
            g_ns_mounted_paths.insert(pfx + "topology/physical_package_id");
            g_ns_mounted_paths.insert(pfx + "topology/core_cpus_list");
        }
    }

    summary.vfs_mounted = verified_ok;
    if (verified_ok > 0) {
        g_vfs_ns_mounted.store(true, std::memory_order_release);
    }

    summary.diag = comp_diag + " verified=" + std::to_string(verified_ok) +
                   "/" + std::to_string(summary.vfs_requested) + " aliases=" + std::to_string(alias_total) +
                   sentinel_note;
    return summary;
}

// ============================================================================
// Companion 侧：活体动态 pwrite 后台线程（仅纯 RAM tmpfs FD，零闪存损耗）
// ============================================================================
struct LiveVfsItem {
    int fd = -1;
    uint8_t kind = LIVE_NODE_NONE;
    int32_t param_a = 0;
    int32_t param_b = 0;
};

struct LiveVfsThreadArgs {
    pid_t app_pid = 0;
    std::vector<LiveVfsItem> items;
};

inline std::atomic<int> g_active_live_threads{0};

inline void *companion_live_vfs_thread(void *arg) {
    auto *ctx = static_cast<LiveVfsThreadArgs *>(arg);
    if (!ctx) return nullptr;

    uint32_t tick = 1;
    while (ctx->app_pid > 0 && kill(ctx->app_pid, 0) == 0) {
        for (int s = 0; s < 5; ++s) {
            usleep(500000);
            if (kill(ctx->app_pid, 0) != 0) goto done;
        }

        ++tick;
        for (size_t i = 0; i < ctx->items.size(); ++i) {
            const auto &it = ctx->items[i];
            if (it.fd < 0) continue;

            if (it.kind == LIVE_NODE_MEMINFO && it.param_a > 0) {
                int jitter = static_cast<int>(((tick * 7u + static_cast<uint32_t>(i) * 5u) % 37u)) - 18;
                std::string next = format_meminfo_fixed_width(it.param_a, jitter);
                if (!next.empty()) {
                    ssize_t r = pwrite(it.fd, next.data(), next.size(), 0);
                    (void)r;
                }
            } else if (it.kind == LIVE_NODE_CPUFREQ && it.param_b > it.param_a && it.param_a > 0) {
                uint32_t step = (tick * 3u + static_cast<uint32_t>(i) * 2u) % 7u;
                long freq = static_cast<long>(it.param_a) +
                            (static_cast<long>(it.param_b - it.param_a) * static_cast<long>(step)) / 6L;
                freq = (freq / 19200L) * 19200L;
                if (freq < it.param_a) freq = it.param_a;
                if (freq > it.param_b) freq = it.param_b;

                char fbuf[32];
                int fn = std::snprintf(fbuf, sizeof(fbuf), "%ld\n", freq);
                if (fn > 0) {
                    ssize_t r = pwrite(it.fd, fbuf, static_cast<size_t>(fn), 0);
                    (void)r;
                    int tr = ftruncate(it.fd, static_cast<off_t>(fn));
                    (void)tr;
                }
            }
        }
    }

done:
    for (const auto &it : ctx->items) {
        if (it.fd >= 0) close(it.fd);
    }
    delete ctx;
    g_active_live_threads.fetch_sub(1, std::memory_order_relaxed);
    return nullptr;
}

inline void remove_dir_recursive_shallow(const std::string &path, int depth = 0) {
    if (depth > 4) return;
    DIR *dir = opendir(path.c_str());
    if (!dir) return;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        std::string child = path + "/" + ent->d_name;
        struct stat st{};
        if (lstat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            remove_dir_recursive_shallow(child, depth + 1);
        } else {
            unlink(child.c_str());
        }
    }
    closedir(dir);
    rmdir(path.c_str());
}

inline void cleanup_stale_stage_dirs_throttled() {
    static std::atomic<int64_t> s_last_clean_sec{0};
    int64_t now = static_cast<int64_t>(std::time(nullptr));
    int64_t prev = s_last_clean_sec.load(std::memory_order_relaxed);
    if (now - prev < 60 || !s_last_clean_sec.compare_exchange_strong(prev, now, std::memory_order_acq_rel)) {
        return;
    }

    DIR *dir = opendir(NEUTRAL_STAGE_ROOT);
    if (!dir) return;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        pid_t old_pid = static_cast<pid_t>(std::atoi(ent->d_name));
        if (old_pid <= 0 || kill(old_pid, 0) == 0) continue;

        std::string sub = std::string(NEUTRAL_STAGE_ROOT) + "/" + ent->d_name;
        remove_dir_recursive_shallow(sub, 0);
    }
    closedir(dir);
}

// 系统属性区：克隆原文件真实 SELinux 标签 (u:object_r:*_prop:s0)
inline bool apply_cloned_selinux_label(const char *src_path, const char *tgt_path, bool force_ctx_mounted) noexcept {
    if (force_ctx_mounted) return true;
    static constexpr const char *kFallbackCtx = "u:object_r:system_file:s0";
    char orig_ctx[192] = {0};
    ssize_t xlen = lgetxattr(tgt_path, "security.selinux", orig_ctx, sizeof(orig_ctx) - 1);
    if (xlen > 0) {
        orig_ctx[xlen] = '\0';
        size_t len_with_nul = std::strlen(orig_ctx) + 1;
        if (lsetxattr(src_path, "security.selinux", orig_ctx, len_with_nul, 0) == 0) {
            return true;
        }
    }
    return lsetxattr(src_path, "security.selinux", kFallbackCtx, std::strlen(kFallbackCtx) + 1, 0) == 0;
}

// VFS 文件/目录/符号链接：使用全版本 untrusted_app 必可读的 u:object_r:system_file:s0
inline bool apply_vfs_readable_selinux_label(const char *src_path, bool force_ctx_mounted) noexcept {
    if (force_ctx_mounted) return true;
    static constexpr const char *kSysFileCtx = "u:object_r:system_file:s0";
    return lsetxattr(src_path, "security.selinux", kSysFileCtx, std::strlen(kSysFileCtx) + 1, 0) == 0;
}

inline bool mkdir_vfs_labeled(const char *path, bool force_ctx_mounted) noexcept {
    if (mkdir(path, 0755) != 0 && errno != EEXIST) return false;
    chmod(path, 0755);
    return apply_vfs_readable_selinux_label(path, force_ctx_mounted);
}

inline bool write_vfs_small_file(const char *path, const char *data, size_t len, bool force_ctx_mounted) noexcept {
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0444);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
    }
    close(fd);
    if (off != len) return false;
    chmod(path, 0444);
    return apply_vfs_readable_selinux_label(path, force_ctx_mounted);
}

inline bool read_sysfs_small_file(const char *path, char *out_buf, size_t out_cap, size_t *out_len) noexcept {
    if (out_len) *out_len = 0;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, out_buf, out_cap - 1);
    close(fd);
    if (n <= 0) return false;
    out_buf[n] = '\0';
    if (out_len) *out_len = static_cast<size_t>(n);
    return true;
}

inline void snapshot_sysfs_subdir_shallow(
    const char *src_dir,
    const char *dst_dir,
    bool force_ctx_mounted,
    int depth) noexcept {
    if (depth > 2) return;
    DIR *dir = opendir(src_dir);
    if (!dir) return;
    if (!mkdir_vfs_labeled(dst_dir, force_ctx_mounted)) {
        closedir(dir);
        return;
    }

    char src_child[256];
    char dst_child[256];
    char fbuf[4096];

    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        std::snprintf(src_child, sizeof(src_child), "%s/%s", src_dir, ent->d_name);
        std::snprintf(dst_child, sizeof(dst_child), "%s/%s", dst_dir, ent->d_name);

        struct stat st{};
        if (lstat(src_child, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            snapshot_sysfs_subdir_shallow(src_child, dst_child, force_ctx_mounted, depth + 1);
        } else if (S_ISREG(st.st_mode) && (st.st_mode & S_IRUSR)) {
            size_t flen = 0;
            if (read_sysfs_small_file(src_child, fbuf, sizeof(fbuf), &flen) && flen > 0) {
                write_vfs_small_file(dst_child, fbuf, flen, force_ctx_mounted);
            }
        }
    }
    closedir(dir);
}

inline uint8_t prepare_stage_dir_in_worker(
    const char *stage_dir,
    bool root_slave,
    bool *out_need_umount,
    uint8_t *out_fail_stage,
    int32_t *out_errno) noexcept {
    static constexpr const char *kSysFileCtx = "u:object_r:system_file:s0";
    const size_t kCtxLen = std::strlen(kSysFileCtx) + 1;

    *out_need_umount = false;
    mkdir(stage_dir, 0755);

    if (root_slave) {
        if (mount("tmpfs", stage_dir, "tmpfs", MS_NOSUID | MS_NODEV, "size=8M,mode=0755") == 0) {
            mount(nullptr, stage_dir, nullptr, MS_PRIVATE, nullptr);
            char probe_f[192];
            std::snprintf(probe_f, sizeof(probe_f), "%s/.p", stage_dir);
            int pfd = open(probe_f, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0444);
            if (pfd >= 0) {
                close(pfd);
                if (lsetxattr(probe_f, "security.selinux", kSysFileCtx, kCtxLen, 0) == 0) {
                    unlink(probe_f);
                    *out_need_umount = true;
                    return 1; // tmpfs-xattr
                }
                unlink(probe_f);
            }
            umount2(stage_dir, MNT_DETACH);
        }

        if (mount("tmpfs", stage_dir, "tmpfs", MS_NOSUID | MS_NODEV,
                  "size=8M,mode=0755,context=u:object_r:system_file:s0") == 0) {
            mount(nullptr, stage_dir, nullptr, MS_PRIVATE, nullptr);
            *out_need_umount = true;
            return 2; // tmpfs-ctx
        }
    }

    char probe_f[192];
    std::snprintf(probe_f, sizeof(probe_f), "%s/.p", stage_dir);
    int pfd = open(probe_f, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0444);
    if (pfd >= 0) {
        close(pfd);
        if (lsetxattr(probe_f, "security.selinux", kSysFileCtx, kCtxLen, 0) == 0) {
            unlink(probe_f);
            return 3; // data-xattr
        }
        *out_fail_stage = 4;
        *out_errno = errno;
        unlink(probe_f);
    } else {
        *out_fail_stage = 4;
        *out_errno = errno;
    }
    return 0;
}

inline bool check_target_mnt_ns_isolated(int32_t app_pid, int32_t ppid, char *out_app_ns_path, size_t out_sz) noexcept {
    char ppid_ns_path[64];
    char app_ns_id[64] = {0}, ppid_ns_id[64] = {0}, init_ns_id[64] = {0};
    std::snprintf(out_app_ns_path, out_sz, "/proc/%d/ns/mnt", app_pid);
    std::snprintf(ppid_ns_path, sizeof(ppid_ns_path), "/proc/%d/ns/mnt", ppid);

    ssize_t l_app  = readlink(out_app_ns_path, app_ns_id, sizeof(app_ns_id) - 1);
    ssize_t l_ppid = (ppid > 0) ? readlink(ppid_ns_path, ppid_ns_id, sizeof(ppid_ns_id) - 1) : -1;
    ssize_t l_init = readlink("/proc/1/ns/mnt", init_ns_id, sizeof(init_ns_id) - 1);

    return (l_app > 0) &&
           (l_init <= 0 || std::strcmp(app_ns_id, init_ns_id) != 0) &&
           (l_ppid <= 0 || std::strcmp(app_ns_id, ppid_ns_id) != 0);
}

// ============================================================================
// Phase 1 (Companion 侧)：处理系统属性区 MountNS（零脏页 MAP_SHARED）
// ============================================================================
inline MountNsExecSummary companion_handle_prop_mount_ns_sync(int fd, int32_t app_pid) {
    MountNsExecSummary summary{};
    uint8_t want_flag = 0;
    if (!read_full(fd, &want_flag, sizeof(want_flag)) || want_flag == 0) {
        return summary;
    }

    int32_t ppid = 0;
    uint32_t prop_count = 0;
    if (!read_full(fd, &ppid, sizeof(ppid)) ||
        !read_full(fd, &prop_count, sizeof(prop_count))) {
        return summary;
    }
    if (prop_count > kMaxPropMountJobs) prop_count = kMaxPropMountJobs;

    struct CompPropJob {
        std::string tgt_path;
        std::vector<std::pair<std::string, std::string>> kvs;
    };
    std::vector<CompPropJob> prop_jobs;
    prop_jobs.reserve(prop_count);
    for (uint32_t i = 0; i < prop_count; ++i) {
        CompPropJob pj{};
        pj.tgt_path = read_str(fd);
        uint32_t kvc = 0;
        read_full(fd, &kvc, sizeof(kvc));
        if (kvc > 512) kvc = 512;
        pj.kvs.reserve(kvc);
        for (uint32_t k = 0; k < kvc; ++k) {
            std::string key = read_str(fd);
            std::string val = read_str(fd);
            pj.kvs.emplace_back(std::move(key), std::move(val));
        }
        prop_jobs.push_back(std::move(pj));
    }

    std::vector<uint8_t> prop_results(prop_count, 0);
    auto send_reply = [&]() {
        if (prop_count > 0) write_full(fd, prop_results.data(), prop_results.size());
        write_full(fd, &summary.prop_patched, sizeof(summary.prop_patched));
        write_full(fd, &summary.prop_inserted, sizeof(summary.prop_inserted));
        write_str(fd, summary.diag);
    };

    char app_ns_path[64] = {0};
    if (prop_count == 0 || !check_target_mnt_ns_isolated(app_pid, ppid, app_ns_path, sizeof(app_ns_path))) {
        summary.diag = "prop_skip=ns_not_isolated";
        send_reply();
        return summary;
    }

    mkdir(NEUTRAL_STAGE_ROOT, 0755);
    cleanup_stale_stage_dirs_throttled();

    char pid_stage_dir[128];
    std::snprintf(pid_stage_dir, sizeof(pid_stage_dir), "%s/%d_p", NEUTRAL_STAGE_ROOT, app_pid);

    std::vector<const char *> p_paths(prop_count, nullptr);
    for (uint32_t i = 0; i < prop_count; ++i) {
        p_paths[i] = prop_jobs[i].tgt_path.c_str();
    }

    int pfd[2] = {-1, -1};
    if (pipe(pfd) != 0) {
        summary.diag = "prop_fail=pipe";
        send_reply();
        return summary;
    }

    pid_t worker = fork();
    if (worker == 0) {
        close(pfd[0]);
        umask(0);
        MountNsPropChildReport rep{};

        int ns_fd = open(app_ns_path, O_RDONLY | O_CLOEXEC);
        if (ns_fd < 0) {
            rep.fail_stage = 1;
            rep.last_errno = errno;
        } else if (syscall(__NR_setns, ns_fd, CLONE_NEWNS) != 0) {
            rep.fail_stage = 2;
            rep.last_errno = errno;
            close(ns_fd);
        } else {
            close(ns_fd);
            bool root_slave = (mount(nullptr, "/", nullptr, MS_REC | MS_SLAVE, nullptr) == 0);
            bool dev_priv   = (mount(nullptr, "/dev", nullptr, MS_REC | MS_PRIVATE, nullptr) == 0);
            bool prop_dir_priv = (mount(nullptr, "/dev/__properties__", nullptr, MS_REC | MS_PRIVATE, nullptr) == 0) ||
                                 (mount(nullptr, "/__properties__", nullptr, MS_REC | MS_PRIVATE, nullptr) == 0) ||
                                 dev_priv;

            if (!prop_dir_priv) {
                rep.fail_stage = 3;
                rep.last_errno = errno;
            } else {
                bool need_umount = false;
                rep.mode = prepare_stage_dir_in_worker(pid_stage_dir, root_slave, &need_umount,
                                                       &rep.fail_stage, &rep.last_errno);
                if (rep.mode != 0) {
                    const bool is_force_ctx = (rep.mode == 2);
                    for (uint32_t i = 0; i < prop_count; ++i) {
                        const char *tgt = p_paths[i];
                        if (!tgt || tgt[0] != '/') continue;

                        int rfd = open(tgt, O_RDONLY | O_CLOEXEC);
                        if (rfd < 0) continue;

                        struct stat st{};
                        if (fstat(rfd, &st) != 0 || st.st_size <= static_cast<off_t>(sizeof(PropAreaHeaderRaw)) ||
                            st.st_size > 512 * 1024) {
                            close(rfd);
                            continue;
                        }
                        size_t fsz = static_cast<size_t>(st.st_size);

                        char src_path[180];
                        std::snprintf(src_path, sizeof(src_path), "%s/p%u", pid_stage_dir, i);
                        int wfd = open(src_path, O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC, 0444);
                        if (wfd < 0) {
                            close(rfd);
                            continue;
                        }

                        char cbuf[4096];
                        size_t copied = 0;
                        while (copied < fsz) {
                            ssize_t nr = read(rfd, cbuf, sizeof(cbuf));
                            if (nr <= 0) break;
                            ssize_t nw = write(wfd, cbuf, static_cast<size_t>(nr));
                            if (nw != nr) break;
                            copied += static_cast<size_t>(nw);
                        }
                        close(rfd);

                        bool patched_ok = false;
                        if (copied == fsz) {
                            void *mem = mmap(nullptr, fsz, PROT_READ | PROT_WRITE, MAP_SHARED, wfd, 0);
                            if (mem != MAP_FAILED) {
                                PropAreaPatchResult pres = patch_prop_area_buffer(
                                    static_cast<uint8_t *>(mem),
                                    fsz,
                                    prop_jobs[i].kvs,
                                    /*allow_insert=*/true,
                                    /*out_touched_keys=*/nullptr
                                );
                                munmap(mem, fsz);
                                if (pres.patched_existing > 0 || pres.inserted_new > 0) {
                                    rep.prop_patched  += pres.patched_existing;
                                    rep.prop_inserted += pres.inserted_new;
                                    patched_ok = true;
                                }
                            }
                        }
                        close(wfd);

                        if (patched_ok && apply_cloned_selinux_label(src_path, tgt, is_force_ctx)) {
                            chmod(src_path, 0444);
                            if (mount(src_path, tgt, nullptr, MS_BIND, nullptr) == 0) {
                                mount(nullptr, tgt, nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
                                rep.prop_results[i] = 1;
                            }
                        }
                        if (rep.mode == 3) unlink(src_path);
                    }

                    if (need_umount) umount2(pid_stage_dir, MNT_DETACH);
                }
                rmdir(pid_stage_dir);
            }
        }

        write_full(pfd[1], &rep, sizeof(rep));
        close(pfd[1]);
        _exit(0);
    }

    close(pfd[1]);
    MountNsPropChildReport rep{};
    if (worker > 0) {
        read_full(pfd[0], &rep, sizeof(rep));
        int status = 0;
        waitpid(worker, &status, 0);
    }
    close(pfd[0]);

    for (uint32_t i = 0; i < prop_count; ++i) {
        prop_results[i] = rep.prop_results[i];
        if (prop_results[i] == 1) ++summary.prop_vmas_ok;
    }
    summary.prop_patched  = rep.prop_patched;
    summary.prop_inserted = rep.prop_inserted;

    const char *mode_name = (rep.mode == 1) ? "tmpfs-xattr" :
                            (rep.mode == 2) ? "tmpfs-ctx" :
                            (rep.mode == 3) ? "data-xattr" : "none";
    char diag_buf[192];
    if (summary.prop_vmas_ok > 0) {
        std::snprintf(diag_buf, sizeof(diag_buf),
                      "prop_mode=%s prop_vmas=%u/%u patched=%u inserted=%u",
                      mode_name, summary.prop_vmas_ok, prop_count,
                      summary.prop_patched, summary.prop_inserted);
    } else {
        std::snprintf(diag_buf, sizeof(diag_buf),
                      "prop_fallback stage=%u mode=%s errno=%d",
                      static_cast<unsigned>(rep.fail_stage), mode_name, rep.last_errno);
    }
    summary.diag = diag_buf;

    send_reply();
    return summary;
}

// ============================================================================
// Phase 2 (Companion 侧)：在独立 socketpair 后台线程中处理 postAppSpecialize VFS 挂载
// ============================================================================
inline MountNsExecSummary companion_handle_vfs_mount_ns_sync(int vfs_fd, int32_t app_pid) {
    MountNsExecSummary summary{};
    uint8_t want_flag = 0;
    if (!read_full(vfs_fd, &want_flag, sizeof(want_flag)) || want_flag == 0) {
        return summary;
    }

    int32_t ppid = 0;
    uint32_t vfs_count = 0;
    if (!read_full(vfs_fd, &ppid, sizeof(ppid)) ||
        !read_full(vfs_fd, &vfs_count, sizeof(vfs_count))) {
        return summary;
    }
    if (vfs_count > kMaxVfsMountJobs) vfs_count = kMaxVfsMountJobs;

    struct CompVfsJob {
        std::string path;
        std::string content;
        uint8_t live_kind;
        int32_t param_a;
        int32_t param_b;
    };
    std::vector<CompVfsJob> vfs_jobs;
    vfs_jobs.reserve(vfs_count);
    for (uint32_t i = 0; i < vfs_count; ++i) {
        CompVfsJob j{};
        j.path = read_str(vfs_fd);
        j.content = read_str(vfs_fd);
        read_full(vfs_fd, &j.live_kind, sizeof(j.live_kind));
        read_full(vfs_fd, &j.param_a, sizeof(j.param_a));
        read_full(vfs_fd, &j.param_b, sizeof(j.param_b));
        vfs_jobs.push_back(std::move(j));
    }

    uint32_t topo_pol_cnt = 0;
    read_full(vfs_fd, &topo_pol_cnt, sizeof(topo_pol_cnt));
    if (topo_pol_cnt > kMaxTopoPolicies) topo_pol_cnt = kMaxTopoPolicies;
    std::vector<TopoPolicyJob> topo_policies;
    topo_policies.reserve(topo_pol_cnt);
    for (uint32_t i = 0; i < topo_pol_cnt; ++i) {
        TopoPolicyJob tp{};
        read_full(vfs_fd, &tp.policy_id, sizeof(tp.policy_id));
        read_full(vfs_fd, &tp.first_core, sizeof(tp.first_core));
        read_full(vfs_fd, &tp.last_core, sizeof(tp.last_core));
        read_full(vfs_fd, &tp.min_freq_khz, sizeof(tp.min_freq_khz));
        read_full(vfs_fd, &tp.max_freq_khz, sizeof(tp.max_freq_khz));
        tp.opp_freqs = read_str(vfs_fd);
        tp.time_in_state = read_str(vfs_fd);
        topo_policies.push_back(std::move(tp));
    }

    uint32_t topo_core_cnt = 0;
    uint32_t topo_total_cores = 0;
    read_full(vfs_fd, &topo_core_cnt, sizeof(topo_core_cnt));
    read_full(vfs_fd, &topo_total_cores, sizeof(topo_total_cores));
    if (topo_core_cnt > kMaxTopoMismatchCores) topo_core_cnt = kMaxTopoMismatchCores;
    std::vector<TopoCoreJob> topo_cores;
    topo_cores.reserve(topo_core_cnt);
    for (uint32_t i = 0; i < topo_core_cnt; ++i) {
        TopoCoreJob tc{};
        read_full(vfs_fd, &tc.core_id, sizeof(tc.core_id));
        read_full(vfs_fd, &tc.policy_id, sizeof(tc.policy_id));
        read_full(vfs_fd, &tc.first_core, sizeof(tc.first_core));
        read_full(vfs_fd, &tc.last_core, sizeof(tc.last_core));
        read_full(vfs_fd, &tc.capacity, sizeof(tc.capacity));
        tc.midr_el1 = read_str(vfs_fd);
        topo_cores.push_back(std::move(tc));
    }

    summary.vfs_requested = vfs_count + (topo_pol_cnt > 0 ? 1u : 0u) + topo_core_cnt;
    std::vector<uint8_t> vfs_results(vfs_count, 0);
    uint8_t topo_pol_mounted = 0;
    uint8_t topo_core_mounted = 0;

    auto send_reply = [&]() {
        if (vfs_count > 0) write_full(vfs_fd, vfs_results.data(), vfs_results.size());
        write_full(vfs_fd, &topo_pol_mounted, sizeof(topo_pol_mounted));
        write_full(vfs_fd, &topo_core_mounted, sizeof(topo_core_mounted));
        write_full(vfs_fd, &summary.live_nodes, sizeof(summary.live_nodes));
        write_str(vfs_fd, summary.diag);
    };

    char app_ns_path[64] = {0};
    if (summary.vfs_requested == 0 || !check_target_mnt_ns_isolated(app_pid, ppid, app_ns_path, sizeof(app_ns_path))) {
        summary.diag = "vfs_skip=ns_not_isolated";
        send_reply();
        return summary;
    }

    mkdir(NEUTRAL_STAGE_ROOT, 0755);
    cleanup_stale_stage_dirs_throttled();

    char pid_stage_dir[128];
    std::snprintf(pid_stage_dir, sizeof(pid_stage_dir), "%s/%d_v", NEUTRAL_STAGE_ROOT, app_pid);

    std::vector<const char *> v_paths(vfs_count, nullptr);
    std::vector<const char *> v_datas(vfs_count, nullptr);
    std::vector<size_t>       v_lens(vfs_count, 0);
    std::vector<uint8_t>      v_live(vfs_count, LIVE_NODE_NONE);
    std::vector<int32_t>      v_pa(vfs_count, 0);
    std::vector<int32_t>      v_pb(vfs_count, 0);
    for (uint32_t i = 0; i < vfs_count; ++i) {
        v_paths[i] = vfs_jobs[i].path.c_str();
        v_datas[i] = vfs_jobs[i].content.data();
        v_lens[i]  = vfs_jobs[i].content.size();
        v_live[i]  = vfs_jobs[i].live_kind;
        v_pa[i]    = vfs_jobs[i].param_a;
        v_pb[i]    = vfs_jobs[i].param_b;
    }

    int sp[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp) != 0) {
        summary.diag = "vfs_fail=socketpair";
        send_reply();
        return summary;
    }

    pid_t worker = fork();
    if (worker == 0) {
        close(sp[0]);
        umask(0);
        MountNsVfsChildReport rep{};
        int live_fds[kMaxLiveUpdateNodes];
        for (uint32_t i = 0; i < kMaxLiveUpdateNodes; ++i) live_fds[i] = -1;

        int ns_fd = open(app_ns_path, O_RDONLY | O_CLOEXEC);
        if (ns_fd < 0) {
            rep.fail_stage = 1;
            rep.last_errno = errno;
        } else if (syscall(__NR_setns, ns_fd, CLONE_NEWNS) != 0) {
            rep.fail_stage = 2;
            rep.last_errno = errno;
            close(ns_fd);
        } else {
            close(ns_fd);
            bool root_slave = (mount(nullptr, "/", nullptr, MS_REC | MS_SLAVE, nullptr) == 0);
            bool proc_priv  = (mount(nullptr, "/proc", nullptr, MS_REC | MS_PRIVATE, nullptr) == 0);
            bool sys_priv   = (mount(nullptr, "/sys", nullptr, MS_REC | MS_PRIVATE, nullptr) == 0);

            if (!proc_priv && !sys_priv) {
                rep.fail_stage = 3;
                rep.last_errno = errno;
            } else {
                bool need_umount = false;
                rep.mode = prepare_stage_dir_in_worker(pid_stage_dir, root_slave, &need_umount,
                                                       &rep.fail_stage, &rep.last_errno);
                if (rep.mode != 0) {
                    const bool is_force_ctx = (rep.mode == 2);
                    const bool allow_live   = (rep.mode == 1 || rep.mode == 2);

                    // 1. 挂载常规文件 VFS 节点
                    for (uint32_t i = 0; i < vfs_count; ++i) {
                        const char *tgt = v_paths[i];
                        if (!tgt || tgt[0] != '/') continue;
                        bool is_proc = (std::strncmp(tgt, "/proc/", 6) == 0);
                        bool is_sys  = (std::strncmp(tgt, "/sys/", 5) == 0);
                        if ((is_proc && !proc_priv) || (is_sys && !sys_priv) || (!is_proc && !is_sys)) {
                            continue;
                        }
                        if (access(tgt, F_OK) != 0) continue;

                        char src_path[180];
                        std::snprintf(src_path, sizeof(src_path), "%s/v%u", pid_stage_dir, i);
                        int sfd = open(src_path, O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC, 0444);
                        if (sfd < 0) continue;

                        size_t written = 0;
                        while (written < v_lens[i]) {
                            ssize_t n = write(sfd, v_datas[i] + written, v_lens[i] - written);
                            if (n <= 0) break;
                            written += static_cast<size_t>(n);
                        }

                        bool keep_live_fd = false;
                        if (written == v_lens[i] && apply_vfs_readable_selinux_label(src_path, is_force_ctx)) {
                            if (mount(src_path, tgt, nullptr, MS_BIND, nullptr) == 0) {
                                mount(nullptr, tgt, nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
                                rep.vfs_results[i] = 1;
                                if (allow_live &&
                                    v_live[i] != LIVE_NODE_NONE &&
                                    rep.live_count < kMaxLiveUpdateNodes) {
                                    uint8_t slot = rep.live_count++;
                                    live_fds[slot] = sfd;
                                    rep.live_kinds[slot] = v_live[i];
                                    rep.live_param_a[slot] = v_pa[i];
                                    rep.live_param_b[slot] = v_pb[i];
                                    keep_live_fd = true;
                                }
                            }
                        }

                        if (!keep_live_fd) close(sfd);
                        if (rep.mode == 3) unlink(src_path);
                    }

                    // 2. 异构 CPU 拓扑目录级解耦（/sys/devices/system/cpu/cpufreq + 错位 cpuN 目录）
                    //    仅在纯 RAM tmpfs 模式执行，零闪存损耗、自动随命名空间销毁回收
                    if (sys_priv && allow_live && topo_pol_cnt > 0 &&
                        access("/sys/devices/system/cpu/cpufreq", F_OK) == 0) {
                        // 在覆盖前如实采集宿主机原生调速器与驱动名（严禁捏造 qcom-cpufreq-hw）
                        char host_gov[128] = {0}, host_avail_gov[256] = {0}, host_drv[128] = {0}, host_lat[64] = {0};
                        size_t gov_len = 0, agov_len = 0, drv_len = 0, lat_len = 0;
                        read_sysfs_small_file("/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", host_gov, sizeof(host_gov), &gov_len);
                        read_sysfs_small_file("/sys/devices/system/cpu/cpufreq/policy0/scaling_available_governors", host_avail_gov, sizeof(host_avail_gov), &agov_len);
                        read_sysfs_small_file("/sys/devices/system/cpu/cpufreq/policy0/scaling_driver", host_drv, sizeof(host_drv), &drv_len);
                        read_sysfs_small_file("/sys/devices/system/cpu/cpufreq/policy0/cpuinfo_transition_latency", host_lat, sizeof(host_lat), &lat_len);

                        // 2a. 先为错位核心快照真实 sysfs 子目录（此时原 /sys/devices/system/cpu/cpuN 仍完全可见）
                        char cpu_stage_dirs[kMaxTopoMismatchCores][180];
                        uint8_t cpu_stage_ready[kMaxTopoMismatchCores] = {0};

                        for (uint32_t i = 0; i < topo_core_cnt; ++i) {
                            const auto &tc = topo_cores[i];
                            char real_cpu_dir[128];
                            std::snprintf(real_cpu_dir, sizeof(real_cpu_dir), "/sys/devices/system/cpu/cpu%d", tc.core_id);
                            if (access(real_cpu_dir, F_OK) != 0) continue;

                            std::snprintf(cpu_stage_dirs[i], sizeof(cpu_stage_dirs[i]), "%s/c%d", pid_stage_dir, tc.core_id);
                            if (!mkdir_vfs_labeled(cpu_stage_dirs[i], is_force_ctx)) continue;

                            // 拷贝安全只读常规文件
                            static const char *const kTopFiles[] = {"uevent", "online", "cpu_capacity", "modalias"};
                            char s_in[256], s_out[256], fbuf[4096];
                            for (const char *fn : kTopFiles) {
                                std::snprintf(s_in, sizeof(s_in), "%s/%s", real_cpu_dir, fn);
                                std::snprintf(s_out, sizeof(s_out), "%s/%s", cpu_stage_dirs[i], fn);
                                size_t flen = 0;
                                if (read_sysfs_small_file(s_in, fbuf, sizeof(fbuf), &flen) && flen > 0) {
                                    write_vfs_small_file(s_out, fbuf, flen, is_force_ctx);
                                }
                            }

                            // 快照 cache / topology / regs 子目录
                            static const char *const kSubDirs[] = {"cache", "topology", "regs"};
                            for (const char *sd : kSubDirs) {
                                std::snprintf(s_in, sizeof(s_in), "%s/%s", real_cpu_dir, sd);
                                std::snprintf(s_out, sizeof(s_out), "%s/%s", cpu_stage_dirs[i], sd);
                                snapshot_sysfs_subdir_shallow(s_in, s_out, is_force_ctx, 0);
                            }

                            // 写入目标拓扑叶节点
                            std::snprintf(s_out, sizeof(s_out), "%s/online", cpu_stage_dirs[i]);
                            write_vfs_small_file(s_out, "1\n", 2, is_force_ctx);

                            if (tc.capacity > 0) {
                                char cap_s[32];
                                int cn = std::snprintf(cap_s, sizeof(cap_s), "%d\n", tc.capacity);
                                if (cn > 0) {
                                    std::snprintf(s_out, sizeof(s_out), "%s/cpu_capacity", cpu_stage_dirs[i]);
                                    write_vfs_small_file(s_out, cap_s, static_cast<size_t>(cn), is_force_ctx);
                                }
                            }

                            char topo_dir[220];
                            std::snprintf(topo_dir, sizeof(topo_dir), "%s/topology", cpu_stage_dirs[i]);
                            if (mkdir_vfs_labeled(topo_dir, is_force_ctx)) {
                                char val_s[64];
                                int vn = std::snprintf(val_s, sizeof(val_s), "%d\n", tc.core_id);
                                if (vn > 0) {
                                    std::snprintf(s_out, sizeof(s_out), "%s/core_id", topo_dir);
                                    write_vfs_small_file(s_out, val_s, static_cast<size_t>(vn), is_force_ctx);
                                }
                                vn = std::snprintf(val_s, sizeof(val_s), "%d\n", tc.first_core);
                                if (vn > 0) {
                                    std::snprintf(s_out, sizeof(s_out), "%s/cluster_id", topo_dir);
                                    write_vfs_small_file(s_out, val_s, static_cast<size_t>(vn), is_force_ctx);
                                }
                                std::snprintf(s_out, sizeof(s_out), "%s/physical_package_id", topo_dir);
                                write_vfs_small_file(s_out, "0\n", 2, is_force_ctx);

                                if (tc.first_core == tc.last_core) {
                                    vn = std::snprintf(val_s, sizeof(val_s), "%d\n", tc.first_core);
                                } else {
                                    vn = std::snprintf(val_s, sizeof(val_s), "%d-%d\n", tc.first_core, tc.last_core);
                                }
                                if (vn > 0) {
                                    std::snprintf(s_out, sizeof(s_out), "%s/core_cpus_list", topo_dir);
                                    write_vfs_small_file(s_out, val_s, static_cast<size_t>(vn), is_force_ctx);
                                    std::snprintf(s_out, sizeof(s_out), "%s/core_siblings_list", topo_dir);
                                    write_vfs_small_file(s_out, val_s, static_cast<size_t>(vn), is_force_ctx);
                                }
                                if (topo_total_cores > 0) {
                                    vn = std::snprintf(val_s, sizeof(val_s), "0-%u\n", topo_total_cores - 1u);
                                    if (vn > 0) {
                                        std::snprintf(s_out, sizeof(s_out), "%s/package_cpus_list", topo_dir);
                                        write_vfs_small_file(s_out, val_s, static_cast<size_t>(vn), is_force_ctx);
                                    }
                                }
                            }

                            if (!tc.midr_el1.empty()) {
                                char regs_dir[220], id_dir[240];
                                std::snprintf(regs_dir, sizeof(regs_dir), "%s/regs", cpu_stage_dirs[i]);
                                std::snprintf(id_dir, sizeof(id_dir), "%s/regs/identification", cpu_stage_dirs[i]);
                                if (mkdir_vfs_labeled(regs_dir, is_force_ctx) && mkdir_vfs_labeled(id_dir, is_force_ctx)) {
                                    std::string m_val = tc.midr_el1 + "\n";
                                    std::snprintf(s_out, sizeof(s_out), "%s/midr_el1", id_dir);
                                    write_vfs_small_file(s_out, m_val.data(), m_val.size(), is_force_ctx);
                                }
                            }

                            // 关键解耦：为错位核心创建指向目标集群的独立 cpufreq 符号链接
                            char lnk_path[220], lnk_tgt[64];
                            std::snprintf(lnk_path, sizeof(lnk_path), "%s/cpufreq", cpu_stage_dirs[i]);
                            std::snprintf(lnk_tgt, sizeof(lnk_tgt), "../cpufreq/policy%d", tc.policy_id);
                            if (symlink(lnk_tgt, lnk_path) == 0 &&
                                apply_vfs_readable_selinux_label(lnk_path, is_force_ctx)) {
                                cpu_stage_ready[i] = 1;
                            }
                        }

                        // 2b. 构建目标 /sys/devices/system/cpu/cpufreq 合成目录（含各簇 policy* 与活体频点）
                        char cpufreq_stage[180];
                        std::snprintf(cpufreq_stage, sizeof(cpufreq_stage), "%s/cpufreq", pid_stage_dir);
                        if (mkdir_vfs_labeled(cpufreq_stage, is_force_ctx)) {
                            uint8_t built_pols = 0;
                            for (uint32_t i = 0; i < topo_pol_cnt; ++i) {
                                const auto &tp = topo_policies[i];
                                char pol_dir[210], stats_dir[230], fpath[256], num_s[64];
                                std::snprintf(pol_dir, sizeof(pol_dir), "%s/policy%d", cpufreq_stage, tp.policy_id);
                                if (!mkdir_vfs_labeled(pol_dir, is_force_ctx)) continue;

                                int max_n = std::snprintf(num_s, sizeof(num_s), "%d\n", tp.max_freq_khz);
                                if (max_n > 0) {
                                    std::snprintf(fpath, sizeof(fpath), "%s/cpuinfo_max_freq", pol_dir);
                                    write_vfs_small_file(fpath, num_s, static_cast<size_t>(max_n), is_force_ctx);
                                    std::snprintf(fpath, sizeof(fpath), "%s/scaling_max_freq", pol_dir);
                                    write_vfs_small_file(fpath, num_s, static_cast<size_t>(max_n), is_force_ctx);
                                }

                                int min_n = std::snprintf(num_s, sizeof(num_s), "%d\n", tp.min_freq_khz);
                                if (min_n > 0) {
                                    std::snprintf(fpath, sizeof(fpath), "%s/cpuinfo_min_freq", pol_dir);
                                    write_vfs_small_file(fpath, num_s, static_cast<size_t>(min_n), is_force_ctx);
                                    std::snprintf(fpath, sizeof(fpath), "%s/scaling_min_freq", pol_dir);
                                    write_vfs_small_file(fpath, num_s, static_cast<size_t>(min_n), is_force_ctx);
                                }

                                // 活体 scaling_cur_freq + 同 inode 硬链接 cpuinfo_cur_freq
                                std::snprintf(fpath, sizeof(fpath), "%s/scaling_cur_freq", pol_dir);
                                int cur_fd = open(fpath, O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC, 0444);
                                if (cur_fd >= 0) {
                                    int mid_f = tp.min_freq_khz + ((tp.max_freq_khz - tp.min_freq_khz) / 2);
                                    int cn = std::snprintf(num_s, sizeof(num_s), "%d\n", mid_f);
                                    if (cn > 0) {
                                        ssize_t wr = write(cur_fd, num_s, static_cast<size_t>(cn));
                                        (void)wr;
                                    }
                                    chmod(fpath, 0444);
                                    apply_vfs_readable_selinux_label(fpath, is_force_ctx);

                                    char cur2[256];
                                    std::snprintf(cur2, sizeof(cur2), "%s/cpuinfo_cur_freq", pol_dir);
                                    if (link(fpath, cur2) != 0 && cn > 0) {
                                        write_vfs_small_file(cur2, num_s, static_cast<size_t>(cn), is_force_ctx);
                                    }

                                    if (rep.live_count < kMaxLiveUpdateNodes) {
                                        uint8_t slot = rep.live_count++;
                                        live_fds[slot] = cur_fd;
                                        rep.live_kinds[slot] = LIVE_NODE_CPUFREQ;
                                        rep.live_param_a[slot] = tp.min_freq_khz;
                                        rep.live_param_b[slot] = tp.max_freq_khz;
                                    } else {
                                        close(cur_fd);
                                    }
                                }

                                // related_cpus / affected_cpus
                                char cpus_buf[128];
                                size_t cpos = 0;
                                for (int c = tp.first_core; c <= tp.last_core && cpos + 8 < sizeof(cpus_buf); ++c) {
                                    int w = std::snprintf(cpus_buf + cpos, sizeof(cpus_buf) - cpos,
                                                          c == tp.first_core ? "%d" : " %d", c);
                                    if (w > 0) cpos += static_cast<size_t>(w);
                                }
                                if (cpos + 2 < sizeof(cpus_buf)) {
                                    cpus_buf[cpos++] = '\n';
                                    cpus_buf[cpos] = '\0';
                                }
                                std::snprintf(fpath, sizeof(fpath), "%s/related_cpus", pol_dir);
                                write_vfs_small_file(fpath, cpus_buf, cpos, is_force_ctx);
                                std::snprintf(fpath, sizeof(fpath), "%s/affected_cpus", pol_dir);
                                write_vfs_small_file(fpath, cpus_buf, cpos, is_force_ctx);

                                if (!tp.opp_freqs.empty()) {
                                    std::snprintf(fpath, sizeof(fpath), "%s/scaling_available_frequencies", pol_dir);
                                    write_vfs_small_file(fpath, tp.opp_freqs.data(), tp.opp_freqs.size(), is_force_ctx);
                                }
                                if (gov_len > 0) {
                                    std::snprintf(fpath, sizeof(fpath), "%s/scaling_governor", pol_dir);
                                    write_vfs_small_file(fpath, host_gov, gov_len, is_force_ctx);
                                }
                                if (agov_len > 0) {
                                    std::snprintf(fpath, sizeof(fpath), "%s/scaling_available_governors", pol_dir);
                                    write_vfs_small_file(fpath, host_avail_gov, agov_len, is_force_ctx);
                                }
                                if (drv_len > 0) {
                                    std::snprintf(fpath, sizeof(fpath), "%s/scaling_driver", pol_dir);
                                    write_vfs_small_file(fpath, host_drv, drv_len, is_force_ctx);
                                }
                                if (lat_len > 0) {
                                    std::snprintf(fpath, sizeof(fpath), "%s/cpuinfo_transition_latency", pol_dir);
                                    write_vfs_small_file(fpath, host_lat, lat_len, is_force_ctx);
                                }

                                if (!tp.time_in_state.empty()) {
                                    std::snprintf(stats_dir, sizeof(stats_dir), "%s/stats", pol_dir);
                                    if (mkdir_vfs_labeled(stats_dir, is_force_ctx)) {
                                        std::snprintf(fpath, sizeof(fpath), "%s/time_in_state", stats_dir);
                                        write_vfs_small_file(fpath, tp.time_in_state.data(), tp.time_in_state.size(), is_force_ctx);
                                    }
                                }
                                ++built_pols;
                            }

                            if (built_pols > 0 &&
                                mount(cpufreq_stage, "/sys/devices/system/cpu/cpufreq", nullptr, MS_BIND, nullptr) == 0) {
                                mount(nullptr, "/sys/devices/system/cpu/cpufreq", nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
                                rep.topo_policy_mounted = built_pols;

                                // 2c. 绑定挂载全部错位核心目录，完成与原 policy 的物理隔离
                                for (uint32_t i = 0; i < topo_core_cnt; ++i) {
                                    if (!cpu_stage_ready[i]) continue;
                                    char tgt_cpu[128];
                                    std::snprintf(tgt_cpu, sizeof(tgt_cpu), "/sys/devices/system/cpu/cpu%d", topo_cores[i].core_id);
                                    if (mount(cpu_stage_dirs[i], tgt_cpu, nullptr, MS_BIND, nullptr) == 0) {
                                        mount(nullptr, tgt_cpu, nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
                                        ++rep.topo_core_mounted;
                                    }
                                }
                            }
                        }
                    }

                    if (need_umount) umount2(pid_stage_dir, MNT_DETACH);
                }
                rmdir(pid_stage_dir);
            }
        }

        struct msghdr msg{};
        struct iovec iov{};
        iov.iov_base = &rep;
        iov.iov_len  = sizeof(rep);
        msg.msg_iov    = &iov;
        msg.msg_iovlen = 1;

        union {
            char buf[CMSG_SPACE(sizeof(int) * kMaxLiveUpdateNodes)];
            struct cmsghdr align;
        } cmsg_u{};

        if (rep.live_count > 0) {
            msg.msg_control = cmsg_u.buf;
            msg.msg_controllen = CMSG_SPACE(sizeof(int) * rep.live_count);
            struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type  = SCM_RIGHTS;
            cmsg->cmsg_len   = CMSG_LEN(sizeof(int) * rep.live_count);
            std::memcpy(CMSG_DATA(cmsg), live_fds, sizeof(int) * rep.live_count);
        }

        ssize_t sr = sendmsg(sp[1], &msg, MSG_NOSIGNAL);
        (void)sr;

        for (uint8_t i = 0; i < rep.live_count; ++i) {
            if (live_fds[i] >= 0) close(live_fds[i]);
        }
        close(sp[1]);
        _exit(0);
    }

    close(sp[1]);
    MountNsVfsChildReport rep{};
    int recv_fds[kMaxLiveUpdateNodes];
    for (uint32_t i = 0; i < kMaxLiveUpdateNodes; ++i) recv_fds[i] = -1;
    uint32_t recv_fd_cnt = 0;

    if (worker > 0) {
        struct msghdr msg{};
        struct iovec iov{};
        iov.iov_base = &rep;
        iov.iov_len  = sizeof(rep);
        msg.msg_iov    = &iov;
        msg.msg_iovlen = 1;

        union {
            char buf[CMSG_SPACE(sizeof(int) * kMaxLiveUpdateNodes)];
            struct cmsghdr align;
        } cmsg_u{};
        msg.msg_control = cmsg_u.buf;
        msg.msg_controllen = sizeof(cmsg_u.buf);

        ssize_t nr = recvmsg(sp[0], &msg, MSG_WAITALL);
        if (nr == static_cast<ssize_t>(sizeof(rep))) {
            for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
                if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                    size_t data_len = cmsg->cmsg_len - CMSG_LEN(0);
                    uint32_t nfd = static_cast<uint32_t>(data_len / sizeof(int));
                    if (nfd > kMaxLiveUpdateNodes) nfd = kMaxLiveUpdateNodes;
                    std::memcpy(recv_fds, CMSG_DATA(cmsg), nfd * sizeof(int));
                    recv_fd_cnt = nfd;
                    break;
                }
            }
        }
        int status = 0;
        waitpid(worker, &status, 0);
    }
    close(sp[0]);

    for (uint32_t i = 0; i < vfs_count; ++i) {
        vfs_results[i] = rep.vfs_results[i];
        if (vfs_results[i] == 1) ++summary.vfs_mounted;
    }
    topo_pol_mounted  = rep.topo_policy_mounted;
    topo_core_mounted = rep.topo_core_mounted;
    if (topo_pol_mounted > 0) {
        summary.vfs_mounted += 1u + static_cast<uint32_t>(topo_core_mounted);
    }

    if (recv_fd_cnt > 0 && rep.live_count > 0 &&
        g_active_live_threads.load(std::memory_order_relaxed) < 24) {
        uint32_t usable = recv_fd_cnt < rep.live_count ? recv_fd_cnt : rep.live_count;
        auto *targs = new LiveVfsThreadArgs();
        targs->app_pid = app_pid;
        targs->items.reserve(usable);
        for (uint32_t i = 0; i < usable; ++i) {
            targs->items.push_back({recv_fds[i], rep.live_kinds[i], rep.live_param_a[i], rep.live_param_b[i]});
            recv_fds[i] = -1;
        }
        g_active_live_threads.fetch_add(1, std::memory_order_relaxed);
        pthread_t tid;
        if (pthread_create(&tid, nullptr, companion_live_vfs_thread, targs) == 0) {
            pthread_detach(tid);
            summary.live_nodes = usable;
        } else {
            g_active_live_threads.fetch_sub(1, std::memory_order_relaxed);
            for (const auto &it : targs->items) {
                if (it.fd >= 0) close(it.fd);
            }
            delete targs;
        }
    }
    for (uint32_t i = 0; i < recv_fd_cnt; ++i) {
        if (recv_fds[i] >= 0) close(recv_fds[i]);
    }

    const char *mode_name = (rep.mode == 1) ? "tmpfs-xattr" :
                            (rep.mode == 2) ? "tmpfs-ctx" :
                            (rep.mode == 3) ? "data-xattr" : "none";
    char diag_buf[224];
    if (summary.vfs_mounted > 0) {
        if (topo_pol_mounted > 0) {
            std::snprintf(diag_buf, sizeof(diag_buf),
                          "post_vfs_mode=%s mounted=%u/%u topo=%up+%uc live=%u",
                          mode_name, summary.vfs_mounted, summary.vfs_requested,
                          static_cast<unsigned>(topo_pol_mounted),
                          static_cast<unsigned>(topo_core_mounted),
                          summary.live_nodes);
        } else {
            std::snprintf(diag_buf, sizeof(diag_buf),
                          "post_vfs_mode=%s mounted=%u/%u live=%u",
                          mode_name, summary.vfs_mounted, summary.vfs_requested, summary.live_nodes);
        }
    } else {
        std::snprintf(diag_buf, sizeof(diag_buf),
                      "post_vfs_fallback stage=%u mode=%s errno=%d",
                      static_cast<unsigned>(rep.fail_stage), mode_name, rep.last_errno);
    }
    summary.diag = diag_buf;

    send_reply();
    return summary;
}

} // namespace mirage
