// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#pragma once

#include <atomic>
#include <jni.h>

namespace mirage {

extern JavaVM *g_jvm;
extern std::atomic<bool> g_post_specialized;
extern std::atomic<bool> g_fps_spoof_applied;

// 原地改写 android.view.DisplayInfo 对象的刷新率模式与 HDR 能力（供 BinderTxRouter 与缓存兜底共用）
bool patch_display_info_object(
    JNIEnv *env,
    jobject di,
    bool *out_fps_patched,
    bool *out_hdr_patched);

void try_lazy_spoof_display_modes();
void reflect_java_build_fields(JNIEnv *env);

} // namespace mirage
