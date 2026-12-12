// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

use crate::db;
use crate::device_info::collect_host_device_info;
use crate::fs_atomic::{is_safe_token, read_file_str, truncate_file, write_file_atomic};
use crate::ipc;
use crate::models::*;
use crate::store::StoreEngine;
use serde::{Deserialize, Serialize};
use std::collections::{HashMap, HashSet};
use std::fs::{self, OpenOptions};
use std::io::Write;
use std::process::Command;

const STAGE_DEFS: &[(&str, &str)] = &[
    ("1_config", "配置装载"),
    ("2_prop_engine", "属性引擎"),
    ("3_vfs_mountns", "VFS 挂载"),
    ("4_got_plt", "GOT/PLT"),
    ("5_java_binder", "Java/Binder"),
    ("6_verdict", "驻留裁决"),
];

const NOISE_PROP_PREFIXES: &[&str] = &[
    "dalvik.vm.",
    "persist.debug.",
    "debug.",
    "log.tag.",
    "ro.lmk.",
    "ro.mediacodec.",
    "ro.input.",
    "ro.view.",
    "persist.traced.",
    "persist.device_config.",
    "persist.sys.timezone",
    "ro.camera.sound.forced",
    "ro.treble.",
    "ro.apex.",
    "ro.boot.dynamic_partitions",
    "ro.build.ab_update",
    "ro.boot.slot_suffix",
    "ro.boot.avb_version",
    "persist.sys.usb.config",
];

const HIGH_VALUE_HW_PREFIXES: &[&str] = &[
    "ro.product.",
    "ro.soc.",
    "ro.vendor.soc.",
    "ro.hardware.",
    "ro.board.",
    "ro.boot.hardware",
    "ro.boot.bootdevice",
    "ro.boot.boot_devices",
    "ro.mi.",
    "ro.miui.",
    "ro.vivo.",
    "ro.oppo.",
    "ro.vendor.oplus.",
    "ro.build.oplus",
    "ro.build.characteristics",
    "ro.build.fingerprint",
    "ro.gfx.",
    "ro.vulkan.",
    "sys.panel.",
    "ro.strongbox.",
];

#[derive(Debug, Clone, Serialize)]
pub struct FlightStageSummary {
    pub phase: String,
    pub label: String,
    pub status: String, // "ok" | "warn" | "err" | "info" | "pending"
    pub result: String,
    pub errno: i32,
    #[serde(rename = "dtMs")]
    pub dt_ms: u32,
    pub target: String,
    pub detail: String,
}

#[derive(Debug, Clone, Serialize)]
pub struct FlightEventItem {
    pub ts: i64,
    #[serde(rename = "dtMs")]
    pub dt_ms: u32,
    pub phase: String,
    pub level: String,
    pub domain: String,
    pub action: String,
    pub target: String,
    pub result: String,
    pub errno: i32,
    pub detail: String,
    #[serde(skip_serializing_if = "String::is_empty")]
    pub stack: String,
    pub count: u32,
    pub noise: bool,
    #[serde(rename = "highValue")]
    pub high_value: bool,
}

#[derive(Debug, Clone, Serialize)]
pub struct FlightSession {
    pub sid: String,
    pub pkg: String,
    pub proc: String,
    pub pid: i32,
    #[serde(rename = "startedAt")]
    pub started_at: i64,
    #[serde(rename = "updatedAt")]
    pub updated_at: i64,
    #[serde(rename = "totalMs")]
    pub total_ms: u32,
    #[serde(rename = "zeroResidence")]
    pub zero_residence: bool,
    pub blockers: Vec<String>,
    #[serde(rename = "hasWarnings")]
    pub has_warnings: bool,
    #[serde(rename = "hasErrors")]
    pub has_errors: bool,
    pub stages: Vec<FlightStageSummary>,
    pub warnings: Vec<FlightEventItem>,
    #[serde(rename = "unmappedHigh")]
    pub unmapped_high: Vec<FlightEventItem>,
    #[serde(rename = "unmappedOther")]
    pub unmapped_other: Vec<FlightEventItem>,
    #[serde(rename = "noiseCount")]
    pub noise_count: u32,
    #[serde(rename = "runtimeEvents")]
    pub runtime_events: Vec<FlightEventItem>,
}

#[derive(Debug, Deserialize)]
pub struct CapturePropInput {
    pub key: String,
    pub val: String,
}

pub struct ProbeDoctor;

impl ProbeDoctor {
    pub fn is_noise_target(domain: &str, target: &str) -> bool {
        if !domain.contains("UNMAPPED") && !domain.contains("PROP") {
            return false;
        }
        let lower = target.to_ascii_lowercase();
        NOISE_PROP_PREFIXES.iter().any(|&p| lower.starts_with(p))
    }

    pub fn is_high_value_hw_target(target: &str) -> bool {
        let lower = target.to_ascii_lowercase();
        HIGH_VALUE_HW_PREFIXES.iter().any(|&p| lower.starts_with(p))
    }

    fn map_level_to_status(level: &str) -> &'static str {
        match level.to_ascii_uppercase().as_str() {
            "ERR" | "ERROR" => "err",
            "WARN" | "WARNING" => "warn",
            "OK" => "ok",
            "INFO" => "info",
            _ => "info",
        }
    }

    fn extract_kv_token<'a>(detail: &'a str, key: &str) -> Option<&'a str> {
        let prefix = format!("{}=", key);
        for tok in detail.split_whitespace() {
            if let Some(val) = tok.strip_prefix(&prefix) {
                if !val.is_empty() {
                    return Some(val);
                }
            }
        }
        None
    }

    pub fn fetch_recent_flight_events(limit: usize) -> Vec<FlightLogEvent> {
        let capped = limit.clamp(1, 1000);
        if let Some(events) = ipc::call_daemon(
            "log.query",
            serde_json::json!({ "pkg": "", "sid": "", "limit": capped }),
            250,
        )
        .and_then(|r| if r.ok { r.data } else { None })
        .and_then(|d| serde_json::from_value::<Vec<FlightLogEvent>>(d).ok())
        {
            return events;
        }

        let raw = read_file_str(FLIGHT_LOG_FILE);
        let mut rows = Vec::new();
        for line in raw.lines().rev() {
            let tr = line.trim();
            if tr.is_empty() {
                continue;
            }
            if let Ok(ev) = serde_json::from_str::<FlightLogEvent>(tr) {
                rows.push(ev);
                if rows.len() >= capped {
                    break;
                }
            }
        }
        rows
    }

    fn push_dedup_event(list: &mut Vec<FlightEventItem>, item: FlightEventItem, cap: usize) {
        if let Some(prev) = list.iter_mut().find(|p| {
            p.domain == item.domain
                && p.action == item.action
                && p.target == item.target
                && p.result == item.result
        }) {
            prev.count = prev.count.saturating_add(item.count.max(1));
            prev.ts = prev.ts.max(item.ts);
            if prev.stack.is_empty() && !item.stack.is_empty() {
                prev.stack = item.stack;
            }
            return;
        }
        if list.len() < cap {
            list.push(item);
        }
    }

    /// 将飞行记录仪事件按冷启动会话 (sid) 聚合为 6 阶段诊断管线
    pub fn query_flight_sessions(filter_query: &str, max_sessions: usize) -> Vec<FlightSession> {
        let mut raw_events = Self::fetch_recent_flight_events(1000);
        // log.query 返回倒序，反转为正序按时间重放构建因果账本
        raw_events.reverse();

        let mut sessions_map: HashMap<String, FlightSession> = HashMap::new();

        for ev in raw_events {
            let sid = if ev.sid.is_empty() {
                format!("pid-{}", ev.pid)
            } else {
                ev.sid.clone()
            };

            let sess = sessions_map.entry(sid.clone()).or_insert_with(|| {
                let stages = STAGE_DEFS
                    .iter()
                    .map(|(phase, label)| FlightStageSummary {
                        phase: (*phase).to_string(),
                        label: (*label).to_string(),
                        status: "pending".into(),
                        result: "PENDING".into(),
                        errno: 0,
                        dt_ms: 0,
                        target: String::new(),
                        detail: String::new(),
                    })
                    .collect();

                FlightSession {
                    sid,
                    pkg: ev.pkg.clone(),
                    proc: if ev.proc.is_empty() {
                        ev.pkg.clone()
                    } else {
                        ev.proc.clone()
                    },
                    pid: ev.pid,
                    started_at: ev.ts,
                    updated_at: ev.ts,
                    total_ms: 0,
                    zero_residence: false,
                    blockers: Vec::new(),
                    has_warnings: false,
                    has_errors: false,
                    stages,
                    warnings: Vec::new(),
                    unmapped_high: Vec::new(),
                    unmapped_other: Vec::new(),
                    noise_count: 0,
                    runtime_events: Vec::new(),
                }
            });

            if ev.ts > 0 {
                if sess.started_at == 0 || ev.ts < sess.started_at {
                    sess.started_at = ev.ts;
                }
                if ev.ts > sess.updated_at {
                    sess.updated_at = ev.ts;
                }
            }
            if sess.proc.is_empty() && !ev.proc.is_empty() {
                sess.proc = ev.proc.clone();
            }

            let status_str = Self::map_level_to_status(&ev.level);
            let is_stage = STAGE_DEFS.iter().position(|(p, _)| *p == ev.phase);

            if let Some(idx) = is_stage {
                let st = &mut sess.stages[idx];
                st.status = status_str.to_string();
                st.result = ev.result.clone();
                st.errno = ev.errno;
                st.dt_ms = ev.dt_ms;
                st.target = ev.target.clone();
                st.detail = ev.detail.clone();

                if ev.dt_ms > sess.total_ms {
                    sess.total_ms = ev.dt_ms;
                }
                if ev.phase == "6_verdict" {
                    sess.zero_residence = ev.result == "ZERO_RESIDENCE";
                    if let Some(ms_str) = Self::extract_kv_token(&ev.detail, "total_ms")
                        .or_else(|| Self::extract_kv_token(&ev.detail, "pre_ms"))
                    {
                        if let Ok(parsed_ms) = ms_str.parse::<u32>() {
                            sess.total_ms = parsed_ms;
                        }
                    }
                    if let Some(blk) = Self::extract_kv_token(&ev.detail, "blockers") {
                        sess.blockers = blk
                            .split(',')
                            .map(|s| s.trim())
                            .filter(|s| !s.is_empty() && *s != "NONE")
                            .map(|s| s.to_string())
                            .collect();
                    }
                }
                if status_str == "warn" {
                    sess.has_warnings = true;
                } else if status_str == "err" {
                    sess.has_errors = true;
                }

                if status_str == "warn" || status_str == "err" {
                    Self::push_dedup_event(
                        &mut sess.warnings,
                        FlightEventItem {
                            ts: ev.ts,
                            dt_ms: ev.dt_ms,
                            phase: ev.phase,
                            level: ev.level,
                            domain: ev.domain,
                            action: ev.action,
                            target: ev.target,
                            result: ev.result,
                            errno: ev.errno,
                            detail: ev.detail,
                            stack: ev.stack,
                            count: ev.count.max(1),
                            noise: false,
                            high_value: false,
                        },
                        60,
                    );
                }
                continue;
            }

            // 运行时探针 / 崩溃事件分类归档
            let is_unmapped =
                ev.domain.contains("UNMAPPED") || ev.result.eq_ignore_ascii_case("UNMAPPED");
            let noise = Self::is_noise_target(&ev.domain, &ev.target);
            let high_value = is_unmapped && !noise && Self::is_high_value_hw_target(&ev.target);

            let item = FlightEventItem {
                ts: ev.ts,
                dt_ms: ev.dt_ms,
                phase: ev.phase,
                level: ev.level,
                domain: ev.domain,
                action: ev.action,
                target: ev.target,
                result: ev.result,
                errno: ev.errno,
                detail: ev.detail,
                stack: ev.stack,
                count: ev.count.max(1),
                noise,
                high_value,
            };

            if status_str == "err" {
                sess.has_errors = true;
                Self::push_dedup_event(&mut sess.warnings, item.clone(), 60);
            } else if status_str == "warn" && !is_unmapped {
                sess.has_warnings = true;
                Self::push_dedup_event(&mut sess.warnings, item.clone(), 60);
            }

            if is_unmapped {
                if noise {
                    sess.noise_count = sess.noise_count.saturating_add(item.count);
                } else if high_value {
                    Self::push_dedup_event(&mut sess.unmapped_high, item, 120);
                } else {
                    Self::push_dedup_event(&mut sess.unmapped_other, item, 120);
                }
            } else if !noise {
                Self::push_dedup_event(&mut sess.runtime_events, item, 120);
            } else {
                sess.noise_count = sess.noise_count.saturating_add(item.count);
            }
        }

        let q = filter_query.trim().to_ascii_lowercase();
        let mut sessions: Vec<FlightSession> = sessions_map
            .into_values()
            .filter(|s| {
                if q.is_empty() {
                    return true;
                }
                s.pkg.to_ascii_lowercase().contains(&q)
                    || s.proc.to_ascii_lowercase().contains(&q)
                    || s.sid.to_ascii_lowercase().contains(&q)
                    || s.stages.iter().any(|st| {
                        st.result.to_ascii_lowercase().contains(&q)
                            || st.detail.to_ascii_lowercase().contains(&q)
                    })
                    || s.unmapped_high
                        .iter()
                        .any(|e| e.target.to_ascii_lowercase().contains(&q))
                    || s.unmapped_other
                        .iter()
                        .any(|e| e.target.to_ascii_lowercase().contains(&q))
                    || s.runtime_events.iter().any(|e| {
                        e.domain.to_ascii_lowercase().contains(&q)
                            || e.target.to_ascii_lowercase().contains(&q)
                            || e.detail.to_ascii_lowercase().contains(&q)
                    })
            })
            .collect();

        sessions.sort_by(|a, b| b.started_at.cmp(&a.started_at).then_with(|| b.pid.cmp(&a.pid)));
        sessions.truncate(max_sessions.clamp(1, 50));
        sessions
    }

    fn rotate_log_if_needed(path: &str) {
        if let Ok(meta) = fs::metadata(path) {
            if meta.len() > 2 * 1024 * 1024 {
                let raw = read_file_str(path);
                if raw.len() > 800 * 1024 {
                    if let Some(pos) = raw[raw.len() - 800 * 1024..].find('\n') {
                        let start = raw.len() - 800 * 1024 + pos + 1;
                        write_file_atomic(path, &raw[start..], 0o600);
                    }
                }
            }
        }
    }

    fn harvest_logcat_into_files() {
        let output = Command::new("logcat")
            .args(["-d", "-s", "MirageForge:W", "MirageForge:E", "MirageForge:I"])
            .output();

        let stdout = match output {
            Ok(out) if !out.stdout.is_empty() => String::from_utf8_lossy(&out.stdout).to_string(),
            _ => return,
        };

        let existing_probes = read_file_str(PROBE_LOG_FILE);
        let existing_crashes = read_file_str(CRASH_LOG_FILE);

        let mut known_probes: HashSet<&str> = existing_probes.lines().collect();
        let mut known_crashes: HashSet<&str> = existing_crashes.lines().collect();

        let mut new_probes = Vec::new();
        let mut new_crashes = Vec::new();

        for line in stdout.lines() {
            if let Some(pos) = line.find("[PROBE][") {
                let clean = line[pos..].trim();
                if !known_probes.contains(clean) {
                    known_probes.insert(clean);
                    new_probes.push(clean.to_string());
                }
            } else if let Some(pos) = line.find("[CRASH][") {
                let clean = line[pos..].trim();
                if !known_crashes.contains(clean) {
                    known_crashes.insert(clean);
                    new_crashes.push(clean.to_string());
                }
            }
        }

        if !new_probes.is_empty() {
            if let Ok(mut f) = OpenOptions::new().create(true).append(true).open(PROBE_LOG_FILE) {
                for p in new_probes {
                    let _ = writeln!(f, "{}", p);
                }
                let _ = f.sync_all();
            }
        }

        if !new_crashes.is_empty() {
            if let Ok(mut f) = OpenOptions::new().create(true).append(true).open(CRASH_LOG_FILE) {
                for c in new_crashes {
                    let _ = writeln!(f, "{}", c);
                }
                let _ = f.sync_all();
            }
        }
    }

    pub fn query_probe_logs(filter_pkg: &str, unmapped_only: bool, limit: usize) -> Vec<ProbeEvent> {
        Self::harvest_logcat_into_files();
        Self::rotate_log_if_needed(PROBE_LOG_FILE);
        let raw = read_file_str(PROBE_LOG_FILE);

        let mut events = Vec::new();
        let mut dedup = HashSet::new();
        let filter_lower = filter_pkg.to_ascii_lowercase();

        for line in raw.lines().rev() {
            if let Some(pos) = line.find("[PROBE][") {
                if let Some(ev) = Self::parse_probe_line(&line[pos..]) {
                    if unmapped_only && !ev.unmapped {
                        continue;
                    }
                    if !filter_lower.is_empty() {
                        let matched = ev.pkg.to_ascii_lowercase().contains(&filter_lower)
                            || ev.key.to_ascii_lowercase().contains(&filter_lower)
                            || ev.domain.to_ascii_lowercase().contains(&filter_lower)
                            || ev.stack.to_ascii_lowercase().contains(&filter_lower);
                        if !matched {
                            continue;
                        }
                    }
                    let sig = format!("{}|{}|{}|{}", ev.pkg, ev.domain, ev.key, ev.value);
                    if dedup.insert(sig) {
                        events.push(ev);
                        if events.len() >= limit {
                            break;
                        }
                    }
                }
            }
        }
        events
    }

    pub fn query_crash_logs(limit: usize) -> Vec<CrashEvent> {
        Self::harvest_logcat_into_files();
        Self::rotate_log_if_needed(CRASH_LOG_FILE);
        let raw = read_file_str(CRASH_LOG_FILE);
        let mut crashes = Vec::new();

        for line in raw.lines().rev() {
            if let Some(pos) = line.find("[CRASH][") {
                if let Some(ce) = Self::parse_crash_line(&line[pos..]) {
                    crashes.push(ce);
                    if crashes.len() >= limit {
                        break;
                    }
                }
            }
        }
        crashes
    }

    pub fn query_telemetry(limit: usize) -> Vec<TelemetryEvent> {
        let raw = read_file_str(LAUNCH_LOG_FILE);
        let mut list = Vec::new();

        for line in raw.lines().rev() {
            let tr = line.trim();
            if tr.is_empty() {
                continue;
            }
            let parts: Vec<&str> = tr.split('|').collect();
            if parts.len() >= 4 {
                list.push(TelemetryEvent {
                    timestamp: parts[0].parse::<i64>().unwrap_or(0),
                    pkg: parts[1].to_string(),
                    pid: parts[2].parse::<i32>().unwrap_or(0),
                    model: parts[3].to_string(),
                    gpu: parts.get(4).copied().unwrap_or("NativeGPU").to_string(),
                    ram: parts.get(5).copied().unwrap_or("Native").to_string(),
                });
                if list.len() >= limit {
                    break;
                }
            }
        }
        list
    }

    pub fn capture_property(store: &mut StoreEngine, pkg: &str, key: &str, val: &str) -> bool {
        let items = vec![CapturePropInput {
            key: key.to_string(),
            val: val.to_string(),
        }];
        Self::capture_properties_batch(store, pkg, &items) > 0
    }

    pub fn capture_properties_batch(
        store: &mut StoreEngine,
        pkg: &str,
        items: &[CapturePropInput],
    ) -> usize {
        if !is_safe_token(pkg) || items.is_empty() {
            return 0;
        }
        let tpl_id = match store.routes.get(pkg) {
            Some(r) => r.tpl_id.clone(),
            None => return 0,
        };
        let tpl = match store.templates.get_mut(&tpl_id) {
            Some(t) => t,
            None => return 0,
        };

        let mut lines: Vec<String> = tpl
            .custom_props
            .lines()
            .map(|s| s.trim().to_string())
            .filter(|s| !s.is_empty())
            .collect();

        let mut applied = 0usize;
        for item in items {
            let k = item.key.trim();
            if k.is_empty() || k.contains('=') || k.contains('\n') || k.contains('\r') {
                continue;
            }
            let v = item.val.trim().replace(['\n', '\r'], " ");
            if v.is_empty() {
                continue;
            }
            let prefix = format!("{}=", k);
            let new_entry = format!("{}{}", prefix, v);

            let mut updated = false;
            for line in &mut lines {
                if line.starts_with(&prefix) {
                    *line = new_entry.clone();
                    updated = true;
                    break;
                }
            }
            if !updated {
                lines.push(new_entry);
            }
            applied += 1;
        }

        if applied > 0 {
            tpl.custom_props = lines.join("\n");
            if !store.save_all_and_compile() {
                return 0;
            }
        }
        applied
    }

    pub fn clear_logs() {
        truncate_file(PROBE_LOG_FILE);
        truncate_file(CRASH_LOG_FILE);
        if !ipc::call_daemon("log.clear", serde_json::json!({}), 200)
            .map(|r| r.ok)
            .unwrap_or(false)
        {
            truncate_file(FLIGHT_LOG_FILE);
        }
        let _ = Command::new("logcat").arg("-c").status();
    }

    pub fn clear_crashes() {
        truncate_file(CRASH_LOG_FILE);
    }

    pub fn clear_telemetry() {
        let _ = fs::remove_file(LAUNCH_LOG_FILE);
    }

    pub fn export_diagnostic_bundle(store: &StoreEngine, out_path: &str) -> bool {
        if out_path.is_empty() || out_path.contains("..") || !out_path.starts_with('/') {
            return false;
        }
        let host = collect_host_device_info();
        let sessions = Self::query_flight_sessions("", 15);
        let crashes = Self::query_crash_logs(30);
        let probes = Self::query_probe_logs("", false, 180);
        let tele = Self::query_telemetry(30);
        let (db_ver, db_size) = db::db_schema_and_size();

        let mut out = String::with_capacity(24576);
        out.push_str(&format!(
            "=== MirageForge Diagnostic Bundle v{} (code {}) ===\n\n",
            store.meta.version, store.meta.version_code
        ));

        out.push_str("[HOST DEVICE]\n");
        out.push_str(&format!(
            "Model: {} ({}) | Brand: {} | Device: {}\n",
            host.model, host.market_name, host.brand, host.device
        ));
        out.push_str(&format!(
            "Android: {} (SDK {}) | Patch: {}\n",
            host.android_release, host.sdk_int, host.security_patch
        ));
        out.push_str(&format!(
            "Kernel: {} ({})\n",
            host.kernel_release, host.arch
        ));
        out.push_str(&format!(
            "CPU: {} ({} cores, clusters={}) | GPU: {} | RAM: {}GB\n",
            host.cpu_hardware, host.cpu_cores, host.cpu_clusters, host.gpu_renderer, host.ram_gb
        ));
        out.push_str(&format!(
            "Root: {} {} | Zygisk: {} {}\n",
            host.root_manager, host.root_version, host.zygisk_impl, host.zygisk_version
        ));
        out.push_str(&format!(
            "Storage: SQLite mirage.db (schema v{}, {} KB)\n\n",
            db_ver,
            (db_size + 1023) / 1024
        ));

        out.push_str(&format!(
            "[ROUTES ({} active / {} templates)]\n",
            store.routes.len(),
            store.templates.len()
        ));
        if store.routes.is_empty() {
            out.push_str("(no active routes)\n");
        } else {
            for r in store.routes.values() {
                let ovr_json = if r.overrides.is_empty() {
                    String::new()
                } else {
                    format!(
                        " overrides={}",
                        serde_json::to_string(&r.overrides).unwrap_or_default()
                    )
                };
                let rules_part = if r.process_rules.is_empty() {
                    String::new()
                } else {
                    format!("({})", r.process_rules)
                };
                out.push_str(&format!(
                    "{} -> tpl={} build={}({}) gl={}({}) hdr={} cpu={} mem={} nodes={} mount_ns={} scope={}{} probe={} sdk={} fps={}Hz{}\n",
                    r.pkg_name,
                    r.tpl_id,
                    r.build as u8,
                    r.prop_mode,
                    r.gl as u8,
                    r.gpu_mode,
                    r.hdr_spoof as u8,
                    r.cpu as u8,
                    r.mem as u8,
                    r.vfs_nodes as u8,
                    r.mount_ns as u8,
                    r.process_scope,
                    rules_part,
                    r.probe as u8,
                    r.sdk_spoof as u8,
                    r.refresh_rate,
                    ovr_json
                ));
            }
        }
        out.push('\n');

        out.push_str(&format!("[FLIGHT RECORDER SESSIONS ({})]\n", sessions.len()));
        for s in &sessions {
            out.push_str(&format!(
                "SESSION sid={} pkg={} proc={} pid={} total_ms={} zero_res={} blockers=[{}] noise_folded={}\n",
                s.sid,
                s.pkg,
                s.proc,
                s.pid,
                s.total_ms,
                s.zero_residence,
                s.blockers.join(","),
                s.noise_count
            ));
            for st in &s.stages {
                out.push_str(&format!(
                    "  [{}] {} => {} (errno={} dt={}ms) {}\n",
                    st.status.to_uppercase(),
                    st.phase,
                    st.result,
                    st.errno,
                    st.dt_ms,
                    st.detail
                ));
            }
            for w in &s.warnings {
                out.push_str(&format!(
                    "  ! WARN/ERR [{}] {} => {} (errno={}) {}\n",
                    w.domain, w.target, w.result, w.errno, w.detail
                ));
            }
        }
        out.push('\n');

        out.push_str(&format!("[CRASH EVENTS ({})]\n", crashes.len()));
        for c in &crashes {
            out.push_str(&format!(
                "[{}][{}] {} | Stack: {}\n",
                c.signal, c.pkg, c.detail, c.stack
            ));
        }
        out.push('\n');

        out.push_str(&format!("[LAUNCH TELEMETRY ({})]\n", tele.len()));
        for tm in &tele {
            out.push_str(&format!(
                "ts={} pid={} pkg={} model={} gpu={} ram={}\n",
                tm.timestamp, tm.pid, tm.pkg, tm.model, tm.gpu, tm.ram
            ));
        }
        out.push('\n');

        out.push_str(&format!("[PROBE EVENTS ({})]\n", probes.len()));
        for p in &probes {
            out.push_str(&format!(
                "[{}][{}] {} => {} @@ {}\n",
                p.pkg, p.domain, p.key, p.value, p.stack
            ));
        }

        write_file_atomic(out_path, &out, 0o644)
    }

    fn parse_probe_line(s: &str) -> Option<ProbeEvent> {
        let rest = s.strip_prefix("[PROBE][")?;
        let p1 = rest.find(']')?;
        let pkg = rest[..p1].to_string();

        let rest2 = rest[p1 + 1..].strip_prefix('[')?;
        let p2 = rest2.find(']')?;
        let domain = rest2[..p2].to_string();

        let body = &rest2[p2 + 1..];
        let arrow = body.find("=>")?;
        let key = body[..arrow].trim().to_string();
        let after_arrow = &body[arrow + 2..];

        let (value, stack) = if let Some(at_pos) = after_arrow.find("@@") {
            (
                after_arrow[..at_pos].trim().to_string(),
                after_arrow[at_pos + 2..].trim().to_string(),
            )
        } else {
            (after_arrow.trim().to_string(), String::new())
        };

        let unmapped = domain.contains("UNMAPPED");
        Some(ProbeEvent {
            pkg,
            domain,
            key,
            value,
            stack,
            unmapped,
        })
    }

    fn parse_crash_line(s: &str) -> Option<CrashEvent> {
        let rest = s.strip_prefix("[CRASH][")?;
        let p1 = rest.find(']')?;
        let pkg = rest[..p1].to_string();

        let rest2 = rest[p1 + 1..].strip_prefix('[')?;
        let p2 = rest2.find(']')?;
        let signal = rest2[..p2].to_string();

        let body = rest2[p2 + 1..].trim();
        let (detail, stack) = if let Some(pipe_pos) = body.find("| Stack:") {
            (
                body[..pipe_pos].trim().to_string(),
                body[pipe_pos + 8..].trim().to_string(),
            )
        } else {
            (body.to_string(), String::new())
        };

        Some(CrashEvent {
            pkg,
            signal,
            detail,
            stack,
        })
    }
}
