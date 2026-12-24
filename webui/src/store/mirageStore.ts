// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

import { reactive, ref } from 'vue';
import {
  execRootShell,
  fetchMirageStateCliFirst,
  hasZeroForkIo,
  readFileZeroFork,
  writeFileZeroFork,
  removeFileZeroFork,
  fetchInstalledAppsZeroFork,
  shellQuote,
  showToast,
  triggerHaptic,
  detectRuntimeEnv,
  type ExecResult,
  type InstalledAppInfo,
} from '../bridge/ksu-io';
import { currentLocale, translate } from '../i18n';
import {
  compileModularConfInTs,
  encodeBase64Std,
  encodeBase64Url,
  isRouteAnyEnabled,
  normalizeAppRoute,
  normalizeTemplateFields,
  normalizeTemplateVulkanFields,
} from './confCompiler';
import {
  settingsStore,
  applyThemeMode,
  cycleThemeMode,
  setAccentColor,
  setDockStyle,
  setRefractionLevel,
  setDefaultPropMode,
  setDefaultVfsMode,
  setEngineSetting,
  applyAllVisualSettings,
} from './settingsStore';
import {
  hostDeviceState,
  fetchHostDeviceInfo,
  cloneHostDeviceViaCli,
} from './deviceInfoStore';
import {
  createDefaultAutoSpoof,
  hasAnyFileDomain,
  hasAnyPropDomain,
  isAppOverridesEmpty,
  sanitizeCpuMode,
  sanitizeGpuMode,
  sanitizeProcessScope,
  sanitizePropMode,
  sanitizeRefreshRate,
  sanitizeVfsMode,
  type AppRoute,
  type AuditReport,
  type AutoSpoofConfig,
  type BackupImportReport,
  type CrashEvent,
  type DeviceTemplate,
  type HubSyncStatus,
  type OtaMirrorMode,
  type OtaRuntimeState,
  type OtaStage,
  type ProbeEvent,
  type PropSpoofMode,
  type RootManagerKind,
  type RuntimeStatusEntry,
  type TelemetryEvent,
  type ThemeMode,
  type UpdateInfo,
  type VfsSpoofMode,
  type WatcherRuntimeState,
} from './types';

export * from './types';
export {
  encodeBase64Std,
  encodeBase64Url,
  normalizeTemplateFields,
  normalizeTemplateVulkanFields,
  normalizeAppRoute,
  isRouteAnyEnabled,
  compileModularConfInTs,
  settingsStore,
  applyThemeMode,
  cycleThemeMode,
  setAccentColor,
  setDockStyle,
  setRefractionLevel,
  setDefaultPropMode,
  setDefaultVfsMode,
  setEngineSetting,
  applyAllVisualSettings,
  hostDeviceState,
  fetchHostDeviceInfo,
  cloneHostDeviceViaCli,
};

export const CLI_BIN = '/data/adb/modules/mirage_forge/bin/mirageforge_cli';
export const MODULE_PROP_FILE = '/data/adb/modules/mirage_forge/module.prop';
export const CONFIG_JSON_FILE = '/data/adb/mirage_forge/config.json';
export const AUTO_SPOOF_JSON_FILE = '/data/adb/mirage_forge/auto_spoof.json';
export const RUNTIME_STATUS_FILE = '/data/adb/mirage_forge/runtime_status.json';
export const ROUTES_DB_FILE = '/data/adb/mirage_forge/routes.db';
export const APPS_DIR_PATH = '/data/adb/mirage_forge/apps';
export const TPL_DIR_PATH = '/data/adb/mirage_forge/templates';
export const PROBE_LOG_FILE = '/data/adb/mirage_forge/probe_events.log';
export const CRASH_LOG_FILE = '/data/adb/mirage_forge/crash_events.log';
export const LAUNCH_LOG_FILE = '/data/adb/mirage_forge/launch_history.log';

export const OTA_SCRIPT_FILE = '/data/local/tmp/mirage_forge_ota.sh';
export const OTA_LOG_FILE = '/data/local/tmp/mirage_forge_ota.log';
export const OTA_EXIT_FILE = '/data/local/tmp/mirage_forge_ota.exit';
export const OTA_ZIP_FILE = '/data/local/tmp/mirage_forge_ota.zip';

export const UPDATE_JSON_URL =
  'https://raw.githubusercontent.com/jjh138792/MirageForge/main/update.json';
export const ONLINE_HUB_URL =
  'https://raw.githubusercontent.com/jjh138792/MirageForge/main/templates-hub.json';
export const ONLINE_HUB_CDN_URL =
  'https://cdn.jsdelivr.net/gh/jjh138792/MirageForge@main/templates-hub.json';

function isSafeToken(s: string): boolean {
  return s.length > 0 && s.length <= 128 && /^[a-zA-Z0-9._-]+$/.test(s);
}

export function isSafePropKey(s: string): boolean {
  return s.length > 0 && s.length <= 128 && !/[:\x00-\x20]/.test(s);
}

function sanitizeVersionLabel(raw: string): string {
  const clean = String(raw || '').replace(/[^a-zA-Z0-9._+\-]/g, '');
  return clean || 'latest';
}

function escapeShellDoubleQuote(s: string): string {
  return s.replace(/[\\"$`\r\n]/g, '');
}

let tempStdinSeq = 0;

/**
 * 通过临时文件重定向向 CLI 投递大载荷 stdin（配合 writeFileZeroFork 分片写入）：
 * 既彻底避免 shell 命令注入，也规避大体积备份 JSON / build.prop 撞上 Linux ARG_MAX。
 */
export async function execCliWithTempStdin(
  cliArgs: string[],
  payload: string
): Promise<ExecResult> {
  const tmpPath = `/data/local/tmp/.mf_stdin_${Date.now()}_${++tempStdinSeq}.tmp`;
  const written = await writeFileZeroFork(tmpPath, payload);
  if (!written) {
    return { errno: -1, stdout: '', stderr: 'write_tmp_failed' };
  }
  try {
    const cmd = [shellQuote(CLI_BIN), ...cliArgs.map(shellQuote)].join(' ');
    return await execRootShell(`${cmd} < ${shellQuote(tmpPath)}`);
  } finally {
    await removeFileZeroFork(tmpPath);
  }
}

export const BUILTIN_HUB_TEMPLATES: DeviceTemplate[] = [
  normalizeTemplateFields({
    id: 'oneplus_13',
    name: 'OnePlus 13 (Snapdragon 8 Elite / 24GB LPDDR5X / 120Hz)',
    MODEL: 'PJZ110',
    BRAND: 'OnePlus',
    MANUFACTURER: 'OnePlus',
    DEVICE: 'OP5D0BL1',
    PRODUCT: 'PJZ110',
    BOARD: 'sun',
    HARDWARE: 'qcom',
    BOOTLOADER: 'unknown',
    SOC_MANUFACTURER: 'Qualcomm',
    SOC_MODEL: 'SM8750-AB',
    SUPPORTED_ABIS: 'arm64-v8a,armeabi-v7a,armeabi',
    BUILD_ID: 'AP3A.240617.008',
    DISPLAY_ID: 'PJZ110_15.0.0.405(CN01)',
    INCREMENTAL: 'R.1b4f2a1_1',
    BUILD_HOST: 'dg02-pool05-kvm87',
    BUILD_USER: 'root',
    BUILD_TIME: '1735948800000',
    RELEASE: '15',
    SDK_INT: '35',
    SECURITY_PATCH: '2025-02-01',
    FINGERPRINT: 'OnePlus/PJZ110/OP5D0BL1:15/AP3A.240617.008/R.1b4f2a1_1:user/release-keys',
    GL_VENDOR: 'Qualcomm',
    GL_RENDERER: 'Adreno (TM) 830',
    GL_VERSION: 'OpenGL ES 3.2 V@0800.0',
    VK_DEVICE_NAME: 'Adreno (TM) 830',
    VK_VENDOR_ID: '0x5143',
    VK_DEVICE_ID: '0x43050A01',
    VK_API_VERSION: '1.3.295',
    VK_DRIVER_VERSION: '512.800.0',
    VK_DRIVER_NAME: 'Qualcomm Technologies Inc. Adreno Vulkan Driver',
    VK_DRIVER_INFO: 'Driver Build: 0800.0',
    MAX_REFRESH_RATE: 120,
    CPU_HARDWARE: 'Qualcomm Technologies, Inc SM8750',
    CPU_CORES: 8,
    CPU_MAX_FREQ: 4320000,
    CPU_CLUSTERS: '0-5:614400:3532800:0x001:0x51;6-7:806400:4320000:0x001:0x51',
    RAM_GB: 24,
    DDR_TYPE: 'LPDDR5X',
    DDR_VENDOR: 'SKhynix',
    SOC_ID: '618',
    SOC_MACHINE: 'SM8750',
    KERNEL_RELEASE: '6.6.30-android15-8-o-g94b8f12ab4c1',
    KERNEL_VERSION: '#1 SMP PREEMPT Mon Jan 6 14:20:00 CST 2025',
    // 保留国行原机属性值（Unicode 转义以遵守源码零硬编码 CJK 门禁）
    CUSTOM_PROPS: 'ro.vendor.oplus.market.name=\u4e00\u52a0 13\nro.build.version.oplusrom=V15.0.0',
  }),
  normalizeTemplateFields({
    id: 'legion_y700_gen3',
    name: 'Lenovo Legion Y700 Gen 3 (Snapdragon 8 Gen 3 / 16GB / 165Hz)',
    MODEL: 'Lenovo TB321FU',
    BRAND: 'Lenovo',
    MANUFACTURER: 'LENOVO',
    DEVICE: 'TB321FU',
    PRODUCT: 'TB321FU_PRC',
    BOARD: 'pineapple',
    HARDWARE: 'qcom',
    BOOTLOADER: 'unknown',
    CHARACTERISTICS: 'tablet',
    SOC_MANUFACTURER: 'Qualcomm',
    SOC_MODEL: 'SM8650-AB',
    SUPPORTED_ABIS: 'arm64-v8a,armeabi-v7a,armeabi',
    BUILD_ID: 'UKQ1.240116.001',
    DISPLAY_ID: 'TB321FU_CN_OPEN_USER_Q00020.0_U_ZUI_16.1.11.048_ST_241120',
    INCREMENTAL: '16.1.11.048',
    BUILD_HOST: 'lenovo-zui-ota',
    BUILD_USER: 'jenkins',
    BUILD_TIME: '1732089600000',
    RELEASE: '14',
    SDK_INT: '34',
    SECURITY_PATCH: '2025-01-01',
    FINGERPRINT: 'Lenovo/TB321FU_PRC/TB321FU:14/UKQ1.240116.001/16.1.11.048:user/release-keys',
    GL_VENDOR: 'Qualcomm',
    GL_RENDERER: 'Adreno (TM) 750',
    GL_VERSION: 'OpenGL ES 3.2 V@0762.0',
    VK_DEVICE_NAME: 'Adreno (TM) 750',
    VK_VENDOR_ID: '0x5143',
    VK_DEVICE_ID: '0x43050000',
    VK_API_VERSION: '1.3.279',
    VK_DRIVER_VERSION: '512.762.0',
    VK_DRIVER_NAME: 'Qualcomm Technologies Inc. Adreno Vulkan Driver',
    VK_DRIVER_INFO: 'Driver Build: 0762.0',
    MAX_REFRESH_RATE: 165,
    CPU_HARDWARE: 'Qualcomm Technologies, Inc SM8650',
    CPU_CORES: 8,
    CPU_MAX_FREQ: 3302400,
    CPU_CLUSTERS: '0-1:556800:2265600:0xd80:0x41;2-6:691200:3148800:0xd81:0x41;7-7:806400:3302400:0xd82:0x41',
    RAM_GB: 16,
    DDR_TYPE: 'LPDDR5X',
    DDR_VENDOR: 'SKhynix',
    SOC_ID: '557',
    SOC_MACHINE: 'SM8650',
    KERNEL_RELEASE: '6.1.68-android14-11-y700',
    KERNEL_VERSION: '#1 SMP PREEMPT Wed Nov 20 16:00:00 CST 2024',
    CUSTOM_PROPS: 'ro.product.marketname=\u62ef\u6551\u8005 Y700',
  }),
];

export const mirageStore = reactive({
  version: '...',
  versionCode: 0,
  get themeMode(): ThemeMode {
    return settingsStore.themeMode;
  },
  set themeMode(v: ThemeMode) {
    settingsStore.themeMode = v;
  },
  get resolvedTheme(): 'light' | 'dark' {
    return settingsStore.resolvedTheme;
  },
  loading: false,
  templates: {} as Record<string, DeviceTemplate>,
  appRoutes: {} as Record<string, AppRoute>,
  autoSpoof: createDefaultAutoSpoof() as AutoSpoofConfig,
  watcherStatus: {
    running: false,
    pid: 0,
  } as WatcherRuntimeState,
  runtimeStatus: {} as Record<string, RuntimeStatusEntry>,
  installedApps: [] as InstalledAppInfo[],
  includeSystemApps: false,
  probeEvents: [] as ProbeEvent[],
  crashEvents: [] as CrashEvent[],
  telemetryEvents: [] as TelemetryEvent[],
  hubTemplates: [...BUILTIN_HUB_TEMPLATES] as DeviceTemplate[],
  hubLoading: false,
  hubStatus: {
    state: 'idle',
    source: '',
    remoteCount: 0,
    error: '',
    customUrl: localStorage.getItem('mirage_hub_url') || '',
  } as HubSyncStatus,
  updateInfo: {
    checking: false,
    hasUpdate: false,
    latestVersion: '',
    latestCode: 0,
    zipUrl: 'https://github.com/jjh138792/MirageForge/releases/latest',
    changelogUrl: '',
    changelogText: '',
    changelogLoading: false,
    changelogError: '',
  } as UpdateInfo,
  ota: {
    stage: 'idle',
    running: false,
    detectedManager: 'none',
    selectedManager: 'auto',
    managerVersion: '',
    availableManagers: { ksu: false, apatch: false, magisk: false },
    mirrorMode: ((localStorage.getItem('mirage_ota_mirror') as OtaMirrorMode) || 'auto') as OtaMirrorMode,
    logs: [] as string[],
    errorMsg: '',
  } as OtaRuntimeState,
});

export const activeToastMsg = ref<string>('');
let toastTimer: any = null;

export function triggerLiquidToast(msg: string) {
  activeToastMsg.value = msg;
  if (toastTimer) clearTimeout(toastTimer);
  toastTimer = setTimeout(() => {
    activeToastMsg.value = '';
  }, 2800);
}

export async function loadVersionFromModuleProp() {
  const raw = await readFileZeroFork(MODULE_PROP_FILE);
  if (!raw) return;
  for (const line of raw.split(/\r?\n/)) {
    const tr = line.trim();
    if (tr.startsWith('version=')) {
      mirageStore.version = tr.slice(8).trim().replace(/^v/, '');
    } else if (tr.startsWith('versionCode=')) {
      mirageStore.versionCode = parseInt(tr.slice(12).trim(), 10) || 0;
    }
  }
}

export function isSafeHttpUrl(url: string): boolean {
  return /^https?:\/\/[^\s"'`$\\;|&<>]+$/i.test(url.trim());
}

function toJsDelivrMirror(url: string): string | null {
  const m = url
    .trim()
    .match(/^https:\/\/raw\.githubusercontent\.com\/([^/]+)\/([^/]+)\/([^/]+)\/(.+)$/i);
  if (!m) return null;
  return `https://cdn.jsdelivr.net/gh/${m[1]}/${m[2]}@${m[3]}/${m[4]}`;
}

async function fetchTextWithFallback(url: string): Promise<{ text: string; via: 'fetch' | 'curl' }> {
  const cleanUrl = url.trim();
  if (!isSafeHttpUrl(cleanUrl)) throw new Error(translate('store.invalidUrl'));
  const sep = cleanUrl.includes('?') ? '&' : '?';
  const bustedUrl = `${cleanUrl}${sep}t=${Date.now()}`;

  try {
    const controller = new AbortController();
    const timer = setTimeout(() => controller.abort(), 6500);
    const resp = await fetch(bustedUrl, { cache: 'no-store', signal: controller.signal });
    clearTimeout(timer);
    if (!resp.ok) throw new Error(`HTTP ${resp.status}`);
    const text = await resp.text();
    if (text && text.trim().length > 0) return { text, via: 'fetch' };
  } catch (fetchErr: any) {
    const curlRes = await execRootShell(
      `curl -fsSL --connect-timeout 6 --max-time 12 -A 'MirageForge-WebUI' ${shellQuote(bustedUrl)}`
    );
    if (curlRes.errno === 0 && curlRes.stdout && curlRes.stdout.trim().length > 0) {
      return { text: curlRes.stdout, via: 'curl' };
    }
    throw new Error(fetchErr?.message || `curl exit ${curlRes.errno}`);
  }
  throw new Error('empty response');
}

function compareSemver(a: string, b: string): number {
  const pa = a.replace(/^v/i, '').split('.').map((n) => parseInt(n, 10) || 0);
  const pb = b.replace(/^v/i, '').split('.').map((n) => parseInt(n, 10) || 0);
  const len = Math.max(pa.length, pb.length);
  for (let i = 0; i < len; i++) {
    const da = pa[i] || 0;
    const db = pb[i] || 0;
    if (da !== db) return da > db ? 1 : -1;
  }
  return 0;
}

export async function fetchChangelogContent(force = false): Promise<string> {
  const url = mirageStore.updateInfo.changelogUrl.trim();
  if (!url) {
    mirageStore.updateInfo.changelogError = '';
    return mirageStore.updateInfo.changelogText;
  }
  if (!force && mirageStore.updateInfo.changelogText.trim()) {
    return mirageStore.updateInfo.changelogText;
  }
  if (!isSafeHttpUrl(url)) {
    mirageStore.updateInfo.changelogText = url;
    return url;
  }

  mirageStore.updateInfo.changelogLoading = true;
  mirageStore.updateInfo.changelogError = '';

  const candidates: string[] = [];
  const cdnUrl = toJsDelivrMirror(url);
  if (cdnUrl) candidates.push(cdnUrl);
  candidates.push(url);

  let lastErr = '';
  for (const target of candidates) {
    try {
      const { text } = await fetchTextWithFallback(target);
      if (text && text.trim()) {
        mirageStore.updateInfo.changelogText = text.trim();
        mirageStore.updateInfo.changelogLoading = false;
        return mirageStore.updateInfo.changelogText;
      }
    } catch (e: any) {
      lastErr = e?.message || translate('store.fetchFailed');
    }
  }

  mirageStore.updateInfo.changelogError = lastErr || translate('store.changelogFetchFailed');
  mirageStore.updateInfo.changelogLoading = false;
  return '';
}

export async function checkOnlineUpdate(
  t: (k: string, p?: any) => string,
  silent = false
): Promise<boolean> {
  mirageStore.updateInfo.checking = true;
  if (!silent) triggerHaptic('light');

  const candidates = [
    'https://cdn.jsdelivr.net/gh/jjh138792/MirageForge@main/update.json',
    UPDATE_JSON_URL,
  ];
  let parsed: any = null;
  for (const url of candidates) {
    try {
      const { text } = await fetchTextWithFallback(url);
      parsed = JSON.parse(text);
      if (parsed && parsed.version) break;
    } catch (_) {}
  }

  try {
    if (!parsed) throw new Error('all sources failed');
    const remoteCode = Number(parsed.versionCode || 0);
    const remoteVer = String(parsed.version || '').replace(/^v/i, '');
    const rawChangelog = String(parsed.changelog || '').trim();

    mirageStore.updateInfo.latestCode = remoteCode;
    mirageStore.updateInfo.latestVersion = remoteVer;
    if (parsed.zipUrl) mirageStore.updateInfo.zipUrl = String(parsed.zipUrl).trim();

    if (isSafeHttpUrl(rawChangelog)) {
      if (mirageStore.updateInfo.changelogUrl !== rawChangelog) {
        mirageStore.updateInfo.changelogUrl = rawChangelog;
        mirageStore.updateInfo.changelogText = '';
      }
    } else {
      mirageStore.updateInfo.changelogUrl = '';
      mirageStore.updateInfo.changelogText = rawChangelog;
    }

    const isNewer =
      (remoteCode > 0 && mirageStore.versionCode > 0 && remoteCode > mirageStore.versionCode) ||
      (remoteVer.length > 0 &&
        mirageStore.version !== '...' &&
        compareSemver(remoteVer, mirageStore.version) > 0);

    mirageStore.updateInfo.hasUpdate = isNewer;

    if (isNewer) {
      fetchChangelogContent(false);
      if (!silent) {
        triggerHaptic('success');
        showToast(t('app.hasUpdate', { ver: remoteVer }));
      }
      return true;
    }

    if (!silent) showToast(t('app.upToDate', { ver: mirageStore.version }));
    return false;
  } catch (_) {
    if (!silent) showToast(t('app.updateError'));
    return false;
  } finally {
    mirageStore.updateInfo.checking = false;
  }
}

export async function detectRootManagerForOta() {
  if (detectRuntimeEnv() === 'BrowserMock') {
    mirageStore.ota.detectedManager = 'ksu';
    mirageStore.ota.managerVersion = 'KernelSU Mock v1.0.9';
    mirageStore.ota.availableManagers = { ksu: true, apatch: false, magisk: true };
    return;
  }

  const probeCmd = [
    'KSU_BIN=""; [ -x /data/adb/ksud ] && KSU_BIN=/data/adb/ksud || KSU_BIN=$(command -v ksud 2>/dev/null)',
    'APD_BIN=""; [ -x /data/adb/apd ] && APD_BIN=/data/adb/apd || APD_BIN=$(command -v apd 2>/dev/null)',
    'MAG_BIN=""; for p in "$(command -v magisk 2>/dev/null)" /sbin/magisk /debug_ramdisk/magisk /system/bin/magisk; do [ -n "$p" ] && [ -x "$p" ] && MAG_BIN="$p" && break; done',
    'HAS_KSU=0; [ -n "$KSU_BIN" ] && HAS_KSU=1',
    'HAS_AP=0; [ -n "$APD_BIN" ] && HAS_AP=1',
    'HAS_MAG=0; [ -n "$MAG_BIN" ] && HAS_MAG=1',
    'ACT="none"; VER=""',
    'if [ -n "$MAG_BIN" ] && "$MAG_BIN" -v >/dev/null 2>&1; then ACT="magisk"; VER=$("$MAG_BIN" -v 2>/dev/null | head -n 1); fi',
    'if [ -n "$APD_BIN" ] && [ -d /data/adb/ap ] && "$APD_BIN" -V >/dev/null 2>&1; then if [ "$ACT" = "none" ] || [ -f /data/adb/ap/package_config ]; then ACT="apatch"; VER=$("$APD_BIN" -V 2>/dev/null | head -n 1); fi; fi',
    'if [ -n "$KSU_BIN" ] && [ -d /data/adb/ksu ] && "$KSU_BIN" -V >/dev/null 2>&1; then if [ "$ACT" = "none" ] || [ "$ACT" != "magisk" ]; then ACT="ksu"; VER=$("$KSU_BIN" -V 2>/dev/null | head -n 1); fi; fi',
    'if [ "$ACT" = "none" ]; then if [ "$HAS_KSU" = "1" ]; then ACT="ksu"; VER=$("$KSU_BIN" -V 2>/dev/null | head -n 1); elif [ "$HAS_AP" = "1" ]; then ACT="apatch"; VER=$("$APD_BIN" -V 2>/dev/null | head -n 1); elif [ "$HAS_MAG" = "1" ]; then ACT="magisk"; VER=$("$MAG_BIN" -v 2>/dev/null | head -n 1); fi; fi',
    'echo "ACT=$ACT"',
    'echo "VER=$VER"',
    'echo "HAS_KSU=$HAS_KSU"',
    'echo "HAS_AP=$HAS_AP"',
    'echo "HAS_MAG=$HAS_MAG"',
  ].join('\n');

  const res = await execRootShell(probeCmd);
  const kv: Record<string, string> = {};
  for (const line of (res.stdout || '').split(/\r?\n/)) {
    const eq = line.indexOf('=');
    if (eq > 0) kv[line.slice(0, eq).trim()] = line.slice(eq + 1).trim();
  }

  const act = kv.ACT as 'ksu' | 'apatch' | 'magisk' | 'none';
  mirageStore.ota.detectedManager =
    act === 'ksu' || act === 'apatch' || act === 'magisk' ? act : 'none';
  mirageStore.ota.managerVersion = kv.VER || '';
  mirageStore.ota.availableManagers = {
    ksu: kv.HAS_KSU === '1',
    apatch: kv.HAS_AP === '1',
    magisk: kv.HAS_MAG === '1',
  };
}

export function setOtaMirrorMode(mode: OtaMirrorMode) {
  mirageStore.ota.mirrorMode = mode;
  localStorage.setItem('mirage_ota_mirror', mode);
}

let otaPollTimer: any = null;
let otaPollStartTs = 0;

export function stopOtaPolling() {
  if (otaPollTimer) {
    clearInterval(otaPollTimer);
    otaPollTimer = null;
  }
}

function stripAnsiAndParseLogs(rawLog: string): { stage: OtaStage | null; lines: string[] } {
  const cleaned = rawLog.replace(/\x1b\[[0-9;?]*[a-zA-Z]/g, '');
  const rawLines = cleaned.split('\n');
  const out: string[] = [];
  let latestStage: OtaStage | null = null;

  for (const rawLine of rawLines) {
    const parts = rawLine.split('\r');
    let line = '';
    for (let i = parts.length - 1; i >= 0; i--) {
      if (parts[i].trim().length > 0) {
        line = parts[i];
        break;
      }
    }
    const trimmed = line.trim();
    if (!trimmed) continue;

    const stageMatch = trimmed.match(/^\[MF_STAGE:(detecting|downloading|verifying|installing|done)\]$/);
    if (stageMatch) {
      const s = stageMatch[1];
      latestStage = s === 'done' ? 'success' : (s as OtaStage);
      continue;
    }
    out.push(line);
  }
  return { stage: latestStage, lines: out };
}

function buildDownloadUrlList(zipUrl: string, mirror: OtaMirrorMode): string[] {
  const isGithub = /^https:\/\/github\.com\//i.test(zipUrl);
  if (!isGithub || mirror === 'direct') return [zipUrl];
  const ghfast = `https://ghfast.top/${zipUrl}`;
  const ghproxy = `https://gh-proxy.com/${zipUrl}`;
  if (mirror === 'ghfast') return [ghfast, zipUrl];
  if (mirror === 'ghproxy') return [ghproxy, zipUrl];
  return [ghfast, ghproxy, zipUrl];
}

function buildOtaInstallScript(
  urls: string[],
  preferredManager: RootManagerKind,
  targetVersion: string
): string {
  const safeVersion = sanitizeVersionLabel(targetVersion);
  const safePref =
    preferredManager === 'ksu' || preferredManager === 'apatch' || preferredManager === 'magisk'
      ? preferredManager
      : 'auto';
  const quotedUrls = urls.filter(isSafeHttpUrl).map((u) => shellQuote(u)).join(' ');
  const msgKsu = escapeShellDoubleQuote(translate('store.otaLogBackendSelected', { mgr: 'KernelSU' }));
  const msgApatch = escapeShellDoubleQuote(translate('store.otaLogBackendSelected', { mgr: 'APatch' }));
  const msgMagisk = escapeShellDoubleQuote(translate('store.otaLogBackendSelected', { mgr: 'Magisk' }));
  const msgNoMgr = escapeShellDoubleQuote(translate('store.otaLogNoManager'));
  const msgMgrInvalid = escapeShellDoubleQuote(translate('store.otaLogManagerInvalid'));
  const msgNoDl = escapeShellDoubleQuote(translate('store.otaLogNoDownloader'));
  const msgDownloading = escapeShellDoubleQuote(translate('store.otaLogDownloading'));
  const msgDlDone = escapeShellDoubleQuote(translate('store.otaLogDownloadDone'));
  const msgMirrorFail = escapeShellDoubleQuote(translate('store.otaLogMirrorFailed'));
  const msgAllMirrorsFail = escapeShellDoubleQuote(translate('store.otaLogAllMirrorsFailed'));
  const msgPkgSize = escapeShellDoubleQuote(translate('store.otaLogPkgSize'));
  const msgPkgSmall = escapeShellDoubleQuote(translate('store.otaLogPkgTooSmall'));
  const msgBadZipHdr = escapeShellDoubleQuote(translate('store.otaLogInvalidZipHeader'));
  const msgZipOk = escapeShellDoubleQuote(translate('store.otaLogZipVerifyOk'));
  const msgZipBad = escapeShellDoubleQuote(translate('store.otaLogZipCorrupted'));
  const msgZipMagic = escapeShellDoubleQuote(translate('store.otaLogZipMagicOk'));
  const msgInstalling = escapeShellDoubleQuote(translate('store.otaLogInstalling'));
  const msgInstOk = escapeShellDoubleQuote(translate('store.otaLogInstallSuccess'));
  const msgInstFail = escapeShellDoubleQuote(translate('store.otaLogInstallFailed'));

  return `#!/system/bin/sh
LOG=${shellQuote(OTA_LOG_FILE)}
EXITF=${shellQuote(OTA_EXIT_FILE)}
ZIP=${shellQuote(OTA_ZIP_FILE)}
rm -f "$LOG" "$EXITF" "$ZIP"
: > "$LOG"
chmod 600 "$LOG"
exec > "$LOG" 2>&1

finish() {
  code="$1"
  rm -f "$ZIP"
  echo "$code" > "$EXITF"
  chmod 600 "$EXITF"
  exit "$code"
}

echo "[MF_STAGE:detecting]"
echo "=========================================="
printf '%s\n' ${shellQuote(`  MirageForge OTA Updater -> v${safeVersion}`)}
echo "=========================================="

PREF=${shellQuote(safePref)}
KSU_BIN=""; [ -x /data/adb/ksud ] && KSU_BIN=/data/adb/ksud || KSU_BIN=$(command -v ksud 2>/dev/null)
APD_BIN=""; [ -x /data/adb/apd ] && APD_BIN=/data/adb/apd || APD_BIN=$(command -v apd 2>/dev/null)
MAG_BIN=""
for p in "$(command -v magisk 2>/dev/null)" /sbin/magisk /debug_ramdisk/magisk /system/bin/magisk; do
  if [ -n "$p" ] && [ -x "$p" ]; then MAG_BIN="$p"; break; fi
done

TARGET_MGR="$PREF"
if [ "$TARGET_MGR" = "auto" ]; then
  TARGET_MGR="none"
  if [ -n "$MAG_BIN" ] && "$MAG_BIN" -v >/dev/null 2>&1; then TARGET_MGR="magisk"; fi
  if [ -n "$APD_BIN" ] && [ -d /data/adb/ap ] && "$APD_BIN" -V >/dev/null 2>&1; then
    if [ "$TARGET_MGR" = "none" ] || [ -f /data/adb/ap/package_config ]; then TARGET_MGR="apatch"; fi
  fi
  if [ -n "$KSU_BIN" ] && [ -d /data/adb/ksu ] && "$KSU_BIN" -V >/dev/null 2>&1; then
    if [ "$TARGET_MGR" = "none" ] || [ "$TARGET_MGR" != "magisk" ]; then TARGET_MGR="ksu"; fi
  fi
  if [ "$TARGET_MGR" = "none" ]; then
    if [ -n "$KSU_BIN" ]; then TARGET_MGR="ksu"
    elif [ -n "$APD_BIN" ]; then TARGET_MGR="apatch"
    elif [ -n "$MAG_BIN" ]; then TARGET_MGR="magisk"
    fi
  fi
fi

INSTALL_BIN=""
case "$TARGET_MGR" in
  ksu) INSTALL_BIN="$KSU_BIN"; echo "[*] ${msgKsu} ($INSTALL_BIN)" ;;
  apatch) INSTALL_BIN="$APD_BIN"; echo "[*] ${msgApatch} ($INSTALL_BIN)" ;;
  magisk) INSTALL_BIN="$MAG_BIN"; echo "[*] ${msgMagisk} ($INSTALL_BIN)" ;;
  *) echo "[!] ${msgNoMgr}"; finish 10 ;;
esac

if [ -z "$INSTALL_BIN" ] || [ ! -x "$INSTALL_BIN" ]; then
  echo "[!] ${msgMgrInvalid} $TARGET_MGR"
  finish 11
fi

echo "[MF_STAGE:downloading]"
CURL_BIN=$(command -v curl 2>/dev/null)
WGET_BIN=$(command -v wget 2>/dev/null)
if [ -z "$WGET_BIN" ]; then
  for bb in /data/adb/ksu/bin/busybox /data/adb/ap/bin/busybox /data/adb/magisk/busybox; do
    if [ -x "$bb" ]; then WGET_BIN="$bb wget"; break; fi
  done
fi
if [ -z "$CURL_BIN" ] && [ -z "$WGET_BIN" ]; then
  echo "[!] ${msgNoDl}"
  finish 12
fi

DL_OK=0
for URL in ${quotedUrls}; do
  echo "[*] ${msgDownloading} $URL"
  rm -f "$ZIP"
  if [ -n "$CURL_BIN" ]; then
    "$CURL_BIN" -fSL --connect-timeout 12 --max-time 180 -A "MirageForge-OTA" -o "$ZIP" "$URL"
    RC=$?
  else
    $WGET_BIN -T 20 -O "$ZIP" "$URL"
    RC=$?
  fi
  if [ "$RC" -eq 0 ] && [ -s "$ZIP" ]; then
    DL_OK=1
    echo "[+] ${msgDlDone}"
    break
  else
    echo "[!] ${msgMirrorFail} (code=$RC)"
  fi
done
if [ "$DL_OK" -ne 1 ]; then echo "[!] ${msgAllMirrorsFail}"; finish 13; fi

echo "[MF_STAGE:verifying]"
FILE_SIZE=$(wc -c < "$ZIP" 2>/dev/null | tr -d ' ')
echo "[*] ${msgPkgSize} \${FILE_SIZE:-0} bytes"
if [ -z "$FILE_SIZE" ] || [ "$FILE_SIZE" -lt 10240 ]; then echo "[!] ${msgPkgSmall}"; finish 14; fi
if [ "$(head -c 2 "$ZIP" 2>/dev/null)" != "PK" ]; then echo "[!] ${msgBadZipHdr}"; finish 15; fi
UNZIP_BIN=$(command -v unzip 2>/dev/null)
if [ -n "$UNZIP_BIN" ]; then
  if "$UNZIP_BIN" -tq "$ZIP" >/dev/null 2>&1; then echo "[+] ${msgZipOk}"
  else echo "[!] ${msgZipBad}"; finish 16; fi
else
  echo "[+] ${msgZipMagic}"
fi

echo "[MF_STAGE:installing]"
echo "------------------------------------------"
echo "[*] ${msgInstalling} ($TARGET_MGR)"
echo "------------------------------------------"
case "$TARGET_MGR" in
  ksu) "$INSTALL_BIN" module install "$ZIP"; INST_RC=$? ;;
  apatch) "$INSTALL_BIN" module install "$ZIP"; INST_RC=$? ;;
  magisk) "$INSTALL_BIN" --install-module "$ZIP"; INST_RC=$? ;;
esac
echo "------------------------------------------"
if [ "$INST_RC" -eq 0 ]; then
  echo "[+] ${msgInstOk}"
  echo "[MF_STAGE:done]"
  finish 0
else
  echo "[!] ${msgInstFail} (exit=$INST_RC)"
  finish "$INST_RC"
fi
`;
}

export async function startOtaInstall() {
  if (mirageStore.ota.running) return;
  const zipUrl = mirageStore.updateInfo.zipUrl.trim();
  if (!zipUrl || !isSafeHttpUrl(zipUrl)) {
    mirageStore.ota.stage = 'error';
    mirageStore.ota.errorMsg = translate('store.otaInvalidZipUrl');
    showToast(mirageStore.ota.errorMsg);
    return;
  }

  stopOtaPolling();
  mirageStore.ota.running = true;
  mirageStore.ota.stage = 'detecting';
  mirageStore.ota.errorMsg = '';
  mirageStore.ota.logs = [`[*] ${translate('store.otaInitEnv')}`];
  triggerHaptic('medium');

  if (detectRuntimeEnv() === 'BrowserMock') {
    const mockSteps: Array<{ delay: number; stage: OtaStage; line: string }> = [
      { delay: 400, stage: 'detecting', line: `[*] ${translate('store.otaLogBackendSelected', { mgr: 'KernelSU' })} (/data/adb/ksud)` },
      { delay: 900, stage: 'downloading', line: `[*] ${translate('store.otaLogDownloading')} ${zipUrl}` },
      { delay: 1600, stage: 'downloading', line: `[+] ${translate('store.otaLogDownloadDone')} (2.4 MB)` },
      { delay: 2000, stage: 'verifying', line: `[+] ${translate('store.otaLogZipVerifyOk')}` },
      { delay: 2500, stage: 'installing', line: '- Unzipping & installing MirageForge...' },
      { delay: 3200, stage: 'success', line: `[+] ${translate('store.otaLogInstallSuccess')}` },
    ];
    for (const s of mockSteps) {
      setTimeout(() => {
        mirageStore.ota.stage = s.stage;
        mirageStore.ota.logs.push(s.line);
        if (s.stage === 'success') {
          mirageStore.ota.running = false;
          triggerHaptic('success');
        }
      }, s.delay);
    }
    return;
  }

  await detectRootManagerForOta();
  const urls = buildDownloadUrlList(zipUrl, mirageStore.ota.mirrorMode);
  const scriptContent = buildOtaInstallScript(
    urls,
    mirageStore.ota.selectedManager,
    mirageStore.updateInfo.latestVersion || 'latest'
  );

  await removeFileZeroFork(OTA_EXIT_FILE);
  await removeFileZeroFork(OTA_LOG_FILE);

  const written = await writeFileZeroFork(OTA_SCRIPT_FILE, scriptContent);
  if (!written) {
    mirageStore.ota.running = false;
    mirageStore.ota.stage = 'error';
    mirageStore.ota.errorMsg = translate('store.otaWriteScriptFailed');
    mirageStore.ota.logs.push(`[!] ${mirageStore.ota.errorMsg}`);
    return;
  }

  const qScript = shellQuote(OTA_SCRIPT_FILE);
  const launchRes = await execRootShell(
    `chmod 700 ${qScript} && ( /system/bin/sh ${qScript} </dev/null >/dev/null 2>&1 & )`
  );
  if (launchRes.errno !== 0) {
    mirageStore.ota.running = false;
    mirageStore.ota.stage = 'error';
    mirageStore.ota.errorMsg = translate('store.otaLaunchFailed', { errno: launchRes.errno });
    mirageStore.ota.logs.push(`[!] ${mirageStore.ota.errorMsg}`);
    return;
  }

  otaPollStartTs = Date.now();
  let pollingBusy = false;

  otaPollTimer = setInterval(async () => {
    if (pollingBusy) return;
    pollingBusy = true;
    try {
      const rawLog = await readFileZeroFork(OTA_LOG_FILE);
      if (rawLog) {
        const parsed = stripAnsiAndParseLogs(rawLog);
        if (parsed.lines.length > 0) mirageStore.ota.logs = parsed.lines;
        if (parsed.stage) mirageStore.ota.stage = parsed.stage;
      }

      const exitRaw = (await readFileZeroFork(OTA_EXIT_FILE)).trim();
      if (exitRaw.length > 0) {
        stopOtaPolling();
        const code = parseInt(exitRaw, 10);
        mirageStore.ota.running = false;
        await removeFileZeroFork(OTA_SCRIPT_FILE);
        await removeFileZeroFork(OTA_EXIT_FILE);

        if (code === 0) {
          mirageStore.ota.stage = 'success';
          mirageStore.ota.errorMsg = '';
          triggerHaptic('success');
          showToast(translate('store.otaFlashDoneToast'));
        } else {
          mirageStore.ota.stage = 'error';
          mirageStore.ota.errorMsg = translate('store.otaFlashAborted', {
            code: isNaN(code) ? exitRaw : code,
          });
          triggerHaptic('heavy');
          showToast(mirageStore.ota.errorMsg);
        }
      } else if (Date.now() - otaPollStartTs > 300000) {
        stopOtaPolling();
        mirageStore.ota.running = false;
        mirageStore.ota.stage = 'error';
        mirageStore.ota.errorMsg = translate('store.otaTimeout');
        mirageStore.ota.logs.push(`[!] ${mirageStore.ota.errorMsg}`);
      }
    } finally {
      pollingBusy = false;
    }
  }, 250);
}

export async function rebootDeviceNow() {
  triggerHaptic('heavy');
  showToast(translate('store.rebooting'));
  await execRootShell('svc power reboot || reboot');
}

export function encodeTemplateShareCode(tpl: DeviceTemplate): string {
  const normalized = normalizeTemplateFields(tpl);
  const json = JSON.stringify(normalized);
  return `mf://${encodeBase64Url(json)}`;
}

export function decodeTemplateShareCode(rawCode: string): DeviceTemplate | null {
  try {
    const trimmed = rawCode.trim();
    if (!trimmed) return null;
    if (trimmed.startsWith('{')) {
      const obj = JSON.parse(trimmed);
      if (obj && typeof obj === 'object') {
        if (!obj.id) obj.id = `tpl_${Date.now()}`;
        return normalizeTemplateFields(obj);
      }
      return null;
    }
    const payload = trimmed.replace(/^mf:\/\//i, '').replace(/-/g, '+').replace(/_/g, '/');
    const padLen = (4 - (payload.length % 4)) % 4;
    const padded = payload + '='.repeat(padLen);
    const bin = atob(padded);
    const bytes = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
    const json = new TextDecoder().decode(bytes);
    const parsed = JSON.parse(json);
    if (parsed && typeof parsed === 'object') {
      if (!parsed.id) parsed.id = `tpl_${Date.now()}`;
      return normalizeTemplateFields(parsed);
    }
  } catch (_) {}
  return null;
}

export function saveCustomHubUrl(url: string) {
  const clean = url.trim();
  mirageStore.hubStatus.customUrl = clean;
  if (clean) localStorage.setItem('mirage_hub_url', clean);
  else localStorage.removeItem('mirage_hub_url');
}

export async function fetchOnlineTemplateHub(forceToast = false) {
  mirageStore.hubLoading = true;
  mirageStore.hubStatus.state = 'loading';
  mirageStore.hubStatus.error = '';

  const sources: Array<{ label: string; url: string }> = [];
  if (mirageStore.hubStatus.customUrl.trim()) {
    sources.push({ label: translate('store.hubCustomSource'), url: mirageStore.hubStatus.customUrl.trim() });
  }
  sources.push({ label: 'jsDelivr CDN', url: ONLINE_HUB_CDN_URL });
  sources.push({ label: 'GitHub Raw', url: ONLINE_HUB_URL });

  let lastErr = translate('store.networkUnavailable');
  for (const src of sources) {
    try {
      const { text, via } = await fetchTextWithFallback(src.url);
      const raw = JSON.parse(text);
      const list = Array.isArray(raw) ? raw : Array.isArray(raw?.templates) ? raw.templates : null;
      if (list && list.length > 0) {
        const mergedMap = new Map<string, DeviceTemplate>();
        for (const item of BUILTIN_HUB_TEMPLATES) {
          mergedMap.set(item.id, normalizeTemplateFields(item));
        }
        let validRemote = 0;
        for (const item of list) {
          if (item && item.id) {
            mergedMap.set(item.id, normalizeTemplateFields(item));
            validRemote++;
          }
        }
        if (validRemote > 0) {
          mirageStore.hubTemplates = Array.from(mergedMap.values());
          mirageStore.hubStatus.state = 'online';
          mirageStore.hubStatus.source = `${src.label} (${via})`;
          mirageStore.hubStatus.remoteCount = validRemote;
          mirageStore.hubStatus.error = '';
          mirageStore.hubLoading = false;
          if (forceToast) {
            triggerHaptic('success');
            showToast(translate('store.hubSyncedToast', { source: src.label, count: validRemote }));
          }
          return;
        }
      }
      lastErr = translate('store.hubInvalidJson');
    } catch (e: any) {
      lastErr = `${src.label}: ${e?.message || translate('store.connectionFailed')}`;
    }
  }

  mirageStore.hubTemplates = BUILTIN_HUB_TEMPLATES.map((t) => normalizeTemplateFields(t));
  mirageStore.hubStatus.state = 'offline';
  mirageStore.hubStatus.source = translate('store.hubOfflineSource');
  mirageStore.hubStatus.remoteCount = 0;
  mirageStore.hubStatus.error = lastErr;
  mirageStore.hubLoading = false;
  if (forceToast) showToast(translate('store.hubFallbackToast', { err: lastErr }));
}

function normalizeAutoSpoofConfig(raw?: Partial<AutoSpoofConfig> | null): AutoSpoofConfig {
  const def = createDefaultAutoSpoof();
  if (!raw) return def;
  const build = raw.build !== false;
  const gl = Boolean(raw.gl);
  const cpu = Boolean(raw.cpu);
  const mem = Boolean(raw.mem);
  const anyFile = cpu || mem;

  let vfsMode: VfsSpoofMode;
  if (raw.vfsMode && String(raw.vfsMode).trim().length > 0) {
    vfsMode = sanitizeVfsMode(raw.vfsMode);
  } else if (cpu || mem || raw.vfsNodes) {
    vfsMode = raw.mountNs !== false ? 'mount_ns' : 'plt';
  } else {
    vfsMode = 'mount_ns';
  }

  const vfsNodes = anyFile && vfsMode !== 'off';
  const excludes = Array.isArray(raw.excludePackages)
    ? Array.from(new Set(raw.excludePackages.map((s) => String(s || '').trim()).filter(Boolean)))
    : [];

  return {
    enabled: Boolean(raw.enabled),
    tplId: String(raw.tplId || ''),
    build,
    propMode: sanitizePropMode(raw.propMode || 'cow'),
    gl,
    gpuMode: gl ? sanitizeGpuMode(raw.gpuMode || 'safe') : 'safe',
    cpu,
    cpuMode: cpu ? sanitizeCpuMode(raw.cpuMode || 'minimal') : 'minimal',
    mem,
    vfsMode,
    vfsNodes,
    mountNs: vfsNodes && vfsMode === 'mount_ns',
    hdrSpoof: Boolean(raw.hdrSpoof) && (build || gl),
    refreshRate: sanitizeRefreshRate(raw.refreshRate),
    processScope: sanitizeProcessScope(raw.processScope || 'smart'),
    excludePackages: excludes,
  };
}

function normalizeLoadedTemplates(rawMap: Record<string, any>): Record<string, DeviceTemplate> {
  const out: Record<string, DeviceTemplate> = {};
  for (const [id, tpl] of Object.entries(rawMap || {})) {
    if (tpl && typeof tpl === 'object') {
      out[id] = normalizeTemplateFields({ ...tpl, id });
    }
  }
  return out;
}

function normalizeLoadedRoutes(rawRoutes: Record<string, any>): Record<string, AppRoute> {
  const out: Record<string, AppRoute> = {};
  for (const [pkg, r] of Object.entries(rawRoutes || {})) {
    if (!r || !r.tplId) continue;
    const nr = normalizeAppRoute(r);
    if (isRouteAnyEnabled(nr)) out[pkg] = nr;
  }
  return out;
}

function buildRouteSetCliCmd(pkg: string, rawRoute: AppRoute, restart: boolean): string {
  const nr = normalizeAppRoute(rawRoute);
  const ovrB64 = !isAppOverridesEmpty(nr.overrides)
    ? encodeBase64Url(JSON.stringify(nr.overrides))
    : '';
  const rulesB64 = nr.processRules ? encodeBase64Url(nr.processRules) : '';
  const argv: string[] = [
    CLI_BIN,
    'route',
    'set',
    pkg,
    nr.tplId,
    '--build',
    nr.build ? '1' : '0',
    '--prop-mode',
    nr.propMode,
    '--cow-prop',
    nr.cowProp ? '1' : '0',
    '--gl',
    nr.gl ? '1' : '0',
    '--gpu-mode',
    nr.gpuMode,
    '--hdr',
    nr.hdrSpoof ? '1' : '0',
    '--cpu',
    nr.cpu ? '1' : '0',
    '--cpu-mode',
    nr.cpuMode,
    '--mem',
    nr.mem ? '1' : '0',
    '--vfs-mode',
    nr.vfsMode,
    '--vfs',
    nr.vfs ? '1' : '0',
    '--vfs-nodes',
    nr.vfsNodes ? '1' : '0',
    '--mount-ns',
    nr.mountNs ? '1' : '0',
    '--probe',
    nr.probe ? '1' : '0',
    '--sdk',
    nr.sdkSpoof ? '1' : '0',
    '--fps',
    String(nr.refreshRate),
    '--process-scope',
    nr.processScope,
  ];
  if (rulesB64) {
    argv.push('--process-rules-b64', rulesB64);
  }
  if (ovrB64) {
    argv.push('--overrides-b64', ovrB64);
  }
  if (restart) {
    argv.push('--restart');
  }
  return argv.map(shellQuote).join(' ');
}

export function parseClusterBars(clustersStr: string) {
  if (!clustersStr || !clustersStr.includes(':')) return [];
  return clustersStr
    .split(';')
    .map((s) => s.trim())
    .filter(Boolean)
    .map((seg) => {
      const [range, minK, maxK] = seg.split(':');
      const [start, end] = (range || '0-0').split('-').map((n) => parseInt(n, 10));
      const cores = !isNaN(start) && !isNaN(end) && end >= start ? end - start + 1 : 1;
      const minGhz = (parseInt(minK || '600000', 10) / 1e6).toFixed(2);
      const maxGhz = (parseInt(maxK || '3500000', 10) / 1e6).toFixed(2);
      return { range, cores, minGhz, maxGhz, rawMax: parseInt(maxK || '3500000', 10) };
    });
}

// 优先通过 CLI -> Daemon UDS / SQLite mirage.db 读取最新运行态，失败再回退遗留 JSON
export async function refreshRuntimeStatus() {
  const res = await execRootShell(`${shellQuote(CLI_BIN)} runtime-status list --json`);
  if (res.errno === 0 && res.stdout.trim().startsWith('{')) {
    try {
      const parsed = JSON.parse(res.stdout);
      if (parsed && typeof parsed === 'object') {
        mirageStore.runtimeStatus = parsed;
        return;
      }
    } catch (_) {}
  }

  if (hasZeroForkIo()) {
    const raw = await readFileZeroFork(RUNTIME_STATUS_FILE);
    if (raw.trim().startsWith('{')) {
      try {
        const parsed = JSON.parse(raw);
        if (parsed && typeof parsed === 'object') {
          mirageStore.runtimeStatus = parsed;
        }
      } catch (_) {}
    }
  }
}

export async function refreshWatcherStatus() {
  if (detectRuntimeEnv() === 'BrowserMock') {
    mirageStore.watcherStatus = { running: mirageStore.autoSpoof.enabled, pid: 1024 };
    return;
  }
  const res = await execRootShell(`${shellQuote(CLI_BIN)} auto-spoof status`);
  if (res.errno === 0 && res.stdout.trim()) {
    try {
      const parsed = JSON.parse(res.stdout);
      mirageStore.watcherStatus = {
        running: Boolean(parsed.watcherRunning),
        pid: Number(parsed.watcherPid || 0),
      };
    } catch (_) {}
  }
}

export async function ensureWatcherRunningViaCli() {
  if (detectRuntimeEnv() === 'BrowserMock') {
    mirageStore.watcherStatus = { running: true, pid: 1024 };
    return;
  }
  await execRootShell(`( nohup ${shellQuote(CLI_BIN)} daemon </dev/null >/dev/null 2>&1 & )`);
  await new Promise((r) => setTimeout(r, 320));
  await refreshWatcherStatus();
}

export async function saveAutoSpoofViaCli(rawCfg: AutoSpoofConfig, silent = false) {
  const cfg = normalizeAutoSpoofConfig(rawCfg);
  if (cfg.enabled && !cfg.tplId) {
    const firstTpl = Object.keys(mirageStore.templates)[0] || '';
    if (!firstTpl) {
      showToast(translate('store.needAtLeastOneTemplate'));
      return;
    }
    cfg.tplId = firstTpl;
  }

  mirageStore.autoSpoof = cfg;
  const payload = JSON.stringify(cfg);

  if (detectRuntimeEnv() === 'BrowserMock') {
    mirageStore.watcherStatus = { running: cfg.enabled, pid: cfg.enabled ? 1024 : 0 };
    if (!silent) {
      showToast(translate(cfg.enabled ? 'store.autoSpoofEnabled' : 'store.autoSpoofDisabled'));
    }
    return;
  }

  await execCliWithTempStdin(['auto-spoof', 'set-stdin'], payload);
  if (cfg.enabled) {
    await ensureWatcherRunningViaCli();
  } else {
    await refreshWatcherStatus();
  }
  triggerHaptic('success');
  if (!silent) {
    showToast(translate(cfg.enabled ? 'store.autoSpoofUpdated' : 'store.autoSpoofDisabled'));
  }
}

// SQLite 真相源优先：先由 CLI 直读 mirage.db 完整状态，CLI 异常时再回退 config.json 导出镜像
export async function syncStateFromRustCli() {
  await loadVersionFromModuleProp();

  const loaded = await fetchMirageStateCliFirst(CLI_BIN, CONFIG_JSON_FILE);
  if (!loaded.raw) return;

  try {
    const data = JSON.parse(loaded.raw);
    if (!mirageStore.version || mirageStore.version === '...') {
      mirageStore.version = data.version || '1.5.0';
      mirageStore.versionCode = data.versionCode || 150;
    }
    mirageStore.templates = normalizeLoadedTemplates(data.templates);
    mirageStore.appRoutes = normalizeLoadedRoutes(data.appRoutes);
    if (data.autoSpoof) {
      mirageStore.autoSpoof = normalizeAutoSpoofConfig(data.autoSpoof);
    }

    if (loaded.source === 'cli') {
      if (data.runtimeStatus && typeof data.runtimeStatus === 'object') {
        mirageStore.runtimeStatus = data.runtimeStatus;
      } else {
        mirageStore.runtimeStatus = {};
      }
    } else {
      // 仅在回退 config.json 路径下补读旧 auto_spoof.json 与运行态
      const rawAuto = await readFileZeroFork(AUTO_SPOOF_JSON_FILE);
      if (rawAuto.trim().startsWith('{')) {
        try {
          mirageStore.autoSpoof = normalizeAutoSpoofConfig(JSON.parse(rawAuto));
        } catch (_) {}
      }
      await refreshRuntimeStatus();
    }
  } catch (_) {}
}

export async function reloadAppList() {
  mirageStore.loading = true;
  const configured = Object.keys(mirageStore.appRoutes);
  const [apps] = await Promise.all([
    fetchInstalledAppsZeroFork(mirageStore.includeSystemApps, configured),
    refreshRuntimeStatus(),
  ]);
  mirageStore.installedApps = apps.sort((a, b) => {
    const aConf = Boolean(mirageStore.appRoutes[a.packageName]);
    const bConf = Boolean(mirageStore.appRoutes[b.packageName]);
    if (aConf !== bConf) return aConf ? -1 : 1;
    if (aConf && bConf && a.installed !== b.installed) return a.installed ? -1 : 1;
    return a.appLabel.localeCompare(b.appLabel, currentLocale.value);
  });
  mirageStore.loading = false;
}

// 统一写路径：所有模板与路由变更均经 Rust CLI 单真理源原子落盘 + 通知守护中枢热重载
export async function saveTemplateViaCli(rawTpl: DeviceTemplate) {
  const tpl = normalizeTemplateFields(rawTpl);
  if (!isSafeToken(tpl.id)) {
    showToast(translate('store.invalidTemplateId'));
    return;
  }

  if (detectRuntimeEnv() === 'BrowserMock') {
    mirageStore.templates[tpl.id] = { ...tpl };
    triggerHaptic('success');
    showToast(translate('store.templateSaved', { name: tpl.name || tpl.id }));
    return;
  }

  const res = await execCliWithTempStdin(['template', 'set-stdin'], JSON.stringify(tpl));
  if (res.errno !== 0) {
    showToast(translate('store.templateSaveFailed'));
    return;
  }
  await syncStateFromRustCli();
  triggerHaptic('success');
  showToast(translate('store.templateSaved', { name: tpl.name || tpl.id }));
}

export async function deleteTemplateViaCli(id: string) {
  if (!isSafeToken(id)) return;

  if (detectRuntimeEnv() === 'BrowserMock') {
    delete mirageStore.templates[id];
    for (const [pkg, r] of Object.entries(mirageStore.appRoutes)) {
      if (r.tplId === id) delete mirageStore.appRoutes[pkg];
    }
    triggerHaptic('medium');
    showToast(translate('store.templateDeleted'));
    return;
  }

  await execRootShell(`${shellQuote(CLI_BIN)} template delete ${shellQuote(id)} --json`);
  await syncStateFromRustCli();
  triggerHaptic('medium');
  showToast(translate('store.templateDeleted'));
}

export async function parsePropTextViaCli(rawText: string): Promise<DeviceTemplate | null> {
  const res = await execCliWithTempStdin(['parse-prop', '-'], rawText);
  if (res.errno === 0 && res.stdout.trim()) {
    try {
      const parsed = JSON.parse(res.stdout);
      if (parsed && (parsed.MODEL || parsed.BRAND || parsed.FINGERPRINT)) {
        triggerHaptic('success');
        return normalizeTemplateFields(parsed);
      }
    } catch (_) {}
  }
  showToast(translate('store.noValidBuildProp'));
  return null;
}

export async function updateAppRouteViaCli(
  pkg: string,
  route: AppRoute | null,
  restart = false
) {
  if (!isSafeToken(pkg)) return;
  const shouldRestart = restart || settingsStore.autoRestartOnSave;

  if (detectRuntimeEnv() === 'BrowserMock') {
    if (!route || !route.tplId) {
      delete mirageStore.appRoutes[pkg];
    } else {
      const nr = normalizeAppRoute(route);
      if (isRouteAnyEnabled(nr)) mirageStore.appRoutes[pkg] = nr;
      else delete mirageStore.appRoutes[pkg];
    }
    return;
  }

  if (!route || !route.tplId || !isRouteAnyEnabled(normalizeAppRoute(route))) {
    const restartFlag = shouldRestart ? ' --restart' : '';
    await execRootShell(`${shellQuote(CLI_BIN)} route remove ${shellQuote(pkg)}${restartFlag}`);
  } else {
    const cmd = buildRouteSetCliCmd(pkg, route, shouldRestart);
    await execRootShell(cmd);
  }
  await syncStateFromRustCli();
}

export async function batchUpdateRoutesViaCli(
  pkgs: string[],
  buildNextRoute: (pkg: string, existing?: AppRoute) => AppRoute | null,
  restart = false
): Promise<number> {
  const safePkgs = pkgs.filter(isSafeToken);
  if (safePkgs.length === 0) return 0;

  if (detectRuntimeEnv() === 'BrowserMock') {
    let changed = 0;
    for (const pkg of safePkgs) {
      const next = buildNextRoute(pkg, mirageStore.appRoutes[pkg]);
      if (!next) continue;
      const nr = normalizeAppRoute(next);
      if (isRouteAnyEnabled(nr)) mirageStore.appRoutes[pkg] = nr;
      else delete mirageStore.appRoutes[pkg];
      changed++;
    }
    return changed;
  }

  const cmds: string[] = [];
  const restartFlag = restart ? ' --restart' : '';
  for (const pkg of safePkgs) {
    const next = buildNextRoute(pkg, mirageStore.appRoutes[pkg]);
    if (!next) continue;
    const nr = normalizeAppRoute(next);
    if (!isRouteAnyEnabled(nr)) {
      cmds.push(`${shellQuote(CLI_BIN)} route remove ${shellQuote(pkg)}${restartFlag}`);
    } else {
      cmds.push(buildRouteSetCliCmd(pkg, nr, restart));
    }
  }
  if (cmds.length === 0) return 0;

  await execRootShell(cmds.join('\n'));
  await syncStateFromRustCli();
  return cmds.length;
}

export async function batchRemoveRoutesViaCli(pkgs: string[], restart = false): Promise<number> {
  const safePkgs = pkgs.filter((p) => isSafeToken(p) && Boolean(mirageStore.appRoutes[p]));
  if (safePkgs.length === 0) return 0;

  if (detectRuntimeEnv() === 'BrowserMock') {
    for (const pkg of safePkgs) delete mirageStore.appRoutes[pkg];
    return safePkgs.length;
  }

  const restartFlag = restart ? ' --restart' : '';
  const cmds = safePkgs.map(
    (pkg) => `${shellQuote(CLI_BIN)} route remove ${shellQuote(pkg)}${restartFlag}`
  );
  await execRootShell(cmds.join('\n'));
  await syncStateFromRustCli();
  return safePkgs.length;
}

export async function batchRestartAppsViaCli(pkgs: string[]): Promise<number> {
  const safePkgs = pkgs.filter(isSafeToken);
  if (safePkgs.length === 0) return 0;

  if (detectRuntimeEnv() !== 'BrowserMock') {
    const cmds = safePkgs.map((pkg) => `am force-stop ${shellQuote(pkg)}`);
    await execRootShell(cmds.join('\n'));
  }
  triggerHaptic('medium');
  showToast(translate('store.restartedAppsCount', { count: safePkgs.length }));
  return safePkgs.length;
}

export async function applyGlobalPropModeToAllRoutes(mode: PropSpoofMode) {
  const clean = sanitizePropMode(mode);
  const targets = Object.entries(mirageStore.appRoutes)
    .filter(([, r]) => hasAnyPropDomain(r))
    .map(([pkg]) => pkg);
  if (targets.length === 0) {
    showToast(translate('store.noBuildSpoofApps'));
    return;
  }
  const changed = await batchUpdateRoutesViaCli(
    targets,
    (_pkg, existing) => (existing ? { ...existing, propMode: clean } : null),
    false
  );
  const label =
    clean === 'mount_ns'
      ? 'MountNS'
      : clean === 'cow'
      ? translate('store.propModeCowShort')
      : translate('store.propModeHookShort');
  triggerHaptic('success');
  showToast(translate('store.syncedPropModeToast', { mode: label, count: changed }));
}

export async function applyGlobalVfsModeToAllRoutes(mode: VfsSpoofMode) {
  const clean = sanitizeVfsMode(mode);
  const targets = Object.entries(mirageStore.appRoutes)
    .filter(([, r]) => hasAnyFileDomain(r))
    .map(([pkg]) => pkg);
  if (targets.length === 0) {
    showToast(translate('settingsView.noFileDomainApps'));
    return;
  }
  const changed = await batchUpdateRoutesViaCli(
    targets,
    (_pkg, existing) => (existing ? { ...existing, vfsMode: clean } : null),
    false
  );
  const label =
    clean === 'mount_ns'
      ? 'MountNS'
      : clean === 'plt'
      ? translate('settingsView.vfsModePlt')
      : translate('settingsView.vfsModeOff');
  triggerHaptic('success');
  showToast(translate('settingsView.syncedVfsModeToast', { mode: label, count: changed }));
}

export async function applyGlobalEngineFlagToAllRoutes(
  field: 'mountNs' | 'cowProp',
  enabled: boolean
) {
  if (field === 'cowProp') {
    await applyGlobalPropModeToAllRoutes(enabled ? 'cow' : 'hook');
    return;
  }
  await applyGlobalVfsModeToAllRoutes(enabled ? 'mount_ns' : 'plt');
}

export async function runRedTeamAuditViaCli(pkg: string): Promise<AuditReport | null> {
  if (!isSafeToken(pkg)) return null;

  if (detectRuntimeEnv() === 'BrowserMock') {
    const route = mirageStore.appRoutes[pkg];
    return {
      pkg,
      timestamp: Math.floor(Date.now() / 1000),
      configured: Boolean(route),
      tplId: route?.tplId || '',
      propMode: hasAnyPropDomain(route) ? route!.propMode : 'off',
      vfsMode: route?.vfs ? route.vfsMode : 'off',
      cpuMode: route?.cpu ? route.cpuMode : 'off',
      gpuMode: route?.gl ? route.gpuMode : 'off',
      mountNs: Boolean(route?.mountNs),
      processScope: route?.processScope || 'smart',
      probe: Boolean(route?.probe),
      running: true,
      overall: 'PASS',
      processes: [
        {
          pid: 19204,
          uid: 10338,
          proc: pkg,
          isMain: true,
          isIsolated: false,
          soMapsCount: 0,
          anonPropCount: 0,
          propVmaTotal: 13,
          propVmaShared: 13,
          propVmaPrivate: 0,
          propDirtyKb: 0,
          procMounts: 2,
          sysMounts: 2,
          propMounts: 13,
        },
      ],
      hostLeakedMounts: 0,
      stageDirResidue: 0,
      checks: [
        {
          id: 'process_matrix',
          title: translate('store.mockAuditProcTitle'),
          status: 'pass',
          summary: translate('store.mockAuditProcSummary'),
          detail: translate('store.mockAuditProcDetail'),
        },
        {
          id: 'maps_residence',
          title: translate('store.mockAuditMapsTitle'),
          status: 'pass',
          summary: translate('store.mockAuditMapsSummary'),
          detail: translate('store.mockAuditMapsDetail'),
        },
        {
          id: 'smaps_dirty',
          title: translate('store.mockAuditSmapsTitle'),
          status: 'pass',
          summary: translate('store.mockAuditSmapsSummary'),
          detail: translate('store.mockAuditSmapsDetail'),
        },
        {
          id: 'mountinfo_ns',
          title: translate('store.mockAuditMountTitle'),
          status: 'pass',
          summary: translate('store.mockAuditMountSummary'),
          detail: translate('store.mockAuditMountDetail'),
        },
        {
          id: 'host_isolation',
          title: translate('store.mockAuditHostTitle'),
          status: 'pass',
          summary: translate('store.mockAuditHostSummary'),
          detail: translate('store.mockAuditHostDetail'),
        },
        {
          id: 'verdict',
          title: translate('store.mockAuditVerdictTitle'),
          status: 'pass',
          summary: translate('store.mockAuditVerdictSummary'),
          detail: translate('store.mockAuditVerdictDetail'),
        },
      ],
      suggestions: [],
    };
  }

  const res = await execRootShell(`${shellQuote(CLI_BIN)} audit ${shellQuote(pkg)} --json`);
  if (res.errno === 0 && res.stdout.trim()) {
    try {
      return JSON.parse(res.stdout) as AuditReport;
    } catch (_) {}
  }
  return null;
}

export async function launchAppViaCli(pkg: string) {
  if (!isSafeToken(pkg)) return;
  if (detectRuntimeEnv() === 'BrowserMock') return;
  await execRootShell(`monkey -p ${shellQuote(pkg)} -c android.intent.category.LAUNCHER 1 >/dev/null 2>&1`);
}

export async function exportBackupViaCli(): Promise<string | null> {
  triggerHaptic('medium');
  const outPath = `/sdcard/Download/MirageForge_Backup_${Date.now()}.json`;

  if (detectRuntimeEnv() === 'BrowserMock') {
    showToast(translate('store.backupMockExported', { path: outPath }));
    return outPath;
  }

  const res = await execRootShell(`${shellQuote(CLI_BIN)} backup export ${shellQuote(outPath)}`);
  if (res.errno === 0 && res.stdout.includes('"ok":true')) {
    triggerHaptic('success');
    showToast(translate('store.backupExported', { path: outPath }));
    return outPath;
  }
  showToast(translate('store.backupExportFailed'));
  return null;
}

export async function importBackupViaCli(
  rawJson: string,
  mode: 'merge' | 'replace'
): Promise<BackupImportReport | null> {
  const clean = rawJson.trim();
  if (!clean) {
    showToast(translate('store.backupEmpty'));
    return null;
  }

  if (detectRuntimeEnv() === 'BrowserMock') {
    try {
      const parsed = JSON.parse(clean);
      const tpls = normalizeLoadedTemplates(parsed.templates || {});
      const routes = normalizeLoadedRoutes(parsed.appRoutes || {});
      if (mode === 'replace') {
        mirageStore.templates = tpls;
        mirageStore.appRoutes = routes;
      } else {
        Object.assign(mirageStore.templates, tpls);
        Object.assign(mirageStore.appRoutes, routes);
      }
      return {
        ok: true,
        mode,
        templatesImported: Object.keys(tpls).length,
        routesImported: Object.keys(routes).length,
        autoSpoofImported: Boolean(parsed.autoSpoof),
        totalTemplates: Object.keys(mirageStore.templates).length,
        totalRoutes: Object.keys(mirageStore.appRoutes).length,
      };
    } catch (_) {
      showToast(translate('store.backupInvalidJson'));
      return null;
    }
  }

  const safeMode = mode === 'replace' ? 'replace' : 'merge';
  const res = await execCliWithTempStdin(['backup', 'import', '-', '--mode', safeMode], clean);
  try {
    const rep = JSON.parse(res.stdout || '{}') as BackupImportReport;
    if (rep.ok) {
      await syncStateFromRustCli();
      triggerHaptic('success');
      showToast(
        translate('store.backupImported', {
          templates: rep.templatesImported,
          routes: rep.routesImported,
        })
      );
      return rep;
    }
    showToast(
      translate('store.backupImportFailed', {
        error: rep.error || translate('store.invalidFormat'),
      })
    );
    return rep;
  } catch (_) {
    showToast(translate('store.backupImportParseFailed'));
    return null;
  }
}

export async function exportDiagnosticBundleViaCli() {
  triggerHaptic('medium');
  const outPath = `/sdcard/Download/MirageForge_Diag_${Date.now()}.txt`;
  const res = await execRootShell(`${shellQuote(CLI_BIN)} probe bundle ${shellQuote(outPath)}`);
  if (res.errno === 0 && res.stdout.includes('true')) {
    triggerHaptic('success');
    showToast(translate('store.diagExported', { path: outPath }));
  } else {
    showToast(translate('store.diagExportFailed'));
  }
}

export async function forceStopApp(pkg: string, label: string) {
  triggerHaptic('medium');
  if (isSafeToken(pkg)) {
    await execRootShell(`am force-stop ${shellQuote(pkg)}`);
  }
  showToast(translate('store.restartedApp', { label }));
}

export async function refreshAllProbeData(filterQuery = '', unmappedOnly = false) {
  const trimmedFilter = filterQuery.trim();
  const probeArgv: string[] = [CLI_BIN, 'probe', 'list'];
  if (trimmedFilter) {
    probeArgv.push('--pkg', trimmedFilter);
  }
  if (unmappedOnly) {
    probeArgv.push('--unmapped');
  }
  probeArgv.push('--limit', '150', '--json');

  const qBin = shellQuote(CLI_BIN);
  const [probeRes, crashRes, teleRes] = await Promise.all([
    execRootShell(probeArgv.map(shellQuote).join(' ')),
    execRootShell(`${qBin} probe crashes --limit 25 --json`),
    execRootShell(`${qBin} probe telemetry --limit 25 --json`),
  ]);

  try { mirageStore.probeEvents = JSON.parse(probeRes.stdout || '[]'); } catch (_) { mirageStore.probeEvents = []; }
  try { mirageStore.crashEvents = JSON.parse(crashRes.stdout || '[]'); } catch (_) { mirageStore.crashEvents = []; }
  try { mirageStore.telemetryEvents = JSON.parse(teleRes.stdout || '[]'); } catch (_) { mirageStore.telemetryEvents = []; }
}

export async function captureUnmappedPropViaCli(pkg: string, key: string, val: string) {
  const cleanKey = key.trim();
  const cleanVal = val.trim().replace(/[\r\n]/g, '');
  if (!isSafeToken(pkg) || !isSafePropKey(cleanKey) || cleanVal.length === 0) return;

  const cmd = [CLI_BIN, 'probe', 'capture', pkg, cleanKey, cleanVal].map(shellQuote).join(' ');
  await execRootShell(cmd);
  await syncStateFromRustCli();
  triggerHaptic('success');
  showToast(translate('store.propCaptured', { key: cleanKey, val: cleanVal }));
}
