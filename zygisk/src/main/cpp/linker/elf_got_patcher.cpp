// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#include "linker/elf_got_patcher.hpp"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <elf.h>
#include <link.h>
#include <map>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>
#include "core/blackbox.hpp"
#include "core/config.hpp"

namespace mirage {

namespace {

std::mutex g_direct_got_mtx;
std::mutex g_got_mprotect_mtx;
std::atomic<bool> g_direct_got_pending{false};
std::unordered_set<uintptr_t> g_direct_got_bases;
std::unordered_set<uintptr_t> g_registered_got_pages;

struct VmaProtEntry {
    uintptr_t start = 0;
    uintptr_t end   = 0;
    int prot        = PROT_READ;
};

struct PendingSlotPatch {
    const char *symbol = nullptr;
    void **slot        = nullptr;
    void *replacement  = nullptr;
    void **orig_out    = nullptr;
};

struct DirectGotIterateCtx {
    const GotPatchSpec *specs;
    size_t spec_count;
    const ElfAddrRange *app_ranges;
    size_t app_range_count;
    const std::vector<VmaProtEntry> *vma_prots;
    uintptr_t page_sz;
    uint64_t char_mask[2]; // 128-bit ASCII 首字符快筛位图
    uint32_t patched_slots;
};

const char *elf_basename_safe(const char *path) noexcept {
    if (!path || path[0] == '\0') return "app.so";
    const char *slash = std::strrchr(path, '/');
    return slash ? (slash + 1) : path;
}

std::vector<VmaProtEntry> capture_vma_prot_snapshot() {
    std::vector<VmaProtEntry> out;
    FILE *fp = std::fopen("/proc/self/maps", "r");
    if (!fp) return out;

    out.reserve(256);
    char line[512];
    while (std::fgets(line, sizeof(line), fp)) {
        uintptr_t s = 0, e = 0;
        char perms[8] = {0};
        if (std::sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %7s", &s, &e, perms) < 3) {
            continue;
        }
        if (e <= s) continue;
        int prot = 0;
        if (perms[0] == 'r') prot |= PROT_READ;
        if (perms[1] == 'w') prot |= PROT_WRITE;
        if (perms[2] == 'x') prot |= PROT_EXEC;
        out.push_back({s, e, prot});
    }
    std::fclose(fp);
    std::sort(out.begin(), out.end(),
              [](const VmaProtEntry &a, const VmaProtEntry &b) { return a.start < b.start; });
    return out;
}

bool lookup_vma_prot(const std::vector<VmaProtEntry> *vmas, uintptr_t addr, int *out_prot) noexcept {
    if (!vmas || vmas->empty() || !out_prot) return false;
    auto it = std::upper_bound(
        vmas->begin(), vmas->end(), addr,
        [](uintptr_t a, const VmaProtEntry &v) { return a < v.start; });
    if (it == vmas->begin()) return false;
    --it;
    if (addr >= it->start && addr < it->end) {
        *out_prot = it->prot;
        return true;
    }
    return false;
}

// 优先查内核 /proc/self/maps 实际页权限；仅在读图失败时回退 PHDR 推算，
// 且仅当整页完整落在 PT_GNU_RELRO 范围内时才判只读（防止 16KB 页 / 非页对齐尾页误将 .data 改只读）
int resolve_page_orig_prot(
    const struct dl_phdr_info *info,
    const std::vector<VmaProtEntry> *vmas,
    uintptr_t page_start,
    uintptr_t slot_addr,
    uintptr_t page_sz) noexcept {
    int real_prot = 0;
    if (lookup_vma_prot(vmas, slot_addr, &real_prot)) {
        return real_prot;
    }

    uintptr_t base = static_cast<uintptr_t>(info->dlpi_addr);
    uintptr_t page_end = page_start + page_sz;
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
        const auto &ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_GNU_RELRO) {
            uintptr_t rs = base + ph.p_vaddr;
            uintptr_t re = rs + ph.p_memsz;
            if (slot_addr >= rs && slot_addr < re && page_start >= (rs & ~(page_sz - 1)) && page_end <= re) {
                return PROT_READ;
            }
        }
    }
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
        const auto &ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_LOAD) {
            uintptr_t ls = base + ph.p_vaddr;
            uintptr_t le = ls + ph.p_memsz;
            if (slot_addr >= ls && slot_addr < le) {
                int p = 0;
                if (ph.p_flags & PF_R) p |= PROT_READ;
                if (ph.p_flags & PF_W) p |= PROT_WRITE;
                if (ph.p_flags & PF_X) p |= PROT_EXEC;
                return p ? p : (PROT_READ | PROT_WRITE);
            }
        }
    }
    return PROT_READ | PROT_WRITE;
}

uint32_t commit_page_got_patches(
    const struct dl_phdr_info *info,
    const char *lib_name,
    const std::vector<VmaProtEntry> *vmas,
    uintptr_t page_start,
    const std::vector<PendingSlotPatch> &patches,
    uintptr_t page_sz) noexcept {
    if (patches.empty()) return 0;

    uintptr_t sample_slot = reinterpret_cast<uintptr_t>(patches[0].slot);
    int orig_prot = resolve_page_orig_prot(info, vmas, page_start, sample_slot, page_sz);
    bool need_mprotect = (orig_prot & PROT_WRITE) == 0;

    std::lock_guard<std::mutex> mp_lock(g_got_mprotect_mtx);
    if (need_mprotect) {
        if (mf_mprotect(reinterpret_cast<void *>(page_start), static_cast<size_t>(page_sz),
                        PROT_READ | PROT_WRITE, lib_name) != 0) {
            return 0;
        }
    }

    uint32_t applied = 0;
    for (const auto &p : patches) {
        if (!p.slot || !p.replacement) continue;
        void *cur = __atomic_load_n(p.slot, __ATOMIC_ACQUIRE);
        if (cur == p.replacement) continue;

        if (p.orig_out && cur != nullptr &&
            __atomic_load_n(p.orig_out, __ATOMIC_ACQUIRE) == nullptr) {
            __atomic_store_n(p.orig_out, cur, __ATOMIC_RELEASE);
        }
        __atomic_store_n(p.slot, p.replacement, __ATOMIC_RELEASE);
        ++applied;

        // 物理真相表 #4：记录 GOT 槽位函数指针跃迁 orig_fn -> hook_fn
        char tgt_buf[80];
        char det_buf[112];
        std::snprintf(tgt_buf, sizeof(tgt_buf), "%s!%s", lib_name, p.symbol ? p.symbol : "?");
        std::snprintf(det_buf, sizeof(det_buf), "slot=0x%" PRIxPTR " 0x%" PRIxPTR " -> 0x%" PRIxPTR,
                      reinterpret_cast<uintptr_t>(p.slot),
                      reinterpret_cast<uintptr_t>(cur),
                      reinterpret_cast<uintptr_t>(p.replacement));
        blackbox_write_record(
            TraceLevel::DEBUG, TraceDomain::DIFF, TraceKind::DIFF_GOT,
            "got_slot_patch", tgt_buf, det_buf, 0,
            static_cast<int64_t>(reinterpret_cast<uintptr_t>(p.slot)));
    }

    if (need_mprotect) {
        mf_mprotect(reinterpret_cast<void *>(page_start), static_cast<size_t>(page_sz),
                    orig_prot, lib_name);
    }

    if (applied > 0 && g_registered_got_pages.insert(page_start).second) {
        blackbox_register_mem_range(
            static_cast<uint64_t>(page_start),
            static_cast<uint64_t>(page_start + page_sz),
            MemRangeKind::GOT_SLOT_PAGE,
            lib_name,
            static_cast<uint16_t>(orig_prot));
    }

    return applied;
}

bool is_got_reloc_type(uint32_t r_type) noexcept {
#if defined(__aarch64__)
    return r_type == R_AARCH64_JUMP_SLOT || r_type == R_AARCH64_GLOB_DAT;
#elif defined(__arm__)
    return r_type == R_ARM_JUMP_SLOT || r_type == R_ARM_GLOB_DAT;
#elif defined(__x86_64__)
    return r_type == R_X86_64_JUMP_SLOT || r_type == R_X86_64_GLOB_DAT;
#elif defined(__i386__)
    return r_type == R_386_JMP_SLOT || r_type == R_386_GLOB_DAT;
#else
    (void)r_type;
    return false;
#endif
}

// 默认全拒绝（Default-Deny）纯白名单校验：
// 校验 ELF 的可执行 PT_LOAD 是否落在内核 /proc/self/maps 确认的当前目标包区间内
bool elf_hits_app_exec_whitelist(
    const struct dl_phdr_info *info,
    const ElfAddrRange *ranges,
    size_t range_count,
    uintptr_t page_sz,
    uintptr_t *out_exec_start,
    uintptr_t *out_exec_end) noexcept {
    if (out_exec_start) *out_exec_start = 0;
    if (out_exec_end) *out_exec_end = 0;
    if (!info || !ranges || range_count == 0 || info->dlpi_addr == 0 || !info->dlpi_phdr) {
        return false;
    }
    uintptr_t base = static_cast<uintptr_t>(info->dlpi_addr);
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
        const auto &ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD || (ph.p_flags & PF_X) == 0 || ph.p_memsz == 0) {
            continue;
        }
        uintptr_t seg_start = (base + ph.p_vaddr) & ~(page_sz - 1);
        uintptr_t seg_end   = base + ph.p_vaddr + ph.p_memsz;
        for (size_t j = 0; j < range_count; ++j) {
            if (seg_start < ranges[j].end && seg_end > ranges[j].start) {
                if (out_exec_start) *out_exec_start = seg_start;
                if (out_exec_end) *out_exec_end = seg_end;
                return true;
            }
        }
    }
    return false;
}

bool mask_has_char(const uint64_t mask[2], unsigned char c) noexcept {
    if (c >= 128) return false;
    return ((mask[c >> 6] >> (c & 63)) & 1ULL) != 0;
}

int direct_got_phdr_cb(struct dl_phdr_info *info, size_t, void *data) {
    auto *ctx = static_cast<DirectGotIterateCtx *>(data);
    if (!info || !ctx || info->dlpi_addr == 0 || !info->dlpi_phdr) return 0;

    uintptr_t exec_start = 0, exec_end = 0;
    if (!elf_hits_app_exec_whitelist(
            info, ctx->app_ranges, ctx->app_range_count, ctx->page_sz, &exec_start, &exec_end)) {
        return 0;
    }
    if (is_embedded_protected_app_engine(info->dlpi_name)) {
        return 0;
    }

    uintptr_t base = static_cast<uintptr_t>(info->dlpi_addr);
    if (!g_direct_got_bases.insert(base).second) {
        return 0;
    }

    const char *lib_name = elf_basename_safe(info->dlpi_name);

    const ElfW(Dyn) *dyn = nullptr;
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
            dyn = reinterpret_cast<const ElfW(Dyn) *>(base + info->dlpi_phdr[i].p_vaddr);
            break;
        }
    }
    if (!dyn) return 0;

    const ElfW(Sym) *symtab = nullptr;
    const char *strtab = nullptr;
    uintptr_t jmprel = 0;
    size_t pltrelsz = 0;
#if defined(__LP64__)
    int pltrel_type = DT_RELA;
#else
    int pltrel_type = DT_REL;
#endif
    uintptr_t rela_tbl = 0;
    size_t rela_sz = 0;
    uintptr_t rel_tbl = 0;
    size_t rel_sz = 0;

    auto resolve_dyn_ptr = [&](uintptr_t val) -> uintptr_t {
        if (val == 0) return 0;
        return (val >= base) ? val : (base + val);
    };

    for (const ElfW(Dyn) *d = dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_SYMTAB:   symtab = reinterpret_cast<const ElfW(Sym) *>(resolve_dyn_ptr(d->d_un.d_ptr)); break;
            case DT_STRTAB:   strtab = reinterpret_cast<const char *>(resolve_dyn_ptr(d->d_un.d_ptr)); break;
            case DT_JMPREL:   jmprel = resolve_dyn_ptr(d->d_un.d_ptr); break;
            case DT_PLTRELSZ: pltrelsz = static_cast<size_t>(d->d_un.d_val); break;
            case DT_PLTREL:   pltrel_type = static_cast<int>(d->d_un.d_val); break;
            case DT_RELA:     rela_tbl = resolve_dyn_ptr(d->d_un.d_ptr); break;
            case DT_RELASZ:   rela_sz = static_cast<size_t>(d->d_un.d_val); break;
            case DT_REL:      rel_tbl = resolve_dyn_ptr(d->d_un.d_ptr); break;
            case DT_RELSZ:    rel_sz = static_cast<size_t>(d->d_un.d_val); break;
            default: break;
        }
    }
    if (!symtab || !strtab) return 0;

    std::map<uintptr_t, std::vector<PendingSlotPatch>> page_batches;

    auto collect_patch_entry = [&](uint32_t sym_idx, uint32_t r_type, uintptr_t r_offset) {
        if (sym_idx == 0 || !is_got_reloc_type(r_type)) return;
        const char *sym_name = strtab + symtab[sym_idx].st_name;
        unsigned char c0 = static_cast<unsigned char>(sym_name[0]);
        if (__builtin_expect(!mask_has_char(ctx->char_mask, c0), 1)) return;

        for (size_t k = 0; k < ctx->spec_count; ++k) {
            if (std::strcmp(sym_name, ctx->specs[k].symbol) == 0) {
                uintptr_t slot_addr = base + r_offset;
                uintptr_t page_start = slot_addr & ~(ctx->page_sz - 1);
                page_batches[page_start].push_back({
                    ctx->specs[k].symbol,
                    reinterpret_cast<void **>(slot_addr),
                    ctx->specs[k].replacement,
                    ctx->specs[k].orig_out,
                });
                break;
            }
        }
    };

    auto scan_rela = [&](uintptr_t tbl, size_t sz) {
        if (!tbl || sz < sizeof(ElfW(Rela))) return;
        const auto *arr = reinterpret_cast<const ElfW(Rela) *>(tbl);
        size_t cnt = sz / sizeof(ElfW(Rela));
        for (size_t i = 0; i < cnt; ++i) {
            uint32_t sym_idx = static_cast<uint32_t>(
#if defined(__LP64__)
                ELF64_R_SYM(arr[i].r_info)
#else
                ELF32_R_SYM(arr[i].r_info)
#endif
            );
            uint32_t r_type = static_cast<uint32_t>(
#if defined(__LP64__)
                ELF64_R_TYPE(arr[i].r_info)
#else
                ELF32_R_TYPE(arr[i].r_info)
#endif
            );
            collect_patch_entry(sym_idx, r_type, static_cast<uintptr_t>(arr[i].r_offset));
        }
    };

    auto scan_rel = [&](uintptr_t tbl, size_t sz) {
        if (!tbl || sz < sizeof(ElfW(Rel))) return;
        const auto *arr = reinterpret_cast<const ElfW(Rel) *>(tbl);
        size_t cnt = sz / sizeof(ElfW(Rel));
        for (size_t i = 0; i < cnt; ++i) {
            uint32_t sym_idx = static_cast<uint32_t>(
#if defined(__LP64__)
                ELF64_R_SYM(arr[i].r_info)
#else
                ELF32_R_SYM(arr[i].r_info)
#endif
            );
            uint32_t r_type = static_cast<uint32_t>(
#if defined(__LP64__)
                ELF64_R_TYPE(arr[i].r_info)
#else
                ELF32_R_TYPE(arr[i].r_info)
#endif
            );
            collect_patch_entry(sym_idx, r_type, static_cast<uintptr_t>(arr[i].r_offset));
        }
    };

    if (jmprel && pltrelsz > 0) {
        if (pltrel_type == DT_RELA) scan_rela(jmprel, pltrelsz);
        else if (pltrel_type == DT_REL) scan_rel(jmprel, pltrelsz);
    }
    if (rela_tbl && rela_sz > 0) scan_rela(rela_tbl, rela_sz);
    if (rel_tbl && rel_sz > 0) scan_rel(rel_tbl, rel_sz);

    uint32_t elf_patched = 0;
    for (const auto &kv : page_batches) {
        elf_patched += commit_page_got_patches(
            info, lib_name, ctx->vma_prots, kv.first, kv.second, ctx->page_sz);
    }
    if (elf_patched > 0) {
        ctx->patched_slots += elf_patched;
        if (exec_end > exec_start) {
            blackbox_register_mem_range(
                static_cast<uint64_t>(exec_start),
                static_cast<uint64_t>(exec_end),
                MemRangeKind::HOOKED_ELF,
                lib_name,
                static_cast<uint16_t>(elf_patched));
        }
    }

    return 0;
}

} // namespace

// 仅针对已打包进目标 App 自身 APK 内的极少数特殊嵌入式引擎（如 Flutter/Pairip）二次安全跳过
bool is_embedded_protected_app_engine(const char *dlpi_name) noexcept {
    if (!dlpi_name || dlpi_name[0] == '\0') return false;
    return std::strstr(dlpi_name, "libflutter") != nullptr ||
           std::strstr(dlpi_name, "libimpeller") != nullptr ||
           std::strstr(dlpi_name, "libpairipcore") != nullptr;
}

uint32_t apply_direct_got_patches_all(
    const GotPatchSpec *specs,
    size_t spec_count,
    const ElfAddrRange *app_ranges,
    size_t app_range_count) {
    if (!specs || spec_count == 0 || !app_ranges || app_range_count == 0) return 0;
    ErrnoRestorer errno_guard;

    // 原子待复扫标记 + 非阻塞 try_lock：避免与 Bionic g_dl_mutex 交叉锁死，同时消除并发调用漏补丁
    g_direct_got_pending.store(true, std::memory_order_seq_cst);
    if (!g_direct_got_mtx.try_lock()) {
        return 0;
    }

    TraceSpan got_span(TraceDomain::GOT, "direct_got_patch", "app_whitelist", true);

    long psz = sysconf(_SC_PAGESIZE);
    if (psz <= 0) psz = 4096;

    uint64_t char_mask[2] = {0, 0};
    for (size_t i = 0; i < spec_count; ++i) {
        unsigned char c0 = static_cast<unsigned char>(specs[i].symbol[0]);
        if (c0 < 128) {
            char_mask[c0 >> 6] |= (1ULL << (c0 & 63));
        }
    }

    uint32_t total_patched = 0;
    constexpr int kMaxRescanPasses = 8;
    for (int pass = 0; pass < kMaxRescanPasses; ++pass) {
        g_direct_got_pending.store(false, std::memory_order_seq_cst);

        std::vector<VmaProtEntry> vma_prots = capture_vma_prot_snapshot();
        DirectGotIterateCtx ctx{
            specs,
            spec_count,
            app_ranges,
            app_range_count,
            &vma_prots,
            static_cast<uintptr_t>(psz),
            {char_mask[0], char_mask[1]},
            0,
        };
        dl_iterate_phdr(direct_got_phdr_cb, &ctx);
        total_patched += ctx.patched_slots;

        if (!g_direct_got_pending.load(std::memory_order_seq_cst)) {
            char d[64];
            std::snprintf(d, sizeof(d), "patched_slots=%u libs=%zu",
                          total_patched, g_direct_got_bases.size());
            got_span.commit(d, static_cast<int64_t>(total_patched));
            g_direct_got_mtx.unlock();
            if (g_direct_got_pending.load(std::memory_order_seq_cst) && g_direct_got_mtx.try_lock()) {
                // 极少见的边界并发复扫直接再执行一次
                continue;
            }
            return total_patched;
        }
    }

    char d[64];
    std::snprintf(d, sizeof(d), "patched_slots=%u libs=%zu (max_passes)",
                  total_patched, g_direct_got_bases.size());
    got_span.commit(d, static_cast<int64_t>(total_patched));
    g_direct_got_mtx.unlock();
    return total_patched;
}

uint32_t get_direct_got_patched_lib_count() noexcept {
    std::lock_guard<std::mutex> lock(g_direct_got_mtx);
    return static_cast<uint32_t>(g_direct_got_bases.size());
}

} // namespace mirage
