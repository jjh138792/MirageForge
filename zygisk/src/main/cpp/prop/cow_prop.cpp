// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#include "prop/cow_prop.hpp"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include "core/blackbox.hpp"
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
// 读路径先经原子标志快筛，再走 pthread_rwlock 共享读锁，消除多线程 Hook 并发数据竞争
pthread_rwlock_t g_native_prop_patched_rwlock = PTHREAD_RWLOCK_INITIALIZER;
std::atomic<bool> g_native_prop_patched_any{false};
std::unordered_set<std::string> g_native_prop_patched_keys;

constexpr uint8_t kPermR = 1u << 0;
constexpr uint8_t kPermW = 1u << 1;
constexpr uint8_t kPermX = 1u << 2;
constexpr uint8_t kPermS = 1u << 3;
constexpr uint8_t kPermP = 1u << 4;

inline uintptr_t untag_addr(uintptr_t addr) noexcept {
#if defined(__aarch64__)
    return addr & 0x00FFFFFFFFFFFFFFULL;
#else
    return addr;
#endif
}

struct MapRegion {
    uintptr_t start    = 0;
    uintptr_t end      = 0;
    uint64_t offset    = 0;
    uint64_t dev_inode = 0;
    uint8_t perms      = 0;
    std::string path;
};

struct AddrRange {
    uintptr_t start = 0;
    uintptr_t end   = 0;
};

struct PropSmapsSummary {
    uint32_t total_vmas   = 0;
    uint32_t shared_vmas  = 0;
    uint32_t private_vmas = 0;
    uint64_t priv_dirty_kb = 0;
};

struct MapsSnapshot {
    std::vector<MapRegion> regions;

    const MapRegion *find(uintptr_t raw_addr) const noexcept {
        if (regions.empty()) return nullptr;
        uintptr_t addr = untag_addr(raw_addr);
        auto it = std::upper_bound(
            regions.begin(), regions.end(), addr,
            [](uintptr_t a, const MapRegion &r) { return a < r.start; });
        if (it == regions.begin()) return nullptr;
        --it;
        return (addr >= it->start && addr < it->end) ? &(*it) : nullptr;
    }

    bool has_perm_range(uintptr_t raw_addr, size_t len, uint8_t req_perm) const noexcept {
        uintptr_t addr = untag_addr(raw_addr);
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

// 采集 /__properties__/ 区间物理权限与真实私有脏页（仅当黑匣子已挂载时执行）
PropSmapsSummary inspect_self_prop_smaps(
    FILE *(*orig_fopen_fn)(const char *, const char *),
    int (*orig_fclose_fn)(FILE *)) {
    PropSmapsSummary out{};
    if (!blackbox_is_attached()) return out;

    FILE *fp = orig_fopen_fn ? orig_fopen_fn("/proc/self/smaps", "r") : std::fopen("/proc/self/smaps", "r");
    if (!fp) return out;

    bool in_private_prop = false;
    char line[512];
    while (std::fgets(line, sizeof(line), fp)) {
        char c0 = line[0];
        bool is_hdr = ((c0 >= '0' && c0 <= '9') || (c0 >= 'a' && c0 <= 'f')) &&
                      (std::strchr(line, '-') != nullptr);
        if (is_hdr) {
            in_private_prop = false;
            if (std::strstr(line, "/__properties__/") != nullptr) {
                ++out.total_vmas;
                const char *sp = std::strchr(line, ' ');
                if (sp && sp[1] && sp[2] && sp[3] && sp[4]) {
                    if (sp[4] == 's') {
                        ++out.shared_vmas;
                    } else if (sp[4] == 'p') {
                        ++out.private_vmas;
                        in_private_prop = true;
                    }
                }
            }
        } else if (in_private_prop && std::strncmp(line, "Private_Dirty:", 14) == 0) {
            out.priv_dirty_kb += static_cast<uint64_t>(std::strtoull(line + 14, nullptr, 10));
        }
    }
    if (orig_fclose_fn) orig_fclose_fn(fp); else std::fclose(fp);
    return out;
}

std::string read_native_prop_value(
    const prop_info *pi,
    const char *key,
    void (*orig_read_cb_fn)(const prop_info *, T_NativeReadCb, void *),
    int (*orig_get_fn)(const char *, char *)) {
    std::string val;
    if (pi && orig_read_cb_fn) {
        auto reader = [](void *c, const char *, const char *v, uint32_t) {
            if (v) *static_cast<std::string *>(c) = v;
        };
        orig_read_cb_fn(pi, reader, &val);
    } else if (key && orig_get_fn) {
        char buf[PROP_VALUE_MAX] = {0};
        if (orig_get_fn(key, buf) >= 0) val = buf;
    }
    return val;
}

void emit_prop_before_after_diff(
    const char *mode_tag,
    const std::unordered_map<std::string, std::string> &old_vals,
    const prop_info *(*orig_find_fn)(const char *),
    void (*orig_read_cb_fn)(const prop_info *, T_NativeReadCb, void *),
    int (*orig_get_fn)(const char *, char *)) {
    if (!blackbox_is_attached() || !orig_find_fn) return;

    uint32_t ok_cnt = 0;
    uint32_t mismatch_cnt = 0;
    uint32_t logged_ok = 0;
    constexpr uint32_t kMaxOkPropDiffLines = 180;

    for (const auto &kv : g_cfg.build.prop_map) {
        const prop_info *pi = orig_find_fn(kv.first.c_str());
        if (!pi) {
            if (!g_cfg.build.is_patch_only_prop(kv.first)) {
                ++mismatch_cnt;
                char d[112];
                std::snprintf(d, sizeof(d), "missing_after want=%s", kv.second.c_str());
                blackbox_write_record(
                    TraceLevel::WARN, TraceDomain::DIFF, TraceKind::DIFF_PROP,
                    mode_tag, kv.first.c_str(), d, 0, -1);
            }
            continue;
        }
        std::string actual = read_native_prop_value(pi, kv.first.c_str(), orig_read_cb_fn, orig_get_fn);
        auto oit = old_vals.find(kv.first);
        const char *old_s = (oit != old_vals.end()) ? oit->second.c_str() : "<absent>";

        if (actual == kv.second) {
            ++ok_cnt;
            if (logged_ok < kMaxOkPropDiffLines) {
                ++logged_ok;
                char d[112];
                std::snprintf(d, sizeof(d), "%s -> %s [OK]", old_s, actual.c_str());
                blackbox_write_record(
                    TraceLevel::DEBUG, TraceDomain::DIFF, TraceKind::DIFF_PROP,
                    mode_tag, kv.first.c_str(), d, 0, 1);
            }
        } else {
            ++mismatch_cnt;
            char d[112];
            std::snprintf(d, sizeof(d), "%s -> %s (want=%s) [MISMATCH]",
                          old_s, actual.c_str(), kv.second.c_str());
            blackbox_write_record(
                TraceLevel::WARN, TraceDomain::DIFF, TraceKind::DIFF_PROP,
                mode_tag, kv.first.c_str(), d, 0, -1);
        }
    }

    char sum[112];
    std::snprintf(sum, sizeof(sum), "verified=%u mismatch=%u logged_ok=%u",
                  ok_cnt, mismatch_cnt, logged_ok);
    blackbox_write_record(
        mismatch_cnt > 0 ? TraceLevel::WARN : TraceLevel::INFO,
        TraceDomain::DIFF, TraceKind::DIFF_PROP,
        mode_tag, "prop_diff_summary", sum, 0, ok_cnt);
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
    bool from_vma_name        = false;
};

struct ClonedPropArea {
    void *ptr         = nullptr;
    size_t len        = 0;
    bool is_synth     = false;
    bool named_req    = false;
    bool mprotect_ok  = false;
    std::string tag;
};

struct NodeMutationRecord {
    uintptr_t node       = 0;
    uintptr_t orig_pa    = 0;
    const char *orig_ctx = nullptr;
    uint8_t orig_na      = 0;
    bool saved_ctx       = false;
    bool saved_na        = false;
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
    uintptr_t uaddr = untag_addr(addr);
    size_t avail = std::min<size_t>(max_len, static_cast<size_t>(reg->end - uaddr));
    if (avail == 0) return false;
    const char *p = reinterpret_cast<const char *>(addr);
    size_t n = strnlen(p, avail);
    if (n == 0 || n == avail) return false;
    out->assign(p, n);
    return true;
}

bool ends_with_slash_token(const std::string &full, const std::string &token) noexcept {
    if (full.size() <= token.size() || token.empty()) return false;
    size_t pos = full.size() - token.size();
    return full[pos - 1] == '/' && full.compare(pos, token.size(), token) == 0;
}

// 收集 libc.so 自身全部可写区：含文件映射 .data 与紧随其后的匿名 [anon:.bss]
std::vector<AddrRange> collect_libc_rw_ranges(const MapsSnapshot &snap, uint64_t libc_dev_ino) {
    std::vector<AddrRange> out;
    if (libc_dev_ino == 0) return out;

    auto add_range = [&](uintptr_t s, uintptr_t e) {
        if (e <= s) return;
        for (const auto &r : out) {
            if (r.start == s && r.end == e) return;
        }
        out.push_back({s, e});
    };

    uintptr_t libc_min = ~static_cast<uintptr_t>(0);
    uintptr_t libc_max = 0;

    for (size_t i = 0; i < snap.regions.size(); ++i) {
        const auto &r = snap.regions[i];
        if (r.dev_inode != libc_dev_ino) continue;

        if (r.start < libc_min) libc_min = r.start;
        if (r.end > libc_max) libc_max = r.end;

        if ((r.perms & (kPermR | kPermW)) == (kPermR | kPermW)) {
            add_range(r.start, r.end);
        }

        uintptr_t tail_end = r.end;
        for (size_t j = i + 1; j < snap.regions.size(); ++j) {
            const auto &nr = snap.regions[j];
            if (nr.start != tail_end) break;
            if (nr.dev_inode != 0 || (nr.perms & (kPermR | kPermW)) != (kPermR | kPermW)) break;
            add_range(nr.start, nr.end);
            tail_end = nr.end;
            if (nr.end > libc_max) libc_max = nr.end;
        }
    }

    if (libc_min < libc_max) {
        for (const auto &r : snap.regions) {
            if (r.dev_inode == 0 &&
                (r.perms & (kPermR | kPermW)) == (kPermR | kPermW) &&
                r.path == "[anon:.bss]" &&
                r.start >= libc_min &&
                r.start <= libc_max + 65536u) {
                add_range(r.start, r.end);
            }
        }
    }

    return out;
}

bool is_in_ranges(const std::vector<AddrRange> &ranges, uintptr_t raw_addr) noexcept {
    uintptr_t addr = untag_addr(raw_addr);
    for (const auto &r : ranges) {
        if (addr >= r.start && addr < r.end) return true;
    }
    return false;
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
        MapsSnapshot check_snap = capture_maps_snapshot(orig_fopen_fn, orig_fclose_fn);
        const MapRegion *r = check_snap.find(reinterpret_cast<uintptr_t>(probe));
        if (r && r->path.find("<fault>") == std::string::npos &&
            r->path.find("linker_alloc") != std::string::npos) {
            ok = true;
        }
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
    return (r->perms & kPermW) == 0 || (r->perms & kPermX) != 0;
}

// 扫描 AArch64 函数体前 max_insns 条指令，提取落入 libc .data/.bss 的全局对象与尾跳转目标
void scan_arm64_func_for_libc_globals(
    const MapsSnapshot &snap,
    uintptr_t func_addr,
    uint64_t libc_dev_ino,
    const std::vector<AddrRange> &libc_rw_ranges,
    size_t max_insns,
    std::vector<uintptr_t> *out_libc_rw_addrs,
    std::vector<uintptr_t> *out_branch_targets,
    std::vector<size_t> *out_x0_ldr_offsets) {
    if (func_addr == 0 || (func_addr & 3u) != 0) return;

    uintptr_t reg_page[31] = {0};
    bool reg_has_page[31] = {false};

    for (size_t i = 0; i < max_insns; ++i) {
        uintptr_t pc = func_addr + i * 4;
        if (!snap.is_readable(pc, 4)) break;
        uint32_t insn = *reinterpret_cast<const uint32_t *>(pc);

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

        if ((insn & 0x9F000000u) == 0x10000000u) {
            uint32_t rd = insn & 0x1Fu;
            uint64_t immlo = (insn >> 29) & 0x3u;
            uint64_t immhi = (insn >> 5) & 0x7FFFFu;
            int64_t imm = sign_extend((immhi << 2) | immlo, 21);
            uintptr_t target = static_cast<uintptr_t>(static_cast<int64_t>(pc) + imm);
            if (is_in_ranges(libc_rw_ranges, target)) {
                push_unique_addr(*out_libc_rw_addrs, target);
            }
            if (rd < 31) reg_has_page[rd] = false;
            continue;
        }

        if ((insn & 0xFF800000u) == 0x91000000u) {
            uint32_t rd = insn & 0x1Fu;
            uint32_t rn = (insn >> 5) & 0x1Fu;
            uint32_t imm12 = (insn >> 10) & 0xFFFu;
            uint32_t sh = (insn >> 22) & 1u;
            uintptr_t off = static_cast<uintptr_t>(sh ? (imm12 << 12) : imm12);
            if (rn < 31 && reg_has_page[rn]) {
                uintptr_t target = reg_page[rn] + off;
                if (is_in_ranges(libc_rw_ranges, target)) {
                    push_unique_addr(*out_libc_rw_addrs, target);
                }
            }
            if (rd < 31) reg_has_page[rd] = false;
            continue;
        }

        if ((insn & 0xFFC00000u) == 0xF9400000u) {
            uint32_t rt = insn & 0x1Fu;
            uint32_t rn = (insn >> 5) & 0x1Fu;
            uintptr_t uoff = static_cast<uintptr_t>(((insn >> 10) & 0xFFFu) * 8u);

            if (rn == 0 && out_x0_ldr_offsets && uoff <= 0x1000) {
                if (std::find(out_x0_ldr_offsets->begin(), out_x0_ldr_offsets->end(), uoff) ==
                    out_x0_ldr_offsets->end()) {
                    out_x0_ldr_offsets->push_back(uoff);
                }
            }

            if (rn < 31 && reg_has_page[rn]) {
                uintptr_t slot = reg_page[rn] + uoff;
                uint64_t val = 0;
                if (read_u64_safe(snap, slot, &val)) {
                    uintptr_t vaddr = static_cast<uintptr_t>(val);
                    if (is_in_ranges(libc_rw_ranges, vaddr)) {
                        push_unique_addr(*out_libc_rw_addrs, vaddr);
                    }
                    if (is_in_ranges(libc_rw_ranges, slot)) {
                        push_unique_addr(*out_libc_rw_addrs, slot);
                    }
                }
            }
            if (rt < 31) reg_has_page[rt] = false;
            continue;
        }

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
                break;
            }
            continue;
        }

        if (insn == 0xD65F03C0u) {
            break;
        }
    }
}

int detect_context_field_offset(
    const MapsSnapshot &snap,
    uintptr_t array_base,
    size_t count,
    size_t stride,
    size_t pa_off,
    uint32_t non_null_hits,
    const std::unordered_map<uintptr_t, std::string> &pa_to_ctx_name) {
    int best_off = -1;
    uint32_t best_exact = 0;

    for (size_t coff = 0; coff + 8 <= stride; coff += 8) {
        if (coff == pa_off) continue;

        uint32_t readable_strs = 0;
        uint32_t exact_hits = 0;
        uint32_t selinux_hits = 0;
        bool invalid_ptr = false;

        for (size_t i = 0; i < count; ++i) {
            uintptr_t node = array_base + i * stride;
            uint64_t pa_val = *reinterpret_cast<const uint64_t *>(node + pa_off);
            if (pa_val == 0) continue;

            uint64_t ptr_val = *reinterpret_cast<const uint64_t *>(node + coff);
            std::string cs;
            if (!read_cstr_safe(snap, static_cast<uintptr_t>(ptr_val), 192, &cs)) {
                invalid_ptr = true;
                break;
            }
            ++readable_strs;

            auto it = pa_to_ctx_name.find(untag_addr(static_cast<uintptr_t>(pa_val)));
            if (it != pa_to_ctx_name.end() && !it->second.empty()) {
                if (cs == it->second || ends_with_slash_token(cs, it->second)) {
                    ++exact_hits;
                    continue;
                }
            }
            if (cs.rfind("u:object_r:", 0) == 0 || cs.find("prop") != std::string::npos) {
                ++selinux_hits;
            }
        }

        if (invalid_ptr || readable_strs != non_null_hits) continue;

        bool qualified =
            (exact_hits >= 2 && (exact_hits + selinux_hits) * 4 >= non_null_hits * 3) ||
            (exact_hits >= 1 && exact_hits * 2 >= non_null_hits);
        if (!qualified) continue;

        bool prefer_new = false;
        if (best_off < 0 || exact_hits > best_exact) {
            prefer_new = true;
        } else if (exact_hits == best_exact && pa_off >= 8 && coff == pa_off - 8) {
            prefer_new = true;
        }
        if (prefer_new) {
            best_off = static_cast<int>(coff);
            best_exact = exact_hits;
        }
    }

    return best_off;
}

int detect_no_access_offset(
    uintptr_t array_base,
    size_t count,
    size_t stride,
    size_t pa_off) noexcept {
    if (pa_off + 8 >= stride) return -1;
    size_t na_off = pa_off + 8;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t node = array_base + i * stride;
        uint64_t pa_val = *reinterpret_cast<const uint64_t *>(node + pa_off);
        uint8_t b = *reinterpret_cast<const uint8_t *>(node + na_off);
        if (b > 1) return -1;
        if (pa_val != 0 && b != 0) return -1;
    }
    return static_cast<int>(na_off);
}

bool validate_context_node_layout(
    const MapsSnapshot &snap,
    uintptr_t array_base,
    size_t count,
    size_t stride,
    size_t pa_off,
    const std::unordered_map<uintptr_t, std::string> &pa_to_ctx_name,
    const std::unordered_set<uintptr_t> &anchor_pas,
    ContextNodeTable *out_tbl) {
    if (count < 8 || count > 4096 || (array_base & 7u) != 0) return false;
    if (stride < 0x18 || stride > 0x50 || pa_off + 8 > stride) return false;

    size_t total_bytes = count * stride;
    if (!snap.is_readable(array_base, total_bytes)) return false;

    uint32_t non_null_hits = 0;
    bool hit_anchor = false;
    std::unordered_set<uintptr_t> seen_areas;
    seen_areas.reserve(32);

    for (size_t i = 0; i < count; ++i) {
        uintptr_t node = array_base + i * stride;
        uint64_t pa_val = *reinterpret_cast<const uint64_t *>(node + pa_off);
        if (pa_val == 0) continue;

        uintptr_t pa = untag_addr(static_cast<uintptr_t>(pa_val));
        if (pa_to_ctx_name.find(pa) == pa_to_ctx_name.end()) {
            return false;
        }
        ++non_null_hits;
        seen_areas.insert(pa);
        if (anchor_pas.find(pa) != anchor_pas.end()) {
            hit_anchor = true;
        }
    }

    if (non_null_hits < 3 || seen_areas.size() < 2 || !hit_anchor) {
        return false;
    }

    out_tbl->base = array_base;
    out_tbl->count = count;
    out_tbl->stride = stride;
    out_tbl->pa_off = pa_off;
    out_tbl->context_off = detect_context_field_offset(
        snap, array_base, count, stride, pa_off, non_null_hits, pa_to_ctx_name);
    out_tbl->no_access_off = detect_no_access_offset(array_base, count, stride, pa_off);
    out_tbl->matched_non_null = non_null_hits;
    out_tbl->distinct_areas = static_cast<uint32_t>(seen_areas.size());
    return true;
}

bool locate_context_nodes_by_vma_name(
    const MapsSnapshot &snap,
    const std::unordered_map<uintptr_t, std::string> &pa_to_ctx_name,
    const std::unordered_set<uintptr_t> &anchor_pas,
    ContextNodeTable *out_tbl) {
    for (const auto &r : snap.regions) {
        if ((r.perms & (kPermR | kPermW)) != (kPermR | kPermW)) continue;
        if (r.path.find("System property context nodes") == std::string::npos) continue;

        size_t region_sz = static_cast<size_t>(r.end - r.start);
        if (region_sz < 8 * 0x18) continue;

        for (size_t stride = 0x18; stride <= 0x50; stride += 8) {
            size_t max_slots = std::min<size_t>(4096, region_sz / stride);
            size_t active_cnt = 0;
            for (size_t i = 0; i < max_slots; ++i) {
                const auto *slot_q = reinterpret_cast<const uint64_t *>(r.start + i * stride);
                bool any_nonzero = false;
                for (size_t q = 0; q < stride / 8; ++q) {
                    if (slot_q[q] != 0) {
                        any_nonzero = true;
                        break;
                    }
                }
                if (!any_nonzero) break;
                ++active_cnt;
            }
            if (active_cnt < 8) continue;

            for (size_t pa_off = 0x00; pa_off + 8 <= stride; pa_off += 8) {
                ContextNodeTable candidate{};
                if (validate_context_node_layout(
                        snap, r.start, active_cnt, stride, pa_off,
                        pa_to_ctx_name, anchor_pas, &candidate)) {
                    candidate.from_vma_name = true;
                    *out_tbl = candidate;
                    return true;
                }
            }
        }
    }
    return false;
}

bool locate_bionic_context_node_table_cached(
    const MapsSnapshot &snap,
    const prop_info *(*orig_find_fn)(const char *),
    const std::unordered_map<uintptr_t, std::string> &pa_to_ctx_name,
    const std::unordered_set<uintptr_t> &anchor_pas,
    ContextNodeTable *out_tbl,
    std::string *out_fail_reason) {
    auto fail = [&](const std::string &why) -> bool {
        if (out_fail_reason) *out_fail_reason = why;
        return false;
    };

    if (!orig_find_fn || !out_tbl) return fail("null_args");
    if (pa_to_ctx_name.size() < 2) return fail("vmas_lt2(" + std::to_string(pa_to_ctx_name.size()) + ")");
    if (anchor_pas.empty()) return fail("no_anchor");

    static bool s_probed = false;
    static bool s_found = false;
    static ContextNodeTable s_cached{};
    static std::string s_cached_fail;
    if (s_probed) {
        if (s_found && snap.is_writable(s_cached.base, s_cached.count * s_cached.stride)) {
            *out_tbl = s_cached;
            return true;
        }
        return fail(s_cached_fail.empty() ? "cached_miss" : s_cached_fail);
    }
    s_probed = true;

    auto cache_ok = [&](const ContextNodeTable &cand) -> bool {
        s_cached = cand;
        s_found = true;
        *out_tbl = cand;
        return true;
    };
    auto cache_fail = [&](const std::string &why) -> bool {
        s_cached_fail = why;
        return fail(why);
    };

    uintptr_t find_addr = reinterpret_cast<uintptr_t>(orig_find_fn);
    const MapRegion *find_reg = snap.find(find_addr);
    if (!find_reg || (find_reg->perms & kPermX) == 0) {
        ContextNodeTable vma_cand{};
        if (locate_context_nodes_by_vma_name(snap, pa_to_ctx_name, anchor_pas, &vma_cand)) {
            return cache_ok(vma_cand);
        }
        return cache_fail("bad_find_reg");
    }

    uint64_t libc_dev_ino = find_reg->dev_inode;
    std::vector<AddrRange> libc_rw_ranges = collect_libc_rw_ranges(snap, libc_dev_ino);
    std::vector<uintptr_t> libc_rw_addrs;
    std::vector<uintptr_t> branch_targets;
    std::vector<size_t> x0_ldr_offsets;

    if (!libc_rw_ranges.empty()) {
        scan_arm64_func_for_libc_globals(
            snap, find_addr, libc_dev_ino, libc_rw_ranges, 48,
            &libc_rw_addrs, &branch_targets, &x0_ldr_offsets);

        for (size_t i = 0; i < branch_targets.size() && i < 4; ++i) {
            scan_arm64_func_for_libc_globals(
                snap, branch_targets[i], libc_dev_ino, libc_rw_ranges, 48,
                &libc_rw_addrs, nullptr, &x0_ldr_offsets);
        }
    }

    std::vector<uintptr_t> primary_backends;
    std::vector<uintptr_t> secondary_backends;
    primary_backends.reserve(32);
    secondary_backends.reserve(32);

    auto classify_vptr_only = [&](uintptr_t cand) {
        uint64_t first_qword = 0;
        if (!read_u64_safe(snap, cand, &first_qword)) return;
        if (is_same_libc_vptr(snap, static_cast<uintptr_t>(first_qword), libc_dev_ino)) {
            push_unique_addr(primary_backends, cand);
        }
    };

    auto classify_backend = [&](uintptr_t cand) {
        uint64_t first_qword = 0;
        if (!read_u64_safe(snap, cand, &first_qword)) return;
        if (is_same_libc_vptr(snap, static_cast<uintptr_t>(first_qword), libc_dev_ino)) {
            push_unique_addr(primary_backends, cand);
        } else if (snap.is_writable(cand, 0x20)) {
            push_unique_addr(secondary_backends, cand);
        }
    };

    for (uintptr_t g : libc_rw_addrs) {
        for (size_t off : x0_ldr_offsets) {
            uint64_t ptr = 0;
            if (read_u64_safe(snap, g + off, &ptr)) {
                classify_backend(static_cast<uintptr_t>(ptr));
            }
        }
        for (size_t off = 0; off <= 0x600; off += 8) {
            uint64_t ptr = 0;
            if (read_u64_safe(snap, g + off, &ptr)) {
                if (off <= 0x80) {
                    classify_backend(static_cast<uintptr_t>(ptr));
                } else {
                    classify_vptr_only(static_cast<uintptr_t>(ptr));
                }
            }
            if (off <= 0x80) {
                classify_backend(g + off);
            } else {
                classify_vptr_only(g + off);
            }
        }
        push_unique_addr(secondary_backends, g);
    }

    auto try_scan_backends = [&](const std::vector<uintptr_t> &list) -> bool {
        for (uintptr_t backend : list) {
            if (!snap.is_readable(backend, 0x20)) continue;

            for (size_t off = 0; off <= 0x80; off += 8) {
                uint64_t w0 = 0, w1 = 0;
                if (!read_u64_safe(snap, backend + off, &w0) ||
                    !read_u64_safe(snap, backend + off + 8, &w1)) {
                    continue;
                }

                std::pair<uintptr_t, size_t> pairs[2] = {
                    {static_cast<uintptr_t>(w0), static_cast<size_t>(w1)},
                    {static_cast<uintptr_t>(w1), static_cast<size_t>(w0)},
                };

                for (const auto &pr : pairs) {
                    uintptr_t arr_base = pr.first;
                    size_t cnt = pr.second;
                    if (cnt < 8 || cnt > 4096 || untag_addr(arr_base) < 0x10000 || (arr_base & 7u) != 0) continue;
                    if (!snap.is_writable(arr_base, cnt * 0x18)) continue;

                    for (size_t stride = 0x18; stride <= 0x50; stride += 8) {
                        if (!snap.is_writable(arr_base, cnt * stride)) break;
                        for (size_t pa_off = 0x00; pa_off + 8 <= stride; pa_off += 8) {
                            ContextNodeTable candidate{};
                            if (validate_context_node_layout(
                                    snap, arr_base, cnt, stride, pa_off,
                                    pa_to_ctx_name, anchor_pas, &candidate)) {
                                return cache_ok(candidate);
                            }
                        }
                    }
                }
            }
        }
        return false;
    };

    if (try_scan_backends(primary_backends) || try_scan_backends(secondary_backends)) {
        return true;
    }

    ContextNodeTable vma_cand{};
    if (locate_context_nodes_by_vma_name(snap, pa_to_ctx_name, anchor_pas, &vma_cand)) {
        return cache_ok(vma_cand);
    }

    return cache_fail("no_table(g=" + std::to_string(libc_rw_addrs.size()) +
                      ",p=" + std::to_string(primary_backends.size()) +
                      ",s=" + std::to_string(secondary_backends.size()) +
                      ",vma=" + std::to_string(pa_to_ctx_name.size()) + ")");
}

void rollback_anon_mutations(
    const ContextNodeTable &tbl,
    const std::vector<NodeMutationRecord> &mutations,
    const std::vector<ClonedPropArea> &clones) noexcept {
    for (auto it = mutations.rbegin(); it != mutations.rend(); ++it) {
        const auto &m = *it;
        auto *pa_slot = reinterpret_cast<uintptr_t *>(m.node + tbl.pa_off);
        __atomic_store_n(pa_slot, m.orig_pa, __ATOMIC_RELEASE);
        if (m.saved_ctx && tbl.context_off >= 0) {
            auto *ctx_slot = reinterpret_cast<const char **>(m.node + static_cast<size_t>(tbl.context_off));
            __atomic_store_n(ctx_slot, m.orig_ctx, __ATOMIC_RELEASE);
        }
        if (m.saved_na && tbl.no_access_off >= 0) {
            auto *na_slot = reinterpret_cast<uint8_t *>(m.node + static_cast<size_t>(tbl.no_access_off));
            __atomic_store_n(na_slot, m.orig_na, __ATOMIC_RELEASE);
        }
    }
    for (const auto &c : clones) {
        if (c.ptr && c.len > 0) {
            munmap(c.ptr, c.len);
        }
    }
}

// ============================================================================
// 匿名克隆 COW 主引擎（AArch64）：接入 mf_* + TraceSpan + VMA/ContextNode 物理 Diff
// ============================================================================
bool try_apply_anon_redirect_cow(
    const MapsSnapshot &snap,
    const PropSmapsSummary &pre_smaps,
    const std::unordered_map<std::string, std::string> &old_vals,
    const std::vector<PropAreaVmaInfo> &vmas,
    const std::unordered_set<uintptr_t> &anchor_pas,
    const std::vector<std::vector<ExistingMatch>> &vma_existing,
    const std::vector<std::vector<std::pair<std::string, std::string>>> &vma_missing,
    const std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> &unmapped_groups,
    uint32_t patch_only_skipped,
    const prop_info *(*orig_find_fn)(const char *),
    void (*orig_read_cb_fn)(const prop_info *, T_NativeReadCb, void *),
    int (*orig_get_fn)(const char *, char *),
    FILE *(*orig_fopen_fn)(const char *, const char *),
    int (*orig_fclose_fn)(FILE *),
    NativePropSpoofStats *out_stats,
    std::string *out_fail_reason) {
    TraceSpan anon_span(TraceDomain::COW, "cow_anon_redirect", "bionic_context_nodes", true);

    std::unordered_map<uintptr_t, std::string> pa_to_ctx_name;
    pa_to_ctx_name.reserve(vmas.size() * 2);
    for (const auto &v : vmas) {
        if (v.offset == 0) {
            pa_to_ctx_name[v.start] = v.ctx_name;
        }
    }

    ContextNodeTable tbl{};
    if (!locate_bionic_context_node_table_cached(
            snap, orig_find_fn, pa_to_ctx_name, anchor_pas, &tbl, out_fail_reason)) {
        anon_span.fallback_to("cow_inplace", 0,
                              (out_fail_reason && !out_fail_reason->empty())
                                  ? out_fail_reason->c_str()
                                  : "context_node_table_miss");
        return false;
    }

    std::unordered_map<uintptr_t, std::vector<size_t>> pa_to_nodes;
    std::vector<size_t> null_nodes;
    pa_to_nodes.reserve(tbl.matched_non_null * 2);
    for (size_t idx = 0; idx < tbl.count; ++idx) {
        uintptr_t node = tbl.base + idx * tbl.stride;
        uint64_t pa_val = *reinterpret_cast<const uint64_t *>(node + tbl.pa_off);
        if (pa_val != 0) {
            pa_to_nodes[untag_addr(static_cast<uintptr_t>(pa_val))].push_back(idx);
        } else {
            null_nodes.push_back(idx);
        }
    }

    const char *safe_vma_name = probe_safe_anon_vma_name(orig_fopen_fn, orig_fclose_fn);
    const char *safe_ctx_name = resolve_safe_heap_context_name(vmas);

    NativePropSpoofStats stats{};
    stats.used_anon_redirect = true;
    stats.patch_only_skipped = patch_only_skipped;

    std::vector<ClonedPropArea> clones;
    std::vector<NodeMutationRecord> mutations;
    clones.reserve(16);
    mutations.reserve(24);

    auto wire_node_to_area = [&](
        size_t node_idx,
        uintptr_t node,
        uintptr_t orig_pa,
        uintptr_t new_pa,
        bool preserve_orig_na,
        uint8_t orig_na_val,
        const char *ctx_tag) {
        NodeMutationRecord rec{};
        rec.node = node;
        rec.orig_pa = orig_pa;

        auto *pa_slot = reinterpret_cast<uintptr_t *>(node + tbl.pa_off);
        if (tbl.context_off >= 0 && safe_ctx_name) {
            auto *ctx_slot = reinterpret_cast<const char **>(node + static_cast<size_t>(tbl.context_off));
            const char *cur_ctx = __atomic_load_n(ctx_slot, __ATOMIC_ACQUIRE);
            std::string dummy;
            if (cur_ctx && read_cstr_safe(snap, reinterpret_cast<uintptr_t>(cur_ctx), 192, &dummy)) {
                rec.orig_ctx = cur_ctx;
                rec.saved_ctx = true;
                __atomic_store_n(ctx_slot, safe_ctx_name, __ATOMIC_RELEASE);
            }
        }
        if (tbl.no_access_off >= 0) {
            auto *na_slot = reinterpret_cast<uint8_t *>(node + static_cast<size_t>(tbl.no_access_off));
            rec.orig_na = preserve_orig_na ? orig_na_val : __atomic_load_n(na_slot, __ATOMIC_ACQUIRE);
            rec.saved_na = true;
            __atomic_store_n(na_slot, static_cast<uint8_t>(0), __ATOMIC_RELEASE);
        }

        __atomic_store_n(pa_slot, new_pa, __ATOMIC_RELEASE);
        mutations.push_back(rec);

        char tbuf[80];
        char dbuf[112];
        std::snprintf(tbuf, sizeof(tbuf), "node[%zu]@0x%" PRIxPTR, node_idx, node);
        std::snprintf(dbuf, sizeof(dbuf), "pa: 0x%" PRIxPTR " -> 0x%" PRIxPTR " (%s)",
                      orig_pa, new_pa, ctx_tag ? ctx_tag : "");
        blackbox_write_record(
            TraceLevel::DEBUG, TraceDomain::DIFF, TraceKind::DIFF_PROP,
            "ctx_node_swap", tbuf, dbuf, 0, static_cast<int64_t>(node_idx));
    };

    // ------------------------------------------------------------------------
    // 阶段 1A：已映射分区在 rw-p 匿名页克隆、覆写、尾插并切换 ContextNode::pa_
    // ------------------------------------------------------------------------
    for (size_t i = 0; i < vmas.size(); ++i) {
        if (vma_existing[i].empty() && vma_missing[i].empty()) continue;

        const auto &vma = vmas[i];
        auto nit = pa_to_nodes.find(vma.start);
        if (nit == pa_to_nodes.end() || nit->second.empty()) {
            stats.skipped_props += static_cast<uint32_t>(vma_existing[i].size() + vma_missing[i].size());
            continue;
        }

        size_t vma_len = static_cast<size_t>(vma.end - vma.start);
        void *clone_mem = mf_mmap(nullptr, vma_len, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, vma.ctx_name.c_str());
        if (clone_mem == MAP_FAILED) {
            stats.skipped_props += static_cast<uint32_t>(vma_existing[i].size() + vma_missing[i].size());
            continue;
        }

        std::memcpy(clone_mem, reinterpret_cast<const void *>(vma.start), vma_len);

        uintptr_t clone_base = reinterpret_cast<uintptr_t>(clone_mem);
        auto *hdr = reinterpret_cast<PropAreaHeaderRaw *>(clone_base);
        uint8_t *area_data = reinterpret_cast<uint8_t *>(clone_base) + sizeof(PropAreaHeaderRaw);
        const size_t data_cap = vma_len - sizeof(PropAreaHeaderRaw);

        uint32_t local_patched = 0;
        uint32_t local_inserted = 0;
        uint32_t local_skipped = 0;
        uint32_t direct_patched = 0;

        for (const auto &ex : vma_existing[i]) {
            if (ex.pi_addr < vma.start + sizeof(PropAreaHeaderRaw) ||
                ex.pi_addr + kPropInfoHdrSize + ex.key.size() + 1 > vma.end) {
                ++local_skipped;
                continue;
            }
            uint32_t pi_off = static_cast<uint32_t>(ex.pi_addr - (vma.start + sizeof(PropAreaHeaderRaw)));
            auto *pi = reinterpret_cast<PropInfoRaw *>(area_data + pi_off);
            if (std::memcmp(pi->name, ex.key.data(), ex.key.size() + 1) != 0) {
                ++local_skipped;
                continue;
            }
            if (write_prop_info_value(hdr, area_data, data_cap, pi_off, ex.val, /*allow_alloc_long=*/true)) {
                ++local_patched;
                ++direct_patched;
            } else {
                ++local_skipped;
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
            local_patched  += pres.patched_existing;
            local_inserted += pres.inserted_new;
            local_skipped  += pres.skipped;
        }

        if (local_patched == 0 && local_inserted == 0) {
            munmap(clone_mem, vma_len);
            stats.skipped_props += local_skipped;
            continue;
        }

        if (direct_patched > 0 && pres.patched_existing == 0 && pres.inserted_new == 0) {
            __atomic_fetch_add(&hdr->serial, 2u, __ATOMIC_RELEASE);
        }

        for (size_t node_idx : nit->second) {
            uintptr_t node = tbl.base + node_idx * tbl.stride;
            wire_node_to_area(node_idx, node, vma.start, clone_base, false, 0, vma.ctx_name.c_str());
        }

        clones.push_back({clone_mem, vma_len, false, false, false, vma.ctx_name});
        stats.patched_existing += local_patched;
        stats.inserted_new     += local_inserted;
        stats.skipped_props    += local_skipped;
        ++stats.remapped_vmas;
    }

    // ------------------------------------------------------------------------
    // 阶段 1B：不可读分区进程内空区合成（仅针对用户显式配置且宿主未映射的属性）
    // ------------------------------------------------------------------------
    if (!unmapped_groups.empty() && !null_nodes.empty()) {
        std::unordered_set<size_t> used_null_slots;

        for (const auto &grp : unmapped_groups) {
            const std::string &target_ctx = grp.first;
            const auto &kvs = grp.second;
            if (kvs.empty()) continue;

            void *synth_mem = mf_mmap(nullptr, kDefaultSynthPropAreaSize, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0,
                                      target_ctx.empty() ? "synth_prop" : target_ctx.c_str());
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

            std::vector<size_t> probe_order;
            probe_order.reserve(null_nodes.size());
            if (!target_ctx.empty() && tbl.context_off >= 0) {
                for (size_t idx : null_nodes) {
                    if (used_null_slots.count(idx)) continue;
                    uintptr_t node = tbl.base + idx * tbl.stride;
                    uint64_t cptr = *reinterpret_cast<const uint64_t *>(node + static_cast<size_t>(tbl.context_off));
                    std::string cs;
                    if (read_cstr_safe(snap, static_cast<uintptr_t>(cptr), 192, &cs) &&
                        (cs == target_ctx || ends_with_slash_token(cs, target_ctx))) {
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
                    wire_node_to_area(idx, node, 0, synth_base, true, saved_na,
                                      target_ctx.empty() ? "synth" : target_ctx.c_str());
                    used_null_slots.insert(idx);
                    clones.push_back({synth_mem, kDefaultSynthPropAreaSize, true, false, false,
                                      target_ctx.empty() ? "synth" : target_ctx});
                    stats.inserted_new     += pres.inserted_new;
                    stats.patched_existing += pres.patched_existing;
                    stats.skipped_props    += pres.skipped;
                    ++stats.synthesized_areas;
                    bound = true;
                    break;
                }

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

    if (clones.empty()) {
        if (out_fail_reason) *out_fail_reason = "no_clones";
        anon_span.fallback_to("cow_inplace", 0, "no_clones");
        return false;
    }

    // ------------------------------------------------------------------------
    // 阶段 2：批量 best-effort 命名 + 只读封印 + 登记区间与物理 VMA Diff
    // ------------------------------------------------------------------------
    for (auto &c : clones) {
        if (safe_vma_name) {
            if (mf_prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME,
                         reinterpret_cast<unsigned long>(c.ptr),
                         static_cast<unsigned long>(c.len),
                         reinterpret_cast<unsigned long>(safe_vma_name),
                         c.tag.c_str()) == 0) {
                c.named_req = true;
            }
        }
        c.mprotect_ok = (mf_mprotect(c.ptr, c.len, PROT_READ, c.tag.c_str()) == 0);
    }

    MapsSnapshot post_snap = capture_maps_snapshot(orig_fopen_fn, orig_fclose_fn);
    uint32_t ro_clean_cnt = 0;
    uint32_t named_clean_cnt = 0;
    for (const auto &c : clones) {
        uintptr_t base_u = reinterpret_cast<uintptr_t>(c.ptr);
        const MapRegion *r = post_snap.find(base_u);
        if (!r) continue;
        bool no_fault = (r->path.find("<fault>") == std::string::npos);
        bool is_ro = ((r->perms & (kPermR | kPermW | kPermX)) == kPermR);
        if (no_fault && is_ro) ++ro_clean_cnt;
        if (no_fault && c.named_req && r->path.find("linker_alloc") != std::string::npos) {
            ++named_clean_cnt;
        }
    }
    stats.vma_named_ok = (!clones.empty() && named_clean_cnt == clones.size());

    stats.verified_ok = verify_native_prop_spoof(orig_find_fn, orig_read_cb_fn, orig_get_fn);
    if (stats.verified_ok == 0) {
        rollback_anon_mutations(tbl, mutations, clones);
        if (out_fail_reason) *out_fail_reason = "verify_0";
        anon_span.fallback_to("cow_inplace", 0, "verify_0_rolled_back");
        return false;
    }

    // 登记匿名克隆区间供 1C-3 尸检地址归属交叉判责，并写入物理 VMA & 属性 Before->After Diff
    for (const auto &c : clones) {
        uint64_t s = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(c.ptr));
        blackbox_register_mem_range(
            s, s + static_cast<uint64_t>(c.len),
            c.is_synth ? MemRangeKind::COW_SYNTH : MemRangeKind::COW_ANON,
            c.tag.c_str(),
            c.mprotect_ok ? 1u : 0u);

        char vbuf[112];
        std::snprintf(vbuf, sizeof(vbuf), "anon=0x%" PRIx64 "-0x%" PRIx64 " perm=%s named=%u",
                      s, s + static_cast<uint64_t>(c.len),
                      c.mprotect_ok ? "r--p" : "rw-p",
                      c.named_req ? 1u : 0u);
        blackbox_write_record(
            TraceLevel::DEBUG, TraceDomain::DIFF, TraceKind::DIFF_VMA,
            "cow_anon_vma", c.tag.c_str(), vbuf, 0, static_cast<int64_t>(c.len));
    }

    PropSmapsSummary post_smaps = inspect_self_prop_smaps(orig_fopen_fn, orig_fclose_fn);
    {
        char sbuf[112];
        std::snprintf(sbuf, sizeof(sbuf),
                      "vma(s:%u->%u p:%u->%u) dirty=%llu->%lluKB clones=%zu",
                      pre_smaps.shared_vmas, post_smaps.shared_vmas,
                      pre_smaps.private_vmas, post_smaps.private_vmas,
                      static_cast<unsigned long long>(pre_smaps.priv_dirty_kb),
                      static_cast<unsigned long long>(post_smaps.priv_dirty_kb),
                      clones.size());
        blackbox_write_record(
            post_smaps.priv_dirty_kb > pre_smaps.priv_dirty_kb ? TraceLevel::WARN : TraceLevel::INFO,
            TraceDomain::DIFF, TraceKind::DIFF_VMA,
            "cow_anon_smaps", "/__properties__/*", sbuf, 0,
            static_cast<int64_t>(post_smaps.priv_dirty_kb));
    }

    emit_prop_before_after_diff("cow_anon", old_vals, orig_find_fn, orig_read_cb_fn, orig_get_fn);

    char diag_buf[240];
    std::snprintf(diag_buf, sizeof(diag_buf),
                  "cow_anon(src=%s,vmas=%u,synth=%u,ins=%u,po=%u,cnt=%zu,stride=0x%zx,ctx_off=%d,ro=%u/%zu,name=%u/%zu)",
                  tbl.from_vma_name ? "vma" : "ctx",
                  stats.remapped_vmas,
                  stats.synthesized_areas,
                  stats.inserted_new,
                  stats.patch_only_skipped,
                  tbl.count,
                  tbl.stride,
                  tbl.context_off,
                  ro_clean_cnt,
                  clones.size(),
                  named_clean_cnt,
                  clones.size());
    stats.diag = diag_buf;
    anon_span.commit(diag_buf, static_cast<int64_t>(stats.verified_ok));
    *out_stats = std::move(stats);
    return true;
}

#endif // defined(__aarch64__)

// ============================================================================
// 引擎内降级路径：原地 MAP_PRIVATE | MAP_FIXED 重映射
// ============================================================================
NativePropSpoofStats apply_inplace_cow_fallback(
    const PropSmapsSummary &pre_smaps,
    const std::unordered_map<std::string, std::string> &old_vals,
    const std::vector<PropAreaVmaInfo> &vmas,
    const std::vector<std::vector<ExistingMatch>> &vma_existing,
    const std::vector<std::vector<std::pair<std::string, std::string>>> &vma_missing,
    uint32_t prior_skipped,
    uint32_t patch_only_skipped,
    const std::string &anon_fail_reason,
    const prop_info *(*orig_find_fn)(const char *),
    void (*orig_read_cb_fn)(const prop_info *, T_NativeReadCb, void *),
    int (*orig_get_fn)(const char *, char *),
    FILE *(*orig_fopen_fn)(const char *, const char *),
    int (*orig_fclose_fn)(FILE *)) {
    TraceSpan inplace_span(TraceDomain::COW, "cow_inplace_remap", "/__properties__/*", true);

    NativePropSpoofStats stats{};
    stats.skipped_props = prior_skipped;
    stats.patch_only_skipped = patch_only_skipped;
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
            void *remapped = mf_mmap(
                reinterpret_cast<void *>(vma.start),
                vma_len,
                PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_FIXED,
                pfd,
                static_cast<off_t>(vma.offset),
                vma.ctx_name.c_str()
            );
            close(pfd);
            if (remapped == MAP_FAILED || reinterpret_cast<uintptr_t>(remapped) != vma.start) {
                stats.skipped_props += static_cast<uint32_t>(vma_existing[i].size() + vma_missing[i].size());
                continue;
            }
            writable = true;
        } else {
            if (mf_mprotect(reinterpret_cast<void *>(vma.start), vma_len,
                            PROT_READ | PROT_WRITE, vma.ctx_name.c_str()) == 0) {
                writable = true;
            }
        }

        if (!writable) {
            stats.skipped_props += static_cast<uint32_t>(vma_existing[i].size() + vma_missing[i].size());
            continue;
        }

        ++stats.remapped_vmas;
        blackbox_register_mem_range(
            static_cast<uint64_t>(vma.start),
            static_cast<uint64_t>(vma.end),
            MemRangeKind::COW_INPLACE,
            vma.ctx_name.c_str());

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

        mf_mprotect(reinterpret_cast<void *>(vma.start), vma_len, PROT_READ, vma.ctx_name.c_str());

        char vbuf[112];
        std::snprintf(vbuf, sizeof(vbuf), "0x%" PRIxPTR "-0x%" PRIxPTR " %s -> r--p",
                      vma.start, vma.end, vma.is_shared ? "r--s" : "r--p");
        blackbox_write_record(
            TraceLevel::DEBUG, TraceDomain::DIFF, TraceKind::DIFF_VMA,
            "cow_inplace_vma", vma.ctx_name.c_str(), vbuf, 0, static_cast<int64_t>(vma_len));
    }

    stats.verified_ok = verify_native_prop_spoof(orig_find_fn, orig_read_cb_fn, orig_get_fn);

    PropSmapsSummary post_smaps = inspect_self_prop_smaps(orig_fopen_fn, orig_fclose_fn);
    {
        char sbuf[112];
        std::snprintf(sbuf, sizeof(sbuf),
                      "vma(s:%u->%u p:%u->%u) dirty=%llu->%lluKB remapped=%u",
                      pre_smaps.shared_vmas, post_smaps.shared_vmas,
                      pre_smaps.private_vmas, post_smaps.private_vmas,
                      static_cast<unsigned long long>(pre_smaps.priv_dirty_kb),
                      static_cast<unsigned long long>(post_smaps.priv_dirty_kb),
                      stats.remapped_vmas);
        blackbox_write_record(
            TraceLevel::WARN, TraceDomain::DIFF, TraceKind::DIFF_VMA,
            "cow_inplace_smaps", "/__properties__/*", sbuf, 0,
            static_cast<int64_t>(post_smaps.priv_dirty_kb));
    }

    emit_prop_before_after_diff("cow_inplace", old_vals, orig_find_fn, orig_read_cb_fn, orig_get_fn);

    char diag_buf[208];
    if (!anon_fail_reason.empty()) {
        std::snprintf(diag_buf, sizeof(diag_buf),
                      "cow_inplace(vmas=%u,ins=%u,po=%u;anon_fail=%s)",
                      stats.remapped_vmas, stats.inserted_new, stats.patch_only_skipped,
                      anon_fail_reason.c_str());
    } else {
        std::snprintf(diag_buf, sizeof(diag_buf),
                      "cow_inplace(vmas=%u,ins=%u,po=%u)",
                      stats.remapped_vmas, stats.inserted_new, stats.patch_only_skipped);
    }
    stats.diag = diag_buf;
    if (stats.verified_ok > 0) {
        inplace_span.commit(diag_buf, static_cast<int64_t>(stats.verified_ok));
    } else {
        inplace_span.fail(0, diag_buf);
    }
    return stats;
}

} // namespace

bool is_native_prop_patched(const char *name) noexcept {
    if (!name || !g_native_prop_patched_any.load(std::memory_order_acquire)) {
        return false;
    }
    pthread_rwlock_rdlock(&g_native_prop_patched_rwlock);
    bool hit = g_native_prop_patched_keys.find(name) != g_native_prop_patched_keys.end();
    pthread_rwlock_unlock(&g_native_prop_patched_rwlock);
    return hit;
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
    std::unordered_set<std::string> verified_keys;
    uint32_t ok_cnt = 0;

    if (orig_find_fn) {
        verified_keys.reserve(g_cfg.build.prop_map.size());
        for (const auto &kv : g_cfg.build.prop_map) {
            const prop_info *pi = orig_find_fn(kv.first.c_str());
            if (!pi) continue;

            std::string actual = read_native_prop_value(pi, kv.first.c_str(), orig_read_cb_fn, orig_get_fn);
            if (actual == kv.second) {
                verified_keys.insert(kv.first);
                ++ok_cnt;
            }
        }
    }

    pthread_rwlock_wrlock(&g_native_prop_patched_rwlock);
    g_native_prop_patched_keys.swap(verified_keys);
    g_native_prop_patched_any.store(!g_native_prop_patched_keys.empty(), std::memory_order_release);
    pthread_rwlock_unlock(&g_native_prop_patched_rwlock);
    return ok_cnt;
}

NativePropSpoofStats apply_cow_prop_spoof(
    const prop_info *(*orig_find_fn)(const char *),
    void (*orig_read_cb_fn)(const prop_info *, T_NativeReadCb, void *),
    int (*orig_get_fn)(const char *, char *),
    FILE *(*orig_fopen_fn)(const char *, const char *),
    int (*orig_fclose_fn)(FILE *)) {
    NativePropSpoofStats stats{};
    if (!g_cfg.build.any_prop_enabled() || !orig_find_fn || g_cfg.build.prop_map.empty()) {
        return stats;
    }

    // 绝对 0 改动安全闸门：不允许在 Zygote 本体 (ppid <= 1) 执行属性区重映射
    if (getppid() <= 1) {
        return stats;
    }

    ErrnoRestorer errno_guard;

    // 1. 预热待改键并记录宿主机原值（供 Before -> After 物理 Diff）
    std::vector<ExistingMatch> existing;
    std::vector<std::pair<std::string, std::string>> missing;
    std::unordered_map<std::string, std::string> old_vals;
    uint32_t patch_only_skipped = 0;
    existing.reserve(g_cfg.build.prop_map.size());
    if (blackbox_is_attached()) {
        old_vals.reserve(g_cfg.build.prop_map.size());
    }

    for (const auto &kv : g_cfg.build.prop_map) {
        if (kv.first.empty()) continue;
        const prop_info *pi = orig_find_fn(kv.first.c_str());
        if (pi) {
            if (blackbox_is_attached()) {
                old_vals[kv.first] = read_native_prop_value(pi, kv.first.c_str(), orig_read_cb_fn, orig_get_fn);
            }
            existing.push_back({reinterpret_cast<uintptr_t>(pi), kv.first, kv.second});
        } else if (g_cfg.build.is_patch_only_prop(kv.first)) {
            ++patch_only_skipped;
        } else {
            missing.emplace_back(kv.first, kv.second);
        }
    }

    if (existing.empty() && missing.empty()) {
        stats.patch_only_skipped = patch_only_skipped;
        stats.diag = "cow_noop(po=" + std::to_string(patch_only_skipped) + ")";
        return stats;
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

    // 2. 采集操作前 VMA 与 smaps 物理快照
    PropSmapsSummary pre_smaps = inspect_self_prop_smaps(orig_fopen_fn, orig_fclose_fn);
    MapsSnapshot snap = capture_maps_snapshot(orig_fopen_fn, orig_fclose_fn);
    std::vector<PropAreaVmaInfo> vmas = extract_prop_vmas_from_snapshot(snap);
    if (vmas.empty()) {
        stats.skipped_props = static_cast<uint32_t>(existing.size() + missing.size());
        stats.patch_only_skipped = patch_only_skipped;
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

    std::string anon_fail_reason;
#if defined(__aarch64__)
    // 3. 优先走匿名克隆 + ContextNode::pa_ 重定向引擎
    NativePropSpoofStats anon_stats{};
    if (try_apply_anon_redirect_cow(
            snap, pre_smaps, old_vals, vmas, anchor_pas, vma_existing, vma_missing, unmapped_groups,
            patch_only_skipped,
            orig_find_fn, orig_read_cb_fn, orig_get_fn, orig_fopen_fn, orig_fclose_fn,
            &anon_stats, &anon_fail_reason)) {
        anon_stats.skipped_props += unplaced_existing;
        return anon_stats;
    }
#else
    anon_fail_reason = "non_arm64";
#endif

    // 4. 引擎内降级：原地 MAP_PRIVATE | MAP_FIXED 重映射（已在 anon_span 记 FALLBACK）
    uint32_t fallback_skipped = unplaced_existing;
    for (const auto &grp : unmapped_groups) {
        fallback_skipped += static_cast<uint32_t>(grp.second.size());
    }
    return apply_inplace_cow_fallback(
        pre_smaps, old_vals, vmas, vma_existing, vma_missing, fallback_skipped, patch_only_skipped,
        anon_fail_reason, orig_find_fn, orig_read_cb_fn, orig_get_fn, orig_fopen_fn, orig_fclose_fn);
}

} // namespace mirage
