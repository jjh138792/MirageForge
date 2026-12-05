// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

use crate::fs_atomic::{ensure_dir, is_safe_token, write_file_atomic};
use crate::models::*;
use crate::store::StoreEngine;
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::time::{SystemTime, UNIX_EPOCH};

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct BackupBundle {
    #[serde(rename = "schemaVersion", default)]
    pub schema_version: u32,
    #[serde(rename = "exportedAt", default)]
    pub exported_at: i64,
    #[serde(default)]
    pub version: String,
    #[serde(rename = "versionCode", default)]
    pub version_code: u32,
    #[serde(default)]
    pub templates: BTreeMap<String, DeviceTemplate>,
    #[serde(rename = "appRoutes", default)]
    pub app_routes: BTreeMap<String, AppRoute>,
    #[serde(rename = "autoSpoof", default)]
    pub auto_spoof: Option<AutoSpoofConfig>,
}

#[derive(Debug, Clone, Serialize)]
pub struct BackupImportReport {
    pub ok: bool,
    pub mode: String,
    #[serde(rename = "templatesImported")]
    pub templates_imported: usize,
    #[serde(rename = "routesImported")]
    pub routes_imported: usize,
    #[serde(rename = "autoSpoofImported")]
    pub auto_spoof_imported: bool,
    #[serde(rename = "totalTemplates")]
    pub total_templates: usize,
    #[serde(rename = "totalRoutes")]
    pub total_routes: usize,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub error: Option<String>,
}

pub fn build_backup_json(store: &StoreEngine) -> String {
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0);

    let bundle = BackupBundle {
        schema_version: 2,
        exported_at: now,
        version: store.meta.version.clone(),
        version_code: store.meta.version_code,
        templates: store.templates.clone(),
        app_routes: store.routes.clone(),
        auto_spoof: Some(store.auto_spoof.clone()),
    };

    serde_json::to_string_pretty(&bundle).unwrap_or_else(|_| "{}".into()) + "\n"
}

pub fn export_backup_to_file(store: &StoreEngine, out_path: &str) -> bool {
    if out_path.is_empty() || out_path.contains("..") || !out_path.starts_with('/') {
        return false;
    }
    let payload = build_backup_json(store);
    write_file_atomic(out_path, &payload, 0o644)
}

pub fn import_backup_from_json(
    store: &mut StoreEngine,
    raw_json: &str,
    replace_mode: bool,
) -> BackupImportReport {
    let mode_str = if replace_mode { "replace" } else { "merge" }.to_string();

    let parsed = match serde_json::from_str::<BackupBundle>(raw_json) {
        Ok(b) => b,
        Err(e) => {
            return BackupImportReport {
                ok: false,
                mode: mode_str,
                templates_imported: 0,
                routes_imported: 0,
                auto_spoof_imported: false,
                total_templates: store.templates.len(),
                total_routes: store.routes.len(),
                error: Some(format!("json_parse_error: {}", e)),
            };
        }
    };

    if parsed.templates.is_empty() && parsed.app_routes.is_empty() && parsed.auto_spoof.is_none() {
        return BackupImportReport {
            ok: false,
            mode: mode_str,
            templates_imported: 0,
            routes_imported: 0,
            auto_spoof_imported: false,
            total_templates: store.templates.len(),
            total_routes: store.routes.len(),
            error: Some("empty_backup_payload".into()),
        };
    }

    if replace_mode {
        store.templates.clear();
        store.routes.clear();
    }

    let mut tpl_cnt = 0usize;
    for (map_key, mut tpl) in parsed.templates {
        let id = if !tpl.id.trim().is_empty() {
            tpl.id.trim().to_string()
        } else {
            map_key.trim().to_string()
        };
        if !is_safe_token(&id) {
            continue;
        }
        tpl.id = id.clone();
        if tpl.name.trim().is_empty() {
            tpl.name = id.clone();
        }
        tpl.max_refresh_rate = sanitize_refresh_rate(tpl.max_refresh_rate);
        store.templates.insert(id, tpl);
        tpl_cnt += 1;
    }

    let mut route_cnt = 0usize;
    for (pkg, mut r) in parsed.app_routes {
        if !is_safe_token(&pkg) || !store.templates.contains_key(&r.tpl_id) {
            continue;
        }
        r.pkg_name = pkg.clone();
        r.normalize();
        if r.is_any_enabled() {
            store.routes.insert(pkg, r);
            route_cnt += 1;
        }
    }

    let mut auto_imported = false;
    if let Some(mut auto_cfg) = parsed.auto_spoof {
        auto_cfg.normalize();
        if auto_cfg.enabled && !store.templates.contains_key(&auto_cfg.tpl_id) {
            auto_cfg.enabled = false;
        }
        store.auto_spoof = auto_cfg;
        ensure_dir(DATA_ROOT_DIR, 0o700);
        let auto_payload =
            serde_json::to_string_pretty(&store.auto_spoof).unwrap_or_else(|_| "{}".into()) + "\n";
        let _ = write_file_atomic(AUTO_SPOOF_JSON, &auto_payload, 0o600);
        auto_imported = true;
    } else if replace_mode && !store.templates.contains_key(&store.auto_spoof.tpl_id) {
        store.auto_spoof.enabled = false;
        store.auto_spoof.tpl_id.clear();
        let auto_payload =
            serde_json::to_string_pretty(&store.auto_spoof).unwrap_or_else(|_| "{}".into()) + "\n";
        let _ = write_file_atomic(AUTO_SPOOF_JSON, &auto_payload, 0o600);
    }

    let saved = store.save_all_and_compile();

    BackupImportReport {
        ok: saved,
        mode: mode_str,
        templates_imported: tpl_cnt,
        routes_imported: route_cnt,
        auto_spoof_imported: auto_imported,
        total_templates: store.templates.len(),
        total_routes: store.routes.len(),
        error: if saved { None } else { Some("save_failed".into()) },
    }
}
