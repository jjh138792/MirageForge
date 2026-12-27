// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#include "core/blackbox.hpp"

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <mutex>
#include <sched.h>
#include <sstream>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>
#include "core/companion_uds.hpp"
#include "core/config.hpp"

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

namespace mirage {

namespace {

constexpr size_t kMaxRetainedSessions = 40;

BlackboxRegion *g_bb_region = nullptr;
int64_t g_bb_start_mono_us = 0;
std::atomic<uint32_t> g_in_flight_seq{0};
std::mutex g_sessions_io_mtx;

inline int64_t monotonic_us() noexcept {
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<int64_t>(ts.tv_sec) * 1000000LL + static_cast<int64_t>(ts.tv_nsec) / 1000LL;
}

inline void copy_cstr_trunc(char *dst, size_t cap, const char *src) noexcept {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    for (; i + 1 < cap && src[i] != '\0'; ++i) {
        unsigned char c = static_cast<unsigned char>(src[i]);
        if (c == '\n' || c == '\r' || c == '\t') {
            dst[i] = ' ';
        } else if (c < 0x20) {
            dst[i] = '?';
        } else {
            dst[i] = static_cast<char>(c);
        }
    }
    dst[i] = '\0';
}

inline bool is_alert_level(TraceLevel lv) noexcept {
    return lv >= TraceLevel::WARN;
}

std::string build_bb_flight_json(
    const BlackboxHeader &hdr,
    uint32_t dt_ms,
    const char *phase,
    const char *level,
    const char *domain,
    const char *action,
    const std::string &target,
    const std::string &result,
    int32_t err_no,
    const std::string &detail,
    uint32_t count = 1) {
    int64_t ts_ms = hdr.start_epoch_ms + static_cast<int64_t>(dt_ms);
    std::ostringstream ss;
    ss << "{\"ts\":" << ts_ms
       << ",\"dt_ms\":" << dt_ms
       << ",\"sid\":\"" << json_escape_str(hdr.sid) << "\""
       << ",\"pid\":" << hdr.pid
       << ",\"pkg\":\"" << json_escape_str(hdr.pkg) << "\""
       << ",\"proc\":\"" << json_escape_str(hdr.proc) << "\""
       << ",\"phase\":\"" << json_escape_str(phase) << "\""
       << ",\"level\":\"" << json_escape_str(level) << "\""
       << ",\"domain\":\"" << json_escape_str(domain) << "\""
       << ",\"action\":\"" << json_escape_str(action) << "\""
       << ",\"target\":\"" << json_escape_str(target) << "\""
       << ",\"result\":\"" << json_escape_str(result) << "\""
       << ",\"errno\":" << err_no
       << ",\"detail\":\"" << json_escape_str(detail) << "\""
       << ",\"count\":" << (count > 0 ? count : 1) << "}";
    return ss.str();
}

void write_text_file_atomic_root(const std::string &path, const std::string &content) {
    std::string tmp = path + ".tmp";
    FILE *fp = std::fopen(tmp.c_str(), "w");
    if (!fp) return;
    if (!content.empty()) {
        std::fwrite(content.data(), 1, content.size(), fp);
    }
    std::fflush(fp);
    std::fclose(fp);
    chmod(tmp.c_str(), 0600);
    std::rename(tmp.c_str(), path.c_str());
}

void prune_old_session_files_locked() {
    DIR *dir = opendir(SESSIONS_DIR_PATH);
    if (!dir) return;

    struct SessionFileEntry {
        std::string sid;
        time_t mtime;
    };
    std::vector<SessionFileEntry> traces;
    traces.reserve(64);

    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        std::string name(ent->d_name);
        static constexpr const char *kSuffix = ".trace.log";
        constexpr size_t kSufLen = 10;
        if (name.size() <= kSufLen || name.compare(name.size() - kSufLen, kSufLen, kSuffix) != 0) {
            continue;
        }
        std::string full = std::string(SESSIONS_DIR_PATH) + "/" + name;
        struct stat st{};
        if (stat(full.c_str(), &st) == 0) {
            traces.push_back({name.substr(0, name.size() - kSufLen), st.st_mtime});
        }
    }
    closedir(dir);

    if (traces.size() <= kMaxRetainedSessions) return;
    std::sort(traces.begin(), traces.end(),
              [](const SessionFileEntry &a, const SessionFileEntry &b) {
                  return a.mtime > b.mtime;
              });

    for (size_t i = kMaxRetainedSessions; i < traces.size(); ++i) {
        std::string base = std::string(SESSIONS_DIR_PATH) + "/" + traces[i].sid;
        unlink((base + ".trace.log").c_str());
        unlink((base + ".alert.log").c_str());
        unlink((base + ".bb").c_str());
    }
}

void format_record_line(std::ostringstream &ss, const TraceRecord &r) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "[+%u.%03ums][%s][%s][%s]",
                  r.dt_us / 1000u,
                  r.dt_us % 1000u,
                  trace_level_to_str(static_cast<TraceLevel>(r.level)),
                  trace_domain_to_str(static_cast<TraceDomain>(r.domain)),
                  trace_kind_to_str(static_cast<TraceKind>(r.kind)));
    ss << buf << " " << r.action << " " << r.target;
    if (r.dur_us > 0) ss << " dur=" << r.dur_us << "us";
    if (r.ret_val != 0 || static_cast<TraceKind>(r.kind) == TraceKind::SYSCALL) {
        ss << " ret=" << r.ret_val;
    }
    if (r.err_no != 0) ss << " errno=" << r.err_no;
    if (r.count > 1) ss << " x" << r.count;
    if (r.detail[0] != '\0') ss << " | " << r.detail;
    ss << "\n";
}

} // namespace

const char *trace_level_to_str(TraceLevel lv) noexcept {
    switch (lv) {
        case TraceLevel::TRACE:    return "TRACE";
        case TraceLevel::DEBUG:    return "DEBUG";
        case TraceLevel::INFO:     return "INFO";
        case TraceLevel::OK:       return "OK";
        case TraceLevel::WARN:     return "WARN";
        case TraceLevel::FALLBACK: return "FALLBACK";
        case TraceLevel::ERR:      return "ERR";
        case TraceLevel::FATAL:    return "FATAL";
        default:                   return "INFO";
    }
}

const char *trace_domain_to_str(TraceDomain dom) noexcept {
    switch (dom) {
        case TraceDomain::CORE:     return "CORE";
        case TraceDomain::CONFIG:   return "CONFIG";
        case TraceDomain::PROP:     return "PROP";
        case TraceDomain::COW:      return "COW";
        case TraceDomain::MOUNT_NS: return "MOUNT_NS";
        case TraceDomain::VFS:      return "VFS";
        case TraceDomain::TOPO:     return "TOPO";
        case TraceDomain::LINKER:   return "LINKER";
        case TraceDomain::GOT:      return "GOT";
        case TraceDomain::JAVA:     return "JAVA";
        case TraceDomain::BINDER:   return "BINDER";
        case TraceDomain::GLES:     return "GLES";
        case TraceDomain::VULKAN:   return "VULKAN";
        case TraceDomain::OPENCL:   return "OPENCL";
        case TraceDomain::PROBE:    return "PROBE";
        case TraceDomain::DIFF:     return "DIFF";
        case TraceDomain::VERDICT:  return "VERDICT";
        default:                    return "CORE";
    }
}

const char *trace_kind_to_str(TraceKind k) noexcept {
    switch (k) {
        case TraceKind::EVENT:          return "EVENT";
        case TraceKind::SYSCALL:        return "SYSCALL";
        case TraceKind::SPAN_COMMIT:    return "COMMIT";
        case TraceKind::SPAN_FALLBACK:  return "FALLBACK";
        case TraceKind::SPAN_FAIL:      return "FAIL";
        case TraceKind::SPAN_ABORT:     return "ABORT";
        case TraceKind::DIFF_VMA:       return "DIFF_VMA";
        case TraceKind::DIFF_PROP:      return "DIFF_PROP";
        case TraceKind::DIFF_MOUNT:     return "DIFF_MOUNT";
        case TraceKind::DIFF_GOT:       return "DIFF_GOT";
        case TraceKind::PROBE_HIT:      return "PROBE_HIT";
        case TraceKind::PROBE_UNMAPPED: return "PROBE_UNMAPPED";
        default:                        return "EVENT";
    }
}

const char *mem_range_kind_to_str(MemRangeKind k) noexcept {
    switch (k) {
        case MemRangeKind::COW_ANON:      return "COW_ANON";
        case MemRangeKind::COW_SYNTH:     return "COW_SYNTH";
        case MemRangeKind::COW_INPLACE:   return "COW_INPLACE";
        case MemRangeKind::PROP_NS_VMA:   return "PROP_NS_VMA";
        case MemRangeKind::GOT_SLOT_PAGE: return "GOT_SLOT_PAGE";
        case MemRangeKind::HOOKED_ELF:    return "HOOKED_ELF";
        default:                          return "UNKNOWN";
    }
}

bool blackbox_attach_and_close_fd(int bb_fd) noexcept {
    if (bb_fd < 0) return false;
    if (g_bb_region) {
        close(bb_fd);
        return true;
    }

    void *mem = mmap(nullptr, kBlackboxTotalBytes, PROT_READ | PROT_WRITE, MAP_SHARED, bb_fd, 0);
    close(bb_fd); // MAP_SHARED 持有独立内核引用，立即关 fd 避免在 /proc/self/fd 暴露
    if (mem == MAP_FAILED) {
        return false;
    }

    auto *reg = static_cast<BlackboxRegion *>(mem);
    if (reg->hdr.magic != kBlackboxMagic || reg->hdr.version != kBlackboxVersion) {
        munmap(mem, kBlackboxTotalBytes);
        return false;
    }

    g_bb_start_mono_us = monotonic_us();
    g_bb_region = reg;
    return true;
}

void blackbox_mark_finished(bool zero_residence) noexcept {
    BlackboxRegion *reg = g_bb_region;
    if (!reg) return;
    reg->in_flight.active.store(0u, std::memory_order_release);
    reg->hdr.flags |= kBbFlagFinished;
    if (zero_residence) {
        reg->hdr.flags |= kBbFlagZeroRes;
    }
    std::atomic_thread_fence(std::memory_order_release);
}

void blackbox_detach() noexcept {
    BlackboxRegion *reg = g_bb_region;
    g_bb_region = nullptr;
    if (reg) {
        munmap(reg, kBlackboxTotalBytes);
    }
}

bool blackbox_is_attached() noexcept {
    return g_bb_region != nullptr;
}

uint32_t blackbox_elapsed_us() noexcept {
    if (g_bb_start_mono_us <= 0) return 0;
    int64_t diff = monotonic_us() - g_bb_start_mono_us;
    if (diff <= 0) return 0;
    if (diff > 0xFFFFFFFFLL) return 0xFFFFFFFFu;
    return static_cast<uint32_t>(diff);
}

void blackbox_write_record(
    TraceLevel level,
    TraceDomain domain,
    TraceKind kind,
    const char *action,
    const char *target,
    const char *detail,
    int32_t err_no,
    int64_t ret_val,
    uint32_t dur_us,
    uint16_t count) noexcept {
    BlackboxRegion *reg = g_bb_region;
    if (!reg) return;

    if (is_alert_level(level)) {
        reg->hdr.alert_count.fetch_add(1u, std::memory_order_relaxed);
        reg->hdr.flags |= kBbFlagHasAlert;
        if (level == TraceLevel::FATAL) {
            reg->hdr.flags |= kBbFlagHasFatal;
        }
    }

    uint32_t slot = reg->hdr.write_seq.fetch_add(1u, std::memory_order_acq_rel);
    if (slot >= kBlackboxMaxRecords) {
        reg->hdr.dropped_records.fetch_add(1u, std::memory_order_relaxed);
        reg->hdr.flags |= kBbFlagTruncated;
        return;
    }

    TraceRecord &rec = reg->records[slot];
    rec.dt_us   = blackbox_elapsed_us();
    rec.dur_us  = dur_us;
    rec.err_no  = err_no;
    rec.ret_val = ret_val;
    rec.level   = static_cast<uint16_t>(level);
    rec.domain  = static_cast<uint16_t>(domain);
    rec.kind    = static_cast<uint16_t>(kind);
    rec.count   = count;
    copy_cstr_trunc(rec.action, sizeof(rec.action), action);
    copy_cstr_trunc(rec.target, sizeof(rec.target), target);
    copy_cstr_trunc(rec.detail, sizeof(rec.detail), detail);
    rec.committed.store(1u, std::memory_order_release);
}

void blackbox_register_mem_range(
    uint64_t start,
    uint64_t end,
    MemRangeKind kind,
    const char *tag,
    uint16_t flags) noexcept {
    BlackboxRegion *reg = g_bb_region;
    if (!reg || end <= start) return;

    uint32_t idx = reg->hdr.map_range_count.fetch_add(1u, std::memory_order_acq_rel);
    if (idx >= kBlackboxMaxRanges) return;

    BlackboxMemRange &ent = reg->ranges[idx];
    ent.start    = start;
    ent.end      = end;
    ent.kind     = static_cast<uint16_t>(kind);
    ent.flags    = flags;
    ent.reserved = 0;
    copy_cstr_trunc(ent.tag, sizeof(ent.tag), tag);
}

void blackbox_set_in_flight(
    TraceDomain domain,
    TraceKind kind,
    const char *op_name,
    const char *target,
    uint64_t arg0,
    uint64_t arg1) noexcept {
    BlackboxRegion *reg = g_bb_region;
    if (!reg) return;

    InFlightOp &op = reg->in_flight;
    op.active.store(0u, std::memory_order_release);
    op.seq     = g_in_flight_seq.fetch_add(1u, std::memory_order_relaxed) + 1u;
    op.dt_us   = blackbox_elapsed_us();
    op.domain  = static_cast<uint16_t>(domain);
    op.op_kind = static_cast<uint16_t>(kind);
    op.arg0    = arg0;
    op.arg1    = arg1;
    copy_cstr_trunc(op.op_name, sizeof(op.op_name), op_name);
    copy_cstr_trunc(op.target, sizeof(op.target), target);
    op.active.store(1u, std::memory_order_release);
}

void blackbox_clear_in_flight() noexcept {
    BlackboxRegion *reg = g_bb_region;
    if (!reg) return;
    reg->in_flight.active.store(0u, std::memory_order_release);
}

// ============================================================================
// TraceSpan RAII 实现
// ============================================================================
TraceSpan::TraceSpan(
    TraceDomain domain,
    const char *action,
    const char *target,
    bool track_in_flight) noexcept
    : domain_(domain),
      start_us_(blackbox_elapsed_us()),
      track_in_flight_(track_in_flight),
      settled_(false) {
    copy_cstr_trunc(action_, sizeof(action_), action);
    copy_cstr_trunc(target_, sizeof(target_), target);
    if (track_in_flight_) {
        blackbox_set_in_flight(domain_, TraceKind::SPAN_COMMIT, action_, target_);
    }
}

TraceSpan::~TraceSpan() noexcept {
    if (!settled_) {
        uint32_t now_us = blackbox_elapsed_us();
        uint32_t dur = (now_us >= start_us_) ? (now_us - start_us_) : 0u;
        blackbox_write_record(
            TraceLevel::ERR, domain_, TraceKind::SPAN_ABORT,
            action_, target_, "[ABORTED_WITHOUT_COMMIT]",
            0, -1, dur);
    }
    if (track_in_flight_) {
        blackbox_clear_in_flight();
    }
}

void TraceSpan::commit(const char *detail, int64_t ret_val) noexcept {
    if (settled_) return;
    settled_ = true;
    uint32_t now_us = blackbox_elapsed_us();
    uint32_t dur = (now_us >= start_us_) ? (now_us - start_us_) : 0u;
    blackbox_write_record(
        TraceLevel::OK, domain_, TraceKind::SPAN_COMMIT,
        action_, target_, detail ? detail : "",
        0, ret_val, dur);
}

void TraceSpan::fallback_to(const char *next_target, int err_no, const char *reason) noexcept {
    if (settled_) return;
    settled_ = true;
    uint32_t now_us = blackbox_elapsed_us();
    uint32_t dur = (now_us >= start_us_) ? (now_us - start_us_) : 0u;
    char detail_buf[112];
    std::snprintf(detail_buf, sizeof(detail_buf), "fallback_to=%s%s%s",
                  next_target ? next_target : "none",
                  (reason && reason[0] != '\0') ? " reason=" : "",
                  (reason && reason[0] != '\0') ? reason : "");
    blackbox_write_record(
        TraceLevel::FALLBACK, domain_, TraceKind::SPAN_FALLBACK,
        action_, target_, detail_buf,
        err_no, -1, dur);
}

void TraceSpan::fail(int err_no, const char *reason) noexcept {
    if (settled_) return;
    settled_ = true;
    uint32_t now_us = blackbox_elapsed_us();
    uint32_t dur = (now_us >= start_us_) ? (now_us - start_us_) : 0u;
    blackbox_write_record(
        TraceLevel::ERR, domain_, TraceKind::SPAN_FAIL,
        action_, target_, reason ? reason : "failed",
        err_no, -1, dur);
}

// ============================================================================
// 系统调用薄封装实现（严格保留调用后的真实 errno）
// ============================================================================
int mf_unshare(int flags, const char *tag) noexcept {
    uint32_t t0 = blackbox_elapsed_us();
    blackbox_set_in_flight(TraceDomain::MOUNT_NS, TraceKind::SYSCALL, "unshare", tag,
                           static_cast<uint64_t>(flags), 0);
    int rc = unshare(flags);
    int call_err = (rc == 0) ? 0 : errno;
    blackbox_clear_in_flight();

    uint32_t dur = blackbox_elapsed_us() - t0;
    char d[64];
    std::snprintf(d, sizeof(d), "flags=0x%x", static_cast<unsigned>(flags));
    blackbox_write_record(
        rc == 0 ? TraceLevel::OK : TraceLevel::ERR,
        TraceDomain::MOUNT_NS, TraceKind::SYSCALL,
        "unshare", tag, d, call_err, rc, dur);
    errno = call_err;
    return rc;
}

int mf_open(const char *path, int flags, mode_t mode, const char *tag) noexcept {
    uint32_t t0 = blackbox_elapsed_us();
    int fd = open(path, flags, mode);
    int call_err = (fd >= 0) ? 0 : errno;

    uint32_t dur = blackbox_elapsed_us() - t0;
    char d[64];
    std::snprintf(d, sizeof(d), "flags=0x%x mode=0%o", static_cast<unsigned>(flags), static_cast<unsigned>(mode));
    blackbox_write_record(
        fd >= 0 ? TraceLevel::DEBUG : TraceLevel::WARN,
        TraceDomain::CORE, TraceKind::SYSCALL,
        tag ? tag : "open", path ? path : "", d, call_err, fd, dur);
    errno = call_err;
    return fd;
}

void *mf_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off, const char *tag) noexcept {
    uint32_t t0 = blackbox_elapsed_us();
    blackbox_set_in_flight(TraceDomain::COW, TraceKind::SYSCALL, "mmap", tag,
                           reinterpret_cast<uint64_t>(addr), static_cast<uint64_t>(len));
    void *res = mmap(addr, len, prot, flags, fd, off);
    int call_err = (res != MAP_FAILED) ? 0 : errno;
    blackbox_clear_in_flight();

    uint32_t dur = blackbox_elapsed_us() - t0;
    char d[96];
    std::snprintf(d, sizeof(d), "req=0x%" PRIxPTR " len=%zu prot=0x%x flags=0x%x fd=%d",
                  reinterpret_cast<uintptr_t>(addr), len,
                  static_cast<unsigned>(prot), static_cast<unsigned>(flags), fd);
    blackbox_write_record(
        res != MAP_FAILED ? TraceLevel::DEBUG : TraceLevel::ERR,
        TraceDomain::COW, TraceKind::SYSCALL,
        "mmap", tag, d, call_err,
        res != MAP_FAILED ? static_cast<int64_t>(reinterpret_cast<uintptr_t>(res)) : -1, dur);
    errno = call_err;
    return res;
}

int mf_mprotect(void *addr, size_t len, int prot, const char *tag) noexcept {
    uint32_t t0 = blackbox_elapsed_us();
    blackbox_set_in_flight(TraceDomain::COW, TraceKind::SYSCALL, "mprotect", tag,
                           reinterpret_cast<uint64_t>(addr), static_cast<uint64_t>(len));
    int rc = mprotect(addr, len, prot);
    int call_err = (rc == 0) ? 0 : errno;
    blackbox_clear_in_flight();

    uint32_t dur = blackbox_elapsed_us() - t0;
    char d[80];
    std::snprintf(d, sizeof(d), "addr=0x%" PRIxPTR " len=%zu prot=0x%x",
                  reinterpret_cast<uintptr_t>(addr), len, static_cast<unsigned>(prot));
    blackbox_write_record(
        rc == 0 ? TraceLevel::DEBUG : TraceLevel::ERR,
        TraceDomain::COW, TraceKind::SYSCALL,
        "mprotect", tag, d, call_err, rc, dur);
    errno = call_err;
    return rc;
}

int mf_prctl(int option, unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5, const char *tag) noexcept {
    uint32_t t0 = blackbox_elapsed_us();
    int rc = prctl(option, a2, a3, a4, a5);
    int call_err = (rc == 0) ? 0 : errno;

    uint32_t dur = blackbox_elapsed_us() - t0;
    char d[64];
    std::snprintf(d, sizeof(d), "opt=0x%x a2=0x%lx", static_cast<unsigned>(option), a2);
    blackbox_write_record(
        rc == 0 ? TraceLevel::DEBUG : TraceLevel::WARN,
        TraceDomain::COW, TraceKind::SYSCALL,
        "prctl", tag, d, call_err, rc, dur);
    errno = call_err;
    return rc;
}

int mf_mount(const char *src, const char *tgt, const char *fstype, unsigned long flags, const void *data, const char *tag) noexcept {
    uint32_t t0 = blackbox_elapsed_us();
    blackbox_set_in_flight(TraceDomain::MOUNT_NS, TraceKind::SYSCALL, "mount", tgt ? tgt : tag,
                           flags, 0);
    int rc = mount(src, tgt, fstype, flags, data);
    int call_err = (rc == 0) ? 0 : errno;
    blackbox_clear_in_flight();

    uint32_t dur = blackbox_elapsed_us() - t0;
    char d[96];
    std::snprintf(d, sizeof(d), "src=%s fs=%s flags=0x%lx",
                  src ? src : "null", fstype ? fstype : "null", flags);
    blackbox_write_record(
        rc == 0 ? TraceLevel::DEBUG : TraceLevel::ERR,
        TraceDomain::MOUNT_NS, TraceKind::SYSCALL,
        tag ? tag : "mount", tgt ? tgt : "", d, call_err, rc, dur);
    errno = call_err;
    return rc;
}

int mf_setxattr(const char *path, const char *name, const void *val, size_t size, int flags, const char *tag) noexcept {
    uint32_t t0 = blackbox_elapsed_us();
    int rc = setxattr(path, name, val, size, flags);
    int call_err = (rc == 0) ? 0 : errno;

    uint32_t dur = blackbox_elapsed_us() - t0;
    blackbox_write_record(
        rc == 0 ? TraceLevel::DEBUG : TraceLevel::WARN,
        TraceDomain::MOUNT_NS, TraceKind::SYSCALL,
        tag ? tag : "setxattr", path ? path : "", name ? name : "", call_err, rc, dur);
    errno = call_err;
    return rc;
}

int mf_lsetxattr(const char *path, const char *name, const void *val, size_t size, int flags, const char *tag) noexcept {
    uint32_t t0 = blackbox_elapsed_us();
    int rc = lsetxattr(path, name, val, size, flags);
    int call_err = (rc == 0) ? 0 : errno;

    uint32_t dur = blackbox_elapsed_us() - t0;
    blackbox_write_record(
        rc == 0 ? TraceLevel::DEBUG : TraceLevel::WARN,
        TraceDomain::MOUNT_NS, TraceKind::SYSCALL,
        tag ? tag : "lsetxattr", path ? path : "", name ? name : "", call_err, rc, dur);
    errno = call_err;
    return rc;
}

// ============================================================================
// Companion 侧：创建匿名 256KB memfd 黑匣子 & 一源二出落盘解码
// ============================================================================
int companion_create_blackbox_memfd(
    const std::string &sid,
    int32_t pid,
    int32_t uid,
    const std::string &pkg,
    const std::string &proc,
    const std::string &version_str,
    int64_t start_epoch_ms,
    int64_t start_mono_ms) noexcept {
    int fd = static_cast<int>(syscall(__NR_memfd_create, "", MFD_CLOEXEC));
    if (fd < 0) return -1;

    if (ftruncate(fd, static_cast<off_t>(kBlackboxTotalBytes)) != 0) {
        close(fd);
        return -1;
    }

    void *mem = mmap(nullptr, kBlackboxTotalBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mem == MAP_FAILED) {
        close(fd);
        return -1;
    }

    std::memset(mem, 0, kBlackboxTotalBytes);
    auto *reg = static_cast<BlackboxRegion *>(mem);
    reg->hdr.magic          = kBlackboxMagic;
    reg->hdr.version        = kBlackboxVersion;
    reg->hdr.flags          = 0;
    reg->hdr.pid            = pid;
    reg->hdr.uid            = uid;
    reg->hdr.start_epoch_ms = start_epoch_ms;
    reg->hdr.start_mono_ms  = start_mono_ms;
    reg->hdr.write_seq.store(0u, std::memory_order_relaxed);
    reg->hdr.dropped_records.store(0u, std::memory_order_relaxed);
    reg->hdr.alert_count.store(0u, std::memory_order_relaxed);
    reg->hdr.map_range_count.store(0u, std::memory_order_relaxed);
    reg->in_flight.active.store(0u, std::memory_order_relaxed);

    copy_cstr_trunc(reg->hdr.sid, sizeof(reg->hdr.sid), sid.c_str());
    copy_cstr_trunc(reg->hdr.pkg, sizeof(reg->hdr.pkg), pkg.c_str());
    copy_cstr_trunc(reg->hdr.proc, sizeof(reg->hdr.proc), proc.c_str());
    copy_cstr_trunc(reg->hdr.version_str, sizeof(reg->hdr.version_str), version_str.c_str());

    std::atomic_thread_fence(std::memory_order_release);
    munmap(mem, kBlackboxTotalBytes);
    return fd;
}

void companion_decode_and_flush_blackbox(
    int bb_fd,
    bool app_crashed_or_eof,
    std::vector<std::string> *out_alert_flight_jsons) {
    if (bb_fd < 0) return;

    void *mem = mmap(nullptr, kBlackboxTotalBytes, PROT_READ, MAP_SHARED, bb_fd, 0);
    if (mem == MAP_FAILED) return;

    const auto *reg = static_cast<const BlackboxRegion *>(mem);
    if (reg->hdr.magic != kBlackboxMagic || reg->hdr.version != kBlackboxVersion ||
        reg->hdr.sid[0] == '\0') {
        munmap(mem, kBlackboxTotalBytes);
        return;
    }

    const uint32_t raw_seq = reg->hdr.write_seq.load(std::memory_order_acquire);
    const uint32_t rec_cnt = std::min<uint32_t>(raw_seq, static_cast<uint32_t>(kBlackboxMaxRecords));
    const uint32_t dropped = reg->hdr.dropped_records.load(std::memory_order_acquire);
    const uint32_t range_cnt = std::min<uint32_t>(
        reg->hdr.map_range_count.load(std::memory_order_acquire),
        static_cast<uint32_t>(kBlackboxMaxRanges));
    const bool in_flight_alive = (reg->in_flight.active.load(std::memory_order_acquire) != 0);

    std::ostringstream alert_ss;
    std::ostringstream trace_ss;

    auto write_header = [&](std::ostringstream &ss) {
        ss << "=== MirageForge Blackbox Session #" << reg->hdr.sid << " ===\n"
           << "pkg=" << reg->hdr.pkg
           << " proc=" << reg->hdr.proc
           << " pid=" << reg->hdr.pid
           << " uid=" << reg->hdr.uid
           << " ver=" << reg->hdr.version_str
           << " records=" << rec_cnt
           << " dropped=" << dropped
           << " ranges=" << range_cnt
           << " finished=" << ((reg->hdr.flags & kBbFlagFinished) ? 1 : 0)
           << " zero_res=" << ((reg->hdr.flags & kBbFlagZeroRes) ? 1 : 0)
           << "\n";
    };

    write_header(alert_ss);
    write_header(trace_ss);

    // 1. 暴毙遗言槽（若进程异常退出时仍未清零，100% 浮于 .alert.log 最顶部）
    if (in_flight_alive && app_crashed_or_eof) {
        const auto &op = reg->in_flight;
        char op_line[384];
        std::snprintf(op_line, sizeof(op_line),
                      "[FATAL][IN_FLIGHT_OP] seq=%u dt=%u.%03ums domain=%s op=%s target=%s arg0=0x%" PRIx64 " arg1=0x%" PRIx64 "\n",
                      op.seq,
                      op.dt_us / 1000u, op.dt_us % 1000u,
                      trace_domain_to_str(static_cast<TraceDomain>(op.domain)),
                      op.op_name, op.target, op.arg0, op.arg1);
        alert_ss << op_line;
        trace_ss << op_line;

        if (out_alert_flight_jsons) {
            char detail_buf[256];
            std::snprintf(detail_buf, sizeof(detail_buf),
                          "last_op=%s arg0=0x%" PRIx64 " arg1=0x%" PRIx64 " dt=%uus",
                          op.op_name, op.arg0, op.arg1, op.dt_us);
            out_alert_flight_jsons->push_back(build_bb_flight_json(
                reg->hdr, op.dt_us / 1000u, "runtime", "ERR",
                trace_domain_to_str(static_cast<TraceDomain>(op.domain)),
                "in_flight_abort", op.target, "IN_FLIGHT_CRASH", 0, detail_buf));
        }
    }

    // 2. 地址归属区间登记表（写入 .trace.log，供 1C-3 尸检与人工复盘）
    if (range_cnt > 0) {
        trace_ss << "--- Memory Ranges (" << range_cnt << ") ---\n";
        for (uint32_t i = 0; i < range_cnt; ++i) {
            const auto &mr = reg->ranges[i];
            char rbuf[160];
            std::snprintf(rbuf, sizeof(rbuf), "  [%u] %s 0x%" PRIx64 "-0x%" PRIx64 " flags=0x%x %s\n",
                          i,
                          mem_range_kind_to_str(static_cast<MemRangeKind>(mr.kind)),
                          mr.start, mr.end,
                          static_cast<unsigned>(mr.flags),
                          mr.tag);
            trace_ss << rbuf;
        }
    }

    // 3. 一源二出：全量记录进 .trace.log，仅高价值告警/降级/失败进 .alert.log 并同步摘要至 flight_log
    trace_ss << "--- Trace Stream ---\n";
    uint32_t alert_lines = 0;
    for (uint32_t i = 0; i < rec_cnt; ++i) {
        const auto &r = reg->records[i];
        if (r.committed.load(std::memory_order_acquire) == 0) continue;

        format_record_line(trace_ss, r);

        auto lv = static_cast<TraceLevel>(r.level);
        auto tk = static_cast<TraceKind>(r.kind);
        bool high_signal = is_alert_level(lv) ||
                           tk == TraceKind::SPAN_FALLBACK ||
                           tk == TraceKind::SPAN_FAIL ||
                           tk == TraceKind::SPAN_ABORT;
        if (high_signal) {
            format_record_line(alert_ss, r);
            ++alert_lines;

            if (out_alert_flight_jsons &&
                (lv == TraceLevel::FALLBACK || lv == TraceLevel::ERR || lv == TraceLevel::FATAL)) {
                const char *fl_lv = (lv == TraceLevel::FALLBACK) ? "WARN" : "ERR";
                out_alert_flight_jsons->push_back(build_bb_flight_json(
                    reg->hdr,
                    r.dt_us / 1000u,
                    "blackbox",
                    fl_lv,
                    trace_domain_to_str(static_cast<TraceDomain>(r.domain)),
                    r.action,
                    r.target,
                    trace_kind_to_str(tk),
                    r.err_no,
                    r.detail,
                    r.count));
            }
        }
    }

    if (alert_lines == 0 && !(in_flight_alive && app_crashed_or_eof)) {
        alert_ss << "(no warnings, fallbacks, or errors)\n";
    }

    std::string sid_str(reg->hdr.sid);
    munmap(mem, kBlackboxTotalBytes);

    std::lock_guard<std::mutex> lock(g_sessions_io_mtx);
    mkdir(DATA_ROOT_DIR, 0700);
    mkdir(SESSIONS_DIR_PATH, 0700);
    std::string base = std::string(SESSIONS_DIR_PATH) + "/" + sid_str;
    write_text_file_atomic_root(base + ".alert.log", alert_ss.str());
    write_text_file_atomic_root(base + ".trace.log", trace_ss.str());
    prune_old_session_files_locked();
}

} // namespace mirage
