<!--
SPDX-License-Identifier: GPL-3.0-only
Copyright (c) 2025-2026 jjh138792
MirageForge: https://github.com/jjh138792/MirageForge
-->

<script setup lang="ts">
import { ref, computed, watch } from 'vue';
import {
  X,
  ShieldCheck,
  ShieldAlert,
  AlertTriangle,
  RefreshCw,
  Play,
  Cpu,
  CheckCircle2,
  Info,
} from 'lucide-vue-next';
import { useI18n } from '../i18n';
import { triggerHaptic, showToast } from '../bridge/ksu-io';
import {
  mirageStore,
  runRedTeamAuditViaCli,
  launchAppViaCli,
  type AuditCheckItem,
  type AuditReport,
} from '../store/mirageStore';

const props = defineProps<{
  open: boolean;
  initialPkg?: string;
}>();

const emit = defineEmits<{
  (e: 'close'): void;
}>();

const { t } = useI18n();
const selectedPkg = ref('');
const loading = ref(false);
const launching = ref(false);
const report = ref<AuditReport | null>(null);

const candidateApps = computed(() => {
  const labelMap = new Map(
    mirageStore.installedApps.map((a) => [a.packageName, a.appLabel])
  );
  const pkgs = new Set<string>(Object.keys(mirageStore.appRoutes));
  if (props.initialPkg) pkgs.add(props.initialPkg);
  if (selectedPkg.value) pkgs.add(selectedPkg.value);

  return Array.from(pkgs).map((pkg) => ({
    pkg,
    label: labelMap.get(pkg) || pkg,
    configured: Boolean(mirageStore.appRoutes[pkg]),
  }));
});

watch(
  () => [props.open, props.initialPkg] as const,
  async ([isOpen, initPkg]) => {
    if (!isOpen) return;
    if (initPkg) {
      selectedPkg.value = initPkg;
    } else if (!selectedPkg.value || !candidateApps.value.some((c) => c.pkg === selectedPkg.value)) {
      selectedPkg.value = candidateApps.value[0]?.pkg || '';
    }
    if (selectedPkg.value) {
      await executeAudit();
    } else {
      report.value = null;
    }
  },
  { immediate: true }
);

async function executeAudit() {
  if (!selectedPkg.value) return;
  loading.value = true;
  triggerHaptic('light');
  report.value = await runRedTeamAuditViaCli(selectedPkg.value);
  loading.value = false;
}

async function handleLaunchAndAudit() {
  if (!selectedPkg.value || launching.value) return;
  launching.value = true;
  triggerHaptic('medium');
  showToast(t('auditModal.launchingToast'));
  await launchAppViaCli(selectedPkg.value);
  await new Promise((r) => setTimeout(r, 2600));
  launching.value = false;
  await executeAudit();
}

function overallBadgeClass(overall?: string): string {
  if (overall === 'PASS') return 'st-pass';
  if (overall === 'FAIL') return 'st-fail';
  return 'st-warn';
}

function resolveCheckTitle(item: AuditCheckItem): string {
  const key = `auditModal.checkTitle.${item.id}`;
  const translated = t(key);
  return translated !== key ? translated : item.title;
}

function resolveCheckSummary(item: AuditCheckItem): string {
  if (item.summaryCode) {
    const key = `auditModal.code.${item.summaryCode}`;
    const translated = t(key, item.params);
    if (translated !== key) return translated;
  }
  return item.summary;
}

function resolveCheckDetail(item: AuditCheckItem, rep: AuditReport): string {
  if (
    item.detailCode === 'verdict_suggestions' &&
    Array.isArray(rep.suggestionCodes) &&
    rep.suggestionCodes.length > 0
  ) {
    const sep = t('auditModal.suggestionSep');
    const parts = rep.suggestionCodes.map((sc, idx) => {
      const key = `auditModal.suggestion.${sc}`;
      const translated = t(key);
      return translated !== key ? translated : (rep.suggestions[idx] || sc);
    });
    return parts.join(sep);
  }
  if (item.detailCode) {
    const key = `auditModal.code.${item.detailCode}`;
    const translated = t(key, item.params);
    if (translated !== key) return translated;
  }
  return item.detail;
}
</script>

<template>
  <Teleport to="body">
    <Transition name="view-morph">
      <div v-if="open" class="audit-overlay" @click.self="emit('close')">
        <div class="audit-sheet liquid-glass liquid-glass-elevated">
          <header class="audit-head">
            <div class="head-left">
              <div class="head-ico" :class="overallBadgeClass(report?.overall)">
                <ShieldCheck v-if="report?.overall === 'PASS'" :size="18" />
                <ShieldAlert v-else :size="18" />
              </div>
              <div>
                <h3>{{ t('auditModal.title') }}</h3>
                <p>{{ t('auditModal.subtitle') }}</p>
              </div>
            </div>
            <button class="icon-close tactile-press" @click="emit('close')">
              <X :size="18" />
            </button>
          </header>

          <!-- 选择待体检包名 + 刷新 -->
          <div class="audit-toolbar">
            <select
              v-model="selectedPkg"
              class="liquid-select pkg-select"
              :disabled="candidateApps.length === 0"
              @change="executeAudit"
            >
              <option v-if="candidateApps.length === 0" value="">
                {{ t('auditModal.noConfiguredApps') }}
              </option>
              <option v-for="c in candidateApps" :key="c.pkg" :value="c.pkg">
                {{ c.label }} ({{ c.pkg }}){{ c.configured ? '' : ` [${t('auditModal.nativeTag')}]` }}
              </option>
            </select>

            <button
              class="btn-liquid tactile-press"
              :disabled="!selectedPkg || loading"
              @click="executeAudit"
            >
              <RefreshCw :size="14" :class="{ spinning: loading }" />
              <span>{{ t('auditModal.runAuditBtn') }}</span>
            </button>
          </div>

          <!-- 体检内容滚动区 -->
          <div class="audit-body">
            <div v-if="!selectedPkg" class="empty-box">
              {{ t('auditModal.emptyNeedBind') }}
            </div>

            <div v-else-if="loading && !report" class="empty-box">
              {{ t('auditModal.loadingKernel') }}
            </div>

            <template v-else-if="report">
              <!-- 总览状态条 -->
              <div class="verdict-banner" :class="overallBadgeClass(report.overall)">
                <div class="verdict-main">
                  <span class="verdict-grade">{{ report.overall }}</span>
                  <div class="verdict-meta">
                    <div class="verdict-pkg">{{ report.pkg }}</div>
                    <div class="verdict-chips">
                      <span>Prop: {{ report.propMode }}</span>
                      <span>VFS: {{ report.vfsMode || (report.mountNs ? 'mount_ns' : 'off') }}</span>
                      <span v-if="report.cpuMode && report.cpuMode !== 'off'">CPU: {{ report.cpuMode }}</span>
                      <span>GPU: {{ report.gpuMode }}</span>
                      <span>Scope: {{ report.processScope }}</span>
                    </div>
                  </div>
                </div>

                <button
                  v-if="!report.running"
                  class="launch-btn tactile-press"
                  :disabled="launching"
                  @click="handleLaunchAndAudit"
                >
                  <Play :size="12" />
                  <span>{{ launching ? t('auditModal.launchingBtn') : t('auditModal.launchAndAuditBtn') }}</span>
                </button>
              </div>

              <!-- 6 项内核硬指标卡片 -->
              <div class="checks-list">
                <div
                  v-for="item in report.checks"
                  :key="item.id"
                  class="check-card"
                  :class="`ck-${item.status}`"
                >
                  <div class="ck-head">
                    <div class="ck-title">
                      <CheckCircle2 v-if="item.status === 'pass'" :size="14" class="ico-pass" />
                      <AlertTriangle v-else-if="item.status === 'warn'" :size="14" class="ico-warn" />
                      <ShieldAlert v-else-if="item.status === 'fail'" :size="14" class="ico-fail" />
                      <Info v-else :size="14" class="ico-info" />
                      <span>{{ resolveCheckTitle(item) }}</span>
                    </div>
                    <span class="ck-badge" :class="`ck-b-${item.status}`">
                      {{ item.status.toUpperCase() }}
                    </span>
                  </div>
                  <div class="ck-summary">{{ resolveCheckSummary(item) }}</div>
                  <div class="ck-detail">{{ resolveCheckDetail(item, report) }}</div>
                </div>
              </div>

              <!-- 活跃进程内核矩阵 -->
              <div v-if="report.processes.length > 0" class="proc-section">
                <div class="proc-sec-title">
                  <Cpu :size="13" />
                  <span>{{ t('auditModal.procMatrixTitle', { count: report.processes.length }) }}</span>
                </div>
                <div class="proc-list">
                  <div v-for="p in report.processes" :key="p.pid" class="proc-row">
                    <div class="proc-top">
                      <span class="proc-name">{{ p.proc }}</span>
                      <span
                        class="proc-role"
                        :class="{ main: p.isMain, isolated: p.isIsolated }"
                      >
                        {{
                          p.isMain
                            ? t('auditModal.roleMain')
                            : p.isIsolated
                            ? t('auditModal.roleIsolated')
                            : t('auditModal.roleChild')
                        }}
                      </span>
                    </div>
                    <div class="proc-metrics">
                      <span>PID {{ p.pid }}</span>
                      <span>UID {{ p.uid }}</span>
                      <span>so={{ p.soMapsCount }}</span>
                      <span>anon={{ p.anonPropCount }}</span>
                      <span>dirty={{ p.propDirtyKb }}KB (s:{{ p.propVmaShared }}/p:{{ p.propVmaPrivate }})</span>
                      <span>mnt(p:{{ p.procMounts }} s:{{ p.sysMounts }} prop:{{ p.propMounts }})</span>
                    </div>
                  </div>
                </div>
              </div>
            </template>
          </div>
        </div>
      </div>
    </Transition>
  </Teleport>
</template>

<style scoped>
.audit-overlay {
  position: fixed;
  inset: 0;
  background: rgba(3, 5, 12, 0.68);
  backdrop-filter: blur(12px);
  display: flex;
  align-items: center;
  justify-content: center;
  padding: 14px;
  z-index: 215;
}

.audit-sheet {
  width: 100%;
  max-width: 560px;
  max-height: 86vh;
  border-radius: 26px;
  padding: 16px;
  display: flex;
  flex-direction: column;
  gap: 12px;
}

.audit-head {
  display: flex;
  align-items: flex-start;
  justify-content: space-between;
  gap: 10px;
}

.head-left {
  display: flex;
  align-items: center;
  gap: 10px;
}

.head-ico {
  width: 36px;
  height: 36px;
  border-radius: 12px;
  display: flex;
  align-items: center;
  justify-content: center;
  flex-shrink: 0;
}

.head-ico.st-pass {
  background: rgba(16, 185, 129, 0.18);
  color: #10b981;
  border: 1px solid rgba(16, 185, 129, 0.4);
}
.head-ico.st-warn {
  background: rgba(245, 158, 11, 0.18);
  color: #f59e0b;
  border: 1px solid rgba(245, 158, 11, 0.4);
}
.head-ico.st-fail {
  background: rgba(244, 63, 94, 0.18);
  color: #f43f5e;
  border: 1px solid rgba(244, 63, 94, 0.42);
}

.audit-head h3 {
  font-size: 15px;
  font-weight: 800;
}

.audit-head p {
  font-size: 11px;
  color: var(--text-secondary);
  margin-top: 2px;
}

.icon-close {
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-primary);
  width: 32px;
  height: 32px;
  border-radius: 10px;
  display: flex;
  align-items: center;
  justify-content: center;
  flex-shrink: 0;
}

.audit-toolbar {
  display: flex;
  gap: 8px;
  align-items: center;
}

.pkg-select {
  flex: 1;
  min-width: 0;
  font-size: 12px;
  font-weight: 700;
}

.audit-body {
  flex: 1 1 auto;
  min-height: 0;
  overflow-y: auto;
  display: flex;
  flex-direction: column;
  gap: 10px;
}

.verdict-banner {
  border-radius: 16px;
  padding: 12px 13px;
  display: flex;
  justify-content: space-between;
  align-items: center;
  flex-wrap: wrap;
  gap: 10px;
  border: 1px solid var(--glass-border);
}

.verdict-banner.st-pass {
  background: rgba(16, 185, 129, 0.12);
  border-color: rgba(16, 185, 129, 0.4);
}
.verdict-banner.st-warn {
  background: rgba(245, 158, 11, 0.12);
  border-color: rgba(245, 158, 11, 0.42);
}
.verdict-banner.st-fail {
  background: rgba(244, 63, 94, 0.14);
  border-color: rgba(244, 63, 94, 0.48);
}

.verdict-main {
  display: flex;
  align-items: center;
  gap: 10px;
  min-width: 0;
}

.verdict-grade {
  font-size: 13px;
  font-weight: 900;
  padding: 5px 10px;
  border-radius: 10px;
  background: rgba(0, 0, 0, 0.22);
  color: var(--text-primary);
}

.verdict-pkg {
  font-size: 12.5px;
  font-weight: 800;
  word-break: break-all;
}

.verdict-chips {
  display: flex;
  flex-wrap: wrap;
  gap: 6px;
  font-size: 10.5px;
  color: var(--text-secondary);
  margin-top: 2px;
}

.launch-btn {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  padding: 6px 11px;
  border-radius: 10px;
  font-size: 11.5px;
  font-weight: 700;
  color: #fff;
  background: linear-gradient(135deg, var(--accent-primary), var(--accent-secondary));
  border: none;
}

.checks-list {
  display: flex;
  flex-direction: column;
  gap: 7px;
}

.check-card {
  border-radius: 13px;
  padding: 10px 12px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  display: flex;
  flex-direction: column;
  gap: 3px;
}

.check-card.ck-warn { border-color: rgba(245, 158, 11, 0.38); }
.check-card.ck-fail { border-color: rgba(244, 63, 94, 0.45); }

.ck-head {
  display: flex;
  justify-content: space-between;
  align-items: center;
  gap: 8px;
}

.ck-title {
  display: flex;
  align-items: center;
  gap: 6px;
  font-size: 12.5px;
  font-weight: 800;
}

.ico-pass { color: #10b981; }
.ico-warn { color: #f59e0b; }
.ico-fail { color: #f43f5e; }
.ico-info { color: var(--accent-secondary); }

.ck-badge {
  font-size: 9.5px;
  font-weight: 800;
  padding: 1.5px 6px;
  border-radius: 6px;
}
.ck-b-pass { background: rgba(16, 185, 129, 0.18); color: #10b981; }
.ck-b-warn { background: rgba(245, 158, 11, 0.2); color: #f59e0b; }
.ck-b-fail { background: rgba(244, 63, 94, 0.22); color: #f43f5e; }
.ck-b-info { background: rgba(var(--accent-secondary-rgb), 0.18); color: var(--accent-secondary); }

.ck-summary {
  font-size: 11.5px;
  font-weight: 700;
  color: var(--text-primary);
}

.ck-detail {
  font-size: 11px;
  color: var(--text-secondary);
  line-height: 1.4;
}

.proc-section {
  display: flex;
  flex-direction: column;
  gap: 7px;
  margin-top: 2px;
}

.proc-sec-title {
  display: flex;
  align-items: center;
  gap: 5px;
  font-size: 11.5px;
  font-weight: 800;
  color: var(--accent-secondary);
}

.proc-list {
  display: flex;
  flex-direction: column;
  gap: 6px;
}

.proc-row {
  border-radius: 12px;
  padding: 8px 10px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
  font-size: 10.5px;
}

.proc-top {
  display: flex;
  justify-content: space-between;
  align-items: center;
  gap: 6px;
  margin-bottom: 4px;
}

.proc-name {
  font-weight: 700;
  color: var(--text-primary);
  word-break: break-all;
}

.proc-role {
  font-size: 9.5px;
  font-weight: 800;
  padding: 1px 6px;
  border-radius: 6px;
  background: rgba(148, 163, 184, 0.18);
  color: var(--text-secondary);
  white-space: nowrap;
}
.proc-role.main {
  background: rgba(var(--accent-primary-rgb), 0.2);
  color: var(--accent-primary);
}
.proc-role.isolated {
  background: rgba(16, 185, 129, 0.18);
  color: #10b981;
}

.proc-metrics {
  display: flex;
  flex-wrap: wrap;
  gap: 4px 10px;
  color: var(--text-secondary);
}

.empty-box {
  padding: 26px 12px;
  text-align: center;
  font-size: 12px;
  color: var(--text-secondary);
}

.spinning {
  animation: spin 0.8s linear infinite;
}

@keyframes spin {
  from { transform: rotate(0deg); }
  to { transform: rotate(360deg); }
}
</style>
