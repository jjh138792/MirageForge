# Configuration & CLI Guide (v1.5.0)

**[简体中文](CONFIG.md)** | **[Back to README](en_README.md)**

MirageForge uses **SQLite** (`mirage.db`) as its single source of truth and automatically compiles per-app flat profiles for Zygisk. Changes are **hot-reloaded**—simply restart the target app; no device reboot is required.

## 1. Data Directory & Files

All files are stored under `/data/adb/mirage_forge/` (dir `0700`, files `0600`):

| Path | Description |
| :--- | :--- |
| `mirage.db` | Primary SQLite database (WAL mode) storing templates, app routes, auto-spoof policy, and runtime status |
| `apps/<pkg>.conf` | Auto-compiled per-app flat config (generated artifact; do not edit manually) |
| `daemon_settings.json` | Daemon settings (e.g., `dmesgMirror` toggle) |
| `sessions/<sid>.alert.log` | High-signal warnings, fallbacks, and post-exit autopsy report for a session |
| `sessions/<sid>.trace.log` | Full execution trace and Before→After physical diffs for a session |
| `flight_log.jsonl` | 6-stage launch summary ledger |
| `probe_events.log` | Deduplicated and frequency-folded property probe records |
| `crash_events.log` | Out-of-process crash & abnormal exit attribution records |

> Upgrading from v1.4.0 automatically migrates legacy `templates/*.tpl`, `routes.db`, and `auto_spoof.json` into `mirage.db` and renames old files to `*.v14.bak`.

---

## 2. Editing Configuration

Use the **WebUI** or **`mirageforge_cli`** to edit templates and routes. Both share the same write path, compiling profiles and notifying the daemon automatically.

### 2.1 Create or Update a Template

Pipe template JSON into `mirageforge_cli` (empty or `0` fields stay native):

```bash
su -c 'mirageforge_cli template set-stdin' << 'EOF'
{
  "id": "xiaomi_15_pro",
  "name": "Xiaomi 15 Pro",
  "MODEL": "2410DPN6CC",
  "BRAND": "Xiaomi",
  "MANUFACTURER": "Xiaomi",
  "DEVICE": "haotian",
  "PRODUCT": "haotian",
  "BOARD": "sun",
  "HARDWARE": "qcom",
  "CHARACTERISTICS": "default",
  "SOC_MANUFACTURER": "Qualcomm",
  "SOC_MODEL": "SM8750-AB",
  "BUILD_ID": "AP3A.240905.015.A2",
  "INCREMENTAL": "OS2.0.102.0.VOBCNXM",
  "SECURITY_PATCH": "2025-02-01",
  "FINGERPRINT": "Xiaomi/haotian/haotian:15/AP3A.240905.015.A2/OS2.0.102.0.VOBCNXM:user/release-keys",
  "CUSTOM_PROPS": "ro.product.marketname=Xiaomi 15 Pro\nro.miui.ui.version.name=V816"
}
EOF
```

You can also clone the host device or parse a `build.prop`:

```bash
su -c "mirageforge_cli clone-device --id my_host --save"
su -c "mirageforge_cli parse-prop /sdcard/build.prop --id my_rom --save"
su -c "mirageforge_cli template export-share xiaomi_15_pro"
su -c "mirageforge_cli template import-share 'mf://...' --save"
```

### 2.2 Bind an App Route

```bash
# Example 1: System Props & Build only (default Pure COW; module unloads after init)
su -c "mirageforge_cli route set com.example.app xiaomi_15_pro \
  --build 1 --prop-mode cow --restart"

# Example 2: MountNS for Props + CPU/Memory nodes + Safe GPU
su -c "mirageforge_cli route set flar2.devcheck xiaomi_15_pro \
  --build 1 --prop-mode mount_ns \
  --cpu 1 --cpu-mode minimal --mem 1 --vfs-mode mount_ns \
  --gl 1 --gpu-mode safe --fps 120 --restart"

# Example 3: Per-app local override without duplicating the template
su -c "mirageforge_cli route set com.example.app xiaomi_15_pro \
  --build 1 --mem 1 --vfs-mode mount_ns --ram-override 24 --restart"

# Remove route (restore native 0-touch)
su -c "mirageforge_cli route remove com.example.app --restart"
```

### 2.3 Backup & Bulk Edit (JSON)

```bash
su -c "mirageforge_cli backup export /sdcard/Download/mirage_backup.json"
su -c "mirageforge_cli backup import /sdcard/Download/mirage_backup.json --mode merge"
```

---

## 3. Route Options & Engines

Apps not present in the route table remain untouched and unload the module on launch.

### 3.1 Property Engine (`--prop-mode`)

Controls how Bionic `ro.*` properties are modified (Java `android.os.Build` reflection applies in all modes):

| Mode | Description | Resident |
| :--- | :--- | :--- |
| `cow` (default) | Copy-on-write on process property areas (AArch64 prefers anonymous clone redirect; falls back to in-place COW if needed); no property hooks | No (unloads) |
| `mount_ns` | Read-only bind-mounts patched property area files inside the app's private mount namespace; keeps `r--s` and 0 private dirty pages | No (unloads) |
| `hook` | Intercepts Bionic property APIs via PLT hooks; broad compatibility, requires module residence | Yes |

> **Fail-Closed Policy**: No silent cross-engine fallback. If `mount_ns` fails, it reports an error instead of falling back to `cow`; if `cow` fails, it does not fall back to `hook`.

### 3.2 File Engine (`--vfs-mode`)

Active only when `--cpu 1` or `--mem 1` is enabled (enabling GPU alone does not activate the file engine):

| Mode | Description | Resident |
| :--- | :--- | :--- |
| `mount_ns` (default) | Read-only bind-mounts `/proc` and `/sys` nodes in the app's private mount namespace (prefers `fsopen`/`move_mount` anonymous tmpfs); no file I/O hooks | Unloads if `cpu(minimal)` only |
| `plt` | Redirects file reads via file I/O PLT hooks | Yes |
| `off` | Disables file node spoofing; keeps only property and `Build` changes | No (unloads) |

### 3.3 Hardware Domains & Advanced Flags

| Flag | Values | Description |
| :--- | :--- | :--- |
| `--build` | `0` / `1` | System properties, Java `Build` reflection, and `CUSTOM_PROPS` |
| `--cpu` / `--cpu-mode` | `minimal` / `auto` | `minimal` modifies `/proc/cpuinfo` and SoC props only; `auto` also overlays `/sys/devices/system/cpu` and hooks `sysconf`/`uname` (resident) |
| `--mem` | `0` / `1` | DDR props, `/proc/meminfo`, kernel strings, and `sysinfo`/`uname`/`getMemoryInfo` (resident when file engine is active) |
| `--gl` / `--gpu-mode` | `safe` / `full` | App-boundary GLES / Vulkan / OpenCL hooks (resident). `safe` overrides names/strings only; `full` also overrides PCI IDs and driver versions |
| `--hdr` / `--fps` | `0`/`1` / `90`–`240` | Modifies `DisplayInfo` HDR & refresh rate via Binder hook (resident) |
| `--sdk` | `0` / `1` | Enables `SDK_INT` / `RELEASE` override (off by default; does not auto-fabricate `CODENAME`/`DEVICE_INITIAL_SDK_INT`) |
| `--probe` | `0` / `1` | Enables property probe (Java zero-GOT JNI + app-private `.so` minimal native probing); disable after troubleshooting |
| `--process-scope` | `smart` / `main_only` / `all` / `custom` | Process targeting: `smart` skips `isolatedProcess` and WebView sandboxes; `custom` uses `--process-rules "+:game,-:push"` |

---

## 4. Template Fields

All structured fields are optional; empty or `0` fields are omitted.

### 4.1 Identity & System Properties

| Field | Behavior |
| :--- | :--- |
| `MODEL` / `BRAND` / `MANUFACTURER` / `DEVICE` / `PRODUCT` | Updates `Build.*` and `ro.product.*` (partition variants like `ro.product.vendor.*` are patch-only and skipped if absent on host) |
| `BOARD` / `HARDWARE` / `BOOTLOADER` | Updates `Build.*` and `ro.product.board`, `ro.board.platform`, `ro.hardware`, `ro.bootloader` |
| `CHARACTERISTICS` | Sets `ro.build.characteristics` (e.g., `default`, `tablet`, `tablet,nosdcard`) |
| `BUILD_ID` / `DISPLAY_ID` / `INCREMENTAL` / `SECURITY_PATCH` | Updates `Build.*`, `Build.VERSION.*`, and matching `ro.build.*` properties |
| `BUILD_HOST` / `BUILD_USER` / `BUILD_TIME` | Sets build host, user, and millisecond timestamp (syncs `ro.build.date.utc`) |
| `FINGERPRINT` | Sets fingerprint and derives `TYPE`/`TAGS` (e.g., `user`/`release-keys`) |
| `SUPPORTED_ABIS` | Comma-separated ABI list; derives 64/32-bit ABIs and `ro.product.cpu.abi*` |
| `RELEASE` / `SDK_INT` | Applied only when `--sdk 1` is enabled |

### 4.2 CPU, Memory, Kernel & Graphics

| Category | Fields |
| :--- | :--- |
| CPU | `SOC_MANUFACTURER`, `SOC_MODEL`, `CPU_HARDWARE`, `CPU_CORES`, `CPU_MAX_FREQ`, `CPU_CLUSTERS` (`first-last:minKhz:maxKhz[:part[:impl]]`, `;`-separated), `SOC_ID`, `SOC_MACHINE` |
| Memory & Kernel | `RAM_GB` (`/proc/meminfo` `Buffers`/`Swap` read real host values), `DDR_TYPE`, `DDR_VENDOR`, `KERNEL_RELEASE`, `KERNEL_VERSION` |
| OpenGL ES | `GL_VENDOR`, `GL_RENDERER`, `GL_VERSION` |
| Vulkan | `VK_DEVICE_NAME`, `VK_VENDOR_ID`, `VK_DEVICE_ID`, `VK_API_VERSION`, `VK_DRIVER_VERSION`, `VK_DRIVER_NAME`, `VK_DRIVER_INFO` |
| OpenCL | `OCL_DEVICE_NAME`, `OCL_VENDOR`, `OCL_PLATFORM_NAME`, `OCL_VERSION`, `OCL_DRIVER_VERSION`, `OCL_VENDOR_ID`, `OCL_COMPUTE_UNITS`, `OCL_MAX_CLOCK_MHZ` |

> GLES, Vulkan, and OpenCL are fully decoupled and never borrow values across backends.

### 4.3 Custom Properties (`CUSTOM_PROPS`)

One `key=value` per line (supports `=0`; absent host keys may be tail-inserted). The following keys are automatically blocked:
- Keys containing `:` or control/whitespace characters (blocks internal control prefixes like `META:`, `GLES:`, `VFS:`, `PROP_PATCH:`)
- Keys containing `lcd_density` or ending with `.dpi`
- SDK / Release keys when `--sdk 1` is not enabled

---

## 5. Diagnostics & Common CLI Commands

```bash
# Check overall status and daemon health (includes liblog & dmesgMirror status)
su -c "mirageforge_cli status"
su -c "mirageforge_cli daemon status --json"

# Toggle high-signal dmesg (/dev/kmsg) mirroring (off by default)
su -c "mirageforge_cli daemon dmesg on"
su -c "mirageforge_cli daemon dmesg off"

# Inspect launch sessions and blackbox logs
su -c "mirageforge_cli probe sessions --limit 10"
su -c "mirageforge_cli probe blackbox-list --limit 10"
su -c "mirageforge_cli probe session-log <sid> --kind alert"
su -c "mirageforge_cli probe session-log <sid> --kind trace --tail 400"

# Query daemon direct liblog ring buffer
su -c "mirageforge_cli daemon liblog --limit 100"

# Run live kernel audit on maps / smaps / mountinfo
su -c "mirageforge_cli audit flar2.devcheck"

# Export diagnostic bundle (routes, blackbox logs, autopsy & liblog)
su -c "mirageforge_cli probe bundle /sdcard/Download/mirage_diag.txt"
```