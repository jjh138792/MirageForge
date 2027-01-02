// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

import {
  hasAnyFileDomain,
  hasAnyPropDomain,
  isAppOverridesEmpty,
  normalizeAppOverrides,
  sanitizeCpuMode,
  sanitizeGpuMode,
  sanitizeProcessRules,
  sanitizeProcessScope,
  sanitizePropMode,
  sanitizeRefreshRate,
  sanitizeVfsMode,
  type AppRoute,
  type DeviceTemplate,
  type TemplateMeta,
  type VfsSpoofMode,
} from './types';

export function encodeBase64Std(text: string): string {
  const bytes = new TextEncoder().encode(text);
  let bin = '';
  const chunk = 0x8000;
  for (let i = 0; i < bytes.length; i += chunk) {
    bin += String.fromCharCode(...bytes.subarray(i, i + chunk));
  }
  return btoa(bin);
}

export function encodeBase64Url(text: string): string {
  return encodeBase64Std(text)
    .replace(/\+/g, '-')
    .replace(/\//g, '_')
    .replace(/=+$/, '');
}

function cleanStr(v: unknown): string {
  return typeof v === 'string' ? v : v === undefined || v === null ? '' : String(v);
}

function cleanInt(v: unknown): number {
  const n = Number(v);
  return Number.isFinite(n) && n > 0 ? Math.trunc(n) : 0;
}

function cleanTemplateMeta(raw?: Partial<TemplateMeta> | null): TemplateMeta | undefined {
  if (!raw || typeof raw !== 'object') return undefined;
  const out: TemplateMeta = {};
  const source = cleanStr(raw.source).trim();
  const category = cleanStr(raw.category).trim();
  const author = cleanStr(raw.author).trim();
  const version = cleanStr(raw.version).trim();
  const versionCode = cleanInt(raw.version_code);
  const description = cleanStr(raw.description).trim();
  const upstreamKey = cleanStr(raw.upstream_key).trim();
  if (source) out.source = source;
  if (category) out.category = category;
  if (author) out.author = author;
  if (version) out.version = version;
  if (versionCode > 0) out.version_code = versionCode;
  if (description) out.description = description;
  if (upstreamKey) out.upstream_key = upstreamKey;
  return Object.keys(out).length > 0 ? out : undefined;
}

/**
 * 零侵入模板字段归一化：
 * 仅保证字段类型完整（缺失项归为 "" 或 0），不静默填充默认值。
 */
export function normalizeTemplateFields(raw: Partial<DeviceTemplate>): DeviceTemplate {
  const meta = cleanTemplateMeta(raw._meta);
  const tpl: DeviceTemplate = {
    id: cleanStr(raw.id),
    name: cleanStr(raw.name),
    MODEL: cleanStr(raw.MODEL),
    BRAND: cleanStr(raw.BRAND),
    MANUFACTURER: cleanStr(raw.MANUFACTURER),
    DEVICE: cleanStr(raw.DEVICE),
    PRODUCT: cleanStr(raw.PRODUCT),
    BOARD: cleanStr(raw.BOARD),
    HARDWARE: cleanStr(raw.HARDWARE),
    BOOTLOADER: cleanStr(raw.BOOTLOADER),
    CHARACTERISTICS: cleanStr(raw.CHARACTERISTICS),
    BRAND_FOR_ATTESTATION: cleanStr(raw.BRAND_FOR_ATTESTATION),
    MANUFACTURER_FOR_ATTESTATION: cleanStr(raw.MANUFACTURER_FOR_ATTESTATION),
    MODEL_FOR_ATTESTATION: cleanStr(raw.MODEL_FOR_ATTESTATION),
    DEVICE_FOR_ATTESTATION: cleanStr(raw.DEVICE_FOR_ATTESTATION),
    PRODUCT_FOR_ATTESTATION: cleanStr(raw.PRODUCT_FOR_ATTESTATION),
    SOC_MANUFACTURER: cleanStr(raw.SOC_MANUFACTURER),
    SOC_MODEL: cleanStr(raw.SOC_MODEL),
    SUPPORTED_ABIS: cleanStr(raw.SUPPORTED_ABIS),
    BUILD_ID: cleanStr(raw.BUILD_ID),
    DISPLAY_ID: cleanStr(raw.DISPLAY_ID),
    INCREMENTAL: cleanStr(raw.INCREMENTAL),
    BUILD_HOST: cleanStr(raw.BUILD_HOST),
    BUILD_USER: cleanStr(raw.BUILD_USER),
    BUILD_TIME: cleanStr(raw.BUILD_TIME),
    RELEASE: cleanStr(raw.RELEASE),
    SDK_INT: cleanStr(raw.SDK_INT),
    SECURITY_PATCH: cleanStr(raw.SECURITY_PATCH),
    FINGERPRINT: cleanStr(raw.FINGERPRINT),
    GL_VENDOR: cleanStr(raw.GL_VENDOR),
    GL_RENDERER: cleanStr(raw.GL_RENDERER),
    GL_VERSION: cleanStr(raw.GL_VERSION),
    VK_DEVICE_NAME: cleanStr(raw.VK_DEVICE_NAME),
    VK_VENDOR_ID: cleanStr(raw.VK_VENDOR_ID),
    VK_DEVICE_ID: cleanStr(raw.VK_DEVICE_ID),
    VK_API_VERSION: cleanStr(raw.VK_API_VERSION),
    VK_DRIVER_VERSION: cleanStr(raw.VK_DRIVER_VERSION),
    VK_DRIVER_NAME: cleanStr(raw.VK_DRIVER_NAME),
    VK_DRIVER_INFO: cleanStr(raw.VK_DRIVER_INFO),
    OCL_DEVICE_NAME: cleanStr(raw.OCL_DEVICE_NAME),
    OCL_VENDOR: cleanStr(raw.OCL_VENDOR),
    OCL_PLATFORM_NAME: cleanStr(raw.OCL_PLATFORM_NAME),
    OCL_VERSION: cleanStr(raw.OCL_VERSION),
    OCL_DRIVER_VERSION: cleanStr(raw.OCL_DRIVER_VERSION),
    OCL_VENDOR_ID: cleanStr(raw.OCL_VENDOR_ID),
    OCL_COMPUTE_UNITS: cleanInt(raw.OCL_COMPUTE_UNITS),
    OCL_MAX_CLOCK_MHZ: cleanInt(raw.OCL_MAX_CLOCK_MHZ),
    MAX_REFRESH_RATE: sanitizeRefreshRate(raw.MAX_REFRESH_RATE),
    CPU_HARDWARE: cleanStr(raw.CPU_HARDWARE),
    CPU_CORES: cleanInt(raw.CPU_CORES),
    CPU_MAX_FREQ: cleanInt(raw.CPU_MAX_FREQ),
    CPU_CLUSTERS: cleanStr(raw.CPU_CLUSTERS),
    RAM_GB: cleanInt(raw.RAM_GB),
    DDR_TYPE: cleanStr(raw.DDR_TYPE),
    DDR_VENDOR: cleanStr(raw.DDR_VENDOR),
    SOC_ID: cleanStr(raw.SOC_ID),
    SOC_MACHINE: cleanStr(raw.SOC_MACHINE),
    KERNEL_RELEASE: cleanStr(raw.KERNEL_RELEASE),
    KERNEL_VERSION: cleanStr(raw.KERNEL_VERSION),
    CUSTOM_PROPS: cleanStr(raw.CUSTOM_PROPS),
  };
  if (meta) {
    tpl._meta = meta;
  }
  return tpl;
}

/** 兼容旧导出名 */
export const normalizeTemplateVulkanFields = normalizeTemplateFields;

export function normalizeAppRoute(raw: Partial<AppRoute> & { tplId: string }): AppRoute {
  const build = raw.build !== false;
  const gl = Boolean(raw.gl);
  const legacyVfs = Boolean(raw.vfs);
  const cpu = typeof raw.cpu === 'boolean' ? raw.cpu : legacyVfs;
  const mem = typeof raw.mem === 'boolean' ? raw.mem : legacyVfs;
  const legacyVfsNodes = typeof raw.vfsNodes === 'boolean' ? raw.vfsNodes : legacyVfs;

  const anyProp = build || cpu || mem;
  const anyFile = cpu || mem;

  const propMode = raw.propMode
    ? sanitizePropMode(raw.propMode)
    : raw.cowProp
    ? 'cow'
    : 'cow';

  let vfsMode: VfsSpoofMode;
  if (raw.vfsMode && String(raw.vfsMode).trim().length > 0) {
    vfsMode = sanitizeVfsMode(raw.vfsMode);
  } else if (cpu || mem || legacyVfsNodes) {
    vfsMode = raw.mountNs ? 'mount_ns' : 'plt';
  } else {
    vfsMode = 'off';
  }
  if (!anyFile) {
    vfsMode = 'off';
  }

  const vfs = anyFile && vfsMode !== 'off';
  const gpuMode = gl ? sanitizeGpuMode(raw.gpuMode) : 'safe';
  const cpuMode = cpu ? sanitizeCpuMode(raw.cpuMode) : 'minimal';
  const processScope = sanitizeProcessScope(raw.processScope);
  const processRules = sanitizeProcessRules(raw.processRules);
  const overrides = normalizeAppOverrides(raw.overrides);

  const out: AppRoute = {
    tplId: String(raw.tplId),
    build,
    propMode,
    cowProp: anyProp && propMode === 'cow',
    gl,
    gpuMode,
    vfs,
    vfsMode,
    cpu,
    cpuMode,
    mem,
    vfsNodes: vfs,
    probe: Boolean(raw.probe),
    sdkSpoof: Boolean(raw.sdkSpoof) && build,
    hdrSpoof: Boolean(raw.hdrSpoof) && (build || gl),
    refreshRate: build || gl ? sanitizeRefreshRate(raw.refreshRate) : 0,
    mountNs: vfs && vfsMode === 'mount_ns',
    processScope,
  };
  if (processRules.length > 0) {
    out.processRules = processRules;
  }
  if (!isAppOverridesEmpty(overrides)) {
    out.overrides = overrides;
  }
  return out;
}

export function isRouteAnyEnabled(r: AppRoute): boolean {
  return Boolean(r.build || r.gl || r.cpu || r.mem || r.probe);
}

function parseFingerprintTypeTags(fp: string): [string, string] | null {
  const trimmed = fp.trim();
  const colonPos = trimmed.lastIndexOf(':');
  if (colonPos < 0) return null;
  const tail = trimmed.slice(colonPos + 1);
  const slash = tail.indexOf('/');
  if (slash <= 0) return null;
  const bt = tail.slice(0, slash).trim();
  const tg = tail.slice(slash + 1).trim();
  return bt && tg ? [bt, tg] : null;
}

function isValidPropKey(k: string): boolean {
  if (!k || k.length > 128 || k.startsWith('.') || k.endsWith('.') || k.includes('..')) {
    return false;
  }
  return /^[a-zA-Z0-9._-]+$/.test(k);
}

function isSdkSensitiveProp(k: string): boolean {
  return (
    k.includes('build.version.sdk') ||
    k.includes('build.version.release') ||
    k.includes('first_api_level') ||
    k.includes('preview_sdk') ||
    k.includes('version.codename')
  );
}

/**
 * 与 Rust cli/src/compiler.rs 保持 1:1 对齐的编译预览函数（Schema v2）
 */
export function compileModularConfInTs(rawTpl: DeviceTemplate, rawRoute: AppRoute): string {
  const tpl = normalizeTemplateFields(rawTpl);
  const route = normalizeAppRoute(rawRoute);
  const lines: string[] = [];
  const push = (k: string, v: string | number | undefined) => {
    const kt = k.trim();
    const vt = v === undefined ? '' : String(v).trim();
    if (kt && vt.length > 0) {
      lines.push(`${kt}=${vt}`);
    }
  };

  const anyProp = hasAnyPropDomain(route);
  const anyFile = hasAnyFileDomain(route);
  const propMode = anyProp ? route.propMode : 'off';
  const vfsMode: VfsSpoofMode = anyFile ? route.vfsMode : 'off';
  const vfsActive = anyFile && vfsMode !== 'off';
  const mountNsActive = vfsActive && vfsMode === 'mount_ns';
  const gpuMode = route.gl ? route.gpuMode : 'safe';
  const cpuMode = route.cpu ? route.cpuMode : 'minimal';
  const effectiveFps = sanitizeRefreshRate(route.refreshRate);
  const enableHdr = (route.build || route.gl) && route.hdrSpoof;
  const effectiveSdkSpoof = route.build && route.sdkSpoof;

  push('META:CONF_SCHEMA', '2');
  push('META:ENABLE_BUILD', route.build ? '1' : '0');
  push('META:ENABLE_PROP', anyProp ? '1' : '0');
  push('META:PROP_MODE', propMode);
  push('META:ENABLE_COW_PROP', anyProp && propMode === 'cow' ? '1' : '0');
  push('META:ENABLE_GL', route.gl ? '1' : '0');
  if (route.gl) push('META:GPU_MODE', gpuMode);
  push('META:ENABLE_HDR', enableHdr ? '1' : '0');
  push('META:ENABLE_CPU', route.cpu ? '1' : '0');
  if (route.cpu) push('META:CPU_MODE', cpuMode);
  push('META:ENABLE_MEM', route.mem ? '1' : '0');
  push('META:VFS_MODE', vfsMode);
  push('META:ENABLE_VFS', vfsActive ? '1' : '0');
  push('META:ENABLE_VFS_NODES', vfsActive ? '1' : '0');
  push('META:ENABLE_MOUNT_NS', mountNsActive ? '1' : '0');
  push('META:ENABLE_PROBE', route.probe ? '1' : '0');
  push('META:FORCE_SPOOF_SDK', effectiveSdkSpoof ? '1' : '0');
  push('META:PROCESS_SCOPE', route.processScope);
  if (route.processScope === 'custom' && route.processRules) {
    push('META:PROCESS_RULES', route.processRules);
  }
  if ((route.build || route.gl) && effectiveFps >= 90) {
    push('META:REFRESH_RATE', effectiveFps);
  }

  if (route.gl) {
    push('GLES:VENDOR', tpl.GL_VENDOR);
    push('GLES:RENDERER', tpl.GL_RENDERER);
    push('GLES:VERSION', tpl.GL_VERSION);
    if (effectiveFps >= 90) push('GLES:REFRESH_RATE', effectiveFps);

    push('VULKAN:DEVICE_NAME', tpl.VK_DEVICE_NAME);
    push('VULKAN:VENDOR_ID', tpl.VK_VENDOR_ID);
    push('VULKAN:DEVICE_ID', tpl.VK_DEVICE_ID);
    push('VULKAN:API_VERSION', tpl.VK_API_VERSION);
    push('VULKAN:DRIVER_VERSION', tpl.VK_DRIVER_VERSION);
    push('VULKAN:DRIVER_NAME', tpl.VK_DRIVER_NAME);
    push('VULKAN:DRIVER_INFO', tpl.VK_DRIVER_INFO);

    push('OPENCL:DEVICE_NAME', tpl.OCL_DEVICE_NAME);
    push('OPENCL:VENDOR', tpl.OCL_VENDOR);
    push('OPENCL:PLATFORM_NAME', tpl.OCL_PLATFORM_NAME);
    push('OPENCL:VERSION', tpl.OCL_VERSION);
    push('OPENCL:DRIVER_VERSION', tpl.OCL_DRIVER_VERSION);
    push('OPENCL:VENDOR_ID', tpl.OCL_VENDOR_ID);
    if (tpl.OCL_COMPUTE_UNITS > 0) push('OPENCL:COMPUTE_UNITS', tpl.OCL_COMPUTE_UNITS);
    if (tpl.OCL_MAX_CLOCK_MHZ > 0) push('OPENCL:MAX_CLOCK_MHZ', tpl.OCL_MAX_CLOCK_MHZ);
  }

  const ramGb = route.overrides?.ramGb && route.overrides.ramGb > 0 ? route.overrides.ramGb : tpl.RAM_GB;
  const cpuCores = route.overrides?.cpuCores && route.overrides.cpuCores > 0 ? route.overrides.cpuCores : tpl.CPU_CORES;

  if (vfsActive && route.cpu) {
    push('VFS:CPU_HARDWARE', tpl.CPU_HARDWARE);
    if (cpuCores > 0) push('VFS:CPU_CORES', cpuCores);
    if (tpl.CPU_MAX_FREQ > 0) push('VFS:CPU_MAX_FREQ', tpl.CPU_MAX_FREQ);
    push('VFS:CPU_CLUSTERS', tpl.CPU_CLUSTERS);
    push('VFS:SOC_ID', tpl.SOC_ID);
    push('VFS:SOC_MACHINE', tpl.SOC_MACHINE);
  }

  if (vfsActive && route.mem) {
    if (ramGb > 0) push('VFS:RAM_GB', ramGb);
    push('VFS:DDR_TYPE', tpl.DDR_TYPE);
    push('VFS:DDR_VENDOR', tpl.DDR_VENDOR);
    push('VFS:KERNEL_RELEASE', tpl.KERNEL_RELEASE);
    push('VFS:KERNEL_VERSION', tpl.KERNEL_VERSION);
  }

  const explicitCustomKeys = new Set<string>();
  const explicitCustomLines: string[] = [];
  const collectCustomBlock = (block?: string) => {
    if (!block) return;
    for (const raw of block.split(/\r?\n/)) {
      const tr = raw.trim();
      if (!tr || tr.startsWith('#')) continue;
      const eq = tr.indexOf('=');
      if (eq > 0) {
        const k = tr.slice(0, eq).trim();
        const v = tr.slice(eq + 1).trim();
        if (!isValidPropKey(k)) continue;
        if (!effectiveSdkSpoof && isSdkSensitiveProp(k)) continue;
        explicitCustomKeys.add(k);
        if (v === '' || v === '__EMPTY__') {
          explicitCustomLines.push(`PROP_CUSTOM_EMPTY:${k}=1`);
        } else {
          explicitCustomLines.push(`PROP_CUSTOM:${k}=${v}`);
        }
      }
    }
  };
  if (route.build) collectCustomBlock(tpl.CUSTOM_PROPS);
  if (anyProp) collectCustomBlock(route.overrides?.customProps);

  const pushProp = (k: string, v: string | number | undefined, patchOnly: boolean) => {
    const kt = k.trim();
    const vt = v === undefined ? '' : String(v).trim();
    if (!isValidPropKey(kt) || vt.length === 0 || explicitCustomKeys.has(kt)) return;
    lines.push(patchOnly ? `PROP_PATCH:${kt}=${vt}` : `PROP:${kt}=${vt}`);
  };

  if (route.build) {
    push('BUILD:MODEL', tpl.MODEL);
    push('BUILD:BRAND', tpl.BRAND);
    push('BUILD:MANUFACTURER', tpl.MANUFACTURER);
    push('BUILD:DEVICE', tpl.DEVICE);
    push('BUILD:PRODUCT', tpl.PRODUCT);
    push('BUILD:HARDWARE', tpl.HARDWARE);
    push('BUILD:BOARD', tpl.BOARD);
    push('BUILD:BOOTLOADER', tpl.BOOTLOADER);
    push('BUILD:ID', tpl.BUILD_ID);
    push('BUILD:DISPLAY', tpl.DISPLAY_ID);
    push('BUILD:HOST', tpl.BUILD_HOST);
    push('BUILD:USER', tpl.BUILD_USER);
    push('BUILD:FINGERPRINT', tpl.FINGERPRINT);

    push('BUILD:BRAND_FOR_ATTESTATION', tpl.BRAND_FOR_ATTESTATION);
    push('BUILD:MANUFACTURER_FOR_ATTESTATION', tpl.MANUFACTURER_FOR_ATTESTATION);
    push('BUILD:MODEL_FOR_ATTESTATION', tpl.MODEL_FOR_ATTESTATION);
    push('BUILD:DEVICE_FOR_ATTESTATION', tpl.DEVICE_FOR_ATTESTATION);
    push('BUILD:PRODUCT_FOR_ATTESTATION', tpl.PRODUCT_FOR_ATTESTATION);

    const fpPair = parseFingerprintTypeTags(tpl.FINGERPRINT);
    if (fpPair) {
      push('BUILD:TYPE', fpPair[0]);
      push('BUILD:TAGS', fpPair[1]);
      pushProp('ro.build.type', fpPair[0], false);
      pushProp('ro.build.tags', fpPair[1], false);
    }

    const btMs = parseInt(tpl.BUILD_TIME.trim(), 10);
    if (Number.isFinite(btMs) && btMs > 0) {
      push('BUILD:TIME', btMs);
      pushProp('ro.build.date.utc', Math.floor(btMs / 1000), false);
    }

    const abiList = tpl.SUPPORTED_ABIS.split(',').map((s) => s.trim()).filter(Boolean);
    if (abiList.length > 0) {
      const joined = abiList.join(',');
      const a64 = abiList.filter((a) => a.includes('64'));
      const a32 = abiList.filter((a) => !a.includes('64'));
      push('BUILD:SUPPORTED_ABIS', joined);
      pushProp('ro.product.cpu.abi', abiList[0], false);
      pushProp('ro.product.cpu.abilist', joined, false);
      if (a64.length > 0) {
        push('BUILD:SUPPORTED_64_BIT_ABIS', a64.join(','));
        pushProp('ro.product.cpu.abilist64', a64.join(','), false);
      }
      if (a32.length > 0) {
        push('BUILD:SUPPORTED_32_BIT_ABIS', a32.join(','));
        pushProp('ro.product.cpu.abilist32', a32.join(','), false);
      }
    }

    push('VERSION:INCREMENTAL', tpl.INCREMENTAL);
    push('VERSION:SECURITY_PATCH', tpl.SECURITY_PATCH);
    if (effectiveSdkSpoof) {
      push('VERSION:SDK_INT', tpl.SDK_INT);
      push('VERSION:RELEASE', tpl.RELEASE);
    }

    for (const part of ['', 'system.', 'vendor.', 'odm.', 'product.', 'system_ext.']) {
      const isPartition = part.length > 0;
      pushProp(`ro.product.${part}model`, tpl.MODEL, isPartition);
      pushProp(`ro.product.${part}brand`, tpl.BRAND, isPartition);
      pushProp(`ro.product.${part}manufacturer`, tpl.MANUFACTURER, isPartition);
      pushProp(`ro.product.${part}device`, tpl.DEVICE, isPartition);
      pushProp(`ro.product.${part}name`, tpl.PRODUCT, isPartition);
      pushProp(`ro.${part}build.id`, tpl.BUILD_ID, isPartition);
      pushProp(`ro.${part}build.display.id`, tpl.DISPLAY_ID, isPartition);
      pushProp(`ro.${part}build.version.incremental`, tpl.INCREMENTAL, isPartition);
      pushProp(`ro.${part}build.fingerprint`, tpl.FINGERPRINT, isPartition);
    }
    for (const part of ['', 'vendor.', 'odm.']) {
      const isPartition = part.length > 0;
      pushProp(`ro.product.${part}brand_for_attestation`, tpl.BRAND_FOR_ATTESTATION, isPartition);
      pushProp(
        `ro.product.${part}manufacturer_for_attestation`,
        tpl.MANUFACTURER_FOR_ATTESTATION,
        isPartition
      );
      pushProp(`ro.product.${part}model_for_attestation`, tpl.MODEL_FOR_ATTESTATION, isPartition);
      pushProp(`ro.product.${part}device_for_attestation`, tpl.DEVICE_FOR_ATTESTATION, isPartition);
      pushProp(`ro.product.${part}name_for_attestation`, tpl.PRODUCT_FOR_ATTESTATION, isPartition);
    }
    pushProp('ro.product.build.id', tpl.BUILD_ID, true);
    pushProp('ro.product.build.fingerprint', tpl.FINGERPRINT, true);
    pushProp('ro.product.build.version.incremental', tpl.INCREMENTAL, true);
    pushProp('ro.build.product', tpl.DEVICE, true);
    pushProp('ro.product.board', tpl.BOARD, false);
    pushProp('ro.board.platform', tpl.BOARD, false);
    pushProp('ro.hardware', tpl.HARDWARE, false);
    pushProp('ro.boot.hardware', tpl.HARDWARE, true);
    pushProp('ro.bootloader', tpl.BOOTLOADER, false);
    pushProp('ro.boot.bootloader', tpl.BOOTLOADER, true);
    pushProp('ro.build.characteristics', tpl.CHARACTERISTICS, false);
    pushProp('ro.build.host', tpl.BUILD_HOST, false);
    pushProp('ro.build.user', tpl.BUILD_USER, false);
    pushProp('ro.build.version.security_patch', tpl.SECURITY_PATCH, false);
    pushProp('ro.vendor.build.security_patch', tpl.SECURITY_PATCH, true);

    if (effectiveSdkSpoof) {
      for (const part of ['', 'system.', 'vendor.', 'odm.', 'product.', 'system_ext.']) {
        const isPartition = part.length > 0;
        pushProp(`ro.${part}build.version.release`, tpl.RELEASE, isPartition);
        pushProp(`ro.${part}build.version.sdk`, tpl.SDK_INT, isPartition);
      }
    }
  }

  if (route.cpu) {
    push('BUILD:SOC_MANUFACTURER', tpl.SOC_MANUFACTURER);
    push('BUILD:SOC_MODEL', tpl.SOC_MODEL);
    pushProp('ro.soc.manufacturer', tpl.SOC_MANUFACTURER, false);
    pushProp('ro.soc.model', tpl.SOC_MODEL, false);
  }

  if (route.mem) {
    const ddrType = tpl.DDR_TYPE.trim();
    const ddrVendor = tpl.DDR_VENDOR.trim();
    if (ramGb > 0) {
      const ramStr = `${ramGb}GB`;
      pushProp('ro.boot.ddr_size', ramStr, true);
      pushProp('ro.boot.ramsize', ramStr, true);
      pushProp('ro.boot.memsize', ramStr, true);
      pushProp('ro.vendor.hw.ram', ramStr, true);
      pushProp('ro.product.ram', ramStr, true);
      pushProp('ro.config.ram_size', ramGb * 1024, true);
      pushProp('ro.sys.ram_size', ramStr, true);
      pushProp('persist.sys.ram_size', ramStr, true);
      if (ddrVendor && ddrType) {
        const ddrFull = `${ramStr},${ddrVendor},${ddrType}`;
        pushProp('ro.boot.hardware.ddr', ddrFull, true);
        pushProp('ro.boot.ddr_info', ddrFull, true);
        pushProp('ro.hardware.ddr', ddrFull, true);
      }
    }
    if (ddrType) pushProp('ro.boot.ddr_type', ddrType, true);
  }

  for (const line of explicitCustomLines) {
    lines.push(line);
  }

  return lines.join('\n') + '\n';
}
