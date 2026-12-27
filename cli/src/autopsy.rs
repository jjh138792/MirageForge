// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

use crate::fs_atomic::{ensure_dir, is_safe_token, read_file_str};
use crate::liblog_reader::{priority_char, LiblogHub, ANDROID_LOG_ERROR};
use crate::models::{
    FlightLogEvent, LiblogEntry, CRASH_LOG_FILE, DATA_ROOT_DIR, SESSIONS_DIR,
};
use std::collections::HashMap;
use std::fs::OpenOptions;
use std::io::Write;
use std::os::raw::{c_int, c_long, c_short, c_ulong};
use std::os::unix::fs::OpenOptionsExt;
use std::process::Command;
use std::sync::atomic::{AtomicBool, AtomicI64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

// Linux 5.3+ 全架构统一系统调用号 (arm64 / arm / x86_64 / x86)
const SYS_PIDFD_OPEN: c_long = 434;
const POLLIN: c_short = 0x0001;
const O_NONBLOCK: c_int = 0o4000;
const MAX_WATCHED_SESSIONS: usize = 64;

#[repr(C)]
#[derive(Clone, Copy)]
struct PollFd {
    fd: c_int,
    events: c_short,
    revents: c_short,
}

extern "C" {
    fn syscall(num: c_long, ...) -> c_long;
    fn poll(fds: *mut PollFd, nfds: c_ulong, timeout: c_int) -> c_int;
    fn close(fd: c_int) -> c_int;
    fn kill(pid: c_int, sig: c_int) -> c_int;
}

static LAST_KMSG_MS: AtomicI64 = AtomicI64::new(0);

pub fn now_epoch_ms() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as i64)
        .unwrap_or(0)
}

/// 可选 dmesg (/dev/kmsg) 高信号镜像写入器（默认关闭，仅在用户开启时由 Root Daemon 调用，带 50ms 节流）
pub fn mirror_high_signal_to_kmsg(enabled: bool, is_err: bool, tag: &str, msg: &str) {
    if !enabled || msg.is_empty() {
        return;
    }
    let now = now_epoch_ms();
    let prev = LAST_KMSG_MS.load(Ordering::Relaxed);
    if now.saturating_sub(prev) < 50 {
        return;
    }
    if LAST_KMSG_MS
        .compare_exchange(prev, now, Ordering::AcqRel, Ordering::Relaxed)
        .is_err()
    {
        return;
    }

    let prio = if is_err { 3 } else { 4 }; // KERN_ERR=3, KERN_WARNING=4
    let clean: String = msg
        .chars()
        .map(|c| if c == '\n' || c == '\r' { ' ' } else { c })
        .take(220)
        .collect();
    let line = format!("<{}>MirageForge[{}]: {}\n", prio, tag, clean);

    if let Ok(mut f) = OpenOptions::new()
        .write(true)
        .custom_flags(O_NONBLOCK)
        .open("/dev/kmsg")
    {
        let _ = f.write_all(line.as_bytes());
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ParsedMemRange {
    pub kind: String,
    pub start: u64,
    pub end: u64,
    pub tag: String,
}

#[derive(Debug, Clone, Default)]
pub struct ExitInfoSummary {
    pub found: bool,
    pub reason: String,
    pub subreason: String,
    pub status: String,
    pub description: String,
}

#[derive(Debug, Clone)]
pub struct AutopsyResult {
    pub sid: String,
    pub pid: i32,
    pub pkg: String,
    pub proc_name: String,
    pub verdict: String,
    pub abnormal: bool,
    pub lifetime_ms: i64,
    pub exit_info: ExitInfoSummary,
    pub in_flight_line: Option<String>,
    pub fault_addrs: Vec<u64>,
    pub pc_addrs: Vec<u64>,
    pub matched_ranges: Vec<String>,
    pub crash_lines: Vec<String>,
}

/// 从 sessions/<sid>.trace.log 解析黑匣子登记的内存区间表
pub fn parse_blackbox_ranges_from_trace(trace_text: &str) -> Vec<ParsedMemRange> {
    let mut out = Vec::new();
    let mut in_section = false;
    for line in trace_text.lines() {
        let tr = line.trim();
        if tr.starts_with("--- Memory Ranges") {
            in_section = true;
            continue;
        }
        if in_section && tr.starts_with("---") {
            break;
        }
        if !in_section || !tr.starts_with('[') {
            continue;
        }
        // 格式: [0] COW_ANON 0x7a000000-0x7a020000 flags=0x1 default_prop
        let cols: Vec<&str> = tr.split_whitespace().collect();
        if cols.len() < 3 {
            continue;
        }
        let kind = cols[1].to_string();
        if let Some((s_hex, e_hex)) = cols[2].split_once('-') {
            let s_clean = s_hex.trim_start_matches("0x").trim_start_matches("0X");
            let e_clean = e_hex.trim_start_matches("0x").trim_start_matches("0X");
            if let (Ok(start), Ok(end)) = (
                u64::from_str_radix(s_clean, 16),
                u64::from_str_radix(e_clean, 16),
            ) {
                if end > start {
                    let tag = if cols.len() >= 5 {
                        cols[4..].join(" ")
                    } else {
                        String::new()
                    };
                    out.push(ParsedMemRange {
                        kind,
                        start,
                        end,
                        tag,
                    });
                }
            }
        }
    }
    out
}

pub fn extract_in_flight_line(alert_text: &str) -> Option<String> {
    alert_text
        .lines()
        .find(|l| l.contains("[IN_FLIGHT_OP]"))
        .map(|l| l.trim().to_string())
}

fn parse_hex_token(tok: &str) -> Option<u64> {
    let trimmed = tok
        .trim_matches(|c: char| !c.is_ascii_hexdigit() && c != 'x' && c != 'X')
        .trim_start_matches("0x")
        .trim_start_matches("0X");
    if trimmed.len() < 4 || trimmed.len() > 16 {
        return None;
    }
    u64::from_str_radix(trimmed, 16).ok().filter(|&v| v >= 0x1000)
}

/// 从 liblog 崩溃堆栈中提取 fault_addr 与栈顶 pc 地址
pub fn extract_crash_addresses(lines: &[String]) -> (Vec<u64>, Vec<u64>) {
    let mut faults = Vec::new();
    let mut pcs = Vec::new();

    for line in lines {
        let lower = line.to_ascii_lowercase();
        if let Some(pos) = lower.find("fault addr") {
            if let Some(tok) = line[pos + 10..].split_whitespace().next() {
                if let Some(addr) = parse_hex_token(tok) {
                    if !faults.contains(&addr) {
                        faults.push(addr);
                    }
                }
            }
        }
        if let Some(pos) = lower.find(" pc ") {
            if let Some(tok) = line[pos + 4..].split_whitespace().next() {
                if let Some(addr) = parse_hex_token(tok) {
                    if !pcs.contains(&addr) {
                        pcs.push(addr);
                    }
                }
            }
        }
        if let Some(pos) = lower.find("pc=") {
            if let Some(tok) = line[pos + 3..].split_whitespace().next() {
                if let Some(addr) = parse_hex_token(tok) {
                    if !pcs.contains(&addr) {
                        pcs.push(addr);
                    }
                }
            }
        }
    }
    (faults, pcs)
}

/// 解析 dumpsys activity exit-info <pkg> 输出，定位指定 PID 的精确退出原因与信号
pub fn parse_dumpsys_exit_info(raw: &str, target_pid: i32) -> ExitInfoSummary {
    let pid_pat = format!("pid={}", target_pid);
    let mut matched_block = String::new();
    let mut capturing = false;

    for line in raw.lines() {
        let tr = line.trim();
        if tr.starts_with("ApplicationExitInfo") || tr.starts_with("timestamp=") {
            if capturing && !matched_block.is_empty() {
                break;
            }
            capturing = false;
        }
        if tr.contains(&pid_pat) {
            capturing = true;
        }
        if capturing {
            matched_block.push_str(tr);
            matched_block.push(' ');
            if matched_block.len() > 1024 {
                break;
            }
        }
    }

    if matched_block.is_empty() {
        return ExitInfoSummary::default();
    }

    let extract_kv = |key: &str| -> String {
        let pat = format!("{}=", key);
        if let Some(pos) = matched_block.find(&pat) {
            let rest = &matched_block[pos + pat.len()..];
            rest.split_whitespace()
                .next()
                .unwrap_or("")
                .trim_end_matches([',', ')'])
                .to_string()
        } else {
            String::new()
        }
    };

    let description = if let Some(pos) = matched_block.find("description=") {
        matched_block[pos + 12..]
            .split("state=")
            .next()
            .unwrap_or("")
            .trim()
            .chars()
            .take(160)
            .collect()
    } else {
        String::new()
    };

    ExitInfoSummary {
        found: true,
        reason: extract_kv("reason"),
        subreason: extract_kv("subreason"),
        status: extract_kv("status"),
        description,
    }
}

fn query_dumpsys_exit_info(pkg: &str, pid: i32) -> ExitInfoSummary {
    if !is_safe_token(pkg) {
        return ExitInfoSummary::default();
    }
    let output = Command::new("dumpsys")
        .args(["activity", "exit-info", pkg])
        .output();
    match output {
        Ok(out) if !out.stdout.is_empty() => {
            let text = String::from_utf8_lossy(&out.stdout);
            parse_dumpsys_exit_info(&text, pid)
        }
        _ => ExitInfoSummary::default(),
    }
}

/// 核心地址归属交叉判责算法
pub fn evaluate_autopsy_verdict(
    sid: &str,
    pid: i32,
    pkg: &str,
    proc_name: &str,
    lifetime_ms: i64,
    exit_info: ExitInfoSummary,
    in_flight_line: Option<String>,
    ranges: &[ParsedMemRange],
    liblog_entries: &[LiblogEntry],
) -> AutopsyResult {
    let mut crash_lines: Vec<String> = Vec::new();
    for e in liblog_entries {
        if e.priority >= ANDROID_LOG_ERROR
            || e.tag == "DEBUG"
            || e.tag == "AndroidRuntime"
            || e.lid == 4
        {
            crash_lines.push(format!(
                "{}/{}({}): {}",
                priority_char(e.priority),
                e.tag,
                e.pid,
                e.message
            ));
            if crash_lines.len() >= 48 {
                break;
            }
        }
    }

    let (fault_addrs, pc_addrs) = extract_crash_addresses(&crash_lines);
    let mut matched_ranges = Vec::new();

    for &addr in fault_addrs.iter().chain(pc_addrs.iter()) {
        for r in ranges {
            if addr >= r.start && addr < r.end {
                let hit = format!(
                    "0x{:x} in {}[0x{:x}-0x{:x} {}]",
                    addr, r.kind, r.start, r.end, r.tag
                );
                if !matched_ranges.contains(&hit) {
                    matched_ranges.push(hit);
                }
            }
        }
    }

    let r_upper = exit_info.reason.to_ascii_uppercase();
    let d_upper = exit_info.description.to_ascii_uppercase();
    let is_native_crash = r_upper.contains("CRASH_NATIVE")
        || !fault_addrs.is_empty()
        || crash_lines
            .iter()
            .any(|l| l.contains("SIGSEGV") || l.contains("SIGABRT") || l.contains("SIGBUS"));
    let is_java_crash = r_upper.contains("CRASH") && !is_native_crash
        || crash_lines
            .iter()
            .any(|l| l.contains("FATAL EXCEPTION") || l.contains("AndroidRuntime"));
    let is_signaled_kill = r_upper.contains("SIGNALED")
        || exit_info.status == "9"
        || d_upper.contains("SIGKILL");
    let is_rapid_self_exit =
        r_upper.contains("EXIT_SELF") && lifetime_ms > 0 && lifetime_ms <= 15_000;

    let (verdict, abnormal) = if in_flight_line.is_some() {
        ("BLAME_MIRAGE_IN_FLIGHT".to_string(), true)
    } else if !matched_ranges.is_empty() {
        ("BLAME_MIRAGE_MEM_RANGE".to_string(), true)
    } else if is_native_crash || is_java_crash {
        ("EXTERNAL_OR_APP_CRASH".to_string(), true)
    } else if is_signaled_kill || is_rapid_self_exit {
        ("SUSPECT_ANTICHEAT_KILL".to_string(), true)
    } else {
        ("NORMAL_EXIT".to_string(), false)
    };

    AutopsyResult {
        sid: sid.to_string(),
        pid,
        pkg: pkg.to_string(),
        proc_name: proc_name.to_string(),
        verdict,
        abnormal,
        lifetime_ms,
        exit_info,
        in_flight_line,
        fault_addrs,
        pc_addrs,
        matched_ranges,
        crash_lines,
    }
}

fn format_autopsy_section(res: &AutopsyResult) -> String {
    let mut out = String::with_capacity(1024);
    out.push_str("\n=== [AUTOPSY] Process Exit Forensics ===\n");
    out.push_str(&format!(
        "verdict={} abnormal={} pid={} pkg={} proc={} lifetime_ms={}\n",
        res.verdict, res.abnormal, res.pid, res.pkg, res.proc_name, res.lifetime_ms
    ));
    if res.exit_info.found {
        out.push_str(&format!(
            "exit_info: reason={} subreason={} status={} desc={}\n",
            res.exit_info.reason,
            res.exit_info.subreason,
            res.exit_info.status,
            res.exit_info.description
        ));
    } else {
        out.push_str("exit_info: unavailable\n");
    }
    if let Some(ref inf) = res.in_flight_line {
        out.push_str(&format!("in_flight_op: {}\n", inf));
    }
    if !res.matched_ranges.is_empty() {
        out.push_str(&format!(
            "matched_mirage_ranges: {}\n",
            res.matched_ranges.join(" ; ")
        ));
    }
    if !res.fault_addrs.is_empty() || !res.pc_addrs.is_empty() {
        let f_str: Vec<String> = res.fault_addrs.iter().map(|a| format!("0x{:x}", a)).collect();
        let p_str: Vec<String> = res.pc_addrs.iter().map(|a| format!("0x{:x}", a)).collect();
        out.push_str(&format!(
            "crash_addrs: fault=[{}] pc=[{}]\n",
            f_str.join(","),
            p_str.join(",")
        ));
    }
    if !res.crash_lines.is_empty() {
        out.push_str("--- liblog Crash Window ---\n");
        for line in res.crash_lines.iter().take(24) {
            out.push_str("  ");
            out.push_str(line);
            out.push('\n');
        }
    }
    out
}

fn append_to_file_root(path: &str, content: &str, io_lock: &Mutex<()>) {
    let _g = io_lock.lock().ok();
    ensure_dir(DATA_ROOT_DIR, 0o700);
    ensure_dir(SESSIONS_DIR, 0o700);
    if let Ok(mut f) = OpenOptions::new()
        .create(true)
        .append(true)
        .mode(0o600)
        .open(path)
    {
        let _ = f.write_all(content.as_bytes());
    }
}

#[derive(Debug, Clone)]
pub struct WatchedSession {
    pub sid: String,
    pub pid: i32,
    pub uid: i32,
    pub pkg: String,
    pub proc_name: String,
    pub started_ms: i64,
    pub pidfd: c_int,
}

pub type AutopsyEventSink = Arc<dyn Fn(FlightLogEvent) + Send + Sync>;

pub struct AutopsyHub {
    sessions: Mutex<HashMap<i32, WatchedSession>>,
    liblog: Arc<LiblogHub>,
    io_lock: Arc<Mutex<()>>,
    dmesg_flag: Arc<AtomicBool>,
    event_sink: AutopsyEventSink,
}

impl AutopsyHub {
    pub fn new(
        liblog: Arc<LiblogHub>,
        io_lock: Arc<Mutex<()>>,
        dmesg_flag: Arc<AtomicBool>,
        event_sink: AutopsyEventSink,
    ) -> Arc<Self> {
        let hub = Arc::new(Self {
            sessions: Mutex::new(HashMap::new()),
            liblog,
            io_lock,
            dmesg_flag,
            event_sink,
        });
        let bg = Arc::clone(&hub);
        thread::spawn(move || {
            bg.watch_loop();
        });
        hub
    }

    pub fn register_session(
        &self,
        sid: String,
        pid: i32,
        uid: i32,
        pkg: String,
        proc_name: String,
    ) {
        if pid <= 1 || !is_safe_token(&sid) || !is_safe_token(&pkg) {
            return;
        }
        self.liblog.track_pid(pid);

        let raw_pfd = unsafe { syscall(SYS_PIDFD_OPEN, pid as c_long, 0 as c_long) as c_int };
        let pidfd = if raw_pfd >= 0 { raw_pfd } else { -1 };

        let ws = WatchedSession {
            sid,
            pid,
            uid,
            pkg,
            proc_name,
            started_ms: now_epoch_ms(),
            pidfd,
        };

        if let Ok(mut map) = self.sessions.lock() {
            if map.len() >= MAX_WATCHED_SESSIONS && !map.contains_key(&pid) {
                if let Some(oldest_pid) = map
                    .iter()
                    .min_by_key(|(_, v)| v.started_ms)
                    .map(|(&k, _)| k)
                {
                    if let Some(old) = map.remove(&oldest_pid) {
                        if old.pidfd >= 0 {
                            unsafe { close(old.pidfd) };
                        }
                        self.liblog.untrack_pid(oldest_pid);
                    }
                }
            }
            if let Some(prev) = map.insert(pid, ws) {
                if prev.pidfd >= 0 {
                    unsafe { close(prev.pidfd) };
                }
            }
        } else if pidfd >= 0 {
            unsafe { close(pidfd) };
        }
    }

    pub fn watched_count(&self) -> usize {
        self.sessions.lock().map(|m| m.len()).unwrap_or(0)
    }

    fn watch_loop(self: Arc<Self>) {
        loop {
            let snapshot: Vec<(i32, c_int)> = {
                match self.sessions.lock() {
                    Ok(map) => map.iter().map(|(&p, s)| (p, s.pidfd)).collect(),
                    Err(_) => Vec::new(),
                }
            };

            if snapshot.is_empty() {
                thread::sleep(Duration::from_millis(500));
                continue;
            }

            let mut poll_fds = Vec::new();
            let mut poll_pids = Vec::new();
            let mut fallback_pids = Vec::new();

            for (pid, pfd) in snapshot {
                if pfd >= 0 {
                    poll_fds.push(PollFd {
                        fd: pfd,
                        events: POLLIN,
                        revents: 0,
                    });
                    poll_pids.push(pid);
                } else {
                    fallback_pids.push(pid);
                }
            }

            let mut exited_pids = Vec::new();

            if !poll_fds.is_empty() {
                let rc = unsafe {
                    poll(
                        poll_fds.as_mut_ptr(),
                        poll_fds.len() as c_ulong,
                        500,
                    )
                };
                if rc > 0 {
                    for (idx, pfd) in poll_fds.iter().enumerate() {
                        if pfd.revents != 0 {
                            exited_pids.push(poll_pids[idx]);
                        }
                    }
                }
            } else {
                thread::sleep(Duration::from_millis(500));
            }

            for pid in fallback_pids {
                let alive = unsafe { kill(pid, 0) == 0 };
                if !alive {
                    exited_pids.push(pid);
                }
            }

            for pid in exited_pids {
                let removed = self.sessions.lock().ok().and_then(|mut m| m.remove(&pid));
                if let Some(sess) = removed {
                    if sess.pidfd >= 0 {
                        unsafe { close(sess.pidfd) };
                    }
                    let hub_ref = Arc::clone(&self);
                    thread::spawn(move || {
                        hub_ref.run_delayed_autopsy(sess);
                    });
                }
            }
        }
    }

    fn run_delayed_autopsy(&self, sess: WatchedSession) {
        // 延迟 300ms 等待 ActivityManager 写完 ApplicationExitInfo 与 liblog 刷完崩溃栈
        thread::sleep(Duration::from_millis(300));

        let exit_ms = now_epoch_ms();
        let exit_sec = (exit_ms / 1000).max(0) as u32;
        let lifetime_ms = exit_ms.saturating_sub(sess.started_ms);

        let trace_path = format!("{}/{}.trace.log", SESSIONS_DIR, sess.sid);
        let alert_path = format!("{}/{}.alert.log", SESSIONS_DIR, sess.sid);

        let trace_text = read_file_str(&trace_path);
        let alert_text = read_file_str(&alert_path);

        let ranges = parse_blackbox_ranges_from_trace(&trace_text);
        let in_flight_line = extract_in_flight_line(&alert_text);
        let exit_info = query_dumpsys_exit_info(&sess.pkg, sess.pid);
        let log_window = self
            .liblog
            .collect_window_for_autopsy(sess.pid, &sess.pkg, exit_sec, 6);

        let result = evaluate_autopsy_verdict(
            &sess.sid,
            sess.pid,
            &sess.pkg,
            &sess.proc_name,
            lifetime_ms,
            exit_info,
            in_flight_line,
            &ranges,
            &log_window,
        );

        let section = format_autopsy_section(&result);
        append_to_file_root(&trace_path, &section, &self.io_lock);

        if result.abnormal {
            append_to_file_root(&alert_path, &section, &self.io_lock);

            let sig_label = if !result.exit_info.reason.is_empty() {
                result.exit_info.reason.clone()
            } else {
                result.verdict.clone()
            };
            let stack_brief = if !result.matched_ranges.is_empty() {
                result.matched_ranges.join(" | ")
            } else if !result.crash_lines.is_empty() {
                result
                    .crash_lines
                    .iter()
                    .take(4)
                    .cloned()
                    .collect::<Vec<_>>()
                    .join(" <- ")
            } else {
                result.exit_info.description.clone()
            };

            let crash_line = format!(
                "[CRASH][{}][{}] verdict={} status={} life={}ms | Stack: {}\n",
                result.pkg,
                sig_label,
                result.verdict,
                result.exit_info.status,
                result.lifetime_ms,
                stack_brief
            );
            append_to_file_root(CRASH_LOG_FILE, &crash_line, &self.io_lock);

            let is_blame = result.verdict.starts_with("BLAME_MIRAGE");
            let ev = FlightLogEvent {
                ts: exit_ms,
                dt_ms: result.lifetime_ms.clamp(0, 600_000) as u32,
                sid: result.sid.clone(),
                pid: result.pid,
                pkg: result.pkg.clone(),
                proc: result.proc_name.clone(),
                phase: "autopsy".into(),
                level: if is_blame { "ERR".into() } else { "WARN".into() },
                domain: "AUTOPSY".into(),
                action: "exit_autopsy".into(),
                target: result.verdict.clone(),
                result: sig_label.clone(),
                errno: result.exit_info.status.parse::<i32>().unwrap_or(0),
                detail: format!(
                    "life={}ms desc={} ranges={}",
                    result.lifetime_ms,
                    result.exit_info.description,
                    result.matched_ranges.len()
                ),
                stack: stack_brief.clone(),
                count: 1,
            };
            (self.event_sink)(ev);

            mirror_high_signal_to_kmsg(
                self.dmesg_flag.load(Ordering::Acquire),
                is_blame,
                "AUTOPSY",
                &format!(
                    "{}(pid={}) verdict={} reason={} life={}ms {}",
                    result.pkg, result.pid, result.verdict, sig_label, result.lifetime_ms, stack_brief
                ),
            );
        }

        self.liblog.untrack_pid(sess.pid);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_parse_ranges_and_cross_reference_blame() {
        let trace = r#"=== MirageForge Blackbox Session #1001-abcd ===
--- Memory Ranges (2) ---
  [0] COW_ANON 0x7a100000-0x7a120000 flags=0x1 default_prop
  [1] GOT_SLOT_PAGE 0x7b200000-0x7b204000 flags=0x1 libgame.so
--- Trace Stream ---
"#;
        let ranges = parse_blackbox_ranges_from_trace(trace);
        assert_eq!(ranges.len(), 2);
        assert_eq!(ranges[0].kind, "COW_ANON");
        assert_eq!(ranges[0].start, 0x7a100000);
        assert_eq!(ranges[0].end, 0x7a120000);

        let logs = vec![LiblogEntry {
            seq: 1,
            ts_sec: 100,
            ts_nsec: 0,
            pid: 1001,
            tid: 1001,
            uid: 10200,
            lid: 4,
            priority: 7,
            tag: "DEBUG".into(),
            message: "signal 11 (SIGSEGV), code 1, fault addr 0x7a104020".into(),
        }];

        let res = evaluate_autopsy_verdict(
            "1001-abcd",
            1001,
            "com.demo.game",
            "com.demo.game",
            4500,
            ExitInfoSummary {
                found: true,
                reason: "CRASH_NATIVE".into(),
                subreason: "UNKNOWN".into(),
                status: "11".into(),
                description: "native crash".into(),
            },
            None,
            &ranges,
            &logs,
        );
        assert_eq!(res.verdict, "BLAME_MIRAGE_MEM_RANGE");
        assert!(res.abnormal);
        assert_eq!(res.matched_ranges.len(), 1);
    }

    #[test]
    fn test_parse_dumpsys_anticheat_kill() {
        let sample = r#"
  ApplicationExitInfo #0:
    timestamp=2026-12-27 09:00:00.123 pid=8821 realUid=10300 packageUid=10300
    process=com.demo.game reason=2 (SIGNALED) subreason=0 (UNKNOWN) status=9
    description=killed by signal 9 state=empty
"#;
        let info = parse_dumpsys_exit_info(sample, 8821);
        assert!(info.found);
        assert_eq!(info.status, "9");

        let res = evaluate_autopsy_verdict(
            "8821-beef",
            8821,
            "com.demo.game",
            "com.demo.game",
            3200,
            info,
            None,
            &[],
            &[],
        );
        assert_eq!(res.verdict, "SUSPECT_ANTICHEAT_KILL");
        assert!(res.abnormal);
    }
}
