// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

use std::fs::{self, File, OpenOptions};
use std::io::Write;
use std::os::unix::fs::{OpenOptionsExt, PermissionsExt};
use std::path::Path;
use std::process;
use std::sync::atomic::{AtomicU64, Ordering};

static TMP_SEQ: AtomicU64 = AtomicU64::new(0);

pub fn is_safe_token(s: &str) -> bool {
    if s.is_empty() || s.len() > 128 || s.contains("..") {
        return false;
    }
    s.chars()
        .all(|c| c.is_ascii_alphanumeric() || c == '_' || c == '.' || c == '-')
}

pub fn ensure_dir(path: &str, mode: u32) -> bool {
    let p = Path::new(path);
    if !p.exists() && fs::create_dir_all(p).is_err() {
        return false;
    }
    if let Ok(meta) = fs::metadata(p) {
        let mut perms = meta.permissions();
        perms.set_mode(mode);
        let _ = fs::set_permissions(p, perms);
        return true;
    }
    false
}

pub fn ensure_empty_log_file(path: &str, mode: u32) {
    let p = Path::new(path);
    if !p.exists() {
        if let Ok(f) = OpenOptions::new()
            .create(true)
            .write(true)
            .mode(mode)
            .open(p)
        {
            let _ = f.sync_all();
        }
    }
    if let Ok(meta) = fs::metadata(p) {
        let mut perms = meta.permissions();
        perms.set_mode(mode);
        let _ = fs::set_permissions(p, perms);
    }
}

pub fn write_file_atomic(path: &str, content: &str, mode: u32) -> bool {
    let seq = TMP_SEQ.fetch_add(1, Ordering::Relaxed);
    let tmp_path = format!("{}.tmp.{}.{}", path, process::id(), seq);
    let res = (|| -> std::io::Result<()> {
        let mut file = OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(mode)
            .open(&tmp_path)?;
        file.write_all(content.as_bytes())?;
        file.sync_all()?;
        let mut perms = file.metadata()?.permissions();
        perms.set_mode(mode);
        fs::set_permissions(&tmp_path, perms)?;
        drop(file);
        fs::rename(&tmp_path, path)?;
        if let Some(parent) = Path::new(path).parent() {
            let dir_path = if parent.as_os_str().is_empty() {
                Path::new(".")
            } else {
                parent
            };
            if let Ok(dir) = File::open(dir_path) {
                let _ = dir.sync_all();
            }
        }
        Ok(())
    })();

    if res.is_err() {
        let _ = fs::remove_file(&tmp_path);
        return false;
    }
    true
}

pub fn read_file_str(path: &str) -> String {
    fs::read_to_string(path).unwrap_or_default()
}

pub fn truncate_file(path: &str) {
    if let Ok(f) = File::create(path) {
        let _ = f.set_len(0);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::thread;

    #[test]
    fn test_write_file_atomic_concurrent() {
        let dir = std::env::temp_dir().join(format!("mf_fs_atomic_test_{}", process::id()));
        let _ = fs::create_dir_all(&dir);
        let target = dir.join("concurrent.txt");
        let target_str = target.to_string_lossy().to_string();

        let mut handles = Vec::new();
        for i in 0..8 {
            let p = target_str.clone();
            handles.push(thread::spawn(move || {
                for j in 0..20 {
                    assert!(write_file_atomic(&p, &format!("t{}-{}", i, j), 0o600));
                }
            }));
        }
        for h in handles {
            h.join().unwrap();
        }
        assert!(read_file_str(&target_str).starts_with('t'));
        let _ = fs::remove_dir_all(&dir);
    }
}
