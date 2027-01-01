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
#include <pthread.h>
#include <sched.h>
#include <string>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>
#include "core/blackbox.hpp"
#include "core/config.hpp"
#include "vfs/cpu_topology.hpp"
#include "vfs/io_hooks.hpp"
#include "vfs/mount_ns_common.hpp"
#include "vfs/mount_ns_topo.hpp"
#include "vfs/vfs_common.hpp"

namespace mirage {

namespace {

struct CompVfsJob {
    std::string path;
    std::string content;
    uint8_t live_kind = LIVE_NODE_NONE;
    int32_t param_a   = 0;
    int32_t param_b   = 0;
};

struct MountNsUnifiedChildReport {
    uint8_t mode;       // STAGE_MODE_* (1/2=Tier1 匿名零落盘, 3/4=Tier2 私有tmpfs, 5=Tier3 去特征实体)
    uint8_t fail_stage; // 0=ok, 1=open_ns/unshare_fs, 2=setns/not_isolated, 3=root_slave, 4=stage_label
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

struct UnifiedMountWorkerArgs {
    int32_t app_pid = 0;
    int32_t ppid    = 0;
    bool need_prop  = false;
    bool need_vfs   = false;
    const std::vector<PropMountCompJob> *prop_jobs = nullptr;
    const std::vector<CompVfsJob> *vfs_jobs        = nullptr;
    const TopoMountPlan *topo_plan                 = nullptr;

    MountNsUnifiedChildReport rep{};
    std::vector<LiveVfsItem> live_items;
};

struct MountInfoEntry {
    int mount_id = 0;
    std::string root;
    std::string mount_point;
    std::string opts;
    std::string fstype;
};

struct CpuTopoSnapshot {
    int cpuinfo_cores = 0;
    std::string present;
    std::string online;
    std::string pol0_max;
};

std::string read_small_text_trimmed(const char *path) {
    FILE *fp = orig_fopen ? orig_fopen(path, "r") : std::fopen(path, "r");
    if (!fp) return "-";
    char buf[128] = {0};
    std::string out = "-";
    if (std::fgets(buf, sizeof(buf), fp)) {
        out = buf;
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) {
            out.pop_back();
        }
        if (out.empty()) out = "-";
    }
    if (orig_fclose) orig_fclose(fp); else std::fclose(fp);
    return out;
}

CpuTopoSnapshot capture_cpu_topo_snapshot() {
    CpuTopoSnapshot snap{};
    if (!blackbox_is_attached()) return snap;

    FILE *fp = orig_fopen ? orig_fopen("/proc/cpuinfo", "r") : std::fopen("/proc/cpuinfo", "r");
    if (fp) {
        char line[256];
        while (std::fgets(line, sizeof(line), fp)) {
            if (std::strncmp(line, "processor", 9) == 0 &&
                (line[9] == ':' || line[9] == ' ' || line[9] == '\t')) {
                ++snap.cpuinfo_cores;
            }
        }
        if (orig_fclose) orig_fclose(fp); else std::fclose(fp);
    }
    snap.present  = read_small_text_trimmed("/sys/devices/system/cpu/present");
    snap.online   = read_small_text_trimmed("/sys/devices/system/cpu/online");
    snap.pol0_max = read_small_text_trimmed("/sys/devices/system/cpu/cpufreq/policy0/cpuinfo_max_freq");
    return snap;
}

std::unordered_map<int, MountInfoEntry> capture_self_mountinfo() {
    std::unordered_map<int, MountInfoEntry> out;
    if (!blackbox_is_attached()) return out;

    FILE *fp = orig_fopen ? orig_fopen("/proc/self/mountinfo", "r") : std::fopen("/proc/self/mountinfo", "r");
    if (!fp) return out;

    out.reserve(128);
    char line[1024];
    while (std::fgets(line, sizeof(line), fp)) {
        int mid = 0, pid = 0;
        char dev_s[32] = {0};
        char root_s[256] = {0};
        char mp_s[256] = {0};
        char opts_s[128] = {0};
        if (std::sscanf(line, "%d %d %31s %255s %255s %127s",
                        &mid, &pid, dev_s, root_s, mp_s, opts_s) < 6) {
            continue;
        }
        std::string fstype;
        const char *sep = std::strstr(line, " - ");
        if (sep) {
            char fs_s[64] = {0};
            if (std::sscanf(sep + 3, "%63s", fs_s) == 1) {
                fstype = fs_s;
            }
        }
        out[mid] = {mid, root_s, mp_s, opts_s, std::move(fstype)};
    }
    if (orig_fclose) orig_fclose(fp); else std::fclose(fp);
    return out;
}

void emit_mountinfo_and_topo_diff(
    const std::unordered_map<int, MountInfoEntry> &pre_mounts,
    bool has_cpu_snap,
    const CpuTopoSnapshot &pre_cpu) {
    if (!blackbox_is_attached()) return;

    auto post_mounts = capture_self_mountinfo();
    uint32_t added_total = 0;
    uint32_t added_prop  = 0;
    uint32_t added_proc  = 0;
    uint32_t added_sys   = 0;
    uint32_t deleted_warn = 0;
    uint32_t logged_lines = 0;
    constexpr uint32_t kMaxLoggedMounts = 64;

    for (const auto &kv : post_mounts) {
        const auto &m = kv.second;
        auto pit = pre_mounts.find(kv.first);
        if (pit != pre_mounts.end() &&
            pit->second.mount_point == m.mount_point &&
            pit->second.root == m.root) {
            continue;
        }

        ++added_total;
        if (m.mount_point.find("/__properties__/") != std::string::npos) ++added_prop;
        else if (m.mount_point.rfind("/proc/", 0) == 0) ++added_proc;
        else if (m.mount_point.rfind("/sys/", 0) == 0) ++added_sys;

        bool has_deleted = (m.root.find("(deleted)") != std::string::npos) ||
                           (m.mount_point.find("(deleted)") != std::string::npos);
        if (has_deleted) ++deleted_warn;

        if (has_deleted || logged_lines < kMaxLoggedMounts) {
            ++logged_lines;
            char dbuf[112];
            std::snprintf(dbuf, sizeof(dbuf), "fs=%s root=%s opts=%s%s",
                          m.fstype.c_str(), m.root.c_str(), m.opts.c_str(),
                          has_deleted ? " [DELETED_EXPOSED]" : "");
            blackbox_write_record(
                has_deleted ? TraceLevel::WARN : TraceLevel::DEBUG,
                TraceDomain::DIFF, TraceKind::DIFF_MOUNT,
                "mountinfo_add", m.mount_point.c_str(), dbuf, 0, m.mount_id);
        }
    }

    char sum_buf[112];
    std::snprintf(sum_buf, sizeof(sum_buf),
                  "added=%u(prop=%u,proc=%u,sys=%u) deleted_warn=%u",
                  added_total, added_prop, added_proc, added_sys, deleted_warn);
    blackbox_write_record(
        deleted_warn > 0 ? TraceLevel::WARN : TraceLevel::INFO,
        TraceDomain::DIFF, TraceKind::DIFF_MOUNT,
        "mountinfo_diff", "/proc/self/mountinfo", sum_buf, 0, added_total);

    if (has_cpu_snap) {
        CpuTopoSnapshot post_cpu = capture_cpu_topo_snapshot();
        char tbuf[112];
        std::snprintf(tbuf, sizeof(tbuf),
                      "cores:%d->%d present:%s->%s pol0_max:%s->%s",
                      pre_cpu.cpuinfo_cores, post_cpu.cpuinfo_cores,
                      pre_cpu.present.c_str(), post_cpu.present.c_str(),
                      pre_cpu.pol0_max.c_str(), post_cpu.pol0_max.c_str());
        blackbox_write_record(
            TraceLevel::INFO, TraceDomain::DIFF, TraceKind::DIFF_MOUNT,
            "cpu_topo_diff", "/sys/devices/system/cpu", tbuf, 0, post_cpu.cpuinfo_cores);
    }
}

void close_detached_vfs_mounts(std::vector<DetachedVfsMount> &list) noexcept {
    for (auto &dv : list) {
        if (dv.tree_fd >= 0) { close(dv.tree_fd); dv.tree_fd = -1; }
        if (dv.live_fd >= 0) { close(dv.live_fd); dv.live_fd = -1; }
    }
    list.clear();
}

// 短生命周期隔离 Worker 线程（替代多线程 fork()，根除堆分配器锁死锁）：
// 入口第一时间 unshare(CLONE_FS) 使 current->fs->users == 1，随后 unshare(CLONE_NEWNS) / setns(CLONE_NEWNS)
// 仅作用于本线程私有 nsproxy，线程退出后内核自动释放，绝不污染 Companion 宿主机命名空间或 umask
void *unified_mount_ns_worker_thread(void *arg) {
    auto *w = static_cast<UnifiedMountWorkerArgs *>(arg);
    if (!w || w->app_pid <= 1 || !w->prop_jobs || !w->vfs_jobs || !w->topo_plan) {
        return nullptr;
    }

    auto &rep = w->rep;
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

    if (unshare(CLONE_FS) != 0) {
        rep.fail_stage = 1;
        rep.last_errno = errno;
        return nullptr;
    }
    umask(0);

    bool ns_is_pidfd = false;
    int ns_handle = open_target_mnt_ns_handle(w->app_pid, &ns_is_pidfd, &rep.last_errno);
    if (ns_handle < 0) {
        rep.fail_stage = 1;
        return nullptr;
    }

    const auto &prop_jobs = *w->prop_jobs;
    const auto &vfs_jobs  = *w->vfs_jobs;
    const auto &topo_plan = *w->topo_plan;
    const uint32_t prop_count = static_cast<uint32_t>(prop_jobs.size());
    const uint32_t vfs_count  = static_cast<uint32_t>(vfs_jobs.size());

    char t1_anchor[64] = {0};
    uint8_t t1_mode = try_prepare_tier1_anon_stage(
        t1_anchor, sizeof(t1_anchor), &rep.t1_fail_stage, &rep.t1_errno);

    std::vector<DetachedPropMount> detached_props;
    std::vector<DetachedVfsMount> detached_vfs;
    DetachedTopoMounts detached_topo{};

    if (t1_mode != STAGE_MODE_NONE) {
        const bool t1_force_ctx = is_force_ctx_stage_mode(t1_mode);

        if (w->need_prop) {
            stage_prop_mounts_detached_in_worker(
                t1_anchor, t1_force_ctx, prop_jobs, &detached_props, &rep.t1_errno);
        }

        if (w->need_vfs) {
            detached_vfs.reserve(vfs_count);
            for (uint32_t i = 0; i < vfs_count; ++i) {
                const char *tgt = vfs_jobs[i].path.c_str();
                if (!is_safe_vfs_mount_target(tgt)) continue;
                struct stat tst{};
                if (lstat(tgt, &tst) != 0 || !S_ISREG(tst.st_mode)) continue;
                bool is_proc = (std::strncmp(tgt, "/proc/", 6) == 0);

                char src_path[128];
                std::snprintf(src_path, sizeof(src_path), "%s/v%u", t1_anchor, i);
                int sfd = open(src_path, O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0444);
                if (sfd < 0) continue;

                const auto &content = vfs_jobs[i].content;
                size_t written = 0;
                while (written < content.size()) {
                    ssize_t n = write(sfd, content.data() + written, content.size() - written);
                    if (n <= 0) break;
                    written += static_cast<size_t>(n);
                }

                int tree_fd = -1;
                bool ro_pre = false;
                if (written == content.size() &&
                    apply_vfs_readable_selinux_label(src_path, t1_force_ctx) &&
                    chmod(src_path, 0444) == 0 &&
                    open_tree_clone_ro(src_path, &tree_fd, &ro_pre, &rep.t1_errno)) {
                    DetachedVfsMount dv{};
                    dv.job_idx = i;
                    dv.tgt_path = tgt;
                    dv.is_proc = is_proc;
                    dv.tree_fd = tree_fd;
                    dv.ro_preapplied = ro_pre;
                    if (vfs_jobs[i].live_kind != LIVE_NODE_NONE) {
                        dv.live_fd = sfd;
                        dv.live_kind = vfs_jobs[i].live_kind;
                        dv.param_a = vfs_jobs[i].param_a;
                        dv.param_b = vfs_jobs[i].param_b;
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

    if (!enter_and_verify_target_mnt_ns(
            w->app_pid, w->ppid, ns_handle, ns_is_pidfd, &rep.fail_stage, &rep.last_errno)) {
        close(ns_handle);
        close_detached_prop_mounts(detached_props);
        close_detached_vfs_mounts(detached_vfs);
        close_detached_cpu_topo(detached_topo);
        return nullptr;
    }
    close(ns_handle);

    // 仅对根目录执行 MS_REC | MS_SLAVE：既阻止挂载向宿主机/Zygote 反向传播，
    // 又完整保留 /dev、/proc、/sys 及其子挂载点的 master:<id> 传播标记（避免 peer group gap）
    bool root_slave = (mount(nullptr, "/", nullptr, MS_REC | MS_SLAVE, nullptr) == 0);
    if (!root_slave) {
        rep.fail_stage = 3;
        rep.last_errno = errno;
        close_detached_prop_mounts(detached_props);
        close_detached_vfs_mounts(detached_vfs);
        close_detached_cpu_topo(detached_topo);
        return nullptr;
    }

    uint32_t t1_attached = 0;

    if (t1_mode != STAGE_MODE_NONE) {
        if (w->need_prop) {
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

        if (w->need_vfs) {
            for (auto &dv : detached_vfs) {
                bool can_attach = is_safe_vfs_mount_target(dv.tgt_path);
                struct stat tst{};
                bool ok = can_attach &&
                          lstat(dv.tgt_path, &tst) == 0 &&
                          S_ISREG(tst.st_mode) &&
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

            if (topo_plan.active() && detached_topo.has_any_tree()) {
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
            w->app_pid,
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

            if (w->need_prop) {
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

            if (w->need_vfs) {
                for (uint32_t i = 0; i < vfs_count; ++i) {
                    const char *tgt = vfs_jobs[i].path.c_str();
                    if (!is_safe_vfs_mount_target(tgt)) continue;
                    bool is_proc = (std::strncmp(tgt, "/proc/", 6) == 0);
                    bool is_sys  = (std::strncmp(tgt, "/sys/", 5) == 0);
                    if (!is_proc && !is_sys) {
                        continue;
                    }
                    struct stat tst{};
                    if (lstat(tgt, &tst) != 0 || !S_ISREG(tst.st_mode)) continue;

                    char src_path[200];
                    std::snprintf(src_path, sizeof(src_path), "%s/v%u", pid_stage_dir, i);
                    int sfd = open(src_path, O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0444);
                    if (sfd < 0) continue;

                    const auto &content = vfs_jobs[i].content;
                    size_t written = 0;
                    while (written < content.size()) {
                        ssize_t n = write(sfd, content.data() + written, content.size() - written);
                        if (n <= 0) break;
                        written += static_cast<size_t>(n);
                    }

                    bool mounted_ok = false;
                    bool keep_live_fd = false;
                    if (written == content.size() &&
                        apply_vfs_readable_selinux_label(src_path, is_force_ctx)) {
                        chmod(src_path, 0444);
                        if (mount(src_path, tgt, nullptr, MS_BIND, nullptr) == 0) {
                            mount(nullptr, tgt, nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
                            rep.vfs_results[i] = 1;
                            mounted_ok = true;
                            ++fb_mounted;
                            if (allow_live && vfs_jobs[i].live_kind != LIVE_NODE_NONE) {
                                keep_live_fd = live_collector.try_push(
                                    sfd, vfs_jobs[i].live_kind, vfs_jobs[i].param_a, vfs_jobs[i].param_b);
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

                if (allow_live && topo_plan.active()) {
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

    w->live_items.reserve(rep.live_count);
    for (uint8_t i = 0; i < rep.live_count; ++i) {
        if (live_fds[i] >= 0) {
            w->live_items.push_back({live_fds[i], rep.live_kinds[i], rep.live_param_a[i], rep.live_param_b[i]});
            live_fds[i] = -1;
        }
    }
    return nullptr;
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
// 统一 MountNS（App 侧，postAppSpecialize）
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

    // 2. 规划 VFS 文件节点任务（严格仅服务 CPU / 内存与内核域，绝不越界挂载 GPU sysfs）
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
            if (!is_safe_vfs_mount_target(canonical.c_str())) {
                return;
            }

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
    }

    summary.vfs_requested = static_cast<uint32_t>(vfs_jobs.size()) + topo_plan.requested_units();
    if (summary.prop_requested == 0 && summary.vfs_requested == 0) {
        return send_skip("ns_no_jobs(po=" + std::to_string(summary.prop_patch_only_skipped) + ")");
    }

    // 仅在探针模式下读取 /proc/self/mountinfo，正常模式避免提前实例化 mountinfo procfs inode
    const bool track_mountinfo = g_cfg.probe.enabled && blackbox_is_attached();
    std::unordered_map<int, MountInfoEntry> pre_mounts;
    if (track_mountinfo) {
        pre_mounts = capture_self_mountinfo();
    }
    const bool track_cpu_snap = want_vfs_ns && g_cfg.vfs.enable_cpu;
    CpuTopoSnapshot pre_cpu = track_cpu_snap ? capture_cpu_topo_snapshot() : CpuTopoSnapshot{};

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

    if (comp_diag.find("t1_fb=") != std::string::npos) {
        blackbox_write_record(
            TraceLevel::FALLBACK, TraceDomain::MOUNT_NS, TraceKind::SPAN_FALLBACK,
            "mount_ns_tier", "tier1", comp_diag.c_str(), 0, 0);
    }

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
                blackbox_write_record(
                    TraceLevel::WARN, TraceDomain::VFS, TraceKind::EVENT,
                    "sentinel_fail", vfs_jobs[proc_sentinel].path.c_str(), sentinel_note.c_str(), err, sz);
            }
        }
        if (sys_sentinel < vfs_jobs.size()) {
            int err = 0;
            long long sz = -1;
            sys_ok = verify_vfs_sentinel_as_app(vfs_jobs[sys_sentinel].path, vfs_jobs[sys_sentinel].content.size(), &err, &sz);
            if (!sys_ok) {
                sentinel_note += " sys_fail(err=" + std::to_string(err) + ",sz=" + std::to_string(sz) + ")";
                blackbox_write_record(
                    TraceLevel::WARN, TraceDomain::VFS, TraceKind::EVENT,
                    "sentinel_fail", vfs_jobs[sys_sentinel].path.c_str(), sentinel_note.c_str(), err, sz);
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
                blackbox_write_record(
                    TraceLevel::WARN, TraceDomain::TOPO, TraceKind::EVENT,
                    "sentinel_fail", "/sys/devices/system/cpu/present", sentinel_note.c_str(), err, sz);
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
                        blackbox_write_record(
                            TraceLevel::WARN, TraceDomain::TOPO, TraceKind::EVENT,
                            "sentinel_fail", last_freq_path.c_str(), sentinel_note.c_str(), ferr, fsz);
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
                blackbox_write_record(
                    TraceLevel::WARN, TraceDomain::TOPO, TraceKind::EVENT,
                    "sentinel_fail", pol_path.c_str(), sentinel_note.c_str(), err, sz);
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

    // 探针模式输出 /proc/self/mountinfo 物理 Diff；正常模式基于 IPC 回传结果汇总，零触碰 mountinfo
    if (track_mountinfo) {
        emit_mountinfo_and_topo_diff(pre_mounts, track_cpu_snap, pre_cpu);
    } else if (blackbox_is_attached()) {
        uint32_t proc_cnt = 0;
        uint32_t sys_cnt  = 0;
        for (size_t i = 0; i < vfs_jobs.size(); ++i) {
            if (vfs_results[i] != 1) continue;
            if (vfs_jobs[i].path.rfind("/proc/", 0) == 0) ++proc_cnt;
            else if (vfs_jobs[i].path.rfind("/sys/", 0) == 0) ++sys_cnt;
        }
        if ((topo_flags & (kTopoFlagCpuDir | kTopoFlagCpufreqFallback)) != 0) ++sys_cnt;
        if ((topo_flags & kTopoFlagBusDevs) != 0) ++sys_cnt;
        uint32_t total_added = summary.prop_vmas_ok + proc_cnt + sys_cnt;
        char sum_buf[112];
        std::snprintf(sum_buf, sizeof(sum_buf),
                      "added=%u(prop=%u,proc=%u,sys=%u) mode=ipc_summary",
                      total_added, summary.prop_vmas_ok, proc_cnt, sys_cnt);
        blackbox_write_record(
            TraceLevel::INFO, TraceDomain::DIFF, TraceKind::DIFF_MOUNT,
            "mountinfo_diff", "ipc_summary", sum_buf, 0, total_added);

        if (track_cpu_snap) {
            CpuTopoSnapshot post_cpu = capture_cpu_topo_snapshot();
            char tbuf[112];
            std::snprintf(tbuf, sizeof(tbuf),
                          "cores:%d->%d present:%s->%s pol0_max:%s->%s",
                          pre_cpu.cpuinfo_cores, post_cpu.cpuinfo_cores,
                          pre_cpu.present.c_str(), post_cpu.present.c_str(),
                          pre_cpu.pol0_max.c_str(), post_cpu.pol0_max.c_str());
            blackbox_write_record(
                TraceLevel::INFO, TraceDomain::DIFF, TraceKind::DIFF_MOUNT,
                "cpu_topo_diff", "/sys/devices/system/cpu", tbuf, 0, post_cpu.cpuinfo_cores);
        }
    }

    summary.diag = comp_diag + app_notes;
    return summary;
}

// ============================================================================
// 统一 MountNS（Companion 侧）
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

    if (summary.prop_requested == 0 && summary.vfs_requested == 0) {
        summary.diag = "ns_skip=no_jobs";
        send_reply();
        return summary;
    }

    cleanup_stale_stage_dirs_throttled();

    UnifiedMountWorkerArgs wargs{};
    wargs.app_pid   = app_pid;
    wargs.ppid      = ppid;
    wargs.need_prop = (prop_count > 0);
    wargs.need_vfs  = (vfs_count > 0 || topo_plan.active());
    wargs.prop_jobs = &prop_jobs;
    wargs.vfs_jobs  = &vfs_jobs;
    wargs.topo_plan = &topo_plan;

    pthread_t wtid;
    int perr = pthread_create(&wtid, nullptr, unified_mount_ns_worker_thread, &wargs);
    if (perr == 0) {
        pthread_join(wtid, nullptr);
    } else {
        wargs.rep.fail_stage = 1;
        wargs.rep.last_errno = perr;
    }

    const auto &rep = wargs.rep;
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

    std::string tier3_cleanup_dir;
    if (rep.mode == STAGE_MODE_DATA_XATTR && (summary.prop_vmas_ok > 0 || summary.vfs_mounted > 0)) {
        char t3_buf[160];
        std::snprintf(t3_buf, sizeof(t3_buf), "%s/%d_u", TIER3_STAGE_ROOT, app_pid);
        tier3_cleanup_dir = t3_buf;
    }

    if (!wargs.live_items.empty() || !tier3_cleanup_dir.empty()) {
        summary.live_nodes = register_companion_mount_session(
            app_pid, std::move(wargs.live_items), tier3_cleanup_dir);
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
