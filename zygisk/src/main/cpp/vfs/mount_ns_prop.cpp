// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#include "vfs/mount_ns_common.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>
#include "core/config.hpp"
#include "prop/bionic_prop.hpp"
#include "prop/cow_prop.hpp"
#include "prop/prop_trie.hpp"
#include "vfs/vfs_common.hpp"

namespace mirage {

namespace {

// 复制目标属性区到 src_path、执行「只修不插 + 显式尾插」两段式补丁并打好原 SELinux 上下文
bool stage_single_prop_job(
    const char *src_path,
    const PropMountCompJob &pj,
    bool is_force_ctx,
    uint32_t *out_local_patched,
    uint32_t *out_local_inserted,
    int32_t *out_last_errno) noexcept {
    if (out_local_patched) *out_local_patched = 0;
    if (out_local_inserted) *out_local_inserted = 0;

    const char *tgt = pj.tgt_path.c_str();
    if (!src_path || !is_safe_prop_mount_target(tgt)) {
        if (out_last_errno) *out_last_errno = EPERM;
        return false;
    }

    int rfd = open(tgt, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (rfd < 0) {
        if (out_last_errno) *out_last_errno = errno;
        return false;
    }

    struct stat st{};
    if (fstat(rfd, &st) != 0 ||
        !S_ISREG(st.st_mode) ||
        st.st_size <= static_cast<off_t>(sizeof(PropAreaHeaderRaw)) ||
        st.st_size > 512 * 1024) {
        close(rfd);
        return false;
    }
    size_t fsz = static_cast<size_t>(st.st_size);

    int wfd = open(src_path, O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0444);
    if (wfd < 0) {
        if (out_last_errno) *out_last_errno = errno;
        close(rfd);
        return false;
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

    uint32_t local_patched = 0;
    uint32_t local_inserted = 0;
    bool patched_ok = false;

    if (copied == fsz) {
        void *mem = mmap(nullptr, fsz, PROT_READ | PROT_WRITE, MAP_SHARED, wfd, 0);
        if (mem != MAP_FAILED) {
            // 第 1 段：只修不插（allow_insert=false），绝不向属性区插入宿主不存在的分区键
            if (!pj.patch_only_kvs.empty()) {
                PropAreaPatchResult pres_po = patch_prop_area_buffer(
                    static_cast<uint8_t *>(mem),
                    fsz,
                    pj.patch_only_kvs,
                    /*allow_insert=*/false,
                    /*out_touched_keys=*/nullptr
                );
                local_patched += pres_po.patched_existing;
            }

            // 第 2 段：用户显式属性 / 标准基础键允许尾插（allow_insert=true）
            if (!pj.insertable_kvs.empty()) {
                PropAreaPatchResult pres_ins = patch_prop_area_buffer(
                    static_cast<uint8_t *>(mem),
                    fsz,
                    pj.insertable_kvs,
                    /*allow_insert=*/true,
                    /*out_touched_keys=*/nullptr
                );
                local_patched += pres_ins.patched_existing;
                local_inserted += pres_ins.inserted_new;
            }

            munmap(mem, fsz);
            if (local_patched > 0 || local_inserted > 0) {
                patched_ok = true;
            }
        } else if (out_last_errno) {
            *out_last_errno = errno;
        }
    }
    close(wfd);

    if (!patched_ok || !apply_cloned_selinux_label(src_path, tgt, is_force_ctx)) {
        unlink(src_path);
        return false;
    }

    chmod(src_path, 0444);
    if (out_local_patched) *out_local_patched = local_patched;
    if (out_local_inserted) *out_local_inserted = local_inserted;
    return true;
}

} // namespace

// ============================================================================
// App 侧：规划属性区 MountNS 任务（严格执行 PROP_PATCH: 只修不插与可尾插两段切分）
// ============================================================================
std::vector<PropMountAppJob> plan_prop_mount_ns_jobs(uint32_t *out_patch_only_skipped) {
    if (out_patch_only_skipped) *out_patch_only_skipped = 0;

    if (!g_cfg.build.any_prop_enabled() ||
        g_cfg.build.prop_mode != PropSpoofMode::MOUNT_NS ||
        g_cfg.build.prop_map.empty()) {
        return {};
    }
    if (!orig_system_property_find) {
        init_bionic_prop_symbols();
    }
    if (!orig_system_property_find) {
        return {};
    }

    struct ExistingEntry {
        uintptr_t pi_addr;
        std::string key;
        std::string val;
    };
    std::vector<ExistingEntry> existing;
    std::vector<std::pair<std::string, std::string>> missing;
    uint32_t patch_only_skipped = 0;
    existing.reserve(g_cfg.build.prop_map.size());

    for (const auto &kv : g_cfg.build.prop_map) {
        if (kv.first.empty()) continue;
        const prop_info *pi = orig_system_property_find(kv.first.c_str());
        if (pi) {
            existing.push_back({reinterpret_cast<uintptr_t>(pi), kv.first, kv.second});
        } else if (g_cfg.build.is_patch_only_prop(kv.first)) {
            ++patch_only_skipped;
        } else {
            missing.emplace_back(kv.first, kv.second);
        }
    }

    if (out_patch_only_skipped) *out_patch_only_skipped = patch_only_skipped;
    if (existing.empty() && missing.empty()) {
        return {};
    }

    if (!missing.empty()) {
        static const char *const kWarmupKeys[] = {
            "ro.build.id",
            "ro.product.model",
            "ro.build.fingerprint",
            "ro.hardware",
            "ro.debuggable",
        };
        for (const char *wk : kWarmupKeys) {
            (void)orig_system_property_find(wk);
        }
    }

    std::vector<PropAreaVmaInfo> vmas = scan_self_prop_area_vmas(orig_fopen, orig_fclose);
    if (vmas.empty()) {
        return {};
    }

    std::unordered_map<std::string, size_t> ctx_to_idx;
    ctx_to_idx.reserve(vmas.size() * 2);
    for (size_t i = 0; i < vmas.size(); ++i) {
        ctx_to_idx[vmas[i].ctx_name] = i;
    }

    std::vector<std::vector<std::pair<std::string, std::string>>> grouped_patch_only(vmas.size());
    std::vector<std::vector<std::pair<std::string, std::string>>> grouped_insertable(vmas.size());

    for (const auto &ex : existing) {
        for (size_t i = 0; i < vmas.size(); ++i) {
            if (ex.pi_addr >= vmas[i].start + sizeof(PropAreaHeaderRaw) && ex.pi_addr < vmas[i].end) {
                grouped_patch_only[i].emplace_back(ex.key, ex.val);
                break;
            }
        }
    }

    if (!missing.empty()) {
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
                grouped_insertable[ti].emplace_back(mk.first, mk.second);
            }
        }
    }

    std::vector<PropMountAppJob> jobs;
    jobs.reserve(vmas.size());
    for (size_t i = 0; i < vmas.size() && jobs.size() < kMaxPropMountJobs; ++i) {
        if (grouped_patch_only[i].empty() && grouped_insertable[i].empty()) continue;

        std::string tgt = vmas[i].vma_path;
        if (access(tgt.c_str(), F_OK) != 0 && tgt.rfind("/__properties__/", 0) == 0) {
            std::string dev_p = "/dev" + tgt;
            if (access(dev_p.c_str(), F_OK) == 0) tgt = dev_p;
        }
        if (!is_safe_prop_mount_target(tgt.c_str()) || access(tgt.c_str(), F_OK) != 0) continue;

        PropMountAppJob job{};
        job.vma = vmas[i];
        job.mount_target = std::move(tgt);
        job.patch_only_kvs = std::move(grouped_patch_only[i]);
        job.insertable_kvs = std::move(grouped_insertable[i]);
        jobs.push_back(std::move(job));
    }
    return jobs;
}

bool write_prop_jobs_ipc(int fd, const std::vector<PropMountAppJob> &jobs) noexcept {
    uint32_t prop_count = static_cast<uint32_t>(jobs.size());
    if (prop_count > kMaxPropMountJobs) prop_count = kMaxPropMountJobs;
    if (!write_full(fd, &prop_count, sizeof(prop_count))) return false;

    for (uint32_t i = 0; i < prop_count; ++i) {
        const auto &pj = jobs[i];
        uint32_t po_cnt = static_cast<uint32_t>(pj.patch_only_kvs.size());
        uint32_t ins_cnt = static_cast<uint32_t>(pj.insertable_kvs.size());
        if (!write_str(fd, pj.mount_target) ||
            !write_full(fd, &po_cnt, sizeof(po_cnt))) {
            return false;
        }
        for (const auto &kv : pj.patch_only_kvs) {
            if (!write_str(fd, kv.first) || !write_str(fd, kv.second)) return false;
        }
        if (!write_full(fd, &ins_cnt, sizeof(ins_cnt))) return false;
        for (const auto &kv : pj.insertable_kvs) {
            if (!write_str(fd, kv.first) || !write_str(fd, kv.second)) return false;
        }
    }
    return true;
}

bool read_prop_jobs_ipc(int fd, std::vector<PropMountCompJob> *out_jobs) {
    if (!out_jobs) return false;
    out_jobs->clear();

    uint32_t prop_count = 0;
    if (!read_full(fd, &prop_count, sizeof(prop_count))) return false;
    if (prop_count > kMaxPropMountJobs) return false;

    out_jobs->reserve(prop_count);
    for (uint32_t i = 0; i < prop_count; ++i) {
        PropMountCompJob pj{};
        pj.tgt_path = read_str(fd);

        uint32_t po_cnt = 0;
        if (!read_full(fd, &po_cnt, sizeof(po_cnt))) return false;
        if (po_cnt > 512) return false;
        pj.patch_only_kvs.reserve(po_cnt);
        for (uint32_t k = 0; k < po_cnt; ++k) {
            std::string key = read_str(fd);
            std::string val = read_str(fd);
            pj.patch_only_kvs.emplace_back(std::move(key), std::move(val));
        }

        uint32_t ins_cnt = 0;
        if (!read_full(fd, &ins_cnt, sizeof(ins_cnt))) return false;
        if (ins_cnt > 512) return false;
        pj.insertable_kvs.reserve(ins_cnt);
        for (uint32_t k = 0; k < ins_cnt; ++k) {
            std::string key = read_str(fd);
            std::string val = read_str(fd);
            pj.insertable_kvs.emplace_back(std::move(key), std::move(val));
        }

        out_jobs->push_back(std::move(pj));
    }
    return true;
}

// ============================================================================
// Tier 1 阶段 A（throwaway ns）：在匿名 tmpfs 上完成补丁并克隆为只读分离挂载 FD
// ============================================================================
void stage_prop_mounts_detached_in_worker(
    const char *stage_root,
    bool is_force_ctx,
    const std::vector<PropMountCompJob> &jobs,
    std::vector<DetachedPropMount> *out_detached,
    int32_t *out_last_errno) {
    if (!stage_root || !out_detached) return;
    const size_t limit = jobs.size() < kMaxPropMountJobs ? jobs.size() : kMaxPropMountJobs;
    out_detached->reserve(limit);

    for (size_t i = 0; i < limit; ++i) {
        char src_path[180];
        std::snprintf(src_path, sizeof(src_path), "%s/p%zu", stage_root, i);

        uint32_t local_patched = 0;
        uint32_t local_inserted = 0;
        if (!stage_single_prop_job(
                src_path, jobs[i], is_force_ctx, &local_patched, &local_inserted, out_last_errno)) {
            continue;
        }

        int tree_fd = -1;
        bool ro_preapplied = false;
        if (!open_tree_clone_ro(src_path, &tree_fd, &ro_preapplied, out_last_errno)) {
            continue;
        }

        DetachedPropMount dm{};
        dm.job_idx = i;
        dm.tgt_path = jobs[i].tgt_path.c_str();
        dm.tree_fd = tree_fd;
        dm.ro_preapplied = ro_preapplied;
        dm.patched = local_patched;
        dm.inserted = local_inserted;
        out_detached->push_back(dm);
    }
}

// ============================================================================
// Tier 1 阶段 B（目标 App ns）：通过 move_mount 将分离挂载精准移入目标属性路径
// ============================================================================
uint32_t attach_detached_prop_mounts_in_worker(
    std::vector<DetachedPropMount> &detached,
    uint8_t *out_results,
    uint32_t *out_patched,
    uint32_t *out_inserted,
    int32_t *out_last_errno) noexcept {
    uint32_t mounted = 0;
    for (auto &dm : detached) {
        if (dm.tree_fd < 0 || !is_safe_prop_mount_target(dm.tgt_path)) {
            if (dm.tree_fd >= 0) {
                close(dm.tree_fd);
                dm.tree_fd = -1;
            }
            continue;
        }
        struct stat tst{};
        if (lstat(dm.tgt_path, &tst) == 0 && S_ISREG(tst.st_mode) &&
            attach_detached_mount_ro(dm.tree_fd, dm.tgt_path, dm.ro_preapplied, out_last_errno)) {
            if (out_results && dm.job_idx < kMaxPropMountJobs) out_results[dm.job_idx] = 1;
            if (out_patched) *out_patched += dm.patched;
            if (out_inserted) *out_inserted += dm.inserted;
            ++mounted;
        }
        close(dm.tree_fd);
        dm.tree_fd = -1;
    }
    return mounted;
}

void close_detached_prop_mounts(std::vector<DetachedPropMount> &detached) noexcept {
    for (auto &dm : detached) {
        if (dm.tree_fd >= 0) {
            close(dm.tree_fd);
            dm.tree_fd = -1;
        }
    }
}

// ============================================================================
// Tier 2 / Tier 3 降级路径（目标 App ns）：传统 MS_BIND 只读挂载
// 注意：Tier 3 严禁 unlink 挂载成功的源文件，防止 mountinfo 出现 (deleted) 暴露
// ============================================================================
void execute_prop_mounts_in_worker(
    const char *pid_stage_dir,
    uint8_t stage_mode,
    bool is_force_ctx,
    const std::vector<PropMountCompJob> &jobs,
    uint8_t *out_results,
    uint32_t *out_patched,
    uint32_t *out_inserted,
    int32_t *out_last_errno) noexcept {
    if (!pid_stage_dir || !out_results || !out_patched || !out_inserted) return;

    const size_t limit = jobs.size() < kMaxPropMountJobs ? jobs.size() : kMaxPropMountJobs;
    for (size_t i = 0; i < limit; ++i) {
        const auto &pj = jobs[i];
        const char *tgt = pj.tgt_path.c_str();
        if (!is_safe_prop_mount_target(tgt)) continue;

        struct stat tst{};
        if (lstat(tgt, &tst) != 0 || !S_ISREG(tst.st_mode)) continue;

        char src_path[180];
        std::snprintf(src_path, sizeof(src_path), "%s/p%zu", pid_stage_dir, i);

        uint32_t local_patched = 0;
        uint32_t local_inserted = 0;
        if (!stage_single_prop_job(
                src_path, pj, is_force_ctx, &local_patched, &local_inserted, out_last_errno)) {
            continue;
        }

        if (mount(src_path, tgt, nullptr, MS_BIND, nullptr) == 0) {
            mount(nullptr, tgt, nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
            out_results[i] = 1;
            *out_patched += local_patched;
            *out_inserted += local_inserted;
        } else {
            if (out_last_errno) *out_last_errno = errno;
            if (stage_mode == STAGE_MODE_DATA_XATTR) {
                unlink(src_path);
            }
        }
    }
}

// ============================================================================
// App 侧（postAppSpecialize）：将新挂载的属性区以只读 MAP_SHARED | MAP_FIXED 钉回原 VMA
// ============================================================================
uint32_t remap_and_verify_mounted_prop_vmas(
    const std::vector<PropMountAppJob> &jobs,
    const std::vector<uint8_t> &results,
    uint32_t *out_verified,
    int *out_last_errno) {
    if (out_verified) *out_verified = 0;
    if (out_last_errno) *out_last_errno = 0;

    uint32_t vmas_ok = 0;
    const size_t limit = jobs.size() < results.size() ? jobs.size() : results.size();
    for (size_t i = 0; i < limit; ++i) {
        if (results[i] != 1) continue;
        const auto &pj = jobs[i];
        size_t vma_len = static_cast<size_t>(pj.vma.end - pj.vma.start);

        int pfd = open(pj.mount_target.c_str(), O_RDONLY | O_CLOEXEC);
        if (pfd < 0) {
            if (out_last_errno) *out_last_errno = errno;
            continue;
        }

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
            } else if (out_last_errno) {
                *out_last_errno = errno;
            }
        } else if (out_last_errno) {
            *out_last_errno = errno;
        }
        close(pfd);

        if (ok_map) {
            g_ns_mounted_prop_paths.insert(pj.mount_target);
            ++vmas_ok;
        }
    }

    if (vmas_ok > 0) {
        g_prop_ns_mounted.store(true, std::memory_order_release);
        uint32_t verified = verify_native_prop_spoof(
            orig_system_property_find,
            orig_system_property_read_callback,
            orig_system_property_get
        );
        if (out_verified) *out_verified = verified;
    }
    return vmas_ok;
}

} // namespace mirage
