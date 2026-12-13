// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

use crate::compiler::compile_modular_conf;
use crate::db;
use crate::fs_atomic::{
    ensure_dir, ensure_empty_log_file, is_safe_token, read_file_str, write_file_atomic,
};
use crate::ipc;
use crate::models::*;
use std::collections::{BTreeMap, HashSet};
use std::fs;
use std::process::{self, Command};

pub struct StoreEngine {
    pub meta: ModuleMeta,
    pub templates: BTreeMap<String, DeviceTemplate>,
    pub routes: BTreeMap<String, AppRoute>,
    pub auto_spoof: AutoSpoofConfig,
}

impl StoreEngine {
    pub fn new() -> Self {
        Self {
            meta: read_module_meta(),
            templates: BTreeMap::new(),
            routes: BTreeMap::new(),
            auto_spoof: AutoSpoofConfig::default(),
        }
    }

    fn is_self_daemon_process() -> bool {
        read_file_str(DAEMON_PID_FILE)
            .trim()
            .parse::<u32>()
            .ok()
            == Some(process::id())
    }

    pub fn init_storage(&mut self, seed_defaults: bool) {
        ensure_dir(DATA_ROOT_DIR, 0o700);
        ensure_dir(APPS_DIR, 0o700);
        ensure_empty_log_file(PROBE_LOG_FILE, 0o600);
        ensure_empty_log_file(CRASH_LOG_FILE, 0o600);

        self.load_all();
        if seed_defaults && self.templates.is_empty() {
            self.seed_flagship_presets();
            self.save_all_and_compile();
        } else if seed_defaults {
            // 升级后首次 init 补齐 .sync_stamp 与编译缓存
            let _ = self.save_all_and_compile();
        }
    }

    pub fn load_all(&mut self) {
        self.meta = read_module_meta();
        self.templates.clear();
        self.routes.clear();
        self.auto_spoof = AutoSpoofConfig::default();

        if let Ok(mut conn) = db::open_db() {
            let _ = db::migrate_legacy_files_if_needed(&mut conn);
            if let Ok((templates, routes, auto_spoof)) = db::load_full_state_from_conn(&conn) {
                self.templates = templates;
                self.routes = routes;
                self.auto_spoof = auto_spoof;
            }
        }
    }

    pub fn load_auto_spoof_file() -> AutoSpoofConfig {
        db::load_auto_spoof()
    }

    pub fn save_auto_spoof(&mut self, mut cfg: AutoSpoofConfig) -> bool {
        cfg.normalize();
        if cfg.enabled && (cfg.tpl_id.is_empty() || !self.templates.contains_key(&cfg.tpl_id)) {
            if let Some(first_id) = self.templates.keys().next() {
                cfg.tpl_id = first_id.clone();
            } else {
                return false;
            }
        }
        self.auto_spoof = cfg.clone();
        ensure_dir(DATA_ROOT_DIR, 0o700);
        let ok = db::save_auto_spoof(&cfg);
        write_file_atomic(CONFIG_JSON, &self.export_json(false), 0o600);
        if ok && !Self::is_self_daemon_process() {
            let _ = ipc::notify_daemon_reload();
        }
        ok
    }

    pub fn load_runtime_status() -> BTreeMap<String, RuntimeStatusEntry> {
        db::load_runtime_status()
    }

    pub fn clear_runtime_status() {
        db::clear_runtime_status();
    }

    pub fn save_all_and_compile(&mut self) -> bool {
        self.meta = read_module_meta();
        ensure_dir(DATA_ROOT_DIR, 0o700);
        ensure_dir(APPS_DIR, 0o700);

        for r in self.routes.values_mut() {
            r.normalize();
        }
        self.routes
            .retain(|_, r| self.templates.contains_key(&r.tpl_id) && r.is_any_enabled());

        self.auto_spoof.normalize();
        if self.auto_spoof.enabled && !self.templates.contains_key(&self.auto_spoof.tpl_id) {
            self.auto_spoof.enabled = false;
            self.auto_spoof.tpl_id.clear();
        }

        // 1. 单事务原子持久化至 SQLite mirage.db
        if !db::save_full_state(&self.templates, &self.routes, &self.auto_spoof) {
            return false;
        }

        // 2. 增量生成只读编译产物 apps/<pkg>.conf 并清理失效项
        let mut valid_confs: HashSet<String> = HashSet::new();
        for (pkg, r) in &self.routes {
            if !is_safe_token(pkg) {
                continue;
            }
            if let Some(tpl) = self.templates.get(&r.tpl_id) {
                let conf_name = format!("{}.conf", pkg);
                let conf_path = format!("{}/{}", APPS_DIR, conf_name);
                let compiled = compile_modular_conf(tpl, r);
                write_file_atomic(&conf_path, &compiled, 0o600);
                valid_confs.insert(conf_name);
            }
        }

        if let Ok(entries) = fs::read_dir(APPS_DIR) {
            for entry in entries.flatten() {
                if let Some(fname) = entry.file_name().to_str() {
                    if fname.ends_with(".conf") && !valid_confs.contains(fname) {
                        let _ = fs::remove_file(entry.path());
                    }
                }
            }
        }

        // 3. 原子刷新 WAL 免疫同步戳与只读 JSON 快照
        let _ = db::touch_apps_sync_stamp();
        write_file_atomic(CONFIG_JSON, &self.export_json(false), 0o600);

        if !Self::is_self_daemon_process() {
            let _ = ipc::notify_daemon_reload();
        }
        true
    }

    // 严格零脑补：允许创建仅含部分字段（如仅改 GPU / 仅改 RAM）的精简模板，不自动补填任何未填项
    pub fn upsert_template(&mut self, mut tpl: DeviceTemplate) -> bool {
        if !is_safe_token(&tpl.id) {
            return false;
        }
        if tpl.name.trim().is_empty() {
            tpl.name = tpl.id.clone();
        }
        tpl.max_refresh_rate = sanitize_refresh_rate(tpl.max_refresh_rate);
        self.templates.insert(tpl.id.clone(), tpl);
        self.save_all_and_compile()
    }

    pub fn delete_template(&mut self, id: &str) -> bool {
        if !is_safe_token(id) {
            return false;
        }
        self.templates.remove(id);
        self.routes.retain(|_, r| r.tpl_id != id);
        if self.auto_spoof.tpl_id == id {
            self.auto_spoof.enabled = false;
            self.auto_spoof.tpl_id.clear();
        }
        self.save_all_and_compile()
    }

    pub fn set_route(&mut self, mut route: AppRoute, restart: bool) -> bool {
        if !is_safe_token(&route.pkg_name) || !self.templates.contains_key(&route.tpl_id) {
            return false;
        }
        route.normalize();
        let pkg = route.pkg_name.clone();
        if route.is_any_enabled() {
            self.routes.insert(pkg.clone(), route);
        } else {
            self.routes.remove(&pkg);
        }
        let ok = self.save_all_and_compile();
        if restart {
            Self::stop_package(&pkg);
        }
        ok
    }

    pub fn remove_route(&mut self, pkg: &str, restart: bool) -> bool {
        if !is_safe_token(pkg) {
            return false;
        }
        self.routes.remove(pkg);
        let _ = fs::remove_file(format!("{}/{}.conf", APPS_DIR, pkg));
        let ok = self.save_all_and_compile();
        if restart {
            Self::stop_package(pkg);
        }
        ok
    }

    pub fn stop_package(pkg: &str) {
        if is_safe_token(pkg) {
            let _ = Command::new("am").args(["force-stop", pkg]).status();
        }
    }

    pub fn export_full_json(&self) -> String {
        self.export_json(true)
    }

    pub fn export_json(&self, include_runtime: bool) -> String {
        let state = FullStateExport {
            version: self.meta.version.clone(),
            version_code: self.meta.version_code,
            active_count: self.routes.len(),
            template_count: self.templates.len(),
            templates: self.templates.clone(),
            app_routes: self.routes.clone(),
            auto_spoof: self.auto_spoof.clone(),
            runtime_status: if include_runtime {
                Self::load_runtime_status()
            } else {
                BTreeMap::new()
            },
        };
        serde_json::to_string_pretty(&state).unwrap_or_else(|_| "{}".into())
    }

    fn seed_flagship_presets(&mut self) {
        let presets = vec![
            DeviceTemplate {
                id: "xiaomi_15_pro".into(),
                name: "Xiaomi 15 Pro (骁龙8至尊版 / 16GB LPDDR5X)".into(),
                model: "2410DPN6CC".into(),
                brand: "Xiaomi".into(),
                manufacturer: "Xiaomi".into(),
                device: "haotian".into(),
                product: "haotian".into(),
                board: "sun".into(),
                hardware: "qcom".into(),
                bootloader: "unknown".into(),
                soc_manufacturer: "Qualcomm".into(),
                soc_model: "SM8750-AB".into(),
                supported_abis: "arm64-v8a,armeabi-v7a,armeabi".into(),
                build_id: "AP3A.240905.015.A2".into(),
                display_id: "AP3A.240905.015.A2 release-keys".into(),
                incremental: "OS2.0.102.0.VOBCNXM".into(),
                build_host: "pangu-build-component-system".into(),
                build_user: "builder".into(),
                build_time: "1736899200000".into(),
                release: "15".into(),
                sdk_int: "35".into(),
                security_patch: "2025-02-01".into(),
                fingerprint: "Xiaomi/haotian/haotian:15/AP3A.240905.015.A2/OS2.0.102.0.VOBCNXM:user/release-keys".into(),
                gl_vendor: "Qualcomm".into(),
                gl_renderer: "Adreno (TM) 830".into(),
                gl_version: "OpenGL ES 3.2 V@0800.0".into(),
                vk_device_name: "Adreno (TM) 830".into(),
                vk_vendor_id: "0x5143".into(),
                vk_device_id: "0x43050A01".into(),
                vk_api_version: "1.3.295".into(),
                vk_driver_version: "512.800.0".into(),
                vk_driver_name: "Qualcomm Technologies Inc. Adreno Vulkan Driver".into(),
                vk_driver_info: "Driver Build: 0800.0".into(),
                max_refresh_rate: 120,
                cpu_hardware: "Qualcomm Technologies, Inc SM8750".into(),
                cpu_cores: 8,
                cpu_max_freq: 4320000,
                cpu_clusters: "0-5:614400:3532800:0x001:0x51;6-7:806400:4320000:0x001:0x51".into(),
                ram_gb: 16,
                ddr_type: "LPDDR5X".into(),
                ddr_vendor: "SKhynix".into(),
                soc_id: "618".into(),
                soc_machine: "SM8750".into(),
                kernel_release: "6.6.30-android15-8-g94b8f12ab4c1".into(),
                kernel_version: "#1 SMP PREEMPT Fri Nov 15 12:00:00 UTC 2025".into(),
                custom_props: "ro.miui.ui.version.code=15\nro.miui.ui.version.name=V816\nro.product.marketname=Xiaomi 15 Pro".into(),
                ..DeviceTemplate::default()
            },
            DeviceTemplate {
                id: "rog_9_pro".into(),
                name: "ROG 游戏手机 9 Pro (24GB LPDDR5X / 165Hz)".into(),
                model: "ASUS_AI2501_A".into(),
                brand: "asus".into(),
                manufacturer: "asus".into(),
                device: "AI2501".into(),
                product: "CN_AI2501".into(),
                board: "sun".into(),
                hardware: "qcom".into(),
                bootloader: "unknown".into(),
                soc_manufacturer: "Qualcomm".into(),
                soc_model: "SM8750-AB".into(),
                supported_abis: "arm64-v8a,armeabi-v7a,armeabi".into(),
                build_id: "AQ3A.240812.002".into(),
                display_id: "WW_AI2501-35.1810.1810.88-0".into(),
                incremental: "35.1810.1810.88".into(),
                build_host: "asus-rog-build".into(),
                build_user: "jenkins".into(),
                build_time: "1737504000000".into(),
                release: "15".into(),
                sdk_int: "35".into(),
                security_patch: "2025-02-05".into(),
                fingerprint: "asus/CN_AI2501/AI2501:15/AQ3A.240812.002/35.1810.1810.88:user/release-keys".into(),
                gl_vendor: "Qualcomm".into(),
                gl_renderer: "Adreno (TM) 830".into(),
                gl_version: "OpenGL ES 3.2 V@0800.0".into(),
                vk_device_name: "Adreno (TM) 830".into(),
                vk_vendor_id: "0x5143".into(),
                vk_device_id: "0x43050A01".into(),
                vk_api_version: "1.3.295".into(),
                vk_driver_version: "512.800.0".into(),
                vk_driver_name: "Qualcomm Technologies Inc. Adreno Vulkan Driver".into(),
                vk_driver_info: "Driver Build: 0800.0".into(),
                max_refresh_rate: 165,
                cpu_hardware: "Qualcomm Technologies, Inc SM8750".into(),
                cpu_cores: 8,
                cpu_max_freq: 4320000,
                cpu_clusters: "0-5:614400:3532800:0x001:0x51;6-7:806400:4320000:0x001:0x51".into(),
                ram_gb: 24,
                ddr_type: "LPDDR5X".into(),
                ddr_vendor: "SKhynix".into(),
                soc_id: "618".into(),
                soc_machine: "SM8750".into(),
                kernel_release: "6.6.30-android15-8-rog9".into(),
                kernel_version: "#1 SMP PREEMPT Mon Jan 20 08:30:00 UTC 2025".into(),
                custom_props: "ro.product.asus.series=ROG Phone 9\nro.vendor.asus.gaming=1".into(),
                ..DeviceTemplate::default()
            },
            DeviceTemplate {
                id: "redmagic_10_pro".into(),
                name: "红魔 10 Pro+ (24GB LPDDR5T / 144Hz)".into(),
                model: "NX789J".into(),
                brand: "nubia".into(),
                manufacturer: "ZTE".into(),
                device: "NX789J".into(),
                product: "NX789J".into(),
                board: "sun".into(),
                hardware: "qcom".into(),
                bootloader: "unknown".into(),
                soc_manufacturer: "Qualcomm".into(),
                soc_model: "SM8750-AB".into(),
                supported_abis: "arm64-v8a,armeabi-v7a,armeabi".into(),
                build_id: "AP3A.240905.015.A2".into(),
                display_id: "RedMagicOS10.0.12_NX789J_GB".into(),
                incremental: "20250110.213512".into(),
                build_host: "nubia-build-server".into(),
                build_user: "nubia".into(),
                build_time: "1736467200000".into(),
                release: "15".into(),
                sdk_int: "35".into(),
                security_patch: "2025-01-01".into(),
                fingerprint: "nubia/NX789J/NX789J:15/AP3A.240905.015.A2/20250110.213512:user/release-keys".into(),
                gl_vendor: "Qualcomm".into(),
                gl_renderer: "Adreno (TM) 830".into(),
                gl_version: "OpenGL ES 3.2 V@0800.0".into(),
                vk_device_name: "Adreno (TM) 830".into(),
                vk_vendor_id: "0x5143".into(),
                vk_device_id: "0x43050A01".into(),
                vk_api_version: "1.3.295".into(),
                vk_driver_version: "512.800.0".into(),
                vk_driver_name: "Qualcomm Technologies Inc. Adreno Vulkan Driver".into(),
                vk_driver_info: "Driver Build: 0800.0".into(),
                max_refresh_rate: 144,
                cpu_hardware: "Qualcomm Technologies, Inc SM8750".into(),
                cpu_cores: 8,
                cpu_max_freq: 4320000,
                cpu_clusters: "0-5:614400:3532800:0x001:0x51;6-7:806400:4320000:0x001:0x51".into(),
                ram_gb: 24,
                ddr_type: "LPDDR5T".into(),
                ddr_vendor: "SKhynix".into(),
                soc_id: "618".into(),
                soc_machine: "SM8750".into(),
                kernel_release: "6.6.30-android15-8-redmagic".into(),
                kernel_version: "#1 SMP PREEMPT Fri Jan 10 21:35:12 CST 2025".into(),
                custom_props: "ro.product.marketname=红魔 10 Pro+".into(),
                ..DeviceTemplate::default()
            },
            DeviceTemplate {
                id: "vivo_x200_pro".into(),
                name: "vivo X200 Pro (天玑9400 / 16GB LPDDR5T)".into(),
                model: "V2405A".into(),
                brand: "vivo".into(),
                manufacturer: "vivo".into(),
                device: "PD2405".into(),
                product: "PD2405".into(),
                board: "mt6991".into(),
                hardware: "mt6991".into(),
                bootloader: "unknown".into(),
                soc_manufacturer: "Mediatek".into(),
                soc_model: "MT6991".into(),
                supported_abis: "arm64-v8a,armeabi-v7a,armeabi".into(),
                build_id: "AP3A.240905.015.A2".into(),
                display_id: "OriginOS 5 PD2405_A_15.0.14.2".into(),
                incremental: "compiler11201512".into(),
                build_host: "vivo-osc-compile".into(),
                build_user: "compiler".into(),
                build_time: "1732105920000".into(),
                release: "15".into(),
                sdk_int: "35".into(),
                security_patch: "2025-02-01".into(),
                fingerprint: "vivo/PD2405/PD2405:15/AP3A.240905.015.A2/compiler11201512:user/release-keys".into(),
                gl_vendor: "ARM".into(),
                gl_renderer: "Immortalis-G925 MC12".into(),
                gl_version: "OpenGL ES 3.2 v1.r49p0-01eac0".into(),
                vk_device_name: "Immortalis-G925 MC12".into(),
                vk_vendor_id: "0x13B5".into(),
                vk_device_id: "0x12870000".into(),
                vk_api_version: "1.3.295".into(),
                vk_driver_version: "49.0.0".into(),
                vk_driver_name: "ARM".into(),
                vk_driver_info: "r49p0-01eac0".into(),
                max_refresh_rate: 120,
                cpu_hardware: "MT6991".into(),
                cpu_cores: 8,
                cpu_max_freq: 3620000,
                cpu_clusters: "0-3:800000:2400000:0xd81:0x41;4-6:1000000:3300000:0xd82:0x41;7-7:1200000:3620000:0xd85:0x41".into(),
                ram_gb: 16,
                ddr_type: "LPDDR5T".into(),
                ddr_vendor: "SKhynix".into(),
                soc_id: "6991".into(),
                soc_machine: "MT6991".into(),
                kernel_release: "6.6.30-android15-8-mt6991".into(),
                kernel_version: "#1 SMP PREEMPT Wed Nov 20 15:12:00 CST 2024".into(),
                custom_props: "ro.vivo.os.build.display.id=OriginOS 5\nro.vivo.market.name=vivo X200 Pro".into(),
                ..DeviceTemplate::default()
            },
        ];

        for p in presets {
            self.templates.insert(p.id.clone(), p);
        }
    }
}
