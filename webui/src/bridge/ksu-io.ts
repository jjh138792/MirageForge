// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

import type { Directive } from 'vue';

export const DEFAULT_CLI_BIN_PATH = '/data/adb/modules/mirage_forge/bin/mirageforge_cli';
export const DEFAULT_CONFIG_JSON_PATH = '/data/adb/mirage_forge/config.json';

declare global {
  interface Window {
    ksu?: {
      exec: (cmd: string, options: string, callbackFuncName: string) => void;
      toast: (msg: string) => void;
      fullScreen?: (enable: boolean) => void;
      listPackages?: (type: 'user' | 'system' | 'all') => string;
      getPackagesInfo?: (pkgNamesJson: string) => string;
      // KernelSU / KSU-Next 原生 IO 扩展接口 (若存在则 0 shell fork)
      readFile?: (path: string) => string;
      writeFile?: (path: string, content: string) => boolean;
      exists?: (path: string) => boolean;
      removeFile?: (path: string) => boolean;
    };
    // WebUI-X / MMRL 原生 FileSystem & PackageManager 接口
    $fs?: {
      readFile?: (path: string) => string;
      writeFile?: (path: string, data: string) => void;
      exists?: (path: string) => boolean;
      unlink?: (path: string) => void;
    };
    $packageManager?: {
      getApplicationInfo?: (pkg: string, flags: number, userId: number) => any;
      getInstalledPackages?: (flags: number, userId: number) => string;
    };
    webui?: {
      setLightStatusBars?: (light: boolean) => void;
      setLightNavigationBars?: (light: boolean) => void;
      vibrate?: (durationMs: number) => void;
    };
    [key: string]: any;
  }
}

export interface ExecResult {
  errno: number;
  stdout: string;
  stderr: string;
}

export interface InstalledAppInfo {
  packageName: string;
  appLabel: string;
  versionName: string;
  iconUrl: string;
  installed: boolean;
}

export interface MirageStateLoadResult {
  raw: string;
  source: 'cli' | 'config_json' | 'none';
}

/**
 * POSIX sh 安全单引号转义：
 * 用单引号包裹并将内部所有单引号替换为 '\''，彻底阻断 $(...)、反引号、$VAR 与分号注入。
 */
export function shellQuote(raw: string): string {
  return `'${String(raw).replace(/'/g, `'\\''`)}'`;
}

function bytesToBase64(bytes: Uint8Array): string {
  let bin = '';
  const step = 0x8000;
  for (let i = 0; i < bytes.length; i += step) {
    bin += String.fromCharCode(...bytes.subarray(i, i + step));
  }
  return btoa(bin);
}

/**
 * 1. 生成球面凸透镜法线位移贴图 (Spherical Lens Displacement Map)
 * R 通道编码水平折射偏移 (128 为中心无偏移)，G 通道编码垂直折射偏移
 * 让液态玻璃球对底下的画面产生真实的水滴边缘折射扭曲
 */
export function initLiquidLensNormalMap() {
  if (typeof document === 'undefined') return;
  const width = 160;
  const height = 80;
  const canvas = document.createElement('canvas');
  canvas.width = width;
  canvas.height = height;
  const ctx = canvas.getContext('2d');
  if (!ctx) return;

  const imgData = ctx.createImageData(width, height);
  const data = imgData.data;

  for (let y = 0; y < height; y++) {
    // 归一化坐标 -1 .. 1
    const ny = (y / (height - 1)) * 2 - 1;
    for (let x = 0; x < width; x++) {
      const nx = (x / (width - 1)) * 2 - 1;
      // 胶囊超椭圆距离场 (Superellipse SDF)
      const dist = Math.pow(Math.abs(nx), 2.4) + Math.pow(Math.abs(ny), 2.4);

      let dx = 0;
      let dy = 0;
      if (dist < 1.0) {
        // 在边缘区域产生强烈的向内凸透镜折射率变化 (Snell's Law 近似)
        const edgeFactor = Math.pow(dist, 1.35);
        dx = -nx * edgeFactor * 0.85;
        dy = -ny * edgeFactor * 0.85;
      }

      const idx = (y * width + x) * 4;
      data[idx] = Math.max(0, Math.min(255, Math.round(128 + dx * 127)));     // R: X 位移
      data[idx + 1] = Math.max(0, Math.min(255, Math.round(128 + dy * 127))); // G: Y 位移
      data[idx + 2] = 128;
      data[idx + 3] = 255;
    }
  }

  ctx.putImageData(imgData, 0, 0);
  const dataUrl = canvas.toDataURL('image/png');
  const feImg = document.getElementById('mirage-spherical-map');
  if (feImg) {
    feImg.setAttribute('href', dataUrl);
    feImg.setAttributeNS('http://www.w3.org/1999/xlink', 'xlink:href', dataUrl);
  }
}

/**
 * 动态调节液态玻璃球的折射倍率（长按放大或高速拖动时增强水波折射）
 */
export function setOrbRefractionScale(scale: number) {
  const disp = document.getElementById('mirage-orb-disp');
  if (disp) {
    disp.setAttribute('scale', String(Math.round(scale)));
  }
}

/**
 * 2. 二阶胡克定律弹簧阻尼物理求解器 (Hooke's Law Spring-Damper Physics)
 * 用于底部液态玻璃球拖动阻尼、果冻拉伸形变与回弹动画
 */
export class SpringSolver {
  pos: number;
  target: number;
  vel = 0;
  stiffness: number;
  damping: number;

  constructor(initial = 0, stiffness = 260, damping = 22) {
    this.pos = initial;
    this.target = initial;
    this.stiffness = stiffness;
    this.damping = damping;
  }

  step(dt: number): number {
    // 限制单步最大时间步长防止切后台后发散
    const safeDt = Math.min(dt, 0.032);
    const force = -this.stiffness * (this.pos - this.target) - this.damping * this.vel;
    this.vel += force * safeDt;
    this.pos += this.vel * safeDt;

    if (Math.abs(this.vel) < 0.05 && Math.abs(this.pos - this.target) < 0.08) {
      this.pos = this.target;
      this.vel = 0;
    }
    return this.pos;
  }

  isSettled(): boolean {
    return this.vel === 0 && Math.abs(this.pos - this.target) < 0.08;
  }
}

/**
 * 3. 环境探测、状态栏同步与触觉引擎
 */
export function detectRuntimeEnv(): 'KSU-Native-IO' | 'WebUI-X' | 'KernelSU' | 'BrowserMock' {
  if (typeof window !== 'undefined') {
    if (window.ksu?.readFile || window.$fs?.readFile) return 'KSU-Native-IO';
    if (window.$packageManager || window.webui) return 'WebUI-X';
    if (window.ksu && typeof window.ksu.exec === 'function') return 'KernelSU';
  }
  return 'BrowserMock';
}

export function syncSystemBarsTheme(isLight: boolean) {
  try {
    if (window.ksu?.fullScreen) window.ksu.fullScreen(true);
    if (window.webui?.setLightStatusBars) window.webui.setLightStatusBars(isLight);
    if (window.webui?.setLightNavigationBars) window.webui.setLightNavigationBars(isLight);
  } catch (_) {}
}

export function triggerHaptic(level: 'light' | 'medium' | 'heavy' | 'success' = 'light') {
  const durationMap = { light: 9, medium: 20, heavy: 38, success: 15 };
  const ms = durationMap[level];
  try {
    if (window.webui?.vibrate) {
      window.webui.vibrate(ms);
      return;
    }
    if (typeof navigator !== 'undefined' && typeof navigator.vibrate === 'function') {
      navigator.vibrate(level === 'success' ? [10, 30, 16] : ms);
    }
  } catch (_) {}
}

/**
 * 4. 零 Shell Fork 原生文件 I/O 桥接 (优先走 ksu.readFile / $fs.readFile，不支持时无感回退)
 */
let cbSeq = 0;
export function execRootShell(command: string): Promise<ExecResult> {
  return new Promise((resolve) => {
    if (window.ksu && typeof window.ksu.exec === 'function') {
      const cbName = `__mirage_io_cb_${Date.now()}_${++cbSeq}`;
      window[cbName] = (errno: number, stdout: string, stderr: string) => {
        delete window[cbName];
        resolve({ errno, stdout: stdout || '', stderr: stderr || '' });
      };
      window.ksu.exec(command, '{}', cbName);
    } else {
      resolve(mockShellFallback(command));
    }
  });
}

export function hasZeroForkIo(): boolean {
  return Boolean(window.ksu?.readFile || window.$fs?.readFile);
}

export async function readFileZeroFork(path: string): Promise<string> {
  try {
    if (window.ksu?.readFile) {
      return window.ksu.readFile(path) || '';
    }
    if (window.$fs?.readFile) {
      return window.$fs.readFile(path) || '';
    }
  } catch (_) {}

  // 回退路径（单引号安全转义）
  const res = await execRootShell(`cat ${shellQuote(path)} 2>/dev/null`);
  return res.errno === 0 ? res.stdout : '';
}

export async function writeFileZeroFork(path: string, content: string): Promise<boolean> {
  try {
    if (window.ksu?.writeFile) {
      return Boolean(window.ksu.writeFile(path, content));
    }
    if (window.$fs?.writeFile) {
      window.$fs.writeFile(path, content);
      return true;
    }
  } catch (_) {}

  // 回退路径：24KB 原始字节分片写入 + 单引号转义，避免大载荷撞上 Linux ARG_MAX
  const qPath = shellQuote(path);
  const bytes = new TextEncoder().encode(content);
  if (bytes.length === 0) {
    const res = await execRootShell(`: > ${qPath} && chmod 600 ${qPath}`);
    return res.errno === 0;
  }

  const chunkSize = 24 * 1024;
  for (let off = 0; off < bytes.length; off += chunkSize) {
    const slice = bytes.subarray(off, Math.min(off + chunkSize, bytes.length));
    const b64 = bytesToBase64(slice);
    const redir = off === 0 ? '>' : '>>';
    const res = await execRootShell(`printf '%s' ${shellQuote(b64)} | base64 -d ${redir} ${qPath}`);
    if (res.errno !== 0) {
      await execRootShell(`rm -f ${qPath}`);
      return false;
    }
  }
  const chmodRes = await execRootShell(`chmod 600 ${qPath}`);
  return chmodRes.errno === 0;
}

export async function removeFileZeroFork(path: string): Promise<void> {
  try {
    if (window.ksu?.removeFile) {
      window.ksu.removeFile(path);
      return;
    }
    if (window.$fs?.unlink) {
      window.$fs.unlink(path);
      return;
    }
  } catch (_) {}
  await execRootShell(`rm -f ${shellQuote(path)}`);
}

/**
 * SQLite 真相源优先状态读取：
 * 1. 优先调用 Rust CLI (`mirageforge_cli state`) 直接从 mirage.db 导出完整状态（含运行态）；
 * 2. 仅在 CLI 执行失败或返回无效内容时回退读取 config.json 导出镜像。
 */
export async function fetchMirageStateCliFirst(
  cliBinPath = DEFAULT_CLI_BIN_PATH,
  fallbackConfigPath = DEFAULT_CONFIG_JSON_PATH
): Promise<MirageStateLoadResult> {
  try {
    const res = await execRootShell(`${shellQuote(cliBinPath)} state`);
    const text = (res.stdout || '').trim();
    if (res.errno === 0 && text.startsWith('{')) {
      return { raw: text, source: 'cli' };
    }
  } catch (_) {}

  try {
    const fallbackRaw = (await readFileZeroFork(fallbackConfigPath)).trim();
    if (fallbackRaw.startsWith('{')) {
      return { raw: fallbackRaw, source: 'config_json' };
    }
  } catch (_) {}

  return { raw: '', source: 'none' };
}

async function listPackagesByMode(mode: 'user' | 'all'): Promise<string[]> {
  let pkgList: string[] = [];

  if (window.ksu?.listPackages) {
    try {
      const parsed = JSON.parse(window.ksu.listPackages(mode));
      if (Array.isArray(parsed)) pkgList = parsed.filter((s) => typeof s === 'string' && s.length > 0);
    } catch (_) {}
  } else if (window.$packageManager?.getInstalledPackages) {
    try {
      const parsed = JSON.parse(window.$packageManager.getInstalledPackages(mode === 'all' ? 0 : 1, 0));
      if (Array.isArray(parsed)) pkgList = parsed.filter((s) => typeof s === 'string' && s.length > 0);
    } catch (_) {}
  }

  if (pkgList.length === 0) {
    const flag = mode === 'all' ? '' : '-3';
    const res = await execRootShell(`pm list packages ${flag}`);
    if (res.stdout) {
      pkgList = res.stdout
        .split(/\r?\n/)
        .map((s) => s.replace(/^package:/, '').trim())
        .filter(Boolean);
    }
  }

  return pkgList;
}

/**
 * 5. 零 Shell Fork 包枚举器 (100% 优先使用 KernelSU pm API: listPackages & getPackagesInfo)
 * 自动核对全量已安装包清单，防止在关闭「系统应用」过滤时将已配置系统应用误判为未安装。
 */
export async function fetchInstalledAppsZeroFork(
  includeSystem: boolean,
  configuredPkgs: string[]
): Promise<InstalledAppInfo[]> {
  const pkgList = await listPackagesByMode(includeSystem ? 'all' : 'user');
  const visibleSet = new Set(pkgList);
  const allInstalledSet = new Set(pkgList);

  const missingFromVisible = configuredPkgs.filter((pkg) => !visibleSet.has(pkg));
  if (!includeSystem && missingFromVisible.length > 0) {
    const allPkgs = await listPackagesByMode('all');
    for (const pkg of allPkgs) {
      allInstalledSet.add(pkg);
    }
  }

  const hasReliableInventory = allInstalledSet.size > 0;
  const mergedPkgs = Array.from(new Set([...configuredPkgs, ...pkgList]));
  const queryablePkgs = hasReliableInventory
    ? mergedPkgs.filter((pkg) => allInstalledSet.has(pkg))
    : mergedPkgs;

  const infoMap: Record<string, { appLabel?: string; versionName?: string }> = {};

  if (window.ksu?.getPackagesInfo && queryablePkgs.length > 0) {
    try {
      const rawInfos = JSON.parse(window.ksu.getPackagesInfo(JSON.stringify(queryablePkgs)));
      if (Array.isArray(rawInfos)) {
        for (const item of rawInfos) {
          if (item?.packageName) infoMap[item.packageName] = item;
        }
      }
    } catch (_) {}
  } else if (window.$packageManager?.getApplicationInfo) {
    for (const pkg of queryablePkgs) {
      try {
        const info = window.$packageManager.getApplicationInfo(pkg, 0, 0);
        if (info) {
          infoMap[pkg] = {
            appLabel: info.label || info.nonLocalizedLabel || pkg,
            versionName: info.versionName || '',
          };
        }
      } catch (_) {}
    }
  }

  return mergedPkgs.map((pkg) => {
    const installed = hasReliableInventory ? allInstalledSet.has(pkg) : true;
    return {
      packageName: pkg,
      appLabel: infoMap[pkg]?.appLabel || pkg,
      versionName: installed ? infoMap[pkg]?.versionName || '' : '',
      iconUrl: installed ? `ksu://icon/${pkg}` : '',
      installed,
    };
  });
}

let customToastHandler: ((msg: string) => void) | null = null;
export function registerToastHandler(fn: (msg: string) => void) {
  customToastHandler = fn;
}

export function showToast(msg: string) {
  triggerHaptic('light');
  if (customToastHandler) customToastHandler(msg);
  else if (window.ksu?.toast) window.ksu.toast(msg);
}

export const vTouchGlass: Directive<HTMLElement, 'light' | 'medium' | undefined> = {
  mounted(el, binding) {
    const updateSpot = (x: number, y: number) => {
      const rect = el.getBoundingClientRect();
      el.style.setProperty('--px', `${x - rect.left}px`);
      el.style.setProperty('--py', `${y - rect.top}px`);
      el.style.setProperty('--spot-opacity', '1');
    };
    const hideSpot = () => el.style.setProperty('--spot-opacity', '0');

    el.addEventListener('pointerdown', (e) => {
      updateSpot(e.clientX, e.clientY);
      triggerHaptic(binding.value || 'light');
    }, { passive: true });
    el.addEventListener('pointermove', (e) => updateSpot(e.clientX, e.clientY), { passive: true });
    el.addEventListener('pointerup', hideSpot, { passive: true });
    el.addEventListener('pointerleave', hideSpot, { passive: true });
    el.addEventListener('pointercancel', hideSpot, { passive: true });
  },
};

function mockShellFallback(cmd: string): ExecResult {
  if (cmd.includes('pm list packages')) {
    return {
      errno: 0,
      stderr: '',
      stdout: 'package:flar2.devcheck\n',
    };
  }
  if (cmd.includes('module.prop')) {
    return {
      errno: 0,
      stderr: '',
      stdout: 'id=mirage_forge\nname=MirageForge\nversion=v1.5.0\nversionCode=150\n',
    };
  }
  if (/\bstate\b/.test(cmd) || cmd.includes('config.json')) {
    return {
      errno: 0,
      stderr: '',
      stdout: JSON.stringify({
        version: '1.5.0',
        versionCode: 150,
        templates: {
          xiaomi_15_pro: {
            id: 'xiaomi_15_pro',
            name: 'Xiaomi 15 Pro (Snapdragon 8 Elite / 16GB LPDDR5X)',
            MODEL: '2410DPN6CC',
            BRAND: 'Xiaomi',
            MANUFACTURER: 'Xiaomi',
            DEVICE: 'haotian',
            PRODUCT: 'haotian',
            BOARD: 'sun',
            HARDWARE: 'qcom',
            BOOTLOADER: 'unknown',
            CHARACTERISTICS: '',
            SOC_MANUFACTURER: 'Qualcomm',
            SOC_MODEL: 'SM8750-AB',
            SUPPORTED_ABIS: 'arm64-v8a,armeabi-v7a,armeabi',
            BUILD_ID: 'AP3A.240905.015.A2',
            DISPLAY_ID: 'AP3A.240905.015.A2 release-keys',
            INCREMENTAL: 'OS2.0.102.0.VOBCNXM',
            BUILD_HOST: 'pangu-build-component-system',
            BUILD_USER: 'builder',
            BUILD_TIME: '1736899200000',
            RELEASE: '15',
            SDK_INT: '35',
            SECURITY_PATCH: '2025-02-01',
            FINGERPRINT: 'Xiaomi/haotian/haotian:15/AP3A.240905.015.A2/OS2.0.102.0.VOBCNXM:user/release-keys',
            GL_VENDOR: 'Qualcomm',
            GL_RENDERER: 'Adreno (TM) 830',
            GL_VERSION: 'OpenGL ES 3.2 V@0800.0',
            CPU_HARDWARE: 'Qualcomm Technologies, Inc SM8750',
            CPU_CORES: 8,
            CPU_MAX_FREQ: 4320000,
            CPU_CLUSTERS: '0-5:614400:3532800:0x001:0x51;6-7:806400:4320000:0x001:0x51',
            RAM_GB: 16,
            DDR_TYPE: 'LPDDR5X',
            DDR_VENDOR: 'SKhynix',
            SOC_ID: '618',
            SOC_MACHINE: 'SM8750',
            KERNEL_RELEASE: '6.6.30-android15-8-g94b8f12ab4c1',
            KERNEL_VERSION: '#1 SMP PREEMPT Fri Nov 15 12:00:00 UTC 2025',
            MAX_REFRESH_RATE: 120,
            CUSTOM_PROPS: 'ro.miui.ui.version.name=V816\nro.product.marketname=Xiaomi 15 Pro',
          },
        },
        appRoutes: {
          'flar2.devcheck': {
            tplId: 'xiaomi_15_pro',
            build: true,
            propMode: 'cow',
            cowProp: true,
            gl: true,
            gpuMode: 'safe',
            vfs: true,
            vfsMode: 'mount_ns',
            cpu: true,
            cpuMode: 'minimal',
            mem: true,
            vfsNodes: true,
            mountNs: true,
            probe: true,
            sdkSpoof: false,
            hdrSpoof: false,
            refreshRate: 120,
            processScope: 'smart',
          },
        },
      }),
    };
  }
  return { errno: 0, stdout: '[]', stderr: '' };
}
