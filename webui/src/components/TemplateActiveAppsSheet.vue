<!--
SPDX-License-Identifier: GPL-3.0-only
Copyright (c) 2025-2026 jjh138792
MirageForge: https://github.com/jjh138792/MirageForge
-->

<script setup lang="ts">
import { computed } from 'vue';
import { X, Zap, Trash2, Layers, ArrowRight, AlertTriangle } from 'lucide-vue-next';
import { useI18n } from '../i18n';
import { showToast, triggerHaptic } from '../bridge/ksu-io';
import {
  mirageStore,
  updateAppRouteViaCli,
  forceStopApp,
  type AppRoute,
  type DeviceTemplate,
} from '../store/mirageStore';

const props = defineProps<{
  template: DeviceTemplate | null;
}>();

const emit = defineEmits<{
  (e: 'close'): void;
  (e: 'jump-to-apps'): void;
}>();

const { t } = useI18n();

const boundApps = computed(() => {
  if (!props.template) return [];
  const tplId = props.template.id;
  const appMap = new Map(mirageStore.installedApps.map((a) => [a.packageName, a]));
  const hasAppList = mirageStore.installedApps.length > 0;

  return Object.entries(mirageStore.appRoutes)
    .filter(([, route]) => route.tplId === tplId)
    .map(([pkg, route]) => {
      const info = appMap.get(pkg);
      const installed = info ? info.installed !== false : !hasAppList;
      return {
        pkg,
        label: info?.appLabel || pkg,
        iconUrl: installed ? info?.iconUrl || `ksu://icon/${pkg}` : '',
        installed,
        route,
      };
    })
    .sort((a, b) => {
      if (a.installed !== b.installed) return a.installed ? -1 : 1;
      return a.label.localeCompare(b.label);
    });
});

function getRouteFlags(route: AppRoute): string[] {
  const flags: string[] = [];
  if (route.build) flags.push(t('tplActive.flagProps'));
  if (route.cpu) {
    flags.push(route.cpuMode === 'auto' ? t('appsView.badgeCpuFull') : t('appsView.badgeCpuMin'));
  }
  if (route.gl) {
    flags.push(route.gpuMode === 'full' ? t('appsView.badgeGpuFull') : t('appsView.badgeGpuSafe'));
  }
  if (route.mem) flags.push(t('tplActive.flagMem'));
  if (route.vfs) {
    flags.push(
      route.vfsMode === 'mount_ns' ? t('tplActive.flagNodesMountNs') : t('tplActive.flagNodes')
    );
  }
  if (route.refreshRate >= 90) flags.push(`${route.refreshRate}Hz`);
  if (route.hdrSpoof) flags.push('HDR');
  return flags;
}

async function unbindApp(pkg: string, label: string) {
  triggerHaptic('medium');
  await updateAppRouteViaCli(pkg, null, false);
  showToast(t('tplActive.restoredNative', { label }));
}

function goBindMore() {
  triggerHaptic('light');
  emit('close');
  emit('jump-to-apps');
}
</script>

<template>
  <Teleport to="body">
    <Transition name="view-morph">
      <div v-if="template" class="sheet-overlay" @click.self="emit('close')">
        <div class="sheet-card liquid-glass liquid-glass-elevated">
          <div class="sheet-header">
            <div class="sheet-title-wrap">
              <div class="sheet-title-row">
                <Layers :size="16" class="accent-ico" />
                <h3>{{ template.name || template.id }}</h3>
              </div>
              <p class="sheet-sub">
                {{ t('tplActive.boundCountSub', { count: boundApps.length }) }}
              </p>
            </div>
            <button class="icon-close tactile-press" @click="emit('close')">
              <X :size="17" />
            </button>
          </div>

          <div class="sheet-body">
            <div v-if="boundApps.length === 0" class="empty-state">
              <p>{{ t('tplActive.emptyText') }}</p>
              <button class="btn-liquid tactile-press" @click="goBindMore">
                <span>{{ t('tplActive.goBindApps') }}</span>
                <ArrowRight :size="14" />
              </button>
            </div>

            <div v-else class="app-list">
              <div
                v-for="item in boundApps"
                :key="item.pkg"
                class="bound-row"
                :class="{ uninstalled: !item.installed }"
              >
                <div class="app-icon-shell" :class="{ muted: !item.installed }">
                  <span class="app-icon-fallback">
                    {{ (item.label || item.pkg).slice(0, 1).toUpperCase() }}
                  </span>
                  <img
                    v-if="item.iconUrl && item.installed"
                    :src="item.iconUrl"
                    class="app-icon"
                    onerror="this.style.display='none'"
                    alt=""
                  />
                </div>

                <div class="bound-info">
                  <div class="bound-name-row">
                    <span class="bound-name">{{ item.label }}</span>
                    <span v-if="!item.installed" class="uninstalled-pill">
                      <AlertTriangle :size="10" />
                      <span>{{ t('tplActive.uninstalledBadge') }}</span>
                    </span>
                  </div>
                  <div class="bound-pkg">{{ item.pkg }}</div>
                  <div class="flag-chips">
                    <span v-for="(fl, idx) in getRouteFlags(item.route)" :key="idx" class="flag-chip">
                      {{ fl }}
                    </span>
                  </div>
                </div>

                <div class="bound-actions">
                  <button
                    v-if="item.installed"
                    class="act-btn restart tactile-press"
                    :title="t('apps.restartBtn')"
                    @click="forceStopApp(item.pkg, item.label)"
                  >
                    <Zap :size="14" />
                  </button>
                  <button
                    class="act-btn unbind tactile-press"
                    :title="t('tplActive.unbindTitle')"
                    @click="unbindApp(item.pkg, item.label)"
                  >
                    <Trash2 :size="14" />
                  </button>
                </div>
              </div>
            </div>
          </div>

          <div class="sheet-footer">
            <span class="foot-hint">{{ t('tplActive.unboundZeroHookHint') }}</span>
            <button class="btn-liquid-ghost tactile-press" @click="emit('close')">
              {{ t('tplActive.closeBtn') }}
            </button>
          </div>
        </div>
      </div>
    </Transition>
  </Teleport>
</template>

<style scoped>
.sheet-overlay {
  position: fixed;
  inset: 0;
  z-index: 205;
  background: rgba(4, 7, 16, 0.62);
  backdrop-filter: blur(9px);
  -webkit-backdrop-filter: blur(9px);
  display: flex;
  align-items: flex-end;
  justify-content: center;
  padding: 16px 14px calc(var(--inset-bottom) + 14px);
}

.sheet-card {
  width: 100%;
  max-width: 520px;
  max-height: 78vh;
  border-radius: 26px;
  padding: 16px;
  display: flex;
  flex-direction: column;
  gap: 12px;
}

.sheet-header {
  flex: 0 0 auto;
  display: flex;
  justify-content: space-between;
  align-items: flex-start;
  gap: 10px;
  padding-bottom: 10px;
  border-bottom: 1px solid var(--glass-border);
}

.sheet-title-wrap {
  min-width: 0;
  flex: 1;
}

.sheet-title-row {
  display: flex;
  align-items: center;
  gap: 7px;
}

.sheet-title-row h3 {
  font-size: 15px;
  font-weight: 800;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.accent-ico {
  color: var(--accent-primary);
  flex-shrink: 0;
}

.sheet-sub {
  font-size: 11.5px;
  color: var(--text-secondary);
  margin-top: 3px;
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

.sheet-body {
  flex: 1 1 auto;
  min-height: 0;
  overflow-y: auto;
  -webkit-overflow-scrolling: touch;
  overscroll-behavior: contain;
}

.empty-state {
  padding: 26px 12px;
  text-align: center;
  display: flex;
  flex-direction: column;
  align-items: center;
  gap: 12px;
  color: var(--text-secondary);
  font-size: 12.5px;
}

.app-list {
  display: flex;
  flex-direction: column;
  gap: 8px;
}

.bound-row {
  display: flex;
  align-items: center;
  gap: 10px;
  padding: 10px 11px;
  border-radius: 15px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
}

.bound-row.uninstalled {
  opacity: 0.82;
  border-style: dashed;
  border-color: rgba(245, 158, 11, 0.42);
}

.app-icon-shell {
  position: relative;
  width: 34px;
  height: 34px;
  border-radius: 10px;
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
  font-size: 13px;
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

.bound-info {
  flex: 1;
  min-width: 0;
  display: flex;
  flex-direction: column;
  gap: 2px;
}

.bound-name-row {
  display: flex;
  align-items: center;
  gap: 6px;
  min-width: 0;
}

.bound-name {
  font-size: 13px;
  font-weight: 800;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.uninstalled-pill {
  display: inline-flex;
  align-items: center;
  gap: 3px;
  font-size: 9.5px;
  font-weight: 800;
  padding: 1.5px 6px;
  border-radius: 6px;
  color: #f59e0b;
  background: rgba(245, 158, 11, 0.14);
  border: 1px solid rgba(245, 158, 11, 0.36);
  flex-shrink: 0;
  white-space: nowrap;
}

.bound-pkg {
  font-size: 10.5px;
  color: var(--text-muted);
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.flag-chips {
  display: flex;
  flex-wrap: wrap;
  gap: 4px;
  margin-top: 3px;
}

.flag-chip {
  font-size: 9.5px;
  font-weight: 700;
  padding: 1.5px 6px;
  border-radius: 6px;
  background: rgba(var(--accent-primary-rgb), 0.12);
  color: var(--accent-primary);
  border: 1px solid rgba(var(--accent-primary-rgb), 0.28);
}

.bound-actions {
  display: flex;
  align-items: center;
  gap: 6px;
  flex-shrink: 0;
}

.act-btn {
  width: 30px;
  height: 30px;
  border-radius: 9px;
  display: flex;
  align-items: center;
  justify-content: center;
  border: 1px solid var(--glass-border);
  background: transparent;
}

.act-btn.restart {
  color: var(--accent-secondary);
  background: rgba(var(--accent-secondary-rgb), 0.12);
  border-color: rgba(var(--accent-secondary-rgb), 0.32);
}

.act-btn.unbind {
  color: #f43f5e;
  background: rgba(244, 63, 94, 0.12);
  border-color: rgba(244, 63, 94, 0.3);
}

.sheet-footer {
  flex: 0 0 auto;
  display: flex;
  justify-content: space-between;
  align-items: center;
  gap: 10px;
  padding-top: 10px;
  border-top: 1px solid var(--glass-border);
}

.foot-hint {
  font-size: 10.5px;
  color: var(--text-muted);
}
</style>
