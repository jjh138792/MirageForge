// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

use crate::fs_atomic::{ensure_dir, read_file_str, write_file_atomic};
use crate::models::{LiblogEntry, DATA_ROOT_DIR, SESSIONS_DIR};
use std::collections::{HashSet, VecDeque};
use std::fs::{self, OpenOptions};
use std::io::Write;
use std::os::raw::{c_char, c_int, c_uint, c_void};
use std::os::unix::fs::OpenOptionsExt;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex, RwLock};
use std::thread;
use std::time::Duration;

pub const LOG_ID_MAIN: c_int = 0;
pub const LOG_ID_SYSTEM: c_int = 3;
pub const LOG_ID_CRASH: c_int = 4;

pub const ANDROID_LOG_WARN: u8 = 5;
pub const ANDROID_LOG_ERROR: u8 = 6;
pub const ANDROID_LOG_FATAL: u8 = 7;

const RTLD_LAZY: c_int = 0x00001;
const MAX_LIBLOG_RING: usize = 2000;
const MAX_LIBLOG_FILE_BYTES: u64 = 2 * 1024 * 1024;
const INITIAL_TAIL_LINES: c_uint = 120;

extern "C" {
    fn dlopen(filename: *const c_char, flag: c_int) -> *mut c_void;
    fn dlsym(handle: *mut c_void, symbol: *const c_char) -> *mut c_void;
    fn dlclose(handle: *mut c_void) -> c_int;
}

type FnLoggerListAlloc = unsafe extern "C" fn(mode: c_int, tail: c_uint, pid: c_int) -> *mut c_void;
type FnLoggerOpen = unsafe extern "C" fn(list: *mut c_void, id: c_int) -> *mut c_void;
type FnLoggerListRead = unsafe extern "C" fn(list: *mut c_void, msg: *mut u8) -> c_int;
type FnLoggerListFree = unsafe extern "C" fn(list: *mut c_void);

#[repr(C, align(8))]
struct RawLogMsg {
    buf: [u8; 5124],
}

pub fn priority_char(p: u8) -> char {
    match p {
        2 => 'V',
        3 => 'D',
        4 => 'I',
        5 => 'W',
        6 => 'E',
        7 => 'F',
        _ => '?',
    }
}

pub fn log_id_name(lid: u8) -> &'static str {
    match lid {
        0 => "main",
        3 => "system",
        4 => "crash",
        _ => "other",
    }
}

fn read_boot_id_short() -> String {
    let raw = read_file_str("/proc/sys/kernel/random/boot_id");
    let clean: String = raw
        .trim()
        .chars()
        .filter(|c| c.is_ascii_hexdigit())
        .take(8)
        .collect();
    if clean.is_empty() {
        "boot0000".into()
    } else {
        clean
    }
}

/// 解码 Android logger_entry (v2/v3/v4) 二进制帧，零结构体对齐假设，兼容全架构 Android 8~17
pub fn decode_logger_entry(buf: &[u8]) -> Option<LiblogEntry> {
    if buf.len() < 22 {
        return None;
    }
    let payload_len = u16::from_le_bytes([buf[0], buf[1]]) as usize;
    let hdr_raw = u16::from_le_bytes([buf[2], buf[3]]) as usize;
    let hdr_size = if hdr_raw == 0 { 20 } else { hdr_raw };

    if hdr_size < 20 || payload_len < 2 || hdr_size + payload_len > buf.len() {
        return None;
    }

    let pid = i32::from_le_bytes([buf[4], buf[5], buf[6], buf[7]]);
    let tid = u32::from_le_bytes([buf[8], buf[9], buf[10], buf[11]]);
    let ts_sec = u32::from_le_bytes([buf[12], buf[13], buf[14], buf[15]]);
    let ts_nsec = u32::from_le_bytes([buf[16], buf[17], buf[18], buf[19]]);
    let lid = if hdr_size >= 24 {
        u32::from_le_bytes([buf[20], buf[21], buf[22], buf[23]]) as u8
    } else {
        0
    };
    let uid = if hdr_size >= 28 {
        u32::from_le_bytes([buf[24], buf[25], buf[26], buf[27]])
    } else {
        0
    };

    let payload = &buf[hdr_size..hdr_size + payload_len];
    let priority = payload[0];
    let rest = &payload[1..];
    let nul_pos = rest.iter().position(|&b| b == 0).unwrap_or(rest.len());
    let tag = String::from_utf8_lossy(&rest[..nul_pos]).trim().to_string();

    let msg_slice = if nul_pos + 1 < rest.len() {
        &rest[nul_pos + 1..]
    } else {
        &[]
    };
    let trimmed_end = msg_slice
        .iter()
        .rposition(|&b| b != 0 && b != b'\n' && b != b'\r')
        .map(|i| i + 1)
        .unwrap_or(0);
    let message = String::from_utf8_lossy(&msg_slice[..trimmed_end])
        .replace(['\r', '\n'], " ");

    Some(LiblogEntry {
        seq: 0,
        ts_sec,
        ts_nsec,
        pid,
        tid,
        uid,
        lid,
        priority,
        tag,
        message,
    })
}

pub struct LiblogHub {
    active: AtomicBool,
    seq_gen: AtomicU64,
    tracked_pids: RwLock<HashSet<i32>>,
    ring: Mutex<VecDeque<LiblogEntry>>,
    file_io_lock: Mutex<()>,
    boot_log_path: String,
}

impl LiblogHub {
    pub fn new() -> Arc<Self> {
        let boot_short = read_boot_id_short();
        let boot_log_path = format!("{}/liblog_{}.log", SESSIONS_DIR, boot_short);
        Arc::new(Self {
            active: AtomicBool::new(false),
            seq_gen: AtomicU64::new(0),
            tracked_pids: RwLock::new(HashSet::new()),
            ring: Mutex::new(VecDeque::with_capacity(512)),
            file_io_lock: Mutex::new(()),
            boot_log_path,
        })
    }

    pub fn is_active(&self) -> bool {
        self.active.load(Ordering::Acquire)
    }

    pub fn track_pid(&self, pid: i32) {
        if pid <= 1 {
            return;
        }
        if let Ok(mut w) = self.tracked_pids.write() {
            if w.len() > 256 {
                w.clear();
            }
            w.insert(pid);
        }
    }

    pub fn untrack_pid(&self, pid: i32) {
        if let Ok(mut w) = self.tracked_pids.write() {
            w.remove(&pid);
        }
    }

    pub fn tracked_pid_count(&self) -> usize {
        self.tracked_pids.read().map(|r| r.len()).unwrap_or(0)
    }

    fn is_pid_tracked(&self, pid: i32) -> bool {
        self.tracked_pids
            .read()
            .map(|r| r.contains(&pid))
            .unwrap_or(false)
    }

    /// 精准过滤规则：
    /// 1) LOG_ID_CRASH >= WARN；
    /// 2) 任意缓冲区的 FATAL；
    /// 3) AndroidRuntime / DEBUG (tombstone) / libc >= WARN；
    /// 4) 当前已注入目标进程的日志。
    pub fn should_keep(&self, e: &LiblogEntry) -> bool {
        if e.lid == LOG_ID_CRASH as u8 && e.priority >= ANDROID_LOG_WARN {
            return true;
        }
        if e.priority >= ANDROID_LOG_FATAL {
            return true;
        }
        if e.priority >= ANDROID_LOG_WARN
            && (e.tag == "AndroidRuntime"
                || e.tag == "DEBUG"
                || e.tag == "libc"
                || e.tag == "ActivityManager")
        {
            return true;
        }
        if self.is_pid_tracked(e.pid) && e.priority >= 4 {
            return true;
        }
        false
    }

    pub fn ingest_entry(&self, mut entry: LiblogEntry) {
        if !self.should_keep(&entry) {
            return;
        }
        let seq = self.seq_gen.fetch_add(1, Ordering::AcqRel) + 1;
        entry.seq = seq;

        let line = format!(
            "#{} {}.{:03} {} {}/{} pid={} tid={}: {}\n",
            entry.seq,
            entry.ts_sec,
            entry.ts_nsec / 1_000_000,
            log_id_name(entry.lid),
            priority_char(entry.priority),
            entry.tag,
            entry.pid,
            entry.tid,
            entry.message
        );

        if let Ok(mut ring) = self.ring.lock() {
            if ring.len() >= MAX_LIBLOG_RING {
                ring.pop_front();
            }
            ring.push_back(entry);
        }

        self.append_boot_log_line(&line);
    }

    fn append_boot_log_line(&self, line: &str) {
        let _guard = match self.file_io_lock.lock() {
            Ok(g) => g,
            Err(_) => return,
        };
        ensure_dir(DATA_ROOT_DIR, 0o700);
        ensure_dir(SESSIONS_DIR, 0o700);

        let need_rotate = fs::metadata(&self.boot_log_path)
            .map(|m| m.len() >= MAX_LIBLOG_FILE_BYTES)
            .unwrap_or(false);
        if need_rotate {
            let raw = read_file_str(&self.boot_log_path);
            let keep_from = raw.len().saturating_sub(512 * 1024);
            let trimmed = raw[keep_from..]
                .find('\n')
                .map(|p| &raw[keep_from + p + 1..])
                .unwrap_or("");
            write_file_atomic(&self.boot_log_path, trimmed, 0o600);
        }

        if let Ok(mut f) = OpenOptions::new()
            .create(true)
            .append(true)
            .mode(0o600)
            .open(&self.boot_log_path)
        {
            let _ = f.write_all(line.as_bytes());
        }
    }

    pub fn query_entries(
        &self,
        after_seq: u64,
        filter_pid: Option<i32>,
        limit: usize,
    ) -> Vec<LiblogEntry> {
        let cap = limit.clamp(1, 500);
        let ring = match self.ring.lock() {
            Ok(g) => g,
            Err(_) => return Vec::new(),
        };
        let mut out = Vec::with_capacity(cap.min(ring.len()));
        for e in ring.iter().rev() {
            if e.seq <= after_seq {
                break;
            }
            if let Some(pid) = filter_pid {
                if pid > 0 && e.pid != pid {
                    continue;
                }
            }
            out.push(e.clone());
            if out.len() >= cap {
                break;
            }
        }
        out.reverse();
        out
    }

    /// 供尸检模块抓取目标进程退出时间窗内的崩溃堆栈与系统日志
    pub fn collect_window_for_autopsy(
        &self,
        pid: i32,
        pkg: &str,
        exit_epoch_sec: u32,
        window_back_sec: u32,
    ) -> Vec<LiblogEntry> {
        let min_sec = exit_epoch_sec.saturating_sub(window_back_sec);
        let pid_token = format!("pid: {}", pid);
        let pid_token2 = format!("pid={}", pid);

        let ring = match self.ring.lock() {
            Ok(g) => g,
            Err(_) => return Vec::new(),
        };

        let mut out = Vec::new();
        for e in ring.iter() {
            if e.ts_sec > 0 && e.ts_sec < min_sec {
                continue;
            }
            let pid_match = e.pid == pid;
            let crash_mention = (e.tag == "DEBUG"
                || e.tag == "AndroidRuntime"
                || e.tag == "ActivityManager"
                || e.lid == LOG_ID_CRASH as u8)
                && (e.message.contains(&pid_token)
                    || e.message.contains(&pid_token2)
                    || (!pkg.is_empty() && e.message.contains(pkg)));
            if pid_match || crash_mention {
                out.push(e.clone());
                if out.len() >= 200 {
                    break;
                }
            }
        }
        out
    }

    /// 启动零 fork 的 liblog.so 直读线程（非 Android 环境静默降级不报错）
    pub fn spawn_reader(self: &Arc<Self>) {
        let hub = Arc::clone(self);
        thread::spawn(move || {
            hub.reader_loop();
        });
    }

    fn reader_loop(&self) {
        let handle = unsafe { dlopen(b"liblog.so\0".as_ptr() as *const c_char, RTLD_LAZY) };
        if handle.is_null() {
            return;
        }

        let fn_alloc_ptr =
            unsafe { dlsym(handle, b"android_logger_list_alloc\0".as_ptr() as *const c_char) };
        let fn_open_ptr =
            unsafe { dlsym(handle, b"android_logger_open\0".as_ptr() as *const c_char) };
        let fn_read_ptr =
            unsafe { dlsym(handle, b"android_logger_list_read\0".as_ptr() as *const c_char) };
        let fn_free_ptr =
            unsafe { dlsym(handle, b"android_logger_list_free\0".as_ptr() as *const c_char) };

        if fn_alloc_ptr.is_null()
            || fn_open_ptr.is_null()
            || fn_read_ptr.is_null()
            || fn_free_ptr.is_null()
        {
            unsafe { dlclose(handle) };
            return;
        }

        let fn_alloc: FnLoggerListAlloc = unsafe { std::mem::transmute(fn_alloc_ptr) };
        let fn_open: FnLoggerOpen = unsafe { std::mem::transmute(fn_open_ptr) };
        let fn_read: FnLoggerListRead = unsafe { std::mem::transmute(fn_read_ptr) };
        let fn_free: FnLoggerListFree = unsafe { std::mem::transmute(fn_free_ptr) };

        let mut msg = RawLogMsg { buf: [0u8; 5124] };

        loop {
            let list = unsafe { fn_alloc(0, INITIAL_TAIL_LINES, 0) };
            if list.is_null() {
                self.active.store(false, Ordering::Release);
                thread::sleep(Duration::from_secs(3));
                continue;
            }

            let l_main = unsafe { fn_open(list, LOG_ID_MAIN) };
            let l_sys = unsafe { fn_open(list, LOG_ID_SYSTEM) };
            let l_crash = unsafe { fn_open(list, LOG_ID_CRASH) };

            if l_main.is_null() && l_sys.is_null() && l_crash.is_null() {
                unsafe { fn_free(list) };
                self.active.store(false, Ordering::Release);
                thread::sleep(Duration::from_secs(5));
                continue;
            }

            self.active.store(true, Ordering::Release);

            loop {
                let rc = unsafe { fn_read(list, msg.buf.as_mut_ptr()) };
                if rc <= 0 {
                    break;
                }
                if let Some(entry) = decode_logger_entry(&msg.buf) {
                    self.ingest_entry(entry);
                }
            }

            self.active.store(false, Ordering::Release);
            unsafe { fn_free(list) };
            thread::sleep(Duration::from_secs(1));
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_decode_logger_entry_v4() {
        let mut raw = vec![0u8; 128];
        let tag = b"DEBUG\0";
        let msg = b"signal 11 (SIGSEGV), fault addr 0x7a001234\0";
        let payload_len = (1 + tag.len() + msg.len()) as u16;
        let hdr_size: u16 = 28;

        raw[0..2].copy_from_slice(&payload_len.to_le_bytes());
        raw[2..4].copy_from_slice(&hdr_size.to_le_bytes());
        raw[4..8].copy_from_slice(&4321i32.to_le_bytes());
        raw[8..12].copy_from_slice(&4325u32.to_le_bytes());
        raw[12..16].copy_from_slice(&1700000000u32.to_le_bytes());
        raw[16..20].copy_from_slice(&123000000u32.to_le_bytes());
        raw[20..24].copy_from_slice(&(LOG_ID_CRASH as u32).to_le_bytes());
        raw[24..28].copy_from_slice(&10234u32.to_le_bytes());

        raw[28] = ANDROID_LOG_FATAL;
        raw[29..29 + tag.len()].copy_from_slice(tag);
        raw[29 + tag.len()..29 + tag.len() + msg.len()].copy_from_slice(msg);

        let entry = decode_logger_entry(&raw).expect("should decode v4 logger_entry");
        assert_eq!(entry.pid, 4321);
        assert_eq!(entry.tid, 4325);
        assert_eq!(entry.lid, LOG_ID_CRASH as u8);
        assert_eq!(entry.uid, 10234);
        assert_eq!(entry.priority, ANDROID_LOG_FATAL);
        assert_eq!(entry.tag, "DEBUG");
        assert!(entry.message.contains("fault addr 0x7a001234"));
    }
}
