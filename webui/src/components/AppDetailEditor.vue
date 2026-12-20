<!--
SPDX-License-Identifier: GPL-3.0-only
Copyright (c) 2025-2026 jjh138792
MirageForge: https://github.com/jjh138792/MirageForge
-->

<script setup lang="ts">
import { ref, computed, watch, onUnmounted } from 'vue';
import {
  ArrowLeft,
  Zap,
  Layers,
  Gauge,
  ChevronDown,
  ChevronUp,
  ChevronRight,
  ShieldCheck,
  RotateCcw,
  Sparkles,
  SlidersHorizontal,
  Check,
  X,
  Activity,
  RefreshCw,
  AlertTriangle,
} from 'lucide-vue-next';
import LeftToggleRow from './LeftToggleRow.vue';
import LiquidSelect, { type LiquidSelectOption } from './LiquidSelect.vue';
import { useI18n } from '../i18n';
import { showToast, triggerHaptic, type InstalledAppInfo } from '../bridge/ksu-io';
import {
  mirageStore,
  settingsStore,
  normalizeAppRoute,
  isRouteAnyEnabled,
  isAppOverridesEmpty,
  normalizeAppOverrides,
  sanitizeProcessRules,
  sanitizeRefreshRate,
  hasAnyPropDomain,
  hasAnyFileDomain,
  updateAppRouteViaCli,
  refreshRuntimeStatus,
  forceStopApp,
  type AppRoute,
  type CpuSpoofMode,
  type GpuSpoofMode,
  type ProcessScope,
  type PropSpoofMode,
  type VfsSpoofMode,
} from '../store/mirageStore';

const props = defineProps<{
  app: InstalledAppInfo | null;
}>();

const emit = defineEmits<{
  (e: 'close'): void;
}>();

const { t } = useI18n();
const showAdvanced = ref(false);
const showOverrides = ref(false);
const showPropModeModal = ref(false);
const showVfsModeModal = ref(false);
const showCpuModeModal = ref(false);
const showGpuModeModal = ref(false);
const fpsPresets = [0, 90, 120, 144, 165];

// 记录用户在本应用内手动将文件引擎设为「关闭（仅改属性）」，避免再开其他域时强行弹回
const userDisabledVfs = ref(false);

const overrideRamStr = ref('');
const overrideCoresStr = ref('');
const overrideCustomProps = ref('');
const processRulesDraft = ref('');

// CPU 行双击 / 长按手势状态
let cpuLongPressTimer: ReturnType<typeof setTimeout> | null = null;
let cpuLastTapTs = 0;
let cpuPressTriggered = false;
let cpuStartX = 0;
let cpuStartY = 0;

// GPU 行双击 / 长按手势状态
let gpuLongPressTimer: ReturnType<typeof setTimeout> | null = null;
let gpuLastTapTs = 0;
let gpuPressTriggered = false;
let gpuStartX = 0;
let gpuStartY = 0;

const isUninstalled = computed(() => Boolean(props.app && props.app.installed === false));

const currentRoute = computed<AppRoute | null>(() => {
  if (!props.app) return null;
  return mirageStore.appRoutes[props.app.packageName] || null;
});

const currentRuntime = computed(() => {
  if (!props.app || isUninstalled.value) return null;
  return mirageStore.runtimeStatus[props.app.packageName] || null;
});

const selectedTplId = computed(() => currentRoute.value?.tplId || '');

const selectedTpl = computed(() =>
  selectedTplId.value ? mirageStore.templates[selectedTplId.value] || null : null
);

const hasAnyPropEnabled = computed(() => hasAnyPropDomain(currentRoute.value));
const hasAnyFileEnabled = computed(() => hasAnyFileDomain(currentRoute.value));
const hasOverrides = computed(() => !isAppOverridesEmpty(currentRoute.value?.overrides));

const templateList = computed(() => Object.values(mirageStore.templates));

const templateSelectOptions = computed<LiquidSelectOption[]>(() => [
  {
    value: '',
    label: t('apps.nativeMode'),
    muted: true,
  },
  ...templateList.value.map((tpl) => {
    const metaParts: string[] = [];
    if (tpl.MODEL) metaParts.push(tpl.MODEL);
    if (tpl.RAM_GB > 0) metaParts.push(`${tpl.RAM_GB}GB`);
    if (tpl.CPU_CORES > 0) metaParts.push(`${tpl.CPU_CORES}C`);
    return {
      value: tpl.id,
      label: tpl.name || tpl.id,
      sublabel: metaParts.length > 0 ? metaParts.join(' · ') : tpl.id,
    };
  }),
]);

const propModeOptions = computed<
  Array<{ key: PropSpoofMode; label: string; short: string; desc: string; tag: string }>
>(() => [
  {
    key: 'cow',
    label: t('apps.propModeCow'),
    short: t('appDetail.propModeCowShort'),
    desc: t('apps.propModeCowDesc'),
    tag: t('appDetail.tagZeroPropHook'),
  },
  {
    key: 'mount_ns',
    label: t('apps.propModeMountNs'),
    short: 'MountNS',
    desc: t('apps.propModeMountNsDesc'),
    tag: t('appDetail.tagZeroDirty'),
  },
  {
    key: 'hook',
    label: t('apps.propModeHook'),
    short: 'Hook',
    desc: t('apps.propModeHookDesc'),
    tag: t('appDetail.tagFallback'),
  },
]);

const vfsModeOptions = computed<
  Array<{ key: VfsSpoofMode; label: string; short: string; desc: string; tag: string }>
>(() => [
  {
    key: 'mount_ns',
    label: t('appDetail.vfsMountNsLabel'),
    short: t('appDetail.vfsModeMountNsShort'),
    desc: t('appDetail.vfsMountNsDesc'),
    tag: t('appDetail.vfsMountNsTag'),
  },
  {
    key: 'plt',
    label: t('appDetail.vfsPltLabel'),
    short: t('appDetail.vfsModePltShort'),
    desc: t('appDetail.vfsPltDesc'),
    tag: t('appDetail.vfsPltTag'),
  },
  {
    key: 'off',
    label: t('appDetail.vfsOffLabel'),
    short: t('appDetail.vfsModeOffShort'),
    desc: t('appDetail.vfsOffDesc'),
    tag: t('appDetail.vfsOffTag'),
  },
]);

const cpuModeOptions = computed<
  Array<{ key: CpuSpoofMode; label: string; short: string; desc: string; tag: string }>
>(() => [
  {
    key: 'minimal',
    label: t('appDetail.cpuMinimalLabel'),
    short: t('appDetail.cpuMinimalShort'),
    desc: t('appDetail.cpuMinimalDesc'),
    tag: t('appDetail.cpuMinimalTag'),
  },
  {
    key: 'auto',
    label: t('appDetail.cpuAutoLabel'),
    short: t('appDetail.cpuAutoShort'),
    desc: t('appDetail.cpuAutoDesc'),
    tag: t('appDetail.cpuAutoTag'),
  },
]);

const gpuModeOptions = computed<
  Array<{
    key: GpuSpoofMode;
    label: string;
    short: string;
    desc: string;
    tag: string;
  }>
>(() => [
  {
    key: 'safe',
    label: t('appDetail.gpuSafeLabel'),
    short: t('appDetail.gpuSafeShort'),
    desc: t('appDetail.gpuSafeDesc'),
    tag: t('appDetail.gpuSafeTag'),
  },
  {
    key: 'full',
    label: t('appDetail.gpuFullLabel'),
    short: t('appDetail.gpuFullShort'),
    desc: t('appDetail.gpuFullDesc'),
    tag: t('appDetail.gpuFullTag'),
  },
]);

const processScopeOptions = computed<
  Array<{
    key: ProcessScope;
    label: string;
    desc: string;
  }>
>(() => [
  {
    key: 'smart',
    label: t('appDetail.scopeSmartLabel'),
    desc: t('appDetail.scopeSmartDesc'),
  },
  {
    key: 'main_only',
    label: t('appDetail.scopeMainLabel'),
    desc: t('appDetail.scopeMainDesc'),
  },
  {
    key: 'all',
    label: t('appDetail.scopeAllLabel'),
    desc: t('appDetail.scopeAllDesc'),
  },
  {
    key: 'custom',
    label: t('appDetail.scopeCustomLabel'),
    desc: t('appDetail.scopeCustomDesc'),
  },
]);

const currentScopeDesc = computed(() => {
  const sc = currentRoute.value?.processScope || 'smart';
  return processScopeOptions.value.find((o) => o.key === sc)?.desc || '';
});

function propModeShortLabel(mode?: PropSpoofMode): string {
  if (mode === 'mount_ns') return 'MountNS';
  if (mode === 'cow') return t('appDetail.propModeCowShort');
  return 'Hook';
}

function vfsModeShortLabel(mode?: VfsSpoofMode): string {
  if (mode === 'mount_ns') return t('appDetail.vfsModeMountNsShort');
  if (mode === 'plt') return t('appDetail.vfsModePltShort');
  return t('appDetail.vfsModeOffShort');
}

function cpuModeShortLabel(mode?: CpuSpoofMode): string {
  return mode === 'auto' ? t('appDetail.cpuAutoShort') : t('appDetail.cpuMinimalShort');
}

function gpuModeShortLabel(mode?: GpuSpoofMode): string {
  return mode === 'full' ? t('appDetail.gpuFullShort') : t('appDetail.gpuSafeShort');
}

function syncDrafts() {
  const ovr = currentRoute.value?.overrides;
  overrideRamStr.value = ovr?.ramGb ? String(ovr.ramGb) : '';
  overrideCoresStr.value = ovr?.cpuCores ? String(ovr.cpuCores) : '';
  overrideCustomProps.value = ovr?.customProps || '';
  processRulesDraft.value = currentRoute.value?.processRules || '';
}

watch(
  () => props.app?.packageName,
  () => {
    const r = currentRoute.value;
    showAdvanced.value = Boolean(
      r &&
        (r.probe ||
          r.sdkSpoof ||
          r.hdrSpoof ||
          r.refreshRate >= 90 ||
          r.processScope !== 'smart')
    );
    showOverrides.value = Boolean(r && !isAppOverridesEmpty(r.overrides));
    showPropModeModal.value = false;
    showVfsModeModal.value = false;
    showCpuModeModal.value = false;
    showGpuModeModal.value = false;
    userDisabledVfs.value = Boolean(r && (r.cpu || r.mem) && r.vfsMode === 'off');
    syncDrafts();
    if (props.app && props.app.installed !== false) {
      refreshRuntimeStatus();
    }
  },
  { immediate: true }
);

watch(
  () => [currentRoute.value?.overrides, currentRoute.value?.processRules],
  () => syncDrafts(),
  { deep: true }
);

onUnmounted(() => {
  clearCpuLongPress();
  clearGpuLongPress();
});

async function handleTemplateSelect(tplId: string) {
  if (!props.app) return;
  triggerHaptic('medium');
  const pkg = props.app.packageName;

  if (!tplId) {
    userDisabledVfs.value = false;
    await updateAppRouteViaCli(pkg, null, false);
    showToast(t('appDetail.restoredNative', { label: props.app.appLabel }));
    return;
  }

  const existing = mirageStore.appRoutes[pkg];
  const nextRoute: AppRoute = existing
    ? normalizeAppRoute({ ...existing, tplId })
    : normalizeAppRoute({
        tplId,
        build: true,
        propMode: settingsStore.defaultPropMode,
        gl: false,
        gpuMode: 'safe',
        cpu: false,
        cpuMode: 'minimal',
        mem: false,
        vfsMode: 'off',
        probe: false,
        sdkSpoof: false,
        hdrSpoof: false,
        refreshRate: 0,
        processScope: 'smart',
      });

  if (!existing) {
    userDisabledVfs.value = false;
  }
  await updateAppRouteViaCli(pkg, nextRoute, false);
}

async function applyScenePreset(preset: 'stealth' | 'gaming' | 'full') {
  if (!props.app || !currentRoute.value) return;
  triggerHaptic('medium');
  const base = currentRoute.value;
  let draft: AppRoute;

  if (preset === 'stealth') {
    userDisabledVfs.value = false;
    draft = {
      ...base,
      build: true,
      propMode: 'mount_ns',
      gl: false,
      gpuMode: 'safe',
      cpu: false,
      cpuMode: 'minimal',
      mem: false,
      vfsMode: 'off',
      probe: false,
      sdkSpoof: false,
      hdrSpoof: false,
      refreshRate: 0,
    };
    showToast(t('appDetail.presetStealthApplied'));
  } else if (preset === 'gaming') {
    const targetHz = sanitizeRefreshRate(selectedTpl.value?.MAX_REFRESH_RATE || 120) || 120;
    userDisabledVfs.value = false;
    draft = {
      ...base,
      build: true,
      propMode: 'cow',
      gl: true,
      gpuMode: 'safe',
      cpu: true,
      cpuMode: 'minimal',
      mem: true,
      vfsMode: 'mount_ns',
      probe: false,
      sdkSpoof: false,
      hdrSpoof: true,
      refreshRate: targetHz,
    };
    showAdvanced.value = true;
    showToast(t('appDetail.presetGamingApplied', { hz: targetHz }));
  } else {
    const activeVfsMode: VfsSpoofMode =
      settingsStore.defaultVfsMode === 'off' ? 'mount_ns' : settingsStore.defaultVfsMode;
    userDisabledVfs.value = false;
    draft = {
      ...base,
      build: true,
      propMode: settingsStore.defaultPropMode,
      gl: true,
      gpuMode: 'full',
      cpu: true,
      cpuMode: 'auto',
      mem: true,
      vfsMode: activeVfsMode,
      probe: false,
      sdkSpoof: false,
      hdrSpoof: false,
      refreshRate: 0,
    };
    showToast(t('appDetail.presetFullApplied'));
  }

  await updateAppRouteViaCli(props.app.packageName, normalizeAppRoute(draft), false);
}

async function updateSwitch(
  field: 'build' | 'cpu' | 'gl' | 'mem' | 'hdrSpoof' | 'probe' | 'sdkSpoof',
  value: boolean
) {
  if (!props.app || !currentRoute.value) return;
  const pkg = props.app.packageName;
  const prev = currentRoute.value;
  const hadCpuOrMem = prev.cpu || prev.mem;
  const draft: AppRoute = { ...prev, [field]: value };

  if (field === 'build') {
    if (value && !hasAnyPropDomain(prev)) {
      draft.propMode = settingsStore.defaultPropMode;
    } else if (!value) {
      draft.sdkSpoof = false;
    }
  } else if (field === 'cpu' || field === 'mem') {
    if (value) {
      if (!hasAnyPropDomain(prev)) {
        draft.propMode = settingsStore.defaultPropMode;
      }
      if (!hadCpuOrMem && !userDisabledVfs.value) {
        draft.vfsMode = settingsStore.defaultVfsMode;
      }
    }
  } else if (field === 'sdkSpoof' && value) {
    draft.build = true;
  } else if (field === 'hdrSpoof' && value && !draft.build && !draft.gl) {
    draft.gl = true;
  }

  if (!hasAnyFileDomain(draft)) {
    userDisabledVfs.value = false;
  }

  const normalized = normalizeAppRoute(draft);
  if (!isRouteAnyEnabled(normalized)) {
    userDisabledVfs.value = false;
    await updateAppRouteViaCli(pkg, null, false);
    showToast(t('appDetail.allDisabledRestored'));
    return;
  }

  await updateAppRouteViaCli(pkg, normalized, false);
}

async function selectPropMode(mode: PropSpoofMode) {
  if (!props.app || !currentRoute.value) return;
  triggerHaptic('medium');
  const draft: AppRoute = {
    ...currentRoute.value,
    propMode: mode,
  };
  if (!hasAnyPropDomain(draft)) {
    draft.build = true;
  }
  showPropModeModal.value = false;
  await updateAppRouteViaCli(props.app.packageName, normalizeAppRoute(draft), false);
  showToast(t('appDetail.propModeSwitched', { mode: propModeShortLabel(mode) }));
}

async function selectVfsMode(mode: VfsSpoofMode) {
  if (!props.app || !currentRoute.value) return;
  triggerHaptic('medium');
  userDisabledVfs.value = mode === 'off';
  const draft: AppRoute = {
    ...currentRoute.value,
    vfsMode: mode,
  };
  showVfsModeModal.value = false;
  await updateAppRouteViaCli(props.app.packageName, normalizeAppRoute(draft), false);
  showToast(t('appDetail.vfsModeSwitched', { mode: vfsModeShortLabel(mode) }));
}

async function selectCpuMode(mode: CpuSpoofMode) {
  if (!props.app || !currentRoute.value) return;
  triggerHaptic('medium');
  const prev = currentRoute.value;
  const draft: AppRoute = {
    ...prev,
    cpu: true,
    cpuMode: mode,
  };
  if (!hasAnyPropDomain(prev)) {
    draft.propMode = settingsStore.defaultPropMode;
  }
  if (!(prev.cpu || prev.mem) && !userDisabledVfs.value) {
    draft.vfsMode = settingsStore.defaultVfsMode;
  }
  showCpuModeModal.value = false;
  await updateAppRouteViaCli(props.app.packageName, normalizeAppRoute(draft), false);
  showToast(t('appDetail.cpuModeSwitched', { mode: cpuModeShortLabel(mode) }));
}

async function selectGpuMode(mode: GpuSpoofMode) {
  if (!props.app || !currentRoute.value) return;
  triggerHaptic('medium');
  const draft: AppRoute = {
    ...currentRoute.value,
    gl: true,
    gpuMode: mode,
  };
  showGpuModeModal.value = false;
  await updateAppRouteViaCli(props.app.packageName, normalizeAppRoute(draft), false);
  showToast(t('appDetail.gpuModeSwitched', { mode: gpuModeShortLabel(mode) }));
}

async function selectProcessScope(scope: ProcessScope) {
  if (!props.app || !currentRoute.value) return;
  triggerHaptic('light');
  const draft: AppRoute = {
    ...currentRoute.value,
    processScope: scope,
    processRules: scope === 'custom' ? sanitizeProcessRules(processRulesDraft.value) : currentRoute.value.processRules,
  };
  await updateAppRouteViaCli(props.app.packageName, normalizeAppRoute(draft), false);
}

async function saveProcessRules() {
  if (!props.app || !currentRoute.value) return;
  triggerHaptic('medium');
  const clean = sanitizeProcessRules(processRulesDraft.value);
  processRulesDraft.value = clean;
  const draft: AppRoute = {
    ...currentRoute.value,
    processScope: 'custom',
    processRules: clean,
  };
  await updateAppRouteViaCli(props.app.packageName, normalizeAppRoute(draft), false);
  showToast(t(clean ? 'appDetail.customRulesSaved' : 'appDetail.customRulesCleared'));
}

function clearCpuLongPress() {
  if (cpuLongPressTimer) {
    clearTimeout(cpuLongPressTimer);
    cpuLongPressTimer = null;
  }
}

function onCpuRowPointerDown(e: PointerEvent) {
  cpuPressTriggered = false;
  cpuStartX = e.clientX;
  cpuStartY = e.clientY;
  clearCpuLongPress();
  cpuLongPressTimer = setTimeout(() => {
    cpuPressTriggered = true;
    cpuLongPressTimer = null;
    triggerHaptic('medium');
    showCpuModeModal.value = true;
  }, 420);
}

function onCpuRowPointerMove(e: PointerEvent) {
  if (!cpuLongPressTimer) return;
  if (Math.hypot(e.clientX - cpuStartX, e.clientY - cpuStartY) > 10) {
    clearCpuLongPress();
  }
}

function onCpuRowPointerUp() {
  clearCpuLongPress();
  if (cpuPressTriggered) {
    cpuPressTriggered = false;
    cpuLastTapTs = 0;
    return;
  }
  const now = Date.now();
  if (now - cpuLastTapTs < 320) {
    cpuLastTapTs = 0;
    triggerHaptic('medium');
    showCpuModeModal.value = true;
  } else {
    cpuLastTapTs = now;
  }
}

function onCpuRowPointerCancel() {
  clearCpuLongPress();
  cpuPressTriggered = false;
}

function clearGpuLongPress() {
  if (gpuLongPressTimer) {
    clearTimeout(gpuLongPressTimer);
    gpuLongPressTimer = null;
  }
}

function onGpuRowPointerDown(e: PointerEvent) {
  gpuPressTriggered = false;
  gpuStartX = e.clientX;
  gpuStartY = e.clientY;
  clearGpuLongPress();
  gpuLongPressTimer = setTimeout(() => {
    gpuPressTriggered = true;
    gpuLongPressTimer = null;
    triggerHaptic('medium');
    showGpuModeModal.value = true;
  }, 420);
}

function onGpuRowPointerMove(e: PointerEvent) {
  if (!gpuLongPressTimer) return;
  if (Math.hypot(e.clientX - gpuStartX, e.clientY - gpuStartY) > 10) {
    clearGpuLongPress();
  }
}

function onGpuRowPointerUp() {
  clearGpuLongPress();
  if (gpuPressTriggered) {
    gpuPressTriggered = false;
    gpuLastTapTs = 0;
    return;
  }
  const now = Date.now();
  if (now - gpuLastTapTs < 320) {
    gpuLastTapTs = 0;
    triggerHaptic('medium');
    showGpuModeModal.value = true;
  } else {
    gpuLastTapTs = now;
  }
}

function onGpuRowPointerCancel() {
  clearGpuLongPress();
  gpuPressTriggered = false;
}

async function setRefreshRate(hz: number) {
  if (!props.app || !currentRoute.value) return;
  triggerHaptic('light');
  const cleanHz = sanitizeRefreshRate(hz);
  const draft: AppRoute = {
    ...currentRoute.value,
    refreshRate: cleanHz,
  };
  if (cleanHz >= 90 && !draft.build && !draft.gl) {
    draft.build = true;
  }
  await updateAppRouteViaCli(props.app.packageName, normalizeAppRoute(draft), false);
}

async function saveOverrides() {
  if (!props.app || !currentRoute.value) return;
  triggerHaptic('medium');
  const parsed = normalizeAppOverrides({
    ramGb: overrideRamStr.value ? parseInt(overrideRamStr.value, 10) : undefined,
    cpuCores: overrideCoresStr.value ? parseInt(overrideCoresStr.value, 10) : undefined,
    customProps: overrideCustomProps.value,
  });
  const draft: AppRoute = {
    ...currentRoute.value,
    overrides: isAppOverridesEmpty(parsed) ? undefined : parsed,
  };
  await updateAppRouteViaCli(props.app.packageName, normalizeAppRoute(draft), false);
  showToast(t(isAppOverridesEmpty(parsed) ? 'appDetail.overridesCleared' : 'appDetail.overridesSaved'));
}

async function clearOverrides() {
  overrideRamStr.value = '';
  overrideCoresStr.value = '';
  overrideCustomProps.value = '';
  await saveOverrides();
}

async function resetToNative() {
  if (!props.app) return;
  triggerHaptic('medium');
  userDisabledVfs.value = false;
  await updateAppRouteViaCli(props.app.packageName, null, false);
  showToast(t('appDetail.restoredNative', { label: props.app.appLabel }));
}

function formatRuntimeTime(ts: number): string {
  if (!ts) return '';
  const d = new Date(ts * 1000);
  const pad = (n: number) => String(n).padStart(2, '0');
  return `${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}`;
}
</script>

<template>
  <Teleport to="body">
    <Transition name="page-push">
      <div v-if="app" class="app-editor-fullscreen">
        <!-- 1. 顶部返回与应用身份栏 -->
        <header class="editor-topbar liquid-glass liquid-glass-elevated">
          <button
            class="back-circle tactile-press"
            :aria-label="t('app.backBtn')"
            @click="emit('close')"
          >
            <ArrowLeft :size="19" />
          </button>

          <div class="app-identity">
            <div class="topbar-icon-shell" :class="{ muted: isUninstalled }">
              <span class="topbar-icon-fallback">
                {{ (app.appLabel || app.packageName).slice(0, 1).toUpperCase() }}
              </span>
              <img
                v-if="app.iconUrl && !isUninstalled"
                :src="app.iconUrl"
                class="topbar-icon"
                onerror="this.style.display='none'"
                alt=""
              />
            </div>
            <div class="topbar-titles">
              <h2>{{ app.appLabel }}</h2>
              <span class="topbar-pkg">{{ app.packageName }}</span>
            </div>
          </div>

          <button
            v-if="!isUninstalled"
            class="restart-pill tactile-press"
            :title="t('apps.restartBtn')"
            @click="forceStopApp(app.packageName, app.appLabel)"
          >
            <Zap :size="14" />
            <span>{{ t('appDetail.restartShort') }}</span>
          </button>
          <span v-else-if="currentRoute" class="uninstalled-top-pill">
            <AlertTriangle :size="12" />
            <span>{{ t('appDetail.uninstalledBadge') }}</span>
          </span>
        </header>

        <!-- 2. 主滚动区 -->
        <div class="editor-scroll">
          <!-- 已配置未安装状态提示条 -->
          <div v-if="isUninstalled && currentRoute" class="uninstalled-banner liquid-glass">
            <AlertTriangle :size="16" class="uninstalled-banner-ico" />
            <span>{{ t('appDetail.uninstalledNotice') }}</span>
          </div>

          <!-- 选择伪装模板 + 场景预设 -->
          <div class="section-card liquid-glass" v-touch-glass>
            <div class="sec-head">
              <div class="sec-title">
                <Layers :size="15" class="accent-ico" />
                <span>{{ t('appDetail.selectTemplateTitle') }}</span>
              </div>
              <button
                v-if="currentRoute"
                class="reset-btn tactile-press"
                @click="resetToNative"
              >
                <RotateCcw :size="12" />
                <span>{{ t('appDetail.restoreNativeBtn') }}</span>
              </button>
            </div>

            <LiquidSelect
              :model-value="selectedTplId"
              :options="templateSelectOptions"
              @update:model-value="handleTemplateSelect"
            />

            <!-- 一键场景快捷预设 -->
            <div v-if="currentRoute" class="preset-bar">
              <span class="preset-label">{{ t('apps.presetTitle') }}</span>
              <div class="preset-chips">
                <button class="preset-chip stealth tactile-press" @click="applyScenePreset('stealth')">
                  <ShieldCheck :size="12" />
                  <span>{{ t('apps.presetStealth') }}</span>
                </button>
                <button class="preset-chip gaming tactile-press" @click="applyScenePreset('gaming')">
                  <Zap :size="12" />
                  <span>{{ t('apps.presetGaming') }}</span>
                </button>
                <button class="preset-chip full tactile-press" @click="applyScenePreset('full')">
                  <Sparkles :size="12" />
                  <span>{{ t('apps.presetFull') }}</span>
                </button>
              </div>
            </div>

            <p v-else class="native-notice">
              <ShieldCheck :size="14" />
              <span>{{ t('appDetail.nativeNotice') }}</span>
            </p>
          </div>

          <!-- 最近一次真实生效状态卡 -->
          <div v-if="currentRoute && currentRuntime" class="section-card runtime-card liquid-glass">
            <div class="sec-head">
              <div class="sec-title">
                <Activity :size="14" class="emerald-ico" />
                <span>{{ t('apps.runtimeCardTitle') }}</span>
                <span class="rt-time">PID {{ currentRuntime.pid }} · {{ formatRuntimeTime(currentRuntime.timestamp) }}</span>
              </div>
              <button class="rt-refresh tactile-press" @click="refreshRuntimeStatus()">
                <RefreshCw :size="12" />
              </button>
            </div>

            <div class="rt-pills">
              <span
                class="rt-pill"
                :class="{
                  warn: currentRuntime.propReq !== currentRuntime.propEff && currentRuntime.propReq !== 'off',
                  ok: currentRuntime.propEff === 'mount_ns' || currentRuntime.propEff === 'cow',
                }"
              >
                {{ t('appDetail.rtPropPrefix') }} {{ currentRuntime.propEff.toUpperCase() }}
                <template v-if="currentRuntime.propVerified > 0">
                  ({{ currentRuntime.propVerified }}<template v-if="currentRuntime.propInserted > 0">,+{{ currentRuntime.propInserted }}</template>)
                </template>
              </span>

              <span v-if="currentRuntime.vfsRequested > 0" class="rt-pill ok">
                {{
                  t('appDetail.rtMountNsNodes', {
                    mounted: currentRuntime.vfsMounted,
                    requested: currentRuntime.vfsRequested,
                  })
                }}
              </span>

              <span v-if="currentRuntime.liveNodes > 0" class="rt-pill cyan">
                {{ t('appDetail.rtLiveNodes', { count: currentRuntime.liveNodes }) }}
              </span>

              <span v-if="currentRuntime.zeroResidence" class="rt-pill emerald">
                {{ t('apps.runtimeZeroRes') }}
              </span>
            </div>
          </div>

          <!-- 4 大硬件域开关（与模板 4 大分类 1:1 严格对齐；CPU/GPU 支持双击/长按切子模式） + 2 槽位底层引擎条 -->
          <div v-if="currentRoute" class="section-card liquid-glass" v-touch-glass>
            <div class="sec-head">
              <span class="sec-title-plain">{{ t('appDetail.switchesTitle') }}</span>
              <span class="sec-hint">{{ t('appDetail.switchesHint') }}</span>
            </div>

            <div class="toggle-stack">
              <!-- 域 1：系统属性与 Build（默认唯一开启） -->
              <LeftToggleRow
                :model-value="currentRoute.build"
                :title="t('apps.swBuild')"
                :badge="t('appDetail.safeDefaultBadge')"
                :description="t('apps.swBuildHint')"
                @update:model-value="(v) => updateSwitch('build', v)"
              />

              <!-- 域 2：CPU 拓扑与频率（双击 / 长按切换 仅 cpuinfo / 完整拓扑） -->
              <div
                class="prop-engine-row"
                :class="{ active: currentRoute.cpu }"
                @pointerdown="onCpuRowPointerDown"
                @pointermove="onCpuRowPointerMove"
                @pointerup="onCpuRowPointerUp"
                @pointercancel="onCpuRowPointerCancel"
                @contextmenu.prevent
              >
                <div
                  class="switch-hitbox tactile-press"
                  @pointerdown.stop
                  @pointerup.stop
                  @click.stop="updateSwitch('cpu', !currentRoute.cpu)"
                >
                  <div class="mf-switch" :class="{ on: currentRoute.cpu }">
                    <div class="mf-switch-thumb"></div>
                  </div>
                </div>

                <div class="prop-row-copy">
                  <div class="prop-row-head">
                    <span class="prop-row-title">{{ t('apps.swCpu') }}</span>
                    <span
                      class="mode-pill"
                      :class="[
                        currentRoute.cpu ? `cpu-${currentRoute.cpuMode}` : 'muted',
                      ]"
                    >
                      {{ currentRoute.cpu ? cpuModeShortLabel(currentRoute.cpuMode) : t('appDetail.disabledShort') }}
                    </span>
                  </div>
                  <div class="prop-row-desc">{{ t('appDetail.swCpuDesc') }}</div>
                </div>
              </div>

              <!-- 域 3：GPU · Vulkan · OpenCL（标注有风险；双击 / 长按切换 安全兼容 / 全量标识） -->
              <div
                class="prop-engine-row"
                :class="{ active: currentRoute.gl, risky: currentRoute.gl }"
                @pointerdown="onGpuRowPointerDown"
                @pointermove="onGpuRowPointerMove"
                @pointerup="onGpuRowPointerUp"
                @pointercancel="onGpuRowPointerCancel"
                @contextmenu.prevent
              >
                <div
                  class="switch-hitbox tactile-press"
                  @pointerdown.stop
                  @pointerup.stop
                  @click.stop="updateSwitch('gl', !currentRoute.gl)"
                >
                  <div class="mf-switch" :class="{ on: currentRoute.gl }">
                    <div class="mf-switch-thumb"></div>
                  </div>
                </div>

                <div class="prop-row-copy">
                  <div class="prop-row-head">
                    <div class="title-with-risk">
                      <span class="prop-row-title">{{ t('apps.swGl') }}</span>
                      <span class="risk-pill">{{ t('appDetail.riskBadge') }}</span>
                    </div>
                    <span
                      class="mode-pill"
                      :class="[
                        currentRoute.gl ? `gpu-${currentRoute.gpuMode}` : 'muted',
                      ]"
                    >
                      {{ currentRoute.gl ? gpuModeShortLabel(currentRoute.gpuMode) : t('appDetail.disabledShort') }}
                    </span>
                  </div>
                  <div class="prop-row-desc">
                    {{ t('appDetail.swGlDesc') }}
                  </div>
                </div>
              </div>

              <!-- 域 4：内存与内核信息（标注有风险） -->
              <LeftToggleRow
                :model-value="currentRoute.mem"
                :title="t('apps.swMem')"
                :badge="t('appDetail.riskBadge')"
                danger
                :description="t('appDetail.swMemDesc')"
                @update:model-value="(v) => updateSwitch('mem', v)"
              />
            </div>

            <!-- 2 槽位公共底层引擎条（属性引擎 + 三态文件引擎） -->
            <div class="engine-deck-wrap">
              <div class="engine-deck-head">
                <span class="engine-deck-title">{{ t('appDetail.engineDeckTitle') }}</span>
                <span class="engine-deck-hint">{{ t('appDetail.engineDeckHint') }}</span>
              </div>

              <div class="engine-deck-grid">
                <button
                  type="button"
                  class="engine-slot tactile-press"
                  :class="{
                    active: hasAnyPropEnabled,
                    dormant: !hasAnyPropEnabled,
                    [currentRoute.propMode]: hasAnyPropEnabled,
                  }"
                  :disabled="!hasAnyPropEnabled"
                  @click="triggerHaptic('light'); showPropModeModal = true"
                >
                  <div class="slot-top">
                    <span class="slot-label">{{ t('appDetail.propEngineSlotTitle') }}</span>
                    <ChevronRight v-if="hasAnyPropEnabled" :size="13" class="slot-arrow" />
                  </div>
                  <div class="slot-val">
                    {{
                      hasAnyPropEnabled
                        ? propModeShortLabel(currentRoute.propMode)
                        : t('appDetail.engineDormantShort')
                    }}
                  </div>
                </button>

                <button
                  type="button"
                  class="engine-slot tactile-press"
                  :class="{
                    active: hasAnyFileEnabled,
                    dormant: !hasAnyFileEnabled,
                    [`vfs-${currentRoute.vfsMode}`]: hasAnyFileEnabled,
                  }"
                  :disabled="!hasAnyFileEnabled"
                  @click="triggerHaptic('light'); showVfsModeModal = true"
                >
                  <div class="slot-top">
                    <span class="slot-label">{{ t('appDetail.fileEngineSlotTitle') }}</span>
                    <ChevronRight v-if="hasAnyFileEnabled" :size="13" class="slot-arrow" />
                  </div>
                  <div class="slot-val">
                    {{
                      hasAnyFileEnabled
                        ? vfsModeShortLabel(currentRoute.vfsMode)
                        : t('appDetail.engineDormantShort')
                    }}
                  </div>
                </button>
              </div>
            </div>
          </div>

          <!-- 折叠区 A：进程隔离、显示刷新率、HDR 与高阶选项 -->
          <div v-if="currentRoute" class="section-card liquid-glass" v-touch-glass>
            <button
              class="adv-header tactile-press"
              @click="showAdvanced = !showAdvanced"
            >
              <div class="sec-title">
                <Gauge :size="15" class="accent-ico" />
                <span>{{ t('appDetail.advancedSectionTitle') }}</span>
                <span v-if="currentRoute.processScope !== 'smart'" class="ovr-active-dot">
                  {{ processScopeOptions.find((o) => o.key === currentRoute!.processScope)?.label }}
                </span>
              </div>
              <component :is="showAdvanced ? ChevronUp : ChevronDown" :size="17" class="chev-ico" />
            </button>

            <Transition name="view-morph">
              <div v-if="showAdvanced" class="adv-body">
                <!-- Per-Process 进程作用范围 -->
                <div class="fps-card">
                  <div class="fps-label">{{ t('appDetail.processScopeTitle') }}</div>
                  <div class="scope-chips">
                    <button
                      v-for="opt in processScopeOptions"
                      :key="opt.key"
                      type="button"
                      class="fps-chip tactile-press"
                      :class="{ active: currentRoute.processScope === opt.key }"
                      @click="selectProcessScope(opt.key)"
                    >
                      {{ opt.label }}
                    </button>
                  </div>
                  <p class="scope-desc">{{ currentScopeDesc }}</p>

                  <div v-if="currentRoute.processScope === 'custom'" class="custom-rules-box">
                    <input
                      v-model="processRulesDraft"
                      type="text"
                      class="liquid-input"
                      :placeholder="t('appDetail.processRulesPlaceholder')"
                    />
                    <button class="btn-ovr-save mini-save tactile-press" @click="saveProcessRules">
                      {{ t('appDetail.saveRulesBtn') }}
                    </button>
                  </div>
                </div>

                <!-- 屏幕刷新率 -->
                <div class="fps-card">
                  <div class="fps-label">{{ t('apps.fpsLabel') }}</div>
                  <div class="fps-chips">
                    <button
                      v-for="hz in fpsPresets"
                      :key="hz"
                      type="button"
                      class="fps-chip tactile-press"
                      :class="{ active: (currentRoute.refreshRate || 0) === hz }"
                      @click="setRefreshRate(hz)"
                    >
                      {{ hz === 0 ? t('appDetail.fpsNativeChip') : `${hz}Hz` }}
                    </button>
                  </div>
                </div>

                <div class="toggle-stack">
                  <LeftToggleRow
                    :model-value="currentRoute.hdrSpoof"
                    :title="t('apps.swHdr')"
                    :badge="t('appDetail.hdrBadge')"
                    :description="t('appDetail.swHdrDesc')"
                    @update:model-value="(v) => updateSwitch('hdrSpoof', v)"
                  />

                  <LeftToggleRow
                    :model-value="currentRoute.probe"
                    :title="t('apps.swProbe')"
                    :description="t('appDetail.swProbeDesc')"
                    @update:model-value="(v) => updateSwitch('probe', v)"
                  />

                  <LeftToggleRow
                    :model-value="currentRoute.sdkSpoof"
                    :title="t('apps.swSdk')"
                    :badge="t('appDetail.highRiskBadge')"
                    danger
                    :description="t('appDetail.swSdkDesc')"
                    @update:model-value="(v) => updateSwitch('sdkSpoof', v)"
                  />
                </div>
              </div>
            </Transition>
          </div>

          <!-- 折叠区 B：单应用专属局部覆写 -->
          <div v-if="currentRoute" class="section-card liquid-glass" v-touch-glass>
            <button
              class="adv-header tactile-press"
              @click="showOverrides = !showOverrides"
            >
              <div class="sec-title">
                <SlidersHorizontal :size="15" class="accent-ico" />
                <span>{{ t('apps.overridesTitle') }}</span>
                <span v-if="hasOverrides" class="ovr-active-dot">{{ t('appDetail.overriddenDot') }}</span>
              </div>
              <component :is="showOverrides ? ChevronUp : ChevronDown" :size="17" class="chev-ico" />
            </button>

            <Transition name="view-morph">
              <div v-if="showOverrides" class="adv-body">
                <p class="ovr-desc">{{ t('apps.overridesDesc') }}</p>

                <div class="ovr-grid">
                  <label class="ovr-field">
                    <span>{{ t('appDetail.overrideRamLabel') }}</span>
                    <input
                      v-model="overrideRamStr"
                      type="number"
                      min="1"
                      max="128"
                      class="liquid-input"
                      :placeholder="
                        selectedTpl
                          ? t('appDetail.overrideRamFollowTpl', { ram: selectedTpl.RAM_GB })
                          : t('appDetail.overrideFollowTplBlank')
                      "
                    />
                  </label>
                  <label class="ovr-field">
                    <span>{{ t('appDetail.overrideCoresLabel') }}</span>
                    <input
                      v-model="overrideCoresStr"
                      type="number"
                      min="1"
                      max="32"
                      class="liquid-input"
                      :placeholder="
                        selectedTpl
                          ? t('appDetail.overrideCoresFollowTpl', { cores: selectedTpl.CPU_CORES })
                          : t('appDetail.overrideFollowTplBlank')
                      "
                    />
                  </label>
                </div>

                <label class="ovr-field">
                  <span>{{ t('appDetail.overrideCustomPropsLabel') }}</span>
                  <textarea
                    v-model="overrideCustomProps"
                    rows="3"
                    class="liquid-input ovr-textarea"
                    placeholder="ro.product.marketname=Xiaomi 15 Ultra&#10;persist.vendor.camera.foo=1"
                  ></textarea>
                </label>

                <div class="ovr-actions">
                  <button
                    v-if="hasOverrides"
                    class="btn-ovr-clear tactile-press"
                    @click="clearOverrides"
                  >
                    {{ t('apps.overridesClearBtn') }}
                  </button>
                  <button class="btn-ovr-save tactile-press" @click="saveOverrides">
                    {{ t('apps.overridesSaveBtn') }}
                  </button>
                </div>
              </div>
            </Transition>
          </div>
        </div>

        <!-- 3. 属性引擎选择器（点击引擎条槽位触发） -->
        <Transition name="view-morph">
          <div
            v-if="showPropModeModal && currentRoute"
            class="mode-sheet-backdrop"
            @click.self="showPropModeModal = false"
          >
            <div class="mode-sheet liquid-glass liquid-glass-elevated">
              <div class="sheet-head">
                <div>
                  <h3>{{ t('apps.propModeTitle') }}</h3>
                  <p>{{ t('appDetail.propModeSheetDesc') }}</p>
                </div>
                <button class="sheet-close tactile-press" @click="showPropModeModal = false">
                  <X :size="16" />
                </button>
              </div>

              <div class="mode-option-list">
                <button
                  v-for="opt in propModeOptions"
                  :key="opt.key"
                  class="mode-option tactile-press"
                  :class="{ selected: hasAnyPropEnabled && currentRoute.propMode === opt.key }"
                  @click="selectPropMode(opt.key)"
                >
                  <div class="mode-opt-main">
                    <div class="mode-opt-title">
                      <span>{{ opt.label }}</span>
                      <span class="mode-opt-tag">{{ opt.tag }}</span>
                    </div>
                    <p class="mode-opt-desc">{{ opt.desc }}</p>
                  </div>
                  <div
                    class="mode-opt-check"
                    :class="{ on: hasAnyPropEnabled && currentRoute.propMode === opt.key }"
                  >
                    <Check v-if="hasAnyPropEnabled && currentRoute.propMode === opt.key" :size="14" />
                  </div>
                </button>
              </div>
            </div>
          </div>
        </Transition>

        <!-- 4. 文件引擎三态选择器（点击引擎条槽位触发） -->
        <Transition name="view-morph">
          <div
            v-if="showVfsModeModal && currentRoute"
            class="mode-sheet-backdrop"
            @click.self="showVfsModeModal = false"
          >
            <div class="mode-sheet liquid-glass liquid-glass-elevated">
              <div class="sheet-head">
                <div>
                  <h3>{{ t('appDetail.vfsModeSheetTitle') }}</h3>
                  <p>{{ t('appDetail.vfsModeSheetDesc') }}</p>
                </div>
                <button class="sheet-close tactile-press" @click="showVfsModeModal = false">
                  <X :size="16" />
                </button>
              </div>

              <div class="mode-option-list">
                <button
                  v-for="opt in vfsModeOptions"
                  :key="opt.key"
                  class="mode-option tactile-press"
                  :class="{ selected: hasAnyFileEnabled && currentRoute.vfsMode === opt.key }"
                  @click="selectVfsMode(opt.key)"
                >
                  <div class="mode-opt-main">
                    <div class="mode-opt-title">
                      <span>{{ opt.label }}</span>
                      <span class="mode-opt-tag">{{ opt.tag }}</span>
                    </div>
                    <p class="mode-opt-desc">{{ opt.desc }}</p>
                  </div>
                  <div
                    class="mode-opt-check"
                    :class="{ on: hasAnyFileEnabled && currentRoute.vfsMode === opt.key }"
                  >
                    <Check v-if="hasAnyFileEnabled && currentRoute.vfsMode === opt.key" :size="14" />
                  </div>
                </button>
              </div>
            </div>
          </div>
        </Transition>

        <!-- 5. CPU 拓扑模式选择器（双击 / 长按 CPU 行触发） -->
        <Transition name="view-morph">
          <div
            v-if="showCpuModeModal && currentRoute"
            class="mode-sheet-backdrop"
            @click.self="showCpuModeModal = false"
          >
            <div class="mode-sheet liquid-glass liquid-glass-elevated">
              <div class="sheet-head">
                <div>
                  <h3>{{ t('appDetail.cpuModeSheetTitle') }}</h3>
                  <p>{{ t('appDetail.cpuModeSheetDesc') }}</p>
                </div>
                <button class="sheet-close tactile-press" @click="showCpuModeModal = false">
                  <X :size="16" />
                </button>
              </div>

              <div class="mode-option-list">
                <button
                  v-for="opt in cpuModeOptions"
                  :key="opt.key"
                  class="mode-option tactile-press"
                  :class="{ selected: currentRoute.cpu && currentRoute.cpuMode === opt.key }"
                  @click="selectCpuMode(opt.key)"
                >
                  <div class="mode-opt-main">
                    <div class="mode-opt-title">
                      <span>{{ opt.label }}</span>
                      <span class="mode-opt-tag">{{ opt.tag }}</span>
                    </div>
                    <p class="mode-opt-desc">{{ opt.desc }}</p>
                  </div>
                  <div
                    class="mode-opt-check"
                    :class="{ on: currentRoute.cpu && currentRoute.cpuMode === opt.key }"
                  >
                    <Check v-if="currentRoute.cpu && currentRoute.cpuMode === opt.key" :size="14" />
                  </div>
                </button>
              </div>
            </div>
          </div>
        </Transition>

        <!-- 6. GPU 双模式选择器（双击 / 长按 GPU 行触发） -->
        <Transition name="view-morph">
          <div
            v-if="showGpuModeModal && currentRoute"
            class="mode-sheet-backdrop"
            @click.self="showGpuModeModal = false"
          >
            <div class="mode-sheet liquid-glass liquid-glass-elevated">
              <div class="sheet-head">
                <div>
                  <h3>{{ t('appDetail.gpuModeSheetTitle') }}</h3>
                  <p>{{ t('appDetail.gpuModeSheetDesc') }}</p>
                </div>
                <button class="sheet-close tactile-press" @click="showGpuModeModal = false">
                  <X :size="16" />
                </button>
              </div>

              <div class="mode-option-list">
                <button
                  v-for="opt in gpuModeOptions"
                  :key="opt.key"
                  class="mode-option tactile-press"
                  :class="{ selected: currentRoute.gl && currentRoute.gpuMode === opt.key }"
                  @click="selectGpuMode(opt.key)"
                >
                  <div class="mode-opt-main">
                    <div class="mode-opt-title">
                      <span>{{ opt.label }}</span>
                      <span class="mode-opt-tag">{{ opt.tag }}</span>
                    </div>
                    <p class="mode-opt-desc">{{ opt.desc }}</p>
                  </div>
                  <div
                    class="mode-opt-check"
                    :class="{ on: currentRoute.gl && currentRoute.gpuMode === opt.key }"
                  >
                    <Check v-if="currentRoute.gl && currentRoute.gpuMode === opt.key" :size="14" />
                  </div>
                </button>
              </div>
            </div>
          </div>
        </Transition>
      </div>
    </Transition>
  </Teleport>
</template>

<style scoped>
.app-editor-fullscreen {
  position: fixed;
  inset: 0;
  width: 100%;
  height: 100%;
  z-index: 165;
  background: var(--bg-gradient);
  display: flex;
  flex-direction: column;
  overflow: hidden;
  padding: calc(var(--inset-top) + 6px) 14px 0;
  gap: 12px;
}

.editor-topbar {
  flex: 0 0 auto;
  display: flex;
  align-items: center;
  gap: 10px;
  padding: 10px 12px;
  border-radius: 22px;
}

.back-circle {
  width: 36px;
  height: 36px;
  border-radius: 12px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-primary);
  display: flex;
  align-items: center;
  justify-content: center;
  flex-shrink: 0;
}

.app-identity {
  flex: 1;
  min-width: 0;
  display: flex;
  align-items: center;
  gap: 10px;
}

.topbar-icon-shell {
  position: relative;
  width: 34px;
  height: 34px;
  border-radius: 10px;
  overflow: hidden;
  flex-shrink: 0;
  background: linear-gradient(
    135deg,
    rgba(var(--accent-primary-rgb), 0.24),
    rgba(var(--accent-secondary-rgb), 0.22)
  );
  border: 1px solid var(--glass-border);
  display: flex;
  align-items: center;
  justify-content: center;
}

.topbar-icon-shell.muted {
  background: rgba(148, 163, 184, 0.16);
  filter: grayscale(1);
}

.topbar-icon-fallback {
  font-size: 13px;
  font-weight: 800;
  color: var(--accent-primary);
}

.topbar-icon-shell.muted .topbar-icon-fallback {
  color: var(--text-muted);
}

.topbar-icon {
  position: absolute;
  inset: 0;
  width: 100%;
  height: 100%;
  object-fit: cover;
}

.topbar-titles {
  min-width: 0;
}

.topbar-titles h2 {
  font-size: 14.5px;
  font-weight: 800;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.topbar-pkg {
  display: block;
  font-size: 10.5px;
  color: var(--text-secondary);
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.restart-pill {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  padding: 7px 11px;
  border-radius: 12px;
  font-size: 11.5px;
  font-weight: 700;
  color: var(--accent-secondary);
  background: rgba(var(--accent-secondary-rgb), 0.14);
  border: 1px solid rgba(var(--accent-secondary-rgb), 0.35);
  flex-shrink: 0;
}

.uninstalled-top-pill {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  padding: 5.5px 9px;
  border-radius: 11px;
  font-size: 10.5px;
  font-weight: 800;
  color: #f59e0b;
  background: rgba(245, 158, 11, 0.14);
  border: 1px solid rgba(245, 158, 11, 0.38);
  flex-shrink: 0;
  white-space: nowrap;
}

.editor-scroll {
  flex: 1 1 0%;
  min-height: 0;
  overflow-y: auto;
  overflow-x: hidden;
  -webkit-overflow-scrolling: touch;
  overscroll-behavior: contain;
  display: flex;
  flex-direction: column;
  gap: 12px;
  padding-bottom: calc(var(--inset-bottom) + 28px);
}

.uninstalled-banner {
  flex: 0 0 auto;
  display: flex;
  align-items: flex-start;
  gap: 9px;
  padding: 11px 13px;
  border-radius: 16px;
  font-size: 11.5px;
  font-weight: 600;
  line-height: 1.48;
  color: #f59e0b;
  background: rgba(245, 158, 11, 0.1);
  border-color: rgba(245, 158, 11, 0.38);
}

.uninstalled-banner-ico {
  flex-shrink: 0;
  margin-top: 2px;
}

.section-card {
  flex: 0 0 auto;
  padding: 14px;
  display: flex;
  flex-direction: column;
  gap: 11px;
}

.sec-head {
  display: flex;
  justify-content: space-between;
  align-items: center;
  flex-wrap: wrap;
  gap: 6px 10px;
}

.sec-title {
  display: flex;
  align-items: center;
  gap: 7px;
  font-size: 13.5px;
  font-weight: 800;
}

.sec-title-plain {
  font-size: 13.5px;
  font-weight: 800;
}

.sec-hint {
  font-size: 11px;
  color: var(--text-muted);
}

.accent-ico {
  color: var(--accent-primary);
}

.emerald-ico {
  color: #10b981;
}

.reset-btn {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  padding: 4.5px 9px;
  border-radius: 9px;
  font-size: 11px;
  font-weight: 700;
  color: #f43f5e;
  background: rgba(244, 63, 94, 0.12);
  border: 1px solid rgba(244, 63, 94, 0.3);
}

.preset-bar {
  display: flex;
  flex-direction: column;
  gap: 7px;
  padding-top: 4px;
}

.preset-label {
  font-size: 11px;
  font-weight: 700;
  color: var(--text-muted);
}

.preset-chips {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 7px;
}

.preset-chip {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  gap: 5px;
  padding: 7.5px 6px;
  border-radius: 12px;
  font-size: 11.5px;
  font-weight: 700;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-primary);
}

.preset-chip.stealth {
  color: #10b981;
  background: rgba(16, 185, 129, 0.12);
  border-color: rgba(16, 185, 129, 0.32);
}

.preset-chip.gaming {
  color: var(--accent-secondary);
  background: rgba(var(--accent-secondary-rgb), 0.12);
  border-color: rgba(var(--accent-secondary-rgb), 0.34);
}

.preset-chip.full {
  color: var(--accent-primary);
  background: rgba(var(--accent-primary-rgb), 0.12);
  border-color: rgba(var(--accent-primary-rgb), 0.34);
}

.native-notice {
  display: flex;
  align-items: center;
  gap: 7px;
  padding: 10px 12px;
  border-radius: 13px;
  font-size: 11.5px;
  color: #10b981;
  background: rgba(16, 185, 129, 0.12);
  border: 1px solid rgba(16, 185, 129, 0.32);
  line-height: 1.45;
}

.runtime-card {
  padding: 12px 14px;
  border-color: rgba(16, 185, 129, 0.32);
}

.rt-time {
  font-size: 10.5px;
  font-weight: 600;
  color: var(--text-muted);
}

.rt-refresh {
  width: 26px;
  height: 26px;
  border-radius: 8px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-secondary);
  display: flex;
  align-items: center;
  justify-content: center;
}

.rt-pills {
  display: flex;
  flex-wrap: wrap;
  gap: 6px;
}

.rt-pill {
  font-size: 10.5px;
  font-weight: 700;
  padding: 3px 8px;
  border-radius: 8px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-secondary);
}

.rt-pill.ok {
  color: var(--accent-primary);
  background: rgba(var(--accent-primary-rgb), 0.14);
  border-color: rgba(var(--accent-primary-rgb), 0.34);
}

.rt-pill.cyan {
  color: var(--accent-secondary);
  background: rgba(var(--accent-secondary-rgb), 0.14);
  border-color: rgba(var(--accent-secondary-rgb), 0.34);
}

.rt-pill.emerald {
  color: #10b981;
  background: rgba(16, 185, 129, 0.14);
  border-color: rgba(16, 185, 129, 0.36);
}

.rt-pill.warn {
  color: #f59e0b;
  background: rgba(245, 158, 11, 0.14);
  border-color: rgba(245, 158, 11, 0.38);
}

.toggle-stack {
  display: flex;
  flex-direction: column;
  gap: 9px;
}

.prop-engine-row {
  display: flex;
  align-items: center;
  gap: 12px;
  padding: 11px 12px;
  border-radius: 16px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  user-select: none;
  -webkit-user-select: none;
  touch-action: manipulation;
  transition: border-color 0.2s ease, background-color 0.2s ease;
}

.prop-engine-row.active {
  border-color: rgba(var(--accent-primary-rgb), 0.36);
}

.prop-engine-row.risky {
  border-color: rgba(245, 158, 11, 0.42);
}

.switch-hitbox {
  padding: 4px 2px;
  display: flex;
  align-items: center;
  flex-shrink: 0;
}

.prop-row-copy {
  flex: 1;
  min-width: 0;
}

.prop-row-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 8px;
}

.title-with-risk {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 6px;
  min-width: 0;
}

.prop-row-title {
  font-size: 13px;
  font-weight: 700;
  color: var(--text-primary);
}

.risk-pill {
  font-size: 9.5px;
  font-weight: 800;
  padding: 1.5px 6px;
  border-radius: 6px;
  color: #f43f5e;
  background: rgba(244, 63, 94, 0.14);
  border: 1px solid rgba(244, 63, 94, 0.34);
  flex-shrink: 0;
}

.mode-pill {
  font-size: 10.5px;
  font-weight: 800;
  padding: 2.5px 9px;
  border-radius: 999px;
  flex-shrink: 0;
  border: 1px solid var(--glass-border);
  letter-spacing: 0.01em;
}

.mode-pill.cpu-auto,
.mode-pill.gpu-full {
  color: var(--accent-primary);
  background: rgba(var(--accent-primary-rgb), 0.16);
  border-color: rgba(var(--accent-primary-rgb), 0.42);
}

.mode-pill.cpu-minimal,
.mode-pill.gpu-safe {
  color: #10b981;
  background: rgba(16, 185, 129, 0.16);
  border-color: rgba(16, 185, 129, 0.44);
}

.mode-pill.muted {
  color: var(--text-muted);
  background: transparent;
}

.prop-row-desc {
  font-size: 11px;
  color: var(--text-secondary);
  margin-top: 3px;
  line-height: 1.45;
}

.engine-deck-wrap {
  margin-top: 3px;
  padding-top: 11px;
  border-top: 1px dashed var(--glass-border);
  display: flex;
  flex-direction: column;
  gap: 8px;
}

.engine-deck-head {
  display: flex;
  justify-content: space-between;
  align-items: center;
  flex-wrap: wrap;
  gap: 4px 8px;
}

.engine-deck-title {
  font-size: 12px;
  font-weight: 800;
  color: var(--text-primary);
}

.engine-deck-hint {
  font-size: 10.5px;
  color: var(--text-muted);
}

.engine-deck-grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 9px;
}

.engine-slot {
  text-align: left;
  padding: 10px 11px;
  border-radius: 15px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-primary);
  display: flex;
  flex-direction: column;
  gap: 4px;
  transition: border-color 0.2s ease, opacity 0.2s ease;
}

.engine-slot.dormant {
  opacity: 0.56;
  cursor: default;
}

.engine-slot.cow,
.engine-slot.vfs-plt {
  border-color: rgba(var(--accent-primary-rgb), 0.42);
  background: rgba(var(--accent-primary-rgb), 0.1);
}

.engine-slot.mount_ns,
.engine-slot.vfs-mount_ns {
  border-color: rgba(16, 185, 129, 0.44);
  background: rgba(16, 185, 129, 0.1);
}

.engine-slot.hook,
.engine-slot.vfs-off {
  border-color: rgba(148, 163, 184, 0.4);
  background: rgba(148, 163, 184, 0.1);
}

.slot-top {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 4px;
}

.slot-label {
  font-size: 10.5px;
  font-weight: 700;
  color: var(--text-secondary);
}

.slot-arrow {
  color: var(--text-muted);
  flex-shrink: 0;
}

.slot-val {
  font-size: 12.5px;
  font-weight: 800;
  color: var(--text-primary);
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.engine-slot.mount_ns .slot-val,
.engine-slot.vfs-mount_ns .slot-val {
  color: #10b981;
}

.engine-slot.cow .slot-val,
.engine-slot.vfs-plt .slot-val {
  color: var(--accent-primary);
}

.engine-slot.dormant .slot-val {
  color: var(--text-muted);
  font-weight: 700;
}

.adv-header {
  width: 100%;
  display: flex;
  justify-content: space-between;
  align-items: center;
  background: transparent;
  border: none;
  color: var(--text-primary);
  padding: 2px 0;
}

.chev-ico {
  color: var(--text-secondary);
}

.adv-body {
  display: flex;
  flex-direction: column;
  gap: 11px;
  padding-top: 8px;
  border-top: 1px dashed var(--glass-border);
}

.fps-card {
  padding: 11px 12px;
  border-radius: 15px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  display: flex;
  flex-direction: column;
  gap: 8px;
}

.fps-label {
  font-size: 11.5px;
  font-weight: 700;
  color: var(--text-secondary);
}

.fps-chips {
  display: flex;
  flex-wrap: wrap;
  gap: 6px;
}

.scope-chips {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 6px;
}

.scope-desc {
  font-size: 11px;
  color: var(--text-secondary);
  line-height: 1.45;
}

.custom-rules-box {
  display: flex;
  gap: 7px;
  align-items: center;
  margin-top: 2px;
}

.custom-rules-box .liquid-input {
  flex: 1;
  min-width: 0;
  font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
  font-size: 11.5px;
}

.mini-save {
  padding: 8px 12px !important;
  white-space: nowrap;
}

.fps-chip {
  padding: 5.5px 10px;
  border-radius: 9px;
  font-size: 11px;
  font-weight: 700;
  background: transparent;
  color: var(--text-secondary);
  border: 1px solid var(--glass-border);
  text-align: center;
}

.fps-chip.active {
  color: #fff;
  background: linear-gradient(135deg, var(--accent-primary), var(--accent-secondary));
  border-color: rgba(255, 255, 255, 0.28);
}

.ovr-active-dot {
  font-size: 10px;
  font-weight: 800;
  padding: 1.5px 7px;
  border-radius: 999px;
  color: var(--accent-secondary);
  background: rgba(var(--accent-secondary-rgb), 0.16);
  border: 1px solid rgba(var(--accent-secondary-rgb), 0.38);
}

.ovr-desc {
  font-size: 11.5px;
  color: var(--text-secondary);
  line-height: 1.45;
}

.ovr-grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 9px;
}

.ovr-field {
  display: flex;
  flex-direction: column;
  gap: 5px;
  font-size: 11.5px;
  font-weight: 700;
  color: var(--text-secondary);
}

.ovr-textarea {
  resize: vertical;
  font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
  font-size: 11.5px;
  line-height: 1.45;
}

.ovr-actions {
  display: flex;
  justify-content: flex-end;
  gap: 8px;
}

.btn-ovr-clear {
  padding: 8px 13px;
  border-radius: 11px;
  font-size: 12px;
  font-weight: 700;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-secondary);
}

.btn-ovr-save {
  padding: 8px 15px;
  border-radius: 11px;
  font-size: 12px;
  font-weight: 700;
  color: #fff;
  background: linear-gradient(135deg, var(--accent-primary), var(--accent-secondary));
  border: 1px solid rgba(255, 255, 255, 0.24);
}

.mode-sheet-backdrop {
  position: fixed;
  inset: 0;
  z-index: 210;
  background: rgba(6, 9, 19, 0.56);
  backdrop-filter: blur(8px);
  -webkit-backdrop-filter: blur(8px);
  display: flex;
  align-items: flex-end;
  justify-content: center;
  padding: 16px 14px calc(var(--inset-bottom) + 16px);
}

.mode-sheet {
  width: 100%;
  max-width: 460px;
  padding: 16px;
  border-radius: 26px;
  display: flex;
  flex-direction: column;
  gap: 13px;
}

.sheet-head {
  display: flex;
  align-items: flex-start;
  justify-content: space-between;
  gap: 10px;
}

.sheet-head h3 {
  font-size: 15px;
  font-weight: 800;
}

.sheet-head p {
  font-size: 11px;
  color: var(--text-secondary);
  margin-top: 3px;
  line-height: 1.45;
}

.sheet-close {
  width: 30px;
  height: 30px;
  border-radius: 10px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-secondary);
  display: flex;
  align-items: center;
  justify-content: center;
  flex-shrink: 0;
}

.mode-option-list {
  display: flex;
  flex-direction: column;
  gap: 9px;
}

.mode-option {
  width: 100%;
  text-align: left;
  padding: 12px 13px;
  border-radius: 16px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-primary);
  display: flex;
  align-items: center;
  gap: 10px;
}

.mode-option.selected {
  border-color: var(--accent-primary);
  background: rgba(var(--accent-primary-rgb), 0.14);
}

.mode-opt-main {
  flex: 1;
  min-width: 0;
}

.mode-opt-title {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 6px;
  font-size: 13px;
  font-weight: 800;
}

.mode-opt-tag {
  font-size: 10px;
  font-weight: 700;
  padding: 1.5px 6px;
  border-radius: 6px;
  color: var(--accent-secondary);
  background: rgba(var(--accent-secondary-rgb), 0.14);
  border: 1px solid rgba(var(--accent-secondary-rgb), 0.34);
}

.mode-opt-desc {
  font-size: 11px;
  color: var(--text-secondary);
  margin-top: 4px;
  line-height: 1.45;
}

.mode-opt-check {
  width: 24px;
  height: 24px;
  border-radius: 50%;
  border: 1.5px solid var(--glass-border);
  display: flex;
  align-items: center;
  justify-content: center;
  flex-shrink: 0;
}

.mode-opt-check.on {
  background: linear-gradient(135deg, var(--accent-primary), var(--accent-secondary));
  border-color: transparent;
  color: #fff;
}

@media (max-width: 360px) {
  .app-editor-fullscreen {
    padding-left: 10px;
    padding-right: 10px;
  }
  .section-card {
    padding: 12px;
  }
  .scope-chips,
  .ovr-grid {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
}
</style>
