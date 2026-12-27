// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

use crate::models::{
    DaemonPingInfo, DaemonSettings, LiblogEntry, RpcRequest, RpcResponse, IPC_SOCK_PATH,
};
use std::io::{self, Read, Write};
use std::os::raw::{c_int, c_void};
use std::os::unix::io::AsRawFd;
use std::os::unix::net::UnixStream;
use std::time::Duration;

pub const MAX_RPC_FRAME_BYTES: usize = 4 * 1024 * 1024;

// Linux / Android (arm64, arm, x86_64, x86) 通用 socket 常量
const SOL_SOCKET: c_int = 1;
const SO_PEERCRED: c_int = 17;

#[repr(C)]
struct Ucred {
    pid: i32,
    uid: u32,
    gid: u32,
}

extern "C" {
    fn getsockopt(
        sockfd: c_int,
        level: c_int,
        optname: c_int,
        optval: *mut c_void,
        optlen: *mut u32,
    ) -> c_int;
}

/// 校验私有 Unix Socket 对端凭据，仅放行 uid == 0 的 Root 进程
pub fn verify_peer_is_root(stream: &UnixStream) -> bool {
    let mut cred = Ucred {
        pid: 0,
        uid: u32::MAX,
        gid: u32::MAX,
    };
    let mut len = std::mem::size_of::<Ucred>() as u32;
    let ret = unsafe {
        getsockopt(
            stream.as_raw_fd(),
            SOL_SOCKET,
            SO_PEERCRED,
            &mut cred as *mut Ucred as *mut c_void,
            &mut len as *mut u32,
        )
    };
    ret == 0 && len == std::mem::size_of::<Ucred>() as u32 && cred.uid == 0
}

pub fn write_frame<W: Write>(writer: &mut W, payload: &[u8]) -> io::Result<()> {
    if payload.len() > MAX_RPC_FRAME_BYTES {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "rpc frame exceeds 4 MiB limit",
        ));
    }
    let len_le = (payload.len() as u32).to_le_bytes();
    writer.write_all(&len_le)?;
    if !payload.is_empty() {
        writer.write_all(payload)?;
    }
    writer.flush()
}

pub fn read_frame<R: Read>(reader: &mut R) -> io::Result<Vec<u8>> {
    let mut hdr = [0u8; 4];
    reader.read_exact(&mut hdr)?;
    let len = u32::from_le_bytes(hdr) as usize;
    if len == 0 || len > MAX_RPC_FRAME_BYTES {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "invalid rpc frame length",
        ));
    }
    let mut buf = vec![0u8; len];
    reader.read_exact(&mut buf)?;
    Ok(buf)
}

pub fn call_daemon(op: &str, params: serde_json::Value, timeout_ms: u64) -> Option<RpcResponse> {
    let mut stream = UnixStream::connect(IPC_SOCK_PATH).ok()?;
    let dur = Some(Duration::from_millis(timeout_ms.max(20)));
    let _ = stream.set_read_timeout(dur);
    let _ = stream.set_write_timeout(dur);

    let req = RpcRequest {
        v: 1,
        id: 1,
        op: op.to_string(),
        params,
    };
    let bytes = serde_json::to_vec(&req).ok()?;
    write_frame(&mut stream, &bytes).ok()?;

    let resp_bytes = read_frame(&mut stream).ok()?;
    serde_json::from_slice::<RpcResponse>(&resp_bytes).ok()
}

pub fn ping_daemon() -> Option<DaemonPingInfo> {
    let resp = call_daemon("daemon.ping", serde_json::json!({}), 120)?;
    if !resp.ok {
        return None;
    }
    serde_json::from_value::<DaemonPingInfo>(resp.data?).ok()
}

pub fn notify_daemon_reload() -> bool {
    call_daemon("config.reload", serde_json::json!({}), 150)
        .map(|r| r.ok)
        .unwrap_or(false)
}

pub fn clear_daemon_runtime_status() -> bool {
    call_daemon("status.clear", serde_json::json!({}), 150)
        .map(|r| r.ok)
        .unwrap_or(false)
}

pub fn get_daemon_settings() -> Option<DaemonSettings> {
    let resp = call_daemon("daemon.get_settings", serde_json::json!({}), 120)?;
    if !resp.ok {
        return None;
    }
    serde_json::from_value::<DaemonSettings>(resp.data?).ok()
}

pub fn set_daemon_dmesg_mirror(enabled: bool) -> Option<DaemonSettings> {
    let resp = call_daemon(
        "daemon.set_settings",
        serde_json::json!({ "dmesgMirror": enabled }),
        150,
    )?;
    if !resp.ok {
        return None;
    }
    serde_json::from_value::<DaemonSettings>(resp.data?).ok()
}

pub fn query_daemon_liblog(
    after_seq: u64,
    pid: Option<i32>,
    limit: usize,
) -> Option<Vec<LiblogEntry>> {
    let resp = call_daemon(
        "liblog.query",
        serde_json::json!({
            "afterSeq": after_seq,
            "pid": pid.unwrap_or(0),
            "limit": limit,
        }),
        200,
    )?;
    if !resp.ok {
        return None;
    }
    serde_json::from_value::<Vec<LiblogEntry>>(resp.data?).ok()
}
