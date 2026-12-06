# MirageForge Configuration & CLI Reference (v1.4.0)

**[简体中文](CONFIG.md)** | **[Back to README](en_README.md)**

This reference documents MirageForge's storage layout, route and compiled config schemas, spoofing backends, process isolation, and `mirageforge_cli` commands.

---

## 1. Storage Layout

All runtime data, daemon IPC socket, and logs reside under `/data/adb/mirage_forge/` (dir mode `0700`, file mode `0600`):

| Path | Description |
| :--- | :--- |
| `templates/<id>.tpl` | Individual hardware template JSON files (zero-default-fake-value; empty/`0` fields stay native) |
| `routes.db` | Primary app routing table (v4 19-column pipe-delimited; triggers daemon hot-reload on update) |
| `apps/<pkg>.conf` | Compiled flat `KEY=VALUE` profile cached by the daemon and dispatched to Zygisk Companion |
| `config.json` | Full aggregated state snapshot (templates, routes, and auto-spoof config) |
| `auto_spoof.json` | Auto-enrollment policy for newly installed user apps |
| `known_pkgs.db` | Baseline user-package snapshot maintained by the embedded watcher |
| `.ipc.sock` | Private Unix Domain Socket for the unified Rust daemon (root-peer verified) |
| `daemon.pid` / `daemon.lock` | Single-instance lock and PID file for the unified daemon |
| `runtime_status.json` | Per-app last live injection status and fallback diagnostics |
| `flight_log.jsonl` | Structured 6-stage flight recorder log (auto-rotating) |
| `probe_events.log` | Probe radar events and native backtraces |
| `crash_events.log` | Async-signal-safe native crash register dumps captured when Probe is enabled |
| `launch_history.log` | App attachment telemetry log |

---

## 2. Spoofing Backends & Isolation

### 2.1 Tri-Engine System Properties (`propMode`)

Java `android.os.Build` / `Build$VERSION` reflection is applied across all modes. Native Bionic properties follow the selected backend with automatic fallback **`mount_ns` → `cow` → `hook`**:

| Mode | Mechanism | Stealth Characteristics |
| :--- | :--- | :--- |
| `hook` | Bionic `__system_property_*` PLT hooks + read-only `[anon:SystemProperties]` arena | Maximum compatibility; leaves PLT/GOT and anonymous VMA traces. |
| `cow` | `MAP_PRIVATE \| MAP_FIXED` copy-on-write on matched prop areas + native `prop_trie` tail insertion, then re-protected to `r--p` | Zero property PLT hooks and no `[anon:SystemProperties]`; exposes `r--p` and small `Private_Dirty` pages in `smaps`. |
| `mount_ns` | Companion clones prop areas to private tmpfs in `preAppSpecialize`, patches/inserts entries, clones original SELinux contexts, read-only bind-mounts inside private mount namespace, and remaps via `PROT_READ \| MAP_SHARED \| MAP_FIXED` | Zero property PLT hooks, clean `r--s` mappings, `Private_Dirty: 0 kB`; resists raw `svc #0` reads and dirty-page audits. |

### 2.2 GPU Dual Modes (`gpuMode`) & Independent OpenCL

All graphics/compute hooks enforce a **Default-Deny pure whitelist** based on kernel `/proc/self/maps` executable ranges and the target package name—never touching system libraries, HWUI, WebView, or vendor GPU drivers.

* **Decoupled Backends**: OpenGL ES, Vulkan, and OpenCL are completely independent and never borrow values across backends. Leaving all 8 `OCL_*` fields empty/`0` skips OpenCL hooking entirely.
* **`safe` (default)**: Overrides GLES strings and explicitly configured Vulkan/OpenCL device/vendor names while preserving host `apiVersion`, `vendorID`, `deviceID`, driver versions, and compute units to prevent cross-vendor crashes.
* **`full`**: Additionally overrides explicitly configured PCI IDs, driver versions, and OpenCL CU/clock fields (Vulkan `apiVersion` is strictly clamped downward).

### 2.3 Per-Process Isolation (`processScope`)

Evaluated upfront inside `companion_handler`. Skipped processes immediately `DLCLOSE` with zero mounts, zero hooks, and no overwrite of main-process status, logged as `PROCESS_SKIPPED`:

| Mode | Behavior |
| :--- | :--- |
| `smart` (default) | Allows main and regular sub-processes; automatically skips `isolatedProcess` (`uid % 100000` in `90000..=99999`) and WebView sandbox processes |
| `main_only` | Active only when process name equals package name; all `:subprocesses` remain untouched |
| `all` | Active across all processes including isolated/sandboxed ones |
| `custom` | Rule-based matching via `processRules` (comma-separated, `+` allow / `-` deny, supports `main` and trailing `*`) |

### 2.4 Two-Stage VFS MountNS & Heterogeneous Topology Decoupling (`mountNs`)

* When `mountNs=1`, Companion hands over an isolated `socketpair` via `SCM_RIGHTS` in `preAppSpecialize` and mounts `/proc/*` and `/sys/*` in `postAppSpecialize` after KernelSU/Zygisk Next unmount passes finish, bypassing all 29 legacy file I/O PLT hooks upon sentinel verification.
* When `CPU_CLUSTERS` is configured, MirageForge dynamically reconstructs `/sys/devices/system/cpu/cpufreq/policy*` in private `tmpfs` (inheriting real host governor/driver names) and decouples mismatched `cpuN` directories with independent `cpufreq` symlinks, preventing cross-cluster frequency leakage on heterogeneous hosts.

### 2.5 Zero-Residence Self-Unload (`zeroResidence`)

When an app only enables `cow` or `mount_ns` properties without graphics, refresh-rate/HDR, Binder router, syscall VFS hooks, or Probe, MirageForge invokes `DLCLOSE_MODULE_LIBRARY` right after `postAppSpecialize`, leaving zero `.so` footprint in `/proc/self/maps`.

---

## 3. Route Table Format (`routes.db`)

v1.4.0 uses a 19-column `|`-delimited schema (legacy 6/13/16-column tables migrate automatically):

```text
pkg|tplId|build|gl|vfs|probe|sdkSpoof|refreshRate|mountNs|cowProp|cpu|mem|vfsNodes|propMode|hdrSpoof|overridesB64|gpuMode|processScope|processRulesB64
```

* `0–1`: `pkg` / `tplId`
* `2–5`: `build` / `gl` / `vfs` (`cpu || mem || vfsNodes`) / `probe` (`0` or `1`)
* `6–7`: `sdkSpoof` (`0`/`1`) / `refreshRate` (`0` = native, valid range `90`–`240`)
* `8–9`: `mountNs` (`0`/`1`) / `cowProp` (derived compatibility flag: `build && propMode == "cow"`)
* `10–12`: `cpu` / `mem` / `vfsNodes` (`0`/`1`)
* `13`: `propMode` (`hook` | `cow` | `mount_ns`)
* `14`: `hdrSpoof` (`0`/`1`, Dolby Vision / HDR10 / HLG / HDR10+)
* `15`: `overridesB64` — URL-Safe Base64 JSON for per-app overrides
* `16`: `gpuMode` (`safe` | `full`)
* `17`: `processScope` (`smart` | `main_only` | `all` | `custom`)
* `18`: `processRulesB64` — URL-Safe Base64 custom process filter rules

---

## 4. Compiled App Profile (`apps/<pkg>.conf`)

Flat `KEY=VALUE` file compiled with strict zero-touch gating (empty/`0` template fields emit nothing; `CUSTOM_PROPS` entries including `=0` are preserved verbatim):

* `META:*`: Module switches (`ENABLE_BUILD`, `PROP_MODE`, `ENABLE_GL`, `GPU_MODE`, `ENABLE_HDR`, `ENABLE_CPU`, `ENABLE_MEM`, `ENABLE_VFS_NODES`, `ENABLE_MOUNT_NS`, `ENABLE_PROBE`, `FORCE_SPOOF_SDK`, `PROCESS_SCOPE`, `PROCESS_RULES`, `REFRESH_RATE`).
* `GLES:*` / `VULKAN:*` / `OPENCL:*`: Independent graphics and OpenCL compute properties.
* `VFS:*`: CPU topology, RAM/DDR specs, SoC IDs, and kernel strings.
* `BUILD:*` / `VERSION:*` and unprefixed system properties (`ro.*`, `sys.*`, `persist.*`); DPI keys are stripped and SDK/Release keys are filtered unless `FORCE_SPOOF_SDK=1`.

---

## 5. `mirageforge_cli` Command Reference

```bash
# Unified daemon, hot-reload & flight recorder
su -c "mirageforge_cli daemon status [--json]"
su -c "mirageforge_cli daemon reload"
su -c "mirageforge_cli daemon logs --pkg flar2.devcheck --limit 100 [--follow]"
su -c "mirageforge_cli probe sessions --pkg flar2.devcheck --limit 5"

# Kernel-level Red Team audit (6 metrics + active process matrix)
su -c "mirageforge_cli audit flar2.devcheck [--json]"

# Full backup & restore (merge / replace)
su -c "mirageforge_cli backup export /sdcard/Download/mirage_backup.json"
su -c "mirageforge_cli backup import /sdcard/Download/mirage_backup.json --mode merge"

# Per-app route configuration
su -c "mirageforge_cli route set flar2.devcheck vivo_x200_pro \
  --build 1 --prop-mode mount_ns --gl 1 --gpu-mode safe --hdr 1 \
  --cpu 1 --mem 1 --vfs-nodes 1 --mount-ns 1 \
  --process-scope smart --fps 120 --restart"
su -c "mirageforge_cli route remove flar2.devcheck --restart"

# Host hardware info, cloning & share codes
su -c "mirageforge_cli device-info --json"
su -c "mirageforge_cli clone-device --id my_host --save"
su -c "mirageforge_cli template export-share vivo_x200_pro"
su -c "mirageforge_cli template import-share 'mf://...' --save"

# Probe radar, crash logs & diagnostic bundle
su -c "mirageforge_cli probe list --pkg flar2.devcheck --unmapped --limit 30"
su -c "mirageforge_cli probe crashes --limit 10"
su -c "mirageforge_cli probe bundle /sdcard/Download/mirage_diag.txt"
```