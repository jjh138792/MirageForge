// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <sys/types.h>
#include <vector>

namespace mirage {

constexpr const char *SESSIONS_DIR_PATH = "/data/adb/mirage_forge/sessions";

constexpr uint32_t kBlackboxMagic      = 0x4D464242u; // "MFBB"
constexpr uint16_t kBlackboxVersion    = 1u;
constexpr size_t   kBlackboxTotalBytes = 256u * 1024u;
constexpr size_t   kBlackboxMaxRanges  = 64u;
constexpr size_t   kBlackboxMaxRecords = 1003u;

enum BlackboxHeaderFlags : uint16_t {
    kBbFlagFinished  = 1u << 0,
    kBbFlagZeroRes   = 1u << 1,
    kBbFlagHasAlert  = 1u << 2,
    kBbFlagHasFatal  = 1u << 3,
    kBbFlagTruncated = 1u << 4,
};

enum class TraceLevel : uint16_t {
    TRACE    = 0,
    DEBUG    = 1,
    INFO     = 2,
    OK       = 3,
    WARN     = 4,
    FALLBACK = 5,
    ERR      = 6,
    FATAL    = 7,
};

enum class TraceDomain : uint16_t {
    CORE     = 0,
    CONFIG   = 1,
    PROP     = 2,
    COW      = 3,
    MOUNT_NS = 4,
    VFS      = 5,
    TOPO     = 6,
    LINKER   = 7,
    GOT      = 8,
    JAVA     = 9,
    BINDER   = 10,
    GLES     = 11,
    VULKAN   = 12,
    OPENCL   = 13,
    PROBE    = 14,
    DIFF     = 15,
    VERDICT  = 16,
};

enum class TraceKind : uint16_t {
    EVENT          = 0,
    SYSCALL        = 1,
    SPAN_COMMIT    = 2,
    SPAN_FALLBACK  = 3,
    SPAN_FAIL      = 4,
    SPAN_ABORT     = 5,
    DIFF_VMA       = 6,
    DIFF_PROP      = 7,
    DIFF_MOUNT     = 8,
    DIFF_GOT       = 9,
    PROBE_HIT      = 10,
    PROBE_UNMAPPED = 11,
};

enum class MemRangeKind : uint16_t {
    UNKNOWN       = 0,
    COW_ANON      = 1,
    COW_SYNTH     = 2,
    COW_INPLACE   = 3,
    PROP_NS_VMA   = 4,
    GOT_SLOT_PAGE = 5,
    HOOKED_ELF    = 6,
};

static_assert(sizeof(std::atomic<uint32_t>) == 4, "atomic<uint32_t> must be 4 bytes");

struct BlackboxHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    int32_t  pid;
    int32_t  uid;
    int64_t  start_epoch_ms;
    int64_t  start_mono_ms;
    std::atomic<uint32_t> write_seq;
    std::atomic<uint32_t> dropped_records;
    std::atomic<uint32_t> alert_count;
    std::atomic<uint32_t> map_range_count;
    char     sid[32];
    char     pkg[128];
    char     proc[128];
    char     version_str[32];
    uint8_t  reserved[656];
};
static_assert(sizeof(BlackboxHeader) == 1024, "BlackboxHeader must be 1024 bytes");

struct InFlightOp {
    std::atomic<uint32_t> active;
    uint32_t seq;
    uint32_t dt_us;
    uint16_t domain;
    uint16_t op_kind;
    uint64_t arg0;
    uint64_t arg1;
    char     op_name[48];
    char     target[128];
    uint8_t  reserved[48];
};
static_assert(sizeof(InFlightOp) == 256, "InFlightOp must be 256 bytes");

struct BlackboxMemRange {
    uint64_t start;
    uint64_t end;
    uint16_t kind;
    uint16_t flags;
    uint32_t reserved;
    char     tag[40];
};
static_assert(sizeof(BlackboxMemRange) == 64, "BlackboxMemRange must be 64 bytes");

struct TraceRecord {
    std::atomic<uint32_t> committed;
    uint32_t dt_us;
    uint32_t dur_us;
    int32_t  err_no;
    int64_t  ret_val;
    uint16_t level;
    uint16_t domain;
    uint16_t kind;
    uint16_t count;
    char     action[32];
    char     target[80];
    char     detail[112];
};
static_assert(sizeof(TraceRecord) == 256, "TraceRecord must be 256 bytes");

struct BlackboxRegion {
    BlackboxHeader   hdr;
    InFlightOp       in_flight;
    BlackboxMemRange ranges[kBlackboxMaxRanges];
    TraceRecord      records[kBlackboxMaxRecords];
};
static_assert(sizeof(BlackboxRegion) == kBlackboxTotalBytes, "BlackboxRegion must be exact 256KB");

const char *trace_level_to_str(TraceLevel lv) noexcept;
const char *trace_domain_to_str(TraceDomain dom) noexcept;
const char *trace_kind_to_str(TraceKind k) noexcept;
const char *mem_range_kind_to_str(MemRangeKind k) noexcept;

// ============================================================================
// App 侧生命周期：由 App (preAppSpecialize) 创建本域匿名 memfd 并 mmap，
// 将 fd 通过 SCM_RIGHTS 移交 Companion 后立即 close(fd)；零驻留前 munmap 零痕迹
// ============================================================================
int blackbox_create_and_attach(
    const std::string &sid,
    int32_t pid,
    int32_t uid,
    const std::string &pkg,
    const std::string &proc,
    const std::string &version_str,
    int64_t start_epoch_ms,
    int64_t start_mono_ms,
    uint8_t *out_fail_stage = nullptr,
    int32_t *out_errno = nullptr) noexcept;

void blackbox_mark_finished(bool zero_residence) noexcept;
void blackbox_detach() noexcept;
bool blackbox_is_attached() noexcept;

uint32_t blackbox_elapsed_us() noexcept;

void blackbox_write_record(
    TraceLevel level,
    TraceDomain domain,
    TraceKind kind,
    const char *action,
    const char *target,
    const char *detail,
    int32_t err_no = 0,
    int64_t ret_val = 0,
    uint32_t dur_us = 0,
    uint16_t count = 1) noexcept;

void blackbox_register_mem_range(
    uint64_t start,
    uint64_t end,
    MemRangeKind kind,
    const char *tag,
    uint16_t flags = 0) noexcept;

void blackbox_set_in_flight(
    TraceDomain domain,
    TraceKind kind,
    const char *op_name,
    const char *target,
    uint64_t arg0 = 0,
    uint64_t arg1 = 0) noexcept;

void blackbox_clear_in_flight() noexcept;

// ============================================================================
// RAII 事务记账器：强制显式 commit / fallback_to / fail，析构未交账记 SPAN_ABORT
// ============================================================================
class TraceSpan {
public:
    TraceSpan(
        TraceDomain domain,
        const char *action,
        const char *target,
        bool track_in_flight = false) noexcept;

    ~TraceSpan() noexcept;

    TraceSpan(const TraceSpan &) = delete;
    TraceSpan &operator=(const TraceSpan &) = delete;

    void commit(const char *detail = "", int64_t ret_val = 0) noexcept;
    void fallback_to(const char *next_target, int err_no, const char *reason = "") noexcept;
    void fail(int err_no, const char *reason = "") noexcept;

private:
    TraceDomain domain_;
    char action_[32];
    char target_[80];
    uint32_t start_us_;
    bool track_in_flight_;
    bool settled_;
};

// ============================================================================
// 系统调用薄封装：自动记录入参、返回值、errno、微秒耗时与 in_flight 遗言槽
// ============================================================================
int   mf_unshare(int flags, const char *tag = "unshare") noexcept;
int   mf_open(const char *path, int flags, mode_t mode, const char *tag = "open") noexcept;
void *mf_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off, const char *tag = "mmap") noexcept;
int   mf_mprotect(void *addr, size_t len, int prot, const char *tag = "mprotect") noexcept;
int   mf_prctl(int option, unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5, const char *tag = "prctl") noexcept;
int   mf_mount(const char *src, const char *tgt, const char *fstype, unsigned long flags, const void *data, const char *tag = "mount") noexcept;
int   mf_setxattr(const char *path, const char *name, const void *val, size_t size, int flags, const char *tag = "setxattr") noexcept;
int   mf_lsetxattr(const char *path, const char *name, const void *val, size_t size, int flags, const char *tag = "lsetxattr") noexcept;

// ============================================================================
// Companion / Root 侧：解码 App 传来的匿名 256KB memfd 黑匣子并一源二出落盘
// ============================================================================
void companion_decode_and_flush_blackbox(
    int bb_fd,
    bool app_crashed_or_eof,
    std::vector<std::string> *out_alert_flight_jsons);

} // namespace mirage
