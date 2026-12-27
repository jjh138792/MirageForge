// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

use crate::daemon;
use crate::db;
use crate::device_info::collect_host_device_info;
use crate::fs_atomic::{is_safe_token, read_file_str, truncate_file, write_file_atomic};
use crate::ipc;
use crate::liblog_reader::{log_id_name, priority_char};
use crate::models::*;
use crate::store::StoreEngine;
use serde::{Deserialize, Serialize};
use std::collections::{HashMap, HashSet};
use std::fs;
use std::path::Path;
use std::time::UNIX_EPOCH;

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
    #[serde(rename = "hasAlertLog")]
    pub has_alert_log: bool,
    #[serde(rename = "hasTraceLog")]
    pub has_trace_log: bool,
    #[serde(rename = "autopsyVerdict", skip_serializing_if = "String::is_empty")]
    pub autopsy_verdict: String,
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

#[derive(Debug, Clone, Serialize)]
pub struct BlackboxSessionSummary {
    pub sid: String,
    pub pkg: String,
    pub proc: String,
    pub pid: i32,
    #[serde(rename = "hasAlert")]
    pub has_alert: bool,
    #[serde(rename = "hasTrace")]
    pub has_trace: bool,
    #[serde(rename = "alertBytes")]
    pub alert_bytes: u64,
    #[serde(rename = "traceBytes")]
    pub trace_bytes: u64,
    #[serde(rename = "mtimeSec")]
    pub mtime_sec: u64,
    #[serde(rename = "autopsyVerdict", skip_serializing_if = "String::is_empty")]
    pub autopsy_verdict: String,
    #[serde(rename = "hasInFlightAbort")]
    pub has_in_flight_abort: bool,
}

#[derive(Debug, Clone, Serialize)]
pub struct SessionLogPayload {
    pub sid: String,
    pub kind: String,
    pub exists: bool,
    pub lines: usize,
    pub content: String,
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
            "ERR" | "ERROR" | "FATAL" => "err",
            "WARN" | "WARNING" | "FALLBACK" => "warn",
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

    fn extract_autopsy_verdict_from_alert(alert_text: &str) -> String {
        for line in alert_text.lines().rev() {
            if let Some(v) = Self::extract_kv_token(line, "verdict") {
                return v.to_string();
            }
        }
        String::new()
    }

    pub fn read_session_log(sid: &str, kind: &str, max_lines: usize) -> SessionLogPayload {
        let clean_kind = if kind.eq_ignore_ascii_case("alert") {
            "alert"
        } else {
            "trace"
        };
        if !is_safe_token(sid) {
            return SessionLogPayload {
                sid: sid.to_string(),
                kind: clean_kind.to_string(),
                exists: false,
                lines: 0,
                content: String::new(),
            };
        }

        let path = format!("{}/{}.{}.log", SESSIONS_DIR, sid, clean_kind);
        if !Path::new(&path).is_file() {
            return SessionLogPayload {
                sid: sid.to_string(),
                kind: clean_kind.to_string(),
                exists: false,
                lines: 0,
                content: String::new(),
            };
        }

        let raw = read_file_str(&path);
        let cap = max_lines.clamp(50, 2000);
        let all_lines: Vec<&str> = raw.lines().collect();
        let total = all_lines.len();
        let content = if total > cap {
            all_lines[total - cap..].join("\n")
        } else {
            raw
        };

        SessionLogPayload {
            sid: sid.to_string(),
            kind: clean_kind.to_string(),
            exists: true,
            lines: total,
            content,
        }
    }

    pub fn list_blackbox_sessions(limit: usize) -> Vec<BlackboxSessionSummary> {
        let dir = match fs::read_dir(SESSIONS_DIR) {
            Ok(d) => d,
            Err(_) => return Vec::new(),
        };

        let mut sids: HashSet<String> = HashSet::new();
        for ent in dir.flatten() {
            let fname_os = ent.file_name();
            let fname = match fname_os.to_str() {
                Some(s) => s,
                None => continue,
            };
            if let Some(sid) = fname
                .strip_suffix(".trace.log")
                .or_else(|| fname.strip_suffix(".alert.log"))
            {
                if is_safe_token(sid) {
                    sids.insert(sid.to_string());
                }
            }
        }

        let mut list = Vec::with_capacity(sids.len());
        for sid in sids {
            let alert_path = format!("{}/{}.alert.log", SESSIONS_DIR, sid);
            let trace_path = format!("{}/{}.trace.log", SESSIONS_DIR, sid);

            let alert_meta = fs::metadata(&alert_path).ok();
            let trace_meta = fs::metadata(&trace_path).ok();
            let alert_bytes = alert_meta.as_ref().map(|m| m.len()).unwrap_or(0);
            let trace_bytes = trace_meta.as_ref().map(|m| m.len()).unwrap_or(0);
            let mtime_sec = trace_meta
                .as_ref()
                .or(alert_meta.as_ref())
                .and_then(|m| m.modified().ok())
                .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
                .map(|d| d.as_secs())
                .unwrap_or(0);

            let alert_text = if alert_meta.is_some() {
                read_file_str(&alert_path)
            } else {
                String::new()
            };
            let header_src = if !alert_text.is_empty() {
                alert_text.clone()
            } else if trace_meta.is_some() {
                read_file_str(&trace_path)
            } else {
                String::new()
            };

            let mut pkg = String::new();
            let mut proc_name = String::new();
            let mut pid = 0i32;
            for line in header_src.lines().take(4) {
                if let Some(p) = Self::extract_kv_token(line, "pkg") {
                    pkg = p.to_string();
                }
                if let Some(pr) = Self::extract_kv_token(line, "proc") {
                    proc_name = pr.to_string();
                }
                if let Some(pid_s) = Self::extract_kv_token(line, "pid") {
                    pid = pid_s.parse::<i32>().unwrap_or(0);
                }
            }

            let autopsy_verdict = Self::extract_autopsy_verdict_from_alert(&alert_text);
            let has_in_flight_abort = alert_text.contains("[IN_FLIGHT_OP]");

            list.push(BlackboxSessionSummary {
                sid,
                pkg,
                proc: proc_name,
                pid,
                has_alert: alert_meta.is_some(),
                has_trace: trace_meta.is_some(),
                alert_bytes,
                trace_bytes,
                mtime_sec,
                autopsy_verdict,
                has_in_flight_abort,
            });
        }

        list.sort_by(|a, b| b.mtime_sec.cmp(&a.mtime_sec).then_with(|| b.pid.cmp(&a.pid)));
        list.truncate(limit.clamp(1, 60));
        list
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

    /// 将飞行记录仪事件按冷启动会话 (sid) 聚合为 6 阶段诊断管线，并关联黑匣子文件与尸检结论
    pub fn query_flight_sessions(filter_query: &str, max_sessions: usize) -> Vec<FlightSession> {
        let mut raw_events = Self::fetch_recent_flight_events(1000);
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

                let safe_sid = is_safe_token(&sid);
                let has_alert_log = safe_sid
                    && Path::new(&format!("{}/{}.alert.log", SESSIONS_DIR, sid)).is_file();
                let has_trace_log = safe_sid
                    && Path::new(&format!("{}/{}.trace.log", SESSIONS_DIR, sid)).is_file();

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
                    has_alert_log,
                    has_trace_log,
                    autopsy_verdict: String::new(),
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

            if ev.phase == "autopsy" && ev.domain == "AUTOPSY" && !ev.target.is_empty() {
                sess.autopsy_verdict = ev.target.clone();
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

            // 运行时探针 / 黑匣子告警 / 尸检事件分类归档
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
                    || s.autopsy_verdict.to_ascii_lowercase().contains(&q)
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

    fn strip_fold_suffix(val: &str) -> &str {
        if let Some(pos) = val.rfind(" [x") {
            if val.ends_with(']') {
                return val[..pos].trim_end();
            }
        }
        val
    }

    pub fn query_probe_logs(filter_pkg: &str, unmapped_only: bool, limit: usize) -> Vec<ProbeEvent> {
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
                    // 倒序读取时最新的 [xN] 折叠行排在最前，按剥离后缀的基础值去重即可保留最高频次
                    let base_val = Self::strip_fold_suffix(&ev.value);
                    let sig = format!("{}|{}|{}|{}", ev.pkg, ev.domain, ev.key, base_val);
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
            if k.is_empty()
                || k.contains(':')
                || k.contains('=')
                || k.bytes().any(|b| b <= 0x20)
            {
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

    pub fn clear_sessions() {
        if let Ok(rd) = fs::read_dir(SESSIONS_DIR) {
            for ent in rd.flatten() {
                let p = ent.path();
                if let Some(name) = p.file_name().and_then(|s| s.to_str()) {
                    if name.ends_with(".alert.log")
                        || name.ends_with(".trace.log")
                        || name.ends_with(".bb")
                    {
                        let _ = fs::remove_file(p);
                    }
                }
            }
        }
    }

    pub fn clear_logs() {
        truncate_file(PROBE_LOG_FILE);
        truncate_file(CRASH_LOG_FILE);
        Self::clear_sessions();
        if !ipc::call_daemon("log.clear", serde_json::json!({}), 200)
            .map(|r| r.ok)
            .unwrap_or(false)
        {
            truncate_file(FLIGHT_LOG_FILE);
        }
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
        let bb_sessions = Self::list_blackbox_sessions(5);
        let crashes = Self::query_crash_logs(30);
        let probes = Self::query_probe_logs("", false, 180);
        let tele = Self::query_telemetry(30);
        let liblog_tail = ipc::query_daemon_liblog(0, None, 100).unwrap_or_default();
        let daemon_cfg = ipc::get_daemon_settings().unwrap_or_else(daemon::load_daemon_settings);
        let (db_ver, db_size) = db::db_schema_and_size();

        let mut out = String::with_capacity(48 * 1024);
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
            "Storage: SQLite mirage.db (schema v{}, {} KB) | dmesgMirror={}\n\n",
            db_ver,
            (db_size + 1023) / 1024,
            daemon_cfg.dmesg_mirror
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
                    "{} -> tpl={} build={}({}) gl={}({}) hdr={} cpu={}({}) mem={} vfs={} scope={}{} probe={} sdk={} fps={}Hz{}\n",
                    r.pkg_name,
                    r.tpl_id,
                    r.build as u8,
                    r.prop_mode,
                    r.gl as u8,
                    r.gpu_mode,
                    r.hdr_spoof as u8,
                    r.cpu as u8,
                    r.cpu_mode,
                    r.mem as u8,
                    r.vfs_mode,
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
                "SESSION sid={} pkg={} proc={} pid={} total_ms={} zero_res={} autopsy={} blockers=[{}] noise_folded={}\n",
                s.sid,
                s.pkg,
                s.proc,
                s.pid,
                s.total_ms,
                s.zero_residence,
                if s.autopsy_verdict.is_empty() { "-" } else { &s.autopsy_verdict },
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

        out.push_str(&format!(
            "[BLACKBOX SESSIONS (latest {} of {})]\n",
            bb_sessions.len().min(3),
            bb_sessions.len()
        ));
        for bs in bb_sessions.iter().take(3) {
            out.push_str(&format!(
                "\n--- Blackbox #{} ({}, pid={}, verdict={}) ---\n",
                bs.sid,
                bs.pkg,
                bs.pid,
                if bs.autopsy_verdict.is_empty() { "-" } else { &bs.autopsy_verdict }
            ));
            let alert_log = Self::read_session_log(&bs.sid, "alert", 200);
            if alert_log.exists && !alert_log.content.is_empty() {
                out.push_str("[.alert.log]\n");
                out.push_str(&alert_log.content);
                if !alert_log.content.ends_with('\n') {
                    out.push('\n');
                }
            }
            let trace_log = Self::read_session_log(&bs.sid, "trace", 250);
            if trace_log.exists && !trace_log.content.is_empty() {
                out.push_str("[.trace.log (tail 250)]\n");
                out.push_str(&trace_log.content);
                if !trace_log.content.ends_with('\n') {
                    out.push('\n');
                }
            }
        }
        out.push('\n');

        out.push_str(&format!("[AUTOPSY / CRASH EVENTS ({})]\n", crashes.len()));
        for c in &crashes {
            out.push_str(&format!(
                "[{}][{}] {} | Stack: {}\n",
                c.signal, c.pkg, c.detail, c.stack
            ));
        }
        out.push('\n');

        out.push_str(&format!("[DAEMON LIBLOG RING ({})]\n", liblog_tail.len()));
        for e in &liblog_tail {
            out.push_str(&format!(
                "#{} {} {}/{} pid={}: {}\n",
                e.seq,
                log_id_name(e.lid),
                priority_char(e.priority),
                e.tag,
                e.pid,
                e.message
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
