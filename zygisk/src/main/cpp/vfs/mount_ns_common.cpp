// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#include "vfs/mount_ns_common.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <unordered_map>
#include "vfs/mem_sysinfo.hpp"

#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0x40000000
#endif

#ifndef AT_EMPTY_PATH
#define AT_EMPTY_PATH 0x1000
#endif

// Linux 5.2+ 新挂载与 pidfd API 全架构统一系统调用号（arm64 / arm / x86_64 / x86）
#ifndef __NR_open_tree
#define __NR_open_tree 428
#endif
#ifndef __NR_move_mount
#define __NR_move_mount 429
#endif
#ifndef __NR_fsopen
#define __NR_fsopen 430
#endif
#ifndef __NR_fsconfig
#define __NR_fsconfig 431
#endif
#ifndef __NR_fsmount
#define __NR_fsmount 432
#endif
#ifndef __NR_pidfd_open
#define __NR_pidfd_open 434
#endif
#ifndef __NR_mount_setattr
#define __NR_mount_setattr 442
#endif

namespace mirage {

namespace {

constexpr int          kMaxUnixCmsgFds       = 4;
constexpr unsigned int kFsopenCloexec        = 0x00000001u;
constexpr unsigned int kFsconfigSetString    = 1u;
constexpr unsigned int kFsconfigCmdCreate    = 6u;
constexpr unsigned int kFsmountCloexec       = 0x00000001u;
constexpr unsigned int kMountAttrRdonly      = 0x00000001u;
constexpr unsigned int kMountAttrNosuid      = 0x00000002u;
constexpr unsigned int kMountAttrNodev       = 0x00000004u;
constexpr unsigned int kOpenTreeClone        = 1u;
constexpr unsigned int kOpenTreeCloexec      = static_cast<unsigned int>(O_CLOEXEC);
constexpr unsigned int kMoveMountFEmptyPath  = 0x00000004u;

constexpr size_t   kMaxTrackedSessions = 64;
constexpr uint64_t kEpollTagWake       = 1ULL;
constexpr uint64_t kEpollTagTimer      = 2ULL;
constexpr uint64_t kEpollTagPidBit     = 1ULL << 32;

struct MirageMountAttr {
    uint64_t attr_set    = 0;
    uint64_t attr_clr    = 0;
    uint64_t propagation = 0;
    uint64_t userns_fd   = 0;
};

inline int sys_fsopen(const char *fsname, unsigned int flags) noexcept {
    return static_cast<int>(syscall(__NR_fsopen, fsname, flags));
}

inline int sys_fsconfig(int fsfd, unsigned int cmd, const char *key, const void *value, int aux) noexcept {
    return static_cast<int>(syscall(__NR_fsconfig, fsfd, cmd, key, value, aux));
}

inline int sys_fsmount(int fsfd, unsigned int flags, unsigned int attr_flags) noexcept {
    return static_cast<int>(syscall(__NR_fsmount, fsfd, flags, attr_flags));
}

inline int sys_open_tree(int dfd, const char *pathname, unsigned int flags) noexcept {
    return static_cast<int>(syscall(__NR_open_tree, dfd, pathname, flags));
}

inline int sys_move_mount(
    int from_dfd,
    const char *from_path,
    int to_dfd,
    const char *to_path,
    unsigned int flags) noexcept {
    return static_cast<int>(syscall(__NR_move_mount, from_dfd, from_path, to_dfd, to_path, flags));
}

inline int sys_mount_setattr(
    int dfd,
    const char *path,
    unsigned int flags,
    MirageMountAttr *attr,
    size_t size) noexcept {
    return static_cast<int>(syscall(__NR_mount_setattr, dfd, path, flags, attr, size));
}

inline int sys_pidfd_open(pid_t pid, unsigned int flags) noexcept {
    return static_cast<int>(syscall(__NR_pidfd_open, pid, flags));
}

inline bool is_pid_dead(pid_t pid) noexcept {
    return pid <= 1 || (kill(pid, 0) != 0 && errno == ESRCH);
}

inline void close_live_items(std::vector<LiveVfsItem> &items) noexcept {
    for (auto &it : items) {
        if (it.fd >= 0) {
            close(it.fd);
            it.fd = -1;
        }
    }
    items.clear();
}

// 防符号链接劫持与非 root 预占目录：创建或校验目录为 root 所有的真实目录
bool ensure_root_owned_dir(const char *path, mode_t mode) noexcept {
    if (!path || path[0] != '/') return false;
    if (mkdir(path, mode) != 0 && errno != EEXIST) {
        return false;
    }
    struct stat st{};
    if (lstat(path, &st) != 0) return false;
    if (!S_ISDIR(st.st_mode) || st.st_uid != 0) {
        errno = EPERM;
        return false;
    }
    chmod(path, mode);
    return true;
}

void read_host_meminfo_extras_raw(
    uint64_t *out_buffers_kb,
    uint64_t *out_swap_cached_kb,
    uint64_t *out_swap_total_kb,
    uint64_t *out_swap_free_kb) noexcept {
    *out_buffers_kb     = 0;
    *out_swap_cached_kb = 0;
    *out_swap_total_kb  = 0;
    *out_swap_free_kb   = 0;

    int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;

    char buf[4096];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = '\0';

    const char *p = buf;
    while (*p) {
        const char *eol = std::strchr(p, '\n');
        size_t len = eol ? static_cast<size_t>(eol - p) : std::strlen(p);

        auto parse_if = [&](const char *prefix, size_t plen, uint64_t *dst) {
            if (len > plen && std::memcmp(p, prefix, plen) == 0) {
                const char *q = p + plen;
                while (q < p + len && (*q == ' ' || *q == '\t')) ++q;
                *dst = static_cast<uint64_t>(std::strtoull(q, nullptr, 10));
            }
        };

        parse_if("Buffers:", 8, out_buffers_kb);
        parse_if("SwapCached:", 11, out_swap_cached_kb);
        parse_if("SwapTotal:", 10, out_swap_total_kb);
        parse_if("SwapFree:", 9, out_swap_free_kb);

        if (!eol) break;
        p = eol + 1;
    }
}

void cleanup_tier3_dir_safe(const std::string &dir_path) {
    if (dir_path.empty()) return;
    remove_dir_recursive_shallow(dir_path, 0);
    rmdir(TIER3_STAGE_ROOT);
}

bool mount_anon_tmpfs_onto_anchor(
    const char *anchor,
    bool force_ctx,
    uint8_t *out_fail_stage,
    int32_t *out_errno) noexcept {
    int fsfd = sys_fsopen("tmpfs", kFsopenCloexec);
    if (fsfd < 0) {
        if (out_fail_stage) *out_fail_stage = 3;
        if (out_errno) *out_errno = errno;
        return false;
    }

    bool cfg_ok =
        (sys_fsconfig(fsfd, kFsconfigSetString, "size", "16M", 0) == 0) &&
        (sys_fsconfig(fsfd, kFsconfigSetString, "mode", "0755", 0) == 0);
    if (cfg_ok && force_ctx) {
        cfg_ok = (sys_fsconfig(fsfd, kFsconfigSetString, "context", "u:object_r:system_file:s0", 0) == 0);
    }
    if (!cfg_ok || sys_fsconfig(fsfd, kFsconfigCmdCreate, nullptr, nullptr, 0) != 0) {
        if (out_fail_stage) *out_fail_stage = 3;
        if (out_errno) *out_errno = errno;
        close(fsfd);
        return false;
    }

    int mfd = sys_fsmount(fsfd, kFsmountCloexec, kMountAttrNosuid | kMountAttrNodev);
    int saved_err = errno;
    close(fsfd);
    if (mfd < 0) {
        if (out_fail_stage) *out_fail_stage = 4;
        if (out_errno) *out_errno = saved_err;
        return false;
    }

    int rc = sys_move_mount(mfd, "", AT_FDCWD, anchor, kMoveMountFEmptyPath);
    saved_err = errno;
    close(mfd);
    if (rc != 0) {
        if (out_fail_stage) *out_fail_stage = 4;
        if (out_errno) *out_errno = saved_err;
        return false;
    }

    mount(nullptr, anchor, nullptr, MS_PRIVATE, nullptr);
    return true;
}

// ============================================================================
// Companion 单线程生命周期事件环（epoll + pidfd_open + timerfd）
// ============================================================================
class CompanionLifecycleHub {
public:
    static CompanionLifecycleHub &instance() {
        static CompanionLifecycleHub s_hub;
        return s_hub;
    }

    uint32_t register_session(
        pid_t app_pid,
        std::vector<LiveVfsItem> items,
        const std::string &cleanup_dir) {
        if (app_pid <= 1 || (items.empty() && cleanup_dir.empty())) {
            close_live_items(items);
            return 0;
        }
        if (is_pid_dead(app_pid)) {
            close_live_items(items);
            cleanup_tier3_dir_safe(cleanup_dir);
            return 0;
        }

        const uint32_t live_cnt = static_cast<uint32_t>(items.size());
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (!ensure_started_locked()) {
                close_live_items(items);
                return 0;
            }
            PendingSession ps{};
            ps.pid = app_pid;
            ps.items = std::move(items);
            ps.cleanup_dir = cleanup_dir;
            pending_.push_back(std::move(ps));
        }

        uint64_t one = 1;
        ssize_t wr = write(wake_fd_, &one, sizeof(one));
        (void)wr;
        return live_cnt;
    }

private:
    struct PendingSession {
        pid_t pid = 0;
        std::vector<LiveVfsItem> items;
        std::string cleanup_dir;
    };

    struct TrackedSession {
        pid_t pid = 0;
        int pidfd = -1;
        uint64_t seq = 0;
        std::vector<LiveVfsItem> items;
        std::string cleanup_dir;
    };

    CompanionLifecycleHub() = default;

    bool ensure_started_locked() {
        if (started_) return true;

        int ep = epoll_create1(EPOLL_CLOEXEC);
        int wf = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        int tf = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (ep < 0 || wf < 0 || tf < 0) {
            if (ep >= 0) close(ep);
            if (wf >= 0) close(wf);
            if (tf >= 0) close(tf);
            return false;
        }

        struct epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.u64 = kEpollTagWake;
        if (epoll_ctl(ep, EPOLL_CTL_ADD, wf, &ev) != 0) {
            close(ep);
            close(wf);
            close(tf);
            return false;
        }

        ev.events = EPOLLIN;
        ev.data.u64 = kEpollTagTimer;
        if (epoll_ctl(ep, EPOLL_CTL_ADD, tf, &ev) != 0) {
            close(ep);
            close(wf);
            close(tf);
            return false;
        }

        epoll_fd_ = ep;
        wake_fd_  = wf;
        timer_fd_ = tf;

        pthread_t tid;
        if (pthread_create(&tid, nullptr, &CompanionLifecycleHub::thread_entry, this) != 0) {
            close(epoll_fd_);
            close(wake_fd_);
            close(timer_fd_);
            epoll_fd_ = wake_fd_ = timer_fd_ = -1;
            return false;
        }
        pthread_detach(tid);
        started_ = true;
        return true;
    }

    static void *thread_entry(void *arg) {
        static_cast<CompanionLifecycleHub *>(arg)->event_loop();
        return nullptr;
    }

    static uint64_t make_pid_tag(pid_t pid) noexcept {
        return kEpollTagPidBit | static_cast<uint64_t>(static_cast<uint32_t>(pid));
    }

    static pid_t extract_pid_from_tag(uint64_t tag) noexcept {
        return static_cast<pid_t>(static_cast<uint32_t>(tag & 0xFFFFFFFFULL));
    }

    void close_session_resources(TrackedSession &s, bool allow_dir_cleanup) {
        if (s.pidfd >= 0) {
            epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, s.pidfd, nullptr);
            close(s.pidfd);
            s.pidfd = -1;
        }
        close_live_items(s.items);
        if (allow_dir_cleanup && !s.cleanup_dir.empty()) {
            cleanup_tier3_dir_safe(s.cleanup_dir);
            s.cleanup_dir.clear();
        }
    }

    void reap_session(pid_t pid) {
        auto it = sessions_.find(pid);
        if (it == sessions_.end()) return;
        close_session_resources(it->second, /*allow_dir_cleanup=*/true);
        sessions_.erase(it);
    }

    void sweep_dead_sessions() {
        std::vector<pid_t> dead;
        for (const auto &kv : sessions_) {
            if (is_pid_dead(kv.first)) {
                dead.push_back(kv.first);
            }
        }
        for (pid_t p : dead) {
            reap_session(p);
        }
    }

    void evict_oldest_if_full() {
        if (sessions_.size() < kMaxTrackedSessions) return;
        sweep_dead_sessions();
        if (sessions_.size() < kMaxTrackedSessions) return;

        auto oldest = sessions_.end();
        for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
            if (oldest == sessions_.end() || it->second.seq < oldest->second.seq) {
                oldest = it;
            }
        }
        if (oldest != sessions_.end()) {
            bool dead = is_pid_dead(oldest->first);
            close_session_resources(oldest->second, dead);
            sessions_.erase(oldest);
        }
    }

    void sync_timer_arming() noexcept {
        bool need_timer = false;
        for (const auto &kv : sessions_) {
            if (!kv.second.items.empty() || kv.second.pidfd < 0) {
                need_timer = true;
                break;
            }
        }

        if (need_timer && !timer_armed_) {
            struct itimerspec its{};
            its.it_interval.tv_sec  = 2;
            its.it_interval.tv_nsec = 500000000L;
            its.it_value            = its.it_interval;
            if (timerfd_settime(timer_fd_, 0, &its, nullptr) == 0) {
                timer_armed_ = true;
            }
        } else if (!need_timer && timer_armed_) {
            struct itimerspec its{};
            if (timerfd_settime(timer_fd_, 0, &its, nullptr) == 0) {
                timer_armed_ = false;
            }
        }
    }

    void drain_pending() {
        std::vector<PendingSession> batch;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            batch.swap(pending_);
        }

        for (auto &ps : batch) {
            auto prev = sessions_.find(ps.pid);
            if (prev != sessions_.end()) {
                std::string keep_dir = ps.cleanup_dir.empty() ? prev->second.cleanup_dir : ps.cleanup_dir;
                close_session_resources(prev->second, /*allow_dir_cleanup=*/false);
                sessions_.erase(prev);
                ps.cleanup_dir = std::move(keep_dir);
            }

            evict_oldest_if_full();

            int pfd = sys_pidfd_open(ps.pid, 0);
            if (pfd < 0 && errno == ESRCH) {
                close_live_items(ps.items);
                cleanup_tier3_dir_safe(ps.cleanup_dir);
                continue;
            }

            if (pfd >= 0) {
                struct epoll_event ev{};
                ev.events = EPOLLIN;
                ev.data.u64 = make_pid_tag(ps.pid);
                if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, pfd, &ev) != 0) {
                    close(pfd);
                    pfd = -1;
                }
            }

            TrackedSession ts{};
            ts.pid = ps.pid;
            ts.pidfd = pfd;
            ts.seq = ++seq_gen_;
            ts.items = std::move(ps.items);
            ts.cleanup_dir = std::move(ps.cleanup_dir);
            sessions_[ts.pid] = std::move(ts);
        }

        sync_timer_arming();
    }

    void handle_timer_tick() {
        uint64_t expirations = 0;
        while (read(timer_fd_, &expirations, sizeof(expirations)) > 0) {}

        ++tick_;
        std::vector<pid_t> dead;
        for (const auto &kv : sessions_) {
            if (is_pid_dead(kv.first)) {
                dead.push_back(kv.first);
                continue;
            }
            const auto &items = kv.second.items;
            for (size_t i = 0; i < items.size(); ++i) {
                const auto &it = items[i];
                if (it.fd < 0) continue;

                if (it.kind == LIVE_NODE_MEMINFO && it.param_a > 0) {
                    int jitter = static_cast<int>(
                        ((tick_ * 7u + static_cast<uint32_t>(i) * 5u +
                          static_cast<uint32_t>(kv.first) * 3u) % 37u)) - 18;
                    std::string next = format_meminfo_fixed_width(it.param_a, jitter);
                    if (!next.empty()) {
                        ssize_t r = pwrite(it.fd, next.data(), next.size(), 0);
                        (void)r;
                    }
                } else if (it.kind == LIVE_NODE_CPUFREQ && it.param_b > it.param_a && it.param_a > 0) {
                    uint32_t step = (tick_ * 3u + static_cast<uint32_t>(i) * 2u) % 7u;
                    long freq = static_cast<long>(it.param_a) +
                                (static_cast<long>(it.param_b - it.param_a) * static_cast<long>(step)) / 6L;
                    freq = (freq / 19200L) * 19200L;
                    if (freq < it.param_a) freq = it.param_a;
                    if (freq > it.param_b) freq = it.param_b;

                    char fbuf[32];
                    int fn = std::snprintf(fbuf, sizeof(fbuf), "%ld\n", freq);
                    if (fn > 0) {
                        ssize_t r = pwrite(it.fd, fbuf, static_cast<size_t>(fn), 0);
                        (void)r;
                        int tr = ftruncate(it.fd, static_cast<off_t>(fn));
                        (void)tr;
                    }
                }
            }
        }

        for (pid_t p : dead) {
            reap_session(p);
        }
        sync_timer_arming();
    }

    void event_loop() {
        struct epoll_event events[16];
        while (true) {
            int n = epoll_wait(epoll_fd_, events, 16, -1);
            if (n < 0) {
                if (errno == EINTR) continue;
                usleep(50000);
                continue;
            }

            bool need_drain = false;
            bool need_tick  = false;
            for (int i = 0; i < n; ++i) {
                uint64_t tag = events[i].data.u64;
                if (tag == kEpollTagWake) {
                    uint64_t val = 0;
                    while (read(wake_fd_, &val, sizeof(val)) > 0) {}
                    need_drain = true;
                } else if (tag == kEpollTagTimer) {
                    need_tick = true;
                } else if ((tag & kEpollTagPidBit) != 0) {
                    reap_session(extract_pid_from_tag(tag));
                }
            }

            if (need_drain) drain_pending();
            if (need_tick)  handle_timer_tick();
            sync_timer_arming();
        }
    }

    std::mutex mtx_;
    bool started_ = false;
    std::vector<PendingSession> pending_;

    int epoll_fd_ = -1;
    int wake_fd_  = -1;
    int timer_fd_ = -1;
    bool timer_armed_ = false;
    uint32_t tick_ = 1;
    uint64_t seq_gen_ = 0;
    std::unordered_map<pid_t, TrackedSession> sessions_;
};

void sweep_stage_root(const char *root_dir, bool remove_root_if_empty) {
    DIR *dir = opendir(root_dir);
    if (!dir) return;

    size_t remaining = 0;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
            ++remaining;
            continue;
        }
        pid_t old_pid = static_cast<pid_t>(std::atoi(ent->d_name));
        if (old_pid <= 0 || !is_pid_dead(old_pid)) {
            ++remaining;
            continue;
        }

        std::string sub = std::string(root_dir) + "/" + ent->d_name;
        remove_dir_recursive_shallow(sub, 0);
    }
    closedir(dir);

    if (remove_root_if_empty && remaining == 0) {
        rmdir(root_dir);
    }
}

} // namespace

bool is_safe_prop_mount_target(const char *path) noexcept {
    if (!path) return false;
    size_t len = std::strlen(path);
    if (len == 0 || len >= 256) return false;

    const char *rest = nullptr;
    if (std::strncmp(path, "/dev/__properties__/", 20) == 0) {
        rest = path + 20;
    } else if (std::strncmp(path, "/__properties__/", 16) == 0) {
        rest = path + 16;
    } else {
        return false;
    }
    if (rest[0] == '\0') return false;
    for (const char *p = rest; *p != '\0'; ++p) {
        if (*p == '/' || (*p == '.' && p[1] == '.')) return false;
        if (static_cast<unsigned char>(*p) <= 0x20) return false;
    }
    return true;
}

bool is_safe_vfs_mount_target(const char *path) noexcept {
    if (!path || path[0] != '/') return false;
    if (std::strstr(path, "..") != nullptr || std::strstr(path, "//") != nullptr) {
        return false;
    }
    static const char *const kAllowedVfsTargets[] = {
        "/proc/cpuinfo",
        "/proc/meminfo",
        "/proc/ddr_info",
        "/proc/version",
        "/proc/sys/kernel/osrelease",
        "/sys/devices/soc0/soc_id",
        "/sys/devices/soc0/family",
        "/sys/devices/soc0/machine",
        "/sys/devices/system/chip-info/ddr_info",
        "/sys/devices/system/chip-info/ddr_type",
        "/sys/devices/system/chip-info/ddr_size",
        "/sys/firmware/devicetree/base/memory/ddr_device_type",
    };
    for (const char *allowed : kAllowedVfsTargets) {
        if (std::strcmp(path, allowed) == 0) return true;
    }
    return false;
}

void remove_dir_recursive_shallow(const std::string &path, int depth) {
    if (depth > 4) return;
    DIR *dir = opendir(path.c_str());
    if (!dir) {
        rmdir(path.c_str());
        return;
    }
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        std::string child = path + "/" + ent->d_name;
        struct stat st{};
        if (lstat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            remove_dir_recursive_shallow(child, depth + 1);
        } else {
            unlink(child.c_str());
        }
    }
    closedir(dir);
    rmdir(path.c_str());
}

bool send_fds_over_unix(int sock, uint8_t tag, const int *fds, int fd_count) noexcept {
    if (sock < 0 || fd_count < 0 || fd_count > kMaxUnixCmsgFds) return false;
    if (fd_count > 0 && !fds) return false;

    struct msghdr msg{};
    struct iovec iov{};
    iov.iov_base = &tag;
    iov.iov_len  = sizeof(tag);
    msg.msg_iov    = &iov;
    msg.msg_iovlen = 1;

    union {
        char buf[CMSG_SPACE(sizeof(int) * kMaxUnixCmsgFds)];
        struct cmsghdr align;
    } cmsg_u{};

    if (fd_count > 0) {
        msg.msg_control = cmsg_u.buf;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * static_cast<size_t>(fd_count));
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type  = SCM_RIGHTS;
        cmsg->cmsg_len   = CMSG_LEN(sizeof(int) * static_cast<size_t>(fd_count));
        std::memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * static_cast<size_t>(fd_count));
    }

    ssize_t n;
    do {
        n = sendmsg(sock, &msg, MSG_NOSIGNAL);
    } while (n == -1 && errno == EINTR);
    return n == static_cast<ssize_t>(sizeof(tag));
}

int recv_fds_over_unix(int sock, uint8_t *out_tag, int *out_fds, int max_fds) noexcept {
    if (sock < 0 || !out_tag || max_fds < 0 || (max_fds > 0 && !out_fds)) return -1;
    for (int i = 0; i < max_fds; ++i) out_fds[i] = -1;

    uint8_t tag = 0;
    struct msghdr msg{};
    struct iovec iov{};
    iov.iov_base = &tag;
    iov.iov_len  = sizeof(tag);
    msg.msg_iov    = &iov;
    msg.msg_iovlen = 1;

    union {
        char buf[CMSG_SPACE(sizeof(int) * kMaxUnixCmsgFds)];
        struct cmsghdr align;
    } cmsg_u{};
    msg.msg_control = cmsg_u.buf;
    msg.msg_controllen = sizeof(cmsg_u.buf);

    ssize_t n;
    do {
        n = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
    } while (n == -1 && errno == EINTR);
    if (n != static_cast<ssize_t>(sizeof(tag))) return -1;

    *out_tag = tag;
    int got = 0;
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            if (cmsg->cmsg_len < CMSG_LEN(0)) continue;
            size_t data_len = static_cast<size_t>(cmsg->cmsg_len) - CMSG_LEN(0);
            int total = static_cast<int>(data_len / sizeof(int));
            if (total > kMaxUnixCmsgFds) total = kMaxUnixCmsgFds;
            int tmp[kMaxUnixCmsgFds];
            std::memcpy(tmp, CMSG_DATA(cmsg), static_cast<size_t>(total) * sizeof(int));
            for (int i = 0; i < total; ++i) {
                if (got < max_fds) {
                    out_fds[got++] = tmp[i];
                } else if (tmp[i] >= 0) {
                    close(tmp[i]);
                }
            }
        }
    }
    return got;
}

std::string format_meminfo_fixed_width(int ram_gb, int jitter_permille) {
    uint64_t total_kb = calc_realistic_memtotal_kb(ram_gb);
    int64_t delta_avail = (static_cast<int64_t>(total_kb) * jitter_permille) / 1000LL;
    uint64_t avail_kb   = static_cast<uint64_t>(static_cast<int64_t>((total_kb * 57ULL) / 100ULL) + delta_avail);
    uint64_t free_kb    = static_cast<uint64_t>(static_cast<int64_t>((total_kb * 23ULL) / 100ULL) + (delta_avail / 2));
    uint64_t cached_kb  = (total_kb * 28ULL) / 100ULL;
    uint64_t active_kb  = static_cast<uint64_t>(static_cast<int64_t>((total_kb * 36ULL) / 100ULL) - (delta_avail / 2));
    uint64_t inactive_kb = (total_kb * 22ULL) / 100ULL;
    uint64_t sreclaim_kb = (total_kb * 4ULL) / 100ULL;
    uint64_t sunreclaim_kb = (total_kb * 3ULL) / 100ULL;
    uint64_t mapped_kb  = (total_kb * 8ULL) / 100ULL;
    uint64_t shmem_kb   = (total_kb * 2ULL) / 100ULL;

    uint64_t buffers_kb = 0, swap_cached_kb = 0, swap_total_kb = 0, swap_free_kb = 0;
    read_host_meminfo_extras_raw(&buffers_kb, &swap_cached_kb, &swap_total_kb, &swap_free_kb);

    char buf[1024];
    int n = std::snprintf(
        buf, sizeof(buf),
        "MemTotal:     %10llu kB\n"
        "MemFree:      %10llu kB\n"
        "MemAvailable: %10llu kB\n"
        "Buffers:      %10llu kB\n"
        "Cached:       %10llu kB\n"
        "SwapCached:   %10llu kB\n"
        "Active:       %10llu kB\n"
        "Inactive:     %10llu kB\n"
        "Shmem:        %10llu kB\n"
        "KReclaimable: %10llu kB\n"
        "Slab:         %10llu kB\n"
        "SReclaimable: %10llu kB\n"
        "SUnreclaim:   %10llu kB\n"
        "Mapped:       %10llu kB\n"
        "SwapTotal:    %10llu kB\n"
        "SwapFree:     %10llu kB\n",
        static_cast<unsigned long long>(total_kb),
        static_cast<unsigned long long>(free_kb),
        static_cast<unsigned long long>(avail_kb),
        static_cast<unsigned long long>(buffers_kb),
        static_cast<unsigned long long>(cached_kb),
        static_cast<unsigned long long>(swap_cached_kb),
        static_cast<unsigned long long>(active_kb),
        static_cast<unsigned long long>(inactive_kb),
        static_cast<unsigned long long>(shmem_kb),
        static_cast<unsigned long long>(sreclaim_kb),
        static_cast<unsigned long long>(sreclaim_kb + sunreclaim_kb),
        static_cast<unsigned long long>(sreclaim_kb),
        static_cast<unsigned long long>(sunreclaim_kb),
        static_cast<unsigned long long>(mapped_kb),
        static_cast<unsigned long long>(swap_total_kb),
        static_cast<unsigned long long>(swap_free_kb)
    );
    return (n > 0) ? std::string(buf, static_cast<size_t>(n)) : "";
}

const char *stage_mode_to_str(uint8_t mode) noexcept {
    switch (mode) {
        case STAGE_MODE_ANON_XATTR:  return "t1-anon-xattr";
        case STAGE_MODE_ANON_CTX:    return "t1-anon-ctx";
        case STAGE_MODE_TMPFS_XATTR: return "t2-tmpfs-xattr";
        case STAGE_MODE_TMPFS_CTX:   return "t2-tmpfs-ctx";
        case STAGE_MODE_DATA_XATTR:  return "t3-data-xattr";
        default:                     return "none";
    }
}

void cleanup_stale_stage_dirs_throttled() {
    static std::atomic<int64_t> s_last_clean_sec{0};
    int64_t now = static_cast<int64_t>(std::time(nullptr));
    int64_t prev = s_last_clean_sec.load(std::memory_order_relaxed);
    if (now - prev < 60 || !s_last_clean_sec.compare_exchange_strong(prev, now, std::memory_order_acq_rel)) {
        return;
    }

    sweep_stage_root(PRIVATE_STAGE_ROOT, /*remove_root_if_empty=*/false);
    sweep_stage_root(TIER3_STAGE_ROOT, /*remove_root_if_empty=*/true);
    sweep_stage_root(LEGACY_STAGE_ROOT, /*remove_root_if_empty=*/true);
}

bool apply_cloned_selinux_label(const char *src_path, const char *tgt_path, bool force_ctx_mounted) noexcept {
    if (force_ctx_mounted) return true;
    static constexpr const char *kFallbackCtx = "u:object_r:system_file:s0";
    char orig_ctx[192] = {0};
    ssize_t xlen = lgetxattr(tgt_path, "security.selinux", orig_ctx, sizeof(orig_ctx) - 1);
    if (xlen > 0) {
        orig_ctx[xlen] = '\0';
        size_t len_with_nul = std::strlen(orig_ctx) + 1;
        if (lsetxattr(src_path, "security.selinux", orig_ctx, len_with_nul, 0) == 0) {
            return true;
        }
    }
    return lsetxattr(src_path, "security.selinux", kFallbackCtx, std::strlen(kFallbackCtx) + 1, 0) == 0;
}

bool apply_vfs_readable_selinux_label(const char *src_path, bool force_ctx_mounted) noexcept {
    if (force_ctx_mounted) return true;
    static constexpr const char *kSysFileCtx = "u:object_r:system_file:s0";
    return lsetxattr(src_path, "security.selinux", kSysFileCtx, std::strlen(kSysFileCtx) + 1, 0) == 0;
}

bool mkdir_vfs_labeled(const char *path, bool force_ctx_mounted) noexcept {
    if (mkdir(path, 0755) != 0 && errno != EEXIST) return false;
    chmod(path, 0755);
    return apply_vfs_readable_selinux_label(path, force_ctx_mounted);
}

bool write_vfs_small_file(const char *path, const char *data, size_t len, bool force_ctx_mounted) noexcept {
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0444);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
    }
    close(fd);
    if (off != len) return false;
    chmod(path, 0444);
    return apply_vfs_readable_selinux_label(path, force_ctx_mounted);
}

bool read_sysfs_small_file(const char *path, char *out_buf, size_t out_cap, size_t *out_len) noexcept {
    if (out_len) *out_len = 0;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, out_buf, out_cap - 1);
    close(fd);
    if (n <= 0) return false;
    out_buf[n] = '\0';
    if (out_len) *out_len = static_cast<size_t>(n);
    return true;
}

void snapshot_sysfs_subdir_shallow(
    const char *src_dir,
    const char *dst_dir,
    bool force_ctx_mounted,
    int depth) noexcept {
    if (depth > 2) return;
    DIR *dir = opendir(src_dir);
    if (!dir) return;
    if (!mkdir_vfs_labeled(dst_dir, force_ctx_mounted)) {
        closedir(dir);
        return;
    }

    char src_child[256];
    char dst_child[256];
    char fbuf[4096];

    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        std::snprintf(src_child, sizeof(src_child), "%s/%s", src_dir, ent->d_name);
        std::snprintf(dst_child, sizeof(dst_child), "%s/%s", dst_dir, ent->d_name);

        struct stat st{};
        if (lstat(src_child, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            snapshot_sysfs_subdir_shallow(src_child, dst_child, force_ctx_mounted, depth + 1);
        } else if (S_ISREG(st.st_mode) && (st.st_mode & S_IRUSR)) {
            size_t flen = 0;
            if (read_sysfs_small_file(src_child, fbuf, sizeof(fbuf), &flen) && flen > 0) {
                write_vfs_small_file(dst_child, fbuf, flen, force_ctx_mounted);
            }
        }
    }
    closedir(dir);
}

uint8_t try_prepare_tier1_anon_stage(
    char *out_anchor_buf,
    size_t anchor_cap,
    uint8_t *out_fail_stage,
    int32_t *out_errno) noexcept {
    if (!out_anchor_buf || anchor_cap < 16) return STAGE_MODE_NONE;
    out_anchor_buf[0] = '\0';

    if (unshare(CLONE_NEWNS) != 0) {
        if (out_fail_stage) *out_fail_stage = 1;
        if (out_errno) *out_errno = errno;
        return STAGE_MODE_NONE;
    }
    if (mount(nullptr, "/", nullptr, MS_REC | MS_SLAVE, nullptr) != 0) {
        if (out_fail_stage) *out_fail_stage = 1;
        if (out_errno) *out_errno = errno;
        return STAGE_MODE_NONE;
    }

    static const char *const kAnchors[] = {
        "/mnt",
        "/storage",
        "/acct",
        "/oem",
    };
    const char *anchor = nullptr;
    for (const char *cand : kAnchors) {
        struct stat st{};
        if (stat(cand, &st) == 0 && S_ISDIR(st.st_mode)) {
            anchor = cand;
            break;
        }
    }
    if (!anchor) {
        if (out_fail_stage) *out_fail_stage = 2;
        if (out_errno) *out_errno = ENOENT;
        return STAGE_MODE_NONE;
    }

    mount(nullptr, anchor, nullptr, MS_PRIVATE, nullptr);

    if (mount_anon_tmpfs_onto_anchor(anchor, /*force_ctx=*/false, out_fail_stage, out_errno)) {
        char probe_f[64];
        std::snprintf(probe_f, sizeof(probe_f), "%s/.p", anchor);
        int pfd = open(probe_f, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0444);
        if (pfd >= 0) {
            close(pfd);
            int probe_tfd = -1;
            bool ro_ok = false;
            int32_t ot_err = 0;
            bool ot_ok = open_tree_clone_ro(probe_f, &probe_tfd, &ro_ok, &ot_err);
            if (probe_tfd >= 0) close(probe_tfd);

            if (!ot_ok) {
                unlink(probe_f);
                umount2(anchor, MNT_DETACH);
                if (out_fail_stage) *out_fail_stage = 5;
                if (out_errno) *out_errno = ot_err;
                return STAGE_MODE_NONE;
            }

            static constexpr const char *kSysFileCtx = "u:object_r:system_file:s0";
            bool xattr_ok = (lsetxattr(probe_f, "security.selinux", kSysFileCtx,
                                       std::strlen(kSysFileCtx) + 1, 0) == 0);
            unlink(probe_f);

            if (xattr_ok) {
                std::snprintf(out_anchor_buf, anchor_cap, "%s", anchor);
                return STAGE_MODE_ANON_XATTR;
            }
        }
        umount2(anchor, MNT_DETACH);
    } else {
        return STAGE_MODE_NONE;
    }

    if (mount_anon_tmpfs_onto_anchor(anchor, /*force_ctx=*/true, out_fail_stage, out_errno)) {
        std::snprintf(out_anchor_buf, anchor_cap, "%s", anchor);
        return STAGE_MODE_ANON_CTX;
    }

    return STAGE_MODE_NONE;
}

bool open_tree_clone_ro(
    const char *src_path,
    int *out_tree_fd,
    bool *out_ro_preapplied,
    int32_t *out_errno) noexcept {
    if (!src_path || !out_tree_fd) return false;
    *out_tree_fd = -1;
    if (out_ro_preapplied) *out_ro_preapplied = false;

    int tfd = sys_open_tree(AT_FDCWD, src_path, kOpenTreeClone | kOpenTreeCloexec);
    if (tfd < 0) {
        if (out_errno) *out_errno = errno;
        return false;
    }

    MirageMountAttr attr{};
    attr.attr_set = kMountAttrRdonly;
    bool ro_ok = (sys_mount_setattr(tfd, "", AT_EMPTY_PATH, &attr, sizeof(attr)) == 0);

    *out_tree_fd = tfd;
    if (out_ro_preapplied) *out_ro_preapplied = ro_ok;
    return true;
}

bool attach_detached_mount_ro(
    int tree_fd,
    const char *tgt_path,
    bool ro_preapplied,
    int32_t *out_errno) noexcept {
    if (tree_fd < 0 || !tgt_path || tgt_path[0] != '/') return false;
    if (sys_move_mount(tree_fd, "", AT_FDCWD, tgt_path, kMoveMountFEmptyPath) != 0) {
        if (out_errno) *out_errno = errno;
        return false;
    }
    if (!ro_preapplied) {
        mount(nullptr, tgt_path, nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
    }
    return true;
}

uint8_t prepare_fallback_stage_dir_in_worker(
    int32_t app_pid,
    bool root_slave,
    char *out_stage_dir,
    size_t out_cap,
    bool *out_need_umount,
    uint8_t *out_fail_stage,
    int32_t *out_errno) noexcept {
    static constexpr const char *kSysFileCtx = "u:object_r:system_file:s0";
    const size_t kCtxLen = std::strlen(kSysFileCtx) + 1;

    *out_need_umount = false;
    if (!out_stage_dir || out_cap < 64) return STAGE_MODE_NONE;
    out_stage_dir[0] = '\0';

    if (root_slave && ensure_root_owned_dir(PRIVATE_STAGE_ROOT, 0700)) {
        char t2_dir[160];
        std::snprintf(t2_dir, sizeof(t2_dir), "%s/%d_u", PRIVATE_STAGE_ROOT, app_pid);
        if (ensure_root_owned_dir(t2_dir, 0755)) {
            if (mount("tmpfs", t2_dir, "tmpfs", MS_NOSUID | MS_NODEV, "size=16M,mode=0755") == 0) {
                mount(nullptr, t2_dir, nullptr, MS_PRIVATE, nullptr);
                char probe_f[192];
                std::snprintf(probe_f, sizeof(probe_f), "%s/.p", t2_dir);
                int pfd = open(probe_f, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0444);
                if (pfd >= 0) {
                    close(pfd);
                    if (lsetxattr(probe_f, "security.selinux", kSysFileCtx, kCtxLen, 0) == 0) {
                        unlink(probe_f);
                        std::snprintf(out_stage_dir, out_cap, "%s", t2_dir);
                        *out_need_umount = true;
                        return STAGE_MODE_TMPFS_XATTR;
                    }
                    unlink(probe_f);
                }
                umount2(t2_dir, MNT_DETACH);
            }

            if (mount("tmpfs", t2_dir, "tmpfs", MS_NOSUID | MS_NODEV,
                      "size=16M,mode=0755,context=u:object_r:system_file:s0") == 0) {
                mount(nullptr, t2_dir, nullptr, MS_PRIVATE, nullptr);
                std::snprintf(out_stage_dir, out_cap, "%s", t2_dir);
                *out_need_umount = true;
                return STAGE_MODE_TMPFS_CTX;
            }
            rmdir(t2_dir);
        }
    }

    if (ensure_root_owned_dir(TIER3_STAGE_ROOT, 0755)) {
        char t3_dir[160];
        std::snprintf(t3_dir, sizeof(t3_dir), "%s/%d_u", TIER3_STAGE_ROOT, app_pid);
        if (ensure_root_owned_dir(t3_dir, 0755)) {
            char probe_f[192];
            std::snprintf(probe_f, sizeof(probe_f), "%s/.p", t3_dir);
            int pfd = open(probe_f, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0444);
            if (pfd >= 0) {
                close(pfd);
                if (lsetxattr(probe_f, "security.selinux", kSysFileCtx, kCtxLen, 0) == 0) {
                    unlink(probe_f);
                    std::snprintf(out_stage_dir, out_cap, "%s", t3_dir);
                    return STAGE_MODE_DATA_XATTR;
                }
                *out_fail_stage = 4;
                *out_errno = errno;
                unlink(probe_f);
            } else {
                *out_fail_stage = 4;
                *out_errno = errno;
            }
            rmdir(t3_dir);
        } else {
            *out_fail_stage = 4;
            *out_errno = errno;
        }
    } else {
        *out_fail_stage = 4;
        *out_errno = errno;
    }
    return STAGE_MODE_NONE;
}

int open_target_mnt_ns_handle(
    int32_t app_pid,
    bool *out_is_pidfd,
    int32_t *out_errno) noexcept {
    if (out_is_pidfd) *out_is_pidfd = false;
    if (app_pid <= 1) {
        if (out_errno) *out_errno = EINVAL;
        return -1;
    }

    // 优先用 pidfd_open 锁定目标进程，全程不触碰 /proc/<app_pid>/ns/mnt 避免提前实例化 procfs inode
    int pfd = sys_pidfd_open(static_cast<pid_t>(app_pid), 0);
    if (pfd >= 0) {
        if (out_is_pidfd) *out_is_pidfd = true;
        return pfd;
    }

    char app_ns_path[64];
    std::snprintf(app_ns_path, sizeof(app_ns_path), "/proc/%d/ns/mnt", app_pid);
    int nfd = open(app_ns_path, O_RDONLY | O_CLOEXEC);
    if (nfd < 0 && out_errno) {
        *out_errno = errno;
    }
    return nfd;
}

bool enter_and_verify_target_mnt_ns(
    int32_t app_pid,
    int32_t ppid,
    int ns_handle,
    bool is_pidfd,
    uint8_t *out_fail_stage,
    int32_t *out_errno) noexcept {
    if (ns_handle < 0) {
        if (out_fail_stage) *out_fail_stage = 1;
        if (out_errno) *out_errno = EBADF;
        return false;
    }

    int rc = static_cast<int>(syscall(__NR_setns, ns_handle, CLONE_NEWNS));
    if (rc != 0 && is_pidfd && (errno == EINVAL || errno == ENOSYS || errno == EBADF)) {
        // 低于 Linux 5.8 的旧内核不支持 setns(pidfd, CLONE_NEWNS)，自动回退至 /proc/<app_pid>/ns/mnt
        char app_ns_path[64];
        std::snprintf(app_ns_path, sizeof(app_ns_path), "/proc/%d/ns/mnt", app_pid);
        int fallback_fd = open(app_ns_path, O_RDONLY | O_CLOEXEC);
        if (fallback_fd >= 0) {
            rc = static_cast<int>(syscall(__NR_setns, fallback_fd, CLONE_NEWNS));
            int saved = errno;
            close(fallback_fd);
            errno = saved;
        }
    }

    if (rc != 0) {
        if (out_fail_stage) *out_fail_stage = 2;
        if (out_errno) *out_errno = errno;
        return false;
    }

    // 切入后仅通过 Companion 自身线程的 /proc/thread-self/ns/mnt 校验隔离性（不触碰目标 App procfs）
    struct stat st_self{};
    if (stat("/proc/thread-self/ns/mnt", &st_self) != 0) {
        char self_tid_path[64];
        long tid = syscall(__NR_gettid);
        std::snprintf(self_tid_path, sizeof(self_tid_path), "/proc/self/task/%ld/ns/mnt", tid);
        if (stat(self_tid_path, &st_self) != 0) {
            if (out_fail_stage) *out_fail_stage = 2;
            if (out_errno) *out_errno = errno;
            return false;
        }
    }

    struct stat st_init{};
    if (stat("/proc/1/ns/mnt", &st_init) == 0 &&
        st_self.st_dev == st_init.st_dev && st_self.st_ino == st_init.st_ino) {
        if (out_fail_stage) *out_fail_stage = 2;
        if (out_errno) *out_errno = EPERM;
        return false;
    }

    if (ppid > 0) {
        char ppid_ns_path[64];
        std::snprintf(ppid_ns_path, sizeof(ppid_ns_path), "/proc/%d/ns/mnt", ppid);
        struct stat st_ppid{};
        if (stat(ppid_ns_path, &st_ppid) == 0 &&
            st_self.st_dev == st_ppid.st_dev && st_self.st_ino == st_ppid.st_ino) {
            if (out_fail_stage) *out_fail_stage = 2;
            if (out_errno) *out_errno = EPERM;
            return false;
        }
    }

    return true;
}

uint32_t register_companion_mount_session(
    pid_t app_pid,
    std::vector<LiveVfsItem> items,
    const std::string &tier3_cleanup_dir) {
    return CompanionLifecycleHub::instance().register_session(
        app_pid, std::move(items), tier3_cleanup_dir);
}

} // namespace mirage
