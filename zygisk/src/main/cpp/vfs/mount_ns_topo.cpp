// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#include "vfs/mount_ns_topo.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sstream>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>
#include "core/config.hpp"
#include "vfs/cpu_topology.hpp"
#include "vfs/vfs_common.hpp"

namespace mirage {

namespace {

bool is_cpu_numeric_dir_name(const char *name) noexcept {
    if (!name || std::strncmp(name, "cpu", 3) != 0 || name[3] < '0' || name[3] > '9') {
        return false;
    }
    for (const char *p = name + 3; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return false;
    }
    return true;
}

std::string format_core_range(int first_core, int last_core) {
    if (first_core >= last_core) {
        return std::to_string(first_core) + "\n";
    }
    return std::to_string(first_core) + "-" + std::to_string(last_core) + "\n";
}

std::string format_core_mask_hex(int first_core, int last_core) {
    uint32_t mask = 0;
    for (int c = first_core; c <= last_core && c < 32; ++c) {
        if (c >= 0) mask |= (1u << static_cast<unsigned>(c));
    }
    char buf[16];
    int n = std::snprintf(buf, sizeof(buf), "%08x\n", mask);
    return (n > 0) ? std::string(buf, static_cast<size_t>(n)) : "00000001\n";
}

// 仅拷贝安全只读缓存描述符，并对 L1/L2/L3 的 shared_cpu_list 与 shared_cpu_map 按目标核心重算
void snapshot_cpu_cache_dir_for_core(
    const char *src_cache_dir,
    const char *dst_cache_dir,
    int target_core_id,
    uint32_t total_cores,
    bool is_force_ctx) noexcept {
    DIR *dir = opendir(src_cache_dir);
    if (!dir) return;
    if (!mkdir_vfs_labeled(dst_cache_dir, is_force_ctx)) {
        closedir(dir);
        return;
    }

    static const char *const kSafeCacheLeaves[] = {
        "level",
        "type",
        "size",
        "coherency_line_size",
        "number_of_sets",
        "ways_of_associativity",
        "physical_line_partition",
        "id",
        "attributes",
        "allocation_policy",
        "write_policy",
    };

    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (std::strncmp(ent->d_name, "index", 5) != 0) continue;

        char src_idx[280], dst_idx[280];
        std::snprintf(src_idx, sizeof(src_idx), "%s/%s", src_cache_dir, ent->d_name);
        std::snprintf(dst_idx, sizeof(dst_idx), "%s/%s", dst_cache_dir, ent->d_name);

        struct stat st{};
        if (lstat(src_idx, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        if (!mkdir_vfs_labeled(dst_idx, is_force_ctx)) continue;

        int cache_level = 1;
        char fbuf[1024];
        char s_in[320], s_out[320];

        for (const char *leaf : kSafeCacheLeaves) {
            std::snprintf(s_in, sizeof(s_in), "%s/%s", src_idx, leaf);
            size_t flen = 0;
            if (read_sysfs_small_file(s_in, fbuf, sizeof(fbuf), &flen) && flen > 0) {
                if (std::strcmp(leaf, "level") == 0) {
                    int lv = std::atoi(fbuf);
                    if (lv >= 1 && lv <= 4) cache_level = lv;
                }
                std::snprintf(s_out, sizeof(s_out), "%s/%s", dst_idx, leaf);
                write_vfs_small_file(s_out, fbuf, flen, is_force_ctx);
            }
        }

        // L1/L2 按单核私有修正，L3 及以上按全核共享修正
        std::string list_str;
        std::string map_str;
        if (cache_level >= 3 && total_cores > 0) {
            list_str = format_core_range(0, static_cast<int>(total_cores) - 1);
            map_str  = format_core_mask_hex(0, static_cast<int>(total_cores) - 1);
        } else {
            list_str = format_core_range(target_core_id, target_core_id);
            map_str  = format_core_mask_hex(target_core_id, target_core_id);
        }

        std::snprintf(s_out, sizeof(s_out), "%s/shared_cpu_list", dst_idx);
        write_vfs_small_file(s_out, list_str.data(), list_str.size(), is_force_ctx);
        std::snprintf(s_out, sizeof(s_out), "%s/shared_cpu_map", dst_idx);
        write_vfs_small_file(s_out, map_str.data(), map_str.size(), is_force_ctx);
    }

    closedir(dir);
}

// 收集宿主机原生存在的物理核心编号列表（用于升核合成时挑选最近 donor_cpu）
void collect_host_existing_cpus(std::vector<int> *out_cpus) {
    out_cpus->clear();
    for (int i = 0; i < static_cast<int>(kMaxTopoTotalCores); ++i) {
        char p[64];
        std::snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d", i);
        if (access(p, F_OK) == 0) {
            out_cpus->push_back(i);
        }
    }
}

int select_donor_cpu(const std::vector<int> &host_cpus, const TopoCoreJob &tc) noexcept {
    if (host_cpus.empty()) return -1;
    // 1. 若同编号物理核心存在，直接使用
    for (int h : host_cpus) {
        if (h == tc.core_id) return h;
    }
    // 2. 优先从同簇范围内选择存在的最高物理核
    int best_in_cluster = -1;
    for (int h : host_cpus) {
        if (h >= tc.first_core && h <= tc.last_core && h > best_in_cluster) {
            best_in_cluster = h;
        }
    }
    if (best_in_cluster >= 0) return best_in_cluster;
    // 3. 升核场景（如 cpu8..cpu13）通常属于大核/超大核，回退取宿主机最大编号物理核
    return host_cpus.back();
}

// 浅快照 /sys/devices/system/cpu 顶层安全原生文件与白名单只读子目录
void snapshot_host_cpu_root_siblings(const char *cpu_stage_root, bool is_force_ctx) noexcept {
    DIR *dir = opendir("/sys/devices/system/cpu");
    if (!dir) return;

    static const char *const kOverriddenTopFiles[] = {
        "present",
        "possible",
        "online",
        "offline",
        "kernel_max",
    };

    static const char *const kAllowedSubDirs[] = {
        "vulnerabilities",
        "smt",
        "cpuidle",
    };

    char s_in[256], s_out[280], fbuf[4096];
    int copied_files = 0;

    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        const char *name = ent->d_name;
        if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0) continue;
        if (std::strcmp(name, "cpufreq") == 0 || is_cpu_numeric_dir_name(name)) continue;

        bool overridden = false;
        for (const char *ov : kOverriddenTopFiles) {
            if (std::strcmp(name, ov) == 0) {
                overridden = true;
                break;
            }
        }
        if (overridden) continue;

        std::snprintf(s_in, sizeof(s_in), "/sys/devices/system/cpu/%s", name);
        std::snprintf(s_out, sizeof(s_out), "%s/%s", cpu_stage_root, name);

        struct stat st{};
        if (lstat(s_in, &st) != 0) continue;

        if (S_ISREG(st.st_mode) && (st.st_mode & S_IRUSR) && copied_files < 48) {
            size_t flen = 0;
            if (read_sysfs_small_file(s_in, fbuf, sizeof(fbuf), &flen) && flen > 0) {
                if (write_vfs_small_file(s_out, fbuf, flen, is_force_ctx)) {
                    ++copied_files;
                }
            }
        } else if (S_ISDIR(st.st_mode)) {
            for (const char *sd : kAllowedSubDirs) {
                if (std::strcmp(name, sd) == 0) {
                    snapshot_sysfs_subdir_shallow(s_in, s_out, is_force_ctx, 0);
                    break;
                }
            }
        }
    }

    closedir(dir);
}

bool build_bus_cpu_devices_stage(
    const char *bus_stage_dir,
    uint32_t total_cores,
    bool is_force_ctx) noexcept {
    if (!mkdir_vfs_labeled(bus_stage_dir, is_force_ctx)) return false;

    char lnk_path[256], lnk_tgt[96];
    for (uint32_t i = 0; i < total_cores && i < kMaxTopoTotalCores; ++i) {
        std::snprintf(lnk_path, sizeof(lnk_path), "%s/cpu%u", bus_stage_dir, i);
        std::snprintf(lnk_tgt, sizeof(lnk_tgt), "../../../devices/system/cpu/cpu%u", i);
        if (symlink(lnk_tgt, lnk_path) == 0) {
            apply_vfs_readable_selinux_label(lnk_path, is_force_ctx);
        }
    }
    return true;
}

} // namespace

TopoMountPlan plan_cpu_topo_overlay(int cores) {
    TopoMountPlan plan{};
    if (cores <= 0 || cores > static_cast<int>(kMaxTopoTotalCores)) return plan;
    if (access("/sys/devices/system/cpu", F_OK) != 0) return plan;

    plan.cpu_dir_overlay   = true;
    plan.mount_bus_devices = (access("/sys/bus/cpu/devices", F_OK) == 0);
    plan.total_cores       = static_cast<uint32_t>(cores);

    for (const auto &cl : g_cfg.vfs.clusters) {
        if (plan.policies.size() >= kMaxTopoPolicies) break;
        if (cl.first_core < 0 || cl.last_core < cl.first_core || cl.max_freq_khz <= 0) continue;

        TopoPolicyJob pj{};
        pj.policy_id    = cl.first_core;
        pj.first_core   = cl.first_core;
        pj.last_core    = std::min(cl.last_core, cores - 1);
        if (pj.last_core < pj.first_core) continue;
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
        plan.policies.push_back(std::move(pj));
    }

    // 为 0 .. cores-1 全部目标核心生成完整描述（同时覆盖同核数异构错位、升核与降核）
    plan.cores.reserve(static_cast<size_t>(cores));
    for (int i = 0; i < cores; ++i) {
        TopoCoreJob cj{};
        cj.core_id  = i;
        cj.midr_el1 = g_cfg.vfs.cpu_midr_el1;

        const CpuClusterSpec *cl = find_cluster_for_core(i);
        if (cl && cl->max_freq_khz > 0) {
            cj.policy_id  = cl->first_core;
            cj.first_core = cl->first_core;
            cj.last_core  = std::min(cl->last_core, cores - 1);
            cj.capacity   = cl->capacity;
        } else if (!plan.policies.empty()) {
            // 兜底归入末簇，避免出现孤立无 policy 核心
            const auto &last_pol = plan.policies.back();
            cj.policy_id  = last_pol.policy_id;
            cj.first_core = last_pol.first_core;
            cj.last_core  = std::max(last_pol.last_core, i);
            cj.capacity   = 0;
        } else {
            cj.policy_id  = -1;
            cj.first_core = 0;
            cj.last_core  = cores - 1;
            cj.capacity   = 0;
        }
        plan.cores.push_back(std::move(cj));
    }

    return plan;
}

bool write_topo_plan_ipc(int fd, const TopoMountPlan &plan) noexcept {
    uint8_t flags = (plan.cpu_dir_overlay ? 1u : 0u) | (plan.mount_bus_devices ? 2u : 0u);
    uint32_t pol_cnt = static_cast<uint32_t>(std::min<size_t>(plan.policies.size(), kMaxTopoPolicies));
    uint32_t core_cnt = static_cast<uint32_t>(std::min<size_t>(plan.cores.size(), kMaxTopoTotalCores));
    uint32_t total_cores = plan.total_cores;

    if (!write_full(fd, &flags, sizeof(flags)) ||
        !write_full(fd, &total_cores, sizeof(total_cores)) ||
        !write_full(fd, &pol_cnt, sizeof(pol_cnt))) {
        return false;
    }

    for (uint32_t i = 0; i < pol_cnt; ++i) {
        const auto &tp = plan.policies[i];
        if (!write_full(fd, &tp.policy_id, sizeof(tp.policy_id)) ||
            !write_full(fd, &tp.first_core, sizeof(tp.first_core)) ||
            !write_full(fd, &tp.last_core, sizeof(tp.last_core)) ||
            !write_full(fd, &tp.min_freq_khz, sizeof(tp.min_freq_khz)) ||
            !write_full(fd, &tp.max_freq_khz, sizeof(tp.max_freq_khz)) ||
            !write_str(fd, tp.opp_freqs) ||
            !write_str(fd, tp.time_in_state)) {
            return false;
        }
    }

    if (!write_full(fd, &core_cnt, sizeof(core_cnt))) {
        return false;
    }
    for (uint32_t i = 0; i < core_cnt; ++i) {
        const auto &tc = plan.cores[i];
        if (!write_full(fd, &tc.core_id, sizeof(tc.core_id)) ||
            !write_full(fd, &tc.policy_id, sizeof(tc.policy_id)) ||
            !write_full(fd, &tc.first_core, sizeof(tc.first_core)) ||
            !write_full(fd, &tc.last_core, sizeof(tc.last_core)) ||
            !write_full(fd, &tc.capacity, sizeof(tc.capacity)) ||
            !write_str(fd, tc.midr_el1)) {
            return false;
        }
    }
    return true;
}

bool read_topo_plan_ipc(int fd, TopoMountPlan *out_plan) {
    if (!out_plan) return false;
    *out_plan = TopoMountPlan{};

    uint8_t flags = 0;
    uint32_t pol_cnt = 0;
    if (!read_full(fd, &flags, sizeof(flags)) ||
        !read_full(fd, &out_plan->total_cores, sizeof(out_plan->total_cores)) ||
        !read_full(fd, &pol_cnt, sizeof(pol_cnt))) {
        return false;
    }
    out_plan->cpu_dir_overlay   = (flags & 1u) != 0;
    out_plan->mount_bus_devices = (flags & 2u) != 0;
    if (out_plan->total_cores > kMaxTopoTotalCores) out_plan->total_cores = kMaxTopoTotalCores;
    if (pol_cnt > kMaxTopoPolicies) pol_cnt = kMaxTopoPolicies;

    out_plan->policies.reserve(pol_cnt);
    for (uint32_t i = 0; i < pol_cnt; ++i) {
        TopoPolicyJob tp{};
        if (!read_full(fd, &tp.policy_id, sizeof(tp.policy_id)) ||
            !read_full(fd, &tp.first_core, sizeof(tp.first_core)) ||
            !read_full(fd, &tp.last_core, sizeof(tp.last_core)) ||
            !read_full(fd, &tp.min_freq_khz, sizeof(tp.min_freq_khz)) ||
            !read_full(fd, &tp.max_freq_khz, sizeof(tp.max_freq_khz))) {
            return false;
        }
        tp.opp_freqs = read_str(fd);
        tp.time_in_state = read_str(fd);
        out_plan->policies.push_back(std::move(tp));
    }

    uint32_t core_cnt = 0;
    if (!read_full(fd, &core_cnt, sizeof(core_cnt))) {
        return false;
    }
    if (core_cnt > kMaxTopoTotalCores) core_cnt = kMaxTopoTotalCores;

    out_plan->cores.reserve(core_cnt);
    for (uint32_t i = 0; i < core_cnt; ++i) {
        TopoCoreJob tc{};
        if (!read_full(fd, &tc.core_id, sizeof(tc.core_id)) ||
            !read_full(fd, &tc.policy_id, sizeof(tc.policy_id)) ||
            !read_full(fd, &tc.first_core, sizeof(tc.first_core)) ||
            !read_full(fd, &tc.last_core, sizeof(tc.last_core)) ||
            !read_full(fd, &tc.capacity, sizeof(tc.capacity))) {
            return false;
        }
        tc.midr_el1 = read_str(fd);
        out_plan->cores.push_back(std::move(tc));
    }
    return true;
}

TopoMountResult apply_cpu_topo_overlay_in_worker(
    const char *pid_stage_dir,
    const TopoMountPlan &plan,
    bool is_force_ctx,
    LiveFdCollector *live_collector) {
    TopoMountResult res{};
    const uint32_t total_cores = std::min<uint32_t>(plan.total_cores, kMaxTopoTotalCores);
    const uint32_t topo_pol_cnt = static_cast<uint32_t>(std::min<size_t>(plan.policies.size(), kMaxTopoPolicies));
    const uint32_t topo_core_cnt = static_cast<uint32_t>(std::min<size_t>(plan.cores.size(), kMaxTopoTotalCores));

    if (!pid_stage_dir || !plan.active() || total_cores == 0 ||
        access("/sys/devices/system/cpu", F_OK) != 0) {
        return res;
    }

    // 1. 覆盖前如实采集宿主机物理核清单、调速器与驱动名（严禁捏造厂商驱动）
    std::vector<int> host_cpus;
    collect_host_existing_cpus(&host_cpus);

    char host_gov[128] = {0}, host_avail_gov[256] = {0}, host_drv[128] = {0}, host_lat[64] = {0};
    size_t gov_len = 0, agov_len = 0, drv_len = 0, lat_len = 0;
    read_sysfs_small_file("/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", host_gov, sizeof(host_gov), &gov_len);
    read_sysfs_small_file("/sys/devices/system/cpu/cpufreq/policy0/scaling_available_governors", host_avail_gov, sizeof(host_avail_gov), &agov_len);
    read_sysfs_small_file("/sys/devices/system/cpu/cpufreq/policy0/scaling_driver", host_drv, sizeof(host_drv), &drv_len);
    read_sysfs_small_file("/sys/devices/system/cpu/cpufreq/policy0/cpuinfo_transition_latency", host_lat, sizeof(host_lat), &lat_len);

    // 2. 创建父目录暂存根 pid_stage_dir/cpu_root 并快照非核心原生节点
    char cpu_root[192];
    std::snprintf(cpu_root, sizeof(cpu_root), "%s/cpu_root", pid_stage_dir);
    if (!mkdir_vfs_labeled(cpu_root, is_force_ctx)) {
        return res;
    }

    snapshot_host_cpu_root_siblings(cpu_root, is_force_ctx);

    // 3. 写入顶层核心拓扑状态文件（present/possible/online/offline/kernel_max）
    std::string range_all = format_core_range(0, static_cast<int>(total_cores) - 1);
    std::string kmax_str  = std::to_string(total_cores - 1u) + "\n";

    char top_path[256];
    std::snprintf(top_path, sizeof(top_path), "%s/present", cpu_root);
    write_vfs_small_file(top_path, range_all.data(), range_all.size(), is_force_ctx);
    std::snprintf(top_path, sizeof(top_path), "%s/possible", cpu_root);
    write_vfs_small_file(top_path, range_all.data(), range_all.size(), is_force_ctx);
    std::snprintf(top_path, sizeof(top_path), "%s/online", cpu_root);
    write_vfs_small_file(top_path, range_all.data(), range_all.size(), is_force_ctx);
    std::snprintf(top_path, sizeof(top_path), "%s/offline", cpu_root);
    write_vfs_small_file(top_path, "\n", 1, is_force_ctx);
    std::snprintf(top_path, sizeof(top_path), "%s/kernel_max", cpu_root);
    write_vfs_small_file(top_path, kmax_str.data(), kmax_str.size(), is_force_ctx);

    // 4. 在 cpu_root/cpufreq 构建目标各簇 policy*（暂存活体 FD，待 bind-mount 确认成功再移交）
    struct PendingLiveFreq {
        int fd = -1;
        int32_t min_f = 0;
        int32_t max_f = 0;
    };
    std::vector<PendingLiveFreq> pending_live;
    pending_live.reserve(topo_pol_cnt);

    char cpufreq_stage[224];
    std::snprintf(cpufreq_stage, sizeof(cpufreq_stage), "%s/cpufreq", cpu_root);
    uint8_t built_pols = 0;

    if (topo_pol_cnt > 0 && mkdir_vfs_labeled(cpufreq_stage, is_force_ctx)) {
        for (uint32_t i = 0; i < topo_pol_cnt; ++i) {
            const auto &tp = plan.policies[i];
            char pol_dir[256], stats_dir[288], fpath[320], num_s[64];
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

                char cur2[320];
                std::snprintf(cur2, sizeof(cur2), "%s/cpuinfo_cur_freq", pol_dir);
                if (link(fpath, cur2) != 0 && cn > 0) {
                    write_vfs_small_file(cur2, num_s, static_cast<size_t>(cn), is_force_ctx);
                }
                pending_live.push_back({cur_fd, tp.min_freq_khz, tp.max_freq_khz});
            }

            char cpus_buf[160];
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
    } else if (access("/sys/devices/system/cpu/cpufreq", F_OK) == 0) {
        // 未配置簇频率时浅快照宿主机原生 cpufreq，确保目录结构完整
        snapshot_sysfs_subdir_shallow("/sys/devices/system/cpu/cpufreq", cpufreq_stage, is_force_ctx, 0);
    }

    // 5. 构建 0 .. total_cores-1 全部核心目录（含升核新建 cpu8..cpuN 与 L1/L2/L3 cache 自洽修正）
    uint8_t built_cores = 0;
    for (uint32_t i = 0; i < topo_core_cnt; ++i) {
        const auto &tc = plan.cores[i];
        char dst_cpu_dir[256];
        std::snprintf(dst_cpu_dir, sizeof(dst_cpu_dir), "%s/cpu%d", cpu_root, tc.core_id);
        if (!mkdir_vfs_labeled(dst_cpu_dir, is_force_ctx)) continue;

        int donor = select_donor_cpu(host_cpus, tc);
        char s_in[256], s_out[320], fbuf[4096];

        if (donor >= 0) {
            char donor_dir[96];
            std::snprintf(donor_dir, sizeof(donor_dir), "/sys/devices/system/cpu/cpu%d", donor);

            static const char *const kTopFiles[] = {"uevent", "modalias", "cpu_capacity"};
            for (const char *fn : kTopFiles) {
                std::snprintf(s_in, sizeof(s_in), "%s/%s", donor_dir, fn);
                std::snprintf(s_out, sizeof(s_out), "%s/%s", dst_cpu_dir, fn);
                size_t flen = 0;
                if (read_sysfs_small_file(s_in, fbuf, sizeof(fbuf), &flen) && flen > 0) {
                    write_vfs_small_file(s_out, fbuf, flen, is_force_ctx);
                }
            }

            std::snprintf(s_in, sizeof(s_in), "%s/cache", donor_dir);
            std::snprintf(s_out, sizeof(s_out), "%s/cache", dst_cpu_dir);
            snapshot_cpu_cache_dir_for_core(s_in, s_out, tc.core_id, total_cores, is_force_ctx);

            std::snprintf(s_in, sizeof(s_in), "%s/regs", donor_dir);
            std::snprintf(s_out, sizeof(s_out), "%s/regs", dst_cpu_dir);
            snapshot_sysfs_subdir_shallow(s_in, s_out, is_force_ctx, 0);
        }

        // 写入目标核心 online 与 capacity
        std::snprintf(s_out, sizeof(s_out), "%s/online", dst_cpu_dir);
        write_vfs_small_file(s_out, "1\n", 2, is_force_ctx);

        if (tc.capacity > 0) {
            char cap_s[32];
            int cn = std::snprintf(cap_s, sizeof(cap_s), "%d\n", tc.capacity);
            if (cn > 0) {
                std::snprintf(s_out, sizeof(s_out), "%s/cpu_capacity", dst_cpu_dir);
                write_vfs_small_file(s_out, cap_s, static_cast<size_t>(cn), is_force_ctx);
            }
        }

        // 写入目标核心完整 topology/*
        char topo_dir[288];
        std::snprintf(topo_dir, sizeof(topo_dir), "%s/topology", dst_cpu_dir);
        if (mkdir_vfs_labeled(topo_dir, is_force_ctx)) {
            std::string core_id_s = std::to_string(tc.core_id) + "\n";
            std::string cl_id_s   = std::to_string(tc.first_core) + "\n";
            std::string cl_range  = format_core_range(tc.first_core, tc.last_core);
            std::string cl_mask   = format_core_mask_hex(tc.first_core, tc.last_core);
            std::string pkg_mask  = format_core_mask_hex(0, static_cast<int>(total_cores) - 1);
            std::string self_mask = format_core_mask_hex(tc.core_id, tc.core_id);

            std::snprintf(s_out, sizeof(s_out), "%s/core_id", topo_dir);
            write_vfs_small_file(s_out, core_id_s.data(), core_id_s.size(), is_force_ctx);
            std::snprintf(s_out, sizeof(s_out), "%s/cluster_id", topo_dir);
            write_vfs_small_file(s_out, cl_id_s.data(), cl_id_s.size(), is_force_ctx);
            std::snprintf(s_out, sizeof(s_out), "%s/physical_package_id", topo_dir);
            write_vfs_small_file(s_out, "0\n", 2, is_force_ctx);

            std::snprintf(s_out, sizeof(s_out), "%s/core_cpus_list", topo_dir);
            write_vfs_small_file(s_out, cl_range.data(), cl_range.size(), is_force_ctx);
            std::snprintf(s_out, sizeof(s_out), "%s/core_siblings_list", topo_dir);
            write_vfs_small_file(s_out, cl_range.data(), cl_range.size(), is_force_ctx);
            std::snprintf(s_out, sizeof(s_out), "%s/cluster_cpus_list", topo_dir);
            write_vfs_small_file(s_out, cl_range.data(), cl_range.size(), is_force_ctx);
            std::snprintf(s_out, sizeof(s_out), "%s/core_cpus", topo_dir);
            write_vfs_small_file(s_out, cl_mask.data(), cl_mask.size(), is_force_ctx);
            std::snprintf(s_out, sizeof(s_out), "%s/core_siblings", topo_dir);
            write_vfs_small_file(s_out, cl_mask.data(), cl_mask.size(), is_force_ctx);

            std::snprintf(s_out, sizeof(s_out), "%s/package_cpus_list", topo_dir);
            write_vfs_small_file(s_out, range_all.data(), range_all.size(), is_force_ctx);
            std::snprintf(s_out, sizeof(s_out), "%s/package_cpus", topo_dir);
            write_vfs_small_file(s_out, pkg_mask.data(), pkg_mask.size(), is_force_ctx);

            std::snprintf(s_out, sizeof(s_out), "%s/thread_siblings_list", topo_dir);
            write_vfs_small_file(s_out, core_id_s.data(), core_id_s.size(), is_force_ctx);
            std::snprintf(s_out, sizeof(s_out), "%s/thread_siblings", topo_dir);
            write_vfs_small_file(s_out, self_mask.data(), self_mask.size(), is_force_ctx);
        }

        if (!tc.midr_el1.empty()) {
            char regs_dir[288], id_dir[304];
            std::snprintf(regs_dir, sizeof(regs_dir), "%s/regs", dst_cpu_dir);
            std::snprintf(id_dir, sizeof(id_dir), "%s/regs/identification", dst_cpu_dir);
            if (mkdir_vfs_labeled(regs_dir, is_force_ctx) && mkdir_vfs_labeled(id_dir, is_force_ctx)) {
                std::string m_val = tc.midr_el1 + "\n";
                std::snprintf(s_out, sizeof(s_out), "%s/midr_el1", id_dir);
                write_vfs_small_file(s_out, m_val.data(), m_val.size(), is_force_ctx);
            }
        }

        if (tc.policy_id >= 0) {
            char lnk_path[288], lnk_tgt[64];
            std::snprintf(lnk_path, sizeof(lnk_path), "%s/cpufreq", dst_cpu_dir);
            std::snprintf(lnk_tgt, sizeof(lnk_tgt), "../cpufreq/policy%d", tc.policy_id);
            if (symlink(lnk_tgt, lnk_path) == 0) {
                apply_vfs_readable_selinux_label(lnk_path, is_force_ctx);
            }
        }
        ++built_cores;
    }

    // 6. 单次只读 bind-mount 整棵 /sys/devices/system/cpu，并同步绑定 /sys/bus/cpu/devices
    bool live_committed = false;
    if (built_cores > 0 &&
        mount(cpu_root, "/sys/devices/system/cpu", nullptr, MS_BIND, nullptr) == 0) {
        mount(nullptr, "/sys/devices/system/cpu", nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
        res.flags |= kTopoFlagCpuDir;
        res.cores_mounted = built_cores;
        res.policies_mounted = built_pols;
        live_committed = true;

        if (plan.mount_bus_devices && access("/sys/bus/cpu/devices", F_OK) == 0) {
            char bus_stage[192];
            std::snprintf(bus_stage, sizeof(bus_stage), "%s/bus_cpu", pid_stage_dir);
            if (build_bus_cpu_devices_stage(bus_stage, total_cores, is_force_ctx) &&
                mount(bus_stage, "/sys/bus/cpu/devices", nullptr, MS_BIND, nullptr) == 0) {
                mount(nullptr, "/sys/bus/cpu/devices", nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
                res.flags |= kTopoFlagBusDevs;
            }
        }
    } else if (built_pols > 0 &&
               access("/sys/devices/system/cpu/cpufreq", F_OK) == 0 &&
               mount(cpufreq_stage, "/sys/devices/system/cpu/cpufreq", nullptr, MS_BIND, nullptr) == 0) {
        // 极端回退：父目录无法绑定时至少保障 cpufreq 簇目录生效
        mount(nullptr, "/sys/devices/system/cpu/cpufreq", nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
        res.flags |= kTopoFlagCpufreqFallback;
        res.policies_mounted = built_pols;
        live_committed = true;
    }

    // 7. 仅在挂载确认成功后移交活体 FD，否则立刻回收避免 FD 泄漏
    for (const auto &pl : pending_live) {
        if (pl.fd < 0) continue;
        if (!live_committed || !live_collector ||
            !live_collector->try_push(pl.fd, LIVE_NODE_CPUFREQ, pl.min_f, pl.max_f)) {
            close(pl.fd);
        }
    }

    return res;
}

void register_topo_mounted_aliases(
    const TopoMountPlan &plan,
    uint8_t mounted_flags,
    uint32_t *out_alias_count) {
    uint32_t added = 0;

    if ((mounted_flags & kTopoFlagCpuDir) != 0) {
        g_cpu_dir_ns_mounted.store(true, std::memory_order_release);
        static const char *const kTopNodes[] = {
            "/sys/devices/system/cpu/present",
            "/sys/devices/system/cpu/possible",
            "/sys/devices/system/cpu/online",
            "/sys/devices/system/cpu/offline",
            "/sys/devices/system/cpu/kernel_max",
        };
        for (const char *p : kTopNodes) {
            g_ns_mounted_paths.insert(p);
            ++added;
        }
        added += plan.total_cores * 8u;
    }

    if ((mounted_flags & kTopoFlagBusDevs) != 0) {
        g_cpu_bus_ns_mounted.store(true, std::memory_order_release);
        added += plan.total_cores;
    }

    if ((mounted_flags & (kTopoFlagCpuDir | kTopoFlagCpufreqFallback)) != 0) {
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
        for (const auto &tp : plan.policies) {
            std::string pol_pfx = "/sys/devices/system/cpu/cpufreq/policy" + std::to_string(tp.policy_id) + "/";
            for (const char *leaf : kFreqLeaves) {
                g_ns_mounted_paths.insert(pol_pfx + leaf);
                ++added;
            }
            for (int c = tp.first_core; c <= tp.last_core; ++c) {
                std::string cpu_pfx = "/sys/devices/system/cpu/cpu" + std::to_string(c) + "/cpufreq/";
                for (const char *leaf : kFreqLeaves) {
                    g_ns_mounted_paths.insert(cpu_pfx + leaf);
                    ++added;
                }
            }
        }
    }

    if (out_alias_count) *out_alias_count += added;
}

} // namespace mirage
