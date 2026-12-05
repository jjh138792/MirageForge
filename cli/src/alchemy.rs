// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

use crate::models::{sanitize_refresh_rate, DeviceTemplate};
use std::collections::{HashMap, HashSet};
use std::time::{SystemTime, UNIX_EPOCH};

#[allow(dead_code)]
pub struct InferredTopology {
    pub gl_vendor: &'static str,
    pub gl_renderer: &'static str,
    pub gl_version: &'static str,
    pub vk_vendor_id: &'static str,
    pub vk_device_id: &'static str,
    pub vk_api_version: &'static str,
    pub vk_driver_version: &'static str,
    pub vk_driver_name: &'static str,
    pub vk_driver_info: &'static str,
    pub cpu_hw: String,
    pub soc_id: &'static str,
    pub soc_machine: String,
    pub max_freq_khz: i32,
    pub cpu_clusters: &'static str,
    pub ddr_type: &'static str,
}

#[allow(dead_code)]
pub fn infer_topology(board: &str, soc_model: &str) -> InferredTopology {
    let token = format!("{} {}", board, soc_model).to_ascii_lowercase();

    if token.contains("sun") || token.contains("sm8750") {
        return InferredTopology {
            gl_vendor: "Qualcomm",
            gl_renderer: "Adreno (TM) 830",
            gl_version: "OpenGL ES 3.2 V@0800.0",
            vk_vendor_id: "0x5143",
            vk_device_id: "0x43050A01",
            vk_api_version: "1.3.295",
            vk_driver_version: "512.800.0",
            vk_driver_name: "Qualcomm Technologies Inc. Adreno Vulkan Driver",
            vk_driver_info: "Driver Build: 0800.0",
            cpu_hw: "Qualcomm Technologies, Inc SM8750".into(),
            soc_id: "618",
            soc_machine: "SM8750".into(),
            max_freq_khz: 4320000,
            cpu_clusters: "0-5:614400:3532800;6-7:806400:4320000",
            ddr_type: "LPDDR5X",
        };
    }
    if token.contains("pineapple") || token.contains("sm8650") {
        return InferredTopology {
            gl_vendor: "Qualcomm",
            gl_renderer: "Adreno (TM) 750",
            gl_version: "OpenGL ES 3.2 V@0762.0",
            vk_vendor_id: "0x5143",
            vk_device_id: "0x43050000",
            vk_api_version: "1.3.279",
            vk_driver_version: "512.762.0",
            vk_driver_name: "Qualcomm Technologies Inc. Adreno Vulkan Driver",
            vk_driver_info: "Driver Build: 0762.0",
            cpu_hw: "Qualcomm Technologies, Inc SM8650".into(),
            soc_id: "557",
            soc_machine: "SM8650".into(),
            max_freq_khz: 3302400,
            cpu_clusters: "0-1:556800:2265600;2-6:691200:3148800;7-7:806400:3302400",
            ddr_type: "LPDDR5X",
        };
    }
    if token.contains("kalama") || token.contains("sm8550") {
        return InferredTopology {
            gl_vendor: "Qualcomm",
            gl_renderer: "Adreno (TM) 740",
            gl_version: "OpenGL ES 3.2 V@0744.0",
            vk_vendor_id: "0x5143",
            vk_device_id: "0x43030000",
            vk_api_version: "1.3.268",
            vk_driver_version: "512.744.0",
            vk_driver_name: "Qualcomm Technologies Inc. Adreno Vulkan Driver",
            vk_driver_info: "Driver Build: 0744.0",
            cpu_hw: "Qualcomm Technologies, Inc SM8550".into(),
            soc_id: "519",
            soc_machine: "SM8550".into(),
            max_freq_khz: 3187200,
            cpu_clusters: "0-2:595200:2016000;3-6:691200:2803200;7-7:806400:3187200",
            ddr_type: "LPDDR5X",
        };
    }
    if token.contains("mt6991") {
        return InferredTopology {
            gl_vendor: "ARM",
            gl_renderer: "Immortalis-G925 MC12",
            gl_version: "OpenGL ES 3.2 v1.r49p0-01eac0",
            vk_vendor_id: "0x13B5",
            vk_device_id: "0x12870000",
            vk_api_version: "1.3.295",
            vk_driver_version: "49.0.0",
            vk_driver_name: "ARM",
            vk_driver_info: "r49p0-01eac0",
            cpu_hw: "MT6991".into(),
            soc_id: "6991",
            soc_machine: "MT6991".into(),
            max_freq_khz: 3620000,
            cpu_clusters: "0-3:800000:2400000;4-6:1000000:3300000;7-7:1200000:3620000",
            ddr_type: "LPDDR5X",
        };
    }
    if token.contains("mt6989") {
        return InferredTopology {
            gl_vendor: "ARM",
            gl_renderer: "Immortalis-G720 MC12",
            gl_version: "OpenGL ES 3.2 v1.r47p0-01eac0",
            vk_vendor_id: "0x13B5",
            vk_device_id: "0x10860000",
            vk_api_version: "1.3.283",
            vk_driver_version: "47.0.0",
            vk_driver_name: "ARM",
            vk_driver_info: "r47p0-01eac0",
            cpu_hw: "MT6989".into(),
            soc_id: "6989",
            soc_machine: "MT6989".into(),
            max_freq_khz: 3250000,
            cpu_clusters: "0-3:800000:2000000;4-6:1000000:2850000;7-7:1100000:3250000",
            ddr_type: "LPDDR5X",
        };
    }

    InferredTopology {
        gl_vendor: "",
        gl_renderer: "",
        gl_version: "",
        vk_vendor_id: "",
        vk_device_id: "",
        vk_api_version: "",
        vk_driver_version: "",
        vk_driver_name: "",
        vk_driver_info: "",
        cpu_hw: String::new(),
        soc_id: "",
        soc_machine: String::new(),
        max_freq_khz: 0,
        cpu_clusters: "",
        ddr_type: "",
    }
}

fn is_forbidden_extra_prop(k: &str) -> bool {
    k.contains("build.version.sdk")
        || k.contains("build.version.release")
        || k.contains("first_api_level")
        || k.contains("lcd_density")
        || k.ends_with(".dpi")
}

// 严格零捏造 build.prop 解析：只填入输入文本中真实存在的字段，缺失项一律保持 "" 或 0
pub fn parse_build_prop(raw_text: &str, custom_id: Option<&str>) -> Option<DeviceTemplate> {
    let mut prop_map: HashMap<String, String> = HashMap::new();
    let mut ordered_keys: Vec<String> = Vec::new();

    for raw_line in raw_text.lines() {
        let line = raw_line.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        if let Some(eq_idx) = line.find('=') {
            let k = line[..eq_idx].trim().to_string();
            let v = line[eq_idx + 1..].trim().to_string();
            if !k.is_empty() && !v.is_empty() {
                if !prop_map.contains_key(&k) {
                    ordered_keys.push(k.clone());
                }
                prop_map.insert(k, v);
            }
        }
    }

    let mut consumed: HashSet<String> = HashSet::new();
    let mut pick = |keys: &[&str]| -> String {
        for &k in keys {
            consumed.insert(k.to_string());
        }
        for &k in keys {
            if let Some(v) = prop_map.get(k) {
                if !v.is_empty() {
                    return v.clone();
                }
            }
        }
        String::new()
    };

    let model = pick(&[
        "ro.product.model",
        "ro.product.vendor.model",
        "ro.product.odm.model",
        "ro.product.system.model",
        "ro.product.product.model",
    ]);
    let brand = pick(&[
        "ro.product.brand",
        "ro.product.vendor.brand",
        "ro.product.odm.brand",
        "ro.product.system.brand",
    ]);
    let manufacturer = pick(&[
        "ro.product.manufacturer",
        "ro.product.vendor.manufacturer",
        "ro.product.odm.manufacturer",
        "ro.product.system.manufacturer",
    ]);
    let device = pick(&[
        "ro.product.device",
        "ro.product.vendor.device",
        "ro.product.odm.device",
        "ro.product.system.device",
        "ro.build.product",
    ]);
    let product = pick(&[
        "ro.product.name",
        "ro.product.vendor.name",
        "ro.product.odm.name",
        "ro.product.system.name",
    ]);
    let board = pick(&["ro.product.board", "ro.board.platform"]);
    let hardware = pick(&["ro.hardware", "ro.boot.hardware"]);
    let bootloader = pick(&["ro.bootloader", "ro.boot.bootloader"]);
    let soc_manufacturer = pick(&["ro.soc.manufacturer"]);
    let soc_model = pick(&["ro.soc.model", "ro.mediatek.platform", "ro.chipname"]);
    let supported_abis = pick(&["ro.product.cpu.abilist", "ro.system.product.cpu.abilist"]);
    let build_id = pick(&["ro.build.id", "ro.product.build.id", "ro.system.build.id"]);
    let display_id = pick(&["ro.build.display.id", "ro.system.build.display.id"]);
    let incremental = pick(&[
        "ro.build.version.incremental",
        "ro.system.build.version.incremental",
        "ro.vendor.build.version.incremental",
    ]);
    let build_host = pick(&["ro.build.host", "ro.system.build.host"]);
    let build_user = pick(&["ro.build.user", "ro.system.build.user"]);
    let utc_sec = pick(&["ro.build.date.utc", "ro.system.build.date.utc"]);
    let release = pick(&[
        "ro.build.version.release",
        "ro.system.build.version.release",
        "ro.vendor.build.version.release",
        "ro.product.build.version.release",
    ]);
    let sdk_int = pick(&[
        "ro.build.version.sdk",
        "ro.system.build.version.sdk",
        "ro.vendor.build.version.sdk",
        "ro.product.build.version.sdk",
    ]);
    let security_patch = pick(&["ro.build.version.security_patch", "ro.vendor.build.security_patch"]);
    let fingerprint = pick(&[
        "ro.build.fingerprint",
        "ro.product.build.fingerprint",
        "ro.vendor.build.fingerprint",
        "ro.system.build.fingerprint",
        "ro.odm.build.fingerprint",
    ]);

    let raw_fps = pick(&[
        "ro.vendor.display.default_fps",
        "persist.vendor.dfps.level",
    ]);
    let raw_ddr = pick(&["ro.boot.hardware.ddr", "ro.boot.ddr_info", "ro.hardware.ddr"]);
    let raw_ddr_type = pick(&["ro.boot.ddr_type"]);
    let raw_ram_size = pick(&["ro.boot.ddr_size", "ro.vendor.hw.ram", "ro.boot.ramsize"]);

    if model.is_empty() && brand.is_empty() && fingerprint.is_empty() {
        return None;
    }

    let ram_gb = raw_ram_size
        .trim_end_matches(|c: char| !c.is_ascii_digit())
        .parse::<i32>()
        .ok()
        .filter(|&r| (1..=128).contains(&r))
        .unwrap_or(0);

    let max_refresh_rate = raw_fps
        .parse::<i32>()
        .ok()
        .map(sanitize_refresh_rate)
        .unwrap_or(0);

    let ddr_type = if raw_ddr.contains("LPDDR5T") {
        "LPDDR5T".to_string()
    } else if raw_ddr.contains("LPDDR5X") {
        "LPDDR5X".to_string()
    } else if raw_ddr.contains("LPDDR5") {
        "LPDDR5".to_string()
    } else if raw_ddr.contains("LPDDR4X") {
        "LPDDR4X".to_string()
    } else {
        raw_ddr_type
    };

    let ddr_lower = raw_ddr.to_ascii_lowercase();
    let ddr_vendor = if ddr_lower.contains("samsung") {
        "Samsung".to_string()
    } else if ddr_lower.contains("micron") {
        "Micron".to_string()
    } else if ddr_lower.contains("hynix") {
        "SKhynix".to_string()
    } else {
        String::new()
    };

    let market_name = prop_map
        .get("ro.product.marketname")
        .or_else(|| prop_map.get("ro.vivo.market.name"))
        .or_else(|| prop_map.get("ro.vendor.oplus.market.name"))
        .cloned()
        .unwrap_or_default();

    let now_sec = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(1736899200);

    let tpl_id = custom_id
        .filter(|s| !s.is_empty())
        .map(|s| s.to_string())
        .unwrap_or_else(|| format!("tpl_{}", now_sec));

    let tpl_name = if !market_name.is_empty() {
        format!("{} {}", brand, market_name).trim().to_string()
    } else {
        let base = format!("{} {}", brand, if !model.is_empty() { &model } else { &device })
            .trim()
            .to_string();
        if base.is_empty() { tpl_id.clone() } else { base }
    };

    let build_time = utc_sec
        .parse::<i64>()
        .ok()
        .filter(|&s| s > 0)
        .map(|s| (s * 1000).to_string())
        .unwrap_or_default();

    let mut extra_lines = Vec::new();
    for k in ordered_keys {
        if consumed.contains(&k) || is_forbidden_extra_prop(&k) {
            continue;
        }
        if k.starts_with("ro.") || k.starts_with("persist.") || k.starts_with("sys.") {
            if let Some(v) = prop_map.get(&k) {
                extra_lines.push(format!("{}={}", k, v));
                if extra_lines.len() >= 120 {
                    break;
                }
            }
        }
    }

    Some(DeviceTemplate {
        id: tpl_id,
        name: tpl_name,
        model,
        brand,
        manufacturer,
        device,
        product,
        board,
        hardware,
        bootloader,
        soc_manufacturer,
        soc_model,
        supported_abis,
        build_id,
        display_id,
        incremental,
        build_host,
        build_user,
        build_time,
        release,
        sdk_int,
        security_patch,
        fingerprint,
        max_refresh_rate,
        ram_gb,
        ddr_type,
        ddr_vendor,
        custom_props: extra_lines.join("\n"),
        ..DeviceTemplate::default()
    })
}
