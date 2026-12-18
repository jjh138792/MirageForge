// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

import { reactive } from 'vue';
import { syncSystemBarsTheme, triggerHaptic } from '../bridge/ksu-io';
import { setRefractionIntensity } from '../utils/lensEngine';
import {
  sanitizePropMode,
  sanitizeVfsMode,
  type AccentTheme,
  type AppSettings,
  type DockStyle,
  type PropSpoofMode,
  type RefractionLevel,
  type ThemeMode,
  type VfsSpoofMode,
} from './types';

function readStr<T extends string>(key: string, valid: readonly T[], def: T): T {
  if (typeof localStorage === 'undefined') return def;
  const v = localStorage.getItem(key) as T | null;
  return v && valid.includes(v) ? v : def;
}

function readBool(key: string, def: boolean): boolean {
  if (typeof localStorage === 'undefined') return def;
  const v = localStorage.getItem(key);
  if (v === null) return def;
  return v === '1' || v === 'true';
}

function readInitialPropMode(): PropSpoofMode {
  if (typeof localStorage === 'undefined') return 'cow';
  const saved = localStorage.getItem('mirage_default_prop_mode');
  if (saved) return sanitizePropMode(saved);
  // v1.5.0 默认纯 COW（0 属性 Hook）
  return 'cow';
}

function readInitialVfsMode(): VfsSpoofMode {
  if (typeof localStorage === 'undefined') return 'mount_ns';
  const saved = localStorage.getItem('mirage_default_vfs_mode');
  if (saved) return sanitizeVfsMode(saved);
  // v1.5.0 默认 MountNS（零静默回退 PLT）
  return 'mount_ns';
}

const initPropMode = readInitialPropMode();
const initVfsMode = readInitialVfsMode();

export const settingsStore = reactive<AppSettings & { resolvedTheme: 'light' | 'dark' }>({
  themeMode: readStr('mirage_theme', ['auto', 'light', 'dark'] as const, 'auto'),
  resolvedTheme: 'dark',
  accentColor: readStr('mirage_accent', ['violet', 'cyan', 'emerald', 'rose', 'amber'] as const, 'violet'),
  dockStyle: readStr('mirage_dock_style', ['floating', 'docked'] as const, 'floating'),
  refractionLevel: readStr('mirage_refraction', ['standard', 'vivid', 'off'] as const, 'standard'),
  defaultPropMode: initPropMode,
  defaultVfsMode: initVfsMode,
  defaultMountNs: initVfsMode === 'mount_ns',
  defaultCowProp: initPropMode === 'cow',
  autoRestartOnSave: readBool('mirage_auto_restart', false),
});

export function applyThemeMode(mode?: ThemeMode) {
  if (mode) {
    settingsStore.themeMode = mode;
    localStorage.setItem('mirage_theme', mode);
  }
  const sysLight =
    typeof window !== 'undefined' &&
    window.matchMedia &&
    window.matchMedia('(prefers-color-scheme: light)').matches;

  const target: 'light' | 'dark' =
    settingsStore.themeMode === 'auto'
      ? sysLight
        ? 'light'
        : 'dark'
      : settingsStore.themeMode;

  settingsStore.resolvedTheme = target;
  if (typeof document !== 'undefined') {
    document.documentElement.setAttribute('data-theme', target);
    const metaTheme = document.querySelector('meta[name="theme-color"]');
    if (metaTheme) {
      metaTheme.setAttribute('content', target === 'light' ? '#eef2ff' : '#060913');
    }
  }
  syncSystemBarsTheme(target === 'light');
}

export function setAccentColor(accent: AccentTheme) {
  settingsStore.accentColor = accent;
  localStorage.setItem('mirage_accent', accent);
  if (typeof document !== 'undefined') {
    document.documentElement.setAttribute('data-accent', accent);
  }
  triggerHaptic('light');
}

export function setDockStyle(style: DockStyle) {
  settingsStore.dockStyle = style;
  localStorage.setItem('mirage_dock_style', style);
  triggerHaptic('medium');
}

export function setRefractionLevel(level: RefractionLevel) {
  settingsStore.refractionLevel = level;
  localStorage.setItem('mirage_refraction', level);
  if (typeof document !== 'undefined') {
    document.documentElement.setAttribute('data-refraction', level);
  }
  setRefractionIntensity(level);
  triggerHaptic('light');
}

export function setDefaultPropMode(mode: PropSpoofMode) {
  const clean = sanitizePropMode(mode);
  settingsStore.defaultPropMode = clean;
  settingsStore.defaultCowProp = clean === 'cow';
  localStorage.setItem('mirage_default_prop_mode', clean);
  localStorage.setItem('mirage_default_cow_prop', clean === 'cow' ? '1' : '0');
  triggerHaptic('light');
}

export function setDefaultVfsMode(mode: VfsSpoofMode) {
  const clean = sanitizeVfsMode(mode);
  settingsStore.defaultVfsMode = clean;
  settingsStore.defaultMountNs = clean === 'mount_ns';
  localStorage.setItem('mirage_default_vfs_mode', clean);
  localStorage.setItem('mirage_default_mount_ns', clean === 'mount_ns' ? '1' : '0');
  triggerHaptic('light');
}

export function setEngineSetting(
  key: 'defaultMountNs' | 'defaultCowProp' | 'autoRestartOnSave',
  val: boolean
) {
  if (key === 'defaultCowProp') {
    setDefaultPropMode(val ? 'cow' : 'hook');
    return;
  }
  if (key === 'defaultMountNs') {
    setDefaultVfsMode(val ? 'mount_ns' : 'plt');
    return;
  }
  settingsStore[key] = val;
  localStorage.setItem('mirage_auto_restart', val ? '1' : '0');
  triggerHaptic('light');
}

export function cycleThemeMode(): ThemeMode {
  const order: ThemeMode[] = ['auto', 'light', 'dark'];
  const next = order[(order.indexOf(settingsStore.themeMode) + 1) % order.length];
  triggerHaptic('medium');
  applyThemeMode(next);
  return next;
}

export function applyAllVisualSettings() {
  applyThemeMode();
  if (typeof document !== 'undefined') {
    document.documentElement.setAttribute('data-accent', settingsStore.accentColor);
    document.documentElement.setAttribute('data-refraction', settingsStore.refractionLevel);
  }
  setRefractionIntensity(settingsStore.refractionLevel);
}

if (typeof window !== 'undefined' && window.matchMedia) {
  window.matchMedia('(prefers-color-scheme: light)').addEventListener('change', () => {
    if (settingsStore.themeMode === 'auto') applyThemeMode();
  });
}
