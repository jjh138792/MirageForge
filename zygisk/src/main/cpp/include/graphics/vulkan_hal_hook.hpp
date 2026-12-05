// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include "mirage_config.hpp"
#include "mirage_logger.hpp"
#include "graphics/gles_drm_hook.hpp"

namespace mirage {

constexpr uint32_t VK_MAX_PHYSICAL_DEVICE_NAME_SIZE = 256U;
constexpr uint32_t VK_MAX_DRIVER_NAME_SIZE          = 256U;
constexpr uint32_t VK_MAX_DRIVER_INFO_SIZE          = 256U;
constexpr uint32_t VK_UUID_SIZE                     = 16U;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES = 1000196000U;

struct VkBaseOutStructureCompat {
    uint32_t sType;
    VkBaseOutStructureCompat *pNext;
};

struct VkPhysicalDeviceDriverPropertiesCompat {
    uint32_t sType;
    void *pNext;
    uint32_t driverID;
    char driverName[VK_MAX_DRIVER_NAME_SIZE];
    char driverInfo[VK_MAX_DRIVER_INFO_SIZE];
    uint32_t conformanceVersion;
};

struct VkPhysicalDevicePropertiesCompat {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    uint8_t pipelineCacheUUID[VK_UUID_SIZE];
};

struct VkPhysicalDeviceProperties2Compat {
    uint32_t sType;
    void *pNext;
    VkPhysicalDevicePropertiesCompat properties;
};

using PFN_vkVoidFunction = void (*)(void);
using PFN_vkGetInstanceProcAddr = PFN_vkVoidFunction (*)(void *instance, const char *pName);
using PFN_vkGetDeviceProcAddr = PFN_vkVoidFunction (*)(void *device, const char *pName);
using PFN_vkGetPhysicalDeviceProperties = void (*)(void *physicalDevice, VkPhysicalDevicePropertiesCompat *pProperties);
using PFN_vkGetPhysicalDeviceProperties2 = void (*)(void *physicalDevice, VkPhysicalDeviceProperties2Compat *pProperties);

inline PFN_vkGetInstanceProcAddr orig_vkGetInstanceProcAddr = nullptr;
inline PFN_vkGetDeviceProcAddr orig_vkGetDeviceProcAddr = nullptr;
inline PFN_vkGetPhysicalDeviceProperties orig_vkGetPhysicalDeviceProperties = nullptr;
inline PFN_vkGetPhysicalDeviceProperties2 orig_vkGetPhysicalDeviceProperties2 = nullptr;

inline void hook_vkGetPhysicalDeviceProperties(void *physicalDevice, VkPhysicalDevicePropertiesCompat *pProperties);
inline void hook_vkGetPhysicalDeviceProperties2(void *physicalDevice, VkPhysicalDeviceProperties2Compat *pProperties);
inline PFN_vkVoidFunction hook_vkGetInstanceProcAddr(void *instance, const char *pName);

inline void ensure_vulkan_symbols_loaded() {
    auto cur_gipa = __atomic_load_n(&orig_vkGetInstanceProcAddr, __ATOMIC_ACQUIRE);
    auto cur_gpdp = __atomic_load_n(&orig_vkGetPhysicalDeviceProperties, __ATOMIC_ACQUIRE);
    auto cur_gpdp2 = __atomic_load_n(&orig_vkGetPhysicalDeviceProperties2, __ATOMIC_ACQUIRE);

    if (cur_gipa == hook_vkGetInstanceProcAddr) {
        __atomic_store_n(&orig_vkGetInstanceProcAddr, nullptr, __ATOMIC_RELEASE);
        cur_gipa = nullptr;
    }
    if (cur_gpdp == hook_vkGetPhysicalDeviceProperties) {
        __atomic_store_n(&orig_vkGetPhysicalDeviceProperties, nullptr, __ATOMIC_RELEASE);
        cur_gpdp = nullptr;
    }
    if (cur_gpdp2 == hook_vkGetPhysicalDeviceProperties2) {
        __atomic_store_n(&orig_vkGetPhysicalDeviceProperties2, nullptr, __ATOMIC_RELEASE);
        cur_gpdp2 = nullptr;
    }

    if (cur_gipa && cur_gpdp && cur_gpdp2) {
        return;
    }

    ErrnoRestorer errno_guard;
    void *vk_handle = dlopen("libvulkan.so", RTLD_NOW | RTLD_NOLOAD);
    if (!vk_handle) {
        vk_handle = RTLD_DEFAULT;
    }
    auto raw_lookup = [&](const char *sym) -> void * {
        if (orig_loader_dlsym) {
            return orig_loader_dlsym(vk_handle, sym, reinterpret_cast<const void *>(&ensure_vulkan_symbols_loaded));
        }
        return orig_dlsym ? orig_dlsym(vk_handle, sym) : dlsym(vk_handle, sym);
    };

    if (!cur_gipa) {
        auto fn = reinterpret_cast<PFN_vkGetInstanceProcAddr>(raw_lookup("vkGetInstanceProcAddr"));
        if (fn && fn != hook_vkGetInstanceProcAddr) {
            __atomic_store_n(&orig_vkGetInstanceProcAddr, fn, __ATOMIC_RELEASE);
        }
    }
    if (!cur_gpdp) {
        auto fn = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(raw_lookup("vkGetPhysicalDeviceProperties"));
        if (fn && fn != hook_vkGetPhysicalDeviceProperties) {
            __atomic_store_n(&orig_vkGetPhysicalDeviceProperties, fn, __ATOMIC_RELEASE);
        }
    }
    if (!cur_gpdp2) {
        auto fn = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(raw_lookup("vkGetPhysicalDeviceProperties2"));
        if (!fn) {
            fn = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(raw_lookup("vkGetPhysicalDeviceProperties2KHR"));
        }
        if (fn && fn != hook_vkGetPhysicalDeviceProperties2) {
            __atomic_store_n(&orig_vkGetPhysicalDeviceProperties2, fn, __ATOMIC_RELEASE);
        }
    }
}

// 保持与 graphics_vulkan_gles.hpp 接口兼容：不再触碰任何 HAL / ICD 驱动符号
inline void init_vulkan_hal_symbols() {
    ensure_vulkan_symbols_loaded();
}

inline uint32_t resolve_vk_driver_id(uint32_t vendor_id) noexcept {
    switch (vendor_id) {
        case 0x5143U: return 8U;  // VK_DRIVER_ID_QUALCOMM_PROPRIETARY
        case 0x13B5U: return 9U;  // VK_DRIVER_ID_ARM_PROPRIETARY
        case 0x1010U: return 7U;  // VK_DRIVER_ID_IMAGINATION_PROPRIETARY
        case 0x144DU: return 19U; // VK_DRIVER_ID_SAMSUNG_PROPRIETARY
        default:      return 8U;
    }
}

// 应用层边界 Vulkan 属性伪装：
// - SAFE 模式（默认）：仅覆写 deviceName，完全保留宿主机真实 apiVersion / driverVersion / vendorID / deviceID
//   防止引擎在 Mali/PowerVR 上按虚假厂商或版本走错着色器与内存布局分支
// - FULL 模式：同步覆写 vendorID / deviceID / driverVersion，并对 apiVersion 执行向下钳位（严禁向上虚标）
inline void spoof_vulkan_props_struct(VkPhysicalDevicePropertiesCompat *props) {
    if (!props || !g_cfg.gl.enabled) return;

    const std::string &dev_name = g_cfg.gl.effective_vk_device_name();
    if (!dev_name.empty()) {
        std::strncpy(props->deviceName, dev_name.c_str(), VK_MAX_PHYSICAL_DEVICE_NAME_SIZE - 1);
        props->deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE - 1] = '\0';
    }

    if (g_cfg.gl.gpu_mode == GpuSpoofMode::FULL) {
        if (props->apiVersion != 0 && g_cfg.gl.vk_api_version_packed != 0) {
            props->apiVersion = std::min(props->apiVersion, g_cfg.gl.vk_api_version_packed);
        }
        if (g_cfg.gl.vk_vendor_id != 0) {
            props->vendorID = g_cfg.gl.vk_vendor_id;
        }
        if (g_cfg.gl.vk_device_id != 0) {
            props->deviceID = g_cfg.gl.vk_device_id;
        }
        if (g_cfg.gl.vk_driver_version_packed != 0) {
            props->driverVersion = g_cfg.gl.vk_driver_version_packed;
        }
    }

    ScopedHookGuard guard;
    if (guard) {
        emit_probe("VULKAN", "VkPhysicalDeviceProperties.deviceName",
                   std::string(props->deviceName) + " [" + gpu_mode_to_str(g_cfg.gl.gpu_mode) + "]");
    }
}

inline void spoof_vulkan_pnext_chain(void *pNext) {
    // SAFE 模式完全跳过 VkPhysicalDeviceDriverProperties，保留宿主机真实驱动 ID / 名称 / 构建信息
    if (!pNext || !g_cfg.gl.enabled || g_cfg.gl.gpu_mode != GpuSpoofMode::FULL) return;
    auto *curr = static_cast<VkBaseOutStructureCompat *>(pNext);
    int depth = 0;
    while (curr && depth++ < 16) {
        if (curr->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES) {
            auto *drv = reinterpret_cast<VkPhysicalDeviceDriverPropertiesCompat *>(curr);
            drv->driverID = resolve_vk_driver_id(g_cfg.gl.vk_vendor_id);

            if (!g_cfg.gl.vk_driver_name.empty()) {
                std::strncpy(drv->driverName, g_cfg.gl.vk_driver_name.c_str(), VK_MAX_DRIVER_NAME_SIZE - 1);
                drv->driverName[VK_MAX_DRIVER_NAME_SIZE - 1] = '\0';
            }
            if (!g_cfg.gl.vk_driver_info.empty()) {
                std::strncpy(drv->driverInfo, g_cfg.gl.vk_driver_info.c_str(), VK_MAX_DRIVER_INFO_SIZE - 1);
                drv->driverInfo[VK_MAX_DRIVER_INFO_SIZE - 1] = '\0';
            }
        }
        curr = curr->pNext;
    }
}

// ============================================================================
// 应用边界 Vulkan API 拦截（仅修补 App 私有 .so / Split APK GOT，0 侵入 HWUI/驱动）
// ============================================================================
inline void hook_vkGetPhysicalDeviceProperties(void *physicalDevice, VkPhysicalDevicePropertiesCompat *pProperties) {
    ensure_vulkan_symbols_loaded();
    auto fn = __atomic_load_n(&orig_vkGetPhysicalDeviceProperties, __ATOMIC_ACQUIRE);
    if (fn && fn != hook_vkGetPhysicalDeviceProperties) {
        fn(physicalDevice, pProperties);
        spoof_vulkan_props_struct(pProperties);
    }
}

inline void hook_vkGetPhysicalDeviceProperties2(void *physicalDevice, VkPhysicalDeviceProperties2Compat *pProperties) {
    ensure_vulkan_symbols_loaded();
    auto fn2 = __atomic_load_n(&orig_vkGetPhysicalDeviceProperties2, __ATOMIC_ACQUIRE);
    if (!fn2) {
        auto gipa = __atomic_load_n(&orig_vkGetInstanceProcAddr, __ATOMIC_ACQUIRE);
        if (gipa && gipa != hook_vkGetInstanceProcAddr) {
            auto resolved = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
                gipa(nullptr, "vkGetPhysicalDeviceProperties2"));
            if (resolved && resolved != hook_vkGetPhysicalDeviceProperties2) {
                __atomic_store_n(&orig_vkGetPhysicalDeviceProperties2, resolved, __ATOMIC_RELEASE);
                fn2 = resolved;
            }
        }
    }

    if (fn2 && fn2 != hook_vkGetPhysicalDeviceProperties2) {
        fn2(physicalDevice, pProperties);
        if (pProperties) {
            spoof_vulkan_props_struct(&pProperties->properties);
            spoof_vulkan_pnext_chain(pProperties->pNext);
        }
        return;
    }

    auto fn1 = __atomic_load_n(&orig_vkGetPhysicalDeviceProperties, __ATOMIC_ACQUIRE);
    if (fn1 && fn1 != hook_vkGetPhysicalDeviceProperties && pProperties) {
        fn1(physicalDevice, &pProperties->properties);
        spoof_vulkan_props_struct(&pProperties->properties);
        spoof_vulkan_pnext_chain(pProperties->pNext);
    }
}

inline PFN_vkVoidFunction hook_vkGetInstanceProcAddr(void *instance, const char *pName) {
    ensure_vulkan_symbols_loaded();
    auto gipa = __atomic_load_n(&orig_vkGetInstanceProcAddr, __ATOMIC_ACQUIRE);
    PFN_vkVoidFunction real_fn = (gipa && gipa != hook_vkGetInstanceProcAddr) ? gipa(instance, pName) : nullptr;
    if (!pName || !g_cfg.gl.enabled) return real_fn;

    if (std::strcmp(pName, "vkGetInstanceProcAddr") == 0) {
        return real_fn ? reinterpret_cast<PFN_vkVoidFunction>(hook_vkGetInstanceProcAddr) : nullptr;
    }
    if (std::strcmp(pName, "vkGetPhysicalDeviceProperties") == 0) {
        if (!real_fn) return nullptr;
        auto fn = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(real_fn);
        if (fn != hook_vkGetPhysicalDeviceProperties) {
            __atomic_store_n(&orig_vkGetPhysicalDeviceProperties, fn, __ATOMIC_RELEASE);
        }
        return reinterpret_cast<PFN_vkVoidFunction>(hook_vkGetPhysicalDeviceProperties);
    }
    if (std::strcmp(pName, "vkGetPhysicalDeviceProperties2") == 0 ||
        std::strcmp(pName, "vkGetPhysicalDeviceProperties2KHR") == 0) {
        if (!real_fn) return nullptr;
        auto fn = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(real_fn);
        if (fn != hook_vkGetPhysicalDeviceProperties2) {
            __atomic_store_n(&orig_vkGetPhysicalDeviceProperties2, fn, __ATOMIC_RELEASE);
        }
        return reinterpret_cast<PFN_vkVoidFunction>(hook_vkGetPhysicalDeviceProperties2);
    }
    return real_fn;
}

} // namespace mirage
