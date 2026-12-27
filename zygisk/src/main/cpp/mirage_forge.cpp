// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

#include <cstdint>
#include <cstdio>
#include <sched.h>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#include "zygisk.hpp"
#include "companion/companion_handler.hpp"
#include "core/blackbox.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"
#include "core/process_scope.hpp"
#include "graphics/gles_hook.hpp"
#include "graphics/opencl_hook.hpp"
#include "graphics/vulkan_hook.hpp"
#include "java/binder_tx_router.hpp"
#include "java/jvm_art.hpp"
#include "linker/elf_got_patcher.hpp"
#include "linker/linker_plt.hpp"
#include "prop/bionic_prop.hpp"
#include "prop/cow_prop.hpp"
#include "vfs/cpu_topology.hpp"
#include "vfs/mount_ns.hpp"
#include "vfs/vfs_common.hpp"

using zygisk::Api;
using zygisk::AppSpecializeArgs;
using zygisk::ServerSpecializeArgs;
using namespace mirage;

namespace {

constexpr uint32_t kMaxConfigEntries = 4096;

std::string compute_residence_blockers() {
    std::string out;
    auto add = [&](const char *tag) {
        if (!out.empty()) out.push_back(',');
        out += tag;
    };
    if (needs_prop_override_plt_hooks()) add("PROP_HOOK");
    if (g_cfg.gl.has_any_graphics_spoof()) add("GL_HOOK");
    if (needs_vfs_syscall_plt()) add("VFS_SYSCALL");
    if (needs_legacy_vfs_file_plt()) add("VFS_FILE_PLT");
    if (needs_am_mem_binder_route()) add("BINDER_MEM");
    if (needs_pm_feature_binder_route()) add("BINDER_PM");
    if (needs_display_binder_route()) add("BINDER_DISPLAY");
    if (g_cfg.probe.enabled) add("PROBE");
    return out.empty() ? "NONE" : out;
}

void append_diag(std::string &dst, const std::string &part) {
    if (part.empty()) return;
    if (!dst.empty()) dst.push_back('|');
    dst += part;
}

bool is_cow_noop_patch_only_ok(const NativePropSpoofStats &st) noexcept {
    return st.verified_ok == 0 &&
           st.remapped_vmas == 0 &&
           st.skipped_props == 0 &&
           st.patch_only_skipped > 0;
}

} // namespace

class MirageForgeModule : public zygisk::ModuleBase {
public:
    void onLoad(Api *api, JNIEnv *env) override {
        this->api = api;
        this->env = env;
        g_zygisk_api = api;
        if (env) {
            env->GetJavaVM(&g_jvm);
        }
    }

    void preAppSpecialize(AppSpecializeArgs *args) override {
        if (!args || !args->nice_name) {
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        if (!is_eligible_app_uid(static_cast<int32_t>(args->uid))) {
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        const char *raw_pkg = env->GetStringUTFChars(args->nice_name, nullptr);
        if (!raw_pkg) {
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        std::string full_proc_name(raw_pkg);
        env->ReleaseStringUTFChars(args->nice_name, raw_pkg);

        std::string pkg_name = full_proc_name;
        size_t colon = pkg_name.find(':');
        if (colon != std::string::npos) {
            pkg_name = pkg_name.substr(0, colon);
        }

        g_session_start_mono_ms = flight_monotonic_ms();

        int fd = api->connectCompanion();
        if (fd < 0) {
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        int32_t app_pid = static_cast<int32_t>(getpid());
        int32_t app_uid = static_cast<int32_t>(args->uid);
        if (!write_str(fd, pkg_name) ||
            !write_str(fd, full_proc_name) ||
            !write_full(fd, &app_pid, sizeof(app_pid)) ||
            !write_full(fd, &app_uid, sizeof(app_uid))) {
            close(fd);
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        uint8_t hit = 0;
        if (!read_full(fd, &hit, sizeof(hit)) || !hit) {
            close(fd);
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        g_cfg.pkg_name = pkg_name;
        proc_name_ = full_proc_name;
        g_cfg.module_version = read_str(fd);

        uint32_t entry_count = 0;
        if (!read_full(fd, &entry_count, sizeof(entry_count)) ||
            entry_count == 0 ||
            entry_count > kMaxConfigEntries) {
            close(fd);
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        std::vector<std::pair<std::string, std::string>> raw_kvs;
        raw_kvs.reserve(entry_count);
        for (uint32_t i = 0; i < entry_count; ++i) {
            std::string k = read_str(fd);
            std::string v = read_str(fd);
            if (!k.empty() && !v.empty()) {
                raw_kvs.emplace_back(std::move(k), std::move(v));
            }
        }

        // Phase 1 最开头：读取 Companion 分配的 sid 与起始时间，由本进程 (zygote 域) 创建匿名 256KB memfd，
        // 经 SCM_RIGHTS 移交 Root Companion 后立刻关闭本地 fd（零 FD 暴露 + 零跨主体 SELinux mmap 拦截）
        std::string sid = read_str(fd);
        int64_t start_epoch_ms = 0;
        if (!read_full(fd, &start_epoch_ms, sizeof(start_epoch_ms))) {
            close(fd);
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        uint8_t bb_fail_stage = 0;
        int32_t bb_errno = 0;
        int bb_fd = -1;
        if (!sid.empty()) {
            bb_fd = blackbox_create_and_attach(
                sid, app_pid, app_uid, pkg_name, full_proc_name, g_cfg.module_version,
                start_epoch_ms, g_session_start_mono_ms, &bb_fail_stage, &bb_errno);
        }
        uint8_t bb_mask = (bb_fd >= 0) ? kChanBitBlackbox : 0u;
        send_fds_over_unix(fd, bb_mask, &bb_fd, bb_fd >= 0 ? 1 : 0);
        if (bb_fd >= 0) {
            close(bb_fd);
            bb_fd = -1;
        }

        load_modular_config(raw_kvs);
        for (auto &kv : raw_kvs) {
            volatile_scrub_string(kv.first);
            volatile_scrub_string(kv.second);
        }
        raw_kvs.clear();

        if (!g_cfg.is_any_enabled()) {
            blackbox_mark_finished(true);
            blackbox_detach();
            uint8_t zero = 0;
            write_full(fd, &zero, sizeof(zero)); // has_pre_status = 0
            close(fd);
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        {
            char cfg_detail[112];
            std::snprintf(cfg_detail, sizeof(cfg_detail),
                          "prop=%s vfs=%s cpu=%u(%s) gl=%u(%s) mem=%u probe=%u",
                          prop_mode_to_str(g_cfg.build.prop_mode),
                          vfs_mode_to_str(g_cfg.vfs.vfs_mode),
                          g_cfg.vfs.enable_cpu ? 1u : 0u,
                          cpu_mode_to_str(g_cfg.vfs.cpu_mode),
                          g_cfg.gl.enabled ? 1u : 0u,
                          gpu_mode_to_str(g_cfg.gl.gpu_mode),
                          g_cfg.vfs.enable_mem ? 1u : 0u,
                          g_cfg.probe.enabled ? 1u : 0u);
            blackbox_write_record(
                TraceLevel::INFO, TraceDomain::CONFIG, TraceKind::EVENT,
                "load_config", g_cfg.pkg_name.c_str(), cfg_detail, 0, entry_count);
        }

        if (g_cfg.has_effective_vfs_work() || g_cfg.build.any_prop_enabled()) {
            init_vfs_symbols();
        }
        if (g_cfg.vfs.is_file_engine_active() && g_cfg.vfs.enable_cpu) {
            init_vfs_clusters_lightweight();
        }
        if (g_cfg.build.any_prop_enabled() || g_cfg.probe.enabled) {
            init_bionic_prop_symbols();
        }
        if (g_cfg.build.any_prop_enabled()) {
            prepare_bionic_prop_map_defaults();
        }
        if (g_cfg.gl.enabled) {
            if (g_cfg.gl.has_any_gles())   init_gles_symbols();
            if (g_cfg.gl.has_any_vulkan()) init_vulkan_symbols();
            if (g_cfg.gl.has_any_opencl()) init_opencl_symbols();
        }

        const bool want_prop_ns = (g_cfg.build.any_prop_enabled() &&
                                   g_cfg.build.prop_mode == PropSpoofMode::MOUNT_NS &&
                                   !g_cfg.build.prop_map.empty());
        const bool want_vfs_ns  = (g_cfg.has_effective_vfs_work() &&
                                   g_cfg.vfs.is_mount_ns_active());
        const bool want_post_ns = want_prop_ns || want_vfs_ns;

        // 1. 保留轻量 unshare(CLONE_NEWNS) 兜底（经 mf_unshare 自动记入黑匣子）
        if (want_post_ns && getppid() > 1) {
            mf_unshare(CLONE_NEWNS, "pre_app_newns");
        }

        // 2. 属性引擎执行：MountNS 统一延后至 postAppSpecialize；COW / Hook 在此立即生效
        final_prop_verified_ = 0;
        final_prop_inserted_ = 0;
        status_diag_.clear();
        if (bb_fail_stage != 0) {
            append_diag(status_diag_,
                        "bb_fail=" + std::to_string(bb_fail_stage) + ":" + std::to_string(bb_errno));
        }

        if (g_cfg.build.any_prop_enabled() && !g_cfg.build.prop_map.empty()) {
            g_cfg.build.effective_prop_mode = g_cfg.build.prop_mode;
            if (!want_prop_ns) {
                run_cow_or_hook_prop_engine();
            }
        }

        // 3. 判断是否需要进入 postAppSpecialize，并请求统一 Phase2 同步通道与按需探针通道
        bool will_hook_binder = needs_binder_tx_router();
        bool pre_resident = needs_any_plt_hooks() || will_hook_binder;
        bool will_enter_post = want_post_ns ||
                               needs_any_plt_hooks() ||
                               will_hook_binder ||
                               g_cfg.build.has_java_build_reflection() ||
                               (g_cfg.gl.enabled && g_cfg.gl.has_any_gles()) ||
                               g_cfg.probe.enabled;

        if (!will_enter_post) {
            blackbox_write_record(
                TraceLevel::OK, TraceDomain::VERDICT, TraceKind::EVENT,
                "pre_verdict", proc_name_.c_str(), "ZERO_RESIDENCE_PRE", 0, 1);
            blackbox_mark_finished(true);
            blackbox_detach();
        }

        uint8_t has_pre_status = 1;
        uint8_t req_chan_mask = (will_enter_post ? kChanBitVfs : 0u) |
                                (g_cfg.probe.enabled ? kChanBitLog : 0u);
        uint8_t pre_zero_res = pre_resident ? 0 : 1;
        uint32_t pre_dt_ms = flight_elapsed_ms();
        std::string pre_blockers = compute_residence_blockers();

        std::string prop_req_str = g_cfg.build.any_prop_enabled()
                                       ? prop_mode_to_str(g_cfg.build.prop_mode)
                                       : "off";
        std::string prop_eff_str = !g_cfg.build.any_prop_enabled()
                                       ? "off"
                                       : (want_prop_ns ? "pending" : prop_mode_to_str(g_cfg.build.effective_prop_mode));

        write_full(fd, &has_pre_status, sizeof(has_pre_status));
        write_full(fd, &req_chan_mask, sizeof(req_chan_mask));
        write_str(fd, prop_req_str);
        write_str(fd, prop_eff_str);
        write_full(fd, &final_prop_verified_, sizeof(final_prop_verified_));
        write_full(fd, &final_prop_inserted_, sizeof(final_prop_inserted_));
        write_full(fd, &pre_zero_res, sizeof(pre_zero_res));
        write_full(fd, &pre_dt_ms, sizeof(pre_dt_ms));
        write_str(fd, pre_blockers);
        write_str(fd, status_diag_);

        uint8_t granted_mask = 0;
        int rx_fds[4] = {-1, -1, -1, -1};
        int rx_cnt = recv_fds_over_unix(fd, &granted_mask, rx_fds, 4);

        close(fd);

        int idx = 0;
        if (rx_cnt > 0 && (granted_mask & kChanBitVfs) && idx < rx_cnt && rx_fds[idx] >= 0) {
            phase2_ns_fd_ = rx_fds[idx++];
            api->exemptFd(phase2_ns_fd_);
        }
        if (rx_cnt > 0 && (granted_mask & kChanBitLog) && idx < rx_cnt && rx_fds[idx] >= 0) {
            g_probe_log_fd = rx_fds[idx++];
            api->exemptFd(g_probe_log_fd);
        }
        for (; idx < rx_cnt; ++idx) {
            if (rx_fds[idx] >= 0) close(rx_fds[idx]);
        }

        // 已彻底下线进程内信号处理器：崩溃分析统一由黑匣子 in_flight_op 与进程外 Daemon 尸检完成
        g_cfg.active = true;
        publish_modular_config_fence();
        pending_post_ns_ = want_post_ns;
        pending_prop_ns_ = want_prop_ns;

        if (pending_post_ns_) {
            return;
        }

        need_resident_hooks_ = pre_resident;
        if (needs_any_plt_hooks()) {
            init_linker_symbols();
            scan_and_commit_plt_hooks();
        } else if (!will_enter_post) {
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
        }
    }

    void postAppSpecialize(const AppSpecializeArgs *) override {
        if (!g_cfg.active) return;
        g_post_specialized.store(true, std::memory_order_release);

        bool will_hook_binder = needs_binder_tx_router();
        MountNsExecSummary ns_sum{};

        // 1. 统一 MountNS（KernelSU / Zygisk Next unmount 结束后同步挂载属性区 + VFS 节点）
        if (pending_post_ns_) {
            TraceSpan ns_span(TraceDomain::MOUNT_NS, "unified_mount_ns", "/proc+/sys+/prop", true);

            if (phase2_ns_fd_ >= 0) {
                ns_sum = request_unified_mount_ns_in_post_specialize(phase2_ns_fd_);
                append_diag(status_diag_, ns_sum.diag);
            } else {
                ns_sum.diag = "missing_ns_socketpair";
                append_diag(status_diag_, ns_sum.diag);
            }

            // 严禁跨引擎静默回退：属性 MountNS 失败直接 Fail-Closed 记硬错，绝不回退 COW / Hook
            bool prop_ns_ok = true;
            if (pending_prop_ns_) {
                prop_ns_ok = (ns_sum.prop_verified > 0) ||
                             (ns_sum.prop_requested == 0 && ns_sum.prop_patch_only_skipped > 0);
                if (prop_ns_ok) {
                    g_cfg.build.effective_prop_mode = PropSpoofMode::MOUNT_NS;
                    final_prop_verified_ = ns_sum.prop_verified;
                    final_prop_inserted_ = ns_sum.prop_inserted;
                } else {
                    g_cfg.build.effective_prop_mode = PropSpoofMode::OFF;
                    final_prop_verified_ = 0;
                    final_prop_inserted_ = 0;
                    append_diag(status_diag_, "prop_ns_failed_no_fallback");
                    blackbox_write_record(
                        TraceLevel::ERR, TraceDomain::MOUNT_NS, TraceKind::SPAN_FAIL,
                        "prop_mount_ns", "mount_ns_failed", ns_sum.diag.c_str(), 0, -1);
                }
                pending_prop_ns_ = false;
            }

            bool vfs_ns_ok = (ns_sum.vfs_requested == 0) || (ns_sum.vfs_mounted > 0);
            if (prop_ns_ok && vfs_ns_ok) {
                ns_span.commit(ns_sum.diag.c_str(),
                               static_cast<int64_t>(ns_sum.prop_vmas_ok + ns_sum.vfs_mounted));
            } else {
                ns_span.fail(0, ns_sum.diag.c_str());
            }

            publish_modular_config_fence();
            need_resident_hooks_ = needs_any_plt_hooks() || will_hook_binder;
            pending_post_ns_ = false;

            if (needs_any_plt_hooks()) {
                init_linker_symbols();
                scan_and_commit_plt_hooks();
            }
        } else if (phase2_ns_fd_ >= 0) {
            // 无 MountNS 任务但持有 Phase2 同步通道：发送 want_flag=0 跳过挂载直接进入 post_ack
            uint8_t zero = 0;
            write_full(phase2_ns_fd_, &zero, sizeof(zero));
        }

        // 2. Java 层 Build 反射 / 零 GOT 属性探针 / GLES JNI / BinderTxRouter / DisplayInfo
        uint32_t java_build_fields = 0;
        if (g_cfg.build.has_java_build_reflection()) {
            TraceSpan build_span(TraceDomain::JAVA, "reflect_build", "android.os.Build", true);
            java_build_fields = static_cast<uint32_t>(
                g_cfg.build.build_map.size() + g_cfg.build.version_map.size());
            reflect_java_build_fields(env);
            g_cfg.build.wipe_volatile_reflection_maps();
            build_span.commit("reflected", static_cast<int64_t>(java_build_fields));
        }
        if (g_cfg.probe.enabled) {
            install_java_prop_probe(api, env);
        }
        if (g_cfg.gl.enabled && g_cfg.gl.has_any_gles()) {
            install_java_gles_hooks(api, env);
        }
        if (will_hook_binder) {
            install_binder_tx_router(api, env);
        }
        if (needs_display_binder_route()) {
            try_lazy_spoof_display_modes();
        }

        // 3. 汇总 Stage 2/3/4/5/6 精确测量数据并写黑匣子终局裁决
        uint32_t plt_segs = get_hooked_elf_segment_count();
        uint32_t got_libs = get_direct_got_patched_lib_count();
        bool display_active = g_binder_display_hooked.load(std::memory_order_acquire) ||
                              g_fps_spoof_applied.load(std::memory_order_acquire);
        uint8_t java_flags =
            (g_java_gles_hooked.load(std::memory_order_acquire) ? kJavaBitGles : 0u) |
            (g_binder_mem_hooked.load(std::memory_order_acquire) ? kJavaBitMem : 0u) |
            (display_active ? kJavaBitDisplay : 0u) |
            (g_binder_pm_hooked.load(std::memory_order_acquire) ? kJavaBitPmFeat : 0u);

        bool can_zero_res = !need_resident_hooks_ &&
                            !g_binder_router_hooked.load(std::memory_order_acquire) &&
                            !g_java_gles_hooked.load(std::memory_order_acquire) &&
                            !g_java_prop_probe_hooked.load(std::memory_order_acquire);
        uint8_t final_zero_res = can_zero_res ? 1 : 0;
        uint8_t file_io_plt_active = should_use_file_io_plt() ? 1 : 0;
        uint32_t total_ms = flight_elapsed_ms();
        std::string blockers = can_zero_res ? "NONE" : compute_residence_blockers();

        {
            char vdet[112];
            std::snprintf(vdet, sizeof(vdet), "blockers=%s java_probe=%u plt_segs=%u got_libs=%u",
                          blockers.c_str(),
                          g_java_prop_probe_hooked.load(std::memory_order_acquire) ? 1u : 0u,
                          plt_segs, got_libs);
            blackbox_write_record(
                can_zero_res ? TraceLevel::OK : TraceLevel::INFO,
                TraceDomain::VERDICT, TraceKind::EVENT,
                "residence_verdict", proc_name_.c_str(), vdet,
                0, can_zero_res ? 1 : 0);
        }
        blackbox_mark_finished(can_zero_res);
        if (can_zero_res) {
            // 零驻留前先 munmap 匿名黑匣子，确保 /proc/self/maps 与 /proc/self/fd 零残留
            blackbox_detach();
        }

        // 4. 一次性回传完整 Stage 2..6 账本数据并触发 Companion 黑匣子解码落盘
        if (phase2_ns_fd_ >= 0) {
            uint8_t has_post_ack = 1;
            std::string final_prop_eff = g_cfg.build.any_prop_enabled()
                                             ? prop_mode_to_str(g_cfg.build.effective_prop_mode)
                                             : "off";

            write_full(phase2_ns_fd_, &has_post_ack, sizeof(has_post_ack));
            write_str(phase2_ns_fd_, final_prop_eff);
            write_full(phase2_ns_fd_, &final_prop_verified_, sizeof(final_prop_verified_));
            write_full(phase2_ns_fd_, &final_prop_inserted_, sizeof(final_prop_inserted_));
            write_full(phase2_ns_fd_, &ns_sum.vfs_mounted, sizeof(ns_sum.vfs_mounted));
            write_full(phase2_ns_fd_, &ns_sum.vfs_requested, sizeof(ns_sum.vfs_requested));
            write_full(phase2_ns_fd_, &final_zero_res, sizeof(final_zero_res));
            write_full(phase2_ns_fd_, &file_io_plt_active, sizeof(file_io_plt_active));
            write_str(phase2_ns_fd_, status_diag_);
            write_full(phase2_ns_fd_, &plt_segs, sizeof(plt_segs));
            write_full(phase2_ns_fd_, &got_libs, sizeof(got_libs));
            write_full(phase2_ns_fd_, &java_build_fields, sizeof(java_build_fields));
            write_full(phase2_ns_fd_, &java_flags, sizeof(java_flags));
            write_full(phase2_ns_fd_, &total_ms, sizeof(total_ms));
            write_str(phase2_ns_fd_, blockers);

            close(phase2_ns_fd_);
            phase2_ns_fd_ = -1;
        } else if (g_probe_log_fd >= 0) {
            emit_flight_event_pipe(
                "4_got_plt", "OK", "LINKER_GOT", "hook_summary",
                "elf_whitelist",
                (plt_segs > 0 || got_libs > 0) ? "ACTIVE" : "SKIPPED",
                0,
                "plt_segs=" + std::to_string(plt_segs) + " got_libs=" + std::to_string(got_libs) +
                    " file_io_plt=" + std::string(file_io_plt_active ? "1" : "0") +
                    " gpu_mode=" + std::string(g_cfg.gl.enabled ? gpu_mode_to_str(g_cfg.gl.gpu_mode) : "off") +
                    " ocl=" + std::string((g_cfg.gl.enabled && g_cfg.gl.has_any_opencl()) ? "1" : "0"));

            emit_flight_event_pipe(
                "5_java_binder", "OK", "JVM_ART", "java_hooks",
                "Build/GLES/Binder",
                "APPLIED",
                0,
                "build_fields=" + std::to_string(java_build_fields) +
                    " gles_jni=" + std::string((java_flags & kJavaBitGles) ? "1" : "0") +
                    " binder_mem=" + std::string((java_flags & kJavaBitMem) ? "1" : "0") +
                    " pm_feat=" + std::string((java_flags & kJavaBitPmFeat) ? "1" : "0") +
                    " display=" + std::string((java_flags & kJavaBitDisplay) ? "1" : "0"));

            emit_flight_event_pipe(
                "6_verdict", can_zero_res ? "OK" : "INFO", "VERDICT", "residence_check",
                proc_name_,
                can_zero_res ? "ZERO_RESIDENCE" : "RESIDENT",
                0,
                "total_ms=" + std::to_string(total_ms) + " blockers=" + blockers);
        }

        if (can_zero_res) {
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
        }
    }

    void preServerSpecialize(ServerSpecializeArgs *) override {
        api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
    }

private:
    void run_cow_or_hook_prop_engine() {
        if (g_cfg.build.effective_prop_mode == PropSpoofMode::COW) {
            TraceSpan cow_span(TraceDomain::COW, "apply_cow_prop", "bionic_prop_areas", true);
            NativePropSpoofStats cow_st = apply_cow_prop_spoof(
                orig_system_property_find,
                orig_system_property_read_callback,
                orig_system_property_get,
                orig_fopen,
                orig_fclose
            );
            if (cow_st.verified_ok > 0 || is_cow_noop_patch_only_ok(cow_st)) {
                final_prop_verified_ = cow_st.verified_ok;
                final_prop_inserted_ = cow_st.inserted_new;
                if (!cow_st.diag.empty()) {
                    append_diag(status_diag_, cow_st.diag);
                } else {
                    append_diag(status_diag_,
                                "cow_vmas=" + std::to_string(cow_st.remapped_vmas) +
                                    ",ins=" + std::to_string(cow_st.inserted_new));
                }
                if (!cow_st.used_anon_redirect && cow_st.remapped_vmas > 0) {
                    cow_span.fallback_to("cow_inplace", 0, cow_st.diag.c_str());
                } else {
                    cow_span.commit(cow_st.diag.c_str(), static_cast<int64_t>(cow_st.verified_ok));
                }
            } else {
                g_cfg.build.effective_prop_mode = PropSpoofMode::OFF;
                final_prop_verified_ = 0;
                final_prop_inserted_ = 0;
                append_diag(status_diag_, "cow_failed_no_fallback");
                cow_span.fail(0, cow_st.diag.empty() ? "cow_failed_no_fallback" : cow_st.diag.c_str());
            }
            return;
        }

        if (g_cfg.build.effective_prop_mode == PropSpoofMode::HOOK) {
            TraceSpan hook_span(TraceDomain::PROP, "freeze_hook_prop", "bionic_prop_arena", true);
            freeze_bionic_prop_arena();
            final_prop_verified_ = static_cast<uint32_t>(g_cfg.build.prop_map.size());
            hook_span.commit("hook_arena_ready", static_cast<int64_t>(final_prop_verified_));
        }
    }

    Api *api = nullptr;
    JNIEnv *env = nullptr;
    int phase2_ns_fd_ = -1;
    bool pending_post_ns_ = false;
    bool pending_prop_ns_ = false;
    bool need_resident_hooks_ = false;
    uint32_t final_prop_verified_ = 0;
    uint32_t final_prop_inserted_ = 0;
    std::string proc_name_;
    std::string status_diag_;
};

REGISTER_ZYGISK_MODULE(MirageForgeModule)
REGISTER_ZYGISK_COMPANION(mirage::companion_handler)
