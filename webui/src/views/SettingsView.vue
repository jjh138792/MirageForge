<!--
SPDX-License-Identifier: GPL-3.0-only
Copyright (c) 2025-2026 jjh138792
MirageForge: https://github.com/jjh138792/MirageForge
-->

<script setup lang="ts">
import { ref, computed, onMounted } from 'vue';
import {
  Sun,
  Moon,
  Monitor,
  Palette,
  Sliders,
  PanelBottom,
  Globe,
  Radar,
  FileArchive,
  ArrowUpCircle,
  ExternalLink,
  ChevronRight,
  RefreshCw,
  Bot,
  Plus,
  X,
  ShieldCheck,
  Database,
  Download,
  Upload,
  FileUp,
} from 'lucide-vue-next';
import RedTeamAuditModal from '../components/RedTeamAuditModal.vue';
import { useI18n, type LocaleCode } from '../i18n';
import { showToast, triggerHaptic } from '../bridge/ksu-io';
import {
  mirageStore,
  settingsStore,
  hasAnyPropDomain,
  hasAnyFileDomain,
  applyThemeMode,
  setAccentColor,
  setDockStyle,
  setRefractionLevel,
  setDefaultPropMode,
  setDefaultVfsMode,
  setEngineSetting,
  applyGlobalPropModeToAllRoutes,
  applyGlobalVfsModeToAllRoutes,
  saveAutoSpoofViaCli,
  refreshWatcherStatus,
  ensureWatcherRunningViaCli,
  exportDiagnosticBundleViaCli,
  exportBackupViaCli,
  importBackupViaCli,
  type AccentTheme,
  type AutoSpoofConfig,
  type CpuSpoofMode,
  type GpuSpoofMode,
  type ProcessScope,
  type ThemeMode,
  type DockStyle,
  type PropSpoofMode,
  type RefractionLevel,
  type VfsSpoofMode,
} from '../store/mirageStore';
import LiquidSelect, { type LiquidSelectOption } from '../components/LiquidSelect.vue';

const emit = defineEmits<{
  (e: 'open-probe'): void;
  (e: 'check-update'): void;
}>();

const { locale, t, setLocale } = useI18n();
const excludeInput = ref('');
const auditModalOpen = ref(false);

// 全量备份与一键还原状态
const showRestoreModal = ref(false);
const restoreJsonText = ref('');
const restoreMode = ref<'merge' | 'replace'>('merge');
const restoreBusy = ref(false);
const backupFileInputRef = ref<HTMLInputElement | null>(null);

const templateList = computed(() => Object.values(mirageStore.templates));
const autoTplOptions = computed<LiquidSelectOption[]>(() =>
  templateList.value.map((tpl) => {
    const metaParts: string[] = [];
    if (tpl.MODEL) metaParts.push(tpl.MODEL);
    if (tpl.RAM_GB > 0) metaParts.push(`${tpl.RAM_GB}GB`);
    if (tpl.CPU_CORES > 0) metaParts.push(`${tpl.CPU_CORES}C`);
    return {
      value: tpl.id,
      label: tpl.name || tpl.id,
      sublabel: metaParts.length > 0 ? metaParts.join(' · ') : tpl.id,
    };
  })
);

const accentSwatches: Array<{ key: AccentTheme; color: string }> = [
  { key: 'violet', color: '#8b5cf6' },
  { key: 'cyan', color: '#0ea5e9' },
  { key: 'emerald', color: '#10b981' },
  { key: 'rose', color: '#f43f5e' },
  { key: 'amber', color: '#f59e0b' },
];

const themeOptions: Array<{ key: ThemeMode; labelKey: string; icon: any }> = [
  { key: 'auto', labelKey: 'app.themeAuto', icon: Monitor },
  { key: 'light', labelKey: 'app.themeLight', icon: Sun },
  { key: 'dark', labelKey: 'app.themeDark', icon: Moon },
];

const dockOptions: Array<{ key: DockStyle; labelKey: string }> = [
  { key: 'floating', labelKey: 'settings.dockFloating' },
  { key: 'docked', labelKey: 'settings.dockDocked' },
];

const refractionOptions: Array<{ key: RefractionLevel; labelKey: string }> = [
  { key: 'standard', labelKey: 'settings.refractionStd' },
  { key: 'vivid', labelKey: 'settings.refractionVivid' },
  { key: 'off', labelKey: 'settings.refractionOff' },
];

const propModeOptions = computed<Array<{ key: PropSpoofMode; label: string }>>(() => [
  { key: 'cow', label: t('settingsView.propModeCow') },
  { key: 'mount_ns', label: 'MountNS' },
  { key: 'hook', label: t('settingsView.propModeHook') },
]);

const vfsModeOptions = computed<Array<{ key: VfsSpoofMode; label: string }>>(() => [
  { key: 'mount_ns', label: t('settingsView.vfsModeMountNs') },
  { key: 'plt', label: t('settingsView.vfsModePlt') },
  { key: 'off', label: t('settingsView.vfsModeOff') },
]);

const cpuModeOptions = computed<Array<{ key: CpuSpoofMode; label: string }>>(() => [
  { key: 'minimal', label: t('settingsView.cpuModeMinimal') },
  { key: 'auto', label: t('settingsView.cpuModeAuto') },
]);

const gpuModeOptions = computed<Array<{ key: GpuSpoofMode; label: string }>>(() => [
  { key: 'safe', label: t('settingsView.gpuModeSafe') },
  { key: 'full', label: t('settingsView.gpuModeFull') },
]);

const autoScopeOptions = computed<Array<{ key: ProcessScope; label: string }>>(() => [
  { key: 'smart', label: t('settingsView.scopeSmart') },
  { key: 'main_only', label: t('settingsView.scopeMain') },
  { key: 'all', label: t('settingsView.scopeAll') },
]);

const localeOptions = computed<Array<{ key: LocaleCode; label: string }>>(() => [
  { key: 'zh-CN', label: t('settingsView.localeZhCn') },
  { key: 'zh-TW', label: t('settingsView.localeZhTw') },
  { key: 'en-US', label: t('settingsView.localeEnUs') },
]);

const autoCapSwitches = computed<
  Array<{
    key: 'build' | 'cpu' | 'gl' | 'mem' | 'hdrSpoof';
    label: string;
    risky?: boolean;
  }>
>(() => [
  { key: 'build', label: t('settingsView.capBuild') },
  { key: 'cpu', label: t('settingsView.capCpu') },
  { key: 'gl', label: t('settingsView.capGlRisk'), risky: true },
  { key: 'mem', label: t('settingsView.capMemRisk'), risky: true },
  { key: 'hdrSpoof', label: 'HDR' },
]);

const autoHasPropDomain = computed(() => hasAnyPropDomain(mirageStore.autoSpoof));
const autoHasFileDomain = computed(() => hasAnyFileDomain(mirageStore.autoSpoof));

function selectLocale(code: LocaleCode) {
  triggerHaptic('light');
  setLocale(code);
}

function cloneAutoSpoof(): AutoSpoofConfig {
  return {
    ...mirageStore.autoSpoof,
    excludePackages: [...(mirageStore.autoSpoof.excludePackages || [])],
  };
}

async function patchAutoSpoof(patch: Partial<AutoSpoofConfig>, silent = false) {
  const next: AutoSpoofConfig = {
    ...cloneAutoSpoof(),
    ...patch,
  };
  if (next.enabled && !next.tplId && templateList.value.length > 0) {
    next.tplId = templateList.value[0].id;
  }
  await saveAutoSpoofViaCli(next, silent);
}

async function toggleAutoCapability(key: 'build' | 'cpu' | 'gl' | 'mem' | 'hdrSpoof') {
  triggerHaptic('light');
  const prev = mirageStore.autoSpoof;
  const next = cloneAutoSpoof();
  next[key] = !next[key];

  if ((key === 'cpu' || key === 'mem') && next[key] && !(prev.cpu || prev.mem)) {
    if (next.vfsMode === 'off') {
      next.vfsMode = settingsStore.defaultVfsMode;
    }
  }
  if (key === 'hdrSpoof' && next.hdrSpoof && !next.build && !next.gl) {
    next.gl = true;
  }
  await saveAutoSpoofViaCli(next, true);
}

async function addExcludePackage() {
  const val = excludeInput.value.trim();
  if (!val) return;
  const next = cloneAutoSpoof();
  if (!next.excludePackages.includes(val)) {
    next.excludePackages.push(val);
    await saveAutoSpoofViaCli(next, true);
  }
  excludeInput.value = '';
}

async function removeExcludePackage(pkg: string) {
  triggerHaptic('light');
  const next = cloneAutoSpoof();
  next.excludePackages = next.excludePackages.filter((item) => item !== pkg);
  await saveAutoSpoofViaCli(next, true);
}

function openRestoreDialog() {
  triggerHaptic('light');
  restoreMode.value = 'merge';
  showRestoreModal.value = true;
}

function handleBackupFileSelect(e: Event) {
  const target = e.target as HTMLInputElement;
  const file = target.files?.[0];
  if (!file) return;
  const reader = new FileReader();
  reader.onload = (ev) => {
    restoreJsonText.value = String(ev.target?.result || '');
    showToast(t('settingsView.backupFileLoaded', { name: file.name }));
  };
  reader.readAsText(file);
  target.value = '';
}

async function confirmBackupRestore() {
  if (!restoreJsonText.value.trim()) {
    showToast(t('settingsView.restoreEmptyToast'));
    return;
  }
  restoreBusy.value = true;
  const rep = await importBackupViaCli(restoreJsonText.value, restoreMode.value);
  restoreBusy.value = false;
  if (rep?.ok) {
    restoreJsonText.value = '';
    showRestoreModal.value = false;
  }
}

function openRepo() {
  triggerHaptic('light');
  window.open('https://github.com/jjh138792/MirageForge', '_blank');
}

onMounted(() => {
  refreshWatcherStatus();
});
</script>

<template>
  <section class="settings-view">
    <div class="page-large-header">
      <div>
        <h1 class="page-large-title">{{ t('nav.settings') }}</h1>
        <p class="page-large-sub">{{ t('settings.subtitle') }}</p>
      </div>
    </div>

    <!-- 1. 外观与交互 -->
    <div class="settings-group liquid-glass" v-touch-glass>
      <div class="group-title">
        <Palette :size="15" />
        <span>{{ t('settings.secAppearance') }}</span>
      </div>

      <div class="setting-block">
        <div class="setting-label">{{ t('settings.themeLabel') }}</div>
        <div class="segmented-row">
          <button
            v-for="opt in themeOptions"
            :key="opt.key"
            class="seg-btn tactile-press"
            :class="{ active: settingsStore.themeMode === opt.key }"
            @click="applyThemeMode(opt.key)"
          >
            <component :is="opt.icon" :size="13" />
            <span>{{ t(opt.labelKey) }}</span>
          </button>
        </div>
      </div>

      <div class="setting-block">
        <div class="setting-label">{{ t('settings.accentLabel') }}</div>
        <div class="swatch-row">
          <button
            v-for="sw in accentSwatches"
            :key="sw.key"
            class="swatch-dot tactile-press"
            :class="{ active: settingsStore.accentColor === sw.key }"
            :style="{ background: sw.color }"
            @click="setAccentColor(sw.key)"
          ></button>
        </div>
      </div>

      <div class="setting-block">
        <div class="setting-label">
          <PanelBottom :size="13" />
          <span>{{ t('settings.dockStyleLabel') }}</span>
        </div>
        <div class="segmented-row two-col">
          <button
            v-for="opt in dockOptions"
            :key="opt.key"
            class="seg-btn tactile-press"
            :class="{ active: settingsStore.dockStyle === opt.key }"
            @click="setDockStyle(opt.key)"
          >
            <span>{{ t(opt.labelKey) }}</span>
          </button>
        </div>
      </div>

      <div class="setting-block">
        <div class="setting-label">{{ t('settings.refractionLabel') }}</div>
        <div class="segmented-row">
          <button
            v-for="opt in refractionOptions"
            :key="opt.key"
            class="seg-btn tactile-press"
            :class="{ active: settingsStore.refractionLevel === opt.key }"
            @click="setRefractionLevel(opt.key)"
          >
            <span>{{ t(opt.labelKey) }}</span>
          </button>
        </div>
      </div>

      <div class="setting-block">
        <div class="setting-label">
          <Globe :size="13" />
          <span>{{ t('settings.languageLabel') }}</span>
        </div>
        <div class="segmented-row">
          <button
            v-for="opt in localeOptions"
            :key="opt.key"
            class="seg-btn tactile-press"
            :class="{ active: locale === opt.key }"
            @click="selectLocale(opt.key)"
          >
            <span>{{ opt.label }}</span>
          </button>
        </div>
      </div>
    </div>

    <!-- 2. 底层伪装引擎策略（默认纯 COW + MountNS） -->
    <div class="settings-group liquid-glass" v-touch-glass>
      <div class="group-title">
        <Sliders :size="15" />
        <span>{{ t('settings.secEngine') }}</span>
      </div>

      <div class="switch-card">
        <div class="switch-copy">
          <div class="switch-title">{{ t('settings.propModeDefaultTitle') }}</div>
          <div class="switch-desc">{{ t('settings.propModeDefaultDesc') }}</div>
        </div>
        <div class="segmented-row">
          <button
            v-for="opt in propModeOptions"
            :key="opt.key"
            class="seg-btn tactile-press"
            :class="{ active: settingsStore.defaultPropMode === opt.key }"
            @click="setDefaultPropMode(opt.key)"
          >
            <span>{{ opt.label }}</span>
          </button>
        </div>
        <div class="switch-extra">
          <button
            class="sync-all-btn tactile-press"
            @click="applyGlobalPropModeToAllRoutes(settingsStore.defaultPropMode)"
          >
            <RefreshCw :size="12" />
            <span>{{ t('settings.syncAllBtn') }}</span>
          </button>
        </div>
      </div>

      <div class="switch-card">
        <div class="switch-copy">
          <div class="switch-title">{{ t('settingsView.vfsModeDefaultTitle') }}</div>
          <div class="switch-desc">{{ t('settingsView.vfsModeDefaultDesc') }}</div>
        </div>
        <div class="segmented-row">
          <button
            v-for="opt in vfsModeOptions"
            :key="opt.key"
            class="seg-btn tactile-press"
            :class="{ active: settingsStore.defaultVfsMode === opt.key }"
            @click="setDefaultVfsMode(opt.key)"
          >
            <span>{{ opt.label }}</span>
          </button>
        </div>
        <div class="switch-extra">
          <button
            class="sync-all-btn tactile-press"
            @click="applyGlobalVfsModeToAllRoutes(settingsStore.defaultVfsMode)"
          >
            <RefreshCw :size="12" />
            <span>{{ t('settings.syncAllBtn') }}</span>
          </button>
        </div>
      </div>

      <div class="switch-card">
        <div
          class="switch-row tactile-press"
          @click="setEngineSetting('autoRestartOnSave', !settingsStore.autoRestartOnSave)"
        >
          <div class="mf-switch" :class="{ on: settingsStore.autoRestartOnSave }">
            <div class="mf-switch-thumb"></div>
          </div>
          <div class="switch-copy">
            <div class="switch-title">{{ t('settings.autoRestartTitle') }}</div>
            <div class="switch-desc">{{ t('settings.autoRestartDesc') }}</div>
          </div>
        </div>
      </div>
    </div>

    <!-- 3. 新安装应用自动加入伪装（Linux inotify 零耗电托管） -->
    <div class="settings-group liquid-glass" v-touch-glass>
      <div class="group-head-row">
        <div class="group-title">
          <Bot :size="15" />
          <span>{{ t('settings.secAutoSpoof') }}</span>
        </div>
        <span
          class="watcher-pill"
          :class="{ running: mirageStore.watcherStatus.running }"
        >
          {{
            mirageStore.watcherStatus.running
              ? t('settings.watcherRunning', { pid: mirageStore.watcherStatus.pid })
              : t('settings.watcherStopped')
          }}
        </span>
      </div>

      <div class="switch-card">
        <div
          class="switch-row tactile-press"
          @click="patchAutoSpoof({ enabled: !mirageStore.autoSpoof.enabled })"
        >
          <div class="mf-switch" :class="{ on: mirageStore.autoSpoof.enabled }">
            <div class="mf-switch-thumb"></div>
          </div>
          <div class="switch-copy">
            <div class="switch-title">{{ t('settings.autoSpoofEnable') }}</div>
            <div class="switch-desc">{{ t('settings.autoSpoofDesc') }}</div>
          </div>
        </div>

        <div
          v-if="mirageStore.autoSpoof.enabled && !mirageStore.watcherStatus.running"
          class="switch-extra"
        >
          <button class="sync-all-btn tactile-press" @click="ensureWatcherRunningViaCli()">
            <RefreshCw :size="12" />
            <span>{{ t('settings.watcherStartBtn') }}</span>
          </button>
        </div>
      </div>

      <template v-if="mirageStore.autoSpoof.enabled">
        <div class="setting-block">
          <div class="setting-label">{{ t('settings.autoSpoofTpl') }}</div>
          <LiquidSelect
  :model-value="mirageStore.autoSpoof.tplId"
  :options="autoTplOptions"
  @update:model-value="(v) => patchAutoSpoof({ tplId: v }, true)"
/>
        </div>

        <div class="setting-block">
          <div class="setting-label">{{ t('settings.autoSpoofSwitches') }}</div>
          <div class="cap-chip-wrap">
            <button
              v-for="cap in autoCapSwitches"
              :key="cap.key"
              class="cap-chip tactile-press"
              :class="{ on: mirageStore.autoSpoof[cap.key], risky: cap.risky }"
              @click="toggleAutoCapability(cap.key)"
            >
              {{ cap.label }}
            </button>
          </div>
        </div>

        <div v-if="autoHasPropDomain" class="setting-block">
          <div class="setting-label">{{ t('settingsView.autoPropModeLabel') }}</div>
          <div class="segmented-row">
            <button
              v-for="opt in propModeOptions"
              :key="opt.key"
              class="seg-btn tactile-press"
              :class="{ active: mirageStore.autoSpoof.propMode === opt.key }"
              @click="patchAutoSpoof({ propMode: opt.key }, true)"
            >
              <span>{{ opt.label }}</span>
            </button>
          </div>
        </div>

        <div v-if="autoHasFileDomain" class="setting-block">
          <div class="setting-label">{{ t('settingsView.autoVfsModeLabel') }}</div>
          <div class="segmented-row">
            <button
              v-for="opt in vfsModeOptions"
              :key="opt.key"
              class="seg-btn tactile-press"
              :class="{ active: mirageStore.autoSpoof.vfsMode === opt.key }"
              @click="patchAutoSpoof({ vfsMode: opt.key }, true)"
            >
              <span>{{ opt.label }}</span>
            </button>
          </div>
        </div>

        <div v-if="mirageStore.autoSpoof.cpu" class="setting-block">
          <div class="setting-label">{{ t('settingsView.autoCpuModeLabel') }}</div>
          <div class="segmented-row two-col">
            <button
              v-for="opt in cpuModeOptions"
              :key="opt.key"
              class="seg-btn tactile-press"
              :class="{ active: mirageStore.autoSpoof.cpuMode === opt.key }"
              @click="patchAutoSpoof({ cpu: true, cpuMode: opt.key }, true)"
            >
              <span>{{ opt.label }}</span>
            </button>
          </div>
        </div>

        <div v-if="mirageStore.autoSpoof.gl" class="setting-block">
          <div class="setting-label">{{ t('settingsView.autoGpuModeLabel') }}</div>
          <div class="segmented-row two-col">
            <button
              v-for="opt in gpuModeOptions"
              :key="opt.key"
              class="seg-btn tactile-press"
              :class="{ active: mirageStore.autoSpoof.gpuMode === opt.key }"
              @click="patchAutoSpoof({ gl: true, gpuMode: opt.key }, true)"
            >
              <span>{{ opt.label }}</span>
            </button>
          </div>
        </div>

        <div class="setting-block">
          <div class="setting-label">{{ t('settingsView.autoScopeLabel') }}</div>
          <div class="segmented-row">
            <button
              v-for="opt in autoScopeOptions"
              :key="opt.key"
              class="seg-btn tactile-press"
              :class="{ active: mirageStore.autoSpoof.processScope === opt.key }"
              @click="patchAutoSpoof({ processScope: opt.key }, true)"
            >
              <span>{{ opt.label }}</span>
            </button>
          </div>
        </div>

        <div class="setting-block">
          <div class="setting-label">{{ t('settings.autoSpoofExcludes') }}</div>
          <div class="exclude-input-row">
            <input
              v-model="excludeInput"
              type="text"
              class="liquid-input"
              :placeholder="t('settings.autoSpoofExcludePlaceholder')"
              @keyup.enter="addExcludePackage"
            />
            <button class="exclude-add-btn tactile-press" @click="addExcludePackage">
              <Plus :size="14" />
              <span>{{ t('settings.autoSpoofAddBtn') }}</span>
            </button>
          </div>
          <div v-if="mirageStore.autoSpoof.excludePackages.length > 0" class="exclude-chips">
            <span
              v-for="pkg in mirageStore.autoSpoof.excludePackages"
              :key="pkg"
              class="exclude-chip"
            >
              <span>{{ pkg }}</span>
              <button
                class="exclude-del"
                :aria-label="t('settingsView.removeBtn')"
                @click="removeExcludePackage(pkg)"
              >
                <X :size="11" />
              </button>
            </span>
          </div>
          <p class="exclude-note">{{ t('settingsView.excludeSafetyNote') }}</p>
        </div>
      </template>
    </div>

    <!-- 4. 数据备份与一键还原 -->
    <div class="settings-group liquid-glass" v-touch-glass>
      <div class="group-title">
        <Database :size="15" />
        <span>{{ t('settingsView.secBackup') }}</span>
      </div>

      <div class="backup-grid">
        <button class="backup-card tactile-press" @click="exportBackupViaCli()">
          <div class="row-ico repo">
            <Download :size="16" />
          </div>
          <div class="row-copy">
            <div class="row-title">{{ t('settingsView.backupExportTitle') }}</div>
            <div class="row-desc">{{ t('settingsView.backupExportDesc') }}</div>
          </div>
        </button>

        <button class="backup-card tactile-press" @click="openRestoreDialog">
          <div class="row-ico bundle">
            <Upload :size="16" />
          </div>
          <div class="row-copy">
            <div class="row-title">{{ t('settingsView.backupImportTitle') }}</div>
            <div class="row-desc">{{ t('settingsView.backupImportDesc') }}</div>
          </div>
        </button>
      </div>
    </div>

    <!-- 5. 诊断、红队自检与关于 -->
    <div class="settings-group liquid-glass" v-touch-glass>
      <div class="group-title">
        <Radar :size="15" />
        <span>{{ t('settings.secTools') }}</span>
      </div>

      <button class="action-row tactile-press" @click="auditModalOpen = true; triggerHaptic('light')">
        <div class="row-ico audit">
          <ShieldCheck :size="16" />
        </div>
        <div class="row-copy">
          <div class="row-title">{{ t('settingsView.auditEntryTitle') }}</div>
          <div class="row-desc">{{ t('settingsView.auditEntryDesc') }}</div>
        </div>
        <ChevronRight :size="16" class="row-arrow" />
      </button>

      <button class="action-row tactile-press" @click="emit('open-probe')">
        <div class="row-ico probe">
          <Radar :size="16" />
        </div>
        <div class="row-copy">
          <div class="row-title">{{ t('settings.probeEntryTitle') }}</div>
          <div class="row-desc">{{ t('settings.probeEntryDesc') }}</div>
        </div>
        <ChevronRight :size="16" class="row-arrow" />
      </button>

      <button class="action-row tactile-press" @click="exportDiagnosticBundleViaCli()">
        <div class="row-ico bundle">
          <FileArchive :size="16" />
        </div>
        <div class="row-copy">
          <div class="row-title">{{ t('settings.diagBundleTitle') }}</div>
          <div class="row-desc">{{ t('settings.diagBundleDesc') }}</div>
        </div>
        <ChevronRight :size="16" class="row-arrow" />
      </button>

      <button class="action-row tactile-press" @click="emit('check-update')">
        <div class="row-ico ota">
          <ArrowUpCircle :size="16" />
        </div>
        <div class="row-copy">
          <div class="row-title">
            {{ t('settings.otaEntryTitle') }}
            <span v-if="mirageStore.updateInfo.hasUpdate" class="new-dot">
              v{{ mirageStore.updateInfo.latestVersion }}
            </span>
          </div>
          <div class="row-desc">
            {{ t('settings.otaEntryDesc', { ver: mirageStore.version, code: mirageStore.versionCode }) }}
          </div>
        </div>
        <ChevronRight :size="16" class="row-arrow" />
      </button>

      <button class="action-row tactile-press" @click="openRepo">
        <div class="row-ico repo">
          <ExternalLink :size="16" />
        </div>
        <div class="row-copy">
          <div class="row-title">{{ t('settings.repoEntryTitle') }}</div>
          <div class="row-desc">{{ t('settings.repoEntryDesc') }}</div>
        </div>
        <ChevronRight :size="16" class="row-arrow" />
      </button>
    </div>

    <!-- 备份还原弹窗 -->
    <Teleport to="body">
      <Transition name="view-morph">
        <div v-if="showRestoreModal" class="modal-overlay" @click.self="showRestoreModal = false">
          <div class="restore-dialog liquid-glass liquid-glass-elevated">
            <div class="dlg-head">
              <h3>{{ t('settingsView.restoreModalTitle') }}</h3>
              <button class="icon-close tactile-press" @click="showRestoreModal = false">
                <X :size="16" />
              </button>
            </div>

            <div class="segmented-row two-col">
              <button
                class="seg-btn tactile-press"
                :class="{ active: restoreMode === 'merge' }"
                @click="restoreMode = 'merge'"
              >
                {{ t('settingsView.restoreModeMerge') }}
              </button>
              <button
                class="seg-btn tactile-press"
                :class="{ active: restoreMode === 'replace' }"
                @click="restoreMode = 'replace'"
              >
                {{ t('settingsView.restoreModeReplace') }}
              </button>
            </div>

            <p class="restore-hint">
              {{
                restoreMode === 'merge'
                  ? t('settingsView.restoreHintMerge')
                  : t('settingsView.restoreHintReplace')
              }}
            </p>

            <input
              ref="backupFileInputRef"
              type="file"
              accept=".json,application/json,*/*"
              hidden
              @change="handleBackupFileSelect"
            />
            <button class="drop-btn tactile-press" @click="backupFileInputRef?.click()">
              <FileUp :size="16" />
              <span>{{ t('settingsView.restoreSelectFileBtn') }}</span>
            </button>

            <textarea
              v-model="restoreJsonText"
              rows="6"
              class="liquid-textarea mono-area"
              :placeholder="t('settingsView.restoreJsonPlaceholder')"
            ></textarea>

            <div class="dlg-actions">
              <button class="btn-liquid-ghost tactile-press" @click="showRestoreModal = false">
                {{ t('settingsView.cancelBtn') }}
              </button>
              <button
                class="btn-liquid tactile-press"
                :disabled="restoreBusy"
                @click="confirmBackupRestore"
              >
                {{
                  restoreBusy
                    ? t('settingsView.restoringBtn')
                    : restoreMode === 'replace'
                    ? t('settingsView.confirmReplaceBtn')
                    : t('settingsView.confirmMergeBtn')
                }}
              </button>
            </div>
          </div>
        </div>
      </Transition>
    </Teleport>

    <!-- 内核红队自检台 -->
    <RedTeamAuditModal
      :open="auditModalOpen"
      @close="auditModalOpen = false"
    />
  </section>
</template>

<style scoped>
.settings-view {
  display: flex;
  flex-direction: column;
  gap: 14px;
}

.settings-group {
  padding: 15px;
  display: flex;
  flex-direction: column;
  gap: 13px;
}

.group-head-row {
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: 6px;
}

.group-title {
  display: flex;
  align-items: center;
  gap: 7px;
  font-size: 13.5px;
  font-weight: 800;
  color: var(--accent-secondary);
}

.watcher-pill {
  font-size: 10px;
  font-weight: 700;
  padding: 2.5px 8px;
  border-radius: 999px;
  color: var(--text-muted);
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
}

.watcher-pill.running {
  color: #10b981;
  background: rgba(16, 185, 129, 0.14);
  border-color: rgba(16, 185, 129, 0.36);
}

.setting-block {
  display: flex;
  flex-direction: column;
  gap: 8px;
}

.setting-label {
  display: flex;
  align-items: center;
  gap: 6px;
  font-size: 12px;
  font-weight: 700;
  color: var(--text-secondary);
}

.segmented-row {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 5px;
  padding: 4px;
  border-radius: 14px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
}

.segmented-row.two-col {
  grid-template-columns: repeat(2, minmax(0, 1fr));
}

.seg-btn {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  gap: 4px;
  padding: 8px 4px;
  border-radius: 10px;
  font-size: 11.5px;
  font-weight: 700;
  color: var(--text-secondary);
  background: transparent;
  border: 1px solid transparent;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.seg-btn.active {
  color: #ffffff;
  background: linear-gradient(135deg, var(--accent-primary), var(--accent-secondary));
  border-color: rgba(255, 255, 255, 0.28);
  box-shadow: 0 4px 12px -2px rgba(var(--accent-primary-rgb), 0.45);
}

.swatch-row {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 12px;
  padding: 4px 2px;
}

.swatch-dot {
  width: 30px;
  height: 30px;
  border-radius: 50%;
  border: 2px solid transparent;
  box-shadow: 0 4px 12px rgba(0, 0, 0, 0.28);
}

.swatch-dot.active {
  border-color: var(--text-primary);
  transform: scale(1.14);
}

.switch-card {
  border-radius: 16px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  padding: 12px;
  display: flex;
  flex-direction: column;
  gap: 10px;
}

.switch-row {
  display: flex;
  align-items: center;
  gap: 12px;
}

.switch-copy {
  flex: 1;
  min-width: 0;
}

.switch-title {
  font-size: 13px;
  font-weight: 700;
  color: var(--text-primary);
}

.switch-desc {
  font-size: 11px;
  color: var(--text-secondary);
  margin-top: 3px;
  line-height: 1.45;
}

.switch-extra {
  display: flex;
  justify-content: flex-end;
  padding-top: 8px;
  border-top: 1px dashed var(--glass-border);
}

.sync-all-btn {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  padding: 5px 10px;
  border-radius: 9px;
  font-size: 11px;
  font-weight: 700;
  background: rgba(var(--accent-primary-rgb), 0.14);
  color: var(--accent-primary);
  border: 1px solid rgba(var(--accent-primary-rgb), 0.34);
}

.cap-chip-wrap {
  display: flex;
  flex-wrap: wrap;
  gap: 6px;
}

.cap-chip {
  padding: 6px 11px;
  border-radius: 10px;
  font-size: 11.5px;
  font-weight: 700;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-secondary);
}

.cap-chip.risky {
  border-color: rgba(244, 63, 94, 0.32);
}

.cap-chip.on {
  color: #fff;
  background: linear-gradient(135deg, var(--accent-primary), var(--accent-secondary));
  border-color: rgba(255, 255, 255, 0.25);
}

.cap-chip.risky.on {
  background: linear-gradient(135deg, #f43f5e, #f59e0b);
  border-color: rgba(255, 255, 255, 0.25);
}

.exclude-input-row {
  display: flex;
  gap: 7px;
}

.exclude-add-btn {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  padding: 0 12px;
  border-radius: 12px;
  font-size: 12px;
  font-weight: 700;
  color: var(--accent-primary);
  background: rgba(var(--accent-primary-rgb), 0.14);
  border: 1px solid rgba(var(--accent-primary-rgb), 0.34);
  flex-shrink: 0;
}

.exclude-chips {
  display: flex;
  flex-wrap: wrap;
  gap: 6px;
}

.exclude-chip {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  padding: 4px 8px;
  border-radius: 9px;
  font-size: 11px;
  font-weight: 600;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-primary);
}

.exclude-del {
  background: transparent;
  border: none;
  color: var(--text-muted);
  display: inline-flex;
  align-items: center;
  padding: 1px;
}

.exclude-note {
  font-size: 10.5px;
  color: var(--text-muted);
  line-height: 1.45;
}

.backup-grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 9px;
}

@media (max-width: 460px) {
  .backup-grid {
    grid-template-columns: 1fr;
  }
}

.backup-card {
  display: flex;
  align-items: center;
  gap: 11px;
  padding: 12px;
  border-radius: 16px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  text-align: left;
  color: var(--text-primary);
}

.action-row {
  display: flex;
  align-items: center;
  gap: 11px;
  width: 100%;
  padding: 11px 12px;
  border-radius: 16px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  text-align: left;
  color: var(--text-primary);
}

.row-ico {
  width: 34px;
  height: 34px;
  border-radius: 11px;
  display: flex;
  align-items: center;
  justify-content: center;
  flex-shrink: 0;
}

.row-ico.audit {
  background: rgba(16, 185, 129, 0.16);
  color: #10b981;
  border: 1px solid rgba(16, 185, 129, 0.36);
}

.row-ico.probe {
  background: rgba(244, 63, 94, 0.16);
  color: #f43f5e;
  border: 1px solid rgba(244, 63, 94, 0.32);
}

.row-ico.bundle {
  background: rgba(var(--accent-primary-rgb), 0.16);
  color: var(--accent-primary);
  border: 1px solid rgba(var(--accent-primary-rgb), 0.34);
}

.row-ico.ota {
  background: rgba(var(--accent-secondary-rgb), 0.16);
  color: var(--accent-secondary);
  border: 1px solid rgba(var(--accent-secondary-rgb), 0.34);
}

.row-ico.repo {
  background: rgba(16, 185, 129, 0.16);
  color: #10b981;
  border: 1px solid rgba(16, 185, 129, 0.34);
}

.row-copy {
  flex: 1;
  min-width: 0;
}

.row-title {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 7px;
  font-size: 13px;
  font-weight: 700;
}

.row-desc {
  font-size: 11px;
  color: var(--text-secondary);
  margin-top: 2px;
  line-height: 1.4;
}

.new-dot {
  font-size: 10px;
  font-weight: 800;
  padding: 1px 6px;
  border-radius: 6px;
  background: rgba(245, 158, 11, 0.2);
  color: #f59e0b;
  border: 1px solid rgba(245, 158, 11, 0.45);
}

.row-arrow {
  color: var(--text-muted);
  flex-shrink: 0;
}

.modal-overlay {
  position: fixed;
  inset: 0;
  background: rgba(3, 5, 12, 0.68);
  backdrop-filter: blur(10px);
  display: flex;
  align-items: center;
  justify-content: center;
  padding: 16px;
  z-index: 205;
}

.restore-dialog {
  width: 100%;
  max-width: 460px;
  padding: 18px;
  border-radius: 24px;
  display: flex;
  flex-direction: column;
  gap: 11px;
}

.dlg-head {
  display: flex;
  justify-content: space-between;
  align-items: center;
  gap: 8px;
}

.dlg-head h3 {
  font-size: 15px;
  font-weight: 800;
}

.icon-close {
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-primary);
  width: 30px;
  height: 30px;
  border-radius: 9px;
  display: flex;
  align-items: center;
  justify-content: center;
}

.restore-hint {
  font-size: 11.5px;
  color: var(--text-secondary);
  line-height: 1.45;
}

.drop-btn {
  display: flex;
  align-items: center;
  justify-content: center;
  gap: 7px;
  padding: 11px;
  border-radius: 13px;
  border: 1.5px dashed rgba(var(--accent-primary-rgb), 0.5);
  background: rgba(var(--accent-primary-rgb), 0.08);
  color: var(--accent-primary);
  font-size: 12px;
  font-weight: 700;
}

.mono-area {
  font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
  font-size: 11px;
}

.dlg-actions {
  display: flex;
  justify-content: flex-end;
  gap: 8px;
  margin-top: 2px;
}

@media (max-width: 360px) {
  .seg-btn {
    font-size: 10.5px;
    padding: 7px 3px;
  }
}
</style>
