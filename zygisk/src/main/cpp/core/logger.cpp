// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#include "core/logger.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_map>
#include <unwind.h>
#include <android/log.h>
#include "core/blackbox.hpp"
#include "core/config.hpp"

namespace mirage {

int g_probe_log_fd = -1;
int64_t g_session_start_mono_ms = 0;

namespace {

constexpr size_t  kMaxProbeFoldKeys  = 1500;
constexpr int64_t kBucketMaxTokens   = 32;
constexpr int64_t kBucketRefillMs    = 50; // 稳态 20 条/秒，突发 32 条（仅作用于 D/V 普通探针）

struct ProbeFoldCounter {
    uint32_t total = 0;
    uint32_t sent  = 0;
};

std::atomic_flag g_probe_spinlock = ATOMIC_FLAG_INIT;
std::unordered_map<uint64_t, ProbeFoldCounter> g_probe_fold_map;

std::atomic<int64_t> g_bucket_tokens{kBucketMaxTokens};
std::atomic<int64_t> g_bucket_last_ms{0};

struct BacktraceState {
    void **current;
    void **end;
};

_Unwind_Reason_Code unwind_callback(struct _Unwind_Context *context, void *arg) {
    auto *state = static_cast<BacktraceState *>(arg);
    uintptr_t pc = _Unwind_GetIP(context);
    if (pc) {
        if (state->current == state->end) {
            return _URC_END_OF_STACK;
        }
        *state->current++ = reinterpret_cast<void *>(pc);
    }
    return _URC_NO_REASON;
}

int64_t monotonic_coarse_ms() noexcept {
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC_COARSE, &ts) != 0) {
        if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    }
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

// 无锁令牌桶限流（CLOCK_MONOTONIC_COARSE）：仅用于普通高频探针，UNMAPPED / 告警永不限流
bool try_consume_probe_token() noexcept {
    int64_t now = monotonic_coarse_ms();
    int64_t last = g_bucket_last_ms.load(std::memory_order_relaxed);
    if (last == 0) {
        g_bucket_last_ms.compare_exchange_strong(last, now, std::memory_order_relaxed);
    } else if (now > last) {
        int64_t elapsed = now - last;
        int64_t add = elapsed / kBucketRefillMs;
        if (add > 0 &&
            g_bucket_last_ms.compare_exchange_strong(
                last, last + add * kBucketRefillMs, std::memory_order_acq_rel)) {
            int64_t cur = g_bucket_tokens.load(std::memory_order_relaxed);
            while (true) {
                int64_t next = std::min<int64_t>(kBucketMaxTokens, cur + add);
                if (g_bucket_tokens.compare_exchange_weak(cur, next, std::memory_order_acq_rel)) {
                    break;
                }
            }
        }
    }

    int64_t cur = g_bucket_tokens.load(std::memory_order_relaxed);
    while (cur > 0) {
        if (g_bucket_tokens.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel)) {
            return true;
        }
    }
    return false;
}

bool is_fold_milestone(uint32_t total) noexcept {
    return total == 2u || total == 5u || total == 10u || total == 25u ||
           total == 50u || total == 100u || (total > 100u && (total % 250u) == 0u);
}

} // namespace

int64_t flight_now_epoch_ms() noexcept {
    struct timespec ts{};
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return static_cast<int64_t>(std::time(nullptr)) * 1000LL;
    }
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

int64_t flight_monotonic_ms() noexcept {
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

uint32_t flight_elapsed_ms() noexcept {
    if (g_session_start_mono_ms <= 0) return 0;
    int64_t d = flight_monotonic_ms() - g_session_start_mono_ms;
    if (d < 0) return 0;
    return (d > 600000LL) ? 600000U : static_cast<uint32_t>(d);
}

std::string sanitize_flight_field(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in) {
        if (c == '\n' || c == '\r' || c == '\t') {
            out.push_back(' ');
        } else if (c == '|') {
            out.push_back('/');
        } else if (c >= 0x20) {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string capture_caller_chain(size_t skip_frames, size_t max_frames) {
    ErrnoRestorer errno_guard;
    constexpr size_t kMaxCap = 12;
    void *buffer[kMaxCap];
    size_t total_to_cap = std::min(kMaxCap, skip_frames + max_frames);

    BacktraceState state{buffer, buffer + total_to_cap};
    _Unwind_Backtrace(unwind_callback, &state);
    size_t count = static_cast<size_t>(state.current - buffer);

    std::ostringstream ss;
    bool first = true;

    for (size_t i = skip_frames; i < count; ++i) {
        Dl_info info{};
        uintptr_t addr = reinterpret_cast<uintptr_t>(buffer[i]);
        if (dladdr(buffer[i], &info) && info.dli_fname) {
            if (std::strstr(info.dli_fname, "mirage_forge") != nullptr) {
                continue;
            }
            const char *slash = std::strrchr(info.dli_fname, '/');
            const char *lib_name = slash ? (slash + 1) : info.dli_fname;
            uintptr_t rel_pc = addr - reinterpret_cast<uintptr_t>(info.dli_fbase);

            if (!first) ss << " <- ";
            first = false;

            char hex_buf[128];
            if (info.dli_sname) {
                uintptr_t sym_off = addr - reinterpret_cast<uintptr_t>(info.dli_saddr);
                std::snprintf(hex_buf, sizeof(hex_buf), "%s!%s+0x%zx",
                              lib_name, info.dli_sname, static_cast<size_t>(sym_off));
            } else {
                std::snprintf(hex_buf, sizeof(hex_buf), "%s+0x%zx",
                              lib_name, static_cast<size_t>(rel_pc));
            }
            ss << hex_buf;
        }
    }
    std::string res = ss.str();
    return res.empty() ? "app_runtime" : res;
}

void write_direct_log_raw(int prio, const char *buf, size_t len, bool mirror_logcat) noexcept {
    ErrnoRestorer errno_guard;
    if (mirror_logcat) {
        __android_log_print(prio, LOG_TAG, "%.*s", static_cast<int>(len), buf);
    }
    int sock = g_probe_log_fd;
    if (sock >= 0 && len > 0) {
        ssize_t sent = send(sock, buf, len, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (sent < 0 && (errno == ENOTSOCK || errno == EBADF)) {
            ssize_t unused = write(sock, buf, len);
            (void)unused;
        }
    }
}

void write_direct_log_line(int prio, const std::string &line, bool mirror_logcat) {
    ErrnoRestorer errno_guard;
    std::string with_nl = line + "\n";
    write_direct_log_raw(prio, with_nl.data(), with_nl.size(), mirror_logcat);
}

void emit_flight_event_pipe(
    const char *phase,
    const char *level,
    const char *domain,
    const char *action,
    const std::string &target,
    const std::string &result,
    int err_no,
    const std::string &detail,
    const std::string &stack) {
    if (g_probe_log_fd < 0) return;
    ErrnoRestorer errno_guard;

    std::ostringstream ss;
    ss << "[FLIGHT_EV]|" << flight_elapsed_ms()
       << "|" << (phase ? phase : "runtime")
       << "|" << (level ? level : "INFO")
       << "|" << (domain ? domain : "CORE")
       << "|" << (action ? action : "event")
       << "|" << sanitize_flight_field(target)
       << "|" << sanitize_flight_field(result)
       << "|" << err_no
       << "|" << sanitize_flight_field(detail)
       << "|" << sanitize_flight_field(stack)
       << "\n";
    std::string line = ss.str();
    write_direct_log_raw(ANDROID_LOG_DEBUG, line.data(), line.size(), false);
}

void emit_probe(const char *domain, const std::string &key, const std::string &val) {
    if (__builtin_expect(!g_cfg.probe.enabled || !domain, 1)) return;
    ErrnoRestorer errno_guard;

    const bool is_unmapped = (std::strstr(domain, "UNMAPPED") != nullptr);
    std::string fold_sig;
    fold_sig.reserve(std::strlen(domain) + key.size() + val.size() + 2);
    fold_sig.append(domain);
    fold_sig.push_back('\x1f');
    fold_sig.append(key);
    fold_sig.push_back('\x1f');
    fold_sig.append(val);
    uint64_t h = hash_str(fold_sig);

    bool is_first = false;
    uint32_t fold_delta = 0;

    while (g_probe_spinlock.test_and_set(std::memory_order_acquire)) {}
    auto it = g_probe_fold_map.find(h);
    if (it == g_probe_fold_map.end()) {
        if (g_probe_fold_map.size() < kMaxProbeFoldKeys) {
            g_probe_fold_map.emplace(h, ProbeFoldCounter{1u, 1u});
            is_first = true;
        }
    } else {
        ++it->second.total;
        if (is_fold_milestone(it->second.total)) {
            fold_delta = it->second.total - it->second.sent;
            it->second.sent = it->second.total;
        }
    }
    g_probe_spinlock.clear(std::memory_order_release);

    if (is_first) {
        // 普通探针走无锁令牌桶限流；UNMAPPED 缺口永不限流
        if (!is_unmapped && !try_consume_probe_token()) {
            return;
        }

        blackbox_write_record(
            is_unmapped ? TraceLevel::WARN : TraceLevel::DEBUG,
            TraceDomain::PROBE,
            is_unmapped ? TraceKind::PROBE_UNMAPPED : TraceKind::PROBE_HIT,
            domain,
            key.c_str(),
            val.c_str(),
            0, 0, 0, 1);

        if (g_probe_log_fd >= 0) {
            std::string stack = capture_caller_chain(2, 4);
            std::ostringstream ss;
            ss << "[PROBE][" << g_cfg.pkg_name << "][" << domain << "] "
               << sanitize_flight_field(key) << " => " << sanitize_flight_field(val)
               << " @@ " << sanitize_flight_field(stack) << "\n";
            std::string line = ss.str();
            write_direct_log_raw(ANDROID_LOG_WARN, line.data(), line.size(), false);
        }
        return;
    }

    if (fold_delta > 0 && g_probe_log_fd >= 0) {
        std::ostringstream ss;
        ss << "[PROBE_FOLD]|" << sanitize_flight_field(domain)
           << "|" << sanitize_flight_field(key)
           << "|" << sanitize_flight_field(val)
           << "|" << fold_delta << "\n";
        std::string line = ss.str();
        write_direct_log_raw(ANDROID_LOG_DEBUG, line.data(), line.size(), false);
    }
}

} // namespace mirage
