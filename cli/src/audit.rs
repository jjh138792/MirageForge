// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

use crate::fs_atomic::{is_safe_token, read_file_str};
use crate::store::StoreEngine;
use serde::Serialize;
use std::fs;
use std::path::Path;
use std::time::{SystemTime, UNIX_EPOCH};

#[derive(Debug, Clone, Serialize)]
pub struct AuditProcessEntry {
    pub pid: i32,
    pub uid: u32,
    pub proc: String,
    #[serde(rename = "isMain")]
    pub is_main: bool,
    #[serde(rename = "isIsolated")]
    pub is_isolated: bool,
    #[serde(rename = "soMapsCount")]
    pub so_maps_count: u32,
    #[serde(rename = "anonPropCount")]
    pub anon_prop_count: u32,
    #[serde(rename = "propVmaTotal")]
    pub prop_vma_total: u32,
    #[serde(rename = "propVmaShared")]
    pub prop_vma_shared: u32,
    #[serde(rename = "propVmaPrivate")]
    pub prop_vma_private: u32,
    #[serde(rename = "propDirtyKb")]
    pub prop_dirty_kb: u64,
    #[serde(rename = "procMounts")]
    pub proc_mounts: u32,
    #[serde(rename = "sysMounts")]
    pub sys_mounts: u32,
    #[serde(rename = "propMounts")]
    pub prop_mounts: u32,
}

#[derive(Debug, Clone, Serialize)]
pub struct AuditCheckItem {
    pub id: String,
    pub title: String,
    pub status: String, // "pass" | "warn" | "fail" | "info"
    pub summary: String,
    pub detail: String,
}

#[derive(Debug, Clone, Serialize)]
pub struct AuditReport {
    pub pkg: String,
    pub timestamp: i64,
    pub configured: bool,
    #[serde(rename = "tplId")]
    pub tpl_id: String,
    #[serde(rename = "propMode")]
    pub prop_mode: String,
    #[serde(rename = "gpuMode")]
    pub gpu_mode: String,
    #[serde(rename = "mountNs")]
    pub mount_ns: bool,
    #[serde(rename = "processScope")]
    pub process_scope: String,
    pub probe: bool,
    pub running: bool,
    pub overall: String, // "PASS" | "WARN" | "FAIL"
    pub processes: Vec<AuditProcessEntry>,
    #[serde(rename = "hostLeakedMounts")]
    pub host_leaked_mounts: u32,
    #[serde(rename = "stageDirResidue")]
    pub stage_dir_residue: u32,
    pub checks: Vec<AuditCheckItem>,
    pub suggestions: Vec<String>,
}

fn read_proc_uid(pid: i32) -> u32 {
    let raw = read_file_str(&format!("/proc/{}/status", pid));
    for line in raw.lines() {
        if let Some(rest) = line.strip_prefix("Uid:") {
            if let Some(first) = rest.split_whitespace().next() {
                if let Ok(uid) = first.parse::<u32>() {
                    return uid;
                }
            }
        }
    }
    0
}

fn read_proc_cmdline_name(pid: i32) -> String {
    let bytes = match fs::read(format!("/proc/{}/cmdline", pid)) {
        Ok(b) if !b.is_empty() => b,
        _ => return String::new(),
    };
    let end = bytes.iter().position(|&b| b == 0).unwrap_or(bytes.len());
    String::from_utf8_lossy(&bytes[..end]).trim().to_string()
}

fn proc_belongs_to_pkg(proc_name: &str, pkg: &str) -> bool {
    if proc_name == pkg {
        return true;
    }
    if let Some(rest) = proc_name.strip_prefix(pkg) {
        return rest.starts_with(':')
            || rest == "_zygote"
            || rest.starts_with("_zygote_");
    }
    false
}

fn is_isolated_process(proc_name: &str, uid: u32) -> bool {
    let app_id = uid % 100_000;
    if (90_000..=99_999).contains(&app_id) {
        return true;
    }
    let lower = proc_name.to_ascii_lowercase();
    lower.contains(":sandboxed_process")
        || lower.contains(":privileged_process")
        || lower.contains("webview_service")
        || lower.contains("_zygote")
}

fn inspect_maps(pid: i32) -> (u32, u32) {
    let raw = read_file_str(&format!("/proc/{}/maps", pid));
    let mut so_cnt = 0u32;
    let mut anon_prop_cnt = 0u32;
    for line in raw.lines() {
        if line.contains("mirage_forge") {
            so_cnt += 1;
        }
        if line.contains("[anon:SystemProperties]") {
            anon_prop_cnt += 1;
        }
    }
    (so_cnt, anon_prop_cnt)
}

fn inspect_smaps_props(pid: i32) -> (u32, u32, u32, u64) {
    let raw = read_file_str(&format!("/proc/{}/smaps", pid));
    let mut total = 0u32;
    let mut shared = 0u32;
    let mut private = 0u32;
    let mut dirty_kb = 0u64;
    let mut in_private_prop_vma = false;

    for line in raw.lines() {
        // VMA 头部行格式: "7a000000-7a020000 r--s 00000000 ..."
        let is_vma_hdr = line.as_bytes().first().map(|b| b.is_ascii_hexdigit()).unwrap_or(false)
            && line.contains('-');
        if is_vma_hdr {
            in_private_prop_vma = false;
            if line.contains("/__properties__/") {
                total += 1;
                if let Some(perms) = line.split_whitespace().nth(1) {
                    if perms.ends_with('s') {
                        shared += 1;
                    } else if perms.ends_with('p') {
                        private += 1;
                        // 仅统计 MAP_PRIVATE 属性 VMA 的真实 COW 私有脏页，
                        // 排除 Linux smaps 对 mapcount==1 的 tmpfs r--s 共享页产生的 Private_Dirty 误报
                        in_private_prop_vma = true;
                    }
                }
            }
            continue;
        }

        if in_private_prop_vma {
            if let Some(rest) = line.strip_prefix("Private_Dirty:") {
                if let Some(num_str) = rest.split_whitespace().next() {
                    if let Ok(kb) = num_str.parse::<u64>() {
                        dirty_kb = dirty_kb.saturating_add(kb);
                    }
                }
            }
        }
    }

    (total, shared, private, dirty_kb)
}

fn inspect_mountinfo(pid: i32) -> (u32, u32, u32) {
    let raw = read_file_str(&format!("/proc/{}/mountinfo", pid));
    let mut proc_m = 0u32;
    let mut sys_m = 0u32;
    let mut prop_m = 0u32;

    for line in raw.lines() {
        let Some((lhs, rhs)) = line.split_once(" - ") else {
            continue;
        };
        let lcols: Vec<&str> = lhs.split_whitespace().collect();
        let rcols: Vec<&str> = rhs.split_whitespace().collect();
        if lcols.len() < 5 || rcols.is_empty() {
            continue;
        }
        let root = lcols[3];
        let mp = lcols[4];
        let fstype = rcols[0];
        let is_fake_bind = fstype == "tmpfs"
            || root.contains(".st_ns")
            || root.contains("mnt_stage")
            || root.contains("mirage")
            || root.contains("deleted");

        if mp.contains("/__properties__/") {
            prop_m += 1;
        } else if mp.starts_with("/proc/") && is_fake_bind {
            proc_m += 1;
        } else if mp.starts_with("/sys/") && is_fake_bind {
            // 排除系统原生 cgroup/fs tmpfs 挂载，只计硬件伪装节点
            if mp.starts_with("/sys/devices/")
                || mp.starts_with("/sys/bus/")
                || mp.starts_with("/sys/class/")
                || mp.starts_with("/sys/firmware/")
                || root.contains(".st_ns")
                || root.contains("mnt_stage")
            {
                sys_m += 1;
            }
        }
    }

    (proc_m, sys_m, prop_m)
}

fn inspect_host_pollution() -> (u32, u32) {
    let (p1, s1, pr1) = inspect_mountinfo(1);
    let leaked = p1 + s1 + pr1;

    let stage_dir = Path::new("/data/local/tmp/.st_ns");
    let residue = if stage_dir.is_dir() {
        fs::read_dir(stage_dir)
            .map(|rd| rd.flatten().count() as u32)
            .unwrap_or(0)
    } else {
        0
    };
    (leaked, residue)
}

pub fn audit_package(pkg: &str) -> AuditReport {
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0);

    let mut store = StoreEngine::new();
    store.init_storage(false);
    let route = store.routes.get(pkg).cloned();

    let (host_leaked_mounts, stage_dir_residue) = inspect_host_pollution();

    let mut processes = Vec::new();
    if is_safe_token(pkg) {
        if let Ok(entries) = fs::read_dir("/proc") {
            for ent in entries.flatten() {
                let fname = ent.file_name();
                let pid = match fname.to_str().and_then(|s| s.parse::<i32>().ok()) {
                    Some(p) if p > 1 => p,
                    _ => continue,
                };
                let proc_name = read_proc_cmdline_name(pid);
                if proc_name.is_empty() || !proc_belongs_to_pkg(&proc_name, pkg) {
                    continue;
                }
                let uid = read_proc_uid(pid);
                let is_main = proc_name == pkg;
                let is_isolated = is_isolated_process(&proc_name, uid);
                let (so_maps_count, anon_prop_count) = inspect_maps(pid);
                let (prop_vma_total, prop_vma_shared, prop_vma_private, prop_dirty_kb) =
                    inspect_smaps_props(pid);
                let (proc_mounts, sys_mounts, prop_mounts) = inspect_mountinfo(pid);

                processes.push(AuditProcessEntry {
                    pid,
                    uid,
                    proc: proc_name,
                    is_main,
                    is_isolated,
                    so_maps_count,
                    anon_prop_count,
                    prop_vma_total,
                    prop_vma_shared,
                    prop_vma_private,
                    prop_dirty_kb,
                    proc_mounts,
                    sys_mounts,
                    prop_mounts,
                });
            }
        }
    }

    processes.sort_by(|a, b| b.is_main.cmp(&a.is_main).then_with(|| a.pid.cmp(&b.pid)));

    let running = !processes.is_empty();
    let main_proc = processes.iter().find(|p| p.is_main).or_else(|| processes.first());
    let mut checks = Vec::with_capacity(6);
    let mut suggestions = Vec::new();

    // 1. 进程存活与隔离矩阵
    if !running {
        checks.push(AuditCheckItem {
            id: "process_matrix".into(),
            title: "进程存活与子进程隔离".into(),
            status: "warn".into(),
            summary: "目标应用当前未运行".into(),
            detail: "请先冷启动目标应用后再执行内核红队自检".into(),
        });
        suggestions.push("目标应用尚未启动，请先拉起应用后再复检。".into());
    } else {
        let isolated_list: Vec<&AuditProcessEntry> =
            processes.iter().filter(|p| p.is_isolated).collect();
        let leaked_isolated = isolated_list
            .iter()
            .filter(|p| p.so_maps_count > 0 || p.proc_mounts > 0 || p.sys_mounts > 0 || p.prop_mounts > 0)
            .count();

        let status = if route.as_ref().map(|r| r.process_scope.as_str()) != Some("all")
            && leaked_isolated > 0
        {
            "warn"
        } else {
            "pass"
        };
        checks.push(AuditCheckItem {
            id: "process_matrix".into(),
            title: "进程存活与子进程隔离".into(),
            status: status.into(),
            summary: format!(
                "共 {} 个进程（隔离/沙盒 {} 个）",
                processes.len(),
                isolated_list.len()
            ),
            detail: if leaked_isolated > 0 {
                format!("检测到 {} 个隔离进程存在挂载或模块映射", leaked_isolated)
            } else {
                "主进程与隔离/沙盒进程边界清晰，未发生越界注入".into()
            },
        });
    }

    // 2. 内存驻留与零痕迹 (maps)
    if let Some(mp) = main_proc {
        let (status, summary, detail) = if route.is_none() {
            if mp.so_maps_count == 0 && mp.anon_prop_count == 0 {
                ("pass", "原生模式：0 驻留、0 匿名属性区".into(), "未配置伪装，模块已彻底卸载".into())
            } else {
                (
                    "fail",
                    format!("原生模式异常残留 so={} anon={}", mp.so_maps_count, mp.anon_prop_count),
                    "请重启目标应用以清理旧进程映射".into(),
                )
            }
        } else if mp.so_maps_count == 0 && mp.anon_prop_count == 0 {
            (
                "pass",
                "DLCLOSE 零驻留达成".into(),
                format!("PID {} 的 /proc/maps 中 0 条 mirage_forge 痕迹", mp.pid),
            )
        } else if mp.anon_prop_count > 0 {
            suggestions.push("当前属性处于传统 Hook 模式留有 [anon:SystemProperties]，建议改用 MountNS 或纯 COW。".into());
            (
                "warn",
                format!("驻留中 (so={} anon_prop={})", mp.so_maps_count, mp.anon_prop_count),
                "检测到传统 Hook 合成匿名属性区".into(),
            )
        } else {
            if route.as_ref().map(|r| r.probe).unwrap_or(false) {
                suggestions.push("已开启「幻境探针」会阻止模块自卸载，排障结束后建议关闭。".into());
            }
            (
                "info",
                format!("按需常驻 (so={} 映射段)", mp.so_maps_count),
                "因启用了 GPU/RAM/高刷或探针等运行时钩子而合法常驻".into(),
            )
        };
        checks.push(AuditCheckItem {
            id: "maps_residence".into(),
            title: "内存映射与零驻留 (maps)".into(),
            status: status.into(),
            summary,
            detail,
        });
    } else {
        checks.push(AuditCheckItem {
            id: "maps_residence".into(),
            title: "内存映射与零驻留 (maps)".into(),
            status: "info".into(),
            summary: "等待进程运行".into(),
            detail: "未找到活跃主进程".into(),
        });
    }

    // 3. 属性区脏页审计 (smaps)
    if let Some(mp) = main_proc {
        let want_prop_ns = route
            .as_ref()
            .map(|r| r.build && r.prop_mode == "mount_ns")
            .unwrap_or(false);
        let (status, summary, detail) = if mp.prop_vma_private == 0 && mp.prop_dirty_kb == 0 {
            (
                "pass",
                format!(
                    "0 KB 私有映射脏页 ({} r--s / 0 r--p)",
                    mp.prop_vma_shared
                ),
                format!("共扫描 {} 个属性区 VMA，全部保持原生 r--s 零写时复制痕迹", mp.prop_vma_total),
            )
        } else if want_prop_ns {
            suggestions.push("期望 MountNS 属性引擎但检测到属性区私有映射脏页，可能已降级为原地 COW，请查看飞行记录仪 Stage 2。".into());
            (
                "warn",
                format!("属性区存在 {} KB 私有映射脏页", mp.prop_dirty_kb),
                format!("r--s={} r--p={}，疑似降级为原地 COW", mp.prop_vma_shared, mp.prop_vma_private),
            )
        } else {
            (
                "info",
                format!("原地 COW 私有脏页 {} KB (r--p={})", mp.prop_dirty_kb, mp.prop_vma_private),
                "已触发原地 COW 回退；正常 AArch64 匿名重定向 COW 与 MountNS 均可实现 0 KB 私有映射脏页".into(),
            )
        };
        checks.push(AuditCheckItem {
            id: "smaps_dirty".into(),
            title: "属性区脏页审计 (smaps)".into(),
            status: status.into(),
            summary,
            detail,
        });
    } else {
        checks.push(AuditCheckItem {
            id: "smaps_dirty".into(),
            title: "属性区脏页审计 (smaps)".into(),
            status: "info".into(),
            summary: "等待进程运行".into(),
            detail: "未找到活跃主进程".into(),
        });
    }

    // 4. 私有隔离挂载态 (mountinfo)
    if let Some(mp) = main_proc {
        let total_vfs_m = mp.proc_mounts + mp.sys_mounts;
        let want_vfs_ns = route.as_ref().map(|r| r.vfs && r.mount_ns).unwrap_or(false);
        let want_prop_ns = route
            .as_ref()
            .map(|r| r.build && r.prop_mode == "mount_ns")
            .unwrap_or(false);

        let (status, summary, detail) = if route.is_none() {
            if total_vfs_m == 0 && mp.prop_mounts == 0 {
                ("pass", "原生模式：0 私有挂载".into(), "与宿主机挂载树完全一致".into())
            } else {
                ("fail", format!("原生模式存在异常挂载 vfs={} prop={}", total_vfs_m, mp.prop_mounts), "请重启目标应用".into())
            }
        } else if want_vfs_ns && total_vfs_m == 0 {
            suggestions.push("已开启 VFS MountNS 但内核未见 /proc 或 /sys 私有挂载，已自动回退 PLT，请核查飞行记录仪 Stage 3。".into());
            (
                "warn",
                format!("VFS MountNS 未生效 (prop={})", mp.prop_mounts),
                "目标进程 /proc/mountinfo 未见伪装节点挂载".into(),
            )
        } else if want_prop_ns && mp.prop_mounts == 0 && (mp.prop_dirty_kb > 0 || mp.prop_vma_private > 0) {
            (
                "warn",
                format!("VFS 挂载 {} 项，属性 MountNS 未命中", total_vfs_m),
                format!("/proc={} /sys={} /__properties__={}", mp.proc_mounts, mp.sys_mounts, mp.prop_mounts),
            )
        } else {
            (
                "pass",
                format!(
                    "私有挂载生效：/proc {} · /sys {} · 属性 {}",
                    mp.proc_mounts, mp.sys_mounts, mp.prop_mounts
                ),
                "隔离命名空间挂载正常".into(),
            )
        };
        checks.push(AuditCheckItem {
            id: "mountinfo_ns".into(),
            title: "私有命名空间挂载 (mountinfo)".into(),
            status: status.into(),
            summary,
            detail,
        });
    } else {
        checks.push(AuditCheckItem {
            id: "mountinfo_ns".into(),
            title: "私有命名空间挂载 (mountinfo)".into(),
            status: "info".into(),
            summary: "等待进程运行".into(),
            detail: "未找到活跃主进程".into(),
        });
    }

    // 5. 宿主机全局 0 污染核验
    let host_status = if host_leaked_mounts > 0 {
        suggestions.push("检测到全局 PID 1 命名空间存在挂载泄漏，请立即排查 MountNS 传播属性并重启设备！".into());
        "fail"
    } else if stage_dir_residue > 0 {
        "warn"
    } else {
        "pass"
    };
    checks.push(AuditCheckItem {
        id: "host_isolation".into(),
        title: "宿主机全局 0 污染".into(),
        status: host_status.into(),
        summary: if host_leaked_mounts == 0 && stage_dir_residue == 0 {
            "宿主机 0 挂载泄漏 · 0 暂存残留".into()
        } else {
            format!(
                "PID1 泄漏={} · 暂存目录残留={}",
                host_leaked_mounts, stage_dir_residue
            )
        },
        detail: "已核验 /proc/1/mountinfo 与 /data/local/tmp/.st_ns".into(),
    });

    // 6. 综合隐匿评级
    let has_fail = checks.iter().any(|c| c.status == "fail");
    let has_warn = checks.iter().any(|c| c.status == "warn");
    let overall = if has_fail {
        "FAIL"
    } else if has_warn {
        "WARN"
    } else {
        "PASS"
    };

    checks.push(AuditCheckItem {
        id: "verdict".into(),
        title: "综合红队隐匿评级".into(),
        status: match overall {
            "FAIL" => "fail",
            "WARN" => "warn",
            _ => "pass",
        }
        .into(),
        summary: format!("总体结论: {}", overall),
        detail: if suggestions.is_empty() {
            "全部内核硬指标核验通过，无已知暴露点".into()
        } else {
            suggestions.join("；")
        },
    });

    AuditReport {
        pkg: pkg.to_string(),
        timestamp: now,
        configured: route.is_some(),
        tpl_id: route.as_ref().map(|r| r.tpl_id.clone()).unwrap_or_default(),
        prop_mode: route
            .as_ref()
            .map(|r| if r.build { r.prop_mode.clone() } else { "off".into() })
            .unwrap_or_else(|| "off".into()),
        gpu_mode: route
            .as_ref()
            .map(|r| if r.gl { r.gpu_mode.clone() } else { "off".into() })
            .unwrap_or_else(|| "off".into()),
        mount_ns: route.as_ref().map(|r| r.mount_ns).unwrap_or(false),
        process_scope: route
            .as_ref()
            .map(|r| r.process_scope.clone())
            .unwrap_or_else(|| "smart".into()),
        probe: route.as_ref().map(|r| r.probe).unwrap_or(false),
        running,
        overall: overall.into(),
        processes,
        host_leaked_mounts,
        stage_dir_residue,
        checks,
        suggestions,
    }
}
