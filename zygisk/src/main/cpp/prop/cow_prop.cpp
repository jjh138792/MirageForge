// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#include "prop/cow_prop.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include "core/config.hpp"
#include "prop/prop_trie.hpp"

#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#endif
#ifndef PR_SET_VMA_ANON_NAME
#define PR_SET_VMA_ANON_NAME 0
#endif

namespace mirage {

namespace {

// 记录已通过原生 Bionic 读回核验的属性键（供 COW 与 MountNS 两种模式共用）
std::unordered_set<std::string> g_native_prop_patched_keys;

constexpr uint8_t kPermR = 1u << 0;
constexpr uint8_t kPermW = 1u << 1;
constexpr uint8_t kPermX = 1u << 2;
constexpr uint8_t kPermS = 1u << 3;
constexpr uint8_t kPermP = 1u << 4;

struct MapRegion {
    uintptr_t start    = 0;
    uintptr_t end      = 0;
    uint64_t offset    = 0;
    uint64_t dev_inode = 0;
    uint8_t perms      = 0;
    std::string path;
};

struct MapsSnapshot {
    std::vector<MapRegion> regions;

    const MapRegion *find(uintptr_t addr) const noexcept {
        if (regions.empty()) return nullptr;
        auto it = std::upper_bound(
            regions.begin(), regions.end(), addr,
            [](uintptr_t a, const MapRegion &r) { return a < r.start; });
        if (it == regions.begin()) return nullptr;
        --it;
        return (addr >= it->start && addr < it->end) ? &(*it) : nullptr;
    }

    bool has_perm_range(uintptr_t addr, size_t len, uint8_t req_perm) const noexcept {
        if (addr == 0 || len == 0) return false;
        uintptr_t end_addr = addr + len;
        if (end_addr < addr) return false;

        uintptr_t cur = addr;
        while (cur < end_addr) {
            const MapRegion *r = find(cur);
            if (!r || (r->perms & req_perm) != req_perm) return false;
            if (r->end >= end_addr) return true;
            cur = r->end;
        }
        return true;
    }

    bool is_readable(uintptr_t addr, size_t len) const noexcept {
        return has_perm_range(addr, len, kPermR);
    }

    bool is_writable(uintptr_t addr, size_t len) const noexcept {
        return has_perm_range(addr, len, kPermR | kPermW);
    }
};

uint64_t pack_dev_inode(unsigned int maj, unsigned int min, unsigned long ino) noexcept {
    uint64_t d = static_cast<uint64_t>(makedev(maj, min));
    return (d << 40) ^ (static_cast<uint64_t>(ino) * 11400714819323198485ULL);
}

MapsSnapshot capture_maps_snapshot(
    FILE *(*orig_fopen_fn)(const char *, const char *),
    int (*orig_fclose_fn)(FILE *)) {
    MapsSnapshot snap;
    FILE *fp = orig_fopen_fn ? orig_fopen_fn("/proc/self/maps", "r") : std::fopen("/proc/self/maps", "r");
    if (!fp) return snap;

    snap.regions.reserve(512);
    char line[1024];
    while (std::fgets(line, sizeof(line), fp)) {
        uintptr_t s = 0, e = 0;
        unsigned long long off = 0;
        unsigned int dmaj = 0, dmin = 0;
        unsigned long ino = 0;
        char perm_s[8] = {0};
        int path_pos = 0;

        if (std::sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %7s %llx %x:%x %lu %n",
                        &s, &e, perm_s, &off, &dmaj, &dmin, &ino, &path_pos) < 7) {
            continue;
        }
        if (e <= s) continue;

        uint8_t perms = 0;
        if (perm_s[0] == 'r') perms |= kPermR;
        if (perm_s[1] == 'w') perms |= kPermW;
        if (perm_s[2] == 'x') perms |= kPermX;
        if (perm_s[3] == 's') perms |= kPermS;
        if (perm_s[3] == 'p') perms |= kPermP;

        char *p = line + path_pos;
        while (*p == ' ' || *p == '\t') ++p;
        size_t len = std::strlen(p);
        while (len > 0 && (p[len - 1] == '\n' || p[len - 1] == '\r')) p[--len] = '\0';

        MapRegion reg{};
        reg.start = s;
        reg.end = e;
        reg.offset = static_cast<uint64_t>(off);
        reg.dev_inode = (ino != 0) ? pack_dev_inode(dmaj, dmin, ino) : 0;
        reg.perms = perms;
        if (len > 0) reg.path.assign(p, len);
        snap.regions.push_back(std::move(reg));
    }

    if (orig_fclose_fn) orig_fclose_fn(fp); else std::fclose(fp);

    std::sort(snap.regions.begin(), snap.regions.end(),
              [](const MapRegion &a, const MapRegion &b) { return a.start < b.start; });
    return snap;
}

std::vector<PropAreaVmaInfo> extract_prop_vmas_from_snapshot(const MapsSnapshot &snap) {
    std::vector<PropAreaVmaInfo> vmas;
    for (const auto &r : snap.regions) {
        if ((r.perms & kPermR) == 0) continue;
        if (r.path.find("/__properties__/") == std::string::npos) continue;
        if (r.path.find(" (deleted)") != std::string::npos) continue;
        if (r.end <= r.start || (r.end - r.start) <= sizeof(PropAreaHeaderRaw)) continue;

        const auto *base = reinterpret_cast<const uint8_t *>(r.start);
        if (!is_valid_prop_area_header(base, static_cast<size_t>(r.end - r.start))) {
            continue;
        }

        PropAreaVmaInfo info{};
        info.start = r.start;
        info.end = r.end;
        info.offset = static_cast<uintptr_t>(r.offset);
        info.is_shared = (r.perms & kPermS) != 0;
        info.vma_path = r.path;
        info.ctx_name = prop_path_basename(r.path);
        vmas.push_back(std::move(info));
    }
    return vmas;
}

struct ExistingMatch {
    uintptr_t pi_addr;
    std::string key;
    std::string val;
};

#if defined(__aarch64__)

constexpr size_t kDefaultSynthPropAreaSize = 128u * 1024u;

struct ContextNodeTable {
    uintptr_t base        = 0;
    size_t count          = 0;
    size_t stride         = 0;
    size_t pa_off         = 0;
    int context_off       = -1;
    int no_access_off     = -1;
    uint32_t matched_non_null = 0;
    uint32_t distinct_areas   = 0;
};

const char *heap_strdup_forever(const char *s) noexcept {
    if (!s || s[0] == '\0') return nullptr;
    size_t n = std::strlen(s) + 1;
    char *mem = static_cast<char *>(std::malloc(n));
    if (!mem) return nullptr;
    std::memcpy(mem, s, n);
    return mem;
}

bool read_u64_safe(const MapsSnapshot &snap, uintptr_t addr, uint64_t *out) noexcept {
    if (!out || (addr & 7u) != 0 || !snap.is_readable(addr, sizeof(uint64_t))) return false;
    *out = *reinterpret_cast<const uint64_t *>(addr);
    return true;
}

bool read_cstr_safe(const MapsSnapshot &snap, uintptr_t addr, size_t max_len, std::string *out) {
    if (addr == 0 || !out) return false;
    const MapRegion *reg = snap.find(addr);
    if (!reg || (reg->perms & kPermR) == 0) return false;
    size_t avail = std::min<size_t>(max_len, static_cast<size_t>(reg->end - addr));
    if (avail == 0) return false;
    const char *p = reinterpret_cast<const char *>(addr);
    size_t n = strnlen(p, avail);
    if (n == 0 || n == avail) return false;
    out->assign(p, n);
    return true;
}

bool check_vma_line_clean(
    uintptr_t target_addr,
    const char *expected_name,
    bool require_readonly,
    FILE *(*orig_fopen_fn)(const char *, const char *),
    int (*orig_fclose_fn)(FILE *)) {
    FILE *fp = orig_fopen_fn ? orig_fopen_fn("/proc/self/maps", "r") : std::fopen("/proc/self/maps", "r");
    if (!fp) return false;

    bool ok = false;
    char line[1024];
    while (std::fgets(line, sizeof(line), fp)) {
        uintptr_t s = 0, e = 0;
        char perm_s[8] = {0};
        if (std::sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %7s", &s, &e, perm_s) < 3) continue;
        if (target_addr >= s && target_addr < e) {
            bool no_fault = (std::strstr(line, "<fault>") == nullptr);
            bool ro_ok = !require_readonly || (perm_s[0] == 'r' && perm_s[1] == '-' && perm_s[2] == '-');
            bool name_ok = (!expected_name || expected_name[0] == '\0' || std::strstr(line, expected_name) != nullptr);
            ok = no_fault && ro_ok && name_ok;
            break;
        }
    }

    if (orig_fclose_fn) orig_fclose_fn(fp); else std::fclose(fp);
    return ok;
}

// 先探针验证内核支持 PR_SET_VMA_ANON_NAME 且在堆常驻名称下不会出现 [anon:<fault>]
const char *probe_safe_anon_vma_name(
    FILE *(*orig_fopen_fn)(const char *, const char *),
    int (*orig_fclose_fn)(FILE *)) {
    static const char *s_heap_name = nullptr;
    static int s_probe_state = 0; // 0=未测, 1=可用, -1=不可用
    if (s_probe_state != 0) {
        return (s_probe_state == 1) ? s_heap_name : nullptr;
    }

    const char *name = heap_strdup_forever("linker_alloc");
    if (!name) {
        s_probe_state = -1;
        return nullptr;
    }

    void *probe = mmap(nullptr, kDefaultSynthPropAreaSize, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (probe == MAP_FAILED) {
        s_probe_state = -1;
        return nullptr;
    }

    bool ok = false;
    if (prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME,
              reinterpret_cast<unsigned long>(probe),
              static_cast<unsigned long>(kDefaultSynthPropAreaSize),
              reinterpret_cast<unsigned long>(name)) == 0) {
        ok = check_vma_line_clean(reinterpret_cast<uintptr_t>(probe), "linker_alloc", false,
                                  orig_fopen_fn, orig_fclose_fn);
    }
    munmap(probe, kDefaultSynthPropAreaSize);

    if (ok) {
        s_heap_name = name;
        s_probe_state = 1;
        return s_heap_name;
    }
    s_probe_state = -1;
    return nullptr;
}

// 探测当前 ROM 应用域必然可读的 context 名称，并返回堆常驻指针（对抗 ResetAccess() 回收）
const char *resolve_safe_heap_context_name(const std::vector<PropAreaVmaInfo> &vmas) {
    static const char *s_safe_ctx = nullptr;
    if (s_safe_ctx) return s_safe_ctx;

    static const char *const kPreferredCtxs[] = {
        "u:object_r:default_prop:s0",
        "u:object_r:exported_default_prop:s0",
        "u:object_r:build_prop:s0",
        "u:object_r:system_prop:s0",
        "default_prop",
        "exported_default_prop",
    };

    for (const char *ctx : kPreferredCtxs) {
        std::string p1 = std::string("/dev/__properties__/") + ctx;
        std::string p2 = std::string("/__properties__/") + ctx;
        if (access(p1.c_str(), R_OK) == 0 || access(p2.c_str(), R_OK) == 0) {
            s_safe_ctx = heap_strdup_forever(ctx);
            return s_safe_ctx;
        }
    }

    for (const auto &v : vmas) {
        if (!v.ctx_name.empty() && access(v.vma_path.c_str(), R_OK) == 0) {
            s_safe_ctx = heap_strdup_forever(v.ctx_name.c_str());
            return s_safe_ctx;
        }
    }
    return nullptr;
}

int64_t sign_extend(uint64_t val, unsigned bits) noexcept {
    uint64_t shift = 64u - bits;
    return static_cast<int64_t>(val << shift) >> shift;
}

void push_unique_addr(std::vector<uintptr_t> &vec, uintptr_t addr) {
    if (addr == 0 || (addr & 7u) != 0) return;
    if (std::find(vec.begin(), vec.end(), addr) == vec.end()) {
        vec.push_back(addr);
    }
}

bool is_same_libc_vptr(const MapsSnapshot &snap, uintptr_t vptr, uint64_t libc_dev_ino) noexcept {
    if (vptr == 0 || (vptr & 7u) != 0) return false;
    const MapRegion *r = snap.find(vptr);
    if (!r || (r->perms & kPermR) == 0) return false;
    if (libc_dev_ino != 0 && r->dev_inode != libc_dev_ino) return false;
    // vtable 通常位于 .data.rel.ro (r--p) 或 .rodata / .text
    return (r->perms & kPermW) == 0 || (r->perms & kPermX) != 0;
}

// 扫描 AArch64 函数体前 max_insns 条指令，提取 ADRP+ADD / ADRP+LDR / ADR 落点及尾跳转 B 目标
void scan_arm64_func_for_libc_globals(
    const MapsSnapshot &snap,
    uintptr_t func_addr,
    uint64_t libc_dev_ino,
    size_t max_insns,
    std::vector<uintptr_t> *out_libc_rw_addrs,
    std::vector<uintptr_t> *out_branch_targets,
    std::vector<size_t> *out_x0_ldr_offsets) {
    if (func_addr == 0 || (func_addr & 3u) != 0 || !snap.is_readable(func_addr, max_insns * 4)) {
        return;
    }

    uintptr_t reg_page[31] = {0};
    bool reg_has_page[31] = {false};

    for (size_t i = 0; i < max_insns; ++i) {
        uintptr_t pc = func_addr + i * 4;
        uint32_t insn = *reinterpret_cast<const uint32_t *>(pc);

        // 1. ADRP Xd, imm (op=1, bits[28:24]=10000)
        if ((insn & 0x9F000000u) == 0x90000000u) {
            uint32_t rd = insn & 0x1Fu;
            if (rd < 31) {
                uint64_t immlo = (insn >> 29) & 0x3u;
                uint64_t immhi = (insn >> 5) & 0x7FFFFu;
                int64_t imm = sign_extend((immhi << 2) | immlo, 21) << 12;
                reg_page[rd] = static_cast<uintptr_t>((static_cast<int64_t>(pc & ~0xFFFull)) + imm);
                reg_has_page[rd] = true;
            }
            continue;
        }

        // 2. ADR Xd, imm (op=0, bits[28:24]=10000)
        if ((insn & 0x9F000000u) == 0x10000000u) {
            uint32_t rd = insn & 0x1Fu;
            uint64_t immlo = (insn >> 29) & 0x3u;
            uint64_t immhi = (insn >> 5) & 0x7FFFFu;
            int64_t imm = sign_extend((immhi << 2) | immlo, 21);
            uintptr_t target = static_cast<uintptr_t>(static_cast<int64_t>(pc) + imm);
            const MapRegion *tr = snap.find(target);
            if (tr && (tr->perms & (kPermR | kPermW)) == (kPermR | kPermW) &&
                (libc_dev_ino == 0 || tr->dev_inode == libc_dev_ino)) {
                push_unique_addr(*out_libc_rw_addrs, target);
            }
            if (rd < 31) reg_has_page[rd] = false;
            continue;
        }

        // 3. ADD Xd, Xn, #imm12 (64-bit: 0x91000000)
        if ((insn & 0xFF800000u) == 0x91000000u) {
            uint32_t rd = insn & 0x1Fu;
            uint32_t rn = (insn >> 5) & 0x1Fu;
            uint32_t imm12 = (insn >> 10) & 0xFFFu;
            uint32_t sh = (insn >> 22) & 1u;
            uintptr_t off = static_cast<uintptr_t>(sh ? (imm12 << 12) : imm12);
            if (rn < 31 && reg_has_page[rn]) {
                uintptr_t target = reg_page[rn] + off;
                const MapRegion *tr = snap.find(target);
                if (tr && (tr->perms & (kPermR | kPermW)) == (kPermR | kPermW) &&
                    (libc_dev_ino == 0 || tr->dev_inode == libc_dev_ino)) {
                    push_unique_addr(*out_libc_rw_addrs, target);
                }
            }
            if (rd < 31) reg_has_page[rd] = false;
            continue;
        }

        // 4. LDR Xt, [Xn, #pimm] (64-bit unsigned offset: 0xF9400000)
        if ((insn & 0xFFC00000u) == 0xF9400000u) {
            uint32_t rt = insn & 0x1Fu;
            uint32_t rn = (insn >> 5) & 0x1Fu;
            uintptr_t uoff = static_cast<uintptr_t>(((insn >> 10) & 0xFFFu) * 8u);

            if (rn == 0 && out_x0_ldr_offsets && uoff <= 0x80) {
                if (std::find(out_x0_ldr_offsets->begin(), out_x0_ldr_offsets->end(), uoff) ==
                    out_x0_ldr_offsets->end()) {
                    out_x0_ldr_offsets->push_back(uoff);
                }
            }

            if (rn < 31 && reg_has_page[rn]) {
                uintptr_t slot = reg_page[rn] + uoff;
                uint64_t val = 0;
                if (read_u64_safe(snap, slot, &val)) {
                    const MapRegion *vr = snap.find(static_cast<uintptr_t>(val));
                    if (vr && (vr->perms & (kPermR | kPermW)) == (kPermR | kPermW) &&
                        (libc_dev_ino == 0 || vr->dev_inode == libc_dev_ino)) {
                        push_unique_addr(*out_libc_rw_addrs, static_cast<uintptr_t>(val));
                    }
                    const MapRegion *sr = snap.find(slot);
                    if (sr && (sr->perms & (kPermR | kPermW)) == (kPermR | kPermW) &&
                        (libc_dev_ino == 0 || sr->dev_inode == libc_dev_ino)) {
                        push_unique_addr(*out_libc_rw_addrs, slot);
                    }
                }
            }
            if (rt < 31) reg_has_page[rt] = false;
            continue;
        }

        // 5. 无条件 B / BL imm26
        if ((insn & 0xFC000000u) == 0x14000000u || (insn & 0xFC000000u) == 0x94000000u) {
            int64_t rel = sign_extend(insn & 0x03FFFFFFu, 26) << 2;
            uintptr_t tgt = static_cast<uintptr_t>(static_cast<int64_t>(pc) + rel);
            const MapRegion *tr = snap.find(tgt);
            if (tr && (tr->perms & kPermX) != 0 &&
                (libc_dev_ino == 0 || tr->dev_inode == libc_dev_ino)) {
                if (out_branch_targets &&
                    std::find(out_branch_targets->begin(), out_branch_targets->end(), tgt) ==
                        out_branch_targets->end()) {
                    out_branch_targets->push_back(tgt);
                }
            }
            if ((insn & 0xFC000000u) == 0x14000000u) {
                break; // 尾跳转 B 结束本函数扫描
            }
            continue;
        }

        // 6. RET 提前结束
        if (insn == 0xD65F03C0u) {
            break;
        }
    }
}

bool validate_context_node_layout(
    const MapsSnapshot &snap,
    uintptr_t array_base,
    size_t count,
    size_t stride,
    size_t pa_off,
    const std::unordered_set<uintptr_t> &valid_pa_starts,
    const std::unordered_set<uintptr_t> &anchor_pas,
    ContextNodeTable *out_tbl) {
    if (count < 8 || count > 4096 || (array_base & 7u) != 0) return false;
    if (stride < 0x18 || stride > 0x50 || pa_off < 0x08 || pa_off + 8 > stride) return false;

    size_t total_bytes = count * stride;
    if (!snap.is_readable(array_base, total_bytes)) return false;

    uint32_t non_null_hits = 0;
    bool hit_anchor = false;
    std::unordered_set<uintptr_t> seen_areas;
    seen_areas.reserve(32);

    uint32_t ctx_before_hits = 0;
    uint32_t no_access_zero_hits = 0;

    for (size_t i = 0; i < count; ++i) {
        uintptr_t node = array_base + i * stride;
        uint64_t pa_val = *reinterpret_cast<const uint64_t *>(node + pa_off);
        if (pa_val == 0) continue;

        uintptr_t pa = static_cast<uintptr_t>(pa_val);
        if (valid_pa_starts.find(pa) == valid_pa_starts.end()) {
            return false; // 严格不变量：任一非空 pa_ 必须精确命中 offset==0 的 /__properties__/ VMA
        }
        ++non_null_hits;
        seen_areas.insert(pa);
        if (anchor_pas.find(pa) != anchor_pas.end()) {
            hit_anchor = true;
        }

        if (pa_off >= 8) {
            uint64_t ctx_ptr = *reinterpret_cast<const uint64_t *>(node + pa_off - 8);
            std::string ctx_s;
            if (read_cstr_safe(snap, static_cast<uintptr_t>(ctx_ptr), 192, &ctx_s)) {
                if (ctx_s.rfind("u:object_r:", 0) == 0 || ctx_s.find("prop") != std::string::npos) {
                    ++ctx_before_hits;
                }
            }
        }
        if (pa_off + 8 < stride) {
            uint8_t na_byte = *reinterpret_cast<const uint8_t *>(node + pa_off + 8);
            if (na_byte == 0) {
                ++no_access_zero_hits;
            }
        }
    }

    if (non_null_hits < 3 || seen_areas.size() < 2 || !hit_anchor) {
        return false;
    }

    out_tbl->base = array_base;
    out_tbl->count = count;
    out_tbl->stride = stride;
    out_tbl->pa_off = pa_off;
    out_tbl->context_off = (pa_off >= 8 && ctx_before_hits == non_null_hits)
                               ? static_cast<int>(pa_off - 8)
                               : -1;
    out_tbl->no_access_off = (pa_off + 8 < stride && no_access_zero_hits == non_null_hits)
                                 ? static_cast<int>(pa_off + 8)
                                 : -1;
    out_tbl->matched_non_null = non_null_hits;
    out_tbl->distinct_areas = static_cast<uint32_t>(seen_areas.size());
    return true;
}

bool locate_bionic_context_node_table(
    const MapsSnapshot &snap,
    const prop_info *(*orig_find_fn)(const char *),
    const std::unordered_set<uintptr_t> &valid_pa_starts,
    const std::unordered_set<uintptr_t> &anchor_pas,
    ContextNodeTable *out_tbl) {
    if (!orig_find_fn || !out_tbl || valid_pa_starts.size() < 2 || anchor_pas.empty()) {
        return false;
    }

    uintptr_t find_addr = reinterpret_cast<uintptr_t>(orig_find_fn);
    const MapRegion *find_reg = snap.find(find_addr);
    if (!find_reg || (find_reg->perms & kPermX) == 0) return false;
    uint64_t libc_dev_ino = find_reg->dev_inode;

    std::vector<uintptr_t> libc_rw_addrs;
    std::vector<uintptr_t> branch_targets;
    std::vector<size_t> x0_ldr_offsets;

    scan_arm64_func_for_libc_globals(
        snap, find_addr, libc_dev_ino, 32,
        &libc_rw_addrs, &branch_targets, &x0_ldr_offsets);

    for (size_t i = 0; i < branch_targets.size() && i < 4; ++i) {
        scan_arm64_func_for_libc_globals(
            snap, branch_targets[i], libc_dev_ino, 32,
            &libc_rw_addrs, nullptr, &x0_ldr_offsets);
    }

    if (libc_rw_addrs.empty()) return false;

    // 汇总候选 backend 对象（兼容 SystemProperties 单例持有 ContextsSerialized* 与内联布局）
    std::vector<uintptr_t> backends;
    backends.reserve(32);

    auto consider_backend_ptr = [&](uintptr_t cand) {
        uint64_t first_qword = 0;
        if (!read_u64_safe(snap, cand, &first_qword)) return;
        if (is_same_libc_vptr(snap, static_cast<uintptr_t>(first_qword), libc_dev_ino)) {
            push_unique_addr(backends, cand);
        }
    };

    for (uintptr_t g : libc_rw_addrs) {
        // 1. 优先尝试函数体里观测到的 x0 LDR 偏移
        for (size_t off : x0_ldr_offsets) {
            uint64_t ptr = 0;
            if (read_u64_safe(snap, g + off, &ptr)) {
                consider_backend_ptr(static_cast<uintptr_t>(ptr));
            }
        }
        // 2. 扫描单例对象头部 0..0x48 内的后端指针（AOSP SystemProperties::contexts_ 通常在 +0/+8）
        for (size_t off = 0; off <= 0x48; off += 8) {
            uint64_t ptr = 0;
            if (read_u64_safe(snap, g + off, &ptr)) {
                consider_backend_ptr(static_cast<uintptr_t>(ptr));
            }
            // 同时尝试内联子对象本身（如 placement-new 在 SystemProperties::contexts_data_）
            consider_backend_ptr(g + off);
        }
        // 3. 兜底：无 vptr 精简实现直接扫单例本身
        push_unique_addr(backends, g);
    }

    for (uintptr_t backend : backends) {
        if (!snap.is_readable(backend, 0x20)) continue;

        for (size_t off = 0; off <= 0x80; off += 8) {
            uint64_t w0 = 0, w1 = 0;
            if (!read_u64_safe(snap, backend + off, &w0) ||
                !read_u64_safe(snap, backend + off + 8, &w1)) {
                continue;
            }

            // 兼容 (contexts_, num_contexts_) 与 (num_contexts_, contexts_) 两种字段顺序
            std::pair<uintptr_t, size_t> pairs[2] = {
                {static_cast<uintptr_t>(w0), static_cast<size_t>(w1)},
                {static_cast<uintptr_t>(w1), static_cast<size_t>(w0)},
            };

            for (const auto &pr : pairs) {
                uintptr_t arr_base = pr.first;
                size_t cnt = pr.second;
                if (cnt < 8 || cnt > 4096 || arr_base < 0x10000 || (arr_base & 7u) != 0) continue;
                if (!snap.is_writable(arr_base, cnt * 0x18)) continue;

                for (size_t stride = 0x18; stride <= 0x50; stride += 8) {
                    if (!snap.is_writable(arr_base, cnt * stride)) break;
                    for (size_t pa_off = 0x08; pa_off + 8 <= stride; pa_off += 8) {
                        ContextNodeTable candidate{};
                        if (validate_context_node_layout(
                                snap, arr_base, cnt, stride, pa_off,
                                valid_pa_starts, anchor_pas, &candidate)) {
                            *out_tbl = candidate;
                            return true;
                        }
                    }
                }
            }
        }
    }

    return false;
}

bool seal_and_name_anon_prop_area(
    void *area_ptr,
    size_t area_len,
    const char *safe_vma_name,
    FILE *(*orig_fopen_fn)(const char *, const char *),
    int (*orig_fclose_fn)(FILE *),
    bool *out_named_ok) {
    bool named = false;
    if (safe_vma_name) {
        if (prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME,
                  reinterpret_cast<unsigned long>(area_ptr),
                  static_cast<unsigned long>(area_len),
                  reinterpret_cast<unsigned long>(safe_vma_name)) == 0) {
            named = true;
        }
    }
    if (mprotect(area_ptr, area_len, PROT_READ) != 0) {
        return false;
    }
    bool clean = check_vma_line_clean(
        reinterpret_cast<uintptr_t>(area_ptr),
        named ? safe_vma_name : nullptr,
        /*require_readonly=*/true,
        orig_fopen_fn, orig_fclose_fn);
    if (out_named_ok) *out_named_ok = (named && clean);
    return clean;
}

// ============================================================================
// 新版零脏页匿名克隆 COW 主引擎（AArch64）：
// 原 /dev/__properties__/* 全程 r--s 0 写入，克隆至匿名页并原子切 ContextNode::pa_
// ============================================================================
bool try_apply_anon_redirect_cow(
    const MapsSnapshot &snap,
    const std::vector<PropAreaVmaInfo> &vmas,
    const std::unordered_set<uintptr_t> &anchor_pas,
    const std::vector<std::vector<ExistingMatch>> &vma_existing,
    const std::vector<std::vector<std::pair<std::string, std::string>>> &vma_missing,
    const std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> &unmapped_groups,
    const prop_info *(*orig_find_fn)(const char *),
    void (*orig_read_cb_fn)(const prop_info *, T_NativeReadCb, void *),
    int (*orig_get_fn)(const char *, char *),
    FILE *(*orig_fopen_fn)(const char *, const char *),
    int (*orig_fclose_fn)(FILE *),
    NativePropSpoofStats *out_stats) {
    std::unordered_set<uintptr_t> valid_pa_starts;
    valid_pa_starts.reserve(vmas.size() * 2);
    for (const auto &v : vmas) {
        if (v.offset == 0) {
            valid_pa_starts.insert(v.start);
        }
    }

    ContextNodeTable tbl{};
    if (!locate_bionic_context_node_table(snap, orig_find_fn, valid_pa_starts, anchor_pas, &tbl)) {
        return false;
    }

    // 建立 orig_pa -> ContextNode 索引列表映射（少数 ROM 多个 context 可能共享或各持独立槽）
    std::unordered_map<uintptr_t, std::vector<size_t>> pa_to_nodes;
    std::vector<size_t> null_nodes;
    pa_to_nodes.reserve(tbl.matched_non_null * 2);
    for (size_t idx = 0; idx < tbl.count; ++idx) {
        uintptr_t node = tbl.base + idx * tbl.stride;
        uint64_t pa_val = *reinterpret_cast<const uint64_t *>(node + tbl.pa_off);
        if (pa_val != 0) {
            pa_to_nodes[static_cast<uintptr_t>(pa_val)].push_back(idx);
        } else {
            null_nodes.push_back(idx);
        }
    }

    const char *safe_vma_name = probe_safe_anon_vma_name(orig_fopen_fn, orig_fclose_fn);
    const char *safe_ctx_name = resolve_safe_heap_context_name(vmas);

    NativePropSpoofStats stats{};
    stats.used_anon_redirect = true;
    stats.vma_named_ok = (safe_vma_name != nullptr);

    // 1. 已映射属性区：匿名页克隆 -> 覆写/尾插 -> 命名并只读封印 -> 原子切 ContextNode::pa_ 与 context_
    for (size_t i = 0; i < vmas.size(); ++i) {
        if (vma_existing[i].empty() && vma_missing[i].empty()) continue;

        const auto &vma = vmas[i];
        auto nit = pa_to_nodes.find(vma.start);
        if (nit == pa_to_nodes.end() || nit->second.empty()) {
            stats.skipped_props += static_cast<uint32_t>(vma_existing[i].size() + vma_missing[i].size());
            continue;
        }

        size_t vma_len = static_cast<size_t>(vma.end - vma.start);
        void *clone_mem = mmap(nullptr, vma_len, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (clone_mem == MAP_FAILED) {
            stats.skipped_props += static_cast<uint32_t>(vma_existing[i].size() + vma_missing[i].size());
            continue;
        }

        std::memcpy(clone_mem, reinterpret_cast<const void *>(vma.start), vma_len);

        uintptr_t clone_base = reinterpret_cast<uintptr_t>(clone_mem);
        auto *hdr = reinterpret_cast<PropAreaHeaderRaw *>(clone_base);
        uint8_t *area_data = reinterpret_cast<uint8_t *>(clone_base) + sizeof(PropAreaHeaderRaw);
        const size_t data_cap = vma_len - sizeof(PropAreaHeaderRaw);
        uint32_t direct_patched = 0;
        uint32_t local_touched = 0;

        for (const auto &ex : vma_existing[i]) {
            if (ex.pi_addr < vma.start + sizeof(PropAreaHeaderRaw) ||
                ex.pi_addr + kPropInfoHdrSize + ex.key.size() + 1 > vma.end) {
                ++stats.skipped_props;
                continue;
            }
            uint32_t pi_off = static_cast<uint32_t>(ex.pi_addr - (vma.start + sizeof(PropAreaHeaderRaw)));
            auto *pi = reinterpret_cast<PropInfoRaw *>(area_data + pi_off);
            if (std::memcmp(pi->name, ex.key.data(), ex.key.size() + 1) != 0) {
                ++stats.skipped_props;
                continue;
            }
            if (write_prop_info_value(hdr, area_data, data_cap, pi_off, ex.val, /*allow_alloc_long=*/true)) {
                ++stats.patched_existing;
                ++direct_patched;
                ++local_touched;
            } else {
                ++stats.skipped_props;
            }
        }

        PropAreaPatchResult pres{};
        if (!vma_missing[i].empty()) {
            pres = patch_prop_area_buffer(
                static_cast<uint8_t *>(clone_mem),
                vma_len,
                vma_missing[i],
                /*allow_insert=*/true
            );
            stats.patched_existing += pres.patched_existing;
            stats.inserted_new     += pres.inserted_new;
            stats.skipped_props    += pres.skipped;
            local_touched          += pres.patched_existing + pres.inserted_new;
        }

        if (local_touched == 0) {
            munmap(clone_mem, vma_len);
            continue;
        }

        if (direct_patched > 0 && pres.patched_existing == 0 && pres.inserted_new == 0) {
            __atomic_fetch_add(&hdr->serial, 2u, __ATOMIC_RELEASE);
        }

        bool named_ok = false;
        if (!seal_and_name_anon_prop_area(clone_mem, vma_len, safe_vma_name,
                                          orig_fopen_fn, orig_fclose_fn, &named_ok)) {
            munmap(clone_mem, vma_len);
            stats.skipped_props += local_touched;
            continue;
        }
        if (!named_ok) stats.vma_named_ok = false;

        // 原子切 ContextNode::pa_ 至匿名克隆页，并改标 context_ 对抗 ResetAccess()
        for (size_t node_idx : nit->second) {
            uintptr_t node = tbl.base + node_idx * tbl.stride;
            auto *pa_slot = reinterpret_cast<uintptr_t *>(node + tbl.pa_off);
            __atomic_store_n(pa_slot, clone_base, __ATOMIC_RELEASE);

            if (tbl.context_off >= 0 && safe_ctx_name) {
                auto *ctx_slot = reinterpret_cast<const char **>(node + static_cast<size_t>(tbl.context_off));
                __atomic_store_n(ctx_slot, safe_ctx_name, __ATOMIC_RELEASE);
            }
            if (tbl.no_access_off >= 0) {
                auto *na_slot = reinterpret_cast<uint8_t *>(node + static_cast<size_t>(tbl.no_access_off));
                __atomic_store_n(na_slot, static_cast<uint8_t>(0), __ATOMIC_RELEASE);
            }
        }
        ++stats.remapped_vmas;
    }

    // 2. 不可读分区进程内空区合成（针对宿主未映射的显式跨品牌/自定义属性）
    if (!unmapped_groups.empty() && !null_nodes.empty()) {
        std::unordered_set<size_t> used_null_slots;

        for (const auto &grp : unmapped_groups) {
            const std::string &target_ctx = grp.first;
            const auto &kvs = grp.second;
            if (kvs.empty()) continue;

            void *synth_mem = mmap(nullptr, kDefaultSynthPropAreaSize, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (synth_mem == MAP_FAILED) {
                stats.skipped_props += static_cast<uint32_t>(kvs.size());
                continue;
            }

            auto *hdr = static_cast<PropAreaHeaderRaw *>(synth_mem);
            hdr->bytes_used = static_cast<uint32_t>(kPropBtHdrSize);
            hdr->serial     = 0;
            hdr->magic      = kPropAreaMagic;
            hdr->version    = kPropAreaVersion;

            PropAreaPatchResult pres = patch_prop_area_buffer(
                static_cast<uint8_t *>(synth_mem),
                kDefaultSynthPropAreaSize,
                kvs,
                /*allow_insert=*/true
            );
            if (pres.inserted_new == 0 && pres.patched_existing == 0) {
                munmap(synth_mem, kDefaultSynthPropAreaSize);
                stats.skipped_props += static_cast<uint32_t>(kvs.size());
                continue;
            }

            uintptr_t synth_base = reinterpret_cast<uintptr_t>(synth_mem);
            uintptr_t synth_end  = synth_base + kDefaultSynthPropAreaSize;
            const std::string &probe_key = kvs[0].first;

            // 构建探测序：若能按 target_ctx 精准匹配到空槽优先试它，其余空槽兜底
            std::vector<size_t> probe_order;
            probe_order.reserve(null_nodes.size());
            if (!target_ctx.empty() && tbl.context_off >= 0) {
                for (size_t idx : null_nodes) {
                    if (used_null_slots.count(idx)) continue;
                    uintptr_t node = tbl.base + idx * tbl.stride;
                    uint64_t cptr = *reinterpret_cast<const uint64_t *>(node + static_cast<size_t>(tbl.context_off));
                    std::string cs;
                    if (read_cstr_safe(snap, static_cast<uintptr_t>(cptr), 192, &cs) && cs == target_ctx) {
                        probe_order.push_back(idx);
                    }
                }
            }
            for (size_t idx : null_nodes) {
                if (used_null_slots.count(idx)) continue;
                if (std::find(probe_order.begin(), probe_order.end(), idx) == probe_order.end()) {
                    probe_order.push_back(idx);
                }
            }

            bool bound = false;
            for (size_t idx : probe_order) {
                uintptr_t node = tbl.base + idx * tbl.stride;
                auto *pa_slot = reinterpret_cast<uintptr_t *>(node + tbl.pa_off);
                uint8_t saved_na = 0;
                uint8_t *na_slot = nullptr;
                if (tbl.no_access_off >= 0) {
                    na_slot = reinterpret_cast<uint8_t *>(node + static_cast<size_t>(tbl.no_access_off));
                    saved_na = __atomic_load_n(na_slot, __ATOMIC_ACQUIRE);
                    __atomic_store_n(na_slot, static_cast<uint8_t>(0), __ATOMIC_RELEASE);
                }

                __atomic_store_n(pa_slot, synth_base, __ATOMIC_RELEASE);

                const prop_info *hit_pi = orig_find_fn(probe_key.c_str());
                uintptr_t hit_addr = reinterpret_cast<uintptr_t>(hit_pi);
                if (hit_addr >= synth_base + sizeof(PropAreaHeaderRaw) && hit_addr < synth_end) {
                    bool named_ok = false;
                    if (seal_and_name_anon_prop_area(synth_mem, kDefaultSynthPropAreaSize, safe_vma_name,
                                                     orig_fopen_fn, orig_fclose_fn, &named_ok)) {
                        if (tbl.context_off >= 0 && safe_ctx_name) {
                            auto *ctx_slot = reinterpret_cast<const char **>(node + static_cast<size_t>(tbl.context_off));
                            __atomic_store_n(ctx_slot, safe_ctx_name, __ATOMIC_RELEASE);
                        }
                        if (!named_ok) stats.vma_named_ok = false;
                        used_null_slots.insert(idx);
                        stats.inserted_new += pres.inserted_new;
                        stats.patched_existing += pres.patched_existing;
                        stats.skipped_props += pres.skipped;
                        ++stats.synthesized_areas;
                        bound = true;
                        break;
                    }
                }

                // 未命中或封印失败，立即恢复原空槽
                __atomic_store_n(pa_slot, static_cast<uintptr_t>(0), __ATOMIC_RELEASE);
                if (na_slot) {
                    __atomic_store_n(na_slot, saved_na, __ATOMIC_RELEASE);
                }
            }

            if (!bound) {
                munmap(synth_mem, kDefaultSynthPropAreaSize);
                stats.skipped_props += static_cast<uint32_t>(kvs.size());
            }
        }
    }

    if (stats.remapped_vmas == 0 && stats.synthesized_areas == 0) {
        return false;
    }

    stats.verified_ok = verify_native_prop_spoof(orig_find_fn, orig_read_cb_fn, orig_get_fn);
    if (stats.verified_ok == 0) {
        return false;
    }

    char diag_buf[160];
    std::snprintf(diag_buf, sizeof(diag_buf),
                  "cow_anon(vmas=%u,synth=%u,ins=%u,stride=0x%zx,ctx=%d,name=%d)",
                  stats.remapped_vmas,
                  stats.synthesized_areas,
                  stats.inserted_new,
                  tbl.stride,
                  tbl.context_off >= 0 ? 1 : 0,
                  stats.vma_named_ok ? 1 : 0);
    stats.diag = diag_buf;
    *out_stats = std::move(stats);
    return true;
}

#endif // defined(__aarch64__)

// ============================================================================
// 兜底引擎：原地 MAP_PRIVATE | MAP_FIXED 重映射（非 AArch64 或高度魔改 Bionic 时启用）
// ============================================================================
NativePropSpoofStats apply_inplace_cow_fallback(
    const std::vector<PropAreaVmaInfo> &vmas,
    const std::vector<std::vector<ExistingMatch>> &vma_existing,
    const std::vector<std::vector<std::pair<std::string, std::string>>> &vma_missing,
    uint32_t prior_skipped,
    const prop_info *(*orig_find_fn)(const char *),
    void (*orig_read_cb_fn)(const prop_info *, T_NativeReadCb, void *),
    int (*orig_get_fn)(const char *, char *)) {
    NativePropSpoofStats stats{};
    stats.skipped_props = prior_skipped;
    stats.used_anon_redirect = false;

    for (size_t i = 0; i < vmas.size(); ++i) {
        if (vma_existing[i].empty() && vma_missing[i].empty()) continue;

        const auto &vma = vmas[i];
        size_t vma_len = static_cast<size_t>(vma.end - vma.start);
        bool writable = false;

        if (vma.is_shared) {
            int pfd = open_prop_backing_file_ro(vma.vma_path);
            if (pfd < 0) {
                stats.skipped_props += static_cast<uint32_t>(vma_existing[i].size() + vma_missing[i].size());
                continue;
            }
            void *remapped = mmap(
                reinterpret_cast<void *>(vma.start),
                vma_len,
                PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_FIXED,
                pfd,
                static_cast<off_t>(vma.offset)
            );
            close(pfd);
            if (remapped == MAP_FAILED || reinterpret_cast<uintptr_t>(remapped) != vma.start) {
                stats.skipped_props += static_cast<uint32_t>(vma_existing[i].size() + vma_missing[i].size());
                continue;
            }
            writable = true;
        } else {
            if (mprotect(reinterpret_cast<void *>(vma.start), vma_len, PROT_READ | PROT_WRITE) == 0) {
                writable = true;
            }
        }

        if (!writable) {
            stats.skipped_props += static_cast<uint32_t>(vma_existing[i].size() + vma_missing[i].size());
            continue;
        }

        ++stats.remapped_vmas;

        auto *hdr = reinterpret_cast<PropAreaHeaderRaw *>(vma.start);
        uint8_t *area_data = reinterpret_cast<uint8_t *>(vma.start) + sizeof(PropAreaHeaderRaw);
        const size_t data_cap = vma_len - sizeof(PropAreaHeaderRaw);
        uint32_t direct_patched = 0;

        for (const auto &ex : vma_existing[i]) {
            if (ex.pi_addr < vma.start + sizeof(PropAreaHeaderRaw) ||
                ex.pi_addr + kPropInfoHdrSize + ex.key.size() + 1 > vma.end) {
                ++stats.skipped_props;
                continue;
            }
            auto *pi = reinterpret_cast<PropInfoRaw *>(ex.pi_addr);
            if (std::memcmp(pi->name, ex.key.data(), ex.key.size() + 1) != 0) {
                ++stats.skipped_props;
                continue;
            }
            uint32_t pi_off = static_cast<uint32_t>(ex.pi_addr - (vma.start + sizeof(PropAreaHeaderRaw)));
            if (write_prop_info_value(hdr, area_data, data_cap, pi_off, ex.val, /*allow_alloc_long=*/true)) {
                ++stats.patched_existing;
                ++direct_patched;
            } else {
                ++stats.skipped_props;
            }
        }

        PropAreaPatchResult pres{};
        if (!vma_missing[i].empty()) {
            pres = patch_prop_area_buffer(
                reinterpret_cast<uint8_t *>(vma.start),
                vma_len,
                vma_missing[i],
                /*allow_insert=*/true
            );
            stats.patched_existing += pres.patched_existing;
            stats.inserted_new     += pres.inserted_new;
            stats.skipped_props    += pres.skipped;
        }

        if (direct_patched > 0 && pres.patched_existing == 0 && pres.inserted_new == 0) {
            __atomic_fetch_add(&hdr->serial, 2u, __ATOMIC_RELEASE);
        }

        mprotect(reinterpret_cast<void *>(vma.start), vma_len, PROT_READ);
    }

    stats.verified_ok = verify_native_prop_spoof(orig_find_fn, orig_read_cb_fn, orig_get_fn);
    char diag_buf[96];
    std::snprintf(diag_buf, sizeof(diag_buf),
                  "cow_inplace(vmas=%u,ins=%u)",
                  stats.remapped_vmas, stats.inserted_new);
    stats.diag = diag_buf;
    return stats;
}

} // namespace

bool is_native_prop_patched(const char *name) noexcept {
    if (!name || g_native_prop_patched_keys.empty()) return false;
    return g_native_prop_patched_keys.find(name) != g_native_prop_patched_keys.end();
}

std::vector<PropAreaVmaInfo> scan_self_prop_area_vmas(
    FILE *(*orig_fopen_fn)(const char *, const char *),
    int (*orig_fclose_fn)(FILE *)) {
    MapsSnapshot snap = capture_maps_snapshot(orig_fopen_fn, orig_fclose_fn);
    return extract_prop_vmas_from_snapshot(snap);
}

uint32_t verify_native_prop_spoof(
    const prop_info *(*orig_find_fn)(const char *),
    void (*orig_read_cb_fn)(const prop_info *, T_NativeReadCb, void *),
    int (*orig_get_fn)(const char *, char *)) {
    g_native_prop_patched_keys.clear();
    if (!orig_find_fn) return 0;

    uint32_t ok_cnt = 0;
    for (const auto &kv : g_cfg.build.prop_map) {
        const prop_info *pi = orig_find_fn(kv.first.c_str());
        if (!pi) continue;

        std::string actual;
        if (orig_read_cb_fn) {
            auto reader = [](void *c, const char *, const char *val, uint32_t) {
                if (val) *static_cast<std::string *>(c) = val;
            };
            orig_read_cb_fn(pi, reader, &actual);
        } else if (orig_get_fn) {
            char buf[PROP_VALUE_MAX] = {0};
            if (orig_get_fn(kv.first.c_str(), buf) >= 0) actual = buf;
        }

        if (actual == kv.second) {
            g_native_prop_patched_keys.insert(kv.first);
            ++ok_cnt;
        }
    }
    return ok_cnt;
}

NativePropSpoofStats apply_cow_prop_spoof(
    const prop_info *(*orig_find_fn)(const char *),
    void (*orig_read_cb_fn)(const prop_info *, T_NativeReadCb, void *),
    int (*orig_get_fn)(const char *, char *),
    FILE *(*orig_fopen_fn)(const char *, const char *),
    int (*orig_fclose_fn)(FILE *)) {
    NativePropSpoofStats stats{};
    if (!g_cfg.build.enabled || !orig_find_fn || g_cfg.build.prop_map.empty()) {
        return stats;
    }

    // 绝对 0 改动安全闸门：不允许在 Zygote 本体 (ppid <= 1) 执行属性区重映射
    if (getppid() <= 1) {
        return stats;
    }

    ErrnoRestorer errno_guard;

    // 1. 先预热全部待改键与跨分区基准键，触发 Bionic 懒加载属性区映射，再一次性拍 maps 快照
    std::vector<ExistingMatch> existing;
    std::vector<std::pair<std::string, std::string>> missing;
    existing.reserve(g_cfg.build.prop_map.size());

    for (const auto &kv : g_cfg.build.prop_map) {
        if (kv.first.empty()) continue;
        const prop_info *pi = orig_find_fn(kv.first.c_str());
        if (pi) {
            existing.push_back({reinterpret_cast<uintptr_t>(pi), kv.first, kv.second});
        } else {
            missing.emplace_back(kv.first, kv.second);
        }
    }

    static const char *const kAnchorKeys[] = {
        "ro.build.id",
        "ro.product.model",
        "ro.build.fingerprint",
        "ro.hardware",
        "ro.debuggable",
    };
    std::vector<uintptr_t> anchor_pi_addrs;
    anchor_pi_addrs.reserve(8);
    for (const char *ak : kAnchorKeys) {
        const prop_info *api = orig_find_fn(ak);
        if (api) anchor_pi_addrs.push_back(reinterpret_cast<uintptr_t>(api));
    }
    if (anchor_pi_addrs.empty() && !existing.empty()) {
        anchor_pi_addrs.push_back(existing[0].pi_addr);
    }

    // 2. 一次性获取有序 /proc/self/maps 快照并提取全部 /__properties__/ VMA
    MapsSnapshot snap = capture_maps_snapshot(orig_fopen_fn, orig_fclose_fn);
    std::vector<PropAreaVmaInfo> vmas = extract_prop_vmas_from_snapshot(snap);
    if (vmas.empty()) {
        stats.skipped_props = static_cast<uint32_t>(g_cfg.build.prop_map.size());
        return stats;
    }

    std::unordered_set<uintptr_t> anchor_pas;
    for (uintptr_t a_pi : anchor_pi_addrs) {
        for (const auto &v : vmas) {
            if (v.offset == 0 && a_pi >= v.start + sizeof(PropAreaHeaderRaw) && a_pi < v.end) {
                anchor_pas.insert(v.start);
                break;
            }
        }
    }

    std::unordered_map<std::string, size_t> ctx_to_vma_idx;
    for (size_t i = 0; i < vmas.size(); ++i) {
        ctx_to_vma_idx[vmas[i].ctx_name] = i;
    }

    std::vector<std::vector<ExistingMatch>> vma_existing(vmas.size());
    std::vector<std::vector<std::pair<std::string, std::string>>> vma_missing(vmas.size());
    std::unordered_map<std::string, std::vector<std::pair<std::string, std::string>>> unmapped_by_ctx;
    uint32_t unplaced_existing = 0;

    for (auto &ex : existing) {
        bool placed = false;
        for (size_t i = 0; i < vmas.size(); ++i) {
            if (ex.pi_addr >= vmas[i].start + sizeof(PropAreaHeaderRaw) && ex.pi_addr < vmas[i].end) {
                vma_existing[i].push_back(std::move(ex));
                placed = true;
                break;
            }
        }
        if (!placed) ++unplaced_existing;
    }

    if (!missing.empty()) {
        PropertyInfoContextResolver resolver;
        bool has_resolver = resolver.load_and_verify();

        size_t default_vma_idx = vmas.size();
        for (const char *def_ctx : {"u:object_r:default_prop:s0", "u:object_r:exported_default_prop:s0"}) {
            auto it = ctx_to_vma_idx.find(def_ctx);
            if (it != ctx_to_vma_idx.end()) {
                default_vma_idx = it->second;
                break;
            }
        }

        for (const auto &mk : missing) {
            if (has_resolver) {
                std::string ctx = resolver.resolve_context(mk.first);
                if (!ctx.empty()) {
                    auto it = ctx_to_vma_idx.find(ctx);
                    if (it != ctx_to_vma_idx.end()) {
                        vma_missing[it->second].emplace_back(mk.first, mk.second);
                    } else {
                        // 目标上下文在当前进程未映射（如不可读 OEM 分区），交由匿名空区合成处理
                        unmapped_by_ctx[ctx].emplace_back(mk.first, mk.second);
                    }
                    continue;
                }
            }
            if (default_vma_idx < vmas.size()) {
                vma_missing[default_vma_idx].emplace_back(mk.first, mk.second);
            } else {
                unmapped_by_ctx[""].emplace_back(mk.first, mk.second);
            }
        }
    }

    std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> unmapped_groups;
    unmapped_groups.reserve(unmapped_by_ctx.size());
    for (auto &kv : unmapped_by_ctx) {
        unmapped_groups.emplace_back(kv.first, std::move(kv.second));
    }

#if defined(__aarch64__)
    // 3. 优先走新版零脏页匿名克隆 + ContextNode::pa_ 重定向引擎
    NativePropSpoofStats anon_stats{};
    if (try_apply_anon_redirect_cow(
            snap, vmas, anchor_pas, vma_existing, vma_missing, unmapped_groups,
            orig_find_fn, orig_read_cb_fn, orig_get_fn, orig_fopen_fn, orig_fclose_fn,
            &anon_stats)) {
        anon_stats.skipped_props += unplaced_existing;
        return anon_stats;
    }
#endif

    // 4. 自动回退：原地 MAP_PRIVATE | MAP_FIXED 重映射
    uint32_t fallback_skipped = unplaced_existing;
    for (const auto &grp : unmapped_groups) {
        fallback_skipped += static_cast<uint32_t>(grp.second.size());
    }
    return apply_inplace_cow_fallback(
        vmas, vma_existing, vma_missing, fallback_skipped,
        orig_find_fn, orig_read_cb_fn, orig_get_fn);
}

} // namespace mirage
