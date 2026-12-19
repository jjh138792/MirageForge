// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

use crate::fs_atomic::{ensure_dir, is_safe_token, read_file_str, write_file_atomic};
use crate::models::*;
use rusqlite::{params, Connection, OptionalExtension, TransactionBehavior};
use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::path::Path;
use std::process;
use std::time::{SystemTime, UNIX_EPOCH};

const SCHEMA_VERSION: i64 = 2;
const MAX_RUNTIME_STATUS_ROWS: i64 = 128;

const KV_AUTO_SPOOF: &str = "auto_spoof";
const KV_KNOWN_PKGS: &str = "known_pkgs";
const KV_MIGRATED_V14: &str = "legacy_migrated_v14";

fn unix_now_sec() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0)
}

fn secure_db_file_perms(db_path: &str) {
    let wal_path = format!("{}-wal", db_path);
    let shm_path = format!("{}-shm", db_path);
    for p in [db_path, wal_path.as_str(), shm_path.as_str()] {
        if Path::new(p).exists() {
            let _ = fs::set_permissions(p, fs::Permissions::from_mode(0o600));
        }
    }
}

fn table_has_column(tx: &Connection, table: &str, col_name: &str) -> rusqlite::Result<bool> {
    let mut stmt = tx.prepare(&format!("PRAGMA table_info({})", table))?;
    let rows = stmt.query_map([], |row| row.get::<_, String>(1))?;
    for name in rows.flatten() {
        if name.eq_ignore_ascii_case(col_name) {
            return Ok(true);
        }
    }
    Ok(false)
}

fn init_schema(conn: &mut Connection) -> rusqlite::Result<()> {
    // 1. 先设置纯连接级无锁 PRAGMA，确保后续任何锁竞争都能正常等待 busy_timeout
    conn.execute_batch(
        "PRAGMA busy_timeout = 3000;
         PRAGMA synchronous = NORMAL;
         PRAGMA temp_store = MEMORY;
         PRAGMA foreign_keys = ON;",
    )?;

    // 2. 先只读查询当前 journal_mode；已是 WAL 时不再赋值，避免只读连接触发写锁争抢
    let cur_mode: String = conn.query_row("PRAGMA journal_mode", [], |row| row.get(0))?;
    if !cur_mode.eq_ignore_ascii_case("wal") {
        let _: String = conn.query_row("PRAGMA journal_mode = WAL", [], |row| row.get(0))?;
    }

    // 3. 只读检查 user_version；已是最新版本直接返回（零写锁）
    let cur_ver: i64 = conn.query_row("PRAGMA user_version", [], |row| row.get(0))?;
    if cur_ver < SCHEMA_VERSION {
        let tx = conn.transaction_with_behavior(TransactionBehavior::Immediate)?;
        let ver_in_tx: i64 = tx.query_row("PRAGMA user_version", [], |row| row.get(0))?;
        if ver_in_tx == 0 {
            tx.execute_batch(
                "CREATE TABLE IF NOT EXISTS templates (
                     id          TEXT PRIMARY KEY,
                     name        TEXT NOT NULL,
                     data_json   TEXT NOT NULL,
                     updated_at  INTEGER NOT NULL
                 );

                 CREATE TABLE IF NOT EXISTS routes (
                     pkg              TEXT PRIMARY KEY,
                     tpl_id           TEXT NOT NULL,
                     enable_build     INTEGER NOT NULL DEFAULT 1,
                     prop_mode        TEXT    NOT NULL DEFAULT 'cow',
                     enable_gl        INTEGER NOT NULL DEFAULT 0,
                     gpu_mode         TEXT    NOT NULL DEFAULT 'safe',
                     enable_hdr       INTEGER NOT NULL DEFAULT 0,
                     enable_cpu       INTEGER NOT NULL DEFAULT 0,
                     cpu_mode         TEXT    NOT NULL DEFAULT 'minimal',
                     enable_mem       INTEGER NOT NULL DEFAULT 0,
                     vfs_mode         TEXT    NOT NULL DEFAULT 'off',
                     enable_vfs_nodes INTEGER NOT NULL DEFAULT 0,
                     enable_mount_ns  INTEGER NOT NULL DEFAULT 0,
                     enable_probe     INTEGER NOT NULL DEFAULT 0,
                     sdk_spoof        INTEGER NOT NULL DEFAULT 0,
                     refresh_rate     INTEGER NOT NULL DEFAULT 0,
                     process_scope    TEXT    NOT NULL DEFAULT 'smart',
                     process_rules    TEXT    NOT NULL DEFAULT '',
                     sim_mode         TEXT    NOT NULL DEFAULT 'off',
                     sim_config_json  TEXT    NOT NULL DEFAULT '{}',
                     overrides_json   TEXT    NOT NULL DEFAULT '{}',
                     updated_at       INTEGER NOT NULL
                 );

                 CREATE INDEX IF NOT EXISTS idx_routes_tpl_id ON routes(tpl_id);

                 CREATE TABLE IF NOT EXISTS runtime_status (
                     pkg             TEXT PRIMARY KEY,
                     timestamp       INTEGER NOT NULL,
                     pid             INTEGER NOT NULL,
                     prop_req        TEXT    NOT NULL,
                     prop_eff        TEXT    NOT NULL,
                     prop_verified   INTEGER NOT NULL,
                     prop_inserted   INTEGER NOT NULL,
                     vfs_mounted     INTEGER NOT NULL,
                     vfs_requested   INTEGER NOT NULL,
                     live_nodes      INTEGER NOT NULL,
                     zero_residence  INTEGER NOT NULL,
                     diag            TEXT    NOT NULL
                 );

                 CREATE INDEX IF NOT EXISTS idx_runtime_status_ts ON runtime_status(timestamp DESC);

                 CREATE TABLE IF NOT EXISTS kv_settings (
                     key        TEXT PRIMARY KEY,
                     value_json TEXT NOT NULL,
                     updated_at INTEGER NOT NULL
                 );

                 PRAGMA user_version = 2;",
            )?;
        } else if ver_in_tx == 1 {
            if !table_has_column(&tx, "routes", "vfs_mode")? {
                tx.execute(
                    "ALTER TABLE routes ADD COLUMN vfs_mode TEXT NOT NULL DEFAULT 'off'",
                    [],
                )?;
            }
            if !table_has_column(&tx, "routes", "cpu_mode")? {
                tx.execute(
                    "ALTER TABLE routes ADD COLUMN cpu_mode TEXT NOT NULL DEFAULT 'minimal'",
                    [],
                )?;
            }
            // 按 v1 存量路由位无损回填 vfs_mode
            tx.execute_batch(
                "UPDATE routes
                 SET vfs_mode = CASE
                     WHEN (enable_cpu != 0 OR enable_mem != 0 OR enable_vfs_nodes != 0) AND enable_mount_ns != 0 THEN 'mount_ns'
                     WHEN (enable_cpu != 0 OR enable_mem != 0 OR enable_vfs_nodes != 0) THEN 'plt'
                     ELSE 'off'
                 END;
                 PRAGMA user_version = 2;",
            )?;
        }
        tx.commit()?;
    }
    Ok(())
}

pub fn open_db_at(db_path: &str) -> rusqlite::Result<Connection> {
    if let Some(parent) = Path::new(db_path).parent().and_then(|p| p.to_str()) {
        if !parent.is_empty() {
            ensure_dir(parent, 0o700);
        }
    }
    let mut conn = Connection::open(db_path)?;
    init_schema(&mut conn)?;
    secure_db_file_perms(db_path);
    Ok(conn)
}

pub fn open_db() -> rusqlite::Result<Connection> {
    open_db_at(MIRAGE_DB)
}

pub fn ensure_initialized() {
    if let Ok(mut conn) = open_db() {
        let _ = migrate_legacy_files_if_needed(&mut conn);
    }
}

pub fn touch_apps_sync_stamp() -> bool {
    ensure_dir(DATA_ROOT_DIR, 0o700);
    ensure_dir(APPS_DIR, 0o700);
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let payload = format!("{}:{}\n", nanos, process::id());
    write_file_atomic(APPS_SYNC_STAMP, &payload, 0o600)
}

pub fn db_schema_and_size() -> (i64, u64) {
    let ver = open_db()
        .ok()
        .and_then(|c| c.query_row("PRAGMA user_version", [], |r| r.get::<_, i64>(0)).ok())
        .unwrap_or(0);
    let size = fs::metadata(MIRAGE_DB).map(|m| m.len()).unwrap_or(0);
    (ver, size)
}

// ============================================================================
// v1.4.0 -> v1.5.0 单事务无损自动迁移（旧文件改名 *.v14.bak 保留降级退路）
// ============================================================================
fn deserialize_legacy_tpl(raw: &str) -> Option<DeviceTemplate> {
    if raw.trim_start().starts_with('{') {
        return serde_json::from_str::<DeviceTemplate>(raw).ok();
    }
    let mut map = serde_json::Map::new();
    let mut custom = Vec::new();
    for line in raw.lines() {
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        if let Some(rest) = line.strip_prefix("CUSTOM_PROP:") {
            custom.push(rest.to_string());
            continue;
        }
        if let Some(eq) = line.find('=') {
            map.insert(
                line[..eq].to_string(),
                serde_json::Value::String(line[eq + 1..].to_string()),
            );
        }
    }
    map.insert("CUSTOM_PROPS".into(), serde_json::Value::String(custom.join("\n")));
    serde_json::from_value::<DeviceTemplate>(serde_json::Value::Object(map)).ok()
}

pub fn parse_legacy_routes_text(routes_raw: &str) -> BTreeMap<String, AppRoute> {
    let mut out = BTreeMap::new();
    for line in routes_raw.lines() {
        let tr = line.trim();
        if tr.is_empty() || tr.starts_with('#') {
            continue;
        }
        let parts: Vec<&str> = tr.split('|').collect();
        if parts.len() >= 6 && is_safe_token(parts[0]) && !parts[1].is_empty() {
            let raw_col7 = parts.get(7).and_then(|s| s.parse::<i32>().ok()).unwrap_or(0);
            let legacy_vfs = parts[4] == "1";
            let (legacy_cow, cpu, mem, vfs_nodes) = if parts.len() >= 13 {
                (
                    parts[9] == "1",
                    parts[10] == "1",
                    parts[11] == "1",
                    parts[12] == "1",
                )
            } else {
                (false, legacy_vfs, legacy_vfs, legacy_vfs)
            };

            let prop_mode = if let Some(m) = parts.get(13).filter(|s| !s.is_empty()) {
                sanitize_prop_mode(m)
            } else if legacy_cow {
                "cow".into()
            } else {
                "hook".into()
            };

            let hdr_spoof = parts.get(14).copied() == Some("1");
            let overrides = parts
                .get(15)
                .filter(|s| !s.is_empty())
                .and_then(|b64| base64_url_decode(b64))
                .and_then(|bytes| serde_json::from_slice::<AppOverrides>(&bytes).ok())
                .unwrap_or_default();

            let gpu_mode = parts
                .get(16)
                .filter(|s| !s.is_empty())
                .map(|s| sanitize_gpu_mode(s))
                .unwrap_or_else(|| "safe".into());

            let process_scope = parts
                .get(17)
                .filter(|s| !s.is_empty())
                .map(|s| sanitize_process_scope(s))
                .unwrap_or_else(|| "smart".into());

            let process_rules = parts
                .get(18)
                .filter(|s| !s.is_empty())
                .and_then(|b64| base64_url_decode(b64))
                .and_then(|bytes| String::from_utf8(bytes).ok())
                .map(|s| sanitize_process_rules(&s))
                .unwrap_or_default();

            let legacy_mount_ns = parts.get(8).copied() == Some("1");
            let vfs_mode = if cpu || mem || vfs_nodes {
                if legacy_mount_ns {
                    "mount_ns".into()
                } else {
                    "plt".into()
                }
            } else {
                "off".into()
            };

            let mut r = AppRoute {
                pkg_name: parts[0].to_string(),
                tpl_id: parts[1].to_string(),
                build: parts[2] == "1",
                prop_mode,
                cow_prop: false,
                gl: parts[3] == "1",
                gpu_mode,
                vfs: false,
                vfs_mode,
                cpu,
                cpu_mode: "minimal".into(),
                mem,
                vfs_nodes: false,
                probe: parts[5] == "1",
                sdk_spoof: parts.get(6).copied() == Some("1"),
                hdr_spoof,
                refresh_rate: sanitize_refresh_rate(raw_col7),
                mount_ns: false,
                process_scope,
                process_rules,
                overrides,
            };
            r.normalize();
            if r.is_any_enabled() {
                out.insert(r.pkg_name.clone(), r);
            }
        }
    }
    out
}

fn backup_legacy_file(path: &str) {
    let src = Path::new(path);
    if !src.exists() {
        return;
    }
    let bak = format!("{}.v14.bak", path);
    if !Path::new(&bak).exists() {
        let _ = fs::rename(src, &bak);
    }
}

pub fn migrate_legacy_files_if_needed(conn: &mut Connection) -> rusqlite::Result<bool> {
    let already_done: Option<String> = conn
        .query_row(
            "SELECT value_json FROM kv_settings WHERE key = ?1",
            params![KV_MIGRATED_V14],
            |r| r.get(0),
        )
        .optional()?;
    if already_done.is_some() {
        return Ok(false);
    }

    let tpl_cnt: i64 = conn.query_row("SELECT COUNT(*) FROM templates", [], |r| r.get(0))?;
    let route_cnt: i64 = conn.query_row("SELECT COUNT(*) FROM routes", [], |r| r.get(0))?;
    let now = unix_now_sec();

    if tpl_cnt > 0 || route_cnt > 0 {
        let tx = conn.transaction_with_behavior(TransactionBehavior::Immediate)?;
        tx.execute(
            "INSERT OR REPLACE INTO kv_settings (key, value_json, updated_at) VALUES (?1, ?2, ?3)",
            params![KV_MIGRATED_V14, "1", now],
        )?;
        tx.commit()?;
        return Ok(false);
    }

    let mut templates: BTreeMap<String, DeviceTemplate> = BTreeMap::new();
    let mut routes: BTreeMap<String, AppRoute> = BTreeMap::new();
    let mut auto_spoof: Option<AutoSpoofConfig> = None;

    // 1. 优先读取 templates/*.tpl
    if let Ok(entries) = fs::read_dir(TPL_DIR) {
        for entry in entries.flatten() {
            let path = entry.path();
            if path.extension().and_then(|s| s.to_str()) == Some("tpl") {
                if let Ok(raw) = fs::read_to_string(&path) {
                    if let Some(mut tpl) = deserialize_legacy_tpl(&raw) {
                        if is_safe_token(&tpl.id) {
                            tpl.max_refresh_rate = sanitize_refresh_rate(tpl.max_refresh_rate);
                            templates.insert(tpl.id.clone(), tpl);
                        }
                    }
                }
            }
        }
    }

    // 2. 兜底读取 config.json
    let cfg_raw = read_file_str(CONFIG_JSON);
    if let Ok(parsed) = serde_json::from_str::<FullStateExport>(&cfg_raw) {
        if templates.is_empty() {
            for (id, mut tpl) in parsed.templates {
                if is_safe_token(&id) {
                    tpl.id = id.clone();
                    tpl.max_refresh_rate = sanitize_refresh_rate(tpl.max_refresh_rate);
                    templates.insert(id, tpl);
                }
            }
        }
        for (pkg, mut r) in parsed.app_routes {
            if is_safe_token(&pkg) {
                r.pkg_name = pkg.clone();
                r.normalize();
                if r.is_any_enabled() {
                    routes.insert(pkg, r);
                }
            }
        }
        if !parsed.auto_spoof.tpl_id.is_empty() || parsed.auto_spoof.enabled {
            let mut cfg = parsed.auto_spoof;
            cfg.normalize();
            auto_spoof = Some(cfg);
        }
    }

    // 3. 读取 routes.db（权威覆盖 config.json 中的路由）
    let routes_raw = read_file_str(ROUTES_DB);
    if !routes_raw.trim().is_empty() {
        let parsed_routes = parse_legacy_routes_text(&routes_raw);
        for (pkg, r) in parsed_routes {
            routes.insert(pkg, r);
        }
    }

    // 4. 读取 auto_spoof.json
    let auto_raw = read_file_str(AUTO_SPOOF_JSON);
    if let Ok(mut cfg) = serde_json::from_str::<AutoSpoofConfig>(&auto_raw) {
        cfg.normalize();
        auto_spoof = Some(cfg);
    }

    // 5. 读取 known_pkgs.db
    let known_raw = read_file_str(KNOWN_PKGS_DB);
    let mut known_pkgs: BTreeSet<String> = BTreeSet::new();
    for line in known_raw.lines() {
        let tr = line.trim();
        if !tr.is_empty() && !tr.starts_with('#') && is_safe_token(tr) {
            known_pkgs.insert(tr.to_string());
        }
    }

    // 6. 读取 runtime_status.json
    let rt_raw = read_file_str(RUNTIME_STATUS_FILE);
    let runtime_map = serde_json::from_str::<BTreeMap<String, RuntimeStatusEntry>>(&rt_raw)
        .unwrap_or_default();

    let had_any_legacy = !templates.is_empty()
        || !routes.is_empty()
        || auto_spoof.is_some()
        || !known_pkgs.is_empty()
        || !runtime_map.is_empty();

    let tx = conn.transaction_with_behavior(TransactionBehavior::Immediate)?;

    // 事务内二次检查，防止并发启动重复迁移
    let done_in_tx: Option<String> = tx
        .query_row(
            "SELECT value_json FROM kv_settings WHERE key = ?1",
            params![KV_MIGRATED_V14],
            |r| r.get(0),
        )
        .optional()?;
    if done_in_tx.is_some() {
        tx.commit()?;
        return Ok(false);
    }

    {
        let mut stmt = tx.prepare(
            "INSERT OR REPLACE INTO templates (id, name, data_json, updated_at)
             VALUES (?1, ?2, ?3, ?4)",
        )?;
        for (id, tpl) in &templates {
            let data_json = serde_json::to_string(tpl).unwrap_or_else(|_| "{}".into());
            stmt.execute(params![id, tpl.name, data_json, now])?;
        }
    }

    {
        let mut stmt = tx.prepare(
            "INSERT OR REPLACE INTO routes (
                 pkg, tpl_id, enable_build, prop_mode, enable_gl, gpu_mode, enable_hdr,
                 enable_cpu, cpu_mode, enable_mem, vfs_mode, enable_vfs_nodes, enable_mount_ns,
                 enable_probe, sdk_spoof, refresh_rate, process_scope, process_rules,
                 sim_mode, sim_config_json, overrides_json, updated_at
             ) VALUES (
                 ?1, ?2, ?3, ?4, ?5, ?6, ?7,
                 ?8, ?9, ?10, ?11, ?12, ?13,
                 ?14, ?15, ?16, ?17, ?18,
                 'off', '{}', ?19, ?20
             )",
        )?;
        for (pkg, r) in &routes {
            if !templates.is_empty() && !templates.contains_key(&r.tpl_id) {
                continue;
            }
            let ovr_json = if r.overrides.is_empty() {
                "{}".to_string()
            } else {
                serde_json::to_string(&r.overrides).unwrap_or_else(|_| "{}".into())
            };
            stmt.execute(params![
                pkg,
                r.tpl_id,
                r.build as i64,
                r.prop_mode,
                r.gl as i64,
                r.gpu_mode,
                r.hdr_spoof as i64,
                r.cpu as i64,
                r.cpu_mode,
                r.mem as i64,
                r.vfs_mode,
                r.vfs_nodes as i64,
                r.mount_ns as i64,
                r.probe as i64,
                r.sdk_spoof as i64,
                r.refresh_rate as i64,
                r.process_scope,
                r.process_rules,
                ovr_json,
                now
            ])?;
        }
    }

    if let Some(cfg) = &auto_spoof {
        let val = serde_json::to_string(cfg).unwrap_or_else(|_| "{}".into());
        tx.execute(
            "INSERT OR REPLACE INTO kv_settings (key, value_json, updated_at) VALUES (?1, ?2, ?3)",
            params![KV_AUTO_SPOOF, val, now],
        )?;
    }

    if !known_pkgs.is_empty() {
        let val = serde_json::to_string(&known_pkgs).unwrap_or_else(|_| "[]".into());
        tx.execute(
            "INSERT OR REPLACE INTO kv_settings (key, value_json, updated_at) VALUES (?1, ?2, ?3)",
            params![KV_KNOWN_PKGS, val, now],
        )?;
    }

    {
        let mut stmt = tx.prepare(
            "INSERT OR REPLACE INTO runtime_status (
                 pkg, timestamp, pid, prop_req, prop_eff, prop_verified, prop_inserted,
                 vfs_mounted, vfs_requested, live_nodes, zero_residence, diag
             ) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)",
        )?;
        for (pkg, st) in &runtime_map {
            if !is_safe_token(pkg) {
                continue;
            }
            stmt.execute(params![
                pkg,
                st.timestamp,
                st.pid as i64,
                st.prop_req,
                st.prop_eff,
                st.prop_verified as i64,
                st.prop_inserted as i64,
                st.vfs_mounted as i64,
                st.vfs_requested as i64,
                st.live_nodes as i64,
                st.zero_residence as i64,
                st.diag
            ])?;
        }
    }

    tx.execute(
        "INSERT OR REPLACE INTO kv_settings (key, value_json, updated_at) VALUES (?1, ?2, ?3)",
        params![KV_MIGRATED_V14, "1", now],
    )?;

    tx.commit()?;
    secure_db_file_perms(MIRAGE_DB);

    if had_any_legacy {
        backup_legacy_file(ROUTES_DB);
        backup_legacy_file(AUTO_SPOOF_JSON);
        backup_legacy_file(KNOWN_PKGS_DB);
        backup_legacy_file(RUNTIME_STATUS_FILE);
        let _ = touch_apps_sync_stamp();
    }

    Ok(had_any_legacy)
}

// ============================================================================
// 核心表读写接口（模板 / 路由 / 自动托管 / 存量包 / 运行态）
// ============================================================================
pub fn load_full_state_from_conn(
    conn: &Connection,
) -> rusqlite::Result<(
    BTreeMap<String, DeviceTemplate>,
    BTreeMap<String, AppRoute>,
    AutoSpoofConfig,
)> {
    let mut templates = BTreeMap::new();
    {
        let mut stmt = conn.prepare("SELECT id, data_json FROM templates ORDER BY id ASC")?;
        let rows = stmt.query_map([], |row| {
            Ok((row.get::<_, String>(0)?, row.get::<_, String>(1)?))
        })?;
        for row in rows.flatten() {
            let (id, data_json) = row;
            if !is_safe_token(&id) {
                continue;
            }
            if let Ok(mut tpl) = serde_json::from_str::<DeviceTemplate>(&data_json) {
                tpl.id = id.clone();
                if tpl.name.trim().is_empty() {
                    tpl.name = id.clone();
                }
                tpl.max_refresh_rate = sanitize_refresh_rate(tpl.max_refresh_rate);
                templates.insert(id, tpl);
            }
        }
    }

    let mut routes = BTreeMap::new();
    {
        let mut stmt = conn.prepare(
            "SELECT pkg, tpl_id, enable_build, prop_mode, enable_gl, gpu_mode, enable_hdr,
                    enable_cpu, cpu_mode, enable_mem, vfs_mode, enable_vfs_nodes, enable_mount_ns,
                    enable_probe, sdk_spoof, refresh_rate, process_scope, process_rules, overrides_json
             FROM routes ORDER BY pkg ASC",
        )?;
        let rows = stmt.query_map([], |row| {
            let pkg: String = row.get(0)?;
            let tpl_id: String = row.get(1)?;
            let build: i64 = row.get(2)?;
            let prop_mode: String = row.get(3)?;
            let gl: i64 = row.get(4)?;
            let gpu_mode: String = row.get(5)?;
            let hdr_spoof: i64 = row.get(6)?;
            let cpu: i64 = row.get(7)?;
            let cpu_mode: String = row.get(8)?;
            let mem: i64 = row.get(9)?;
            let vfs_mode: String = row.get(10)?;
            let _vfs_nodes: i64 = row.get(11)?;
            let _mount_ns: i64 = row.get(12)?;
            let probe: i64 = row.get(13)?;
            let sdk_spoof: i64 = row.get(14)?;
            let refresh_rate: i64 = row.get(15)?;
            let process_scope: String = row.get(16)?;
            let process_rules: String = row.get(17)?;
            let overrides_json: String = row.get(18)?;

            let overrides = serde_json::from_str::<AppOverrides>(&overrides_json)
                .unwrap_or_default();

            let mut route = AppRoute {
                pkg_name: pkg,
                tpl_id,
                build: build != 0,
                prop_mode,
                cow_prop: false,
                gl: gl != 0,
                gpu_mode,
                vfs: false,
                vfs_mode,
                cpu: cpu != 0,
                cpu_mode,
                mem: mem != 0,
                vfs_nodes: false,
                probe: probe != 0,
                sdk_spoof: sdk_spoof != 0,
                hdr_spoof: hdr_spoof != 0,
                refresh_rate: sanitize_refresh_rate(refresh_rate as i32),
                mount_ns: false,
                process_scope,
                process_rules,
                overrides,
            };
            route.normalize();
            Ok(route)
        })?;
        for r in rows.flatten() {
            if is_safe_token(&r.pkg_name) && r.is_any_enabled() {
                routes.insert(r.pkg_name.clone(), r);
            }
        }
    }

    let auto_spoof = load_auto_spoof_from_conn(conn).unwrap_or_default();
    Ok((templates, routes, auto_spoof))
}

pub fn save_full_state_to_conn(
    conn: &mut Connection,
    templates: &BTreeMap<String, DeviceTemplate>,
    routes: &BTreeMap<String, AppRoute>,
    auto_spoof: &AutoSpoofConfig,
) -> rusqlite::Result<()> {
    let now = unix_now_sec();
    let tx = conn.transaction_with_behavior(TransactionBehavior::Immediate)?;

    tx.execute("DELETE FROM templates", [])?;
    {
        let mut stmt = tx.prepare(
            "INSERT INTO templates (id, name, data_json, updated_at) VALUES (?1, ?2, ?3, ?4)",
        )?;
        for (id, tpl) in templates {
            if !is_safe_token(id) {
                continue;
            }
            let data_json = serde_json::to_string(tpl).unwrap_or_else(|_| "{}".into());
            stmt.execute(params![id, tpl.name, data_json, now])?;
        }
    }

    tx.execute("DELETE FROM routes", [])?;
    {
        let mut stmt = tx.prepare(
            "INSERT INTO routes (
                 pkg, tpl_id, enable_build, prop_mode, enable_gl, gpu_mode, enable_hdr,
                 enable_cpu, cpu_mode, enable_mem, vfs_mode, enable_vfs_nodes, enable_mount_ns,
                 enable_probe, sdk_spoof, refresh_rate, process_scope, process_rules,
                 sim_mode, sim_config_json, overrides_json, updated_at
             ) VALUES (
                 ?1, ?2, ?3, ?4, ?5, ?6, ?7,
                 ?8, ?9, ?10, ?11, ?12, ?13,
                 ?14, ?15, ?16, ?17, ?18,
                 'off', '{}', ?19, ?20
             )",
        )?;
        for (pkg, r) in routes {
            if !is_safe_token(pkg) || !templates.contains_key(&r.tpl_id) || !r.is_any_enabled() {
                continue;
            }
            let ovr_json = if r.overrides.is_empty() {
                "{}".to_string()
            } else {
                serde_json::to_string(&r.overrides).unwrap_or_else(|_| "{}".into())
            };
            stmt.execute(params![
                pkg,
                r.tpl_id,
                r.build as i64,
                r.prop_mode,
                r.gl as i64,
                r.gpu_mode,
                r.hdr_spoof as i64,
                r.cpu as i64,
                r.cpu_mode,
                r.mem as i64,
                r.vfs_mode,
                r.vfs_nodes as i64,
                r.mount_ns as i64,
                r.probe as i64,
                r.sdk_spoof as i64,
                sanitize_refresh_rate(r.refresh_rate) as i64,
                r.process_scope,
                r.process_rules,
                ovr_json,
                now
            ])?;
        }
    }

    let auto_json = serde_json::to_string(auto_spoof).unwrap_or_else(|_| "{}".into());
    tx.execute(
        "INSERT OR REPLACE INTO kv_settings (key, value_json, updated_at) VALUES (?1, ?2, ?3)",
        params![KV_AUTO_SPOOF, auto_json, now],
    )?;

    tx.commit()?;
    Ok(())
}

pub fn save_full_state(
    templates: &BTreeMap<String, DeviceTemplate>,
    routes: &BTreeMap<String, AppRoute>,
    auto_spoof: &AutoSpoofConfig,
) -> bool {
    let mut conn = match open_db() {
        Ok(c) => c,
        Err(_) => return false,
    };
    let ok = save_full_state_to_conn(&mut conn, templates, routes, auto_spoof).is_ok();
    if ok {
        secure_db_file_perms(MIRAGE_DB);
    }
    ok
}

pub fn load_auto_spoof_from_conn(conn: &Connection) -> Option<AutoSpoofConfig> {
    let raw: Option<String> = conn
        .query_row(
            "SELECT value_json FROM kv_settings WHERE key = ?1",
            params![KV_AUTO_SPOOF],
            |r| r.get(0),
        )
        .optional()
        .ok()
        .flatten();
    raw.and_then(|s| serde_json::from_str::<AutoSpoofConfig>(&s).ok())
        .map(|mut c| {
            c.normalize();
            c
        })
}

pub fn load_auto_spoof() -> AutoSpoofConfig {
    if let Ok(mut conn) = open_db() {
        let _ = migrate_legacy_files_if_needed(&mut conn);
        if let Some(cfg) = load_auto_spoof_from_conn(&conn) {
            return cfg;
        }
    }
    AutoSpoofConfig::default()
}

pub fn save_auto_spoof(cfg: &AutoSpoofConfig) -> bool {
    let conn = match open_db() {
        Ok(c) => c,
        Err(_) => return false,
    };
    let val = serde_json::to_string(cfg).unwrap_or_else(|_| "{}".into());
    let ok = conn
        .execute(
            "INSERT OR REPLACE INTO kv_settings (key, value_json, updated_at) VALUES (?1, ?2, ?3)",
            params![KV_AUTO_SPOOF, val, unix_now_sec()],
        )
        .is_ok();
    if ok {
        secure_db_file_perms(MIRAGE_DB);
    }
    ok
}

pub fn load_known_packages() -> BTreeSet<String> {
    if let Ok(mut conn) = open_db() {
        let _ = migrate_legacy_files_if_needed(&mut conn);
        let raw: Option<String> = conn
            .query_row(
                "SELECT value_json FROM kv_settings WHERE key = ?1",
                params![KV_KNOWN_PKGS],
                |r| r.get(0),
            )
            .optional()
            .ok()
            .flatten();
        if let Some(s) = raw {
            if let Ok(set) = serde_json::from_str::<BTreeSet<String>>(&s) {
                return set;
            }
        }
    }
    BTreeSet::new()
}

pub fn save_known_packages(pkgs: &BTreeSet<String>) -> bool {
    let conn = match open_db() {
        Ok(c) => c,
        Err(_) => return false,
    };
    let val = serde_json::to_string(pkgs).unwrap_or_else(|_| "[]".into());
    let ok = conn
        .execute(
            "INSERT OR REPLACE INTO kv_settings (key, value_json, updated_at) VALUES (?1, ?2, ?3)",
            params![KV_KNOWN_PKGS, val, unix_now_sec()],
        )
        .is_ok();
    if ok {
        secure_db_file_perms(MIRAGE_DB);
    }
    ok
}

pub fn load_runtime_status() -> BTreeMap<String, RuntimeStatusEntry> {
    let mut map = BTreeMap::new();
    let mut conn = match open_db() {
        Ok(c) => c,
        Err(_) => return map,
    };
    let _ = migrate_legacy_files_if_needed(&mut conn);

    let mut stmt = match conn.prepare(
        "SELECT pkg, timestamp, pid, prop_req, prop_eff, prop_verified, prop_inserted,
                vfs_mounted, vfs_requested, live_nodes, zero_residence, diag
         FROM runtime_status ORDER BY pkg ASC",
    ) {
        Ok(s) => s,
        Err(_) => return map,
    };

    let rows = match stmt.query_map([], |row| {
        Ok((
            row.get::<_, String>(0)?,
            RuntimeStatusEntry {
                timestamp: row.get::<_, i64>(1)?,
                pid: row.get::<_, i64>(2)? as i32,
                prop_req: row.get(3)?,
                prop_eff: row.get(4)?,
                prop_verified: row.get::<_, i64>(5)?.max(0) as u32,
                prop_inserted: row.get::<_, i64>(6)?.max(0) as u32,
                vfs_mounted: row.get::<_, i64>(7)?.max(0) as u32,
                vfs_requested: row.get::<_, i64>(8)?.max(0) as u32,
                live_nodes: row.get::<_, i64>(9)?.max(0) as u32,
                zero_residence: row.get::<_, i64>(10)? != 0,
                diag: row.get(11)?,
            },
        ))
    }) {
        Ok(r) => r,
        Err(_) => return map,
    };

    for (pkg, entry) in rows.flatten() {
        map.insert(pkg, entry);
    }
    map
}

pub fn upsert_runtime_status(pkg: &str, rec: &RuntimeStatusEntry) -> bool {
    if !is_safe_token(pkg) {
        return false;
    }
    let mut conn = match open_db() {
        Ok(c) => c,
        Err(_) => return false,
    };
    let tx = match conn.transaction_with_behavior(TransactionBehavior::Immediate) {
        Ok(t) => t,
        Err(_) => return false,
    };
    let res = tx
        .execute(
            "INSERT OR REPLACE INTO runtime_status (
                 pkg, timestamp, pid, prop_req, prop_eff, prop_verified, prop_inserted,
                 vfs_mounted, vfs_requested, live_nodes, zero_residence, diag
             ) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)",
            params![
                pkg,
                rec.timestamp,
                rec.pid as i64,
                rec.prop_req,
                rec.prop_eff,
                rec.prop_verified as i64,
                rec.prop_inserted as i64,
                rec.vfs_mounted as i64,
                rec.vfs_requested as i64,
                rec.live_nodes as i64,
                rec.zero_residence as i64,
                rec.diag
            ],
        )
        .and_then(|_| {
            tx.execute(
                "DELETE FROM runtime_status
                 WHERE pkg NOT IN (
                     SELECT pkg FROM runtime_status ORDER BY timestamp DESC LIMIT ?1
                 )",
                params![MAX_RUNTIME_STATUS_ROWS],
            )
        });

    if res.is_ok() && tx.commit().is_ok() {
        secure_db_file_perms(MIRAGE_DB);
        true
    } else {
        false
    }
}

pub fn clear_runtime_status() {
    if let Ok(conn) = open_db() {
        let _ = conn.execute("DELETE FROM runtime_status", []);
        secure_db_file_perms(MIRAGE_DB);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_sqlite_state_roundtrip() {
        let tmp = format!(
            "/tmp/mirage_test_{}_{}.db",
            process::id(),
            unix_now_sec()
        );
        let mut conn = open_db_at(&tmp).expect("open temp sqlite db");

        let mode: String = conn
            .query_row("PRAGMA journal_mode", [], |r| r.get(0))
            .expect("query journal_mode");
        assert!(mode.eq_ignore_ascii_case("wal"));

        let writer_tx = conn
            .transaction_with_behavior(TransactionBehavior::Immediate)
            .expect("begin immediate write tx");
        let reader_conn = open_db_at(&tmp).expect("concurrent reader open should not need write lock");
        let reader_ver: i64 = reader_conn
            .query_row("PRAGMA user_version", [], |r| r.get(0))
            .expect("reader query user_version");
        assert_eq!(reader_ver, SCHEMA_VERSION);
        drop(reader_conn);
        writer_tx.commit().expect("commit writer tx");

        let mut tpls = BTreeMap::new();
        tpls.insert(
            "tpl_a".into(),
            DeviceTemplate {
                id: "tpl_a".into(),
                name: "Test Device".into(),
                model: "QA-150".into(),
                ..DeviceTemplate::default()
            },
        );

        let mut routes = BTreeMap::new();
        let mut route = AppRoute {
            pkg_name: "com.example.app".into(),
            tpl_id: "tpl_a".into(),
            build: false,
            prop_mode: "cow".into(),
            cow_prop: false,
            gl: true,
            gpu_mode: "full".into(),
            vfs: false,
            vfs_mode: "off".into(),
            cpu: true,
            cpu_mode: "auto".into(),
            mem: false,
            vfs_nodes: false,
            probe: false,
            sdk_spoof: false,
            hdr_spoof: true,
            refresh_rate: 120,
            mount_ns: false,
            process_scope: "custom".into(),
            process_rules: "+main,-:push".into(),
            overrides: AppOverrides {
                ram_gb: Some(24),
                cpu_cores: Some(8),
                custom_props: "ro.demo.flag=0".into(),
            },
        };
        route.normalize();
        routes.insert("com.example.app".into(), route);

        let mut auto_cfg = AutoSpoofConfig::default();
        auto_cfg.enabled = true;
        auto_cfg.tpl_id = "tpl_a".into();
        auto_cfg.normalize();

        save_full_state_to_conn(&mut conn, &tpls, &routes, &auto_cfg).expect("save_full_state");

        let (loaded_tpls, loaded_routes, loaded_auto) =
            load_full_state_from_conn(&conn).expect("load_full_state");
        assert_eq!(loaded_tpls.len(), 1);
        assert_eq!(loaded_tpls["tpl_a"].model, "QA-150");
        assert_eq!(loaded_routes.len(), 1);
        let lr = &loaded_routes["com.example.app"];
        assert!(!lr.build);
        assert!(lr.cpu);
        assert_eq!(lr.cpu_mode, "auto");
        assert_eq!(lr.prop_mode, "cow");
        assert!(lr.cow_prop);
        assert_eq!(lr.vfs_mode, "off");
        assert!(!lr.vfs);
        assert!(!lr.mount_ns);
        assert_eq!(lr.gpu_mode, "full");
        assert_eq!(lr.process_scope, "custom");
        assert_eq!(lr.process_rules, "+main,-:push");
        assert_eq!(lr.overrides.ram_gb, Some(24));
        assert_eq!(lr.overrides.custom_props, "ro.demo.flag=0");
        assert!(loaded_auto.enabled);
        assert!(loaded_auto.build);
        assert!(!loaded_auto.gl);
        assert!(!loaded_auto.cpu);
        assert_eq!(loaded_auto.cpu_mode, "minimal");
        assert!(!loaded_auto.mem);
        assert_eq!(loaded_auto.prop_mode, "cow");
        assert_eq!(loaded_auto.vfs_mode, "mount_ns");

        let _ = fs::remove_file(&tmp);
        let _ = fs::remove_file(format!("{}-wal", tmp));
        let _ = fs::remove_file(format!("{}-shm", tmp));
    }

    #[test]
    fn test_sqlite_v1_to_v2_migration() {
        let tmp = format!(
            "/tmp/mirage_test_v1v2_{}_{}.db",
            process::id(),
            unix_now_sec()
        );
        {
            let conn = Connection::open(&tmp).expect("create v1 db");
            conn.execute_batch(
                "CREATE TABLE templates (id TEXT PRIMARY KEY, name TEXT NOT NULL, data_json TEXT NOT NULL, updated_at INTEGER NOT NULL);
                 CREATE TABLE routes (
                     pkg TEXT PRIMARY KEY, tpl_id TEXT NOT NULL, enable_build INTEGER NOT NULL,
                     prop_mode TEXT NOT NULL, enable_gl INTEGER NOT NULL, gpu_mode TEXT NOT NULL,
                     enable_hdr INTEGER NOT NULL, enable_cpu INTEGER NOT NULL, enable_mem INTEGER NOT NULL,
                     enable_vfs_nodes INTEGER NOT NULL, enable_mount_ns INTEGER NOT NULL,
                     enable_probe INTEGER NOT NULL, sdk_spoof INTEGER NOT NULL, refresh_rate INTEGER NOT NULL,
                     process_scope TEXT NOT NULL, process_rules TEXT NOT NULL, sim_mode TEXT NOT NULL,
                     sim_config_json TEXT NOT NULL, overrides_json TEXT NOT NULL, updated_at INTEGER NOT NULL
                 );
                 CREATE TABLE runtime_status (pkg TEXT PRIMARY KEY, timestamp INTEGER NOT NULL, pid INTEGER NOT NULL, prop_req TEXT NOT NULL, prop_eff TEXT NOT NULL, prop_verified INTEGER NOT NULL, prop_inserted INTEGER NOT NULL, vfs_mounted INTEGER NOT NULL, vfs_requested INTEGER NOT NULL, live_nodes INTEGER NOT NULL, zero_residence INTEGER NOT NULL, diag TEXT NOT NULL);
                 CREATE TABLE kv_settings (key TEXT PRIMARY KEY, value_json TEXT NOT NULL, updated_at INTEGER NOT NULL);
                 INSERT INTO templates VALUES ('t1', 'T1', '{\"id\":\"t1\",\"name\":\"T1\"}', 1);
                 INSERT INTO routes VALUES ('app.ns', 't1', 1, 'mount_ns', 0, 'safe', 0, 1, 1, 1, 1, 0, 0, 0, 'smart', '', 'off', '{}', '{}', 1);
                 INSERT INTO routes VALUES ('app.plt', 't1', 1, 'cow', 0, 'safe', 0, 1, 0, 0, 0, 0, 0, 0, 'smart', '', 'off', '{}', '{}', 1);
                 INSERT INTO routes VALUES ('app.prop', 't1', 1, 'cow', 0, 'safe', 0, 0, 0, 0, 0, 0, 0, 0, 'smart', '', 'off', '{}', '{}', 1);
                 PRAGMA user_version = 1;",
            )
            .expect("seed v1 db");
        }

        let conn = open_db_at(&tmp).expect("upgrade v1 -> v2");
        let ver: i64 = conn
            .query_row("PRAGMA user_version", [], |r| r.get(0))
            .expect("query user_version");
        assert_eq!(ver, 2);

        let (_, routes, _) = load_full_state_from_conn(&conn).expect("load upgraded routes");
        assert_eq!(routes["app.ns"].vfs_mode, "mount_ns");
        assert!(routes["app.ns"].mount_ns);
        assert_eq!(routes["app.plt"].vfs_mode, "plt");
        assert!(routes["app.plt"].vfs);
        assert!(!routes["app.plt"].mount_ns);
        assert_eq!(routes["app.prop"].vfs_mode, "off");
        assert!(!routes["app.prop"].vfs);
        assert_eq!(routes["app.ns"].cpu_mode, "minimal");

        let _ = fs::remove_file(&tmp);
        let _ = fs::remove_file(format!("{}-wal", tmp));
        let _ = fs::remove_file(format!("{}-shm", tmp));
    }

    #[test]
    fn test_parse_legacy_19col_routes() {
        let ovr = AppOverrides {
            ram_gb: Some(16),
            cpu_cores: None,
            custom_props: "ro.foo=bar".into(),
        };
        let ovr_b64 = base64_url_encode(serde_json::to_string(&ovr).unwrap().as_bytes());
        let rules_b64 = base64_url_encode(b"+main,-:webview");
        let line = format!(
            "flar2.devcheck|vivo_x200_pro|1|1|1|0|0|120|1|0|1|1|1|mount_ns|1|{}|full|custom|{}\n",
            ovr_b64, rules_b64
        );
        let map = parse_legacy_routes_text(&line);
        let r = &map["flar2.devcheck"];
        assert_eq!(r.tpl_id, "vivo_x200_pro");
        assert_eq!(r.prop_mode, "mount_ns");
        assert_eq!(r.vfs_mode, "mount_ns");
        assert_eq!(r.cpu_mode, "minimal");
        assert_eq!(r.gpu_mode, "full");
        assert_eq!(r.process_scope, "custom");
        assert_eq!(r.process_rules, "+main,-:webview");
        assert_eq!(r.overrides.ram_gb, Some(16));
        assert_eq!(r.overrides.custom_props, "ro.foo=bar");
    }
}
