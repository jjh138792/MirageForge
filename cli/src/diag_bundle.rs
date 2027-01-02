// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

use crate::daemon;
use crate::db;
use crate::device_info::collect_host_device_info;
use crate::ipc;
use crate::models::*;
use crate::store::StoreEngine;
use std::collections::BTreeMap;
use std::fs::{self, File};
use std::io::{self, Write};
use std::os::unix::fs::PermissionsExt;
use std::path::Path;
use std::process::Command;
use zip::write::SimpleFileOptions;
use zip::{CompressionMethod, ZipWriter};

const MODULE_ROOT_DIR: &str = "/data/adb/modules/mirage_forge";
const MODULES_DIR: &str = "/data/adb/modules";

fn run_cmd_stdout(bin: &str, args: &[&str]) -> String {
    Command::new(bin)
        .args(args)
        .output()
        .ok()
        .map(|o| String::from_utf8_lossy(&o.stdout).to_string())
        .unwrap_or_default()
}

fn read_prop_val(key: &str) -> String {
    run_cmd_stdout("getprop", &[key]).trim().to_string()
}

fn collect_installed_zygisk_abis() -> Vec<String> {
    let mut abis = Vec::new();
    let zygisk_dir = Path::new(MODULE_ROOT_DIR).join("zygisk");
    if let Ok(rd) = fs::read_dir(zygisk_dir) {
        for ent in rd.flatten() {
            if let Some(name) = ent.file_name().to_str() {
                if let Some(abi) = name.strip_suffix(".so") {
                    abis.push(abi.to_string());
                }
            }
        }
    }
    abis.sort();
    abis
}

fn build_header_txt(store: &StoreEngine) -> String {
    let host = collect_host_device_info();
    let ping = ipc::ping_daemon();
    let daemon_cfg = ipc::get_daemon_settings().unwrap_or_else(daemon::load_daemon_settings);
    let (db_ver, db_size) = db::db_schema_and_size();
    let zygisk_abis = collect_installed_zygisk_abis();
    let host_abilist = read_prop_val("ro.product.cpu.abilist");

    let mut out = String::with_capacity(2048);
    out.push_str("=== MirageForge Diagnostic Header ===\n");
    out.push_str(&format!(
        "Module Version : v{} (code {})\n",
        store.meta.version, store.meta.version_code
    ));
    out.push_str(&format!("CLI Arch       : {}\n", std::env::consts::ARCH));
    out.push_str(&format!(
        "Zygisk ABIs    : {}\n",
        if zygisk_abis.is_empty() {
            "(none detected)".to_string()
        } else {
            zygisk_abis.join(", ")
        }
    ));
    out.push_str(&format!(
        "Host ABI List  : {}\n",
        if host_abilist.is_empty() { "-" } else { &host_abilist }
    ));
    out.push_str("\n[Host Environment]\n");
    out.push_str(&format!(
        "Device         : {} {} ({}) | Market: {}\n",
        host.brand, host.model, host.device, host.market_name
    ));
    out.push_str(&format!(
        "Android        : {} (SDK {}) | Patch: {}\n",
        host.android_release, host.sdk_int, host.security_patch
    ));
    out.push_str(&format!(
        "Kernel         : {} ({})\n",
        host.kernel_release, host.arch
    ));
    out.push_str(&format!(
        "CPU            : {} ({} cores | {})\n",
        host.cpu_hardware, host.cpu_cores, host.cpu_clusters
    ));
    out.push_str(&format!("GPU            : {}\n", host.gpu_renderer));
    out.push_str(&format!("RAM            : {} GB\n", host.ram_gb));
    out.push_str(&format!(
        "Root Manager   : {} {}\n",
        host.root_manager, host.root_version
    ));
    out.push_str(&format!(
        "Zygisk Impl    : {} {}\n",
        host.zygisk_impl, host.zygisk_version
    ));
    out.push_str("\n[MirageForge Runtime]\n");
    out.push_str(&format!(
        "SQLite DB      : mirage.db (schema v{}, {} KB)\n",
        db_ver,
        (db_size + 1023) / 1024
    ));
    out.push_str(&format!(
        "Templates      : {} | Active Routes: {} | Auto-Spoof: {}\n",
        store.templates.len(),
        store.routes.len(),
        if store.auto_spoof.enabled {
            format!("ON ({})", store.auto_spoof.tpl_id)
        } else {
            "OFF".to_string()
        }
    ));
    if let Some(p) = ping {
        out.push_str(&format!(
            "Daemon         : RUNNING (PID={}, uptime={}s, cachedApps={}, liblog={}, trackedPids={}, dmesgMirror={})\n",
            p.pid, p.uptime_sec, p.cached_apps, p.liblog_active, p.tracked_pids, p.dmesg_mirror
        ));
    } else {
        out.push_str(&format!(
            "Daemon         : NOT READY (dmesgMirror={})\n",
            daemon_cfg.dmesg_mirror
        ));
    }
    out
}

fn build_modules_txt() -> String {
    let mut out = String::from("=== Installed Root Modules (/data/adb/modules) ===\n");
    let rd = match fs::read_dir(MODULES_DIR) {
        Ok(d) => d,
        Err(e) => {
            out.push_str(&format!("(failed to read {}: {})\n", MODULES_DIR, e));
            return out;
        }
    };

    let mut rows: Vec<String> = Vec::new();
    for ent in rd.flatten() {
        let dir = ent.path();
        if !dir.is_dir() {
            continue;
        }
        let dir_name = ent.file_name().to_string_lossy().to_string();
        let mut flags = Vec::new();
        if dir.join("remove").exists() {
            flags.push("REMOVE");
        }
        if dir.join("disable").exists() {
            flags.push("DISABLED");
        } else {
            flags.push("ENABLED");
        }
        if dir.join("skip_mount").exists() {
            flags.push("SKIP_MOUNT");
        }

        let mut kv = BTreeMap::new();
        if let Ok(raw) = fs::read_to_string(dir.join("module.prop")) {
            for line in raw.lines() {
                if let Some((k, v)) = line.trim().split_once('=') {
                    kv.insert(k.trim().to_string(), v.trim().to_string());
                }
            }
        }
        let id = kv.get("id").map(|s| s.as_str()).unwrap_or(&dir_name);
        let name = kv.get("name").map(|s| s.as_str()).unwrap_or("-");
        let ver = kv.get("version").map(|s| s.as_str()).unwrap_or("-");
        let code = kv.get("versionCode").map(|s| s.as_str()).unwrap_or("-");
        let author = kv.get("author").map(|s| s.as_str()).unwrap_or("-");

        rows.push(format!(
            "[{}] {} | {} | {} ({}) | by {}",
            flags.join(","),
            id,
            name,
            ver,
            code,
            author
        ));
    }

    rows.sort();
    if rows.is_empty() {
        out.push_str("(no modules found)\n");
    } else {
        for r in rows {
            out.push_str(&r);
            out.push('\n');
        }
    }
    out
}

fn build_props_txt() -> String {
    let raw = run_cmd_stdout("getprop", &[]);
    if raw.trim().is_empty() {
        return "(getprop returned empty)\n".to_string();
    }
    let mut lines: Vec<&str> = raw.lines().filter(|l| !l.trim().is_empty()).collect();
    lines.sort_unstable();
    let mut out = String::with_capacity(raw.len() + 64);
    for l in lines {
        out.push_str(l);
        out.push('\n');
    }
    out
}

fn build_runtime_status_json() -> String {
    let map = ipc::call_daemon("status.get", serde_json::json!({}), 200)
        .and_then(|r| if r.ok { r.data } else { None })
        .and_then(|d| serde_json::from_value::<BTreeMap<String, RuntimeStatusEntry>>(d).ok())
        .unwrap_or_else(StoreEngine::load_runtime_status);
    serde_json::to_string_pretty(&map).unwrap_or_else(|_| "{}".to_string()) + "\n"
}

fn write_zip_bytes<W: Write + io::Seek>(
    zip: &mut ZipWriter<W>,
    entry_name: &str,
    data: &[u8],
    opts: SimpleFileOptions,
) -> io::Result<()> {
    zip.start_file(entry_name, opts)
        .map_err(|e| io::Error::new(io::ErrorKind::Other, e))?;
    zip.write_all(data)
}

fn copy_file_into_zip<W: Write + io::Seek>(
    zip: &mut ZipWriter<W>,
    src_path: &Path,
    entry_name: &str,
    opts: SimpleFileOptions,
) -> io::Result<()> {
    if !src_path.is_file() {
        return Ok(());
    }
    let mut f = File::open(src_path)?;
    zip.start_file(entry_name, opts)
        .map_err(|e| io::Error::new(io::ErrorKind::Other, e))?;
    io::copy(&mut f, zip)?;
    Ok(())
}

fn copy_dir_files_into_zip<W: Write + io::Seek>(
    zip: &mut ZipWriter<W>,
    src_dir: &Path,
    zip_prefix: &str,
    skip_dot_files: bool,
    opts: SimpleFileOptions,
) -> io::Result<()> {
    let rd = match fs::read_dir(src_dir) {
        Ok(d) => d,
        Err(_) => return Ok(()),
    };
    let mut files: Vec<(String, std::path::PathBuf)> = Vec::new();
    for ent in rd.flatten() {
        let p = ent.path();
        if !p.is_file() {
            continue;
        }
        let name = ent.file_name().to_string_lossy().to_string();
        if skip_dot_files && name.starts_with('.') {
            continue;
        }
        files.push((name, p));
    }
    files.sort_by(|a, b| a.0.cmp(&b.0));

    for (name, path) in files {
        let entry = format!("{}/{}", zip_prefix, name);
        let _ = copy_file_into_zip(zip, &path, &entry, opts);
    }
    Ok(())
}

pub fn export_diagnostic_bundle_zip(store: &StoreEngine, out_path: &str) -> bool {
    if out_path.is_empty() || out_path.contains("..") || !out_path.starts_with('/') {
        return false;
    }
    if let Some(parent) = Path::new(out_path).parent() {
        let _ = fs::create_dir_all(parent);
    }

    let tmp_path = format!("{}.tmp", out_path);
    let file = match File::create(&tmp_path) {
        Ok(f) => f,
        Err(_) => return false,
    };

    let opts = SimpleFileOptions::default()
        .compression_method(CompressionMethod::Deflated)
        .unix_permissions(0o644);

    let mut zip = ZipWriter::new(file);
    let res = (|| -> io::Result<()> {
        // 1. 根目录基础信息
        write_zip_bytes(&mut zip, "header.txt", build_header_txt(store).as_bytes(), opts)?;
        write_zip_bytes(&mut zip, "modules.txt", build_modules_txt().as_bytes(), opts)?;
        write_zip_bytes(&mut zip, "props.txt", build_props_txt().as_bytes(), opts)?;

        // 2. apps/ 直接复制 /data/adb/mirage_forge/apps/*.conf（跳过 .sync_stamp）
        copy_dir_files_into_zip(&mut zip, Path::new(APPS_DIR), "apps", true, opts)?;

        // 3. logs/
        copy_file_into_zip(&mut zip, Path::new(FLIGHT_LOG_FILE), "logs/flight_log.jsonl", opts)?;
        copy_file_into_zip(&mut zip, Path::new(PROBE_LOG_FILE), "logs/probe_events.log", opts)?;
        copy_file_into_zip(&mut zip, Path::new(CRASH_LOG_FILE), "logs/crash_events.log", opts)?;
        write_zip_bytes(
            &mut zip,
            "logs/runtime_status.json",
            build_runtime_status_json().as_bytes(),
            opts,
        )?;

        // 4. logs/sessions/ 直接复制 /data/adb/mirage_forge/sessions/ 下全部文件
        copy_dir_files_into_zip(&mut zip, Path::new(SESSIONS_DIR), "logs/sessions", true, opts)?;

        zip.finish()
            .map_err(|e| io::Error::new(io::ErrorKind::Other, e))?;
        Ok(())
    })();

    if res.is_err() {
        let _ = fs::remove_file(&tmp_path);
        return false;
    }

    let _ = fs::set_permissions(&tmp_path, fs::Permissions::from_mode(0o644));
    if fs::rename(&tmp_path, out_path).is_err() {
        let _ = fs::remove_file(&tmp_path);
        return false;
    }
    true
}
