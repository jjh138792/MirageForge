// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

use crate::fs_atomic::{ensure_dir, is_safe_token};
use crate::models::*;
use rusqlite::{params, Connection, OptionalExtension};
use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::time::{SystemTime, UNIX_EPOCH};

const MAX_RUNTIME_STATUS_ROWS: usize = 128;

fn now_unix_sec() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0)
}

fn tighten_db_permissions() {
    for suffix in ["", "-wal", "-shm"] {
        let path = format!("{}{}", MIRAGE_DB, suffix);
        let _ = fs::set_permissions(&path, fs::Permissions::from_mode(0o600));
    }
}

pub fn open_db() -> Result<Connection, rusqlite::Error> {
    ensure_dir(DATA_ROOT_DIR, 0o700);
    let conn = Connection::open(MIRAGE_DB)?;
    conn.execute_batch(
        "PRAGMA journal_mode = WAL;
         PRAGMA synchronous = NORMAL;
         PRAGMA busy_timeout = 3000;
         PRAGMA foreign_keys = ON;",
    )?;
    init_schema(&conn)?;
    tighten_db_permissions();
    Ok(conn)
}

fn init_schema(conn: &Connection) -> Result<(), rusqlite::Error> {
    conn.execute_batch(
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
            prop_mode        TEXT    NOT NULL DEFAULT 'mount_ns',
            enable_gl        INTEGER NOT NULL DEFAULT 1,
            gpu_mode         TEXT    NOT NULL DEFAULT 'safe',
            enable_hdr       INTEGER NOT NULL DEFAULT 0,
            enable_cpu       INTEGER NOT NULL DEFAULT 1,
            enable_mem       INTEGER NOT NULL DEFAULT 1,
            enable_vfs_nodes INTEGER NOT NULL DEFAULT 1,
            enable_mount_ns  INTEGER NOT NULL DEFAULT 1,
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

        CREATE TABLE IF NOT EXISTS runtime_status (
            pkg             TEXT PRIMARY KEY,
            timestamp       INTEGER NOT NULL,
            pid             INTEGER NOT NULL,
            prop_req        TEXT NOT NULL,
            prop_eff        TEXT NOT NULL,
            prop_verified   INTEGER NOT NULL,
            prop_inserted   INTEGER NOT NULL,
            vfs_mounted     INTEGER NOT NULL,
            vfs_requested   INTEGER NOT NULL,
            live_nodes      INTEGER NOT NULL,
            zero_residence  INTEGER NOT NULL,
            diag            TEXT NOT NULL
        );

        CREATE TABLE IF NOT EXISTS kv_settings (
            key        TEXT PRIMARY KEY,
            value_json TEXT NOT NULL,
            updated_at INTEGER NOT NULL
        );

        PRAGMA user_version = 1;",
    )
}

pub fn is_db_empty(conn: &Connection) -> bool {
    let tpl_cnt: i64 = conn
        .query_row("SELECT COUNT(*) FROM templates", [], |r| r.get(0))
        .unwrap_or(0);
    let route_cnt: i64 = conn
        .query_row("SELECT COUNT(*) FROM routes", [], |r| r.get(0))
        .unwrap_or(0);
    let kv_cnt: i64 = conn
        .query_row("SELECT COUNT(*) FROM kv_settings", [], |r| r.get(0))
        .unwrap_or(0);
    tpl_cnt == 0 && route_cnt == 0 && kv_cnt == 0
}

pub fn load_templates(conn: &Connection) -> BTreeMap<String, DeviceTemplate> {
    let mut map = BTreeMap::new();
    let mut stmt = match conn.prepare("SELECT id, data_json FROM templates ORDER BY id ASC") {
        Ok(s) => s,
        Err(_) => return map,
    };
    let rows = match stmt.query_map([], |row| {
        Ok((row.get::<_, String>(0)?, row.get::<_, String>(1)?))
    }) {
        Ok(r) => r,
        Err(_) => return map,
    };
    for row in rows.flatten() {
        let (id, json_str) = row;
        if !is_safe_token(&id) {
            continue;
        }
        if let Ok(mut tpl) = serde_json::from_str::<DeviceTemplate>(&json_str) {
            tpl.id = id.clone();
            if tpl.name.trim().is_empty() {
                tpl.name = id.clone();
            }
            tpl.max_refresh_rate = sanitize_refresh_rate(tpl.max_refresh_rate);
            map.insert(id, tpl);
        }
    }
    map
}

pub fn load_routes(conn: &Connection) -> BTreeMap<String, AppRoute> {
    let mut map = BTreeMap::new();
    let mut stmt = match conn.prepare(
        "SELECT pkg, tpl_id, enable_build, prop_mode, enable_gl, gpu_mode, enable_hdr,
                enable_cpu, enable_mem, enable_vfs_nodes, enable_mount_ns, enable_probe,
                sdk_spoof, refresh_rate, process_scope, process_rules, overrides_json
         FROM routes ORDER BY pkg ASC",
    ) {
        Ok(s) => s,
        Err(_) => return map,
    };

    let rows = match stmt.query_map([], |row| {
        let pkg: String = row.get(0)?;
        let tpl_id: String = row.get(1)?;
        let build: i64 = row.get(2)?;
        let prop_mode: String = row.get(3)?;
        let gl: i64 = row.get(4)?;
        let gpu_mode: String = row.get(5)?;
        let hdr_spoof: i64 = row.get(6)?;
        let cpu: i64 = row.get(7)?;
        let mem: i64 = row.get(8)?;
        let vfs_nodes: i64 = row.get(9)?;
        let mount_ns: i64 = row.get(10)?;
        let probe: i64 = row.get(11)?;
        let sdk_spoof: i64 = row.get(12)?;
        let refresh_rate: i32 = row.get(13)?;
        let process_scope: String = row.get(14)?;
        let process_rules: String = row.get(15)?;
        let overrides_json: String = row.get(16)?;
        Ok((
            pkg,
            tpl_id,
            build != 0,
            prop_mode,
            gl != 0,
            gpu_mode,
            hdr_spoof != 0,
            cpu != 0,
            mem != 0,
            vfs_nodes != 0,
            mount_ns != 0,
            probe != 0,
            sdk_spoof != 0,
            refresh_rate,
            process_scope,
            process_rules,
            overrides_json,
        ))
    }) {
        Ok(r) => r,
        Err(_) => return map,
    };

    for row in rows.flatten() {
        let (
            pkg,
            tpl_id,
            build,
            prop_mode,
            gl,
            gpu_mode,
            hdr_spoof,
            cpu,
            mem,
            vfs_nodes,
            mount_ns,
            probe,
            sdk_spoof,
            refresh_rate,
            process_scope,
            process_rules,
            overrides_json,
        ) = row;
        if !is_safe_token(&pkg) || tpl_id.is_empty() {
            continue;
        }
        let overrides = serde_json::from_str::<AppOverrides>(&overrides_json).unwrap_or_default();
        let mut r = AppRoute {
            pkg_name: pkg.clone(),
            tpl_id,
            build,
            prop_mode,
            cow_prop: false,
            gl,
            gpu_mode,
            vfs: cpu || mem || vfs_nodes,
            cpu,
            mem,
            vfs_nodes,
            probe,
            sdk_spoof,
            hdr_spoof,
            refresh_rate: sanitize_refresh_rate(refresh_rate),
            mount_ns,
            process_scope,
            process_rules,
            overrides,
        };
        r.normalize();
        if r.is_any_enabled() {
            map.insert(pkg, r);
        }
    }
    map
}

pub fn load_kv_json(conn: &Connection, key: &str) -> Option<String> {
    conn.query_row(
        "SELECT value_json FROM kv_settings WHERE key = ?1",
        params![key],
        |row| row.get::<_, String>(0),
    )
    .optional()
    .ok()
    .flatten()
}

pub fn save_kv_json(conn: &Connection, key: &str, value_json: &str) -> Result<(), rusqlite::Error> {
    conn.execute(
        "INSERT INTO kv_settings (key, value_json, updated_at)
         VALUES (?1, ?2, ?3)
         ON CONFLICT(key) DO UPDATE SET
            value_json = excluded.value_json,
            updated_at = excluded.updated_at",
        params![key, value_json, now_unix_sec()],
    )?;
    tighten_db_permissions();
    Ok(())
}

pub fn load_auto_spoof(conn: &Connection) -> Option<AutoSpoofConfig> {
    let raw = load_kv_json(conn, "auto_spoof")?;
    let mut cfg = serde_json::from_str::<AutoSpoofConfig>(&raw).ok()?;
    cfg.normalize();
    Some(cfg)
}

pub fn save_auto_spoof(conn: &Connection, cfg: &AutoSpoofConfig) -> Result<(), rusqlite::Error> {
    let payload = serde_json::to_string(cfg).unwrap_or_else(|_| "{}".into());
    save_kv_json(conn, "auto_spoof", &payload)
}

pub fn load_known_pkgs(conn: &Connection) -> Option<BTreeSet<String>> {
    let raw = load_kv_json(conn, "known_pkgs")?;
    serde_json::from_str::<BTreeSet<String>>(&raw).ok()
}

pub fn save_known_pkgs(conn: &Connection, pkgs: &BTreeSet<String>) -> Result<(), rusqlite::Error> {
    let payload = serde_json::to_string(pkgs).unwrap_or_else(|_| "[]".into());
    save_kv_json(conn, "known_pkgs", &payload)
}

pub fn save_all_state(
    conn: &mut Connection,
    templates: &BTreeMap<String, DeviceTemplate>,
    routes: &BTreeMap<String, AppRoute>,
    auto_spoof: &AutoSpoofConfig,
) -> Result<(), rusqlite::Error> {
    let now = now_unix_sec();
    let tx = conn.transaction()?;

    tx.execute("DELETE FROM templates", [])?;
    {
        let mut stmt = tx.prepare(
            "INSERT INTO templates (id, name, data_json, updated_at)
             VALUES (?1, ?2, ?3, ?4)",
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
                enable_cpu, enable_mem, enable_vfs_nodes, enable_mount_ns, enable_probe,
                sdk_spoof, refresh_rate, process_scope, process_rules,
                sim_mode, sim_config_json, overrides_json, updated_at
             ) VALUES (
                ?1, ?2, ?3, ?4, ?5, ?6, ?7,
                ?8, ?9, ?10, ?11, ?12,
                ?13, ?14, ?15, ?16,
                'off', '{}', ?17, ?18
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
                r.mem as i64,
                r.vfs_nodes as i64,
                r.mount_ns as i64,
                r.probe as i64,
                r.sdk_spoof as i64,
                sanitize_refresh_rate(r.refresh_rate),
                r.process_scope,
                r.process_rules,
                ovr_json,
                now
            ])?;
        }
    }

    let auto_json = serde_json::to_string(auto_spoof).unwrap_or_else(|_| "{}".into());
    tx.execute(
        "INSERT INTO kv_settings (key, value_json, updated_at)
         VALUES ('auto_spoof', ?1, ?2)
         ON CONFLICT(key) DO UPDATE SET
            value_json = excluded.value_json,
            updated_at = excluded.updated_at",
        params![auto_json, now],
    )?;

    tx.commit()?;
    tighten_db_permissions();
    Ok(())
}

pub fn load_runtime_status(conn: &Connection) -> BTreeMap<String, RuntimeStatusEntry> {
    let mut map = BTreeMap::new();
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
                timestamp: row.get(1)?,
                pid: row.get(2)?,
                prop_req: row.get(3)?,
                prop_eff: row.get(4)?,
                prop_verified: row.get::<_, i64>(5)? as u32,
                prop_inserted: row.get::<_, i64>(6)? as u32,
                vfs_mounted: row.get::<_, i64>(7)? as u32,
                vfs_requested: row.get::<_, i64>(8)? as u32,
                live_nodes: row.get::<_, i64>(9)? as u32,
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

pub fn upsert_runtime_status(
    conn: &Connection,
    pkg: &str,
    rec: &RuntimeStatusEntry,
) -> Result<(), rusqlite::Error> {
    conn.execute(
        "INSERT INTO runtime_status (
            pkg, timestamp, pid, prop_req, prop_eff, prop_verified, prop_inserted,
            vfs_mounted, vfs_requested, live_nodes, zero_residence, diag
         ) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)
         ON CONFLICT(pkg) DO UPDATE SET
            timestamp = excluded.timestamp,
            pid = excluded.pid,
            prop_req = excluded.prop_req,
            prop_eff = excluded.prop_eff,
            prop_verified = excluded.prop_verified,
            prop_inserted = excluded.prop_inserted,
            vfs_mounted = excluded.vfs_mounted,
            vfs_requested = excluded.vfs_requested,
            live_nodes = excluded.live_nodes,
            zero_residence = excluded.zero_residence,
            diag = excluded.diag",
        params![
            pkg,
            rec.timestamp,
            rec.pid,
            rec.prop_req,
            rec.prop_eff,
            rec.prop_verified as i64,
            rec.prop_inserted as i64,
            rec.vfs_mounted as i64,
            rec.vfs_requested as i64,
            rec.live_nodes as i64,
            rec.zero_residence as i64,
            rec.diag,
        ],
    )?;

    let cnt: i64 = conn
        .query_row("SELECT COUNT(*) FROM runtime_status", [], |r| r.get(0))
        .unwrap_or(0);
    if cnt as usize > MAX_RUNTIME_STATUS_ROWS {
        let excess = cnt - MAX_RUNTIME_STATUS_ROWS as i64;
        let _ = conn.execute(
            "DELETE FROM runtime_status WHERE pkg IN (
                SELECT pkg FROM runtime_status ORDER BY timestamp ASC LIMIT ?1
             )",
            params![excess],
        );
    }
    tighten_db_permissions();
    Ok(())
}

pub fn clear_runtime_status(conn: &Connection) -> Result<(), rusqlite::Error> {
    conn.execute("DELETE FROM runtime_status", [])?;
    Ok(())
}
