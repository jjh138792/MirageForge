<!--
SPDX-License-Identifier: GPL-3.0-only
Copyright (c) 2025-2026 jjh138792
MirageForge: https://github.com/jjh138792/MirageForge
-->

<script setup lang="ts">
import { ref } from 'vue';
import {
  CloudDownload,
  Plus,
  Share2,
  Edit3,
  Trash2,
  Layers,
  Cpu,
  HardDrive,
  Gauge,
  X,
  Check,
  RefreshCw,
  Globe,
  Sparkles,
  Smartphone,
  Download,
  Upload,
  FileUp,
} from 'lucide-vue-next';
import TemplateCategoryEditor from '../components/TemplateCategoryEditor.vue';
import TemplateActiveAppsSheet from '../components/TemplateActiveAppsSheet.vue';
import { useI18n } from '../i18n';
import { showToast, triggerHaptic } from '../bridge/ksu-io';
import {
  mirageStore,
  parseClusterBars,
  saveTemplateViaCli,
  deleteTemplateViaCli,
  encodeTemplateShareCode,
  decodeTemplateShareCode,
  fetchOnlineTemplateHub,
  saveCustomHubUrl,
  parsePropTextViaCli,
  cloneHostDeviceViaCli,
  exportBackupViaCli,
  normalizeTemplateFields,
  type DeviceTemplate,
} from '../store/mirageStore';

const emit = defineEmits<{
  (e: 'jump-to-apps'): void;
}>();

const { t } = useI18n();

const editingTemplate = ref<DeviceTemplate | null>(null);
const editingIsNew = ref(false);
const activeAppsTemplate = ref<DeviceTemplate | null>(null);

const showOnlineHubModal = ref(false);
const customHubInput = ref(mirageStore.hubStatus.customUrl);

const showTransferModal = ref(false);
const transferTab = ref<'share' | 'alchemy' | 'backup'>('share');
const shareCodeInput = ref('');
const rawPropText = ref('');
const propFileInputRef = ref<HTMLInputElement | null>(null);
const cloningHost = ref(false);

// 严格零侵入：新建空白模板全字段为空 / 0，绝不预填任何假机型参数
function createEmptyTemplate(): DeviceTemplate {
  return normalizeTemplateFields({
    id: `tpl_${Date.now()}`,
  });
}

function getBoundAppCount(tplId: string): number {
  return Object.values(mirageStore.appRoutes).filter((r) => r.tplId === tplId).length;
}

function getTplSubtitle(tpl: DeviceTemplate): string {
  const head = [tpl.BRAND, tpl.MODEL].filter(Boolean).join(' · ');
  const soc = [tpl.BOARD, tpl.SOC_MODEL].filter(Boolean).join(' / ');
  if (head && soc) return `${head} (${soc})`;
  return head || soc || t('tplView.minimalSub');
}

function getGpuPillText(tpl: DeviceTemplate): string {
  return tpl.VK_DEVICE_NAME || tpl.GL_RENDERER || tpl.OCL_DEVICE_NAME || t('tplView.gpuNative');
}

function getCpuSpecText(tpl: DeviceTemplate): string {
  const parts: string[] = [];
  if (tpl.VK_API_VERSION) parts.push(`VK ${tpl.VK_API_VERSION}`);
  if (tpl.CPU_CORES > 0) parts.push(t('tplView.coresCount', { count: tpl.CPU_CORES }));
  if (tpl.OCL_DEVICE_NAME || tpl.OCL_COMPUTE_UNITS > 0) parts.push('OpenCL');
  return parts.length > 0 ? parts.join(' · ') : t('tplView.cpuVkNative');
}

function getMemSpecText(tpl: DeviceTemplate): string {
  const parts: string[] = [];
  if (tpl.RAM_GB > 0) {
    parts.push(`${tpl.RAM_GB}GB${tpl.DDR_TYPE ? ` ${tpl.DDR_TYPE}` : ''}`);
  } else if (tpl.DDR_TYPE) {
    parts.push(tpl.DDR_TYPE);
  }
  if (tpl.MAX_REFRESH_RATE >= 90) parts.push(`${tpl.MAX_REFRESH_RATE}Hz`);
  return parts.length > 0 ? parts.join(' · ') : t('tplView.memFpsNative');
}

function openNewTemplate() {
  triggerHaptic('light');
  editingIsNew.value = true;
  editingTemplate.value = createEmptyTemplate();
}

function openEditTemplate(tpl: DeviceTemplate) {
  triggerHaptic('light');
  editingIsNew.value = false;
  editingTemplate.value = normalizeTemplateFields({ ...tpl });
}

function openActiveApps(tpl: DeviceTemplate) {
  triggerHaptic('light');
  activeAppsTemplate.value = tpl;
}

async function copyShareCode(tpl: DeviceTemplate) {
  triggerHaptic('medium');
  const code = encodeTemplateShareCode(tpl);
  try {
    if (navigator.clipboard && navigator.clipboard.writeText) {
      await navigator.clipboard.writeText(code);
    } else {
      const ta = document.createElement('textarea');
      ta.value = code;
      document.body.appendChild(ta);
      ta.select();
      document.execCommand('copy');
      document.body.removeChild(ta);
    }
    showToast(t('templates.shareCopied'));
  } catch (_) {
    shareCodeInput.value = code;
    transferTab.value = 'share';
    showTransferModal.value = true;
  }
}

async function openOnlineHub() {
  triggerHaptic('light');
  customHubInput.value = mirageStore.hubStatus.customUrl;
  showOnlineHubModal.value = true;
  await fetchOnlineTemplateHub(false);
}

async function applyCustomHubSource() {
  triggerHaptic('medium');
  saveCustomHubUrl(customHubInput.value);
  await fetchOnlineTemplateHub(true);
}

async function importFromHub(tpl: DeviceTemplate) {
  await saveTemplateViaCli({ ...tpl });
}

function openTransferCenter() {
  triggerHaptic('light');
  showTransferModal.value = true;
}

function handleConfirmShareImport() {
  const decoded = decodeTemplateShareCode(shareCodeInput.value);
  if (!decoded) {
    showToast(t('tplView.invalidShareCode'));
    return;
  }
  showTransferModal.value = false;
  shareCodeInput.value = '';
  editingIsNew.value = true;
  editingTemplate.value = normalizeTemplateFields(decoded);
}

function handlePropFileChange(e: Event) {
  const target = e.target as HTMLInputElement;
  const file = target.files?.[0];
  if (!file) return;
  const reader = new FileReader();
  reader.onload = async (ev) => {
    rawPropText.value = String(ev.target?.result || '');
    await runPropAlchemy();
  };
  reader.readAsText(file);
}

async function runPropAlchemy() {
  if (!rawPropText.value.trim()) {
    showToast(t('tplView.emptyPropInput'));
    return;
  }
  const tpl = await parsePropTextViaCli(rawPropText.value);
  if (tpl) {
    showTransferModal.value = false;
    rawPropText.value = '';
    editingIsNew.value = true;
    editingTemplate.value = tpl;
  }
}

async function handleCloneHostDevice() {
  cloningHost.value = true;
  const tpl = await cloneHostDeviceViaCli();
  cloningHost.value = false;
  if (tpl) {
    showTransferModal.value = false;
    editingIsNew.value = true;
    editingTemplate.value = tpl;
    showToast(t('tplView.hostClonedToast'));
  }
}

async function handleExportBackup() {
  await exportBackupViaCli();
}
</script>

<template>
  <section class="templates-view">
    <div class="page-large-header">
      <h1 class="page-large-title">{{ t('nav.templates') }}</h1>
    </div>

    <div class="top-action-bar liquid-glass" v-touch-glass>
      <button class="bar-action tactile-press" @click="openOnlineHub">
        <CloudDownload :size="15" class="ico-cyan" />
        <span>{{ t('templates.hubBtn') }}</span>
      </button>
      <button class="bar-action primary tactile-press" @click="openNewTemplate">
        <Plus :size="15" />
        <span>{{ t('templates.newBtn') }}</span>
      </button>
      <button class="bar-action tactile-press" @click="openTransferCenter">
        <Upload :size="15" class="ico-violet" />
        <span>{{ t('templates.importShareBtn') }}</span>
      </button>
    </div>

    <div class="template-grid">
      <article
        v-for="tpl in Object.values(mirageStore.templates)"
        :key="tpl.id"
        class="tpl-card liquid-glass"
        v-touch-glass
      >
        <div class="tpl-card-top">
          <div class="tpl-title-wrap">
            <h3 class="tpl-name">{{ tpl.name || tpl.id }}</h3>
            <span class="tpl-sub">{{ getTplSubtitle(tpl) }}</span>
          </div>
          <span class="gpu-pill">{{ getGpuPillText(tpl) }}</span>
        </div>

        <div class="spec-chips">
          <div class="spec-item">
            <Cpu :size="13" class="spec-icon" />
            <span>{{ getCpuSpecText(tpl) }}</span>
          </div>
          <div class="spec-item">
            <HardDrive :size="13" class="spec-icon" />
            <span>{{ getMemSpecText(tpl) }}</span>
          </div>
        </div>

        <div v-if="parseClusterBars(tpl.CPU_CLUSTERS).length > 0" class="cluster-visual-box">
          <div class="cluster-visual-title">
            <Gauge :size="12" />
            <span>{{ t('templates.clusterLabel') }}</span>
          </div>
          <div class="cluster-bars">
            <div
              v-for="(bar, idx) in parseClusterBars(tpl.CPU_CLUSTERS)"
              :key="idx"
              class="cluster-bar-item"
            >
              <div class="bar-label">
                <span>Core {{ bar.range }} ({{ bar.cores }}x)</span>
                <b>{{ bar.minGhz }} ~ {{ bar.maxGhz }} GHz</b>
              </div>
              <div class="bar-track">
                <div
                  class="bar-fill"
                  :style="{ width: `${Math.min(100, Math.round((bar.rawMax / 4500000) * 100))}%` }"
                ></div>
              </div>
            </div>
          </div>
        </div>

        <div class="tpl-card-footer">
          <button class="foot-pill active-apps tactile-press" @click="openActiveApps(tpl)">
            <Layers :size="13" />
            <span>{{ t('templates.activeAppsBtn') }}</span>
            <b class="count-dot">{{ getBoundAppCount(tpl.id) }}</b>
          </button>

          <div class="foot-right-btns">
            <button
              class="foot-pill tactile-press"
              :title="t('tplView.copyShareTitle')"
              @click="copyShareCode(tpl)"
            >
              <Share2 :size="13" />
            </button>
            <button class="foot-pill edit tactile-press" @click="openEditTemplate(tpl)">
              <Edit3 :size="13" />
              <span>{{ t('templates.editBtn') }}</span>
            </button>
            <button
              class="foot-pill danger tactile-press"
              :title="t('tplView.deleteTitle')"
              @click="deleteTemplateViaCli(tpl.id)"
            >
              <Trash2 :size="13" />
            </button>
          </div>
        </div>
      </article>
    </div>

    <TemplateCategoryEditor
      :template="editingTemplate"
      :is-new="editingIsNew"
      @close="editingTemplate = null"
      @open-active-apps="(tpl) => (activeAppsTemplate = tpl)"
    />

    <TemplateActiveAppsSheet
      :template="activeAppsTemplate"
      @close="activeAppsTemplate = null"
      @jump-to-apps="emit('jump-to-apps')"
    />

    <!-- 统一导入 / 导出中心 -->
    <Teleport to="body">
      <Transition name="view-morph">
        <div v-if="showTransferModal" class="modal-overlay" @click.self="showTransferModal = false">
          <div class="modal-sheet liquid-glass liquid-glass-elevated">
            <div class="modal-header">
              <h3>{{ t('tplView.transferTitle') }}</h3>
              <button class="icon-close tactile-press" @click="showTransferModal = false">
                <X :size="18" />
              </button>
            </div>

            <div class="transfer-tabs">
              <button
                class="t-tab tactile-press"
                :class="{ active: transferTab === 'share' }"
                @click="transferTab = 'share'"
              >
                {{ t('tplView.tabShare') }}
              </button>
              <button
                class="t-tab tactile-press"
                :class="{ active: transferTab === 'alchemy' }"
                @click="transferTab = 'alchemy'"
              >
                {{ t('tplView.tabAlchemy') }}
              </button>
              <button
                class="t-tab tactile-press"
                :class="{ active: transferTab === 'backup' }"
                @click="transferTab = 'backup'"
              >
                {{ t('tplView.tabBackup') }}
              </button>
            </div>

            <div class="modal-body">
              <div v-if="transferTab === 'share'" class="transfer-pane">
                <p class="pane-desc">
                  {{ t('tplView.shareDescBefore') }}<code>mf://</code>{{ t('tplView.shareDescAfter') }}
                </p>
                <textarea
                  v-model="shareCodeInput"
                  rows="6"
                  class="liquid-textarea mono-area"
                  :placeholder="t('templates.sharePlaceholder')"
                ></textarea>
                <button class="btn-liquid tactile-press full-w" @click="handleConfirmShareImport">
                  <Check :size="15" />
                  <span>{{ t('templates.shareConfirm') }}</span>
                </button>
              </div>

              <div v-else-if="transferTab === 'alchemy'" class="transfer-pane">
                <input
                  ref="propFileInputRef"
                  type="file"
                  accept=".prop,.txt,.conf,*/*"
                  hidden
                  @change="handlePropFileChange"
                />
                <button class="drop-btn tactile-press" @click="propFileInputRef?.click()">
                  <FileUp :size="18" />
                  <span>{{ t('tplView.importPropFile') }}</span>
                </button>
                <textarea
                  v-model="rawPropText"
                  rows="6"
                  class="liquid-textarea mono-area"
                  :placeholder="t('tplView.propPastePlaceholder')"
                ></textarea>
                <button class="btn-liquid tactile-press full-w" @click="runPropAlchemy">
                  <Sparkles :size="15" />
                  <span>{{ t('alchemy.parseBtn') }}</span>
                </button>
              </div>

              <div v-else class="transfer-pane">
                <div class="tool-card">
                  <div class="tool-copy">
                    <div class="tool-title">{{ t('tplView.cloneHostTitle') }}</div>
                    <div class="tool-desc">{{ t('tplView.cloneHostDesc') }}</div>
                  </div>
                  <button
                    class="btn-liquid tactile-press"
                    :disabled="cloningHost"
                    @click="handleCloneHostDevice"
                  >
                    <Smartphone :size="15" />
                    <span>{{ cloningHost ? t('tplView.cloningHost') : t('tplView.cloneNow') }}</span>
                  </button>
                </div>

                <div class="tool-card">
                  <div class="tool-copy">
                    <div class="tool-title">{{ t('tplView.exportBackupTitle') }}</div>
                    <div class="tool-desc">{{ t('tplView.exportBackupDesc') }}</div>
                  </div>
                  <button class="btn-liquid-ghost tactile-press" @click="handleExportBackup">
                    <Download :size="15" />
                    <span>{{ t('templates.exportBtn') }}</span>
                  </button>
                </div>
              </div>
            </div>
          </div>
        </div>
      </Transition>
    </Teleport>

    <!-- 在线模板库弹窗 -->
    <Teleport to="body">
      <Transition name="view-morph">
        <div v-if="showOnlineHubModal" class="modal-overlay" @click.self="showOnlineHubModal = false">
          <div class="modal-sheet liquid-glass liquid-glass-elevated">
            <div class="modal-header">
              <h3>🌐 {{ t('templates.hubModalTitle') }}</h3>
              <div class="hub-head-actions">
                <button
                  class="btn-liquid-ghost tactile-press"
                  :disabled="mirageStore.hubLoading"
                  @click="fetchOnlineTemplateHub(true)"
                >
                  <RefreshCw :size="14" :class="{ spinning: mirageStore.hubLoading }" />
                  <span>{{ t('templates.hubRefreshBtn') }}</span>
                </button>
                <button class="icon-close tactile-press" @click="showOnlineHubModal = false">
                  <X :size="18" />
                </button>
              </div>
            </div>

            <div class="hub-status-bar">
              <div class="hub-status-line">
                <span class="status-dot" :class="mirageStore.hubStatus.state"></span>
                <span v-if="mirageStore.hubStatus.state === 'loading'">{{ t('templates.hubSyncing') }}</span>
                <span v-else-if="mirageStore.hubStatus.state === 'online'">
                  {{ t('templates.hubOnline', { src: mirageStore.hubStatus.source, count: mirageStore.hubStatus.remoteCount }) }}
                </span>
                <span v-else>
                  {{ t('templates.hubOffline', { err: mirageStore.hubStatus.error || t('tplView.offlineMode') }) }}
                </span>
              </div>

              <div class="hub-custom-row">
                <Globe :size="14" class="spec-icon" />
                <input
                  v-model="customHubInput"
                  class="liquid-input hub-url-input"
                  :placeholder="t('templates.hubCustomPlaceholder')"
                />
                <button class="btn-liquid-ghost tactile-press" @click="applyCustomHubSource">
                  {{ t('templates.hubApplyUrl') }}
                </button>
              </div>
            </div>

            <div class="modal-body hub-list">
              <div v-for="item in mirageStore.hubTemplates" :key="item.id" class="hub-item">
                <div class="hub-info">
                  <div class="hub-name">{{ item.name }}</div>
                  <div class="hub-meta">
                    {{ [item.BRAND, item.MODEL, item.VK_DEVICE_NAME || item.GL_RENDERER, item.RAM_GB > 0 ? `${item.RAM_GB}GB ${item.DDR_TYPE}`.trim() : '', item.MAX_REFRESH_RATE >= 90 ? `${item.MAX_REFRESH_RATE}Hz` : ''].filter(Boolean).join(' · ') }}
                  </div>
                </div>
                <button class="btn-liquid tactile-press" @click="importFromHub(item)">
                  <Check v-if="mirageStore.templates[item.id]" :size="14" />
                  <CloudDownload v-else :size="14" />
                  <span>{{ mirageStore.templates[item.id] ? t('tplView.imported') : t('templates.hubImportBtn') }}</span>
                </button>
              </div>
            </div>
          </div>
        </div>
      </Transition>
    </Teleport>
  </section>
</template>

<style scoped>
.templates-view {
  display: flex;
  flex-direction: column;
  gap: 13px;
}

.top-action-bar {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 7px;
  padding: 7px;
  border-radius: 20px;
}

.bar-action {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  gap: 5px;
  padding: 9px 6px;
  border-radius: 13px;
  font-size: 11.5px;
  font-weight: 700;
  color: var(--text-primary);
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.bar-action.primary {
  color: #fff;
  background: linear-gradient(135deg, var(--accent-primary), var(--accent-secondary));
  border-color: rgba(255, 255, 255, 0.3);
  box-shadow: 0 6px 16px -4px rgba(var(--accent-primary-rgb), 0.45);
}

.ico-cyan { color: var(--accent-secondary); flex-shrink: 0; }
.ico-violet { color: var(--accent-primary); flex-shrink: 0; }

.template-grid {
  display: grid;
  grid-template-columns: repeat(auto-fill, minmax(min(100%, 300px), 1fr));
  gap: 13px;
}

.tpl-card {
  padding: 15px;
  display: flex;
  flex-direction: column;
  gap: 11px;
}

.tpl-card-top {
  display: flex;
  justify-content: space-between;
  align-items: flex-start;
  gap: 8px;
  flex-wrap: wrap;
}

.tpl-title-wrap {
  flex: 1;
  min-width: 160px;
}

.tpl-name {
  font-size: 15px;
  font-weight: 800;
}

.tpl-sub {
  font-size: 11px;
  color: var(--text-secondary);
  word-break: break-word;
}

.gpu-pill {
  font-size: 10.5px;
  font-weight: 700;
  padding: 3px 8px;
  border-radius: 9px;
  background: rgba(var(--accent-secondary-rgb), 0.16);
  color: var(--accent-secondary);
  border: 1px solid rgba(var(--accent-secondary-rgb), 0.34);
  white-space: nowrap;
}

.spec-chips {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 7px;
}

@media (max-width: 360px) {
  .spec-chips {
    grid-template-columns: 1fr;
  }
}

.spec-item {
  display: flex;
  align-items: center;
  gap: 6px;
  font-size: 11px;
  padding: 6.5px 9px;
  border-radius: 11px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.spec-icon {
  color: var(--accent-primary);
  flex-shrink: 0;
}

.cluster-visual-box {
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  border-radius: 13px;
  padding: 9px 11px;
}

.cluster-visual-title {
  display: flex;
  align-items: center;
  gap: 5px;
  font-size: 10.5px;
  font-weight: 700;
  color: var(--accent-secondary);
  margin-bottom: 6px;
}

.cluster-bars {
  display: flex;
  flex-direction: column;
  gap: 5px;
}

.bar-label {
  display: flex;
  justify-content: space-between;
  gap: 8px;
  font-size: 10.5px;
  color: var(--text-secondary);
  margin-bottom: 2px;
}

.bar-label b {
  color: var(--text-primary);
  white-space: nowrap;
}

.bar-track {
  height: 4.5px;
  border-radius: 4px;
  background: rgba(148, 163, 184, 0.2);
  overflow: hidden;
}

.bar-fill {
  height: 100%;
  border-radius: 4px;
  background: linear-gradient(90deg, var(--accent-primary), var(--accent-secondary));
}

.tpl-card-footer {
  display: flex;
  justify-content: space-between;
  align-items: center;
  flex-wrap: wrap;
  gap: 8px;
  padding-top: 6px;
  border-top: 1px dashed var(--glass-border);
}

.foot-right-btns {
  display: flex;
  align-items: center;
  gap: 6px;
}

.foot-pill {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  padding: 6.5px 10px;
  border-radius: 11px;
  font-size: 11.5px;
  font-weight: 700;
  color: var(--text-primary);
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
}

.foot-pill.active-apps {
  color: var(--accent-secondary);
  background: rgba(var(--accent-secondary-rgb), 0.12);
  border-color: rgba(var(--accent-secondary-rgb), 0.32);
}

.count-dot {
  padding: 0 5px;
  border-radius: 6px;
  font-size: 10.5px;
  background: rgba(var(--accent-secondary-rgb), 0.22);
}

.foot-pill.edit {
  color: var(--accent-primary);
  background: rgba(var(--accent-primary-rgb), 0.14);
  border-color: rgba(var(--accent-primary-rgb), 0.34);
}

.foot-pill.danger {
  color: #f43f5e;
  background: rgba(244, 63, 94, 0.12);
  border-color: rgba(244, 63, 94, 0.3);
}

.modal-overlay {
  position: fixed;
  inset: 0;
  background: rgba(3, 5, 12, 0.68);
  backdrop-filter: blur(10px);
  display: flex;
  align-items: center;
  justify-content: center;
  padding: 14px;
  z-index: 185;
}

.modal-sheet {
  width: 100%;
  max-width: 580px;
  max-height: 85%;
  display: flex;
  flex-direction: column;
  padding: 18px;
  border-radius: 28px;
  gap: 12px;
}

.modal-header {
  flex: 0 0 auto;
  display: flex;
  justify-content: space-between;
  align-items: center;
  gap: 8px;
  padding-bottom: 10px;
  border-bottom: 1px solid var(--glass-border);
}

.hub-head-actions {
  display: flex;
  align-items: center;
  gap: 8px;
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

.transfer-tabs {
  flex: 0 0 auto;
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 6px;
  padding: 4px;
  border-radius: 14px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
}

.t-tab {
  padding: 7px 6px;
  border-radius: 10px;
  font-size: 12px;
  font-weight: 700;
  color: var(--text-secondary);
  background: transparent;
  border: none;
}

.t-tab.active {
  color: #fff;
  background: linear-gradient(135deg, var(--accent-primary), var(--accent-secondary));
}

.modal-body {
  flex: 1 1 auto;
  min-height: 0;
  overflow-y: auto;
  -webkit-overflow-scrolling: touch;
  overscroll-behavior: contain;
}

.transfer-pane {
  display: flex;
  flex-direction: column;
  gap: 11px;
}

.pane-desc {
  font-size: 12px;
  color: var(--text-secondary);
  line-height: 1.5;
}

.mono-area {
  font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
  font-size: 11.5px;
}

.full-w {
  width: 100%;
}

.drop-btn {
  display: flex;
  align-items: center;
  justify-content: center;
  gap: 8px;
  padding: 13px;
  border-radius: 14px;
  border: 1.5px dashed rgba(var(--accent-primary-rgb), 0.5);
  background: rgba(var(--accent-primary-rgb), 0.08);
  color: var(--accent-primary);
  font-size: 12.5px;
  font-weight: 700;
}

.tool-card {
  display: flex;
  justify-content: space-between;
  align-items: center;
  flex-wrap: wrap;
  gap: 12px;
  padding: 13px;
  border-radius: 16px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
}

.tool-copy {
  flex: 1;
  min-width: 180px;
}

.tool-title {
  font-size: 13.5px;
  font-weight: 800;
}

.tool-desc {
  font-size: 11px;
  color: var(--text-secondary);
  margin-top: 3px;
  line-height: 1.45;
}

.hub-status-bar {
  flex: 0 0 auto;
  padding: 10px 12px;
  border-radius: 14px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  display: flex;
  flex-direction: column;
  gap: 8px;
}

.hub-status-line {
  display: flex;
  align-items: center;
  gap: 8px;
  font-size: 11.5px;
  font-weight: 700;
  color: var(--text-secondary);
}

.status-dot {
  width: 8px;
  height: 8px;
  border-radius: 50%;
  background: #94a3b8;
  flex-shrink: 0;
}

.status-dot.online { background: #10b981; box-shadow: 0 0 8px rgba(16, 185, 129, 0.65); }
.status-dot.offline { background: #f59e0b; }
.status-dot.loading { background: var(--accent-secondary); }

.hub-custom-row {
  display: flex;
  align-items: center;
  gap: 7px;
}

.hub-url-input {
  flex: 1;
  min-width: 0;
  padding: 6px 10px;
  font-size: 11.5px;
}

.hub-list {
  display: flex;
  flex-direction: column;
  gap: 9px;
}

.hub-item {
  flex: 0 0 auto;
  display: flex;
  justify-content: space-between;
  align-items: center;
  gap: 10px;
  padding: 11px 13px;
  border-radius: 15px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
}

.hub-info {
  flex: 1;
  min-width: 0;
}

.hub-name {
  font-size: 13px;
  font-weight: 800;
}

.hub-meta {
  font-size: 11px;
  color: var(--text-secondary);
  margin-top: 2px;
  word-break: break-word;
}

.spinning {
  animation: spin 1s linear infinite;
}

@keyframes spin {
  from { transform: rotate(0deg); }
  to { transform: rotate(360deg); }
}
</style>
