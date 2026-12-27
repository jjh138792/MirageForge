// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#include "java/binder_tx_router.hpp"

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include "core/blackbox.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"
#include "java/jvm_art.hpp"

namespace mirage {

std::atomic<bool> g_binder_router_hooked{false};
std::atomic<bool> g_binder_mem_hooked{false};
std::atomic<bool> g_binder_pm_hooked{false};
std::atomic<bool> g_binder_display_hooked{false};

namespace {

using PFN_BinderProxy_transactNative = jboolean (*)(
    JNIEnv *env, jobject thiz, jint code, jobject dataObj, jobject replyObj, jint flags);

PFN_BinderProxy_transactNative orig_BinderProxy_transactNative = nullptr;

// 动态反射的系统服务事务号（跨 Android 8~17 自动适配）
jint g_tx_get_memory_info    = -1;
jint g_tx_has_system_feature = -1;
jint g_tx_get_display_info   = -1;

// 通用 Parcel / BinderProxy JNI 引用
jclass    g_cls_parcel               = nullptr;
jmethodID g_mid_parcel_obtain        = nullptr;
jmethodID g_mid_parcel_recycle       = nullptr;
jmethodID g_mid_parcel_data_pos      = nullptr;
jmethodID g_mid_parcel_data_size     = nullptr;
jmethodID g_mid_parcel_set_pos       = nullptr;
jmethodID g_mid_parcel_set_size      = nullptr;
jmethodID g_mid_parcel_append_from   = nullptr;
jmethodID g_mid_parcel_read_int      = nullptr;
jmethodID g_mid_parcel_read_str      = nullptr;
jmethodID g_mid_parcel_enforce_iface = nullptr;
jmethodID g_mid_parcel_write_no_ex   = nullptr;
jmethodID g_mid_parcel_write_int     = nullptr;

jclass    g_cls_binder_proxy = nullptr;
jmethodID g_mid_bp_get_desc  = nullptr;
jstring   g_jstr_ipm_desc    = nullptr;

// Route 1: IActivityManager.getMemoryInfo 专用引用
jclass    g_cls_memory_info        = nullptr;
jmethodID g_mid_meminfo_ctor       = nullptr;
jmethodID g_mid_meminfo_read       = nullptr;
jmethodID g_mid_meminfo_write      = nullptr;
jfieldID  g_fid_meminfo_avail      = nullptr;
jfieldID  g_fid_meminfo_total      = nullptr;
jfieldID  g_fid_meminfo_thresh     = nullptr;
jfieldID  g_fid_meminfo_low        = nullptr;
jfieldID  g_fid_meminfo_advertised = nullptr;

// Route 3: IDisplayManager.getDisplayInfo 专用引用
jclass    g_cls_display_info        = nullptr;
jobject   g_obj_di_creator          = nullptr;
jmethodID g_mid_creator_from_parcel = nullptr;
jmethodID g_mid_di_write            = nullptr;
std::atomic<uint32_t> g_dm_probe_hits{0};

void cleanup_common_refs(JNIEnv *env) noexcept {
    if (!env) return;
    if (g_cls_parcel) { env->DeleteGlobalRef(g_cls_parcel); g_cls_parcel = nullptr; }
    if (g_cls_binder_proxy) { env->DeleteGlobalRef(g_cls_binder_proxy); g_cls_binder_proxy = nullptr; }
}

void cleanup_am_refs(JNIEnv *env) noexcept {
    if (env && g_cls_memory_info) {
        env->DeleteGlobalRef(g_cls_memory_info);
        g_cls_memory_info = nullptr;
    }
    g_tx_get_memory_info = -1;
}

void cleanup_pm_refs(JNIEnv *env) noexcept {
    if (env && g_jstr_ipm_desc) {
        env->DeleteGlobalRef(g_jstr_ipm_desc);
        g_jstr_ipm_desc = nullptr;
    }
    g_tx_has_system_feature = -1;
}

void cleanup_dm_refs(JNIEnv *env) noexcept {
    if (env) {
        if (g_obj_di_creator) { env->DeleteGlobalRef(g_obj_di_creator); g_obj_di_creator = nullptr; }
        if (g_cls_display_info) { env->DeleteGlobalRef(g_cls_display_info); g_cls_display_info = nullptr; }
    }
    g_tx_get_display_info = -1;
}

std::string get_binder_proxy_desc(JNIEnv *env, jobject binder_proxy) {
    auto desc_obj = static_cast<jstring>(env->CallObjectMethod(binder_proxy, g_mid_bp_get_desc));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return "";
    }
    if (!desc_obj) return "";
    std::string out;
    const char *desc_c = env->GetStringUTFChars(desc_obj, nullptr);
    if (desc_c) {
        out = desc_c;
        env->ReleaseStringUTFChars(desc_obj, desc_c);
    }
    env->DeleteLocalRef(desc_obj);
    return out;
}

// ============================================================================
// Route 1: IActivityManager.getMemoryInfo（真实已用内存扣减法 + 独立暂存 Parcel 原子回写）
// ============================================================================
void handle_am_get_memory_info_reply(JNIEnv *env, jobject replyObj) {
    if (!g_cls_memory_info || !replyObj || !g_mid_parcel_obtain || !g_mid_parcel_recycle ||
        !g_mid_parcel_data_size || !g_mid_parcel_append_from) {
        return;
    }

    jint orig_pos = env->CallIntMethod(replyObj, g_mid_parcel_data_pos);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return;
    }
    auto restore_pos = [&]() {
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->CallVoidMethod(replyObj, g_mid_parcel_set_pos, orig_pos);
        if (env->ExceptionCheck()) env->ExceptionClear();
    };

    env->CallVoidMethod(replyObj, g_mid_parcel_set_pos, static_cast<jint>(0));
    jint ex_code = env->CallIntMethod(replyObj, g_mid_parcel_read_int);
    if (env->ExceptionCheck() || ex_code != 0) {
        restore_pos();
        return;
    }

    jint has_info = env->CallIntMethod(replyObj, g_mid_parcel_read_int);
    if (env->ExceptionCheck() || has_info == 0) {
        restore_pos();
        return;
    }

    jobject mem_info = env->NewObject(g_cls_memory_info, g_mid_meminfo_ctor);
    if (env->ExceptionCheck() || !mem_info) {
        restore_pos();
        return;
    }

    env->CallVoidMethod(mem_info, g_mid_meminfo_read, replyObj);
    if (env->ExceptionCheck()) {
        env->DeleteLocalRef(mem_info);
        restore_pos();
        return;
    }

    jlong real_total  = env->GetLongField(mem_info, g_fid_meminfo_total);
    jlong real_avail  = env->GetLongField(mem_info, g_fid_meminfo_avail);
    jlong real_thresh = env->GetLongField(mem_info, g_fid_meminfo_thresh);

    uint64_t phys_bytes = static_cast<uint64_t>(g_cfg.vfs.ram_gb) * 1024ULL * 1024ULL * 1024ULL;
    uint64_t target_total = (phys_bytes * 935ULL) / 1000ULL;

    uint64_t target_avail = (target_total * 58ULL) / 100ULL;
    if (real_total > 0 && real_avail >= 0 && real_avail <= real_total) {
        uint64_t real_total_u = static_cast<uint64_t>(real_total);
        uint64_t real_avail_u = static_cast<uint64_t>(real_avail);
        uint64_t real_used_u  = real_total_u - real_avail_u;

        if (target_total > real_total_u && target_total > real_used_u) {
            target_avail = target_total - real_used_u;
            uint64_t min_avail = (target_total * 38ULL) / 100ULL;
            uint64_t max_avail = (target_total * 78ULL) / 100ULL;
            if (target_avail < min_avail) target_avail = min_avail;
            if (target_avail > max_avail) target_avail = max_avail;
        } else {
            double avail_ratio = static_cast<double>(real_avail_u) / static_cast<double>(real_total_u);
            if (avail_ratio < 0.20) avail_ratio = 0.20;
            if (avail_ratio > 0.80) avail_ratio = 0.80;
            target_avail = static_cast<uint64_t>(static_cast<double>(target_total) * avail_ratio);
        }
    }

    uint64_t target_thresh = target_total / 16ULL;
    if (real_total > 0 && real_thresh > 0 && real_thresh < real_total) {
        double t_ratio = static_cast<double>(real_thresh) / static_cast<double>(real_total);
        if (t_ratio < 0.02) t_ratio = 0.02;
        if (t_ratio > 0.20) t_ratio = 0.20;
        target_thresh = static_cast<uint64_t>(static_cast<double>(target_total) * t_ratio);
    }

    env->SetLongField(mem_info, g_fid_meminfo_total, static_cast<jlong>(target_total));
    env->SetLongField(mem_info, g_fid_meminfo_avail, static_cast<jlong>(target_avail));
    env->SetLongField(mem_info, g_fid_meminfo_thresh, static_cast<jlong>(target_thresh));
    if (g_fid_meminfo_low) {
        env->SetBooleanField(mem_info, g_fid_meminfo_low,
                             target_avail <= target_thresh ? JNI_TRUE : JNI_FALSE);
    }
    if (g_fid_meminfo_advertised) {
        env->SetLongField(mem_info, g_fid_meminfo_advertised, static_cast<jlong>(phys_bytes));
    }

    // 先在独立暂存 Parcel 中重序列化，确认无异常后再原子替换 replyObj（失败零破坏）
    jobject tmp_parcel = env->CallStaticObjectMethod(g_cls_parcel, g_mid_parcel_obtain);
    if (env->ExceptionCheck() || !tmp_parcel) {
        env->DeleteLocalRef(mem_info);
        restore_pos();
        return;
    }

    bool committed = false;
    env->CallVoidMethod(tmp_parcel, g_mid_parcel_write_no_ex);
    env->CallVoidMethod(tmp_parcel, g_mid_parcel_write_int, static_cast<jint>(1));
    env->CallVoidMethod(mem_info, g_mid_meminfo_write, tmp_parcel, static_cast<jint>(1));
    jint tmp_sz = env->CallIntMethod(tmp_parcel, g_mid_parcel_data_size);

    if (!env->ExceptionCheck() && tmp_sz > 0) {
        env->CallVoidMethod(replyObj, g_mid_parcel_set_size, static_cast<jint>(0));
        env->CallVoidMethod(replyObj, g_mid_parcel_set_pos, static_cast<jint>(0));
        env->CallVoidMethod(replyObj, g_mid_parcel_append_from, tmp_parcel, static_cast<jint>(0), tmp_sz);
        env->CallVoidMethod(replyObj, g_mid_parcel_set_pos, static_cast<jint>(0));
        if (!env->ExceptionCheck()) {
            committed = true;
        } else {
            env->ExceptionClear();
        }
    } else {
        restore_pos();
    }

    env->CallVoidMethod(tmp_parcel, g_mid_parcel_recycle);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(tmp_parcel);
    env->DeleteLocalRef(mem_info);

    if (committed && __builtin_expect(g_cfg.probe.enabled, 0)) {
        emit_probe("AM_MEMINFO", "ActivityManager.getMemoryInfo",
                   std::to_string(g_cfg.vfs.ram_gb) + "GB (avail=" +
                       std::to_string(target_avail / (1024ULL * 1024ULL)) + "MB)");
    }
}

// ============================================================================
// Route 2: IPackageManager.hasSystemFeature(String name, int version)
// 严格仅服务用户显式开启的 HDR 伪装，绝不因 GPU 模式擅自伪造任何 OpenGL/Vulkan 系统特性
// ============================================================================
bool should_override_pm_feature(const std::string &feat, jint /*ver*/) noexcept {
    return (g_cfg.build.enabled || g_cfg.gl.enabled) &&
           g_cfg.gl.enable_hdr_spoof &&
           feat == "android.hardware.display.hdr";
}

void handle_pm_has_system_feature_reply(JNIEnv *env, jobject dataObj, jobject replyObj) {
    if (!dataObj || !replyObj || !g_jstr_ipm_desc || !g_mid_parcel_enforce_iface ||
        !g_mid_parcel_read_str || !g_mid_parcel_obtain || !g_mid_parcel_recycle ||
        !g_mid_parcel_data_size || !g_mid_parcel_append_from) {
        return;
    }

    jint orig_data_pos = env->CallIntMethod(dataObj, g_mid_parcel_data_pos);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return;
    }

    std::string feat_name;
    jint feat_ver = 0;
    bool parsed_req = false;

    env->CallVoidMethod(dataObj, g_mid_parcel_set_pos, static_cast<jint>(0));
    env->CallVoidMethod(dataObj, g_mid_parcel_enforce_iface, g_jstr_ipm_desc);
    if (!env->ExceptionCheck()) {
        auto feat_obj = static_cast<jstring>(env->CallObjectMethod(dataObj, g_mid_parcel_read_str));
        if (!env->ExceptionCheck() && feat_obj) {
            const char *cstr = env->GetStringUTFChars(feat_obj, nullptr);
            if (cstr) {
                feat_name = cstr;
                env->ReleaseStringUTFChars(feat_obj, cstr);
            }
            env->DeleteLocalRef(feat_obj);
            feat_ver = env->CallIntMethod(dataObj, g_mid_parcel_read_int);
            if (!env->ExceptionCheck() && !feat_name.empty()) {
                parsed_req = true;
            }
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->CallVoidMethod(dataObj, g_mid_parcel_set_pos, orig_data_pos);
    if (env->ExceptionCheck()) env->ExceptionClear();

    if (!parsed_req || !should_override_pm_feature(feat_name, feat_ver)) {
        return;
    }

    jint orig_reply_pos = env->CallIntMethod(replyObj, g_mid_parcel_data_pos);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return;
    }
    auto restore_reply = [&]() {
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->CallVoidMethod(replyObj, g_mid_parcel_set_pos, orig_reply_pos);
        if (env->ExceptionCheck()) env->ExceptionClear();
    };

    env->CallVoidMethod(replyObj, g_mid_parcel_set_pos, static_cast<jint>(0));
    jint ex_code = env->CallIntMethod(replyObj, g_mid_parcel_read_int);
    if (env->ExceptionCheck() || ex_code != 0) {
        restore_reply();
        return;
    }

    jint cur_bool = env->CallIntMethod(replyObj, g_mid_parcel_read_int);
    if (env->ExceptionCheck() || cur_bool != 0) {
        restore_reply();
        return;
    }

    jobject tmp_parcel = env->CallStaticObjectMethod(g_cls_parcel, g_mid_parcel_obtain);
    if (env->ExceptionCheck() || !tmp_parcel) {
        restore_reply();
        return;
    }

    bool committed = false;
    env->CallVoidMethod(tmp_parcel, g_mid_parcel_write_no_ex);
    env->CallVoidMethod(tmp_parcel, g_mid_parcel_write_int, static_cast<jint>(1));
    jint tmp_sz = env->CallIntMethod(tmp_parcel, g_mid_parcel_data_size);

    if (!env->ExceptionCheck() && tmp_sz > 0) {
        env->CallVoidMethod(replyObj, g_mid_parcel_set_size, static_cast<jint>(0));
        env->CallVoidMethod(replyObj, g_mid_parcel_set_pos, static_cast<jint>(0));
        env->CallVoidMethod(replyObj, g_mid_parcel_append_from, tmp_parcel, static_cast<jint>(0), tmp_sz);
        env->CallVoidMethod(replyObj, g_mid_parcel_set_pos, static_cast<jint>(0));
        if (!env->ExceptionCheck()) {
            committed = true;
        } else {
            env->ExceptionClear();
        }
    } else {
        restore_reply();
    }

    env->CallVoidMethod(tmp_parcel, g_mid_parcel_recycle);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(tmp_parcel);

    if (committed && __builtin_expect(g_cfg.probe.enabled, 0)) {
        emit_probe("PM_FEATURE", feat_name, "true (ver=" + std::to_string(feat_ver) + ")");
    }
}

// ============================================================================
// Route 3: IDisplayManager.getDisplayInfo(int displayId)
// 从 Binder 返回源头持久改写刷新率与 HDR，抗转屏 / 折叠展开 / LTPO 缓存失效
// ============================================================================
void handle_dm_get_display_info_reply(JNIEnv *env, jobject replyObj) {
    if (!g_obj_di_creator || !g_mid_creator_from_parcel || !g_mid_di_write ||
        !g_mid_parcel_obtain || !g_mid_parcel_recycle || !g_mid_parcel_data_size ||
        !g_mid_parcel_append_from || !replyObj) {
        return;
    }

    jint orig_pos = env->CallIntMethod(replyObj, g_mid_parcel_data_pos);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return;
    }
    auto restore_pos = [&]() {
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->CallVoidMethod(replyObj, g_mid_parcel_set_pos, orig_pos);
        if (env->ExceptionCheck()) env->ExceptionClear();
    };

    env->CallVoidMethod(replyObj, g_mid_parcel_set_pos, static_cast<jint>(0));
    jint ex_code = env->CallIntMethod(replyObj, g_mid_parcel_read_int);
    if (env->ExceptionCheck() || ex_code != 0) {
        restore_pos();
        return;
    }

    jint has_info = env->CallIntMethod(replyObj, g_mid_parcel_read_int);
    if (env->ExceptionCheck() || has_info == 0) {
        restore_pos();
        return;
    }

    jobject di = env->CallObjectMethod(g_obj_di_creator, g_mid_creator_from_parcel, replyObj);
    if (env->ExceptionCheck() || !di) {
        restore_pos();
        return;
    }

    bool fps_patched = false;
    bool hdr_patched = false;
    if (!patch_display_info_object(env, di, &fps_patched, &hdr_patched)) {
        env->DeleteLocalRef(di);
        restore_pos();
        return;
    }

    jobject tmp_parcel = env->CallStaticObjectMethod(g_cls_parcel, g_mid_parcel_obtain);
    if (env->ExceptionCheck() || !tmp_parcel) {
        env->DeleteLocalRef(di);
        restore_pos();
        return;
    }

    bool committed = false;
    env->CallVoidMethod(tmp_parcel, g_mid_parcel_write_no_ex);
    env->CallVoidMethod(tmp_parcel, g_mid_parcel_write_int, static_cast<jint>(1));
    env->CallVoidMethod(di, g_mid_di_write, tmp_parcel, static_cast<jint>(1));
    jint tmp_sz = env->CallIntMethod(tmp_parcel, g_mid_parcel_data_size);

    if (!env->ExceptionCheck() && tmp_sz > 0) {
        env->CallVoidMethod(replyObj, g_mid_parcel_set_size, static_cast<jint>(0));
        env->CallVoidMethod(replyObj, g_mid_parcel_set_pos, static_cast<jint>(0));
        env->CallVoidMethod(replyObj, g_mid_parcel_append_from, tmp_parcel, static_cast<jint>(0), tmp_sz);
        env->CallVoidMethod(replyObj, g_mid_parcel_set_pos, static_cast<jint>(0));
        if (!env->ExceptionCheck()) {
            committed = true;
        } else {
            env->ExceptionClear();
        }
    } else {
        restore_pos();
    }

    env->CallVoidMethod(tmp_parcel, g_mid_parcel_recycle);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(tmp_parcel);
    env->DeleteLocalRef(di);

    if (committed) {
        g_fps_spoof_applied.store(true, std::memory_order_release);
        uint32_t hit_no = g_dm_probe_hits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (__builtin_expect(g_cfg.probe.enabled && hit_no <= 6, 0)) {
            if (fps_patched) {
                emit_probe("DISPLAY_FPS", "IDisplayManager.getDisplayInfo",
                           std::to_string(g_cfg.gl.max_refresh_rate) + "Hz (binder#" + std::to_string(hit_no) + ")");
            }
            if (hdr_patched) {
                emit_probe("DISPLAY_HDR", "IDisplayManager.getDisplayInfo",
                           "DV/HDR10/HLG/HDR10+ (binder#" + std::to_string(hit_no) + ")");
            }
        }
    }
}

jboolean hook_BinderProxy_transactNative(
    JNIEnv *env, jobject thiz, jint code, jobject dataObj, jobject replyObj, jint flags) {
    if (!orig_BinderProxy_transactNative) return JNI_FALSE;
    jboolean ok = orig_BinderProxy_transactNative(env, thiz, code, dataObj, replyObj, flags);

    if (__builtin_expect(!ok || !env || !thiz || !replyObj, 0)) {
        return ok;
    }

    const bool hit_am = (g_tx_get_memory_info > 0 && code == g_tx_get_memory_info && needs_am_mem_binder_route());
    const bool hit_pm = (g_tx_has_system_feature > 0 && code == g_tx_has_system_feature && needs_pm_feature_binder_route());
    const bool hit_dm = (g_tx_get_display_info > 0 && code == g_tx_get_display_info && needs_display_binder_route());
    if (__builtin_expect(!hit_am && !hit_pm && !hit_dm, 1)) {
        return ok;
    }

    ScopedHookGuard guard;
    if (!guard || env->ExceptionCheck()) return ok;

    std::string desc = get_binder_proxy_desc(env, thiz);
    if (desc.empty()) return ok;

    if (hit_am && desc == "android.app.IActivityManager") {
        handle_am_get_memory_info_reply(env, replyObj);
        return ok;
    }
    if (hit_pm && desc == "android.content.pm.IPackageManager") {
        handle_pm_has_system_feature_reply(env, dataObj, replyObj);
        return ok;
    }
    if (hit_dm && desc == "android.hardware.display.IDisplayManager") {
        handle_dm_get_display_info_reply(env, replyObj);
        return ok;
    }
    return ok;
}

jint resolve_stub_tx_code(JNIEnv *env, const char *stub_cls_name, const char *field_name) {
    jclass stub_cls = env->FindClass(stub_cls_name);
    if (env->ExceptionCheck() || !stub_cls) {
        env->ExceptionClear();
        return -1;
    }
    jfieldID fid = env->GetStaticFieldID(stub_cls, field_name, "I");
    if (env->ExceptionCheck() || !fid) {
        env->ExceptionClear();
        env->DeleteLocalRef(stub_cls);
        return -1;
    }
    jint code = env->GetStaticIntField(stub_cls, fid);
    env->DeleteLocalRef(stub_cls);
    if (env->ExceptionCheck() || code <= 0) {
        env->ExceptionClear();
        return -1;
    }
    return code;
}

bool init_binder_common_refs(JNIEnv *env) {
    if (g_cls_parcel && g_cls_binder_proxy) return true;

    jclass p_local  = env->FindClass("android/os/Parcel");
    jclass bp_local = env->FindClass("android/os/BinderProxy");
    if (env->ExceptionCheck() || !p_local || !bp_local) {
        env->ExceptionClear();
        if (p_local) env->DeleteLocalRef(p_local);
        if (bp_local) env->DeleteLocalRef(bp_local);
        return false;
    }

    g_cls_parcel       = static_cast<jclass>(env->NewGlobalRef(p_local));
    g_cls_binder_proxy = static_cast<jclass>(env->NewGlobalRef(bp_local));
    env->DeleteLocalRef(p_local);
    env->DeleteLocalRef(bp_local);
    if (!g_cls_parcel || !g_cls_binder_proxy) {
        cleanup_common_refs(env);
        return false;
    }

    g_mid_parcel_obtain        = env->GetStaticMethodID(g_cls_parcel, "obtain", "()Landroid/os/Parcel;");
    g_mid_parcel_recycle       = env->GetMethodID(g_cls_parcel, "recycle", "()V");
    g_mid_parcel_data_pos      = env->GetMethodID(g_cls_parcel, "dataPosition", "()I");
    g_mid_parcel_data_size     = env->GetMethodID(g_cls_parcel, "dataSize", "()I");
    g_mid_parcel_set_pos       = env->GetMethodID(g_cls_parcel, "setDataPosition", "(I)V");
    g_mid_parcel_set_size      = env->GetMethodID(g_cls_parcel, "setDataSize", "(I)V");
    g_mid_parcel_append_from   = env->GetMethodID(g_cls_parcel, "appendFrom", "(Landroid/os/Parcel;II)V");
    g_mid_parcel_read_int      = env->GetMethodID(g_cls_parcel, "readInt", "()I");
    g_mid_parcel_read_str      = env->GetMethodID(g_cls_parcel, "readString", "()Ljava/lang/String;");
    g_mid_parcel_enforce_iface = env->GetMethodID(g_cls_parcel, "enforceInterface", "(Ljava/lang/String;)V");
    g_mid_parcel_write_no_ex   = env->GetMethodID(g_cls_parcel, "writeNoException", "()V");
    g_mid_parcel_write_int     = env->GetMethodID(g_cls_parcel, "writeInt", "(I)V");
    g_mid_bp_get_desc          = env->GetMethodID(g_cls_binder_proxy, "getInterfaceDescriptor", "()Ljava/lang/String;");

    if (env->ExceptionCheck() ||
        !g_mid_parcel_obtain || !g_mid_parcel_recycle ||
        !g_mid_parcel_data_pos || !g_mid_parcel_data_size ||
        !g_mid_parcel_set_pos || !g_mid_parcel_set_size || !g_mid_parcel_append_from ||
        !g_mid_parcel_read_int || !g_mid_parcel_write_no_ex || !g_mid_parcel_write_int ||
        !g_mid_bp_get_desc) {
        env->ExceptionClear();
        cleanup_common_refs(env);
        return false;
    }
    return true;
}

bool init_am_meminfo_route(JNIEnv *env) {
    jint tx_code = resolve_stub_tx_code(env, "android/app/IActivityManager$Stub", "TRANSACTION_getMemoryInfo");
    if (tx_code <= 0) return false;

    jclass mi_local = env->FindClass("android/app/ActivityManager$MemoryInfo");
    if (env->ExceptionCheck() || !mi_local) {
        env->ExceptionClear();
        return false;
    }
    g_cls_memory_info = static_cast<jclass>(env->NewGlobalRef(mi_local));
    env->DeleteLocalRef(mi_local);
    if (!g_cls_memory_info) return false;

    g_mid_meminfo_ctor   = env->GetMethodID(g_cls_memory_info, "<init>", "()V");
    g_mid_meminfo_read   = env->GetMethodID(g_cls_memory_info, "readFromParcel", "(Landroid/os/Parcel;)V");
    g_mid_meminfo_write  = env->GetMethodID(g_cls_memory_info, "writeToParcel", "(Landroid/os/Parcel;I)V");
    g_fid_meminfo_avail  = env->GetFieldID(g_cls_memory_info, "availMem", "J");
    g_fid_meminfo_total  = env->GetFieldID(g_cls_memory_info, "totalMem", "J");
    g_fid_meminfo_thresh = env->GetFieldID(g_cls_memory_info, "threshold", "J");
    g_fid_meminfo_low    = env->GetFieldID(g_cls_memory_info, "lowMemory", "Z");
    if (env->ExceptionCheck() ||
        !g_mid_meminfo_ctor || !g_mid_meminfo_read || !g_mid_meminfo_write ||
        !g_fid_meminfo_avail || !g_fid_meminfo_total || !g_fid_meminfo_thresh) {
        env->ExceptionClear();
        cleanup_am_refs(env);
        return false;
    }

    g_fid_meminfo_advertised = env->GetFieldID(g_cls_memory_info, "advertisedMem", "J");
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        g_fid_meminfo_advertised = nullptr;
    }

    g_tx_get_memory_info = tx_code;
    return true;
}

bool init_pm_feature_route(JNIEnv *env) {
    if (!g_mid_parcel_enforce_iface || !g_mid_parcel_read_str) return false;
    jint tx_code = resolve_stub_tx_code(env, "android/content/pm/IPackageManager$Stub", "TRANSACTION_hasSystemFeature");
    if (tx_code <= 0) return false;

    if (!g_jstr_ipm_desc) {
        jstring local_s = env->NewStringUTF("android.content.pm.IPackageManager");
        if (env->ExceptionCheck() || !local_s) {
            env->ExceptionClear();
            return false;
        }
        g_jstr_ipm_desc = static_cast<jstring>(env->NewGlobalRef(local_s));
        env->DeleteLocalRef(local_s);
        if (!g_jstr_ipm_desc) return false;
    }

    g_tx_has_system_feature = tx_code;
    return true;
}

bool init_dm_display_info_route(JNIEnv *env) {
    jint tx_code = resolve_stub_tx_code(
        env, "android/hardware/display/IDisplayManager$Stub", "TRANSACTION_getDisplayInfo");
    if (tx_code <= 0) return false;

    jclass di_local = env->FindClass("android/view/DisplayInfo");
    if (env->ExceptionCheck() || !di_local) {
        env->ExceptionClear();
        return false;
    }
    g_cls_display_info = static_cast<jclass>(env->NewGlobalRef(di_local));
    env->DeleteLocalRef(di_local);
    if (!g_cls_display_info) return false;

    jfieldID creator_fid = env->GetStaticFieldID(
        g_cls_display_info, "CREATOR", "Landroid/os/Parcelable$Creator;");
    if (env->ExceptionCheck() || !creator_fid) {
        env->ExceptionClear();
        cleanup_dm_refs(env);
        return false;
    }
    jobject creator_local = env->GetStaticObjectField(g_cls_display_info, creator_fid);
    if (env->ExceptionCheck() || !creator_local) {
        env->ExceptionClear();
        cleanup_dm_refs(env);
        return false;
    }
    g_obj_di_creator = env->NewGlobalRef(creator_local);
    env->DeleteLocalRef(creator_local);
    if (!g_obj_di_creator) {
        cleanup_dm_refs(env);
        return false;
    }

    jclass creator_cls = env->FindClass("android/os/Parcelable$Creator");
    if (env->ExceptionCheck() || !creator_cls) {
        env->ExceptionClear();
        cleanup_dm_refs(env);
        return false;
    }
    g_mid_creator_from_parcel = env->GetMethodID(
        creator_cls, "createFromParcel", "(Landroid/os/Parcel;)Ljava/lang/Object;");
    env->DeleteLocalRef(creator_cls);
    g_mid_di_write = env->GetMethodID(g_cls_display_info, "writeToParcel", "(Landroid/os/Parcel;I)V");

    if (env->ExceptionCheck() || !g_mid_creator_from_parcel || !g_mid_di_write) {
        env->ExceptionClear();
        cleanup_dm_refs(env);
        return false;
    }

    g_tx_get_display_info = tx_code;
    return true;
}

} // namespace

bool needs_am_mem_binder_route() noexcept {
    return g_cfg.vfs.is_file_engine_active() && g_cfg.vfs.enable_mem && g_cfg.vfs.ram_gb > 0;
}

bool needs_pm_feature_binder_route() noexcept {
    return (g_cfg.build.enabled || g_cfg.gl.enabled) && g_cfg.gl.enable_hdr_spoof;
}

bool needs_display_binder_route() noexcept {
    return (g_cfg.build.enabled || g_cfg.gl.enabled) &&
           (g_cfg.gl.max_refresh_rate >= 90 || g_cfg.gl.enable_hdr_spoof);
}

bool needs_binder_tx_router() noexcept {
    return needs_am_mem_binder_route() ||
           needs_pm_feature_binder_route() ||
           needs_display_binder_route();
}

bool install_binder_tx_router(zygisk::Api *api, JNIEnv *env) {
    if (!api || !env || !needs_binder_tx_router()) return false;
    if (g_binder_router_hooked.load(std::memory_order_acquire)) return true;

    TraceSpan binder_span(TraceDomain::BINDER, "install_binder_router", "BinderProxy.transactNative", true);

    if (!init_binder_common_refs(env)) {
        binder_span.fail(0, "init_common_refs_failed");
        return false;
    }

    bool am_ready = needs_am_mem_binder_route() && init_am_meminfo_route(env);
    bool pm_ready = needs_pm_feature_binder_route() && init_pm_feature_route(env);
    bool dm_ready = needs_display_binder_route() && init_dm_display_info_route(env);
    if (!am_ready && !pm_ready && !dm_ready) {
        cleanup_common_refs(env);
        binder_span.fail(0, "no_binder_routes_initialized");
        return false;
    }

    JNINativeMethod method = {
        "transactNative",
        "(ILandroid/os/Parcel;Landroid/os/Parcel;I)Z",
        reinterpret_cast<void *>(&hook_BinderProxy_transactNative),
    };
    api->hookJniNativeMethods(env, "android/os/BinderProxy", &method, 1);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        cleanup_am_refs(env);
        cleanup_pm_refs(env);
        cleanup_dm_refs(env);
        cleanup_common_refs(env);
        binder_span.fail(0, "hookJniNativeMethods_exception");
        return false;
    }

    if (method.fnPtr != nullptr &&
        method.fnPtr != reinterpret_cast<void *>(&hook_BinderProxy_transactNative)) {
        orig_BinderProxy_transactNative = reinterpret_cast<PFN_BinderProxy_transactNative>(method.fnPtr);
        g_binder_router_hooked.store(true, std::memory_order_release);
        if (am_ready) g_binder_mem_hooked.store(true, std::memory_order_release);
        if (pm_ready) g_binder_pm_hooked.store(true, std::memory_order_release);
        if (dm_ready) g_binder_display_hooked.store(true, std::memory_order_release);

        char jni_diff[112];
        std::snprintf(jni_diff, sizeof(jni_diff), "0x%" PRIxPTR " -> 0x%" PRIxPTR,
                      reinterpret_cast<uintptr_t>(orig_BinderProxy_transactNative),
                      reinterpret_cast<uintptr_t>(&hook_BinderProxy_transactNative));
        blackbox_write_record(
            TraceLevel::DEBUG, TraceDomain::DIFF, TraceKind::DIFF_GOT,
            "jni_hook", "BinderProxy.transactNative", jni_diff, 0, 1);

        std::string summary =
            "am_mem=" + std::string(am_ready ? "1" : "0") +
            "(tx=" + std::to_string(g_tx_get_memory_info) + ")" +
            " pm_feat=" + std::string(pm_ready ? "1" : "0") +
            "(tx=" + std::to_string(g_tx_has_system_feature) + ")" +
            " display=" + std::string(dm_ready ? "1" : "0") +
            "(tx=" + std::to_string(g_tx_get_display_info) + ")";
        binder_span.commit(summary.c_str(), 1);
        emit_probe("BINDER_ROUTER", "BinderProxy.transactNative", summary);
        return true;
    }

    cleanup_am_refs(env);
    cleanup_pm_refs(env);
    cleanup_dm_refs(env);
    cleanup_common_refs(env);
    binder_span.fail(0, "hookJniNativeMethods_no_orig");
    return false;
}

} // namespace mirage
