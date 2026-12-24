<!--
SPDX-License-Identifier: GPL-3.0-only
Copyright (c) 2025-2026 jjh138792
MirageForge: https://github.com/jjh138792/MirageForge
-->

<script setup lang="ts">
import { ref, computed, onMounted, onUnmounted } from 'vue';
import {
  RefreshCw,
  Trash2,
  PlusCircle,
  AlertTriangle,
  Activity,
  FileArchive,
  ChevronDown,
  ChevronUp,
  Check,
  Layers,
  ShieldCheck,
  Clock,
} from 'lucide-vue-next';
import { useI18n } from '../i18n';
import {
  detectRuntimeEnv,
  execRootShell,
  shellQuote,
  showToast,
  triggerHaptic,
} from '../bridge/ksu-io';
import {
  CLI_BIN,
  mirageStore,
  isSafePropKey,
  execCliWithTempStdin,
  refreshAllProbeData,
  captureUnmappedPropViaCli,
  exportDiagnosticBundleViaCli,
} from '../store/mirageStore';

interface FlightStageSummary {
  phase: string;
  label: string;
  status: 'ok' | 'warn' | 'err' | 'info' | 'pending' | string;
  result: string;
  errno: number;
  dtMs: number;
  target: string;
  detail: string;
}

interface FlightEventItem {
  ts: number;
  dtMs: number;
  phase: string;
  level: string;
  domain: string;
  action: string;
  target: string;
  result: string;
  errno: number;
  detail: string;
  stack?: string;
  count: number;
  noise: boolean;
  highValue: boolean;
}

interface FlightSession {
  sid: string;
  pkg: string;
  proc: string;
  pid: number;
  startedAt: number;
  updatedAt: number;
  totalMs: number;
  zeroResidence: boolean;
  blockers: string[];
  hasWarnings: boolean;
  hasErrors: boolean;
  stages: FlightStageSummary[];
  warnings: FlightEventItem[];
  unmappedHigh: FlightEventItem[];
  unmappedOther: FlightEventItem[];
  noiseCount: number;
  runtimeEvents: FlightEventItem[];
}

type MainTab = 'flight' | 'crash' | 'raw';
type SessionInnerTab = 'warnings' | 'high' | 'other' | 'runtime';

const { t } = useI18n();
const activeTab = ref<MainTab>('flight');
const filterQuery = ref('');
const warnOnly = ref(false);
const unmappedOnly = ref(false);
const loadingSessions = ref(false);

const flightSessions = ref<FlightSession[]>([]);
const expandedSessions = ref<Record<string, boolean>>({});
const selectedStageIdx = ref<Record<string, number>>({});
const sessionInnerTab = ref<Record<string, SessionInnerTab>>({});
const batchSelected = ref<Record<string, boolean>>({});

const captureTarget = ref<{ pkg: string; key: string; val: string } | null>(null);
const batchDialog = ref<{ pkg: string; items: Array<{ key: string; val: string }> } | null>(null);

let rawFilterDebounceTimer: ReturnType<typeof setTimeout> | null = null;

function getStageLabel(st: FlightStageSummary): string {
  const key = `probeRadar.stage_${st.phase}`;
  const translated = t(key);
  return translated !== key ? translated : st.label;
}

const filteredSessions = computed(() => {
  const q = filterQuery.value.trim().toLowerCase();
  return flightSessions.value.filter((s) => {
    if (warnOnly.value && !s.hasWarnings && !s.hasErrors) {
      return false;
    }
    if (!q) return true;
    if (
      s.pkg.toLowerCase().includes(q) ||
      s.proc.toLowerCase().includes(q) ||
      s.sid.toLowerCase().includes(q)
    ) {
      return true;
    }
    if (s.stages.some((st) => st.result.toLowerCase().includes(q) || st.detail.toLowerCase().includes(q))) {
      return true;
    }
    if (s.unmappedHigh.some((e) => e.target.toLowerCase().includes(q))) return true;
    if (s.unmappedOther.some((e) => e.target.toLowerCase().includes(q))) return true;
    if (
      s.runtimeEvents.some(
        (e) =>
          e.domain.toLowerCase().includes(q) ||
          e.target.toLowerCase().includes(q) ||
          e.detail.toLowerCase().includes(q)
      )
    ) {
      return true;
    }
    return false;
  });
});

function buildMockSessions(): FlightSession[] {
  const now = Date.now();
  return [
    {
      sid: '24658-a9c1',
      pkg: 'flar2.devcheck',
      proc: 'flar2.devcheck',
      pid: 24658,
      startedAt: now - 12000,
      updatedAt: now - 11986,
      totalMs: 14,
      zeroResidence: false,
      blockers: ['GL_HOOK', 'BINDER_MEM', 'PROBE'],
      hasWarnings: false,
      hasErrors: false,
      stages: [
        { phase: '1_config', label: t('probeRadar.stage_1_config'), status: 'ok', result: 'UDS_HIT', errno: 0, dtMs: 2, target: 'NX789J', detail: 'ver=1.5.0 gpu=Adreno (TM) 830(safe) ram=24GB prop=mount_ns vfs_ns=1 probe=1' },
        { phase: '2_prop_engine', label: t('probeRadar.stage_2_prop_engine'), status: 'ok', result: 'ACTIVE', errno: 0, dtMs: 5, target: 'mount_ns->mount_ns', detail: 'verified=114 inserted=32 prop_mode=tmpfs-xattr prop_vmas=13/13' },
        { phase: '3_vfs_mountns', label: t('probeRadar.stage_3_vfs_mountns'), status: 'ok', result: 'MOUNTED', errno: 0, dtMs: 11, target: '/proc+/sys', detail: 'mounted=4/4 cpu_dir=8c/2p+bus live=3 post_vfs_mode=tmpfs-xattr verified=4/4' },
        { phase: '4_got_plt', label: t('probeRadar.stage_4_got_plt'), status: 'ok', result: 'ACTIVE', errno: 0, dtMs: 13, target: 'elf_boundary', detail: 'plt_segs=18 got_libs=2 file_io_plt=0 gpu_mode=safe' },
        { phase: '5_java_binder', label: t('probeRadar.stage_5_java_binder'), status: 'ok', result: 'APPLIED', errno: 0, dtMs: 14, target: 'Build/GLES/Binder', detail: 'build_fields=24 gles_jni=1 binder_mem=1 display=1' },
        { phase: '6_verdict', label: t('probeRadar.stage_6_verdict'), status: 'info', result: 'RESIDENT', errno: 0, dtMs: 14, target: 'flar2.devcheck', detail: 'total_ms=14 blockers=GL_HOOK,BINDER_MEM,PROBE' },
      ],
      warnings: [],
      unmappedHigh: [
        { ts: now - 11000, dtMs: 800, phase: 'runtime', level: 'WARN', domain: 'PROP_UNMAPPED', action: 'probe', target: 'ro.product.vendor.marketname', result: 'UNMAPPED', errno: 0, detail: '<find>', stack: 'libandroid_runtime.so+0x1b8dd4', count: 3, noise: false, highValue: true },
        { ts: now - 10500, dtMs: 920, phase: 'runtime', level: 'WARN', domain: 'PROP_UNMAPPED', action: 'probe', target: 'ro.hardware.vulkan', result: 'UNMAPPED', errno: 0, detail: '<find>', stack: 'libandroid_runtime.so+0x1b8dd4', count: 2, noise: false, highValue: true },
      ],
      unmappedOther: [
        { ts: now - 10200, dtMs: 980, phase: 'runtime', level: 'WARN', domain: 'PROP_UNMAPPED', action: 'probe', target: 'gsm.sim.operator.alpha', result: 'UNMAPPED', errno: 0, detail: '<find>', stack: 'libandroid_runtime.so+0x1b8dd4', count: 1, noise: false, highValue: false },
      ],
      noiseCount: 28,
      runtimeEvents: [
        { ts: now - 10900, dtMs: 840, phase: 'runtime', level: 'INFO', domain: 'VULKAN', action: 'probe', target: 'VkPhysicalDeviceProperties.deviceName', result: 'HIT', errno: 0, detail: 'Adreno (TM) 830 [safe]', stack: 'libvulkan_info.so+0x4a10', count: 2, noise: false, highValue: false },
      ],
    },
  ];
}

async function fetchFlightSessions() {
  loadingSessions.value = true;
  if (detectRuntimeEnv() === 'BrowserMock') {
    flightSessions.value = buildMockSessions();
    if (flightSessions.value.length > 0) {
      initSessionDefaults(flightSessions.value[0], true);
    }
    loadingSessions.value = false;
    return;
  }

  try {
    const res = await execRootShell(`${shellQuote(CLI_BIN)} probe sessions --limit 30 --json`);
    if (res.errno === 0 && res.stdout.trim()) {
      const parsed = JSON.parse(res.stdout);
      if (Array.isArray(parsed)) {
        flightSessions.value = parsed;
        parsed.forEach((s: FlightSession, idx: number) => {
          initSessionDefaults(s, idx === 0 && Object.keys(expandedSessions.value).length === 0);
        });
      }
    }
  } catch (_) {}

  loadingSessions.value = false;
}

function initSessionDefaults(s: FlightSession, autoExpand: boolean) {
  if (autoExpand && expandedSessions.value[s.sid] === undefined) {
    expandedSessions.value[s.sid] = true;
  }
  if (selectedStageIdx.value[s.sid] === undefined) {
    // 默认自动聚焦到第一个出错/告警阶段，全绿时聚焦第 6 阶段（驻留裁决）
    const badIdx = s.stages.findIndex((st) => st.status === 'err' || st.status === 'warn');
    selectedStageIdx.value[s.sid] = badIdx >= 0 ? badIdx : Math.max(0, s.stages.length - 1);
  }
  if (sessionInnerTab.value[s.sid] === undefined) {
    if (s.warnings.length > 0) sessionInnerTab.value[s.sid] = 'warnings';
    else if (s.unmappedHigh.length > 0) sessionInnerTab.value[s.sid] = 'high';
    else if (s.runtimeEvents.length > 0) sessionInnerTab.value[s.sid] = 'runtime';
    else sessionInnerTab.value[s.sid] = 'other';
  }
}

function toggleSessionExpand(sid: string) {
  triggerHaptic('light');
  expandedSessions.value[sid] = !expandedSessions.value[sid];
}

function selectStage(sid: string, idx: number) {
  triggerHaptic('light');
  selectedStageIdx.value[sid] = idx;
  if (!expandedSessions.value[sid]) {
    expandedSessions.value[sid] = true;
  }
}

function getActiveStage(s: FlightSession): FlightStageSummary | null {
  const idx = selectedStageIdx.value[s.sid] ?? 0;
  return s.stages[idx] || s.stages[0] || null;
}

function getInnerTab(sid: string): SessionInnerTab {
  return sessionInnerTab.value[sid] || 'warnings';
}

function setInnerTab(sid: string, tab: SessionInnerTab) {
  triggerHaptic('light');
  sessionInnerTab.value[sid] = tab;
}

function makeBatchKey(sid: string, target: string): string {
  return `${sid}::${target}`;
}

function toggleBatchItem(sid: string, target: string) {
  const k = makeBatchKey(sid, target);
  batchSelected.value[k] = !batchSelected.value[k];
}

function getSelectedItemsForSession(s: FlightSession): FlightEventItem[] {
  const combined = [...s.unmappedHigh, ...s.unmappedOther];
  return combined.filter((ev) => !!batchSelected.value[makeBatchKey(s.sid, ev.target)]);
}

function selectAllHighForSession(s: FlightSession) {
  triggerHaptic('light');
  const allSelected =
    s.unmappedHigh.length > 0 &&
    s.unmappedHigh.every((ev) => !!batchSelected.value[makeBatchKey(s.sid, ev.target)]);
  for (const ev of s.unmappedHigh) {
    batchSelected.value[makeBatchKey(s.sid, ev.target)] = !allSelected;
  }
}

function openBatchCaptureDialog(s: FlightSession) {
  const chosen = getSelectedItemsForSession(s);
  if (chosen.length === 0) {
    showToast(t('probeRadar.toastSelectOneUnmapped'));
    return;
  }
  triggerHaptic('medium');
  batchDialog.value = {
    pkg: s.pkg,
    items: chosen.map((ev) => ({
      key: ev.target,
      val: ev.detail && !ev.detail.startsWith('<') ? ev.detail : '1',
    })),
  };
}

async function confirmBatchCapture() {
  if (!batchDialog.value) return;
  const pkg = batchDialog.value.pkg;
  if (!/^[a-zA-Z0-9._-]+$/.test(pkg)) {
    showToast(t('probeRadar.toastInvalidPkg'));
    return;
  }
  const validItems = batchDialog.value.items
    .map((it) => ({ key: it.key.trim(), val: it.val.trim().replace(/[\r\n]/g, '') }))
    .filter((it) => isSafePropKey(it.key) && it.val.length > 0);

  if (validItems.length === 0) {
    showToast(t('probeRadar.toastInvalidVal'));
    return;
  }

  const res = await execCliWithTempStdin(['probe', 'capture-batch', pkg], JSON.stringify(validItems));
  if (res.errno === 0) {
    triggerHaptic('success');
    showToast(t('probeRadar.toastBatchCaptured', { count: validItems.length }));
    batchDialog.value = null;
    batchSelected.value = {};
    await handleRefresh();
  } else {
    showToast(t('probeRadar.toastBatchFailed'));
  }
}

function formatTimeShort(tsMs: number): string {
  if (!tsMs) return '';
  const d = new Date(tsMs > 1e12 ? tsMs : tsMs * 1000);
  return d.toLocaleTimeString();
}

function onRawFilterInput() {
  if (rawFilterDebounceTimer) clearTimeout(rawFilterDebounceTimer);
  rawFilterDebounceTimer = setTimeout(() => {
    rawFilterDebounceTimer = null;
    refreshAllProbeData(filterQuery.value, unmappedOnly.value);
  }, 300);
}

async function handleRefresh() {
  triggerHaptic('light');
  await Promise.all([
    fetchFlightSessions(),
    refreshAllProbeData(filterQuery.value, unmappedOnly.value),
  ]);
}

async function handleClearFlightOnly() {
  triggerHaptic('medium');
  await execRootShell(`${shellQuote(CLI_BIN)} daemon clear-logs`);
  batchSelected.value = {};
  await fetchFlightSessions();
  showToast(t('probeRadar.toastClearedFlight'));
}

async function handleClearCrashesOnly() {
  triggerHaptic('medium');
  await execRootShell(`${shellQuote(CLI_BIN)} probe clear-crashes`);
  await handleRefresh();
  showToast(t('probeRadar.toastClearedCrashes'));
}

async function handleClearProbe() {
  triggerHaptic('medium');
  await execRootShell(`${shellQuote(CLI_BIN)} probe clear`);
  batchSelected.value = {};
  await handleRefresh();
  showToast(t('probeRadar.toastClearedAll'));
}

async function handleClearTelemetry() {
  triggerHaptic('medium');
  await execRootShell(`${shellQuote(CLI_BIN)} probe clear-telemetry`);
  await handleRefresh();
  showToast(t('probeRadar.toastClearedTelemetry'));
}

function openCaptureDialog(pkg: string, key: string, currentVal: string) {
  triggerHaptic('light');
  captureTarget.value = {
    pkg,
    key,
    val: currentVal && !currentVal.startsWith('<') ? currentVal : '1',
  };
}

async function confirmCapture() {
  if (!captureTarget.value) return;
  const { pkg, key, val } = captureTarget.value;
  await captureUnmappedPropViaCli(pkg, key, val);
  captureTarget.value = null;
  await handleRefresh();
}

onMounted(() => {
  handleRefresh();
});

onUnmounted(() => {
  if (rawFilterDebounceTimer) {
    clearTimeout(rawFilterDebounceTimer);
    rawFilterDebounceTimer = null;
  }
});
</script>

<template>
  <section class="probe-stage">
    <!-- 顶部一键导出排障诊断包条 -->
    <div class="diag-banner liquid-glass" v-touch-glass>
      <div class="diag-copy">
        <div class="diag-title">{{ t('probeRadar.diagTitle') }}</div>
        <div class="diag-sub">{{ t('probeRadar.diagSub') }}</div>
      </div>
      <button class="btn-liquid tactile-press" @click="exportDiagnosticBundleViaCli()">
        <FileArchive :size="14" />
        <span>{{ t('probeRadar.exportBtn') }}</span>
      </button>
    </div>

    <!-- 顶部分区切换胶囊 -->
    <div class="mode-tabs liquid-glass">
      <button
        class="mode-tab tactile-press"
        :class="{ active: activeTab === 'flight' }"
        @click="activeTab = 'flight'; triggerHaptic('light')"
      >
        <Layers :size="14" />
        <span>{{ t('probeRadar.tabFlight') }}</span>
        <span class="tab-pill">{{ flightSessions.length }}</span>
      </button>
      <button
        class="mode-tab tactile-press"
        :class="{ active: activeTab === 'crash' }"
        @click="activeTab = 'crash'; triggerHaptic('light')"
      >
        <AlertTriangle :size="14" :class="{ 'text-danger': mirageStore.crashEvents.length > 0 }" />
        <span>{{ t('probeRadar.tabCrash') }}</span>
        <span v-if="mirageStore.crashEvents.length > 0" class="tab-pill danger">
          {{ mirageStore.crashEvents.length }}
        </span>
      </button>
      <button
        class="mode-tab tactile-press"
        :class="{ active: activeTab === 'raw' }"
        @click="activeTab = 'raw'; triggerHaptic('light')"
      >
        <Activity :size="14" />
        <span>{{ t('probeRadar.tabRaw') }}</span>
      </button>
    </div>

    <!-- ================================================================== -->
    <!-- Tab 1: 飞行记录仪 6 阶段诊断管线                                    -->
    <!-- ================================================================== -->
    <div v-if="activeTab === 'flight'" class="probe-card liquid-glass" v-touch-glass>
      <div class="card-head">
        <div>
          <h2>{{ t('probeRadar.flightTitle') }}</h2>
          <p class="radar-desc">{{ t('probeRadar.flightDesc') }}</p>
        </div>
      </div>

      <div class="radar-toolbar">
        <input
          v-model="filterQuery"
          type="text"
          class="liquid-input"
          :placeholder="t('probeRadar.flightSearchPh')"
        />
        <div class="toolbar-btns">
          <button
            class="btn-liquid-ghost tactile-press"
            :class="{ 'active-unmapped': warnOnly }"
            @click="warnOnly = !warnOnly; triggerHaptic('light')"
          >
            {{ t('probeRadar.warnOnlyBtn') }}
          </button>
          <button
            class="btn-liquid-danger tactile-press"
            :title="t('probeRadar.clearFlightTitle')"
            @click="handleClearFlightOnly"
          >
            <Trash2 :size="14" />
          </button>
          <button
            class="btn-liquid tactile-press"
            :title="t('apps.refreshBtn')"
            @click="handleRefresh"
          >
            <RefreshCw :size="14" :class="{ spinning: loadingSessions }" />
          </button>
        </div>
      </div>

      <div v-if="filteredSessions.length === 0" class="empty-box">
        {{ t('probeRadar.flightEmpty') }}
      </div>

      <div v-else class="session-list">
        <div
          v-for="s in filteredSessions"
          :key="s.sid"
          class="session-card"
          :class="{ 'has-err': s.hasErrors, 'has-warn': !s.hasErrors && s.hasWarnings }"
        >
          <!-- 会话头部 -->
          <div class="session-head" @click="toggleSessionExpand(s.sid)">
            <div class="session-id-col">
              <div class="session-title-row">
                <b class="pkg-highlight no-ml">{{ s.pkg }}</b>
                <span v-if="s.proc && s.proc !== s.pkg" class="subproc-badge">
                  {{ s.proc.slice(s.pkg.length) }}
                </span>
                <span class="sid-tag">#{{ s.sid }}</span>
              </div>
              <div class="session-meta-row">
                <span class="meta-chip"><Clock :size="11" /> +{{ s.totalMs }}ms</span>
                <span class="meta-chip" :class="s.zeroResidence ? 'chip-ok' : 'chip-info'">
                  <ShieldCheck :size="11" />
                  {{ s.zeroResidence ? t('apps.runtimeZeroRes') : t('probeRadar.residentRunning') }}
                </span>
                <span v-if="s.noiseCount > 0" class="meta-chip chip-muted">
                  {{ t('probeRadar.noiseFolded', { count: s.noiseCount }) }}
                </span>
                <span class="time-stamp">{{ formatTimeShort(s.startedAt) }}</span>
              </div>
            </div>
            <div class="expand-chevron">
              <ChevronUp v-if="expandedSessions[s.sid]" :size="16" />
              <ChevronDown v-else :size="16" />
            </div>
          </div>

          <!-- 6 格红/黄/绿管线状态条 -->
          <div class="pipeline-grid">
            <button
              v-for="(st, stIdx) in s.stages"
              :key="st.phase"
              class="stage-pill tactile-press"
              :class="[
                `st-${st.status}`,
                { selected: (selectedStageIdx[s.sid] ?? 0) === stIdx && expandedSessions[s.sid] },
              ]"
              @click="selectStage(s.sid, stIdx)"
            >
              <span class="stage-dot" />
              <span class="stage-name">{{ getStageLabel(st) }}</span>
              <span class="stage-res">{{ st.result }}</span>
            </button>
          </div>

          <!-- 展开的会话诊断明细 -->
          <div v-if="expandedSessions[s.sid]" class="session-body">
            <!-- 当前选中的阶段详情盒 -->
            <div v-if="getActiveStage(s)" class="stage-detail-box" :class="`st-box-${getActiveStage(s)!.status}`">
              <div class="stage-detail-top">
                <span class="stage-detail-title">
                  {{ getActiveStage(s)!.phase }} · {{ getStageLabel(getActiveStage(s)!) }}
                </span>
                <div class="stage-detail-badges">
                  <span class="badge-tag">{{ getActiveStage(s)!.result }}</span>
                  <span v-if="getActiveStage(s)!.errno !== 0" class="badge-tag crash">
                    errno={{ getActiveStage(s)!.errno }}
                  </span>
                  <span class="time-stamp">+{{ getActiveStage(s)!.dtMs }}ms</span>
                </div>
              </div>
              <div class="stage-detail-line">
                <span class="detail-target">{{ getActiveStage(s)!.target }}</span>
                <span class="detail-text">{{ getActiveStage(s)!.detail || t('probeRadar.noExtraDetail') }}</span>
              </div>
              <div v-if="s.blockers.length > 0 && getActiveStage(s)!.phase === '6_verdict'" class="blockers-row">
                <span class="blocker-label">{{ t('probeRadar.blockersLabel') }}</span>
                <span v-for="blk in s.blockers" :key="blk" class="blocker-chip">{{ blk }}</span>
              </div>
            </div>

            <!-- 会话内部 4 标签：告警 / 高价值未映射 / 其他未映射 / 运行时明细 -->
            <div class="inner-tabs">
              <button
                class="inner-tab"
                :class="{ active: getInnerTab(s.sid) === 'warnings' }"
                @click="setInnerTab(s.sid, 'warnings')"
              >
                {{ t('probeRadar.innerTabWarnings', { count: s.warnings.length }) }}
              </button>
              <button
                class="inner-tab"
                :class="{ active: getInnerTab(s.sid) === 'high' }"
                @click="setInnerTab(s.sid, 'high')"
              >
                {{ t('probeRadar.innerTabHigh', { count: s.unmappedHigh.length }) }}
              </button>
              <button
                class="inner-tab"
                :class="{ active: getInnerTab(s.sid) === 'other' }"
                @click="setInnerTab(s.sid, 'other')"
              >
                {{ t('probeRadar.innerTabOther', { count: s.unmappedOther.length }) }}
              </button>
              <button
                class="inner-tab"
                :class="{ active: getInnerTab(s.sid) === 'runtime' }"
                @click="setInnerTab(s.sid, 'runtime')"
              >
                {{ t('probeRadar.innerTabRuntime', { count: s.runtimeEvents.length }) }}
              </button>
            </div>

            <!-- 1) 告警与降级 -->
            <div v-if="getInnerTab(s.sid) === 'warnings'" class="inner-list">
              <div v-if="s.warnings.length === 0" class="mini-empty">
                {{ t('probeRadar.warningsEmpty') }}
              </div>
              <div v-for="(ev, i) in s.warnings" :key="i" class="event-item warn-item">
                <div class="event-top">
                  <div class="event-line">
                    <span class="badge-tag" :class="ev.level === 'ERR' ? 'crash' : 'unmapped'">
                      {{ ev.domain }}
                    </span>
                    <span class="key-text">{{ ev.target }}</span>
                    <span class="val-text">➔ {{ ev.result }}</span>
                    <span v-if="ev.errno !== 0" class="badge-tag crash ml-4">errno={{ ev.errno }}</span>
                    <span v-if="ev.count > 1" class="count-pill">×{{ ev.count }}</span>
                  </div>
                </div>
                <div v-if="ev.detail" class="val-text no-ml">{{ ev.detail }}</div>
                <div v-if="ev.stack" class="stack-box">↳ {{ ev.stack }}</div>
              </div>
            </div>

            <!-- 2) 高价值硬件未映射属性（支持多选批量入库） -->
            <div v-else-if="getInnerTab(s.sid) === 'high'" class="inner-list">
              <div v-if="s.unmappedHigh.length > 0" class="batch-bar">
                <button class="btn-liquid-ghost mini-btn tactile-press" @click="selectAllHighForSession(s)">
                  {{ t('probeRadar.toggleAllHighBtn') }}
                </button>
                <button
                  class="btn-liquid mini-btn tactile-press"
                  :disabled="getSelectedItemsForSession(s).length === 0"
                  @click="openBatchCaptureDialog(s)"
                >
                  <PlusCircle :size="12" />
                  <span>{{ t('probeRadar.batchCaptureCount', { count: getSelectedItemsForSession(s).length }) }}</span>
                </button>
              </div>
              <div v-if="s.unmappedHigh.length === 0" class="mini-empty">
                {{ t('probeRadar.highEmpty') }}
              </div>
              <div v-for="(ev, i) in s.unmappedHigh" :key="i" class="event-item high-item">
                <div class="event-top">
                  <div class="check-row" @click="toggleBatchItem(s.sid, ev.target)">
                    <span class="check-box" :class="{ checked: !!batchSelected[makeBatchKey(s.sid, ev.target)] }">
                      <Check v-if="batchSelected[makeBatchKey(s.sid, ev.target)]" :size="11" />
                    </span>
                    <div class="event-line">
                      <span class="badge-tag unmapped">HW_KEY</span>
                      <span class="key-text">{{ ev.target }}</span>
                      <span class="val-text">➔ {{ ev.detail }}</span>
                      <span v-if="ev.count > 1" class="count-pill">×{{ ev.count }}</span>
                    </div>
                  </div>
                  <button
                    class="capture-btn tactile-press"
                    @click="openCaptureDialog(s.pkg, ev.target, ev.detail)"
                  >
                    <PlusCircle :size="12" />
                    <span>{{ t('probeRadar.captureShortBtn') }}</span>
                  </button>
                </div>
                <div v-if="ev.stack" class="stack-box">↳ {{ ev.stack }}</div>
              </div>
            </div>

            <!-- 3) 其他未映射属性 -->
            <div v-else-if="getInnerTab(s.sid) === 'other'" class="inner-list">
              <div v-if="s.unmappedOther.length > 0 && getSelectedItemsForSession(s).length > 0" class="batch-bar">
                <span class="val-text no-ml">
                  {{ t('probeRadar.selectedCount', { count: getSelectedItemsForSession(s).length }) }}
                </span>
                <button class="btn-liquid mini-btn tactile-press" @click="openBatchCaptureDialog(s)">
                  <PlusCircle :size="12" />
                  <span>{{ t('probeRadar.batchCaptureShort') }}</span>
                </button>
              </div>
              <div v-if="s.unmappedOther.length === 0" class="mini-empty">
                {{ t('probeRadar.otherEmpty', { count: s.noiseCount }) }}
              </div>
              <div v-for="(ev, i) in s.unmappedOther" :key="i" class="event-item">
                <div class="event-top">
                  <div class="check-row" @click="toggleBatchItem(s.sid, ev.target)">
                    <span class="check-box" :class="{ checked: !!batchSelected[makeBatchKey(s.sid, ev.target)] }">
                      <Check v-if="batchSelected[makeBatchKey(s.sid, ev.target)]" :size="11" />
                    </span>
                    <div class="event-line">
                      <span class="badge-tag">{{ ev.domain }}</span>
                      <span class="key-text">{{ ev.target }}</span>
                      <span class="val-text">➔ {{ ev.detail }}</span>
                      <span v-if="ev.count > 1" class="count-pill">×{{ ev.count }}</span>
                    </div>
                  </div>
                  <button
                    class="capture-btn tactile-press"
                    @click="openCaptureDialog(s.pkg, ev.target, ev.detail)"
                  >
                    <PlusCircle :size="12" />
                    <span>{{ t('probeRadar.captureShortBtn') }}</span>
                  </button>
                </div>
                <div v-if="ev.stack" class="stack-box">↳ {{ ev.stack }}</div>
              </div>
            </div>

            <!-- 4) 运行时命中明细 -->
            <div v-else class="inner-list">
              <div v-if="s.runtimeEvents.length === 0" class="mini-empty">
                {{ t('probeRadar.runtimeEmpty') }}
              </div>
              <div v-for="(ev, i) in s.runtimeEvents" :key="i" class="event-item">
                <div class="event-top">
                  <div class="event-line">
                    <span class="badge-tag tele">{{ ev.domain }}</span>
                    <span class="key-text">{{ ev.target }}</span>
                    <span class="val-text">➔ {{ ev.detail }}</span>
                    <span v-if="ev.count > 1" class="count-pill">×{{ ev.count }}</span>
                  </div>
                  <span class="time-stamp">+{{ ev.dtMs }}ms</span>
                </div>
                <div v-if="ev.stack" class="stack-box">↳ {{ ev.stack }}</div>
              </div>
            </div>
          </div>
        </div>
      </div>
    </div>

    <!-- ================================================================== -->
    <!-- Tab 2: Native 崩溃现场诊断 + Zygisk 实时注入遥测                    -->
    <!-- ================================================================== -->
    <template v-else-if="activeTab === 'crash'">
      <div class="probe-card crash-border liquid-glass" v-touch-glass>
        <div class="card-head">
          <div class="head-title">
            <AlertTriangle :size="16" class="text-danger" />
            <h2>{{ t('probe.crashTitle') }}</h2>
          </div>
          <button class="btn-liquid-danger tactile-press" @click="handleClearCrashesOnly">
            <Trash2 :size="13" />
            <span>{{ t('probeRadar.clearCrashBtn') }}</span>
          </button>
        </div>

        <div v-if="mirageStore.crashEvents.length === 0" class="empty-box">
          {{ t('probe.crashEmpty') }}
        </div>
        <div v-else class="event-scroll short-scroll">
          <div v-for="(c, i) in mirageStore.crashEvents" :key="i" class="event-item crash-item">
            <div class="event-top">
              <span class="badge-tag crash">{{ c.signal }}</span>
              <b class="pkg-highlight">{{ c.pkg }}</b>
              <span class="val-text">{{ c.detail }}</span>
            </div>
            <div v-if="c.stack" class="stack-box crash-stack">
              💥 {{ c.stack }}
            </div>
          </div>
        </div>
      </div>

      <div class="probe-card liquid-glass" v-touch-glass>
        <div class="card-head">
          <div class="head-title">
            <Activity :size="16" class="text-cyan" />
            <h2>{{ t('probe.teleTitle') }}</h2>
          </div>
          <button class="btn-liquid-ghost tactile-press" @click="handleClearTelemetry">
            <Trash2 :size="13" />
            <span>{{ t('probe.clearTele') }}</span>
          </button>
        </div>

        <div v-if="mirageStore.telemetryEvents.length === 0" class="empty-box">
          {{ t('probe.teleEmpty') }}
        </div>
        <div v-else class="event-scroll short-scroll">
          <div v-for="(tm, idx) in mirageStore.telemetryEvents" :key="idx" class="event-item">
            <div class="event-top">
              <div>
                <span class="badge-tag tele">INJECTED</span>
                <b class="pkg-highlight">{{ tm.pkg }}</b>
                <span class="pid-tag">(PID: {{ tm.pid }})</span>
                <span class="tele-summary">➔ {{ tm.model }} · {{ tm.gpu }} · {{ tm.ram }}</span>
              </div>
              <span class="time-stamp">
                {{ tm.timestamp ? new Date(tm.timestamp * 1000).toLocaleTimeString() : '' }}
              </span>
            </div>
          </div>
        </div>
      </div>
    </template>

    <!-- ================================================================== -->
    <!-- Tab 3: 经典原始探针与调用栈回溯流（向下兼容）                         -->
    <!-- ================================================================== -->
    <div v-else class="probe-card liquid-glass" v-touch-glass>
      <div class="card-head">
        <div>
          <h2>{{ t('probe.radarTitle') }}</h2>
          <p class="radar-desc">{{ t('probe.radarDesc') }}</p>
        </div>
      </div>

      <div class="radar-toolbar">
        <input
          v-model="filterQuery"
          type="text"
          class="liquid-input"
          :placeholder="t('probe.filterPlaceholder')"
          @input="onRawFilterInput"
        />
        <div class="toolbar-btns">
          <button
            class="btn-liquid-ghost tactile-press"
            :class="{ 'active-unmapped': unmappedOnly }"
            @click="unmappedOnly = !unmappedOnly; handleRefresh()"
          >
            {{ t('probe.unmappedOnly') }}
          </button>
          <button class="btn-liquid-danger tactile-press" @click="handleClearProbe">
            <Trash2 :size="14" />
          </button>
          <button class="btn-liquid tactile-press" @click="handleRefresh">
            <RefreshCw :size="14" />
          </button>
        </div>
      </div>

      <div v-if="mirageStore.probeEvents.length === 0" class="empty-box">
        {{ t('probeRadar.rawEmpty') }}
      </div>
      <div v-else class="event-scroll">
        <div v-for="(ev, idx) in mirageStore.probeEvents" :key="idx" class="event-item">
          <div class="event-top">
            <div class="event-line">
              <span class="badge-tag" :class="{ unmapped: ev.unmapped }">{{ ev.domain }}</span>
              <b class="pkg-highlight">{{ ev.pkg }}</b>
              <span class="key-text">{{ ev.key }}</span>
              <span class="val-text">➔ {{ ev.value }}</span>
            </div>

            <button
              v-if="ev.unmapped"
              class="capture-btn tactile-press"
              @click="openCaptureDialog(ev.pkg, ev.key, ev.value)"
            >
              <PlusCircle :size="13" />
              <span>{{ t('probe.captureBtn') }}</span>
            </button>
          </div>

          <div v-if="ev.stack" class="stack-box">
            ↳ {{ t('probe.stackPrefix') }} {{ ev.stack }}
          </div>
        </div>
      </div>
    </div>

    <!-- 单条属性捕获弹窗 -->
    <Transition name="view-morph">
      <div v-if="captureTarget" class="modal-overlay" @click.self="captureTarget = null">
        <div class="capture-dialog liquid-glass liquid-glass-elevated">
          <h3>{{ t('probeRadar.captureModalTitle') }}</h3>
          <p class="cap-sub">{{ t('probeRadar.targetAppLabel') }} <b>{{ captureTarget.pkg }}</b></p>
          <p class="cap-sub">{{ t('probeRadar.propKeyLabel') }} <code>{{ captureTarget.key }}</code></p>
          <input
            v-model="captureTarget.val"
            class="liquid-input"
            :placeholder="t('probeRadar.spoofValPh')"
          />
          <div class="cap-actions">
            <button class="btn-liquid-ghost tactile-press" @click="captureTarget = null">
              {{ t('templates.cancelBtn') }}
            </button>
            <button class="btn-liquid tactile-press" @click="confirmCapture">
              {{ t('probeRadar.writeAndCompileBtn') }}
            </button>
          </div>
        </div>
      </div>
    </Transition>

    <!-- 批量属性捕获弹窗 -->
    <Transition name="view-morph">
      <div v-if="batchDialog" class="modal-overlay" @click.self="batchDialog = null">
        <div class="capture-dialog batch-dialog liquid-glass liquid-glass-elevated">
          <h3>{{ t('probeRadar.batchModalTitle') }}</h3>
          <p class="cap-sub">
            {{ t('probeRadar.batchModalSub', { pkg: batchDialog.pkg, count: batchDialog.items.length }) }}
          </p>
          <div class="batch-edit-scroll">
            <div v-for="(it, idx) in batchDialog.items" :key="it.key" class="batch-edit-row">
              <code class="batch-key">{{ it.key }}</code>
              <input
                v-model="batchDialog.items[idx].val"
                class="liquid-input"
                :placeholder="t('probeRadar.spoofValShortPh')"
              />
            </div>
          </div>
          <div class="cap-actions">
            <button class="btn-liquid-ghost tactile-press" @click="batchDialog = null">
              {{ t('templates.cancelBtn') }}
            </button>
            <button class="btn-liquid tactile-press" @click="confirmBatchCapture">
              {{ t('probeRadar.writeAllCompileBtn') }}
            </button>
          </div>
        </div>
      </div>
    </Transition>
  </section>
</template>

<style scoped>
.probe-stage {
  display: flex;
  flex-direction: column;
  gap: 13px;
}

.diag-banner {
  padding: 13px 15px;
  display: flex;
  justify-content: space-between;
  align-items: center;
  gap: 12px;
}

.diag-title {
  font-size: 13.5px;
  font-weight: 800;
}

.diag-sub {
  font-size: 11px;
  color: var(--text-secondary);
  margin-top: 2px;
}

.mode-tabs {
  display: grid;
  grid-template-columns: repeat(3, 1fr);
  gap: 6px;
  padding: 5px;
  border-radius: 18px;
}

.mode-tab {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  gap: 5px;
  padding: 8px 6px;
  border-radius: 13px;
  font-size: 12px;
  font-weight: 700;
  color: var(--text-secondary);
  background: transparent;
  border: 1px solid transparent;
  transition: all 0.2s ease;
}

.mode-tab.active {
  color: var(--text-primary);
  background: rgba(var(--accent-primary-rgb), 0.18);
  border-color: rgba(var(--accent-primary-rgb), 0.42);
}

.tab-pill {
  padding: 1px 6px;
  border-radius: 99px;
  font-size: 10px;
  font-weight: 800;
  background: rgba(255, 255, 255, 0.12);
}

.tab-pill.danger {
  background: rgba(244, 63, 94, 0.24);
  color: #f43f5e;
}

.probe-card {
  padding: 16px;
}

.crash-border {
  border-color: rgba(244, 63, 94, 0.35);
}

.card-head {
  display: flex;
  justify-content: space-between;
  align-items: center;
  gap: 8px;
  margin-bottom: 10px;
}

.head-title {
  display: flex;
  align-items: center;
  gap: 8px;
}

.card-head h2 {
  font-size: 14.5px;
  font-weight: 800;
}

.text-danger { color: #f43f5e; }
.text-cyan { color: var(--accent-secondary); }

.radar-desc {
  font-size: 11.5px;
  color: var(--text-secondary);
  margin-top: 4px;
}

.radar-toolbar {
  display: flex;
  gap: 8px;
  margin-bottom: 12px;
  flex-wrap: wrap;
}

.radar-toolbar .liquid-input {
  flex: 1;
  min-width: 180px;
}

.toolbar-btns {
  display: flex;
  gap: 6px;
}

.spinning {
  animation: spin 0.8s linear infinite;
}

@keyframes spin {
  from { transform: rotate(0deg); }
  to { transform: rotate(360deg); }
}

.active-unmapped {
  background: rgba(245, 158, 11, 0.22);
  color: #f59e0b;
  border-color: rgba(245, 158, 11, 0.5);
}

/* 飞行记录仪会话卡片 */
.session-list {
  display: flex;
  flex-direction: column;
  gap: 11px;
}

.session-card {
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  border-radius: 16px;
  padding: 12px;
  display: flex;
  flex-direction: column;
  gap: 10px;
}

.session-card.has-warn {
  border-color: rgba(245, 158, 11, 0.42);
}

.session-card.has-err {
  border-color: rgba(244, 63, 94, 0.48);
}

.session-head {
  display: flex;
  justify-content: space-between;
  align-items: flex-start;
  gap: 8px;
  cursor: pointer;
}

.session-id-col {
  display: flex;
  flex-direction: column;
  gap: 5px;
  min-width: 0;
}

.session-title-row {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 6px;
  font-size: 12.5px;
}

.subproc-badge {
  padding: 1px 6px;
  border-radius: 6px;
  font-size: 10px;
  font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
  background: rgba(var(--accent-secondary-rgb), 0.16);
  color: var(--accent-secondary);
}

.sid-tag {
  font-size: 10.5px;
  font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
  color: var(--text-muted);
}

.session-meta-row {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 6px;
}

.meta-chip {
  display: inline-flex;
  align-items: center;
  gap: 3px;
  font-size: 10px;
  font-weight: 700;
  padding: 2px 7px;
  border-radius: 99px;
  background: rgba(255, 255, 255, 0.08);
  color: var(--text-secondary);
}

.meta-chip.chip-ok {
  background: rgba(16, 185, 129, 0.18);
  color: #10b981;
}

.meta-chip.chip-info {
  background: rgba(var(--accent-primary-rgb), 0.16);
  color: var(--accent-primary);
}

.meta-chip.chip-muted {
  color: var(--text-muted);
}

.expand-chevron {
  color: var(--text-secondary);
  padding: 2px;
}

/* 6 格诊断管线条 */
.pipeline-grid {
  display: grid;
  grid-template-columns: repeat(3, 1fr);
  gap: 6px;
}

@media (min-width: 640px) {
  .pipeline-grid {
    grid-template-columns: repeat(6, 1fr);
  }
}

.stage-pill {
  display: flex;
  flex-direction: column;
  align-items: flex-start;
  gap: 2px;
  padding: 6px 8px;
  border-radius: 10px;
  border: 1px solid var(--glass-border);
  background: rgba(255, 255, 255, 0.04);
  text-align: left;
  min-width: 0;
}

.stage-pill.selected {
  box-shadow: 0 0 0 1.5px var(--accent-primary);
}

.stage-dot {
  width: 6px;
  height: 6px;
  border-radius: 50%;
  background: var(--text-muted);
}

.stage-name {
  font-size: 10.5px;
  font-weight: 800;
  color: var(--text-primary);
  white-space: nowrap;
}

.stage-res {
  font-size: 9.5px;
  font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
  color: var(--text-secondary);
  max-width: 100%;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.stage-pill.st-ok {
  border-color: rgba(16, 185, 129, 0.35);
  background: rgba(16, 185, 129, 0.1);
}
.stage-pill.st-ok .stage-dot { background: #10b981; }
.stage-pill.st-ok .stage-res { color: #10b981; }

.stage-pill.st-warn {
  border-color: rgba(245, 158, 11, 0.45);
  background: rgba(245, 158, 11, 0.12);
}
.stage-pill.st-warn .stage-dot { background: #f59e0b; }
.stage-pill.st-warn .stage-res { color: #f59e0b; }

.stage-pill.st-err {
  border-color: rgba(244, 63, 94, 0.5);
  background: rgba(244, 63, 94, 0.14);
}
.stage-pill.st-err .stage-dot { background: #f43f5e; }
.stage-pill.st-err .stage-res { color: #f43f5e; }

.stage-pill.st-info {
  border-color: rgba(var(--accent-secondary-rgb), 0.35);
  background: rgba(var(--accent-secondary-rgb), 0.08);
}
.stage-pill.st-info .stage-dot { background: var(--accent-secondary); }

.stage-pill.st-pending {
  border-style: dashed;
  opacity: 0.65;
}

.session-body {
  display: flex;
  flex-direction: column;
  gap: 9px;
  border-top: 1px solid var(--glass-border);
  padding-top: 9px;
}

.stage-detail-box {
  border-radius: 12px;
  padding: 9px 11px;
  background: rgba(0, 0, 0, 0.14);
  border: 1px solid var(--glass-border);
  display: flex;
  flex-direction: column;
  gap: 5px;
  font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
  font-size: 11px;
}

.stage-detail-box.st-box-warn { border-color: rgba(245, 158, 11, 0.45); }
.stage-detail-box.st-box-err  { border-color: rgba(244, 63, 94, 0.5); }

.stage-detail-top {
  display: flex;
  justify-content: space-between;
  align-items: center;
  flex-wrap: wrap;
  gap: 6px;
}

.stage-detail-title {
  font-weight: 800;
  color: var(--text-primary);
}

.stage-detail-badges {
  display: flex;
  align-items: center;
  gap: 6px;
}

.stage-detail-line {
  display: flex;
  flex-direction: column;
  gap: 3px;
  word-break: break-all;
}

.detail-target {
  color: var(--accent-secondary);
  font-weight: 700;
}

.detail-text {
  color: var(--text-secondary);
  line-height: 1.45;
}

.blockers-row {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 5px;
  margin-top: 2px;
}

.blocker-label {
  font-size: 10.5px;
  color: var(--text-muted);
}

.blocker-chip {
  padding: 1px 6px;
  border-radius: 6px;
  font-size: 10px;
  font-weight: 700;
  background: rgba(245, 158, 11, 0.16);
  color: #f59e0b;
}

.inner-tabs {
  display: flex;
  gap: 6px;
  overflow-x: auto;
  padding-bottom: 2px;
}

.inner-tab {
  padding: 5px 10px;
  border-radius: 9px;
  font-size: 11px;
  font-weight: 700;
  white-space: nowrap;
  color: var(--text-secondary);
  background: rgba(255, 255, 255, 0.05);
  border: 1px solid var(--glass-border);
}

.inner-tab.active {
  color: var(--text-primary);
  background: rgba(var(--accent-primary-rgb), 0.2);
  border-color: rgba(var(--accent-primary-rgb), 0.45);
}

.inner-list {
  display: flex;
  flex-direction: column;
  gap: 7px;
  max-height: 300px;
  overflow-y: auto;
}

.batch-bar {
  display: flex;
  justify-content: space-between;
  align-items: center;
  gap: 8px;
}

.mini-btn {
  padding: 5px 10px;
  font-size: 11px;
  border-radius: 9px;
}

.check-row {
  display: flex;
  align-items: flex-start;
  gap: 7px;
  cursor: pointer;
  min-width: 0;
  flex: 1;
}

.check-box {
  width: 16px;
  height: 16px;
  border-radius: 5px;
  border: 1.5px solid var(--glass-border);
  display: inline-flex;
  align-items: center;
  justify-content: center;
  flex-shrink: 0;
  margin-top: 1px;
}

.check-box.checked {
  background: var(--accent-primary);
  border-color: var(--accent-primary);
  color: #fff;
}

.count-pill {
  margin-left: 6px;
  padding: 1px 5px;
  border-radius: 6px;
  font-size: 10px;
  font-weight: 800;
  background: rgba(var(--accent-primary-rgb), 0.18);
  color: var(--accent-primary);
}

.mini-empty {
  text-align: center;
  padding: 14px 8px;
  font-size: 11.5px;
  color: var(--text-muted);
}

.event-scroll {
  display: flex;
  flex-direction: column;
  gap: 8px;
  max-height: 460px;
  overflow-y: auto;
}

.short-scroll {
  max-height: 200px;
}

.event-item {
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  border-radius: 12px;
  padding: 9px 12px;
  font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
  font-size: 11px;
  display: flex;
  flex-direction: column;
  gap: 6px;
}

.high-item {
  border-color: rgba(245, 158, 11, 0.35);
}

.warn-item {
  border-color: rgba(244, 63, 94, 0.35);
}

.event-top {
  display: flex;
  justify-content: space-between;
  align-items: center;
  gap: 8px;
}

.event-line {
  word-break: break-all;
}

.badge-tag {
  padding: 2px 6px;
  border-radius: 6px;
  font-size: 10px;
  font-weight: 800;
  background: rgba(var(--accent-primary-rgb), 0.22);
  color: var(--accent-primary);
}

.badge-tag.unmapped {
  background: rgba(245, 158, 11, 0.2);
  color: #f59e0b;
  border: 1px solid rgba(245, 158, 11, 0.45);
}

.badge-tag.crash {
  background: rgba(244, 63, 94, 0.22);
  color: #f43f5e;
}

.badge-tag.tele {
  background: rgba(16, 185, 129, 0.2);
  color: #10b981;
}

.pkg-highlight {
  color: var(--accent-secondary);
  margin-left: 6px;
}

.no-ml { margin-left: 0 !important; }
.ml-4 { margin-left: 4px; }

.key-text {
  color: var(--text-primary);
  margin-left: 8px;
  font-weight: 600;
}

.val-text {
  color: var(--text-secondary);
  margin-left: 6px;
}

.pid-tag {
  color: var(--text-muted);
  margin-left: 5px;
}

.tele-summary {
  color: #10b981;
  margin-left: 8px;
}

.time-stamp {
  font-size: 10px;
  color: var(--text-muted);
  white-space: nowrap;
}

.stack-box {
  font-size: 10.5px;
  color: var(--accent-secondary);
  background: rgba(var(--accent-secondary-rgb), 0.09);
  border-left: 2.5px solid var(--accent-secondary);
  padding: 5px 9px;
  border-radius: 0 8px 8px 0;
  word-break: break-all;
  line-height: 1.45;
}

.crash-stack {
  color: #f43f5e;
  background: rgba(244, 63, 94, 0.1);
  border-left-color: #f43f5e;
}

.capture-btn {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  background: rgba(245, 158, 11, 0.18);
  color: #f59e0b;
  border: 1px solid rgba(245, 158, 11, 0.4);
  padding: 4px 9px;
  border-radius: 8px;
  font-size: 11px;
  font-weight: 700;
  white-space: nowrap;
}

.empty-box {
  text-align: center;
  padding: 20px;
  font-size: 12px;
  color: var(--text-secondary);
}

.modal-overlay {
  position: fixed;
  inset: 0;
  background: rgba(3, 5, 12, 0.65);
  backdrop-filter: blur(8px);
  display: flex;
  align-items: center;
  justify-content: center;
  padding: 16px;
  z-index: 190;
}

.capture-dialog {
  width: 100%;
  max-width: 420px;
  padding: 18px;
  border-radius: 24px;
  display: flex;
  flex-direction: column;
  gap: 10px;
}

.batch-edit-scroll {
  display: flex;
  flex-direction: column;
  gap: 8px;
  max-height: 280px;
  overflow-y: auto;
}

.batch-edit-row {
  display: flex;
  flex-direction: column;
  gap: 4px;
}

.batch-key {
  font-size: 11px;
  color: var(--accent-secondary);
  word-break: break-all;
}

.cap-sub {
  font-size: 12px;
  color: var(--text-secondary);
  word-break: break-all;
}

.cap-actions {
  display: flex;
  justify-content: flex-end;
  gap: 8px;
  margin-top: 6px;
}
</style>
