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
  CheckSquare,
  Square,
  Layers,
  SlidersHorizontal,
  Zap,
  RotateCcw,
  ShieldCheck,
  X,
  Check,
  AlertTriangle,
} from 'lucide-vue-next';
import AppDetailEditor from '../components/AppDetailEditor.vue';
import RedTeamAuditModal from '../components/RedTeamAuditModal.vue';
import LiquidSelect, { type LiquidSelectOption } from '../components/LiquidSelect.vue';
import { useI18n } from '../i18n';
import { showToast, triggerHaptic, type InstalledAppInfo } from '../bridge/ksu-io';
import {
  mirageStore,
  settingsStore,
  reloadAppList,
  normalizeAppRoute,
  isAppOverridesEmpty,
  hasAnyPropDomain,
  hasAnyFileDomain,
  batchUpdateRoutesViaCli,
  batchRemoveRoutesViaCli,
  batchRestartAppsViaCli,
  type AppRoute,
  type CpuSpoofMode,
  type GpuSpoofMode,
  type ProcessScope,
  type PropSpoofMode,
  type VfsSpoofMode,
} from '../store/mirageStore';

const { t } = useI18n();

const searchQuery = ref('');
const editingApp = ref<InstalledAppInfo | null>(null);
const auditPkg = ref<string | null>(null);

// 批量管理状态
const batchMode = ref(false);
const selectedPkgs = ref<Set<string>>(new Set());
const batchWorking = ref(false);

// 批量绑定模板弹窗
const showBatchTplModal = ref(false);
const batchTplId = ref('');
const batchRestartAfter = ref(false);

// 批量修改底层策略弹窗
const showBatchPolicyModal = ref(false);
const batchPropMode = ref<'keep' | PropSpoofMode>('keep');
const batchVfsMode = ref<'keep' | VfsSpoofMode>('keep');
const batchCpuMode = ref<'keep' | CpuSpoofMode>('keep');
const batchGpuMode = ref<'keep' | GpuSpoofMode>('keep');
const batchProcessScope = ref<'keep' | ProcessScope>('keep');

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
  if (!q) return mirageStore.installedApps;
  return mirageStore.installedApps.filter((app) => {
    if (
      app.appLabel.toLowerCase().includes(q) ||
      app.packageName.toLowerCase().includes(q)
    ) {
      return true;
    }
    const r = mirageStore.appRoutes[app.packageName];
    if (r) {
      const tpl = mirageStore.templates[r.tplId];
      if (tpl && (tpl.name.toLowerCase().includes(q) || tpl.MODEL.toLowerCase().includes(q))) {
        return true;
      }
    }
    return false;
  });
});

const selectedList = computed(() => Array.from(selectedPkgs.value));

function getTplLabel(tplId: string): string {
  const tpl = mirageStore.templates[tplId];
  return tpl ? tpl.name || tpl.MODEL || tpl.id : tplId;
}

function getRouteSummaryBadges(r: AppRoute): string[] {
  const tags: string[] = [];
  if (hasAnyPropDomain(r)) {
    const pm =
      r.propMode === 'mount_ns'
        ? 'MountNS'
        : r.propMode === 'cow'
        ? t('appDetail.propModeCowShort')
        : 'Hook';
    tags.push(t('appsView.badgeProp', { mode: pm }));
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
  if (r.refreshRate >= 90) tags.push(`${r.refreshRate}Hz`);
  if (r.hdrSpoof) tags.push('HDR');
  if (r.processScope === 'main_only') tags.push(t('appsView.badgeScopeMain'));
  else if (r.processScope === 'all') tags.push(t('appsView.badgeScopeAll'));
  else if (r.processScope === 'custom') tags.push(t('appsView.badgeScopeCustom'));
  if (!isAppOverridesEmpty(r.overrides)) tags.push(t('appsView.badgeOverrides'));
  return tags;
}

async function toggleSystemApps() {
  triggerHaptic('light');
  mirageStore.includeSystemApps = !mirageStore.includeSystemApps;
  await reloadAppList();
}

function toggleBatchMode() {
  triggerHaptic('light');
  batchMode.value = !batchMode.value;
  if (!batchMode.value) {
    selectedPkgs.value = new Set();
  }
}

function toggleSelectPkg(pkg: string) {
  triggerHaptic('light');
  const next = new Set(selectedPkgs.value);
  if (next.has(pkg)) next.delete(pkg);
  else next.add(pkg);
  selectedPkgs.value = next;
}

function selectAllFiltered() {
  triggerHaptic('light');
  const next = new Set(selectedPkgs.value);
  for (const app of filteredApps.value) {
    next.add(app.packageName);
  }
  selectedPkgs.value = next;
}

function clearSelection() {
  triggerHaptic('light');
  selectedPkgs.value = new Set();
}

function handleAppRowClick(app: InstalledAppInfo) {
  if (batchMode.value) {
    toggleSelectPkg(app.packageName);
    return;
  }
  triggerHaptic('light');
  editingApp.value = app;
}

function openAuditModal(pkg: string) {
  triggerHaptic('light');
  auditPkg.value = pkg;
}

function openBatchBindModal() {
  if (selectedList.value.length === 0) {
    showToast(t('appsView.toastSelectAppFirst'));
    return;
  }
  if (templateList.value.length === 0) {
    showToast(t('appsView.toastNeedOneTemplate'));
    return;
  }
  batchTplId.value = templateList.value[0].id;
  batchRestartAfter.value = false;
  showBatchTplModal.value = true;
}

async function confirmBatchBindTemplate() {
  if (!batchTplId.value || batchWorking.value) return;
  batchWorking.value = true;
  const tplId = batchTplId.value;
  const count = await batchUpdateRoutesViaCli(
    selectedList.value,
    (_pkg, existing) =>
      existing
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
          }),
    batchRestartAfter.value
  );
  batchWorking.value = false;
  showBatchTplModal.value = false;
  triggerHaptic('success');
  showToast(t('appsView.toastBatchBound', { count }));
}

function openBatchPolicyModal() {
  const configuredSelected = selectedList.value.filter((p) => Boolean(mirageStore.appRoutes[p]));
  if (selectedList.value.length === 0) {
    showToast(t('appsView.toastSelectConfiguredFirst'));
    return;
  }
  if (configuredSelected.length === 0) {
    showToast(t('appsView.toastSelectedUnbound'));
    return;
  }
  batchPropMode.value = 'keep';
  batchVfsMode.value = 'keep';
  batchCpuMode.value = 'keep';
  batchGpuMode.value = 'keep';
  batchProcessScope.value = 'keep';
  batchRestartAfter.value = false;
  showBatchPolicyModal.value = true;
}

async function confirmBatchPolicy() {
  if (batchWorking.value) return;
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

  batchWorking.value = true;
  const count = await batchUpdateRoutesViaCli(
    selectedList.value,
    (_pkg, existing) => {
      if (!existing) return null;
      const draft: AppRoute = { ...existing };
      if (batchPropMode.value !== 'keep') draft.propMode = batchPropMode.value;
      if (batchVfsMode.value !== 'keep') draft.vfsMode = batchVfsMode.value;
      if (batchCpuMode.value !== 'keep') draft.cpuMode = batchCpuMode.value;
      if (batchGpuMode.value !== 'keep') draft.gpuMode = batchGpuMode.value;
      if (batchProcessScope.value !== 'keep') draft.processScope = batchProcessScope.value;
      return normalizeAppRoute(draft);
    },
    batchRestartAfter.value
  );
  batchWorking.value = false;
  showBatchPolicyModal.value = false;
  triggerHaptic('success');
  showToast(t('appsView.toastBatchPolicySynced', { count }));
}

async function handleBatchRestart() {
  if (selectedList.value.length === 0) {
    showToast(t('appsView.toastSelectAppFirst'));
    return;
  }
  const installedMap = new Map(
    mirageStore.installedApps.map((a) => [a.packageName, a.installed !== false])
  );
  const restartable = selectedList.value.filter((pkg) => installedMap.get(pkg) !== false);
  if (restartable.length === 0) {
    showToast(t('appsView.toastBatchNoInstalledToRestart'));
    return;
  }
  await batchRestartAppsViaCli(restartable);
}

async function handleBatchRestoreNative() {
  if (selectedList.value.length === 0) {
    showToast(t('appsView.toastSelectAppFirst'));
    return;
  }
  const configuredSelected = selectedList.value.filter((p) => Boolean(mirageStore.appRoutes[p]));
  if (configuredSelected.length === 0) {
    showToast(t('appsView.toastAllAlreadyNative'));
    return;
  }
  batchWorking.value = true;
  const count = await batchRemoveRoutesViaCli(configuredSelected, false);
  batchWorking.value = false;
  triggerHaptic('medium');
  showToast(t('appsView.toastBatchRestoredNative', { count }));
}
</script>

<template>
  <section class="apps-view" :class="{ 'has-batch-bar': batchMode }">
    <div class="page-large-header">
      <h1 class="page-large-title">{{ t('nav.apps') }}</h1>
    </div>

    <!-- 1. 搜索与工具栏 -->
    <div class="toolbar-card liquid-glass" v-touch-glass>
      <div class="search-row">
        <Search :size="15" class="search-ico" />
        <input
          v-model="searchQuery"
          type="text"
          class="search-input"
          :placeholder="t('apps.searchPlaceholder')"
        />
        <button
          v-if="searchQuery"
          class="clear-search tactile-press"
          @click="searchQuery = ''"
        >
          <X :size="14" />
        </button>
      </div>

      <div class="tool-pills">
        <button
          class="tool-pill tactile-press"
          :class="{ active: mirageStore.includeSystemApps }"
          @click="toggleSystemApps"
        >
          <span>{{ t('apps.showSystem') }}</span>
        </button>

        <button
          class="tool-pill tactile-press"
          :class="{ active: batchMode }"
          @click="toggleBatchMode"
        >
          <CheckSquare :size="13" />
          <span>{{ batchMode ? t('appsView.exitBatchBtn') : t('appsView.batchManageBtn') }}</span>
        </button>

        <button
          class="tool-pill icon-only tactile-press"
          :disabled="mirageStore.loading"
          @click="reloadAppList()"
        >
          <RefreshCw :size="13" :class="{ spinning: mirageStore.loading }" />
        </button>
      </div>
    </div>

    <!-- 2. 批量选择栏 -->
    <Transition name="view-morph">
      <div v-if="batchMode" class="batch-status-bar liquid-glass">
        <span class="batch-count">
          {{ t('appsView.batchSelectedCount', { count: selectedPkgs.size }) }}
        </span>
        <div class="batch-sel-btns">
          <button class="mini-pill tactile-press" @click="selectAllFiltered">
            {{ t('appsView.selectAllCurrent') }}
          </button>
          <button class="mini-pill tactile-press" @click="clearSelection">
            {{ t('appsView.clearSelection') }}
          </button>
        </div>
      </div>
    </Transition>

    <!-- 3. 应用列表 -->
    <div v-if="filteredApps.length === 0 && !mirageStore.loading" class="empty-box liquid-glass">
      <p>{{ t('appsView.emptyBoxText') }}</p>
    </div>

    <div v-else class="app-list">
      <article
        v-for="app in filteredApps"
        :key="app.packageName"
        class="app-card liquid-glass tactile-press"
        :class="{
          configured: Boolean(mirageStore.appRoutes[app.packageName]),
          uninstalled: Boolean(mirageStore.appRoutes[app.packageName]) && app.installed === false,
          selected: batchMode && selectedPkgs.has(app.packageName),
        }"
        @click="handleAppRowClick(app)"
      >
        <div v-if="batchMode" class="check-col">
          <component
            :is="selectedPkgs.has(app.packageName) ? CheckSquare : Square"
            :size="18"
            :class="{ checked: selectedPkgs.has(app.packageName) }"
          />
        </div>

        <div class="app-icon-shell" :class="{ muted: app.installed === false }">
          <span class="app-icon-fallback">
            {{ (app.appLabel || app.packageName).slice(0, 1).toUpperCase() }}
          </span>
          <img
            v-if="app.iconUrl && app.installed !== false"
            :src="app.iconUrl"
            class="app-icon"
            loading="lazy"
            onerror="this.style.display='none'"
            alt=""
          />
        </div>

        <div class="app-body">
          <div class="app-top-line">
            <h3 class="app-name">{{ app.appLabel }}</h3>
            <span
              v-if="mirageStore.appRoutes[app.packageName] && app.installed === false"
              class="uninstalled-pill"
            >
              <AlertTriangle :size="10.5" />
              <span>{{ t('appsView.uninstalledBadge') }}</span>
            </span>
            <span
              v-else-if="mirageStore.appRoutes[app.packageName]"
              class="tpl-badge"
            >
              {{ getTplLabel(mirageStore.appRoutes[app.packageName].tplId) }}
            </span>
          </div>

          <div class="app-pkg-line">
            <span class="app-pkg">{{ app.packageName }}</span>
            <span v-if="app.versionName" class="app-ver">v{{ app.versionName }}</span>
          </div>

          <!-- 已配置但未安装时额外回显所绑模板名 + 策略徽章 -->
          <div v-if="mirageStore.appRoutes[app.packageName]" class="badge-row">
            <span v-if="app.installed === false" class="mini-badge tpl-muted">
              {{ getTplLabel(mirageStore.appRoutes[app.packageName].tplId) }}
            </span>
            <span
              v-for="(tag, idx) in getRouteSummaryBadges(mirageStore.appRoutes[app.packageName])"
              :key="idx"
              class="mini-badge"
            >
              {{ tag }}
            </span>
          </div>

          <!-- 最近一次运行态（仅对已安装应用显示） -->
          <div
            v-if="
              mirageStore.appRoutes[app.packageName] &&
              app.installed !== false &&
              mirageStore.runtimeStatus[app.packageName]
            "
            class="rt-strip"
          >
            <span>
              {{ t('appsView.rtEffectivePrefix') }}
              {{ mirageStore.runtimeStatus[app.packageName].propEff.toUpperCase() }}
            </span>
            <span v-if="mirageStore.runtimeStatus[app.packageName].liveNodes > 0" class="rt-dot cyan">
              {{ t('appsView.rtLiveShort', { count: mirageStore.runtimeStatus[app.packageName].liveNodes }) }}
            </span>
            <span v-if="mirageStore.runtimeStatus[app.packageName].zeroResidence" class="rt-dot ok">
              {{ t('appsView.zeroResShort') }}
            </span>
          </div>
        </div>

        <div v-if="!batchMode" class="app-right-col">
          <button
            v-if="mirageStore.appRoutes[app.packageName] && app.installed !== false"
            class="audit-ico-btn tactile-press"
            :title="t('appsView.auditBtnTitle')"
            @click.stop="openAuditModal(app.packageName)"
          >
            <ShieldCheck :size="15" />
          </button>
          <ChevronRight :size="16" class="row-arrow" />
        </div>
      </article>
    </div>

    <!-- 4. 底部批量操作悬浮条 -->
    <Teleport to="body">
      <Transition name="view-morph">
        <div v-if="batchMode" class="batch-dock liquid-glass liquid-glass-elevated">
          <button class="dock-act tactile-press" :disabled="batchWorking" @click="openBatchBindModal">
            <Layers :size="15" />
            <span>{{ t('appsView.batchBindBtn') }}</span>
          </button>
          <button class="dock-act tactile-press" :disabled="batchWorking" @click="openBatchPolicyModal">
            <SlidersHorizontal :size="15" />
            <span>{{ t('appsView.batchPolicyBtn') }}</span>
          </button>
          <button class="dock-act tactile-press" :disabled="batchWorking" @click="handleBatchRestart">
            <Zap :size="15" />
            <span>{{ t('appsView.batchRestartBtn') }}</span>
          </button>
          <button
            class="dock-act danger tactile-press"
            :disabled="batchWorking"
            @click="handleBatchRestoreNative"
          >
            <RotateCcw :size="15" />
            <span>{{ t('appsView.batchRestoreBtn') }}</span>
          </button>
        </div>
      </Transition>
    </Teleport>

    <!-- 5. 批量绑定模板弹窗 -->
    <Teleport to="body">
      <Transition name="view-morph">
        <div v-if="showBatchTplModal" class="modal-overlay" @click.self="showBatchTplModal = false">
          <div class="modal-card liquid-glass liquid-glass-elevated">
            <div class="modal-head">
              <h3>{{ t('appsView.batchBindModalTitle', { count: selectedList.length }) }}</h3>
              <button class="icon-close tactile-press" @click="showBatchTplModal = false">
                <X :size="16" />
              </button>
            </div>
            <p class="modal-desc">{{ t('appsView.batchBindModalDesc') }}</p>

            <LiquidSelect
              v-model="batchTplId"
              :options="batchTplOptions"
            />

            <label class="check-line">
              <input v-model="batchRestartAfter" type="checkbox" />
              <span>{{ t('appsView.batchRestartCheck') }}</span>
            </label>

            <div class="modal-actions">
              <button class="btn-liquid-ghost tactile-press" @click="showBatchTplModal = false">
                {{ t('appsView.cancelBtn') }}
              </button>
              <button
                class="btn-liquid tactile-press"
                :disabled="batchWorking"
                @click="confirmBatchBindTemplate"
              >
                <Check :size="14" />
                <span>{{ batchWorking ? t('appsView.runningBtn') : t('appsView.confirmBindBtn') }}</span>
              </button>
            </div>
          </div>
        </div>
      </Transition>
    </Teleport>

    <!-- 6. 批量修改底层策略弹窗 -->
    <Teleport to="body">
      <Transition name="view-morph">
        <div
          v-if="showBatchPolicyModal"
          class="modal-overlay"
          @click.self="showBatchPolicyModal = false"
        >
          <div class="modal-card liquid-glass liquid-glass-elevated">
            <div class="modal-head">
              <h3>{{ t('appsView.batchPolicyModalTitle') }}</h3>
              <button class="icon-close tactile-press" @click="showBatchPolicyModal = false">
                <X :size="16" />
              </button>
            </div>
            <p class="modal-desc">{{ t('appsView.batchPolicyModalDesc') }}</p>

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

            <label class="check-line">
              <input v-model="batchRestartAfter" type="checkbox" />
              <span>{{ t('appsView.batchRestartCheck') }}</span>
            </label>

            <div class="modal-actions">
              <button class="btn-liquid-ghost tactile-press" @click="showBatchPolicyModal = false">
                {{ t('appsView.cancelBtn') }}
              </button>
              <button
                class="btn-liquid tactile-press"
                :disabled="batchWorking"
                @click="confirmBatchPolicy"
              >
                <Check :size="14" />
                <span>{{ batchWorking ? t('appsView.runningBtn') : t('appsView.applyBatchBtn') }}</span>
              </button>
            </div>
          </div>
        </div>
      </Transition>
    </Teleport>

    <!-- 7. 应用伪装全屏配置页 & 红队内核体检弹窗 -->
    <AppDetailEditor :app="editingApp" @close="editingApp = null" />
    <RedTeamAuditModal :pkg="auditPkg" @close="auditPkg = null" />
  </section>
</template>

<style scoped>
.apps-view {
  display: flex;
  flex-direction: column;
  gap: 12px;
}

.apps-view.has-batch-bar {
  padding-bottom: 76px;
}

.toolbar-card {
  padding: 11px 12px;
  display: flex;
  flex-direction: column;
  gap: 9px;
  border-radius: 20px;
}

.search-row {
  display: flex;
  align-items: center;
  gap: 8px;
  padding: 8px 11px;
  border-radius: 13px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
}

.search-ico {
  color: var(--text-muted);
  flex-shrink: 0;
}

.search-input {
  flex: 1;
  min-width: 0;
  border: none;
  outline: none;
  background: transparent;
  color: var(--text-primary);
  font-size: 13px;
}

.clear-search {
  background: transparent;
  border: none;
  color: var(--text-muted);
  display: flex;
  align-items: center;
  justify-content: center;
}

.tool-pills {
  display: flex;
  align-items: center;
  gap: 7px;
}

.tool-pill {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  gap: 5px;
  padding: 6.5px 11px;
  border-radius: 11px;
  font-size: 11.5px;
  font-weight: 700;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-secondary);
}

.tool-pill.active {
  color: var(--accent-primary);
  background: rgba(var(--accent-primary-rgb), 0.14);
  border-color: rgba(var(--accent-primary-rgb), 0.36);
}

.tool-pill.icon-only {
  margin-left: auto;
  width: 32px;
  height: 31px;
  padding: 0;
}

.batch-status-bar {
  padding: 9px 12px;
  border-radius: 16px;
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 8px;
  border-color: rgba(var(--accent-primary-rgb), 0.35);
}

.batch-count {
  font-size: 12px;
  font-weight: 800;
  color: var(--accent-primary);
}

.batch-sel-btns {
  display: flex;
  gap: 6px;
}

.mini-pill {
  padding: 4.5px 9px;
  border-radius: 9px;
  font-size: 11px;
  font-weight: 700;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-primary);
}

.empty-box {
  padding: 28px 16px;
  text-align: center;
  font-size: 12.5px;
  color: var(--text-secondary);
  border-radius: 20px;
}

.app-list {
  display: flex;
  flex-direction: column;
  gap: 9px;
}

.app-card {
  padding: 12px 13px;
  border-radius: 20px;
  display: flex;
  align-items: center;
  gap: 11px;
  transition: border-color 0.2s ease, opacity 0.2s ease;
}

.app-card.configured {
  border-color: rgba(var(--accent-primary-rgb), 0.36);
}

.app-card.uninstalled {
  opacity: 0.78;
  border-style: dashed;
  border-color: rgba(245, 158, 11, 0.44);
}

.app-card.selected {
  border-color: var(--accent-primary);
  background: rgba(var(--accent-primary-rgb), 0.12);
}

.check-col {
  color: var(--text-muted);
  display: flex;
  align-items: center;
  flex-shrink: 0;
}

.check-col .checked {
  color: var(--accent-primary);
}

.app-icon-shell {
  position: relative;
  width: 40px;
  height: 40px;
  border-radius: 12px;
  overflow: hidden;
  flex-shrink: 0;
  background: linear-gradient(
    135deg,
    rgba(var(--accent-primary-rgb), 0.22),
    rgba(var(--accent-secondary-rgb), 0.2)
  );
  border: 1px solid var(--glass-border);
  display: flex;
  align-items: center;
  justify-content: center;
}

.app-icon-shell.muted {
  background: rgba(148, 163, 184, 0.16);
}

.app-icon-fallback {
  font-size: 15px;
  font-weight: 800;
  color: var(--accent-primary);
}

.app-icon-shell.muted .app-icon-fallback {
  color: var(--text-muted);
}

.app-icon {
  position: absolute;
  inset: 0;
  width: 100%;
  height: 100%;
  object-fit: cover;
}

.app-body {
  flex: 1;
  min-width: 0;
  display: flex;
  flex-direction: column;
  gap: 3px;
}

.app-top-line {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 7px;
}

.app-name {
  font-size: 13.5px;
  font-weight: 800;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.tpl-badge {
  max-width: 48%;
  font-size: 10px;
  font-weight: 700;
  padding: 2px 7px;
  border-radius: 7px;
  color: var(--accent-primary);
  background: rgba(var(--accent-primary-rgb), 0.14);
  border: 1px solid rgba(var(--accent-primary-rgb), 0.32);
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
  flex-shrink: 0;
}

.uninstalled-pill {
  display: inline-flex;
  align-items: center;
  gap: 3.5px;
  font-size: 10px;
  font-weight: 800;
  padding: 2px 7px;
  border-radius: 7px;
  color: #f59e0b;
  background: rgba(245, 158, 11, 0.15);
  border: 1px solid rgba(245, 158, 11, 0.38);
  white-space: nowrap;
  flex-shrink: 0;
}

.app-pkg-line {
  display: flex;
  align-items: center;
  gap: 6px;
  font-size: 10.5px;
  color: var(--text-muted);
}

.app-pkg {
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.app-ver {
  flex-shrink: 0;
  opacity: 0.78;
}

.badge-row {
  display: flex;
  flex-wrap: wrap;
  gap: 4px;
  margin-top: 2px;
}

.mini-badge {
  font-size: 9.5px;
  font-weight: 700;
  padding: 1.5px 6px;
  border-radius: 6px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-secondary);
}

.mini-badge.tpl-muted {
  color: var(--accent-primary);
  border-color: rgba(var(--accent-primary-rgb), 0.3);
}

.rt-strip {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 5px;
  margin-top: 2px;
  font-size: 10px;
  font-weight: 700;
  color: var(--text-muted);
}

.rt-dot {
  padding: 1px 5.5px;
  border-radius: 5px;
  font-size: 9.5px;
}

.rt-dot.ok {
  color: #10b981;
  background: rgba(16, 185, 129, 0.14);
}

.rt-dot.cyan {
  color: var(--accent-secondary);
  background: rgba(var(--accent-secondary-rgb), 0.14);
}

.app-right-col {
  display: flex;
  align-items: center;
  gap: 6px;
  flex-shrink: 0;
}

.audit-ico-btn {
  width: 30px;
  height: 30px;
  border-radius: 10px;
  background: rgba(16, 185, 129, 0.14);
  border: 1px solid rgba(16, 185, 129, 0.34);
  color: #10b981;
  display: flex;
  align-items: center;
  justify-content: center;
}

.row-arrow {
  color: var(--text-muted);
}

/* 批量操作悬浮条 */
.batch-dock {
  position: fixed;
  left: 14px;
  right: 14px;
  bottom: calc(var(--inset-bottom) + 86px);
  z-index: 150;
  max-width: 520px;
  margin: 0 auto;
  padding: 8px;
  border-radius: 20px;
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 6px;
}

.dock-act {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 3px;
  padding: 8px 4px;
  border-radius: 13px;
  font-size: 10.5px;
  font-weight: 700;
  color: var(--text-primary);
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
}

.dock-act.danger {
  color: #f43f5e;
  background: rgba(244, 63, 94, 0.12);
  border-color: rgba(244, 63, 94, 0.3);
}

.modal-overlay {
  position: fixed;
  inset: 0;
  z-index: 205;
  background: rgba(4, 7, 16, 0.62);
  backdrop-filter: blur(9px);
  -webkit-backdrop-filter: blur(9px);
  display: flex;
  align-items: center;
  justify-content: center;
  padding: 16px;
}

.modal-card {
  width: 100%;
  max-width: 460px;
  max-height: 82vh;
  overflow-y: auto;
  padding: 18px;
  border-radius: 26px;
  display: flex;
  flex-direction: column;
  gap: 12px;
}

.modal-head {
  display: flex;
  justify-content: space-between;
  align-items: center;
  gap: 8px;
}

.modal-head h3 {
  font-size: 15px;
  font-weight: 800;
}

.icon-close {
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

.modal-desc {
  font-size: 11.5px;
  color: var(--text-secondary);
  line-height: 1.48;
}

.policy-grid {
  display: flex;
  flex-direction: column;
  gap: 10px;
}

.policy-field {
  display: flex;
  flex-direction: column;
  gap: 5px;
  font-size: 11px;
  font-weight: 700;
  color: var(--text-secondary);
}

.check-line {
  display: flex;
  align-items: center;
  gap: 8px;
  font-size: 12px;
  font-weight: 600;
  color: var(--text-secondary);
}

.modal-actions {
  display: flex;
  justify-content: flex-end;
  gap: 8px;
  margin-top: 2px;
}

.spinning {
  animation: spin 1s linear infinite;
}

@keyframes spin {
  from { transform: rotate(0deg); }
  to { transform: rotate(360deg); }
}
</style>
