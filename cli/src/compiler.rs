// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

use crate::models::{
    sanitize_cpu_mode, sanitize_gpu_mode, sanitize_process_rules, sanitize_process_scope,
    sanitize_prop_mode, sanitize_refresh_rate, sanitize_vfs_mode, AppRoute, DeviceTemplate,
};
use std::collections::BTreeSet;

fn parse_fingerprint_type_tags(fp: &str) -> Option<(&str, &str)> {
    let trimmed = fp.trim();
    let colon_pos = trimmed.rfind(':')?;
    let tail = &trimmed[colon_pos + 1..];
    let (b_type, b_tags) = tail.split_once('/')?;
    let bt = b_type.trim();
    let tg = b_tags.trim();
    if bt.is_empty() || tg.is_empty() {
        return None;
    }
    Some((bt, tg))
}

fn is_valid_prop_key(key: &str) -> bool {
    if key.is_empty() || key.len() > 128 || key.starts_with('.') || key.ends_with('.') {
        return false;
    }
    let mut prev_dot = false;
    for b in key.bytes() {
        let ok = b.is_ascii_alphanumeric() || b == b'.' || b == b'_' || b == b'-';
        if !ok {
            return false;
        }
        if b == b'.' {
            if prev_dot {
                return false;
            }
            prev_dot = true;
        } else {
            prev_dot = false;
        }
    }
    true
}

fn is_sdk_sensitive_prop(key: &str) -> bool {
    key.contains("build.version.sdk")
        || key.contains("build.version.release")
        || key.contains("first_api_level")
        || key.contains("preview_sdk")
        || key.contains("version.codename")
}

fn collect_explicit_custom_lines(
    block: &str,
    sdk_spoof: bool,
    keys_out: &mut BTreeSet<String>,
    lines_out: &mut Vec<String>,
) {
    for raw in block.lines() {
        let tr = raw.trim();
        if tr.is_empty() || tr.starts_with('#') {
            continue;
        }
        if let Some(eq) = tr.find('=') {
            let k = tr[..eq].trim();
            let v = tr[eq + 1..].trim();
            if !is_valid_prop_key(k) {
                continue;
            }
            if !sdk_spoof && is_sdk_sensitive_prop(k) {
                continue;
            }
            keys_out.insert(k.to_string());
            if v.is_empty() || v == "__EMPTY__" {
                lines_out.push(format!("PROP_CUSTOM_EMPTY:{}=1", k));
            } else {
                lines_out.push(format!("PROP_CUSTOM:{}={}", k, v));
            }
        }
    }
}

pub fn compile_modular_conf(tpl: &DeviceTemplate, route: &AppRoute) -> String {
    let mut lines: Vec<String> = Vec::with_capacity(192);

    let push_kv = |out: &mut Vec<String>, k: &str, v: &str| {
        let kt = k.trim();
        let vt = v.trim();
        if !kt.is_empty() && !vt.is_empty() {
            out.push(format!("{}={}", kt, vt));
        }
    };

    let any_prop = route.has_any_prop_domain();
    let any_file_domain = route.has_any_file_domain();
    let prop_mode = if any_prop {
        sanitize_prop_mode(&route.prop_mode)
    } else {
        "off".into()
    };
    let vfs_mode = if any_file_domain {
        sanitize_vfs_mode(&route.vfs_mode)
    } else {
        "off".into()
    };
    let vfs_active = any_file_domain && vfs_mode != "off";
    let mount_ns_active = vfs_active && vfs_mode == "mount_ns";
    let gpu_mode = if route.gl {
        sanitize_gpu_mode(&route.gpu_mode)
    } else {
        "safe".into()
    };
    let cpu_mode = if route.cpu {
        sanitize_cpu_mode(&route.cpu_mode)
    } else {
        "minimal".into()
    };
    let process_scope = sanitize_process_scope(&route.process_scope);
    let process_rules = sanitize_process_rules(&route.process_rules);
    let effective_fps = sanitize_refresh_rate(route.refresh_rate);
    let enable_hdr = (route.build || route.gl) && route.hdr_spoof;
    let effective_sdk_spoof = route.build && route.sdk_spoof;

    // 1. 控制面元数据（Schema v2：所有属性强制带显式域前缀）
    push_kv(&mut lines, "META:CONF_SCHEMA", "2");
    push_kv(&mut lines, "META:ENABLE_BUILD", if route.build { "1" } else { "0" });
    push_kv(&mut lines, "META:ENABLE_PROP", if any_prop { "1" } else { "0" });
    push_kv(&mut lines, "META:PROP_MODE", &prop_mode);
    push_kv(
        &mut lines,
        "META:ENABLE_COW_PROP",
        if any_prop && prop_mode == "cow" { "1" } else { "0" },
    );
    push_kv(&mut lines, "META:ENABLE_GL", if route.gl { "1" } else { "0" });
    if route.gl {
        push_kv(&mut lines, "META:GPU_MODE", &gpu_mode);
    }
    push_kv(&mut lines, "META:ENABLE_HDR", if enable_hdr { "1" } else { "0" });
    push_kv(&mut lines, "META:ENABLE_CPU", if route.cpu { "1" } else { "0" });
    if route.cpu {
        push_kv(&mut lines, "META:CPU_MODE", &cpu_mode);
    }
    push_kv(&mut lines, "META:ENABLE_MEM", if route.mem { "1" } else { "0" });
    push_kv(&mut lines, "META:VFS_MODE", &vfs_mode);
    push_kv(&mut lines, "META:ENABLE_VFS", if vfs_active { "1" } else { "0" });
    push_kv(&mut lines, "META:ENABLE_VFS_NODES", if vfs_active { "1" } else { "0" });
    push_kv(&mut lines, "META:ENABLE_MOUNT_NS", if mount_ns_active { "1" } else { "0" });
    push_kv(&mut lines, "META:ENABLE_PROBE", if route.probe { "1" } else { "0" });
    push_kv(
        &mut lines,
        "META:FORCE_SPOOF_SDK",
        if effective_sdk_spoof { "1" } else { "0" },
    );
    push_kv(&mut lines, "META:PROCESS_SCOPE", &process_scope);
    if process_scope == "custom" && !process_rules.is_empty() {
        push_kv(&mut lines, "META:PROCESS_RULES", &process_rules);
    }
    if (route.build || route.gl) && effective_fps >= 90 {
        push_kv(&mut lines, "META:REFRESH_RATE", &effective_fps.to_string());
    }

    // 2. GPU · Vulkan · OpenCL 独占段
    if route.gl {
        push_kv(&mut lines, "GLES:VENDOR", &tpl.gl_vendor);
        push_kv(&mut lines, "GLES:RENDERER", &tpl.gl_renderer);
        push_kv(&mut lines, "GLES:VERSION", &tpl.gl_version);
        if effective_fps >= 90 {
            push_kv(&mut lines, "GLES:REFRESH_RATE", &effective_fps.to_string());
        }

        push_kv(&mut lines, "VULKAN:DEVICE_NAME", &tpl.vk_device_name);
        push_kv(&mut lines, "VULKAN:VENDOR_ID", &tpl.vk_vendor_id);
        push_kv(&mut lines, "VULKAN:DEVICE_ID", &tpl.vk_device_id);
        push_kv(&mut lines, "VULKAN:API_VERSION", &tpl.vk_api_version);
        push_kv(&mut lines, "VULKAN:DRIVER_VERSION", &tpl.vk_driver_version);
        push_kv(&mut lines, "VULKAN:DRIVER_NAME", &tpl.vk_driver_name);
        push_kv(&mut lines, "VULKAN:DRIVER_INFO", &tpl.vk_driver_info);

        push_kv(&mut lines, "OPENCL:DEVICE_NAME", &tpl.ocl_device_name);
        push_kv(&mut lines, "OPENCL:VENDOR", &tpl.ocl_vendor);
        push_kv(&mut lines, "OPENCL:PLATFORM_NAME", &tpl.ocl_platform_name);
        push_kv(&mut lines, "OPENCL:VERSION", &tpl.ocl_version);
        push_kv(&mut lines, "OPENCL:DRIVER_VERSION", &tpl.ocl_driver_version);
        push_kv(&mut lines, "OPENCL:VENDOR_ID", &tpl.ocl_vendor_id);
        if tpl.ocl_compute_units > 0 {
            push_kv(&mut lines, "OPENCL:COMPUTE_UNITS", &tpl.ocl_compute_units.to_string());
        }
        if tpl.ocl_max_clock_mhz > 0 {
            push_kv(&mut lines, "OPENCL:MAX_CLOCK_MHZ", &tpl.ocl_max_clock_mhz.to_string());
        }
    }

    // 3. 文件引擎 VFS 段
    let ram_gb = route
        .overrides
        .ram_gb
        .filter(|&v| v > 0)
        .unwrap_or(tpl.ram_gb);
    let cpu_cores = route
        .overrides
        .cpu_cores
        .filter(|&v| v > 0)
        .unwrap_or(tpl.cpu_cores);

    if vfs_active && route.cpu {
        push_kv(&mut lines, "VFS:CPU_HARDWARE", &tpl.cpu_hardware);
        if cpu_cores > 0 {
            push_kv(&mut lines, "VFS:CPU_CORES", &cpu_cores.to_string());
        }
        if tpl.cpu_max_freq > 0 {
            push_kv(&mut lines, "VFS:CPU_MAX_FREQ", &tpl.cpu_max_freq.to_string());
        }
        push_kv(&mut lines, "VFS:CPU_CLUSTERS", &tpl.cpu_clusters);
        push_kv(&mut lines, "VFS:SOC_ID", &tpl.soc_id);
        push_kv(&mut lines, "VFS:SOC_MACHINE", &tpl.soc_machine);
    }

    if vfs_active && route.mem {
        if ram_gb > 0 {
            push_kv(&mut lines, "VFS:RAM_GB", &ram_gb.to_string());
        }
        push_kv(&mut lines, "VFS:DDR_TYPE", &tpl.ddr_type);
        push_kv(&mut lines, "VFS:DDR_VENDOR", &tpl.ddr_vendor);
        push_kv(&mut lines, "VFS:KERNEL_RELEASE", &tpl.kernel_release);
        push_kv(&mut lines, "VFS:KERNEL_VERSION", &tpl.kernel_version);
    }

    // 4. 预先收集用户显式自定义属性（使用 PROP_CUSTOM: / PROP_CUSTOM_EMPTY: 域隔离）
    let mut explicit_custom_keys: BTreeSet<String> = BTreeSet::new();
    let mut explicit_custom_lines: Vec<String> = Vec::new();
    if route.build {
        collect_explicit_custom_lines(
            &tpl.custom_props,
            effective_sdk_spoof,
            &mut explicit_custom_keys,
            &mut explicit_custom_lines,
        );
    }
    if any_prop && !route.overrides.custom_props.is_empty() {
        collect_explicit_custom_lines(
            &route.overrides.custom_props,
            effective_sdk_spoof,
            &mut explicit_custom_keys,
            &mut explicit_custom_lines,
        );
    }

    let push_prop = |out: &mut Vec<String>, k: &str, v: &str, patch_only: bool| {
        let kt = k.trim();
        let vt = v.trim();
        if !is_valid_prop_key(kt) || vt.is_empty() || explicit_custom_keys.contains(kt) {
            return;
        }
        if patch_only {
            out.push(format!("PROP_PATCH:{}={}", kt, vt));
        } else {
            out.push(format!("PROP:{}={}", kt, vt));
        }
    };

    // 4A. 系统属性与 Build 独占段
    if route.build {
        push_kv(&mut lines, "BUILD:MODEL", &tpl.model);
        push_kv(&mut lines, "BUILD:BRAND", &tpl.brand);
        push_kv(&mut lines, "BUILD:MANUFACTURER", &tpl.manufacturer);
        push_kv(&mut lines, "BUILD:DEVICE", &tpl.device);
        push_kv(&mut lines, "BUILD:PRODUCT", &tpl.product);
        push_kv(&mut lines, "BUILD:HARDWARE", &tpl.hardware);
        push_kv(&mut lines, "BUILD:BOARD", &tpl.board);
        push_kv(&mut lines, "BUILD:BOOTLOADER", &tpl.bootloader);
        push_kv(&mut lines, "BUILD:ID", &tpl.build_id);
        push_kv(&mut lines, "BUILD:DISPLAY", &tpl.display_id);
        push_kv(&mut lines, "BUILD:HOST", &tpl.build_host);
        push_kv(&mut lines, "BUILD:USER", &tpl.build_user);
        push_kv(&mut lines, "BUILD:FINGERPRINT", &tpl.fingerprint);

        // Android 15+ 认证身份字段（留空不输出，填写则与其他字段一致）
        push_kv(&mut lines, "BUILD:BRAND_FOR_ATTESTATION", &tpl.brand_for_attestation);
        push_kv(&mut lines, "BUILD:MANUFACTURER_FOR_ATTESTATION", &tpl.manufacturer_for_attestation);
        push_kv(&mut lines, "BUILD:MODEL_FOR_ATTESTATION", &tpl.model_for_attestation);
        push_kv(&mut lines, "BUILD:DEVICE_FOR_ATTESTATION", &tpl.device_for_attestation);
        push_kv(&mut lines, "BUILD:PRODUCT_FOR_ATTESTATION", &tpl.product_for_attestation);

        if let Some((b_type, b_tags)) = parse_fingerprint_type_tags(&tpl.fingerprint) {
            push_kv(&mut lines, "BUILD:TYPE", b_type);
            push_kv(&mut lines, "BUILD:TAGS", b_tags);
            push_prop(&mut lines, "ro.build.type", b_type, false);
            push_prop(&mut lines, "ro.build.tags", b_tags, false);
        }

        if let Ok(bt_ms) = tpl.build_time.trim().parse::<i64>() {
            if bt_ms > 0 {
                push_kv(&mut lines, "BUILD:TIME", &bt_ms.to_string());
                push_prop(&mut lines, "ro.build.date.utc", &(bt_ms / 1000).to_string(), false);
            }
        }

        let abi_list: Vec<&str> = tpl
            .supported_abis
            .split(',')
            .map(|s| s.trim())
            .filter(|s| !s.is_empty())
            .collect();
        if !abi_list.is_empty() {
            let abis_joined = abi_list.join(",");
            let abis_64: Vec<&str> = abi_list
                .iter()
                .copied()
                .filter(|a| a.contains("64"))
                .collect();
            let abis_32: Vec<&str> = abi_list
                .iter()
                .copied()
                .filter(|a| !a.contains("64"))
                .collect();

            push_kv(&mut lines, "BUILD:SUPPORTED_ABIS", &abis_joined);
            push_prop(&mut lines, "ro.product.cpu.abi", abi_list[0], false);
            push_prop(&mut lines, "ro.product.cpu.abilist", &abis_joined, false);
            if !abis_64.is_empty() {
                let s64 = abis_64.join(",");
                push_kv(&mut lines, "BUILD:SUPPORTED_64_BIT_ABIS", &s64);
                push_prop(&mut lines, "ro.product.cpu.abilist64", &s64, false);
            }
            if !abis_32.is_empty() {
                let s32 = abis_32.join(",");
                push_kv(&mut lines, "BUILD:SUPPORTED_32_BIT_ABIS", &s32);
                push_prop(&mut lines, "ro.product.cpu.abilist32", &s32, false);
            }
        }

        push_kv(&mut lines, "VERSION:INCREMENTAL", &tpl.incremental);
        push_kv(&mut lines, "VERSION:SECURITY_PATCH", &tpl.security_patch);
        if effective_sdk_spoof {
            push_kv(&mut lines, "VERSION:SDK_INT", &tpl.sdk_int);
            push_kv(&mut lines, "VERSION:RELEASE", &tpl.release);
        }

        for part in &["", "system.", "vendor.", "odm.", "product.", "system_ext."] {
            let is_partition_variant = !part.is_empty();
            push_prop(&mut lines, &format!("ro.product.{}model", part), &tpl.model, is_partition_variant);
            push_prop(&mut lines, &format!("ro.product.{}brand", part), &tpl.brand, is_partition_variant);
            push_prop(&mut lines, &format!("ro.product.{}manufacturer", part), &tpl.manufacturer, is_partition_variant);
            push_prop(&mut lines, &format!("ro.product.{}device", part), &tpl.device, is_partition_variant);
            push_prop(&mut lines, &format!("ro.product.{}name", part), &tpl.product, is_partition_variant);
            push_prop(&mut lines, &format!("ro.{}build.id", part), &tpl.build_id, is_partition_variant);
            push_prop(&mut lines, &format!("ro.{}build.display.id", part), &tpl.display_id, is_partition_variant);
            push_prop(&mut lines, &format!("ro.{}build.version.incremental", part), &tpl.incremental, is_partition_variant);
            push_prop(&mut lines, &format!("ro.{}build.fingerprint", part), &tpl.fingerprint, is_partition_variant);
        }
        for part in &["", "vendor.", "odm."] {
            let is_partition_variant = !part.is_empty();
            push_prop(
                &mut lines,
                &format!("ro.product.{}brand_for_attestation", part),
                &tpl.brand_for_attestation,
                is_partition_variant,
            );
            push_prop(
                &mut lines,
                &format!("ro.product.{}manufacturer_for_attestation", part),
                &tpl.manufacturer_for_attestation,
                is_partition_variant,
            );
            push_prop(
                &mut lines,
                &format!("ro.product.{}model_for_attestation", part),
                &tpl.model_for_attestation,
                is_partition_variant,
            );
            push_prop(
                &mut lines,
                &format!("ro.product.{}device_for_attestation", part),
                &tpl.device_for_attestation,
                is_partition_variant,
            );
            push_prop(
                &mut lines,
                &format!("ro.product.{}name_for_attestation", part),
                &tpl.product_for_attestation,
                is_partition_variant,
            );
        }
        push_prop(&mut lines, "ro.product.build.id", &tpl.build_id, true);
        push_prop(&mut lines, "ro.product.build.fingerprint", &tpl.fingerprint, true);
        push_prop(&mut lines, "ro.product.build.version.incremental", &tpl.incremental, true);
        push_prop(&mut lines, "ro.build.product", &tpl.device, true);
        push_prop(&mut lines, "ro.product.board", &tpl.board, false);
        push_prop(&mut lines, "ro.board.platform", &tpl.board, false);
        push_prop(&mut lines, "ro.hardware", &tpl.hardware, false);
        push_prop(&mut lines, "ro.boot.hardware", &tpl.hardware, true);
        push_prop(&mut lines, "ro.bootloader", &tpl.bootloader, false);
        push_prop(&mut lines, "ro.boot.bootloader", &tpl.bootloader, true);
        push_prop(&mut lines, "ro.build.characteristics", &tpl.characteristics, false);
        push_prop(&mut lines, "ro.build.host", &tpl.build_host, false);
        push_prop(&mut lines, "ro.build.user", &tpl.build_user, false);
        push_prop(&mut lines, "ro.build.version.security_patch", &tpl.security_patch, false);
        push_prop(&mut lines, "ro.vendor.build.security_patch", &tpl.security_patch, true);

        if effective_sdk_spoof {
            for part in &["", "system.", "vendor.", "odm.", "product.", "system_ext."] {
                let is_partition_variant = !part.is_empty();
                push_prop(&mut lines, &format!("ro.{}build.version.release", part), &tpl.release, is_partition_variant);
                push_prop(&mut lines, &format!("ro.{}build.version.sdk", part), &tpl.sdk_int, is_partition_variant);
            }
        }
    }

    // 4B. CPU 拓扑与频率独占属性段
    if route.cpu {
        push_kv(&mut lines, "BUILD:SOC_MANUFACTURER", &tpl.soc_manufacturer);
        push_kv(&mut lines, "BUILD:SOC_MODEL", &tpl.soc_model);
        push_prop(&mut lines, "ro.soc.manufacturer", &tpl.soc_manufacturer, false);
        push_prop(&mut lines, "ro.soc.model", &tpl.soc_model, false);
    }

    // 4C. 内存与内核信息独占属性段
    if route.mem {
        let ddr_type = tpl.ddr_type.trim();
        let ddr_vendor = tpl.ddr_vendor.trim();
        if ram_gb > 0 {
            let ram_str = format!("{}GB", ram_gb);
            let ram_mb_str = (ram_gb * 1024).to_string();
            push_prop(&mut lines, "ro.boot.ddr_size", &ram_str, true);
            push_prop(&mut lines, "ro.boot.ramsize", &ram_str, true);
            push_prop(&mut lines, "ro.boot.memsize", &ram_str, true);
            push_prop(&mut lines, "ro.vendor.hw.ram", &ram_str, true);
            push_prop(&mut lines, "ro.product.ram", &ram_str, true);
            push_prop(&mut lines, "ro.config.ram_size", &ram_mb_str, true);
            push_prop(&mut lines, "ro.sys.ram_size", &ram_str, true);
            push_prop(&mut lines, "persist.sys.ram_size", &ram_str, true);

            if !ddr_vendor.is_empty() && !ddr_type.is_empty() {
                let ddr_full = format!("{},{},{}", ram_str, ddr_vendor, ddr_type);
                push_prop(&mut lines, "ro.boot.hardware.ddr", &ddr_full, true);
                push_prop(&mut lines, "ro.boot.ddr_info", &ddr_full, true);
                push_prop(&mut lines, "ro.hardware.ddr", &ddr_full, true);
            }
        }
        if !ddr_type.is_empty() {
            push_prop(&mut lines, "ro.boot.ddr_type", ddr_type, true);
        }
    }

    // 4D. 用户显式自定义属性（已加 PROP_CUSTOM: / PROP_CUSTOM_EMPTY: 域前缀）
    for line in explicit_custom_lines {
        lines.push(line);
    }

    lines.join("\n") + "\n"
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::models::AppOverrides;

    fn sample_tpl() -> DeviceTemplate {
        DeviceTemplate {
            id: "x15p".into(),
            name: "Xiaomi 15 Pro".into(),
            model: "2410DPN6CC".into(),
            brand: "Xiaomi".into(),
            manufacturer: "Xiaomi".into(),
            device: "haotian".into(),
            product: "haotian".into(),
            board: "sun".into(),
            hardware: "qcom".into(),
            characteristics: "tablet".into(),
            brand_for_attestation: "Xiaomi".into(),
            model_for_attestation: "2410DPN6CC".into(),
            product_for_attestation: "haotian".into(),
            release: "15".into(),
            sdk_int: "35".into(),
            soc_manufacturer: "Qualcomm".into(),
            soc_model: "SM8750-AB".into(),
            cpu_hardware: "Qualcomm Technologies, Inc SM8750".into(),
            cpu_cores: 8,
            cpu_max_freq: 4320000,
            cpu_clusters: "0-5:614400:3532800:0x001:0x51;6-7:806400:4320000:0x001:0x51".into(),
            ram_gb: 16,
            ddr_type: "LPDDR5X".into(),
            ddr_vendor: "SKhynix".into(),
            kernel_release: "6.6.30-android15".into(),
            kernel_version: "#1 SMP PREEMPT".into(),
            gl_vendor: "Qualcomm".into(),
            gl_renderer: "Adreno (TM) 830".into(),
            custom_props: "ro.product.odm.model=CUSTOM_ODM\nro.debuggable=0\nro.empty.flag=__EMPTY__\nro.blank.flag=\nMETA:ENABLE_GL=1\nGLES:REFRESH_RATE=144\nVFS:RAM_GB=32\nPROP_PATCH:ro.fake.k=1".into(),
            ..DeviceTemplate::default()
        }
    }

    fn base_route() -> AppRoute {
        AppRoute {
            pkg_name: "com.test.app".into(),
            tpl_id: "x15p".into(),
            build: true,
            prop_mode: "cow".into(),
            cow_prop: true,
            gl: false,
            gpu_mode: "safe".into(),
            vfs: false,
            vfs_mode: "off".into(),
            cpu: false,
            cpu_mode: "minimal".into(),
            mem: false,
            vfs_nodes: false,
            probe: false,
            sdk_spoof: false,
            hdr_spoof: false,
            refresh_rate: 0,
            mount_ns: false,
            process_scope: "smart".into(),
            process_rules: String::new(),
            overrides: AppOverrides::default(),
        }
    }

    #[test]
    fn test_scheme_a_protocol_isolation_and_attestation() {
        let tpl = sample_tpl();
        let mut r = base_route();
        r.normalize();
        let conf = compile_modular_conf(&tpl, &r);

        assert!(conf.contains("META:CONF_SCHEMA=2\n"));
        assert!(conf.contains("META:ENABLE_BUILD=1\n"));
        assert!(conf.contains("META:ENABLE_GL=0\n"));
        assert!(conf.contains("PROP:ro.product.model=2410DPN6CC\n"));
        assert!(conf.contains("PROP:ro.build.characteristics=tablet\n"));
        assert!(conf.contains("PROP_PATCH:ro.product.vendor.model=2410DPN6CC\n"));
        assert!(!conf.contains("PROP_PATCH:ro.product.odm.model="));
        assert!(conf.contains("PROP_CUSTOM:ro.product.odm.model=CUSTOM_ODM\n"));
        assert!(conf.contains("PROP_CUSTOM:ro.debuggable=0\n"));
        assert!(conf.contains("PROP_CUSTOM_EMPTY:ro.empty.flag=1\n"));
        assert!(conf.contains("PROP_CUSTOM_EMPTY:ro.blank.flag=1\n"));

        // Attestation 字段：填写则输出，留空不输出
        assert!(conf.contains("BUILD:BRAND_FOR_ATTESTATION=Xiaomi\n"));
        assert!(conf.contains("BUILD:MODEL_FOR_ATTESTATION=2410DPN6CC\n"));
        assert!(conf.contains("BUILD:PRODUCT_FOR_ATTESTATION=haotian\n"));
        assert!(conf.contains("PROP:ro.product.brand_for_attestation=Xiaomi\n"));
        assert!(conf.contains("PROP:ro.product.name_for_attestation=haotian\n"));
        assert!(conf.contains("PROP_PATCH:ro.product.vendor.name_for_attestation=haotian\n"));
        assert!(!conf.contains("BUILD:MANUFACTURER_FOR_ATTESTATION="));
        assert!(!conf.contains("BUILD:DEVICE_FOR_ATTESTATION="));
        assert!(!conf.contains("manufacturer_for_attestation"));
        assert!(!conf.contains("device_for_attestation"));

        // 注入控制前缀绝不出现在输出中
        assert!(!conf.contains("META:ENABLE_GL=1\n"));
        assert!(!conf.contains("GLES:REFRESH_RATE=144\n"));
        assert!(!conf.contains("VFS:RAM_GB=32\n"));
        assert!(!conf.contains("PROP_PATCH:ro.fake.k=1\n"));
    }

    #[test]
    fn test_gpu_only_never_activates_vfs() {
        let tpl = sample_tpl();
        let mut r = base_route();
        r.build = false;
        r.gl = true;
        r.vfs_mode = "mount_ns".into();
        r.normalize();

        assert!(!r.has_any_file_domain());
        let conf = compile_modular_conf(&tpl, &r);
        assert!(conf.contains("META:ENABLE_GL=1\n"));
        assert!(conf.contains("META:VFS_MODE=off\n"));
        assert!(conf.contains("META:ENABLE_VFS=0\n"));
        assert!(conf.contains("META:ENABLE_MOUNT_NS=0\n"));
        assert!(conf.contains("GLES:RENDERER=Adreno (TM) 830\n"));
    }

    #[test]
    fn test_cpu_only_with_file_engine_off_vs_mount_ns() {
        let tpl = sample_tpl();
        let mut r = base_route();
        r.build = false;
        r.cpu = true;
        r.cpu_mode = "minimal".into();
        r.vfs_mode = "off".into();
        r.normalize();

        let conf_off = compile_modular_conf(&tpl, &r);
        assert!(conf_off.contains("BUILD:SOC_MODEL=SM8750-AB\n"));
        assert!(conf_off.contains("PROP:ro.soc.model=SM8750-AB\n"));
        assert!(!conf_off.contains("VFS:CPU_CORES="));

        r.vfs_mode = "mount_ns".into();
        r.normalize();
        let conf_ns = compile_modular_conf(&tpl, &r);
        assert!(conf_ns.contains("META:VFS_MODE=mount_ns\n"));
        assert!(conf_ns.contains("VFS:CPU_CORES=8\n"));
    }
}
