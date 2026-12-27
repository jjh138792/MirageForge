// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#include "vfs/mount_ns_common.hpp"

#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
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
#include "core/blackbox.hpp"
#include "core/config.hpp"
#include "prop/bionic_prop.hpp"
#include "prop/cow_prop.hpp"
#include "prop/prop_trie.hpp"
#include "vfs/vfs_common.hpp"

namespace mirage {

namespace {

struct PropNsSmapsStat {
    uint32_t shared_vmas   = 0;
    uint32_t private_vmas  = 0;
    uint64_t priv_dirty_kb = 0;
};

PropNsSmapsStat inspect_prop_ns_smaps() {
    PropNsSmapsStat out{};
    if (!blackbox_is_attached()) return out;

    FILE *fp = orig_fopen ? orig_fopen("/proc/self/smaps", "r") : std::fopen("/proc/self/smaps", "r");
    if (!fp) return out;

    bool in_priv = false;
    char line[512];
    while (std::fgets(line, sizeof(line), fp)) {
        char c0 = line[0];
        bool is_hdr = ((c0 >= '0' && c0 <= '9') || (c0 >= 'a' && c0 <= 'f')) &&
                      (std::strchr(line, '-') != nullptr);
        if (is_hdr) {
            in_priv = false;
            if (std::strstr(line, "/__properties__/") != nullptr) {
                const char *sp = std::strchr(line, ' ');
                if (sp && sp[1] && sp[2] && sp[3] && sp[4]) {
                    if (sp[4] == 's') ++out.shared_vmas;
                    else if (sp[4] == 'p') {
                        ++out.private_vmas;
                        in_priv = true;
                    }
                }
            }
        } else if (in_priv && std::strncmp(line, "Private_Dirty:", 14) == 0) {
            out.priv_dirty_kb += static_cast<uint64_t>(std::strtoull(line + 14, nullptr, 10));
        }
    }
    if (orig_fclose) orig_fclose(fp); else std::fclose(fp);
    return out;
}

std::string read_prop_val_bionic(const std::string &key) {
    if (!orig_system_property_find) return "<absent>";
    const prop_info *pi = orig_system_property_find(key.c_str());
    if (!pi) return "<absent>";
    std::string val;
    if (orig_system_property_read_callback) {
        auto reader = [](void *c, const char *, const char *v, uint32_t) {
            if (v) *static_cast<std::string *>(c) = v;
        };
        orig_system_property_read_callback(pi, reader, &val);
    } else if (orig_system_property_get) {
        char buf[PROP_VALUE_MAX] = {0};
        if (orig_system_property_get(key.c_str(), buf) >= 0) val = buf;
    }
    return val;
}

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
// App 侧（postAppSpecialize）：只读 MAP_SHARED | MAP_FIXED 重映射 + VMA/属性 Diff
// ============================================================================
uint32_t remap_and_verify_mounted_prop_vmas(
    const std::vector<PropMountAppJob> &jobs,
    const std::vector<uint8_t> &results,
    uint32_t *out_verified,
    int *out_last_errno) {
    if (out_verified) *out_verified = 0;
    if (out_last_errno) *out_last_errno = 0;

    TraceSpan remap_span(TraceDomain::MOUNT_NS, "remap_prop_vmas", "/__properties__/*", true);
    const size_t limit = jobs.size() < results.size() ? jobs.size() : results.size();

    // 重映射前采集宿主机属性原值与 smaps 快照，用于物理 Before -> After Diff
    PropNsSmapsStat pre_smaps = inspect_prop_ns_smaps();
    std::unordered_map<std::string, std::string> old_vals;
    if (blackbox_is_attached()) {
        old_vals.reserve(g_cfg.build.prop_map.size());
        for (size_t i = 0; i < limit; ++i) {
            if (results[i] != 1) continue;
            for (const auto &kv : jobs[i].patch_only_kvs) {
                old_vals[kv.first] = read_prop_val_bionic(kv.first);
            }
            for (const auto &kv : jobs[i].insertable_kvs) {
                old_vals[kv.first] = read_prop_val_bionic(kv.first);
            }
        }
    }

    uint32_t vmas_ok = 0;
    int last_err = 0;
    for (size_t i = 0; i < limit; ++i) {
        if (results[i] != 1) continue;
        const auto &pj = jobs[i];
        size_t vma_len = static_cast<size_t>(pj.vma.end - pj.vma.start);

        int pfd = mf_open(pj.mount_target.c_str(), O_RDONLY | O_CLOEXEC, 0, "open_prop_ns");
        if (pfd < 0) {
            last_err = errno;
            continue;
        }

        struct stat st{};
        bool ok_map = false;
        if (fstat(pfd, &st) == 0 && st.st_size >= static_cast<off_t>(vma_len)) {
            void *m = mf_mmap(
                reinterpret_cast<void *>(pj.vma.start),
                vma_len,
                PROT_READ,
                MAP_SHARED | MAP_FIXED,
                pfd,
                static_cast<off_t>(pj.vma.offset),
                pj.vma.ctx_name.c_str()
            );
            if (m != MAP_FAILED && reinterpret_cast<uintptr_t>(m) == pj.vma.start) {
                ok_map = true;
            } else {
                last_err = errno;
            }
        } else {
            last_err = errno;
        }
        close(pfd);

        if (ok_map) {
            g_ns_mounted_prop_paths.insert(pj.mount_target);
            ++vmas_ok;
            blackbox_register_mem_range(
                static_cast<uint64_t>(pj.vma.start),
                static_cast<uint64_t>(pj.vma.end),
                MemRangeKind::PROP_NS_VMA,
                pj.vma.ctx_name.c_str());

            char vbuf[112];
            std::snprintf(vbuf, sizeof(vbuf), "0x%" PRIxPTR "-0x%" PRIxPTR " %s -> r--s (MAP_SHARED)",
                          pj.vma.start, pj.vma.end, pj.vma.is_shared ? "r--s" : "r--p");
            blackbox_write_record(
                TraceLevel::DEBUG, TraceDomain::DIFF, TraceKind::DIFF_VMA,
                "prop_ns_vma", pj.vma.ctx_name.c_str(), vbuf, 0, static_cast<int64_t>(vma_len));
        }
    }

    if (out_last_errno) *out_last_errno = last_err;

    uint32_t verified = 0;
    if (vmas_ok > 0) {
        g_prop_ns_mounted.store(true, std::memory_order_release);
        verified = verify_native_prop_spoof(
            orig_system_property_find,
            orig_system_property_read_callback,
            orig_system_property_get
        );
        if (out_verified) *out_verified = verified;

        if (blackbox_is_attached()) {
            PropNsSmapsStat post_smaps = inspect_prop_ns_smaps();
            char sbuf[112];
            std::snprintf(sbuf, sizeof(sbuf),
                          "vma(s:%u->%u p:%u->%u) dirty=%llu->%lluKB remapped=%u/%zu",
                          pre_smaps.shared_vmas, post_smaps.shared_vmas,
                          pre_smaps.private_vmas, post_smaps.private_vmas,
                          static_cast<unsigned long long>(pre_smaps.priv_dirty_kb),
                          static_cast<unsigned long long>(post_smaps.priv_dirty_kb),
                          vmas_ok, limit);
            blackbox_write_record(
                post_smaps.priv_dirty_kb > pre_smaps.priv_dirty_kb ? TraceLevel::WARN : TraceLevel::INFO,
                TraceDomain::DIFF, TraceKind::DIFF_VMA,
                "prop_ns_smaps", "/__properties__/*", sbuf, 0,
                static_cast<int64_t>(post_smaps.priv_dirty_kb));

            uint32_t logged_ok = 0;
            uint32_t mismatch_cnt = 0;
            constexpr uint32_t kMaxOkLines = 180;
            auto check_kv_list = [&](const std::vector<std::pair<std::string, std::string>> &kvs) {
                for (const auto &kv : kvs) {
                    std::string actual = read_prop_val_bionic(kv.first);
                    auto oit = old_vals.find(kv.first);
                    const char *old_s = (oit != old_vals.end()) ? oit->second.c_str() : "<absent>";
                    if (actual == kv.second) {
                        if (logged_ok < kMaxOkLines) {
                            ++logged_ok;
                            char d[112];
                            std::snprintf(d, sizeof(d), "%s -> %s [OK]", old_s, actual.c_str());
                            blackbox_write_record(
                                TraceLevel::DEBUG, TraceDomain::DIFF, TraceKind::DIFF_PROP,
                                "prop_ns", kv.first.c_str(), d, 0, 1);
                        }
                    } else {
                        ++mismatch_cnt;
                        char d[112];
                        std::snprintf(d, sizeof(d), "%s -> %s (want=%s) [MISMATCH]",
                                      old_s, actual.c_str(), kv.second.c_str());
                        blackbox_write_record(
                            TraceLevel::WARN, TraceDomain::DIFF, TraceKind::DIFF_PROP,
                            "prop_ns", kv.first.c_str(), d, 0, -1);
                    }
                }
            };
            for (size_t i = 0; i < limit; ++i) {
                if (results[i] != 1) continue;
                check_kv_list(jobs[i].patch_only_kvs);
                check_kv_list(jobs[i].insertable_kvs);
            }
            char sum[112];
            std::snprintf(sum, sizeof(sum), "verified=%u mismatch=%u logged_ok=%u",
                          verified, mismatch_cnt, logged_ok);
            blackbox_write_record(
                mismatch_cnt > 0 ? TraceLevel::WARN : TraceLevel::INFO,
                TraceDomain::DIFF, TraceKind::DIFF_PROP,
                "prop_ns", "prop_diff_summary", sum, 0, verified);
        }

        char cbuf[96];
        std::snprintf(cbuf, sizeof(cbuf), "vmas=%u/%zu verified=%u", vmas_ok, limit, verified);
        remap_span.commit(cbuf, static_cast<int64_t>(verified));
    } else {
        remap_span.fail(last_err, "no_prop_vmas_remapped");
    }

    return vmas_ok;
}

} // namespace mirage
