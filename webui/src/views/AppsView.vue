<!--
SPDX-License-Identifier: GPL-3.0-only
Copyright (c) 2025-2026 jjh138792
MirageForge: https://github.com/jjh138792/MirageForge
-->

<script setup lang="ts">
import { ref, computed } from 'vue';
import {
  Search,
  RefreshCw,
  ChevronRight,
  Cpu,
  ShieldCheck,
  Sparkles,
  Activity,
  Check,
  Layers,
  Sliders,
  Zap,
  Trash2,
  X,
  AlertTriangle,
} from 'lucide-vue-next';
import AppDetailEditor from '../components/AppDetailEditor.vue';
import RedTeamAuditModal from '../components/RedTeamAuditModal.vue';
import { useI18n } from '../i18n';
import { showToast, triggerHaptic, type InstalledAppInfo } from '../bridge/ksu-io';
import {
  mirageStore,
  settingsStore,
  reloadAppList,
  isAppOverridesEmpty,
  hasAnyPropDomain,
  hasAnyFileDomain,
  normalizeAppRoute,
  batchUpdateRoutesViaCli,
  batchRemoveRoutesViaCli,
  batchRestartAppsViaCli,
  type AppRoute,
  type CpuSpoofMode,
  type GpuSpoofMode,
  type ProcessScope,
  type PropSpoofMode,
  type RuntimeStatusEntry,
  type VfsSpoofMode,
} from '../store/mirageStore';
import LiquidSelect, { type LiquidSelectOption } from '../components/LiquidSelect.vue';

const { t } = useI18n();
const searchQuery = ref('');
const filterMode = ref<'all' | 'configured'>('all');
const selectedApp = ref<InstalledAppInfo | null>(null);

// 红队自检弹窗状态
const auditModalOpen = ref(false);
const auditInitialPkg = ref('');

// 批量管理状态
const batchMode = ref(false);
const batchSelection = ref<Record<string, boolean>>({});
const batchBusy = ref(false);

// 批量绑模板弹窗
const showBatchTplModal = ref(false);
const batchTplId = ref('');
const batchRestartAfter = ref(false);

// 批量改策略弹窗
const showBatchPolicyModal = ref(false);
const batchPropMode = ref<'keep' | PropSpoofMode>('keep');
const batchVfsMode = ref<'keep' | VfsSpoofMode>('keep');
const batchCpuMode = ref<'keep' | CpuSpoofMode>('keep');
const batchGpuMode = ref<'keep' | GpuSpoofMode>('keep');
const batchProcessScope = ref<'keep' | ProcessScope>('keep');

const activeCount = computed(() => Object.keys(mirageStore.appRoutes).length);
const templateList = computed(() => Object.values(mirageStore.templates));
const batchTplOptions = computed<LiquidSelectOption[]>(() =>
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

const batchPropModeOptions = computed<LiquidSelectOption[]>(() => [
  { value: 'keep', label: t('appsView.optKeep'), muted: true },
  { value: 'cow', label: t('appsView.optPropCow') },
  { value: 'mount_ns', label: t('appsView.optPropMountNs') },
  { value: 'hook', label: t('appsView.optPropHook') },
]);

const batchVfsModeOptions = computed<LiquidSelectOption[]>(() => [
  { value: 'keep', label: t('appsView.optKeep'), muted: true },
  { value: 'mount_ns', label: t('appsView.optVfsMountNs') },
  { value: 'plt', label: t('appsView.optVfsPlt') },
  { value: 'off', label: t('appsView.optVfsOff') },
]);

const batchCpuModeOptions = computed<LiquidSelectOption[]>(() => [
  { value: 'keep', label: t('appsView.optKeep'), muted: true },
  { value: 'minimal', label: t('appsView.optCpuMinimal') },
  { value: 'auto', label: t('appsView.optCpuAuto') },
]);

const batchGpuModeOptions = computed<LiquidSelectOption[]>(() => [
  { value: 'keep', label: t('appsView.optKeep'), muted: true },
  { value: 'safe', label: t('appsView.optGpuSafe') },
  { value: 'full', label: t('appsView.optGpuFull') },
]);

const batchScopeOptions = computed<LiquidSelectOption[]>(() => [
  { value: 'keep', label: t('appsView.optKeep'), muted: true },
  { value: 'smart', label: t('appsView.optScopeSmart') },
  { value: 'main_only', label: t('appsView.optScopeMain') },
  { value: 'all', label: t('appsView.optScopeAll') },
]);

const filteredApps = computed(() => {
  const q = searchQuery.value.trim().toLowerCase();
  return mirageStore.installedApps.filter((app) => {
    const route = mirageStore.appRoutes[app.packageName];
    if (filterMode.value === 'configured' && !route) return false;
    if (!q) return true;
    const tplName = route ? mirageStore.templates[route.tplId]?.name || '' : '';
    return (
      app.packageName.toLowerCase().includes(q) ||
      app.appLabel.toLowerCase().includes(q) ||
      tplName.toLowerCase().includes(q)
    );
  });
});

const selectedPkgs = computed(() =>
  Object.entries(batchSelection.value)
    .filter(([, checked]) => checked)
    .map(([pkg]) => pkg)
);

function getSpoofedTemplateName(pkg: string): string {
  const r = mirageStore.appRoutes[pkg];
  if (!r) return '';
  return mirageStore.templates[r.tplId]?.name || r.tplId;
}

function getRouteSummaryBadges(pkg: string): string[] {
  const r = mirageStore.appRoutes[pkg];
  if (!r) return [];
  const tags: string[] = [];
  if (hasAnyPropDomain(r)) {
    const modeTxt = r.propMode === 'mount_ns' ? 'MountNS' : r.propMode === 'cow' ? 'COW' : 'Hook';
    tags.push(t('appsView.badgeProp', { mode: modeTxt }));
  }
  if (r.cpu) {
    tags.push(r.cpuMode === 'auto' ? t('appsView.badgeCpuFull') : t('appsView.badgeCpuMin'));
  }
  if (r.gl) {
    tags.push(r.gpuMode === 'full' ? t('appsView.badgeGpuFull') : t('appsView.badgeGpuSafe'));
  }
  if (r.mem) {
    tags.push(t('appsView.badgeMem'));
  }
  if (hasAnyFileDomain(r)) {
    if (r.vfsMode === 'mount_ns') tags.push(t('appsView.badgeFileMountNs'));
    else if (r.vfsMode === 'plt') tags.push(t('appsView.badgeFilePlt'));
    else tags.push(t('appsView.badgeFileOff'));
  }
  if (r.hdrSpoof) tags.push('HDR');
  if (r.refreshRate >= 90) tags.push(`${r.refreshRate}Hz`);
  if (r.processScope === 'main_only') tags.push(t('appsView.badgeScopeMain'));
  else if (r.processScope === 'all') tags.push(t('appsView.badgeScopeAll'));
  else if (r.processScope === 'custom') tags.push(t('appsView.badgeScopeCustom'));
  if (!isAppOverridesEmpty(r.overrides)) tags.push(t('appsView.badgeOverrides'));
  if (r.probe) tags.push('Trace');
  return tags;
}

function getRuntimeSummary(pkg: string): { text: string; zeroRes: boolean; degraded: boolean } | null {
  const st: RuntimeStatusEntry | undefined = mirageStore.runtimeStatus[pkg];
  if (!st || !st.timestamp) return null;
  const parts: string[] = [];
  if (st.propEff && st.propEff !== 'off') {
    const label = st.propEff === 'mount_ns' ? 'MountNS' : st.propEff === 'cow' ? 'COW' : 'Hook';
    const ins = st.propInserted > 0 ? `,+${st.propInserted}` : '';
    parts.push(`${label}(${st.propVerified}${ins})`);
  }
  if (st.vfsRequested > 0) {
    parts.push(`VFS ${st.vfsMounted}/${st.vfsRequested}`);
  }
  if (st.liveNodes > 0) {
    parts.push(t('appsView.rtLiveShort', { count: st.liveNodes }));
  }
  if (parts.length === 0) return null;
  const degraded = Boolean(st.propReq && st.propReq !== 'off' && st.propReq !== st.propEff);
  return {
    text: parts.join(' · '),
    zeroRes: Boolean(st.zeroResidence),
    degraded,
  };
}

function toggleBatchMode() {
  triggerHaptic('light');
  batchMode.value = !batchMode.value;
  if (!batchMode.value) {
    batchSelection.value = {};
  }
}

function selectAllFiltered() {
  triggerHaptic('light');
  const allChecked =
    filteredApps.value.length > 0 &&
    filteredApps.value.every((a) => Boolean(batchSelection.value[a.packageName]));
  const next = { ...batchSelection.value };
  for (const app of filteredApps.value) {
    next[app.packageName] = !allChecked;
  }
  batchSelection.value = next;
}

function clearBatchSelection() {
  triggerHaptic('light');
  batchSelection.value = {};
}

function handleAppClick(app: InstalledAppInfo) {
  triggerHaptic('light');
  if (batchMode.value) {
    batchSelection.value = {
      ...batchSelection.value,
      [app.packageName]: !batchSelection.value[app.packageName],
    };
    return;
  }
  selectedApp.value = app;
}

function openAuditForPkg(pkg = '') {
  triggerHaptic('light');
  auditInitialPkg.value = pkg;
  auditModalOpen.value = true;
}

function openBatchBindModal() {
  if (selectedPkgs.value.length === 0) {
    showToast(t('appsView.toastSelectAppFirst'));
    return;
  }
  if (templateList.value.length === 0) {
    showToast(t('appsView.toastNeedOneTemplate'));
    return;
  }
  batchTplId.value = templateList.value[0].id;
  batchRestartAfter.value = settingsStore.autoRestartOnSave;
  showBatchTplModal.value = true;
}

async function confirmBatchBindTemplate() {
  if (!batchTplId.value || selectedPkgs.value.length === 0) return;
  batchBusy.value = true;
  const cnt = await batchUpdateRoutesViaCli(
    selectedPkgs.value,
    (_pkg, existing): AppRoute =>
      existing
        ? normalizeAppRoute({ ...existing, tplId: batchTplId.value })
        : normalizeAppRoute({
            tplId: batchTplId.value,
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
          }),
    batchRestartAfter.value
  );
  batchBusy.value = false;
  showBatchTplModal.value = false;
  triggerHaptic('success');
  showToast(t('appsView.toastBatchBound', { count: cnt }));
}

function openBatchPolicyModal() {
  if (selectedPkgs.value.length === 0) {
    showToast(t('appsView.toastSelectConfiguredFirst'));
    return;
  }
  const configuredCount = selectedPkgs.value.filter((p) => Boolean(mirageStore.appRoutes[p])).length;
  if (configuredCount === 0) {
    showToast(t('appsView.toastSelectedUnbound'));
    return;
  }
  batchPropMode.value = 'keep';
  batchVfsMode.value = 'keep';
  batchCpuMode.value = 'keep';
  batchGpuMode.value = 'keep';
  batchProcessScope.value = 'keep';
  batchRestartAfter.value = settingsStore.autoRestartOnSave;
  showBatchPolicyModal.value = true;
}

async function confirmBatchPolicy() {
  const targets = selectedPkgs.value.filter((p) => Boolean(mirageStore.appRoutes[p]));
  if (targets.length === 0) return;
  if (
    batchPropMode.value === 'keep' &&
    batchVfsMode.value === 'keep' &&
    batchCpuMode.value === 'keep' &&
    batchGpuMode.value === 'keep' &&
    batchProcessScope.value === 'keep'
  ) {
    showToast(t('appsView.toastPickOnePolicy'));
    return;
  }

  batchBusy.value = true;
  const cnt = await batchUpdateRoutesViaCli(
    targets,
    (_pkg, existing) => {
      if (!existing) return null;
      const next: AppRoute = { ...existing };
      if (batchPropMode.value !== 'keep') {
        if (!hasAnyPropDomain(next)) next.build = true;
        next.propMode = batchPropMode.value;
      }
      if (batchCpuMode.value !== 'keep') {
        const hadCpuOrMem = next.cpu || next.mem;
        next.cpu = true;
        next.cpuMode = batchCpuMode.value;
        if (!hadCpuOrMem && batchVfsMode.value === 'keep') {
          next.vfsMode = settingsStore.defaultVfsMode;
        }
      }
      if (batchGpuMode.value !== 'keep') {
        next.gl = true;
        next.gpuMode = batchGpuMode.value;
      }
      if (batchVfsMode.value !== 'keep') {
        next.vfsMode = batchVfsMode.value;
      }
      if (batchProcessScope.value !== 'keep') {
        next.processScope = batchProcessScope.value;
      }
      return normalizeAppRoute(next);
    },
    batchRestartAfter.value
  );
  batchBusy.value = false;
  showBatchPolicyModal.value = false;
  triggerHaptic('success');
  showToast(t('appsView.toastBatchPolicySynced', { count: cnt }));
}

async function handleBatchRestart() {
  if (selectedPkgs.value.length === 0) {
    showToast(t('appsView.toastSelectAppFirst'));
    return;
  }
  const installedMap = new Map(
    mirageStore.installedApps.map((a) => [a.packageName, a.installed !== false])
  );
  const restartable = selectedPkgs.value.filter((pkg) => installedMap.get(pkg) !== false);
  if (restartable.length === 0) {
    showToast(t('appsView.toastBatchNoInstalledToRestart'));
    return;
  }
  batchBusy.value = true;
  await batchRestartAppsViaCli(restartable);
  batchBusy.value = false;
}

async function handleBatchRestoreNative() {
  const targets = selectedPkgs.value.filter((p) => Boolean(mirageStore.appRoutes[p]));
  if (targets.length === 0) {
    showToast(t('appsView.toastAllAlreadyNative'));
    return;
  }
  batchBusy.value = true;
  const cnt = await batchRemoveRoutesViaCli(targets, settingsStore.autoRestartOnSave);
  batchBusy.value = false;
  triggerHaptic('medium');
  showToast(t('appsView.toastBatchRestoredNative', { count: cnt }));
}

async function toggleSystemApps() {
  triggerHaptic('light');
  mirageStore.includeSystemApps = !mirageStore.includeSystemApps;
  await reloadAppList();
}
</script>

<template>
  <section class="apps-view" :class="{ 'batch-pad': batchMode }">
    <!-- 1. 顶部大标题 + 生效数 + 红队自检快捷按钮 -->
    <div class="page-large-header">
      <div>
        <h1 class="page-large-title">{{ t('nav.apps') }}</h1>
      </div>
      <div class="header-right-pills">
        <button class="audit-entry-btn tactile-press" @click="openAuditForPkg('')">
          <ShieldCheck :size="13" />
          <span>{{ t('appsView.redTeamAuditBtn') }}</span>
        </button>
        <span class="active-badge">
          <span>{{ t('app.activeBadge', { count: activeCount }) }}</span>
        </span>
      </div>
    </div>

    <!-- 2. 搜索与过滤控制卡片 -->
    <div class="filter-panel liquid-glass" v-touch-glass>
      <div class="search-box">
        <Search :size="16" class="search-icon" />
        <input
          v-model="searchQuery"
          type="text"
          class="liquid-input search-input"
          :placeholder="t('apps.searchPlaceholder')"
        />
      </div>

      <div class="chip-row">
        <button
          class="filter-chip tactile-press"
          :class="{ active: filterMode === 'all' }"
          @click="filterMode = 'all'"
        >
          {{ t('apps.filterAll') }}
        </button>
        <button
          class="filter-chip tactile-press"
          :class="{ active: filterMode === 'configured' }"
          @click="filterMode = 'configured'"
        >
          {{ t('apps.filterConfigured') }} ({{ activeCount }})
        </button>
        <button
          class="filter-chip tactile-press"
          :class="{ active: mirageStore.includeSystemApps }"
          @click="toggleSystemApps"
        >
          {{ t('apps.sysApps') }}: {{ mirageStore.includeSystemApps ? 'ON' : 'OFF' }}
        </button>
        <button
          class="filter-chip tactile-press"
          :class="{ active: batchMode }"
          @click="toggleBatchMode"
        >
          <Layers :size="12" />
          <span>{{ batchMode ? t('appsView.exitBatchBtn') : t('appsView.batchManageBtn') }}</span>
        </button>
        <button class="filter-chip tactile-press" @click="reloadAppList()">
          <RefreshCw :size="12" :class="{ spinning: mirageStore.loading }" />
          <span>{{ t('apps.refreshBtn') }}</span>
        </button>
      </div>

      <!-- 批量模式顶部选择状态栏 -->
      <div v-if="batchMode" class="batch-subbar">
        <span class="batch-count-txt">{{ t('appsView.batchSelectedCount', { count: selectedPkgs.length }) }}</span>
        <div class="batch-sub-btns">
          <button class="sub-link tactile-press" @click="selectAllFiltered">
            {{ t('appsView.selectAllCurrent') }}
          </button>
          <button class="sub-link tactile-press" @click="clearBatchSelection">
            {{ t('appsView.clearSelection') }}
          </button>
        </div>
      </div>
    </div>

    <!-- 3. 应用长条列表 -->
    <div class="app-list">
      <div
        v-for="app in filteredApps"
        :key="app.packageName"
        class="app-strip liquid-glass tactile-press"
        :class="{
          spoofed: Boolean(mirageStore.appRoutes[app.packageName]),
          uninstalled: Boolean(mirageStore.appRoutes[app.packageName]) && app.installed === false,
          selected: batchMode && Boolean(batchSelection[app.packageName]),
        }"
        v-touch-glass
        @click="handleAppClick(app)"
      >
        <div
          v-if="batchMode"
          class="batch-check"
          :class="{ on: Boolean(batchSelection[app.packageName]) }"
        >
          <Check v-if="batchSelection[app.packageName]" :size="13" />
        </div>

        <div class="icon-shell" :class="{ muted: app.installed === false }">
          <span class="icon-fallback">{{ (app.appLabel || app.packageName).slice(0, 1).toUpperCase() }}</span>
          <img
            v-if="app.iconUrl && app.installed !== false"
            :src="app.iconUrl"
            class="app-icon-img"
            loading="lazy"
            onerror="this.style.display='none'"
            alt=""
          />
        </div>

        <div class="strip-body">
          <div class="strip-top">
            <span class="app-name">{{ app.appLabel }}</span>
            <span
              v-if="mirageStore.appRoutes[app.packageName] && app.installed === false"
              class="uninstalled-pill"
            >
              <AlertTriangle :size="10.5" />
              <span>{{ t('appsView.uninstalledBadge') }}</span>
            </span>
            <span v-else-if="app.versionName" class="app-ver">v{{ app.versionName }}</span>
          </div>

          <div class="app-pkg">{{ app.packageName }}</div>

          <div class="strip-template-line">
            <template v-if="mirageStore.appRoutes[app.packageName]">
              <span class="tpl-badge">
                <Sparkles :size="11" />
                <span class="tpl-badge-text">{{ getSpoofedTemplateName(app.packageName) }}</span>
              </span>
              <div class="mini-tags">
                <span
                  v-for="tag in getRouteSummaryBadges(app.packageName)"
                  :key="tag"
                  class="mini-tag"
                >
                  {{ tag }}
                </span>
              </div>

              <div
                v-if="app.installed !== false && getRuntimeSummary(app.packageName)"
                class="runtime-strip"
              >
                <span
                  class="rt-badge"
                  :class="{ warn: getRuntimeSummary(app.packageName)?.degraded }"
                >
                  <Activity :size="10" />
                  <span>{{ t('appsView.rtEffectivePrefix') }} {{ getRuntimeSummary(app.packageName)?.text }}</span>
                </span>
                <span v-if="getRuntimeSummary(app.packageName)?.zeroRes" class="rt-zero-tag">
                  {{ t('appsView.zeroResShort') }}
                </span>
              </div>
            </template>
            <span v-else class="native-label">
              <Cpu :size="11" />
              <span>{{ t('apps.nativeMode') }}</span>
            </span>
          </div>
        </div>

        <div v-if="!batchMode" class="strip-right-actions">
          <button
            v-if="mirageStore.appRoutes[app.packageName] && app.installed !== false"
            class="mini-audit-btn tactile-press"
            :title="t('appsView.auditBtnTitle')"
            @click.stop="openAuditForPkg(app.packageName)"
          >
            <ShieldCheck :size="14" />
          </button>
          <ChevronRight :size="17" class="strip-arrow" />
        </div>
      </div>

      <div v-if="!mirageStore.loading && filteredApps.length === 0" class="empty-box liquid-glass">
        {{ t('appsView.emptyBoxText') }}
      </div>
    </div>

    <!-- 4. 批量管理悬浮操作栏 -->
    <Teleport to="body">
      <Transition name="view-morph">
        <div v-if="batchMode" class="batch-float-dock liquid-glass liquid-glass-elevated">
          <button
            class="batch-act primary tactile-press"
            :disabled="batchBusy || selectedPkgs.length === 0"
            @click="openBatchBindModal"
          >
            <Layers :size="14" />
            <span>{{ t('appsView.batchBindBtn') }}</span>
          </button>
          <button
            class="batch-act tactile-press"
            :disabled="batchBusy || selectedPkgs.length === 0"
            @click="openBatchPolicyModal"
          >
            <Sliders :size="14" />
            <span>{{ t('appsView.batchPolicyBtn') }}</span>
          </button>
          <button
            class="batch-act tactile-press"
            :disabled="batchBusy || selectedPkgs.length === 0"
            @click="handleBatchRestart"
          >
            <Zap :size="14" />
            <span>{{ t('appsView.batchRestartBtn') }}</span>
          </button>
          <button
            class="batch-act danger tactile-press"
            :disabled="batchBusy || selectedPkgs.length === 0"
            @click="handleBatchRestoreNative"
          >
            <Trash2 :size="14" />
            <span>{{ t('appsView.batchRestoreBtn') }}</span>
          </button>
        </div>
      </Transition>
    </Teleport>

    <!-- 5. 批量绑定模板弹窗 -->
    <Teleport to="body">
      <Transition name="view-morph">
        <div v-if="showBatchTplModal" class="modal-overlay" @click.self="showBatchTplModal = false">
          <div class="batch-dialog liquid-glass liquid-glass-elevated">
            <div class="dlg-head">
              <h3>{{ t('appsView.batchBindModalTitle', { count: selectedPkgs.length }) }}</h3>
              <button class="icon-close tactile-press" @click="showBatchTplModal = false">
                <X :size="16" />
              </button>
            </div>
            <p class="dlg-sub">{{ t('appsView.batchBindModalDesc') }}</p>
            <LiquidSelect
              v-model="batchTplId"
              :options="batchTplOptions"
            />
            <label class="dlg-check">
              <input v-model="batchRestartAfter" type="checkbox" />
              <span>{{ t('appsView.batchRestartCheck') }}</span>
            </label>
            <div class="dlg-actions">
              <button class="btn-liquid-ghost tactile-press" @click="showBatchTplModal = false">
                {{ t('appsView.cancelBtn') }}
              </button>
              <button class="btn-liquid tactile-press" :disabled="batchBusy" @click="confirmBatchBindTemplate">
                {{ batchBusy ? t('appsView.runningBtn') : t('appsView.confirmBindBtn') }}
              </button>
            </div>
          </div>
        </div>
      </Transition>
    </Teleport>

    <!-- 6. 批量修改底层策略弹窗 -->
    <Teleport to="body">
      <Transition name="view-morph">
        <div v-if="showBatchPolicyModal" class="modal-overlay" @click.self="showBatchPolicyModal = false">
          <div class="batch-dialog liquid-glass liquid-glass-elevated">
            <div class="dlg-head">
              <h3>{{ t('appsView.batchPolicyModalTitle') }}</h3>
              <button class="icon-close tactile-press" @click="showBatchPolicyModal = false">
                <X :size="16" />
              </button>
            </div>
            <p class="dlg-sub">{{ t('appsView.batchPolicyModalDesc') }}</p>

            <div class="policy-grid">
              <div class="policy-field">
                <span>{{ t('appsView.fieldPropMode') }}</span>
                <LiquidSelect
                  :model-value="batchPropMode"
                  :options="batchPropModeOptions"
                  @update:model-value="(v) => (batchPropMode = v as 'keep' | PropSpoofMode)"
                />
              </div>

              <div class="policy-field">
                <span>{{ t('appsView.fieldVfsMode') }}</span>
                <LiquidSelect
                  :model-value="batchVfsMode"
                  :options="batchVfsModeOptions"
                  @update:model-value="(v) => (batchVfsMode = v as 'keep' | VfsSpoofMode)"
                />
              </div>

              <div class="policy-field">
                <span>{{ t('appsView.fieldCpuMode') }}</span>
                <LiquidSelect
                  :model-value="batchCpuMode"
                  :options="batchCpuModeOptions"
                  @update:model-value="(v) => (batchCpuMode = v as 'keep' | CpuSpoofMode)"
                />
              </div>

              <div class="policy-field">
                <span>{{ t('appsView.fieldGpuMode') }}</span>
                <LiquidSelect
                  :model-value="batchGpuMode"
                  :options="batchGpuModeOptions"
                  @update:model-value="(v) => (batchGpuMode = v as 'keep' | GpuSpoofMode)"
                />
              </div>

              <div class="policy-field">
                <span>{{ t('appsView.fieldProcessScope') }}</span>
                <LiquidSelect
                  :model-value="batchProcessScope"
                  :options="batchScopeOptions"
                  @update:model-value="(v) => (batchProcessScope = v as 'keep' | ProcessScope)"
                />
              </div>
            </div>

            <label class="dlg-check">
              <input v-model="batchRestartAfter" type="checkbox" />
              <span>{{ t('appsView.batchRestartCheck') }}</span>
            </label>
            <div class="dlg-actions">
              <button class="btn-liquid-ghost tactile-press" @click="showBatchPolicyModal = false">
                {{ t('appsView.cancelBtn') }}
              </button>
              <button class="btn-liquid tactile-press" :disabled="batchBusy" @click="confirmBatchPolicy">
                {{ batchBusy ? t('appsView.runningBtn') : t('appsView.applyBatchBtn') }}
              </button>
            </div>
          </div>
        </div>
      </Transition>
    </Teleport>

    <!-- 7. 独立应用配置全屏页 -->
    <AppDetailEditor
      :app="selectedApp"
      @close="selectedApp = null"
    />

    <!-- 8. 内核红队自检台 -->
    <RedTeamAuditModal
      :open="auditModalOpen"
      :initial-pkg="auditInitialPkg"
      @close="auditModalOpen = false"
    />
  </section>
</template>

<style scoped>
.apps-view {
  display: flex;
  flex-direction: column;
  gap: 12px;
}

.apps-view.batch-pad {
  padding-bottom: 84px;
}

.header-right-pills {
  display: flex;
  align-items: center;
  gap: 7px;
}

.audit-entry-btn {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  padding: 5.5px 10px;
  border-radius: 12px;
  font-size: 11.5px;
  font-weight: 700;
  background: rgba(var(--accent-secondary-rgb), 0.16);
  color: var(--accent-secondary);
  border: 1px solid rgba(var(--accent-secondary-rgb), 0.36);
}

.active-badge {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  padding: 5.5px 11px;
  border-radius: 12px;
  font-size: 11.5px;
  font-weight: 700;
  background: rgba(16, 185, 129, 0.16);
  color: #10b981;
  border: 1px solid rgba(16, 185, 129, 0.35);
}

.filter-panel {
  padding: 13px 14px;
}

.search-box {
  position: relative;
}

.search-icon {
  position: absolute;
  left: 13px;
  top: 50%;
  transform: translateY(-50%);
  color: var(--text-secondary);
}

.search-input {
  padding-left: 36px;
}

.chip-row {
  display: flex;
  flex-wrap: wrap;
  gap: 7px;
  margin-top: 10px;
}

.filter-chip {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  padding: 5.5px 12px;
  border-radius: 16px;
  font-size: 11.5px;
  font-weight: 700;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-secondary);
}

.filter-chip.active {
  background: rgba(var(--accent-primary-rgb), 0.22);
  color: var(--text-primary);
  border-color: var(--accent-primary);
}

.batch-subbar {
  display: flex;
  justify-content: space-between;
  align-items: center;
  margin-top: 10px;
  padding-top: 9px;
  border-top: 1px dashed var(--glass-border);
  font-size: 12px;
  color: var(--text-secondary);
}

.batch-count-txt {
  font-weight: 700;
  color: var(--text-primary);
}

.batch-sub-btns {
  display: flex;
  gap: 10px;
}

.sub-link {
  background: transparent;
  border: none;
  font-size: 11.5px;
  font-weight: 700;
  color: var(--accent-secondary);
}

.app-list {
  display: flex;
  flex-direction: column;
  gap: 9px;
}

.app-strip {
  width: 100%;
  padding: 12px 13px;
  border-radius: 20px;
  display: flex;
  align-items: center;
  gap: 12px;
  text-align: left;
  color: var(--text-primary);
  cursor: pointer;
}

.app-strip.spoofed {
  border-color: rgba(var(--accent-primary-rgb), 0.4);
}

.app-strip.uninstalled {
  opacity: 0.78;
  border-style: dashed;
  border-color: rgba(245, 158, 11, 0.44);
}

.app-strip.selected {
  border-color: var(--accent-secondary);
  background: rgba(var(--accent-secondary-rgb), 0.12);
}

.batch-check {
  width: 22px;
  height: 22px;
  border-radius: 7px;
  border: 1.5px solid var(--glass-border);
  display: flex;
  align-items: center;
  justify-content: center;
  flex-shrink: 0;
  background: var(--subcard-bg);
}

.batch-check.on {
  background: linear-gradient(135deg, var(--accent-primary), var(--accent-secondary));
  border-color: transparent;
  color: #fff;
}

.icon-shell {
  position: relative;
  width: 44px;
  height: 44px;
  border-radius: 13px;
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

.icon-shell.muted {
  background: rgba(148, 163, 184, 0.16);
}

.icon-fallback {
  font-size: 16px;
  font-weight: 800;
  color: var(--accent-primary);
}

.icon-shell.muted .icon-fallback {
  color: var(--text-muted);
}

.app-icon-img {
  position: absolute;
  inset: 0;
  width: 100%;
  height: 100%;
  object-fit: cover;
}

.strip-body {
  flex: 1;
  min-width: 0;
  display: flex;
  flex-direction: column;
  gap: 2.5px;
}

.strip-top {
  display: flex;
  align-items: center;
  gap: 6px;
}

.app-name {
  font-size: 14px;
  font-weight: 800;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.app-ver {
  font-size: 10.5px;
  color: var(--text-muted);
  flex-shrink: 0;
}

.uninstalled-pill {
  display: inline-flex;
  align-items: center;
  gap: 3.5px;
  font-size: 10px;
  font-weight: 800;
  padding: 1.5px 7px;
  border-radius: 7px;
  color: #f59e0b;
  background: rgba(245, 158, 11, 0.15);
  border: 1px solid rgba(245, 158, 11, 0.38);
  white-space: nowrap;
  flex-shrink: 0;
}

.app-pkg {
  font-size: 11px;
  color: var(--text-secondary);
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.strip-template-line {
  display: flex;
  flex-direction: column;
  gap: 5px;
  margin-top: 4px;
}

.tpl-badge {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  align-self: flex-start;
  max-width: 100%;
  padding: 3px 8px;
  border-radius: 8px;
  font-size: 11px;
  font-weight: 700;
  color: var(--accent-secondary);
  background: rgba(var(--accent-secondary-rgb), 0.14);
  border: 1px solid rgba(var(--accent-secondary-rgb), 0.34);
}

.tpl-badge-text {
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.mini-tags {
  display: flex;
  flex-wrap: wrap;
  gap: 4px;
}

.mini-tag {
  font-size: 9.5px;
  font-weight: 700;
  padding: 1px 6px;
  border-radius: 6px;
  background: rgba(var(--accent-primary-rgb), 0.14);
  color: var(--accent-primary);
}

.runtime-strip {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 5px;
  margin-top: 1px;
}

.rt-badge {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  font-size: 10px;
  font-weight: 700;
  padding: 1.5px 7px;
  border-radius: 6px;
  color: #10b981;
  background: rgba(16, 185, 129, 0.13);
  border: 1px solid rgba(16, 185, 129, 0.32);
}

.rt-badge.warn {
  color: #f59e0b;
  background: rgba(245, 158, 11, 0.13);
  border-color: rgba(245, 158, 11, 0.35);
}

.rt-zero-tag {
  font-size: 9.5px;
  font-weight: 800;
  padding: 1.5px 6px;
  border-radius: 6px;
  color: var(--accent-secondary);
  background: rgba(var(--accent-secondary-rgb), 0.13);
  border: 1px solid rgba(var(--accent-secondary-rgb), 0.32);
}

.native-label {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  font-size: 11px;
  font-weight: 600;
  color: var(--text-muted);
}

.strip-right-actions {
  display: flex;
  align-items: center;
  gap: 6px;
  flex-shrink: 0;
}

.mini-audit-btn {
  width: 30px;
  height: 30px;
  border-radius: 10px;
  display: flex;
  align-items: center;
  justify-content: center;
  color: #10b981;
  background: rgba(16, 185, 129, 0.14);
  border: 1px solid rgba(16, 185, 129, 0.32);
}

.strip-arrow {
  color: var(--text-muted);
  flex-shrink: 0;
}

.batch-float-dock {
  position: fixed;
  left: 14px;
  right: 14px;
  bottom: calc(var(--inset-bottom) + 14px);
  max-width: 520px;
  margin: 0 auto;
  z-index: 175;
  padding: 8px;
  border-radius: 22px;
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 6px;
}

.batch-act {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  gap: 4px;
  padding: 10px 4px;
  border-radius: 14px;
  font-size: 11.5px;
  font-weight: 800;
  color: var(--text-primary);
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  white-space: nowrap;
}

.batch-act.primary {
  color: #fff;
  background: linear-gradient(135deg, var(--accent-primary), var(--accent-secondary));
  border-color: rgba(255, 255, 255, 0.28);
}

.batch-act.danger {
  color: #f43f5e;
  background: rgba(244, 63, 94, 0.14);
  border-color: rgba(244, 63, 94, 0.35);
}

.batch-act:disabled {
  opacity: 0.45;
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

.batch-dialog {
  width: 100%;
  max-width: 440px;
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

.dlg-sub {
  font-size: 11.5px;
  color: var(--text-secondary);
  line-height: 1.45;
}

.policy-grid {
  display: flex;
  flex-direction: column;
  gap: 9px;
}

.policy-field {
  display: flex;
  flex-direction: column;
  gap: 4px;
  font-size: 11.5px;
  font-weight: 700;
  color: var(--text-secondary);
}

.dlg-check {
  display: flex;
  align-items: center;
  gap: 7px;
  font-size: 12px;
  color: var(--text-secondary);
}

.dlg-actions {
  display: flex;
  justify-content: flex-end;
  gap: 8px;
  margin-top: 4px;
}

.empty-box {
  padding: 26px 16px;
  text-align: center;
  font-size: 12.5px;
  color: var(--text-secondary);
}

.spinning {
  animation: spin 1s linear infinite;
}

@keyframes spin {
  from { transform: rotate(0deg); }
  to { transform: rotate(360deg); }
}
</style>
