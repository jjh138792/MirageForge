// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#include "vfs/mount_ns.hpp"

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sched.h>
#include <string>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>
#include "core/config.hpp"
#include "vfs/cpu_topology.hpp"
#include "vfs/io_hooks.hpp"
#include "vfs/mount_ns_common.hpp"
#include "vfs/mount_ns_topo.hpp"
#include "vfs/vfs_common.hpp"

namespace mirage {

namespace {

struct MountNsUnifiedChildReport {
    uint8_t mode;       // STAGE_MODE_* (1/2=Tier1 匿名零落盘, 3/4=Tier2 私有tmpfs, 5=Tier3 去特征实体)
    uint8_t fail_stage; // 0=ok, 1=open_ns, 2=setns, 3=priv, 4=stage_label
    int32_t last_errno;
    uint8_t t1_fail_stage;
    int32_t t1_errno;
    uint32_t prop_patched;
    uint32_t prop_inserted;
    uint8_t live_count;
    uint8_t topo_flags;
    uint8_t topo_policy_mounted;
    uint8_t topo_core_mounted;
    uint8_t live_kinds[kMaxLiveUpdateNodes];
    int32_t live_param_a[kMaxLiveUpdateNodes];
    int32_t live_param_b[kMaxLiveUpdateNodes];
    uint8_t prop_results[kMaxPropMountJobs];
    uint8_t vfs_results[kMaxVfsMountJobs];
};

struct DetachedVfsMount {
    size_t job_idx       = 0;
    const char *tgt_path = nullptr;
    bool is_proc         = false;
    int tree_fd          = -1;
    bool ro_preapplied   = false;
    int live_fd          = -1;
    uint8_t live_kind    = LIVE_NODE_NONE;
    int32_t param_a      = 0;
    int32_t param_b      = 0;
};

void close_detached_vfs_mounts(std::vector<DetachedVfsMount> &list) noexcept {
    for (auto &dv : list) {
        if (dv.tree_fd >= 0) { close(dv.tree_fd); dv.tree_fd = -1; }
        if (dv.live_fd >= 0) { close(dv.live_fd); dv.live_fd = -1; }
    }
    list.clear();
}

// 哨兵节点物理自检（以 untrusted_app 身份验证可读性与精确字节长度，耗时 < 0.1ms）
bool verify_vfs_sentinel_as_app(
    const std::string &path,
    size_t expected_len,
    int *out_err,
    long long *out_sz) noexcept {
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

} // namespace

// ============================================================================
// 统一 MountNS（App 侧，postAppSpecialize）：
// 单次 IPC 合并提交属性区补丁任务 + 4 硬件域正交 VFS 任务 + CPU 拓扑挂载计划
// ============================================================================
MountNsExecSummary request_unified_mount_ns_in_post_specialize(int ns_fd) {
    MountNsExecSummary summary{};
    auto send_skip = [&](const std::string &reason) -> MountNsExecSummary {
        uint8_t zero = 0;
        if (ns_fd >= 0) write_full(ns_fd, &zero, sizeof(zero));
        summary.diag = reason;
        return summary;
    };

    const bool want_prop_ns = g_cfg.build.any_prop_enabled() &&
                              g_cfg.build.prop_mode == PropSpoofMode::MOUNT_NS;
    const bool want_vfs_ns  = g_cfg.has_effective_vfs_work() &&
                              g_cfg.vfs.is_mount_ns_active();

    if (ns_fd < 0 || (!want_prop_ns && !want_vfs_ns)) {
        return send_skip("ns_disabled");
    }

    pid_t ppid = getppid();
    if (ppid <= 1) {
        return send_skip("ns_skip=ppid_is_init");
    }

    // 1. 规划属性区 MountNS 任务（含 PROP_PATCH: 只修不插过滤）
    std::vector<PropMountAppJob> prop_jobs;
    if (want_prop_ns) {
        prop_jobs = plan_prop_mount_ns_jobs(&summary.prop_patch_only_skipped);
        summary.prop_requested = static_cast<uint32_t>(prop_jobs.size());
    }

    // 2. 规划 VFS 文件节点任务（严格按 4 硬件域 1:1 归属，绝不跨界泄漏）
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
    TopoMountPlan topo_plan{};

    if (want_vfs_ns) {
        vfs_jobs.reserve(24);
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
            if (g_cfg.vfs.cpu_mode != CpuSpoofMode::MINIMAL) {
                static const char *const kCpuSocNodes[] = {
                    "/sys/devices/soc0/soc_id",
                    "/sys/devices/soc0/family",
                    "/sys/devices/soc0/machine",
                };
                for (const char *p : kCpuSocNodes) add_vfs_node(p);

                int cores = resolve_configured_cpu_cores();
                if (cores > 0) {
                    topo_plan = plan_cpu_topo_overlay(cores);
                }
            }
        }

        if (g_cfg.vfs.enable_mem) {
            if (g_cfg.vfs.ram_gb > 0) {
                add_vfs_node("/proc/meminfo", LIVE_NODE_MEMINFO, g_cfg.vfs.ram_gb, 0);
            }
            add_vfs_node("/proc/ddr_info");
            add_vfs_node("/sys/devices/system/chip-info/ddr_info");
            add_vfs_node("/sys/devices/system/chip-info/ddr_type");
            add_vfs_node("/sys/devices/system/chip-info/ddr_size");
            add_vfs_node("/sys/firmware/devicetree/base/memory/ddr_device_type");
            add_vfs_node("/proc/version");
            add_vfs_node("/proc/sys/kernel/osrelease");
        }

        if (g_cfg.gl.enabled) {
            add_vfs_node("/sys/class/kgsl/kgsl-3d0/gpu_model");
        }
    }

    summary.vfs_requested = static_cast<uint32_t>(vfs_jobs.size()) + topo_plan.requested_units();
    if (summary.prop_requested == 0 && summary.vfs_requested == 0) {
        return send_skip("ns_no_jobs(po=" + std::to_string(summary.prop_patch_only_skipped) + ")");
    }

    // 3. 单次 IPC 打包下发
    uint8_t want_flag = 1;
    int32_t ppid_i32 = static_cast<int32_t>(ppid);
    uint32_t vfs_count = static_cast<uint32_t>(vfs_jobs.size());

    if (!write_full(ns_fd, &want_flag, sizeof(want_flag)) ||
        !write_full(ns_fd, &ppid_i32, sizeof(ppid_i32)) ||
        !write_prop_jobs_ipc(ns_fd, prop_jobs) ||
        !write_full(ns_fd, &vfs_count, sizeof(vfs_count))) {
        summary.diag = "ns_ipc_write_hdr_failed(errno=" + std::to_string(errno) + ")";
        return summary;
    }

    for (const auto &job : vfs_jobs) {
        if (!write_str(ns_fd, job.path) ||
            !write_str(ns_fd, job.content) ||
            !write_full(ns_fd, &job.live_kind, sizeof(job.live_kind)) ||
            !write_full(ns_fd, &job.param_a, sizeof(job.param_a)) ||
            !write_full(ns_fd, &job.param_b, sizeof(job.param_b))) {
            summary.diag = "ns_ipc_write_vfs_failed(errno=" + std::to_string(errno) + ")";
            return summary;
        }
    }

    if (!write_topo_plan_ipc(ns_fd, topo_plan)) {
        summary.diag = "ns_ipc_write_topo_failed";
        return summary;
    }

    // 4. 单次 IPC 接收统一结果
    std::vector<uint8_t> prop_results(summary.prop_requested, 0);
    std::vector<uint8_t> vfs_results(vfs_count, 0);
    uint8_t topo_flags = 0;
    uint8_t topo_pol_mounted = 0;
    uint8_t topo_core_mounted = 0;

    if ((summary.prop_requested > 0 && !read_full(ns_fd, prop_results.data(), prop_results.size())) ||
        !read_full(ns_fd, &summary.prop_patched, sizeof(summary.prop_patched)) ||
        !read_full(ns_fd, &summary.prop_inserted, sizeof(summary.prop_inserted)) ||
        (vfs_count > 0 && !read_full(ns_fd, vfs_results.data(), vfs_results.size())) ||
        !read_full(ns_fd, &topo_flags, sizeof(topo_flags)) ||
        !read_full(ns_fd, &topo_pol_mounted, sizeof(topo_pol_mounted)) ||
        !read_full(ns_fd, &topo_core_mounted, sizeof(topo_core_mounted)) ||
        !read_full(ns_fd, &summary.live_nodes, sizeof(summary.live_nodes))) {
        summary.diag = "ns_ipc_read_res_failed(errno=" + std::to_string(errno) + ")";
        return summary;
    }
    std::string comp_diag = read_str(ns_fd);

    std::string app_notes;

    // 5A. 属性区 VMA 只读 MAP_SHARED | MAP_FIXED 重映射与读回核验
    if (!prop_jobs.empty()) {
        int prop_remap_err = 0;
        summary.prop_vmas_ok = remap_and_verify_mounted_prop_vmas(
            prop_jobs, prop_results, &summary.prop_verified, &prop_remap_err);
        app_notes += " prop_remap=" + std::to_string(summary.prop_vmas_ok) + "/" +
                     std::to_string(summary.prop_requested) +
                     " po=" + std::to_string(summary.prop_patch_only_skipped);
        if (prop_remap_err != 0) {
            app_notes += " prop_err=" + std::to_string(prop_remap_err);
        }
    }

    // 5B. VFS 哨兵物理自检（以 untrusted_app 身份核验，失败绝不静默回退 PLT）
    if (summary.vfs_requested > 0) {
        size_t proc_sentinel = vfs_jobs.size();
        size_t sys_sentinel  = vfs_jobs.size();
        for (size_t i = 0; i < vfs_jobs.size(); ++i) {
            if (vfs_results[i] != 1) continue;
            const std::string &p = vfs_jobs[i].path;
            if (p.rfind("/proc/", 0) == 0) {
                if (p == "/proc/cpuinfo" || proc_sentinel == vfs_jobs.size()) proc_sentinel = i;
            } else if (p.rfind("/sys/", 0) == 0) {
                if (sys_sentinel == vfs_jobs.size()) sys_sentinel = i;
            }
        }

        bool proc_ok    = true;
        bool sys_ok     = true;
        bool cpu_dir_ok = true;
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

        if ((topo_flags & kTopoFlagCpuDir) != 0 && topo_plan.total_cores > 0) {
            std::string exp_present = (topo_plan.total_cores == 1)
                                          ? "0\n"
                                          : ("0-" + std::to_string(topo_plan.total_cores - 1u) + "\n");
            int err = 0;
            long long sz = -1;
            cpu_dir_ok = verify_vfs_sentinel_as_app("/sys/devices/system/cpu/present", exp_present.size(), &err, &sz);
            if (!cpu_dir_ok) {
                sentinel_note += " cpu_dir_fail(err=" + std::to_string(err) + ",sz=" + std::to_string(sz) + ")";
            } else if (topo_plan.has_policies()) {
                const auto &last_core = topo_plan.cores.back();
                if (last_core.policy_id >= 0) {
                    std::string last_freq_path =
                        "/sys/devices/system/cpu/cpu" + std::to_string(last_core.core_id) + "/cpufreq/cpuinfo_max_freq";
                    int ferr = 0;
                    long long fsz = -1;
                    bool freq_ok = verify_vfs_sentinel_as_app(last_freq_path, 8, &ferr, &fsz);
                    if (!freq_ok) {
                        cpu_dir_ok = false;
                        sentinel_note += " last_core_freq_fail(c=" + std::to_string(last_core.core_id) +
                                         ",err=" + std::to_string(ferr) + ",sz=" + std::to_string(fsz) + ")";
                    }
                }
            }
        } else if ((topo_flags & kTopoFlagCpufreqFallback) != 0 && topo_plan.has_policies()) {
            std::string pol_path = "/sys/devices/system/cpu/cpufreq/policy" +
                                   std::to_string(topo_plan.policies[0].policy_id) + "/cpuinfo_max_freq";
            int err = 0;
            long long sz = -1;
            cpu_dir_ok = verify_vfs_sentinel_as_app(pol_path, 8, &err, &sz);
            if (!cpu_dir_ok) {
                sentinel_note += " cpufreq_fb_fail(err=" + std::to_string(err) + ",sz=" + std::to_string(sz) + ")";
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

        if (cpu_dir_ok && topo_flags != 0) {
            register_topo_mounted_aliases(topo_plan, topo_flags, &alias_total);
            if ((topo_flags & (kTopoFlagCpuDir | kTopoFlagCpufreqFallback)) != 0) ++verified_ok;
            if ((topo_flags & kTopoFlagBusDevs) != 0) ++verified_ok;
        }

        summary.vfs_mounted = verified_ok;
        if (verified_ok > 0) {
            g_vfs_ns_mounted.store(true, std::memory_order_release);
        }

        app_notes += " vfs_verified=" + std::to_string(verified_ok) + "/" +
                     std::to_string(summary.vfs_requested) +
                     " aliases=" + std::to_string(alias_total) + sentinel_note;
    }

    summary.diag = comp_diag + app_notes;
    return summary;
}

// ============================================================================
// 统一 MountNS（Companion 侧）：
// Tier 1（主路径，GKI 5.10+）：fsopen/fsmount/open_tree 匿名零落盘构树 -> setns -> move_mount
// Tier 2 / Tier 3（自动降级）：私有 .run/<pid>_u tmpfs 或 .rt_s/<pid>_u 实体只读 bind（不 unlink）
// 生命周期托管：活体 FD 与 Tier 3 退出清理均注册到单线程 epoll + pidfd + timerfd 事件环
// ============================================================================
MountNsExecSummary companion_handle_unified_mount_ns_sync(int ns_fd, int32_t app_pid) {
    MountNsExecSummary summary{};
    uint8_t want_flag = 0;
    if (!read_full(ns_fd, &want_flag, sizeof(want_flag)) || want_flag == 0) {
        return summary;
    }

    int32_t ppid = 0;
    if (!read_full(ns_fd, &ppid, sizeof(ppid))) {
        return summary;
    }

    std::vector<PropMountCompJob> prop_jobs;
    if (!read_prop_jobs_ipc(ns_fd, &prop_jobs)) {
        return summary;
    }
    const uint32_t prop_count = static_cast<uint32_t>(prop_jobs.size());

    uint32_t vfs_count = 0;
    if (!read_full(ns_fd, &vfs_count, sizeof(vfs_count))) {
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
        j.path = read_str(ns_fd);
        j.content = read_str(ns_fd);
        if (!read_full(ns_fd, &j.live_kind, sizeof(j.live_kind)) ||
            !read_full(ns_fd, &j.param_a, sizeof(j.param_a)) ||
            !read_full(ns_fd, &j.param_b, sizeof(j.param_b))) {
            return summary;
        }
        vfs_jobs.push_back(std::move(j));
    }

    TopoMountPlan topo_plan{};
    if (!read_topo_plan_ipc(ns_fd, &topo_plan)) {
        return summary;
    }

    summary.prop_requested = prop_count;
    summary.vfs_requested  = vfs_count + topo_plan.requested_units();

    std::vector<uint8_t> prop_results(prop_count, 0);
    std::vector<uint8_t> vfs_results(vfs_count, 0);
    uint8_t topo_flags = 0;
    uint8_t topo_pol_mounted = 0;
    uint8_t topo_core_mounted = 0;

    auto send_reply = [&]() {
        if (prop_count > 0) write_full(ns_fd, prop_results.data(), prop_results.size());
        write_full(ns_fd, &summary.prop_patched, sizeof(summary.prop_patched));
        write_full(ns_fd, &summary.prop_inserted, sizeof(summary.prop_inserted));
        if (vfs_count > 0) write_full(ns_fd, vfs_results.data(), vfs_results.size());
        write_full(ns_fd, &topo_flags, sizeof(topo_flags));
        write_full(ns_fd, &topo_pol_mounted, sizeof(topo_pol_mounted));
        write_full(ns_fd, &topo_core_mounted, sizeof(topo_core_mounted));
        write_full(ns_fd, &summary.live_nodes, sizeof(summary.live_nodes));
        write_str(ns_fd, summary.diag);
    };

    char app_ns_path[64] = {0};
    if ((summary.prop_requested == 0 && summary.vfs_requested == 0) ||
        !check_target_mnt_ns_isolated(app_pid, ppid, app_ns_path, sizeof(app_ns_path))) {
        summary.diag = "ns_skip=ns_not_isolated";
        send_reply();
        return summary;
    }

    cleanup_stale_stage_dirs_throttled();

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
        summary.diag = "ns_fail=socketpair";
        send_reply();
        return summary;
    }

    const bool need_prop = (prop_count > 0);
    const bool need_vfs  = (vfs_count > 0 || topo_plan.active());

    pid_t worker = fork();
    if (worker == 0) {
        close(sp[0]);
        umask(0);
        MountNsUnifiedChildReport rep{};
        int live_fds[kMaxLiveUpdateNodes];
        for (uint32_t i = 0; i < kMaxLiveUpdateNodes; ++i) live_fds[i] = -1;

        LiveFdCollector live_collector{
            live_fds,
            rep.live_kinds,
            rep.live_param_a,
            rep.live_param_b,
            &rep.live_count,
            kMaxLiveUpdateNodes,
        };

        int ns_fd_proc = open(app_ns_path, O_RDONLY | O_CLOEXEC);
        if (ns_fd_proc < 0) {
            rep.fail_stage = 1;
            rep.last_errno = errno;
        } else {
            char t1_anchor[64] = {0};
            uint8_t t1_mode = try_prepare_tier1_anon_stage(
                t1_anchor, sizeof(t1_anchor), &rep.t1_fail_stage, &rep.t1_errno);

            std::vector<DetachedPropMount> detached_props;
            std::vector<DetachedVfsMount> detached_vfs;
            DetachedTopoMounts detached_topo{};

            if (t1_mode != STAGE_MODE_NONE) {
                const bool t1_force_ctx = is_force_ctx_stage_mode(t1_mode);

                if (need_prop) {
                    stage_prop_mounts_detached_in_worker(
                        t1_anchor, t1_force_ctx, prop_jobs, &detached_props, &rep.t1_errno);
                }

                if (need_vfs) {
                    detached_vfs.reserve(vfs_count);
                    for (uint32_t i = 0; i < vfs_count; ++i) {
                        const char *tgt = v_paths[i];
                        if (!tgt || tgt[0] != '/') continue;
                        bool is_proc = (std::strncmp(tgt, "/proc/", 6) == 0);
                        bool is_sys  = (std::strncmp(tgt, "/sys/", 5) == 0);
                        if (!is_proc && !is_sys) continue;
                        if (access(tgt, F_OK) != 0) continue;

                        char src_path[128];
                        std::snprintf(src_path, sizeof(src_path), "%s/v%u", t1_anchor, i);
                        int sfd = open(src_path, O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC, 0444);
                        if (sfd < 0) continue;

                        size_t written = 0;
                        while (written < v_lens[i]) {
                            ssize_t n = write(sfd, v_datas[i] + written, v_lens[i] - written);
                            if (n <= 0) break;
                            written += static_cast<size_t>(n);
                        }

                        int tree_fd = -1;
                        bool ro_pre = false;
                        if (written == v_lens[i] &&
                            apply_vfs_readable_selinux_label(src_path, t1_force_ctx) &&
                            chmod(src_path, 0444) == 0 &&
                            open_tree_clone_ro(src_path, &tree_fd, &ro_pre, &rep.t1_errno)) {
                            DetachedVfsMount dv{};
                            dv.job_idx = i;
                            dv.tgt_path = tgt;
                            dv.is_proc = is_proc;
                            dv.tree_fd = tree_fd;
                            dv.ro_preapplied = ro_pre;
                            if (v_live[i] != LIVE_NODE_NONE) {
                                dv.live_fd = sfd;
                                dv.live_kind = v_live[i];
                                dv.param_a = v_pa[i];
                                dv.param_b = v_pb[i];
                                sfd = -1;
                            }
                            detached_vfs.push_back(dv);
                        }
                        if (sfd >= 0) close(sfd);
                    }

                    if (topo_plan.active()) {
                        stage_cpu_topo_detached_in_worker(
                            t1_anchor, topo_plan, t1_force_ctx, &detached_topo, &rep.t1_errno);
                    }
                }

                umount2(t1_anchor, MNT_DETACH);
            }

            if (syscall(__NR_setns, ns_fd_proc, CLONE_NEWNS) != 0) {
                rep.fail_stage = 2;
                rep.last_errno = errno;
                close(ns_fd_proc);
                close_detached_prop_mounts(detached_props);
                close_detached_vfs_mounts(detached_vfs);
                close_detached_cpu_topo(detached_topo);
            } else {
                close(ns_fd_proc);
                bool root_slave = (mount(nullptr, "/", nullptr, MS_REC | MS_SLAVE, nullptr) == 0);

                bool prop_dir_priv = false;
                if (need_prop) {
                    bool dev_priv = (mount(nullptr, "/dev", nullptr, MS_REC | MS_PRIVATE, nullptr) == 0);
                    prop_dir_priv = (mount(nullptr, "/dev/__properties__", nullptr, MS_REC | MS_PRIVATE, nullptr) == 0) ||
                                    (mount(nullptr, "/__properties__", nullptr, MS_REC | MS_PRIVATE, nullptr) == 0) ||
                                    dev_priv;
                }

                bool proc_priv = false;
                bool sys_priv  = false;
                if (need_vfs) {
                    proc_priv = (mount(nullptr, "/proc", nullptr, MS_REC | MS_PRIVATE, nullptr) == 0);
                    sys_priv  = (mount(nullptr, "/sys", nullptr, MS_REC | MS_PRIVATE, nullptr) == 0);
                }

                bool any_priv_ok = (need_prop && prop_dir_priv) || (need_vfs && (proc_priv || sys_priv));
                if (!any_priv_ok) {
                    rep.fail_stage = 3;
                    rep.last_errno = errno;
                    close_detached_prop_mounts(detached_props);
                    close_detached_vfs_mounts(detached_vfs);
                    close_detached_cpu_topo(detached_topo);
                } else {
                    uint32_t t1_attached = 0;

                    if (t1_mode != STAGE_MODE_NONE) {
                        if (need_prop && prop_dir_priv) {
                            t1_attached += attach_detached_prop_mounts_in_worker(
                                detached_props,
                                rep.prop_results,
                                &rep.prop_patched,
                                &rep.prop_inserted,
                                &rep.t1_errno
                            );
                        } else {
                            close_detached_prop_mounts(detached_props);
                        }

                        if (need_vfs && (proc_priv || sys_priv)) {
                            for (auto &dv : detached_vfs) {
                                bool can_attach = (dv.is_proc && proc_priv) || (!dv.is_proc && sys_priv);
                                bool ok = can_attach &&
                                          attach_detached_mount_ro(
                                              dv.tree_fd, dv.tgt_path, dv.ro_preapplied, &rep.t1_errno);
                                close(dv.tree_fd);
                                dv.tree_fd = -1;

                                if (ok) {
                                    rep.vfs_results[dv.job_idx] = 1;
                                    ++t1_attached;
                                    if (dv.live_fd >= 0) {
                                        if (!live_collector.try_push(dv.live_fd, dv.live_kind, dv.param_a, dv.param_b)) {
                                            close(dv.live_fd);
                                        }
                                        dv.live_fd = -1;
                                    }
                                } else if (dv.live_fd >= 0) {
                                    close(dv.live_fd);
                                    dv.live_fd = -1;
                                }
                            }
                            detached_vfs.clear();

                            if (sys_priv && topo_plan.active() && detached_topo.has_any_tree()) {
                                TopoMountResult tres = attach_detached_cpu_topo_in_worker(
                                    detached_topo, &live_collector, &rep.t1_errno);
                                rep.topo_flags          = tres.flags;
                                rep.topo_policy_mounted = tres.policies_mounted;
                                rep.topo_core_mounted   = tres.cores_mounted;
                                if (tres.any_mounted()) ++t1_attached;
                            } else {
                                close_detached_cpu_topo(detached_topo);
                            }
                        } else {
                            close_detached_vfs_mounts(detached_vfs);
                            close_detached_cpu_topo(detached_topo);
                        }

                        if (t1_attached > 0) {
                            rep.mode = t1_mode;
                        } else if (rep.t1_fail_stage == 0) {
                            rep.t1_fail_stage = 6;
                        }
                    }

                    if (rep.mode == STAGE_MODE_NONE) {
                        char pid_stage_dir[160] = {0};
                        bool need_umount = false;
                        rep.mode = prepare_fallback_stage_dir_in_worker(
                            app_pid,
                            root_slave,
                            pid_stage_dir,
                            sizeof(pid_stage_dir),
                            &need_umount,
                            &rep.fail_stage,
                            &rep.last_errno
                        );

                        if (rep.mode != STAGE_MODE_NONE) {
                            const bool is_force_ctx = is_force_ctx_stage_mode(rep.mode);
                            const bool allow_live   = is_tmpfs_stage_mode(rep.mode);
                            uint32_t fb_mounted     = 0;

                            if (need_prop && prop_dir_priv) {
                                execute_prop_mounts_in_worker(
                                    pid_stage_dir,
                                    rep.mode,
                                    is_force_ctx,
                                    prop_jobs,
                                    rep.prop_results,
                                    &rep.prop_patched,
                                    &rep.prop_inserted,
                                    &rep.last_errno
                                );
                                for (uint32_t i = 0; i < prop_count; ++i) {
                                    if (rep.prop_results[i] == 1) ++fb_mounted;
                                }
                            }

                            if (need_vfs && (proc_priv || sys_priv)) {
                                for (uint32_t i = 0; i < vfs_count; ++i) {
                                    const char *tgt = v_paths[i];
                                    if (!tgt || tgt[0] != '/') continue;
                                    bool is_proc = (std::strncmp(tgt, "/proc/", 6) == 0);
                                    bool is_sys  = (std::strncmp(tgt, "/sys/", 5) == 0);
                                    if ((is_proc && !proc_priv) || (is_sys && !sys_priv) || (!is_proc && !is_sys)) {
                                        continue;
                                    }
                                    if (access(tgt, F_OK) != 0) continue;

                                    char src_path[200];
                                    std::snprintf(src_path, sizeof(src_path), "%s/v%u", pid_stage_dir, i);
                                    int sfd = open(src_path, O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC, 0444);
                                    if (sfd < 0) continue;

                                    size_t written = 0;
                                    while (written < v_lens[i]) {
                                        ssize_t n = write(sfd, v_datas[i] + written, v_lens[i] - written);
                                        if (n <= 0) break;
                                        written += static_cast<size_t>(n);
                                    }

                                    bool mounted_ok = false;
                                    bool keep_live_fd = false;
                                    if (written == v_lens[i] &&
                                        apply_vfs_readable_selinux_label(src_path, is_force_ctx)) {
                                        chmod(src_path, 0444);
                                        if (mount(src_path, tgt, nullptr, MS_BIND, nullptr) == 0) {
                                            mount(nullptr, tgt, nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
                                            rep.vfs_results[i] = 1;
                                            mounted_ok = true;
                                            ++fb_mounted;
                                            if (allow_live && v_live[i] != LIVE_NODE_NONE) {
                                                keep_live_fd = live_collector.try_push(sfd, v_live[i], v_pa[i], v_pb[i]);
                                            }
                                        } else {
                                            rep.last_errno = errno;
                                        }
                                    }

                                    if (!keep_live_fd) close(sfd);
                                    if (!mounted_ok && rep.mode == STAGE_MODE_DATA_XATTR) {
                                        unlink(src_path);
                                    }
                                }

                                if (sys_priv && allow_live && topo_plan.active()) {
                                    TopoMountResult tres = apply_cpu_topo_overlay_in_worker(
                                        pid_stage_dir, topo_plan, is_force_ctx, &live_collector);
                                    rep.topo_flags          = tres.flags;
                                    rep.topo_policy_mounted = tres.policies_mounted;
                                    rep.topo_core_mounted   = tres.cores_mounted;
                                    if (tres.any_mounted()) ++fb_mounted;
                                }
                            }

                            if (need_umount) {
                                umount2(pid_stage_dir, MNT_DETACH);
                                rmdir(pid_stage_dir);
                            } else if (fb_mounted == 0 && pid_stage_dir[0] != '\0') {
                                rmdir(pid_stage_dir);
                            }
                        }
                    }
                }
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
    MountNsUnifiedChildReport rep{};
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

    for (uint32_t i = 0; i < prop_count; ++i) {
        prop_results[i] = rep.prop_results[i];
        if (prop_results[i] == 1) ++summary.prop_vmas_ok;
    }
    summary.prop_patched  = rep.prop_patched;
    summary.prop_inserted = rep.prop_inserted;

    for (uint32_t i = 0; i < vfs_count; ++i) {
        vfs_results[i] = rep.vfs_results[i];
        if (vfs_results[i] == 1) ++summary.vfs_mounted;
    }
    topo_flags        = rep.topo_flags;
    topo_pol_mounted  = rep.topo_policy_mounted;
    topo_core_mounted = rep.topo_core_mounted;
    if ((topo_flags & (kTopoFlagCpuDir | kTopoFlagCpufreqFallback)) != 0) {
        ++summary.vfs_mounted;
    }
    if ((topo_flags & kTopoFlagBusDevs) != 0) {
        ++summary.vfs_mounted;
    }

    std::vector<LiveVfsItem> live_items;
    if (recv_fd_cnt > 0 && rep.live_count > 0) {
        uint32_t usable = recv_fd_cnt < rep.live_count ? recv_fd_cnt : rep.live_count;
        live_items.reserve(usable);
        for (uint32_t i = 0; i < usable; ++i) {
            live_items.push_back({recv_fds[i], rep.live_kinds[i], rep.live_param_a[i], rep.live_param_b[i]});
            recv_fds[i] = -1;
        }
        for (uint32_t i = usable; i < recv_fd_cnt; ++i) {
            if (recv_fds[i] >= 0) close(recv_fds[i]);
        }
    } else {
        for (uint32_t i = 0; i < recv_fd_cnt; ++i) {
            if (recv_fds[i] >= 0) close(recv_fds[i]);
        }
    }

    std::string tier3_cleanup_dir;
    if (rep.mode == STAGE_MODE_DATA_XATTR && (summary.prop_vmas_ok > 0 || summary.vfs_mounted > 0)) {
        char t3_buf[160];
        std::snprintf(t3_buf, sizeof(t3_buf), "%s/%d_u", TIER3_STAGE_ROOT, app_pid);
        tier3_cleanup_dir = t3_buf;
    }

    if (!live_items.empty() || !tier3_cleanup_dir.empty()) {
        summary.live_nodes = register_companion_mount_session(
            app_pid, std::move(live_items), tier3_cleanup_dir);
    }

    const char *mode_name = stage_mode_to_str(rep.mode);
    char fb_part[48] = {0};
    if (!is_tier1_anon_mode(rep.mode) && rep.t1_fail_stage != 0) {
        std::snprintf(fb_part, sizeof(fb_part), " t1_fb=%u:%d",
                      static_cast<unsigned>(rep.t1_fail_stage), rep.t1_errno);
    }

    char diag_buf[360];
    if (summary.prop_vmas_ok > 0 || summary.vfs_mounted > 0) {
        char topo_part[64] = {0};
        if ((topo_flags & kTopoFlagCpuDir) != 0) {
            std::snprintf(topo_part, sizeof(topo_part), " cpu_dir=%uc/%up%s",
                          static_cast<unsigned>(topo_core_mounted),
                          static_cast<unsigned>(topo_pol_mounted),
                          (topo_flags & kTopoFlagBusDevs) ? "+bus" : "");
        } else if ((topo_flags & kTopoFlagCpufreqFallback) != 0) {
            std::snprintf(topo_part, sizeof(topo_part), " cpufreq_fb=%up",
                          static_cast<unsigned>(topo_pol_mounted));
        }
        std::snprintf(diag_buf, sizeof(diag_buf),
                      "unified_ns=%s prop=%u/%u(p:%u,+%u) vfs=%u/%u%s live=%u%s",
                      mode_name,
                      summary.prop_vmas_ok, prop_count,
                      summary.prop_patched, summary.prop_inserted,
                      summary.vfs_mounted, summary.vfs_requested,
                      topo_part, summary.live_nodes, fb_part);
    } else {
        std::snprintf(diag_buf, sizeof(diag_buf),
                      "unified_ns_fail stage=%u mode=%s errno=%d%s",
                      static_cast<unsigned>(rep.fail_stage), mode_name, rep.last_errno, fb_part);
    }
    summary.diag = diag_buf;

    send_reply();
    return summary;
}

} // namespace mirage
