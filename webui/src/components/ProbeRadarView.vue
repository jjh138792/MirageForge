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
  FileText,
  Terminal,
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
  hasAlertLog?: boolean;
  hasTraceLog?: boolean;
  autopsyVerdict?: string;
  stages: FlightStageSummary[];
  warnings: FlightEventItem[];
  unmappedHigh: FlightEventItem[];
  unmappedOther: FlightEventItem[];
  noiseCount: number;
  runtimeEvents: FlightEventItem[];
}

interface BlackboxSessionSummary {
  sid: string;
  pkg: string;
  proc: string;
  pid: number;
  hasAlert: boolean;
  hasTrace: boolean;
  alertBytes: number;
  traceBytes: number;
  mtimeSec: number;
  autopsyVerdict?: string;
  hasInFlightAbort: boolean;
}

interface SessionLogPayload {
  sid: string;
  kind: 'alert' | 'trace' | string;
  exists: boolean;
  lines: number;
  content: string;
}

interface LiblogEntry {
  seq: number;
  tsSec: number;
  tsNsec: number;
  pid: number;
  tid: number;
  uid: number;
  lid: number;
  priority: number;
  tag: string;
  message: string;
}

type MainTab = 'alerts' | 'trace' | 'probe';
type SessionInnerTab = 'warnings' | 'high' | 'other' | 'runtime';
type TraceSourceTab = 'alert' | 'trace' | 'liblog';
type TraceQuickFilter = 'all' | 'diff' | 'warn' | 'autopsy';

const { t } = useI18n();
const activeTab = ref<MainTab>('alerts');
const filterQuery = ref('');
const warnOnly = ref(false);
const unmappedOnly = ref(false);
const loadingSessions = ref(false);

const flightSessions = ref<FlightSession[]>([]);
const expandedSessions = ref<Record<string, boolean>>({});
const selectedStageIdx = ref<Record<string, number>>({});
const sessionInnerTab = ref<Record<string, SessionInnerTab>>({});
const batchSelected = ref<Record<string, boolean>>({});

// 1C 黑匣子完整 Trace 与进程外 liblog / dmesg 状态
const blackboxSessions = ref<BlackboxSessionSummary[]>([]);
const selectedTraceSid = ref('');
const traceSourceTab = ref<TraceSourceTab>('trace');
const traceFilterText = ref('');
const traceQuickFilter = ref<TraceQuickFilter>('all');
const traceLogContent = ref('');
const traceLogLineCount = ref(0);
const loadingTrace = ref(false);
const liblogEntries = ref<LiblogEntry[]>([]);

const dmesgMirror = ref(false);
const dmesgBusy = ref(false);
const liblogActive = ref(false);
const trackedPids = ref(0);

const captureTarget = ref<{ pkg: string; key: string; val: string } | null>(null);
const batchDialog = ref<{ pkg: string; items: Array<{ key: string; val: string }> } | null>(null);

let rawFilterDebounceTimer: ReturnType<typeof setTimeout> | null = null;

function getStageLabel(st: FlightStageSummary): string {
  const key = `probeRadar.stage_${st.phase}`;
  const translated = t(key);
  return translated !== key ? translated : st.label;
}

function verdictBadgeClass(verdict?: string): string {
  if (!verdict) return '';
  if (verdict.startsWith('BLAME_MIRAGE')) return 'crash';
  if (verdict === 'SUSPECT_ANTICHEAT_KILL' || verdict === 'EXTERNAL_OR_APP_CRASH') return 'unmapped';
  return 'tele';
}

function formatPriorityChar(p: number): string {
  if (p === 2) return 'V';
  if (p === 3) return 'D';
  if (p === 4) return 'I';
  if (p === 5) return 'W';
  if (p === 6) return 'E';
  if (p === 7) return 'F';
  return '?';
}

function formatLidName(lid: number): string {
  if (lid === 0) return 'main';
  if (lid === 3) return 'sys';
  if (lid === 4) return 'crash';
  return 'log';
}

function formatBytesShort(bytes: number): string {
  if (bytes < 1024) return `${bytes}B`;
  return `${(bytes / 1024).toFixed(1)}KB`;
}

function splitFoldedValue(raw: string): { value: string; foldBadge: string } {
  const m = raw.match(/^(.*?)\s+\[(x\d+)\]$/);
  if (m) {
    return { value: m[1], foldBadge: m[2] };
  }
  return { value: raw, foldBadge: '' };
}

const filteredSessions = computed(() => {
  const q = filterQuery.value.trim().toLowerCase();
  return flightSessions.value.filter((s) => {
    if (warnOnly.value && !s.hasWarnings && !s.hasErrors && !s.autopsyVerdict) {
      return false;
    }
    if (!q) return true;
    if (
      s.pkg.toLowerCase().includes(q) ||
      s.proc.toLowerCase().includes(q) ||
      s.sid.toLowerCase().includes(q) ||
      (s.autopsyVerdict && s.autopsyVerdict.toLowerCase().includes(q))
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

const filteredTraceLines = computed(() => {
  const q = traceFilterText.value.trim().toLowerCase();
  const mode = traceQuickFilter.value;

  if (traceSourceTab.value === 'liblog') {
    return liblogEntries.value
      .map(
        (e) =>
          `#${e.seq} ${formatLidName(e.lid)} ${formatPriorityChar(e.priority)}/${e.tag}(pid=${e.pid}): ${e.message}`
      )
      .filter((line) => {
        const low = line.toLowerCase();
        if (mode === 'warn' && !/\s[wef]\//.test(low)) return false;
        if (mode === 'autopsy' && !low.includes('sig') && !low.includes('fatal') && !low.includes('crash')) {
          return false;
        }
        return !q || low.includes(q);
      });
  }

  if (!traceLogContent.value) return [];
  return traceLogContent.value.split('\n').filter((line) => {
    if (!line.trim()) return false;
    const low = line.toLowerCase();
    if (mode === 'diff' && !low.includes('[diff]') && !low.includes('diff_')) return false;
    if (
      mode === 'warn' &&
      !low.includes('[warn]') &&
      !low.includes('[err]') &&
      !low.includes('[fatal]') &&
      !low.includes('[fallback]') &&
      !low.includes('mismatch')
    ) {
      return false;
    }
    if (mode === 'autopsy' && !low.includes('autopsy') && !low.includes('in_flight') && !low.includes('verdict=')) {
      return false;
    }
    return !q || low.includes(q);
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
      hasAlertLog: true,
      hasTraceLog: true,
      autopsyVerdict: '',
      stages: [
        { phase: '1_config', label: t('probeRadar.stage_1_config'), status: 'ok', result: 'UDS_HIT', errno: 0, dtMs: 2, target: 'NX789J', detail: 'ver=1.5.0 gpu=Adreno (TM) 830(safe) ram=24GB prop=mount_ns vfs=mount_ns bb=1 probe=1' },
        { phase: '2_prop_engine', label: t('probeRadar.stage_2_prop_engine'), status: 'ok', result: 'ACTIVE', errno: 0, dtMs: 5, target: 'mount_ns->mount_ns', detail: 'verified=114 inserted=32 vmas=13/13' },
        { phase: '3_vfs_mountns', label: t('probeRadar.stage_3_vfs_mountns'), status: 'ok', result: 'MOUNTED', errno: 0, dtMs: 11, target: '/proc+/sys', detail: 'mounted=4/4 cpu_dir=8c/2p+bus live=3 unified_ns=t1-anon-xattr' },
        { phase: '4_got_plt', label: t('probeRadar.stage_4_got_plt'), status: 'ok', result: 'ACTIVE', errno: 0, dtMs: 13, target: 'elf_boundary', detail: 'plt_segs=18 got_libs=2 file_io_plt=0 gpu_mode=safe' },
        { phase: '5_java_binder', label: t('probeRadar.stage_5_java_binder'), status: 'ok', result: 'APPLIED', errno: 0, dtMs: 14, target: 'Build/GLES/Binder', detail: 'build_fields=24 gles_jni=1 binder_mem=1 display=1' },
        { phase: '6_verdict', label: t('probeRadar.stage_6_verdict'), status: 'info', result: 'RESIDENT', errno: 0, dtMs: 14, target: 'flar2.devcheck', detail: 'total_ms=14 blockers=GL_HOOK,BINDER_MEM,PROBE' },
      ],
      warnings: [],
      unmappedHigh: [
        { ts: now - 11000, dtMs: 800, phase: 'runtime', level: 'WARN', domain: 'PROP_UNMAPPED', action: 'probe', target: 'ro.product.vendor.marketname', result: 'UNMAPPED', errno: 0, detail: '<find>', stack: 'android.os.SystemProperties', count: 3, noise: false, highValue: true },
        { ts: now - 10500, dtMs: 920, phase: 'runtime', level: 'WARN', domain: 'PROP_UNMAPPED', action: 'probe', target: 'ro.hardware.vulkan', result: 'UNMAPPED', errno: 0, detail: '<find>', stack: 'android.os.SystemProperties', count: 2, noise: false, highValue: true },
      ],
      unmappedOther: [
        { ts: now - 10200, dtMs: 980, phase: 'runtime', level: 'WARN', domain: 'PROP_UNMAPPED', action: 'probe', target: 'gsm.sim.operator.alpha', result: 'UNMAPPED', errno: 0, detail: '<find>', stack: 'android.os.SystemProperties', count: 1, noise: false, highValue: false },
      ],
      noiseCount: 28,
      runtimeEvents: [],
    },
  ];
}

function buildMockBlackboxSessions(): BlackboxSessionSummary[] {
  return [
    {
      sid: '24658-a9c1',
      pkg: 'flar2.devcheck',
      proc: 'flar2.devcheck',
      pid: 24658,
      hasAlert: true,
      hasTrace: true,
      alertBytes: 420,
      traceBytes: 18420,
      mtimeSec: Math.floor(Date.now() / 1000) - 10,
      autopsyVerdict: '',
      hasInFlightAbort: false,
    },
  ];
}

async function fetchDaemonTelemetryMeta() {
  if (detectRuntimeEnv() === 'BrowserMock') {
    liblogActive.value = true;
    trackedPids.value = 1;
    return;
  }
  try {
    const res = await execRootShell(`${shellQuote(CLI_BIN)} daemon status --json`);
    if (res.errno === 0 && res.stdout.trim().startsWith('{')) {
      const parsed = JSON.parse(res.stdout);
      dmesgMirror.value = Boolean(parsed.dmesgMirror);
      liblogActive.value = Boolean(parsed.liblogActive);
      trackedPids.value = Number(parsed.trackedPids || 0);
    }
  } catch (_) {}
}

async function toggleDmesgMirror() {
  if (dmesgBusy.value) return;
  triggerHaptic('medium');
  const next = !dmesgMirror.value;

  if (detectRuntimeEnv() === 'BrowserMock') {
    dmesgMirror.value = next;
    showToast(t(next ? 'probeRadar.dmesgEnabledToast' : 'probeRadar.dmesgDisabledToast'));
    return;
  }

  dmesgBusy.value = true;
  try {
    const arg = next ? 'on' : 'off';
    const res = await execRootShell(`${shellQuote(CLI_BIN)} daemon dmesg ${arg} --json`);
    if (res.errno === 0 && res.stdout.trim().startsWith('{')) {
      const parsed = JSON.parse(res.stdout);
      dmesgMirror.value = Boolean(parsed.dmesgMirror);
      showToast(t(dmesgMirror.value ? 'probeRadar.dmesgEnabledToast' : 'probeRadar.dmesgDisabledToast'));
    }
  } catch (_) {
  } finally {
    dmesgBusy.value = false;
  }
}

async function fetchFlightSessions() {
  loadingSessions.value = true;
  if (detectRuntimeEnv() === 'BrowserMock') {
    flightSessions.value = buildMockSessions();
    blackboxSessions.value = buildMockBlackboxSessions();
    if (flightSessions.value.length > 0) {
      initSessionDefaults(flightSessions.value[0], true);
    }
    if (!selectedTraceSid.value && blackboxSessions.value.length > 0) {
      selectedTraceSid.value = blackboxSessions.value[0].sid;
    }
    loadingSessions.value = false;
    return;
  }

  try {
    const qBin = shellQuote(CLI_BIN);
    const [sessRes, bbRes] = await Promise.all([
      execRootShell(`${qBin} probe sessions --limit 30 --json`),
      execRootShell(`${qBin} probe blackbox-list --limit 30 --json`),
    ]);

    if (sessRes.errno === 0 && sessRes.stdout.trim()) {
      const parsed = JSON.parse(sessRes.stdout);
      if (Array.isArray(parsed)) {
        flightSessions.value = parsed;
        parsed.forEach((s: FlightSession, idx: number) => {
          initSessionDefaults(s, idx === 0 && Object.keys(expandedSessions.value).length === 0);
        });
      }
    }

    if (bbRes.errno === 0 && bbRes.stdout.trim()) {
      const parsedBb = JSON.parse(bbRes.stdout);
      if (Array.isArray(parsedBb)) {
        blackboxSessions.value = parsedBb;
        if (
          parsedBb.length > 0 &&
          (!selectedTraceSid.value || !parsedBb.some((x: BlackboxSessionSummary) => x.sid === selectedTraceSid.value))
        ) {
          selectedTraceSid.value = parsedBb[0].sid;
        }
      }
    }
  } catch (_) {}

  loadingSessions.value = false;
}

async function loadSelectedTraceContent() {
  loadingTrace.value = true;

  if (detectRuntimeEnv() === 'BrowserMock') {
    if (traceSourceTab.value === 'liblog') {
      liblogEntries.value = [
        { seq: 101, tsSec: Math.floor(Date.now() / 1000) - 5, tsNsec: 0, pid: 24658, tid: 24658, uid: 10300, lid: 0, priority: 4, tag: 'DevCheck', message: 'Loaded hardware info cleanly' },
      ];
    } else if (traceSourceTab.value === 'alert') {
      traceLogContent.value =
        '=== MirageForge Blackbox Session #24658-a9c1 ===\npkg=flar2.devcheck pid=24658 finished=1 zero_res=0\n(no warnings, fallbacks, or errors)\n';
      traceLogLineCount.value = 3;
    } else {
      traceLogContent.value = [
        '=== MirageForge Blackbox Session #24658-a9c1 ===',
        'pkg=flar2.devcheck pid=24658 records=42 dropped=0 ranges=4 finished=1 zero_res=0',
        '--- Memory Ranges (2) ---',
        '  [0] PROP_NS_VMA 0x7a100000-0x7a120000 flags=0x0 default_prop',
        '  [1] GOT_SLOT_PAGE 0x7b200000-0x7b204000 flags=0x1 libdevcheck.so',
        '--- Trace Stream ---',
        '[+1.204ms][INFO][DIFF][DIFF_VMA] prop_ns_smaps /__properties__/* | vma(s:13->13 p:0->0) dirty=0->0KB remapped=13/13',
        '[+2.018ms][DEBUG][DIFF][DIFF_PROP] prop_ns ro.product.model | Pixel -> NX789J [OK]',
        '[+4.890ms][INFO][DIFF][DIFF_MOUNT] mountinfo_diff /proc/self/mountinfo | added=17(prop=13,proc=2,sys=2) deleted_warn=0',
        '[+6.102ms][DEBUG][DIFF][DIFF_GOT] got_slot_patch libdevcheck.so!glGetString | slot=0x7b200120 0x7c001000 -> 0x7d102000',
      ].join('\n');
      traceLogLineCount.value = 10;
    }
    loadingTrace.value = false;
    return;
  }

  try {
    const qBin = shellQuote(CLI_BIN);
    if (traceSourceTab.value === 'liblog') {
      const res = await execRootShell(`${qBin} daemon liblog --limit 200 --json`);
      if (res.errno === 0 && res.stdout.trim()) {
        const parsed = JSON.parse(res.stdout);
        liblogEntries.value = Array.isArray(parsed) ? parsed : [];
      } else {
        liblogEntries.value = [];
      }
    } else if (selectedTraceSid.value) {
      const kind = traceSourceTab.value === 'alert' ? 'alert' : 'trace';
      const res = await execRootShell(
        `${qBin} probe session-log ${shellQuote(selectedTraceSid.value)} --kind ${shellQuote(kind)} --tail 600 --json`
      );
      if (res.errno === 0 && res.stdout.trim()) {
        const payload = JSON.parse(res.stdout) as SessionLogPayload;
        traceLogContent.value = payload.exists ? payload.content : '';
        traceLogLineCount.value = payload.lines || 0;
      } else {
        traceLogContent.value = '';
        traceLogLineCount.value = 0;
      }
    } else {
      traceLogContent.value = '';
      traceLogLineCount.value = 0;
    }
  } catch (_) {
    traceLogContent.value = '';
    traceLogLineCount.value = 0;
  } finally {
    loadingTrace.value = false;
  }
}

async function openSessionInTraceView(sid: string, kind: 'alert' | 'trace') {
  triggerHaptic('light');
  selectedTraceSid.value = sid;
  traceSourceTab.value = kind;
  traceQuickFilter.value = 'all';
  activeTab.value = 'trace';
  await loadSelectedTraceContent();
}

async function switchMainTab(tab: MainTab) {
  triggerHaptic('light');
  activeTab.value = tab;
  if (tab === 'trace') {
    await loadSelectedTraceContent();
  }
}

async function switchTraceSource(src: TraceSourceTab) {
  triggerHaptic('light');
  traceSourceTab.value = src;
  await loadSelectedTraceContent();
}

async function selectTraceSession(sid: string) {
  triggerHaptic('light');
  selectedTraceSid.value = sid;
  if (traceSourceTab.value === 'liblog') {
    traceSourceTab.value = 'trace';
  }
  await loadSelectedTraceContent();
}

function initSessionDefaults(s: FlightSession, autoExpand: boolean) {
  if (autoExpand && expandedSessions.value[s.sid] === undefined) {
    expandedSessions.value[s.sid] = true;
  }
  if (selectedStageIdx.value[s.sid] === undefined) {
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
    fetchDaemonTelemetryMeta(),
    fetchFlightSessions(),
    refreshAllProbeData(filterQuery.value, unmappedOnly.value),
  ]);
  if (activeTab.value === 'trace') {
    await loadSelectedTraceContent();
  }
}

async function handleClearFlightOnly() {
  triggerHaptic('medium');
  await execRootShell(`${shellQuote(CLI_BIN)} daemon clear-logs`);
  batchSelected.value = {};
  selectedTraceSid.value = '';
  traceLogContent.value = '';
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
  const cleanVal = splitFoldedValue(currentVal).value;
  captureTarget.value = {
    pkg,
    key,
    val: cleanVal && !cleanVal.startsWith('<') ? cleanVal : '1',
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
    <!-- 顶部一键导出排障包 + dmesg 镜像可选开关 -->
    <div class="diag-banner liquid-glass" v-touch-glass>
      <div class="diag-copy">
        <div class="diag-title">{{ t('probeRadar.diagTitle') }}</div>
        <div class="diag-sub">{{ t('probeRadar.diagSub') }}</div>
        <div class="daemon-meta-chips">
          <span class="meta-chip" :class="liblogActive ? 'chip-ok' : 'chip-muted'">
            liblog: {{ liblogActive ? 'ON' : 'OFF' }}
          </span>
          <span class="meta-chip chip-info">
            pidfd: {{ trackedPids }}
          </span>
          <button
            class="dmesg-toggle-pill tactile-press"
            :class="{ active: dmesgMirror }"
            :disabled="dmesgBusy"
            @click="toggleDmesgMirror"
          >
            <Terminal :size="11" />
            <span>{{ t('probeRadar.dmesgToggleLabel') }}: {{ dmesgMirror ? 'ON' : 'OFF' }}</span>
          </button>
        </div>
      </div>
      <button class="btn-liquid tactile-press" @click="exportDiagnosticBundleViaCli()">
        <FileArchive :size="14" />
        <span>{{ t('probeRadar.exportBtn') }}</span>
      </button>
    </div>

    <!-- 顶部分区三视图：高价值默认视图 / 完整 Trace 视图 / 去重探针视图 -->
    <div class="mode-tabs liquid-glass">
      <button
        class="mode-tab tactile-press"
        :class="{ active: activeTab === 'alerts' }"
        @click="switchMainTab('alerts')"
      >
        <Layers :size="14" />
        <span>{{ t('probeRadar.tabAlerts') }}</span>
        <span class="tab-pill" :class="{ danger: mirageStore.crashEvents.length > 0 }">
          {{ flightSessions.length }}
        </span>
      </button>
      <button
        class="mode-tab tactile-press"
        :class="{ active: activeTab === 'trace' }"
        @click="switchMainTab('trace')"
      >
        <FileText :size="14" />
        <span>{{ t('probeRadar.tabTrace') }}</span>
        <span class="tab-pill">{{ blackboxSessions.length }}</span>
      </button>
      <button
        class="mode-tab tactile-press"
        :class="{ active: activeTab === 'probe' }"
        @click="switchMainTab('probe')"
      >
        <Activity :size="14" />
        <span>{{ t('probeRadar.tabProbe') }}</span>
        <span class="tab-pill">{{ mirageStore.probeEvents.length }}</span>
      </button>
    </div>

    <!-- ================================================================== -->
    <!-- 视图 1: 高价值默认视图（6 阶段结果账本 + 降级/失败告警 + 进程外尸检）  -->
    <!-- ================================================================== -->
    <template v-if="activeTab === 'alerts'">
      <div class="probe-card liquid-glass" v-touch-glass>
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
            <div class="session-head" @click="toggleSessionExpand(s.sid)">
              <div class="session-id-col">
                <div class="session-title-row">
                  <b class="pkg-highlight no-ml">{{ s.pkg }}</b>
                  <span v-if="s.proc && s.proc !== s.pkg" class="subproc-badge">
                    {{ s.proc.slice(s.pkg.length) }}
                  </span>
                  <span class="sid-tag">#{{ s.sid }}</span>
                  <span
                    v-if="s.autopsyVerdict"
                    class="badge-tag"
                    :class="verdictBadgeClass(s.autopsyVerdict)"
                  >
                    {{ s.autopsyVerdict }}
                  </span>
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

            <!-- 6 格诊断状态条 -->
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

            <div v-if="expandedSessions[s.sid]" class="session-body">
              <!-- 黑匣子快捷跳转条 -->
              <div v-if="s.hasAlertLog || s.hasTraceLog" class="bb-quick-row">
                <button
                  v-if="s.hasAlertLog"
                  class="btn-liquid-ghost mini-btn tactile-press"
                  @click="openSessionInTraceView(s.sid, 'alert')"
                >
                  <AlertTriangle :size="11" />
                  <span>{{ t('probeRadar.openAlertLogBtn') }}</span>
                </button>
                <button
                  v-if="s.hasTraceLog"
                  class="btn-liquid-ghost mini-btn tactile-press"
                  @click="openSessionInTraceView(s.sid, 'trace')"
                >
                  <FileText :size="11" />
                  <span>{{ t('probeRadar.openTraceLogBtn') }}</span>
                </button>
              </div>

              <!-- 选中阶段明细 -->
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

              <!-- 会话内部 4 标签 -->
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

              <!-- 2) 高价值硬件未映射属性 -->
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

              <!-- 4) 运行时事件 -->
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

      <!-- 进程外尸检与崩溃归因卡片 -->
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
              {{ c.stack }}
            </div>
          </div>
        </div>
      </div>

      <!-- 注入启动记录 -->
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
                <span class="badge-tag tele">ATTACHED</span>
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
    <!-- 视图 2: 完整 Trace 视图（.alert.log / .trace.log / 进程外 liblog）   -->
    <!-- ================================================================== -->
    <div v-else-if="activeTab === 'trace'" class="probe-card liquid-glass" v-touch-glass>
      <div class="card-head">
        <div>
          <h2>{{ t('probeRadar.traceTitle') }}</h2>
          <p class="radar-desc">{{ t('probeRadar.traceDesc') }}</p>
        </div>
        <button class="btn-liquid tactile-press" @click="handleRefresh">
          <RefreshCw :size="14" :class="{ spinning: loadingTrace }" />
        </button>
      </div>

      <!-- 会话选择器 -->
      <div v-if="blackboxSessions.length > 0" class="bb-session-strip">
        <button
          v-for="bs in blackboxSessions"
          :key="bs.sid"
          class="bb-session-chip tactile-press"
          :class="{
            active: selectedTraceSid === bs.sid && traceSourceTab !== 'liblog',
            'has-err': bs.hasInFlightAbort || (bs.autopsyVerdict && bs.autopsyVerdict.startsWith('BLAME_MIRAGE')),
          }"
          @click="selectTraceSession(bs.sid)"
        >
          <span class="bb-chip-pkg">{{ bs.pkg || bs.sid }}</span>
          <span class="bb-chip-meta">#{{ bs.sid }} · {{ formatBytesShort(bs.traceBytes) }}</span>
          <span v-if="bs.autopsyVerdict" class="badge-tag" :class="verdictBadgeClass(bs.autopsyVerdict)">
            {{ bs.autopsyVerdict }}
          </span>
        </button>
      </div>

      <!-- 日志源切换：.alert.log / .trace.log / liblog -->
      <div class="inner-tabs">
        <button
          class="inner-tab"
          :class="{ active: traceSourceTab === 'trace' }"
          @click="switchTraceSource('trace')"
        >
          .trace.log ({{ traceSourceTab === 'trace' ? traceLogLineCount : '-' }})
        </button>
        <button
          class="inner-tab"
          :class="{ active: traceSourceTab === 'alert' }"
          @click="switchTraceSource('alert')"
        >
          .alert.log
        </button>
        <button
          class="inner-tab"
          :class="{ active: traceSourceTab === 'liblog' }"
          @click="switchTraceSource('liblog')"
        >
          liblog ({{ liblogEntries.length }})
        </button>
      </div>

      <!-- 关键字与快捷类别过滤 -->
      <div class="radar-toolbar trace-toolbar">
        <input
          v-model="traceFilterText"
          type="text"
          class="liquid-input"
          :placeholder="t('probeRadar.traceSearchPh')"
        />
        <div class="toolbar-btns">
          <button
            class="btn-liquid-ghost mini-btn"
            :class="{ 'active-unmapped': traceQuickFilter === 'all' }"
            @click="traceQuickFilter = 'all'"
          >
            ALL
          </button>
          <button
            class="btn-liquid-ghost mini-btn"
            :class="{ 'active-unmapped': traceQuickFilter === 'diff' }"
            @click="traceQuickFilter = 'diff'"
          >
            DIFF
          </button>
          <button
            class="btn-liquid-ghost mini-btn"
            :class="{ 'active-unmapped': traceQuickFilter === 'warn' }"
            @click="traceQuickFilter = 'warn'"
          >
            ERR/WARN
          </button>
          <button
            class="btn-liquid-ghost mini-btn"
            :class="{ 'active-unmapped': traceQuickFilter === 'autopsy' }"
            @click="traceQuickFilter = 'autopsy'"
          >
            AUTOPSY
          </button>
        </div>
      </div>

      <div v-if="filteredTraceLines.length === 0" class="empty-box">
        {{ t('probeRadar.traceEmpty') }}
      </div>
      <div v-else class="trace-terminal">
        <div
          v-for="(line, idx) in filteredTraceLines"
          :key="idx"
          class="trace-line"
          :class="{
            'tl-err': line.includes('[ERR]') || line.includes('[FATAL]') || line.includes('BLAME_MIRAGE'),
            'tl-warn': line.includes('[WARN]') || line.includes('[FALLBACK]') || line.includes('MISMATCH'),
            'tl-diff': line.includes('[DIFF]') || line.includes('DIFF_'),
          }"
        >
          {{ line }}
        </div>
      </div>
    </div>

    <!-- ================================================================== -->
    <!-- 视图 3: 去重探针视图（频次折叠 ×N + 一键捕获未映射属性）             -->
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
              <span class="val-text">➔ {{ splitFoldedValue(ev.value).value }}</span>
              <span v-if="splitFoldedValue(ev.value).foldBadge" class="count-pill">
                {{ splitFoldedValue(ev.value).foldBadge }}
              </span>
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
  flex-wrap: wrap;
}

.diag-copy {
  display: flex;
  flex-direction: column;
  gap: 4px;
  min-width: 0;
  flex: 1;
}

.diag-title {
  font-size: 13.5px;
  font-weight: 800;
}

.diag-sub {
  font-size: 11px;
  color: var(--text-secondary);
}

.daemon-meta-chips {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 6px;
  margin-top: 3px;
}

.dmesg-toggle-pill {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  padding: 2px 8px;
  border-radius: 99px;
  font-size: 10px;
  font-weight: 700;
  color: var(--text-secondary);
  background: rgba(255, 255, 255, 0.06);
  border: 1px solid var(--glass-border);
}

.dmesg-toggle-pill.active {
  color: #f59e0b;
  background: rgba(245, 158, 11, 0.18);
  border-color: rgba(245, 158, 11, 0.45);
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

.trace-toolbar {
  margin-top: 10px;
}

.radar-toolbar .liquid-input {
  flex: 1;
  min-width: 180px;
}

.toolbar-btns {
  display: flex;
  gap: 6px;
  flex-wrap: wrap;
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

.bb-quick-row {
  display: flex;
  gap: 6px;
  flex-wrap: wrap;
}

.bb-session-strip {
  display: flex;
  gap: 8px;
  overflow-x: auto;
  padding-bottom: 8px;
  margin-bottom: 6px;
}

.bb-session-chip {
  display: flex;
  flex-direction: column;
  align-items: flex-start;
  gap: 3px;
  padding: 7px 10px;
  border-radius: 12px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  white-space: nowrap;
  flex-shrink: 0;
  text-align: left;
}

.bb-session-chip.active {
  border-color: rgba(var(--accent-primary-rgb), 0.65);
  background: rgba(var(--accent-primary-rgb), 0.14);
}

.bb-session-chip.has-err {
  border-color: rgba(244, 63, 94, 0.55);
}

.bb-chip-pkg {
  font-size: 11.5px;
  font-weight: 700;
  color: var(--text-primary);
}

.bb-chip-meta {
  font-size: 10px;
  font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
  color: var(--text-muted);
}

.trace-terminal {
  background: rgba(0, 0, 0, 0.28);
  border: 1px solid var(--glass-border);
  border-radius: 14px;
  padding: 10px;
  max-height: 460px;
  overflow: auto;
  font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
  font-size: 10.5px;
  line-height: 1.5;
  display: flex;
  flex-direction: column;
  gap: 2px;
}

.trace-line {
  white-space: pre-wrap;
  word-break: break-all;
  color: var(--text-secondary);
}

.trace-line.tl-diff {
  color: var(--accent-secondary);
}

.trace-line.tl-warn {
  color: #f59e0b;
}

.trace-line.tl-err {
  color: #f43f5e;
  font-weight: 600;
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
  display: inline-flex;
  align-items: center;
  gap: 4px;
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
