// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#pragma once

#include <cstdio>
#include <cstring>
#include <cinttypes>
#include <map>
#include <set>
#include <tuple>
#include <utility>
#include <vector>
#include <mutex>
#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include "zygisk.hpp"
#include "mirage_config.hpp"
#include "jvm_art_engine.hpp"
#include "bionic_prop_engine.hpp"
#include "vfs_sysinfo_engine.hpp"
#include "graphics_vulkan_gles.hpp"
#include "elf_got_patcher.hpp"

namespace mirage {

inline zygisk::Api *g_zygisk_api = nullptr;
inline std::mutex g_maps_mtx;
inline std::set<std::tuple<dev_t, ino_t, uintptr_t>> g_hooked_elf_segments;
inline void *g_discard_old_slot = nullptr;
inline dev_t g_self_dev = 0;
inline ino_t g_self_ino = 0;

using PFN_loader_dlopen = void *(*)(const char *filename, int flags, const void *caller_addr);
using PFN_loader_android_dlopen_ext = void *(*)(const char *filename, int flags, const void *extinfo, const void *caller_addr);

inline void *(*orig_dlopen)(const char *filename, int flags) = nullptr;
inline void *(*orig_android_dlopen_ext)(const char *filename, int flags, const void *extinfo) = nullptr;
inline PFN_loader_dlopen orig_loader_dlopen = nullptr;
inline PFN_loader_android_dlopen_ext orig_loader_android_dlopen_ext = nullptr;

inline void scan_and_commit_plt_hooks();

inline bool needs_display_lazy_hook() noexcept {
    return (g_cfg.build.enabled || g_cfg.gl.enabled) &&
           (g_cfg.gl.max_refresh_rate >= 90 || g_cfg.gl.enable_hdr_spoof);
}

inline bool needs_vfs_syscall_plt() noexcept {
    if (g_cfg.vfs.enable_mem && g_cfg.vfs.ram_gb > 0) return true;
    if (g_cfg.vfs.enable_cpu && (g_cfg.vfs.cpu_cores > 0 || !g_cfg.vfs.kernel_release.empty())) return true;
    if (g_cfg.vfs.enable_vfs_nodes && !g_cfg.vfs.kernel_release.empty()) return true;
    return false;
}

// 严格 0 改动：仅在 VFS 未走 MountNS 或系统属性处于传统 Hook 模式时才挂载文件 I/O PLT Hook
inline bool needs_legacy_vfs_file_plt() noexcept {
    if (g_cfg.vfs.any_enabled() && !g_vfs_ns_mounted.load(std::memory_order_acquire)) {
        return true;
    }
    if (g_cfg.build.enabled && g_cfg.build.effective_prop_mode == PropSpoofMode::HOOK) {
        return true;
    }
    return false;
}

inline bool should_use_file_io_plt() noexcept {
    return needs_legacy_vfs_file_plt();
}

inline bool needs_dynamic_loader_hooks() noexcept {
    return g_cfg.gl.enabled || needs_legacy_vfs_file_plt() || needs_prop_plt_hooks() || needs_display_lazy_hook();
}

inline bool needs_any_plt_hooks() noexcept {
    return needs_prop_plt_hooks() ||
           g_cfg.gl.enabled ||
           needs_display_lazy_hook() ||
           needs_vfs_syscall_plt() ||
           needs_legacy_vfs_file_plt() ||
           g_cfg.probe.enabled;
}

inline void init_linker_symbols() {
    if (orig_dlopen) return;
    ErrnoRestorer errno_guard;
    orig_dlopen = reinterpret_cast<decltype(orig_dlopen)>(dlsym(RTLD_DEFAULT, "dlopen"));
    orig_android_dlopen_ext = reinterpret_cast<decltype(orig_android_dlopen_ext)>(dlsym(RTLD_DEFAULT, "android_dlopen_ext"));
    orig_loader_dlopen = reinterpret_cast<PFN_loader_dlopen>(dlsym(RTLD_DEFAULT, "__loader_dlopen"));
    orig_loader_android_dlopen_ext = reinterpret_cast<PFN_loader_android_dlopen_ext>(dlsym(RTLD_DEFAULT, "__loader_android_dlopen_ext"));
    if (!orig_loader_dlsym) {
        orig_loader_dlsym = reinterpret_cast<PFN_loader_dlsym>(dlsym(RTLD_DEFAULT, "__loader_dlsym"));
    }
    if (!orig_dlsym) {
        orig_dlsym = reinterpret_cast<PFN_dlsym>(dlsym(RTLD_DEFAULT, "dlsym"));
    }

    Dl_info self_info{};
    if (dladdr(reinterpret_cast<const void *>(&init_linker_symbols), &self_info) && self_info.dli_fname) {
        struct stat st{};
        if (::stat(self_info.dli_fname, &st) == 0) {
            g_self_dev = st.st_dev;
            g_self_ino = st.st_ino;
        }
    }
    g_on_vulkan_prop_hit = scan_and_commit_plt_hooks;
}

inline bool ends_with_ext(const char *path, size_t path_len, const char *ext) noexcept {
    size_t ext_len = std::strlen(ext);
    if (path_len < ext_len) return false;
    return std::memcmp(path + path_len - ext_len, ext, ext_len) == 0;
}

inline bool should_hook_elf_path(const char *path, size_t len, bool *out_is_app) noexcept {
    if (out_is_app) *out_is_app = false;
    if (path[0] != '/') return false;

    // 绝对屏蔽模块自身、WebView、Flutter、Skia 与 GPU 驱动库
    if (std::strstr(path, "mirage_forge") != nullptr ||
        std::strncmp(path, "/data/adb/", 10) == 0 ||
        std::strstr(path, "libpairipcore") != nullptr ||
        std::strstr(path, "webviewchromium") != nullptr ||
        std::strstr(path, "libmonochrome") != nullptr ||
        std::strstr(path, "libtrichrome") != nullptr ||
        std::strstr(path, "libflutter") != nullptr ||
        std::strstr(path, "libimpeller") != nullptr ||
        std::strstr(path, "libskia") != nullptr ||
        std::strstr(path, "GLES_mali") != nullptr ||
        std::strstr(path, "libadreno") != nullptr ||
        std::strstr(path, "libVkLayer") != nullptr) {
        return false;
    }

    bool is_binary = ends_with_ext(path, len, ".so") ||
                     ends_with_ext(path, len, ".apk") ||
                     (std::strstr(path, ".so.") != nullptr);
    if (!is_binary) return false;

    const char *slash = std::strrchr(path, '/');
    const char *fname = slash ? (slash + 1) : path;

    if (std::strcmp(fname, "libc.so") == 0 ||
        std::strcmp(fname, "libdl.so") == 0 ||
        std::strcmp(fname, "libart.so") == 0 ||
        std::strncmp(fname, "linker", 6) == 0) {
        return false;
    }

    if (std::strncmp(path, "/data/", 6) == 0 ||
        std::strncmp(path, "/mnt/", 5) == 0 ||
        ends_with_ext(path, len, ".apk")) {
        if (out_is_app) *out_is_app = true;
        return true;
    }

    // 系统桥接库：彻底移除 libhwui / libvulkan / libEGL / libGLES* / libhardware / libvndksupport
    // 系统 UI 渲染器与厂商驱动保持 100% 原生零改动！
    static const char *const kCoreBridgeLibs[] = {
        "libnativeloader.so",
        "libnativeloader_lazy.so",
        "libandroid_runtime.so",
        "libjavacore.so",
        "libopenjdk.so",
        "libopenjdkjvm.so",
        "libmeminfo.so",
        "libprocinfo.so",
        "libc++.so",
        "libcutils.so",
        "libutils.so",
        "libbase.so",
        "libandroid.so",
        "libandroidio.so",
    };

    for (const char *bridge : kCoreBridgeLibs) {
        if (std::strcmp(fname, bridge) == 0) {
            return true;
        }
    }
    return false;
}

// 仅在加载 App 自身私有库或 Split APK 内嵌库时触发增量扫描，彻底杜绝系统库/驱动加载引发冗余扫描
inline bool should_rescan_on_dlopen(const char *filename) noexcept {
    if (!filename || filename[0] == '\0') return false;
    if (std::strstr(filename, "libpairipcore") != nullptr ||
        std::strstr(filename, "webviewchromium") != nullptr ||
        std::strstr(filename, "libmonochrome") != nullptr ||
        std::strstr(filename, "libtrichrome") != nullptr ||
        std::strstr(filename, "libflutter") != nullptr ||
        std::strstr(filename, "libimpeller") != nullptr ||
        std::strstr(filename, "libskia") != nullptr ||
        std::strstr(filename, "GLES_mali") != nullptr ||
        std::strstr(filename, "mapper.") != nullptr ||
        std::strstr(filename, "libOpenCL") != nullptr ||
        std::strstr(filename, "libframework-") != nullptr) {
        return false;
    }

    if (std::strncmp(filename, "/data/", 6) == 0 ||
        std::strncmp(filename, "/mnt/", 5) == 0 ||
        std::strstr(filename, ".apk") != nullptr) {
        return true;
    }
    return false;
}

inline void *hook_dlsym_all(void *handle, const char *symbol) {
    const void *caller_addr = __builtin_return_address(0);
    void *real_sym = nullptr;
    if (orig_loader_dlsym) {
        real_sym = orig_loader_dlsym(handle, symbol, caller_addr);
    } else if (orig_dlsym) {
        real_sym = orig_dlsym(handle, symbol);
    }

    if (!symbol || !real_sym || g_tls_in_hook) {
        return real_sym;
    }

    // dlsym 仅注册在 App 私有 ELF 上，此处绝不会波及 libhwui / libvulkan / libOpenCL / 厂商驱动
    if (g_cfg.gl.enabled) {
        if (std::strcmp(symbol, "vkGetInstanceProcAddr") == 0) {
            auto fn = reinterpret_cast<PFN_vkGetInstanceProcAddr>(real_sym);
            if (fn != hook_vkGetInstanceProcAddr) {
                __atomic_store_n(&orig_vkGetInstanceProcAddr, fn, __ATOMIC_RELEASE);
            }
            return reinterpret_cast<void *>(hook_vkGetInstanceProcAddr);
        }
        if (std::strcmp(symbol, "vkGetPhysicalDeviceProperties") == 0) {
            auto fn = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(real_sym);
            if (fn != hook_vkGetPhysicalDeviceProperties) {
                __atomic_store_n(&orig_vkGetPhysicalDeviceProperties, fn, __ATOMIC_RELEASE);
            }
            return reinterpret_cast<void *>(hook_vkGetPhysicalDeviceProperties);
        }
        if (std::strcmp(symbol, "vkGetPhysicalDeviceProperties2") == 0 ||
            std::strcmp(symbol, "vkGetPhysicalDeviceProperties2KHR") == 0) {
            auto fn = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(real_sym);
            if (fn != hook_vkGetPhysicalDeviceProperties2) {
                __atomic_store_n(&orig_vkGetPhysicalDeviceProperties2, fn, __ATOMIC_RELEASE);
            }
            return reinterpret_cast<void *>(hook_vkGetPhysicalDeviceProperties2);
        }
        if (std::strcmp(symbol, "glGetString") == 0) {
            auto fn = reinterpret_cast<decltype(orig_glGetString)>(real_sym);
            if (fn != hook_glGetString) {
                __atomic_store_n(&orig_glGetString, fn, __ATOMIC_RELEASE);
            }
            return reinterpret_cast<void *>(hook_glGetString);
        }
        if (std::strcmp(symbol, "eglGetProcAddress") == 0) {
            auto fn = reinterpret_cast<decltype(orig_eglGetProcAddress)>(real_sym);
            if (fn != hook_eglGetProcAddress) {
                __atomic_store_n(&orig_eglGetProcAddress, fn, __ATOMIC_RELEASE);
            }
            return reinterpret_cast<void *>(hook_eglGetProcAddress);
        }
        if (std::strcmp(symbol, "AMediaDrm_getPropertyString") == 0) {
            auto fn = reinterpret_cast<decltype(orig_AMediaDrm_getPropertyString)>(real_sym);
            if (fn != hook_AMediaDrm_getPropertyString) orig_AMediaDrm_getPropertyString = fn;
            return reinterpret_cast<void *>(hook_AMediaDrm_getPropertyString);
        }
        if (g_cfg.gl.has_any_opencl()) {
            if (std::strcmp(symbol, "clGetPlatformInfo") == 0) {
                auto fn = reinterpret_cast<PFN_clGetPlatformInfo>(real_sym);
                if (fn != hook_clGetPlatformInfo) {
                    __atomic_store_n(&orig_clGetPlatformInfo, fn, __ATOMIC_RELEASE);
                }
                return reinterpret_cast<void *>(hook_clGetPlatformInfo);
            }
            if (std::strcmp(symbol, "clGetDeviceInfo") == 0) {
                auto fn = reinterpret_cast<PFN_clGetDeviceInfo>(real_sym);
                if (fn != hook_clGetDeviceInfo) {
                    __atomic_store_n(&orig_clGetDeviceInfo, fn, __ATOMIC_RELEASE);
                }
                return reinterpret_cast<void *>(hook_clGetDeviceInfo);
            }
        }
    }

    if (should_use_file_io_plt()) {
        if (std::strcmp(symbol, "open") == 0) return reinterpret_cast<void *>(hook_open);
        if (std::strcmp(symbol, "open64") == 0) return reinterpret_cast<void *>(hook_open64);
        if (std::strcmp(symbol, "openat") == 0) return reinterpret_cast<void *>(hook_openat);
        if (std::strcmp(symbol, "openat64") == 0) return reinterpret_cast<void *>(hook_openat64);
        if (std::strcmp(symbol, "fopen") == 0) return reinterpret_cast<void *>(hook_fopen);
        if (std::strcmp(symbol, "fopen64") == 0) return reinterpret_cast<void *>(hook_fopen64);
        if (std::strcmp(symbol, "statfs") == 0) return reinterpret_cast<void *>(hook_statfs);
        if (std::strcmp(symbol, "statfs64") == 0) return reinterpret_cast<void *>(hook_statfs64);
        if (std::strcmp(symbol, "fstatfs") == 0) return reinterpret_cast<void *>(hook_fstatfs);
        if (std::strcmp(symbol, "fstatfs64") == 0) return reinterpret_cast<void *>(hook_fstatfs64);
    }
    if (g_cfg.vfs.enable_mem && std::strcmp(symbol, "sysinfo") == 0) {
        return reinterpret_cast<void *>(hook_sysinfo);
    }
    if ((g_cfg.vfs.enable_cpu || g_cfg.vfs.enable_mem) && std::strcmp(symbol, "sysconf") == 0) {
        return reinterpret_cast<void *>(hook_sysconf);
    }
    if ((g_cfg.vfs.enable_cpu || g_cfg.vfs.enable_vfs_nodes) && std::strcmp(symbol, "uname") == 0) {
        return reinterpret_cast<void *>(hook_uname);
    }

    return real_sym;
}

inline void *hook_dlopen(const char *filename, int flags) {
    const void *caller_addr = __builtin_return_address(0);
    void *handle = orig_loader_dlopen
                       ? orig_loader_dlopen(filename, flags, caller_addr)
                       : (orig_dlopen ? orig_dlopen(filename, flags) : nullptr);
    if (handle && should_rescan_on_dlopen(filename)) {
        ScopedHookGuard guard;
        if (guard) {
            emit_probe("DLOPEN", filename, "Incremental PLT Hook");
            scan_and_commit_plt_hooks();
            if (needs_display_lazy_hook()) {
                try_lazy_spoof_display_modes();
            }
        }
    }
    return handle;
}

inline void *hook_android_dlopen_ext(const char *filename, int flags, const void *extinfo) {
    const void *caller_addr = __builtin_return_address(0);
    void *handle = orig_loader_android_dlopen_ext
                       ? orig_loader_android_dlopen_ext(filename, flags, extinfo, caller_addr)
                       : (orig_android_dlopen_ext ? orig_android_dlopen_ext(filename, flags, extinfo) : nullptr);
    if (handle && should_rescan_on_dlopen(filename)) {
        ScopedHookGuard guard;
        if (guard) {
            emit_probe("DLOPEN_EXT", filename, "Incremental PLT Hook");
            scan_and_commit_plt_hooks();
            if (needs_display_lazy_hook()) {
                try_lazy_spoof_display_modes();
            }
        }
    }
    return handle;
}

// 仅对 App 私有 ELF 与 Split APK 内嵌库执行微秒级内存 GOT 直改（0 侵入驱动与系统渲染器）
inline void run_direct_got_patches() {
    const bool use_file_plt = should_use_file_io_plt();
    if (!g_cfg.gl.enabled && !use_file_plt) {
        return;
    }

    std::vector<GotPatchSpec> specs;
    specs.reserve(24);

    if (g_cfg.gl.enabled) {
        specs.push_back({"dlsym", reinterpret_cast<void *>(hook_dlsym_all), reinterpret_cast<void **>(&orig_dlsym)});
        specs.push_back({"glGetString", reinterpret_cast<void *>(hook_glGetString), reinterpret_cast<void **>(&orig_glGetString)});
        specs.push_back({"eglGetProcAddress", reinterpret_cast<void *>(hook_eglGetProcAddress), reinterpret_cast<void **>(&orig_eglGetProcAddress)});
        specs.push_back({"vkGetInstanceProcAddr", reinterpret_cast<void *>(hook_vkGetInstanceProcAddr), reinterpret_cast<void **>(&orig_vkGetInstanceProcAddr)});
        specs.push_back({"vkGetPhysicalDeviceProperties", reinterpret_cast<void *>(hook_vkGetPhysicalDeviceProperties), reinterpret_cast<void **>(&orig_vkGetPhysicalDeviceProperties)});
        specs.push_back({"vkGetPhysicalDeviceProperties2", reinterpret_cast<void *>(hook_vkGetPhysicalDeviceProperties2), reinterpret_cast<void **>(&orig_vkGetPhysicalDeviceProperties2)});
        specs.push_back({"vkGetPhysicalDeviceProperties2KHR", reinterpret_cast<void *>(hook_vkGetPhysicalDeviceProperties2), reinterpret_cast<void **>(&orig_vkGetPhysicalDeviceProperties2)});
        specs.push_back({"AMediaDrm_getPropertyString", reinterpret_cast<void *>(hook_AMediaDrm_getPropertyString), reinterpret_cast<void **>(&orig_AMediaDrm_getPropertyString)});
        if (g_cfg.gl.has_any_opencl()) {
            specs.push_back({"clGetPlatformInfo", reinterpret_cast<void *>(hook_clGetPlatformInfo), reinterpret_cast<void **>(&orig_clGetPlatformInfo)});
            specs.push_back({"clGetDeviceInfo", reinterpret_cast<void *>(hook_clGetDeviceInfo), reinterpret_cast<void **>(&orig_clGetDeviceInfo)});
        }
    }

    if (use_file_plt) {
        specs.push_back({"open", reinterpret_cast<void *>(hook_open), reinterpret_cast<void **>(&orig_open)});
        specs.push_back({"open64", reinterpret_cast<void *>(hook_open64), reinterpret_cast<void **>(&orig_open64)});
        specs.push_back({"openat", reinterpret_cast<void *>(hook_openat), reinterpret_cast<void **>(&orig_openat)});
        specs.push_back({"openat64", reinterpret_cast<void *>(hook_openat64), reinterpret_cast<void **>(&orig_openat64)});
        specs.push_back({"fopen", reinterpret_cast<void *>(hook_fopen), reinterpret_cast<void **>(&orig_fopen)});
        specs.push_back({"fopen64", reinterpret_cast<void *>(hook_fopen64), reinterpret_cast<void **>(&orig_fopen64)});
    }

    uint32_t patched = apply_direct_got_patches_all(specs.data(), specs.size());
    if (patched > 0 && g_cfg.probe.enabled) {
        emit_probe("GOT_DIRECT", "dl_iterate_phdr", "patched_slots=" + std::to_string(patched));
    }
}

inline void scan_and_commit_plt_hooks() {
    if (!g_zygisk_api || !needs_any_plt_hooks()) return;
    ErrnoRestorer errno_guard;
    if (!g_maps_mtx.try_lock()) return;

    FILE *fp = orig_fopen ? orig_fopen("/proc/self/maps", "r") : std::fopen("/proc/self/maps", "r");
    if (!fp) {
        g_maps_mtx.unlock();
        return;
    }

    const bool use_file_plt   = should_use_file_io_plt();
    const bool use_prop_plt   = needs_prop_plt_hooks();
    const bool use_popen_plt  = g_cfg.build.enabled && (g_cfg.build.effective_prop_mode == PropSpoofMode::HOOK);
    const bool use_loader_plt = needs_dynamic_loader_hooks();
    const bool use_opencl_plt = g_cfg.gl.enabled && g_cfg.gl.has_any_opencl();

    // key: (dev, inode), val: is_app_elf（严格隔离系统库与 App 边界）
    std::map<std::pair<dev_t, ino_t>, bool> batch_to_hook;
    char line[1024];

    while (std::fgets(line, sizeof(line), fp)) {
        const char *sp = std::strchr(line, ' ');
        if (!sp || sp[1] == '\0' || sp[2] == '\0' || sp[3] != 'x') {
            continue;
        }

        uintptr_t start = 0, end = 0, offset = 0;
        unsigned int dev_maj = 0, dev_min = 0;
        unsigned long inode_ul = 0;
        char perms[8] = {0};
        int path_pos = 0;

        if (std::sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %7s %" SCNxPTR " %x:%x %lu %n",
                        &start, &end, perms, &offset, &dev_maj, &dev_min, &inode_ul, &path_pos) < 7) {
            continue;
        }
        if (inode_ul == 0) continue;

        dev_t dev = makedev(dev_maj, dev_min);
        ino_t inode = static_cast<ino_t>(inode_ul);
        if (g_self_ino != 0 && dev == g_self_dev && inode == g_self_ino) {
            continue;
        }

        auto seg_id = std::make_tuple(dev, inode, offset);
        if (g_hooked_elf_segments.find(seg_id) != g_hooked_elf_segments.end()) {
            continue;
        }

        char *path = line + path_pos;
        while (*path == ' ' || *path == '\t') ++path;
        size_t len = std::strlen(path);
        while (len > 0 && (path[len - 1] == '\n' || path[len - 1] == '\r')) {
            path[--len] = '\0';
        }

        bool is_app = false;
        if (!should_hook_elf_path(path, len, &is_app)) {
            continue;
        }

        g_hooked_elf_segments.insert(seg_id);
        auto key = std::make_pair(dev, inode);
        batch_to_hook[key] = batch_to_hook[key] || is_app;
    }
    if (orig_fclose) orig_fclose(fp); else std::fclose(fp);

    for (const auto &entry : batch_to_hook) {
        dev_t dev = entry.first.first;
        ino_t inode = entry.first.second;
        bool is_app = entry.second;

        auto reg = [&](const char *sym, void *new_fn, void **orig_slot) {
            void **target_old = (orig_slot && *orig_slot == nullptr) ? orig_slot : &g_discard_old_slot;
            g_zygisk_api->pltHookRegister(dev, inode, sym, new_fn, target_old);
        };

        if (use_loader_plt) {
            reg("dlopen", reinterpret_cast<void *>(hook_dlopen), reinterpret_cast<void **>(&orig_dlopen));
            reg("android_dlopen_ext", reinterpret_cast<void *>(hook_android_dlopen_ext), reinterpret_cast<void **>(&orig_android_dlopen_ext));
            if (is_app && (g_cfg.gl.enabled || use_file_plt)) {
                reg("dlsym", reinterpret_cast<void *>(hook_dlsym_all), reinterpret_cast<void **>(&orig_dlsym));
            }
        }

        if (use_prop_plt) {
            reg("__system_property_find", reinterpret_cast<void *>(hook_system_property_find), reinterpret_cast<void **>(&orig_system_property_find));
            reg("__system_property_read_callback", reinterpret_cast<void *>(hook_system_property_read_callback), reinterpret_cast<void **>(&orig_system_property_read_callback));
            reg("__system_property_read", reinterpret_cast<void *>(hook_system_property_read), reinterpret_cast<void **>(&orig_system_property_read));
            reg("__system_property_get", reinterpret_cast<void *>(hook_system_property_get), reinterpret_cast<void **>(&orig_system_property_get));
            reg("__system_property_foreach", reinterpret_cast<void *>(hook_system_property_foreach), reinterpret_cast<void **>(&orig_system_property_foreach));
            reg("__system_property_find_nth", reinterpret_cast<void *>(hook_system_property_find_nth), reinterpret_cast<void **>(&orig_system_property_find_nth));
        }
        if (use_popen_plt) {
            reg("popen", reinterpret_cast<void *>(hook_popen), reinterpret_cast<void **>(&orig_popen));
        }

        if (use_file_plt) {
            reg("open", reinterpret_cast<void *>(hook_open), reinterpret_cast<void **>(&orig_open));
            reg("open64", reinterpret_cast<void *>(hook_open64), reinterpret_cast<void **>(&orig_open64));
            reg("__open_2", reinterpret_cast<void *>(hook_open_2), reinterpret_cast<void **>(&orig_open_2));
            reg("__open64_2", reinterpret_cast<void *>(hook_open_2), reinterpret_cast<void **>(&orig_open_2));
            reg("openat", reinterpret_cast<void *>(hook_openat), reinterpret_cast<void **>(&orig_openat));
            reg("openat64", reinterpret_cast<void *>(hook_openat64), reinterpret_cast<void **>(&orig_openat64));
            reg("__openat_2", reinterpret_cast<void *>(hook_openat_2), reinterpret_cast<void **>(&orig_openat_2));
            reg("__openat64_2", reinterpret_cast<void *>(hook_openat64_2), reinterpret_cast<void **>(&orig_openat64_2));
            reg("fopen", reinterpret_cast<void *>(hook_fopen), reinterpret_cast<void **>(&orig_fopen));
            reg("fopen64", reinterpret_cast<void *>(hook_fopen64), reinterpret_cast<void **>(&orig_fopen64));
            reg("fclose", reinterpret_cast<void *>(hook_fclose), reinterpret_cast<void **>(&orig_fclose));
            reg("close", reinterpret_cast<void *>(hook_close), reinterpret_cast<void **>(&orig_close));
            reg("android_fdsan_close_with_tag", reinterpret_cast<void *>(hook_android_fdsan_close_with_tag), reinterpret_cast<void **>(&orig_fdsan_close));
            reg("lseek", reinterpret_cast<void *>(hook_lseek), reinterpret_cast<void **>(&orig_lseek));
            reg("lseek64", reinterpret_cast<void *>(hook_lseek64), reinterpret_cast<void **>(&orig_lseek64));
            reg("access", reinterpret_cast<void *>(hook_access), reinterpret_cast<void **>(&orig_access));
            reg("faccessat", reinterpret_cast<void *>(hook_faccessat), reinterpret_cast<void **>(&orig_faccessat));
            reg("stat", reinterpret_cast<void *>(hook_stat), reinterpret_cast<void **>(&orig_stat));
            reg("stat64", reinterpret_cast<void *>(hook_stat64), reinterpret_cast<void **>(&orig_stat64));
            reg("lstat", reinterpret_cast<void *>(hook_lstat), reinterpret_cast<void **>(&orig_lstat));
            reg("lstat64", reinterpret_cast<void *>(hook_lstat64), reinterpret_cast<void **>(&orig_lstat64));
            reg("fstatat", reinterpret_cast<void *>(hook_fstatat), reinterpret_cast<void **>(&orig_fstatat));
            reg("fstatat64", reinterpret_cast<void *>(hook_fstatat64), reinterpret_cast<void **>(&orig_fstatat64));
            reg("fstat", reinterpret_cast<void *>(hook_fstat), reinterpret_cast<void **>(&orig_fstat));
            reg("fstat64", reinterpret_cast<void *>(hook_fstat64), reinterpret_cast<void **>(&orig_fstat64));
            reg("statfs", reinterpret_cast<void *>(hook_statfs), reinterpret_cast<void **>(&orig_statfs));
            reg("statfs64", reinterpret_cast<void *>(hook_statfs64), reinterpret_cast<void **>(&orig_statfs64));
            reg("fstatfs", reinterpret_cast<void *>(hook_fstatfs), reinterpret_cast<void **>(&orig_fstatfs));
            reg("fstatfs64", reinterpret_cast<void *>(hook_fstatfs64), reinterpret_cast<void **>(&orig_fstatfs64));
            reg("readlink", reinterpret_cast<void *>(hook_readlink), reinterpret_cast<void **>(&orig_readlink));
            reg("readlinkat", reinterpret_cast<void *>(hook_readlinkat), reinterpret_cast<void **>(&orig_readlinkat));
        }

        if (g_cfg.vfs.enable_mem) {
            reg("sysinfo", reinterpret_cast<void *>(hook_sysinfo), reinterpret_cast<void **>(&orig_sysinfo));
        }
        if (g_cfg.vfs.enable_cpu || g_cfg.vfs.enable_mem) {
            reg("sysconf", reinterpret_cast<void *>(hook_sysconf), reinterpret_cast<void **>(&orig_sysconf));
        }
        if (g_cfg.vfs.enable_cpu || g_cfg.vfs.enable_vfs_nodes) {
            reg("uname", reinterpret_cast<void *>(hook_uname), reinterpret_cast<void **>(&orig_uname));
        }

        // 图形与 OpenCL API 仅对 App 私有 ELF 注册（Java OpenGL ES 由 install_java_gles_hooks 独立接管）
        if (g_cfg.gl.enabled && is_app) {
            reg("glGetString", reinterpret_cast<void *>(hook_glGetString), reinterpret_cast<void **>(&orig_glGetString));
            reg("eglGetProcAddress", reinterpret_cast<void *>(hook_eglGetProcAddress), reinterpret_cast<void **>(&orig_eglGetProcAddress));
            reg("vkGetInstanceProcAddr", reinterpret_cast<void *>(hook_vkGetInstanceProcAddr), reinterpret_cast<void **>(&orig_vkGetInstanceProcAddr));
            reg("vkGetPhysicalDeviceProperties", reinterpret_cast<void *>(hook_vkGetPhysicalDeviceProperties), reinterpret_cast<void **>(&orig_vkGetPhysicalDeviceProperties));
            reg("vkGetPhysicalDeviceProperties2", reinterpret_cast<void *>(hook_vkGetPhysicalDeviceProperties2), reinterpret_cast<void **>(&orig_vkGetPhysicalDeviceProperties2));
            reg("vkGetPhysicalDeviceProperties2KHR", reinterpret_cast<void *>(hook_vkGetPhysicalDeviceProperties2), reinterpret_cast<void **>(&orig_vkGetPhysicalDeviceProperties2));
            reg("AMediaDrm_getPropertyString", reinterpret_cast<void *>(hook_AMediaDrm_getPropertyString), reinterpret_cast<void **>(&orig_AMediaDrm_getPropertyString));
            if (use_opencl_plt) {
                reg("clGetPlatformInfo", reinterpret_cast<void *>(hook_clGetPlatformInfo), reinterpret_cast<void **>(&orig_clGetPlatformInfo));
                reg("clGetDeviceInfo", reinterpret_cast<void *>(hook_clGetDeviceInfo), reinterpret_cast<void **>(&orig_clGetDeviceInfo));
            }
        }
    }

    if (!batch_to_hook.empty()) {
        g_zygisk_api->pltHookCommit();
    }

    run_direct_got_patches();
    g_maps_mtx.unlock();
}

} // namespace mirage
