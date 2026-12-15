// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

import { ref, computed } from 'vue';
import { baseMessages } from './modules/base';
import { commonMessages } from './modules/common';
import { storeMessages } from './modules/store';
import { templatesMessages } from './modules/templates';
import { appsMessages } from './modules/apps';
import { settingsMessages } from './modules/settings';
import { diagnosticsMessages } from './modules/diagnostics';

export type LocaleCode = 'zh-CN' | 'zh-TW' | 'en-US';

type MessageTree = Record<string, any>;
type LocaleBundle = Record<LocaleCode, MessageTree>;

function isPlainObject(v: unknown): v is MessageTree {
  return Boolean(v) && typeof v === 'object' && !Array.isArray(v);
}

function deepMerge(target: MessageTree, source: MessageTree): MessageTree {
  const out: MessageTree = { ...target };
  for (const [k, v] of Object.entries(source)) {
    if (isPlainObject(v) && isPlainObject(out[k])) {
      out[k] = deepMerge(out[k], v);
    } else {
      out[k] = v;
    }
  }
  return out;
}

function mergeLocaleBundles(...bundles: readonly LocaleBundle[]): LocaleBundle {
  const merged: LocaleBundle = {
    'zh-CN': {},
    'zh-TW': {},
    'en-US': {},
  };
  for (const bundle of bundles) {
    merged['zh-CN'] = deepMerge(merged['zh-CN'], bundle['zh-CN']);
    merged['zh-TW'] = deepMerge(merged['zh-TW'], bundle['zh-TW']);
    merged['en-US'] = deepMerge(merged['en-US'], bundle['en-US']);
  }
  return merged;
}

const messages: LocaleBundle = mergeLocaleBundles(
  baseMessages,
  commonMessages,
  storeMessages,
  templatesMessages,
  appsMessages,
  settingsMessages,
  diagnosticsMessages
);

const savedLocale = (
  typeof localStorage !== 'undefined'
    ? (localStorage.getItem('mirage_locale') as LocaleCode | null)
    : null
) || 'zh-CN';

export const currentLocale = ref<LocaleCode>(
  messages[savedLocale] ? savedLocale : 'zh-CN'
);

export function setLocale(code: LocaleCode) {
  if (!messages[code]) return;
  currentLocale.value = code;
  if (typeof localStorage !== 'undefined') {
    localStorage.setItem('mirage_locale', code);
  }
}

export function cycleLocale(): LocaleCode {
  const order: LocaleCode[] = ['zh-CN', 'zh-TW', 'en-US'];
  const next = order[(order.indexOf(currentLocale.value) + 1) % order.length];
  setLocale(next);
  return next;
}

function resolveKey(dict: MessageTree, path: string, params?: Record<string, string | number>): string {
  const keys = path.split('.');
  let cur: any = dict;
  for (const k of keys) cur = cur?.[k];
  if (typeof cur !== 'string') return path;
  if (!params) return cur;
  return cur.replace(/\{(\w+)\}/g, (_, k) => String(params[k] ?? ''));
}

export function translate(path: string, params?: Record<string, string | number>): string {
  return resolveKey(messages[currentLocale.value], path, params);
}

export function useI18n() {
  const dict = computed(() => messages[currentLocale.value]);
  function t(path: string, params?: Record<string, string | number>): string {
    return resolveKey(dict.value, path, params);
  }
  return { locale: currentLocale, t, setLocale, cycleLocale };
}
