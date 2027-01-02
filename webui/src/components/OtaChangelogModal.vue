<!--
SPDX-License-Identifier: GPL-3.0-only
Copyright (c) 2025-2026 jjh138792
MirageForge: https://github.com/jjh138792/MirageForge
-->

<script setup lang="ts">
import { computed, watch } from 'vue';
import {
  ArrowUpCircle,
  X,
  RefreshCw,
  ExternalLink,
  Download,
  AlertTriangle,
} from 'lucide-vue-next';
import { marked } from 'marked';
import DOMPurify from 'dompurify';
import { useI18n } from '../i18n';
import { triggerHaptic } from '../bridge/ksu-io';
import { mirageStore, fetchChangelogContent } from '../store/mirageStore';

const props = defineProps<{
  visible: boolean;
}>();

const emit = defineEmits<{
  (e: 'close'): void;
  (e: 'start-update'): void;
}>();

const { t } = useI18n();

const renderedHtml = computed<string>(() => {
  const raw = mirageStore.updateInfo.changelogText || '';
  if (!raw.trim()) return '';
  const html = marked.parse(raw, {
    gfm: true,
    breaks: true,
    async: false,
  }) as string;
  return DOMPurify.sanitize(html, {
    ADD_TAGS: ['details', 'summary'],
    ADD_ATTR: ['open', 'target', 'rel'],
  });
});

watch(
  () => props.visible,
  (isOpen) => {
    if (isOpen && mirageStore.updateInfo.changelogUrl && !mirageStore.updateInfo.changelogText) {
      fetchChangelogContent(false);
    }
  }
);

function handleOpenExternal() {
  triggerHaptic('light');
  const url = mirageStore.updateInfo.changelogUrl || mirageStore.updateInfo.zipUrl;
  if (url) window.open(url, '_blank');
}

function handleStartUpdate() {
  triggerHaptic('medium');
  emit('start-update');
}
</script>

<template>
  <Transition name="view-morph">
    <div v-if="visible" class="ota-modal-overlay" @click.self="emit('close')">
      <div class="ota-modal-sheet liquid-glass liquid-glass-elevated">
        <div class="ota-modal-head">
          <div class="head-left">
            <div class="update-orb-icon">
              <ArrowUpCircle :size="20" />
            </div>
            <div>
              <h3>{{ t('ota.modalTitle') }}</h3>
              <div class="ver-transition">
                <span class="ver-old">v{{ mirageStore.version }}</span>
                <span class="ver-arrow">→</span>
                <span class="ver-new">v{{ mirageStore.updateInfo.latestVersion }}</span>
                <span v-if="mirageStore.updateInfo.latestCode" class="ver-code">
                  ({{ mirageStore.updateInfo.latestCode }})
                </span>
              </div>
            </div>
          </div>

          <button class="icon-close tactile-press" @click="emit('close')">
            <X :size="18" />
          </button>
        </div>

        <div class="ota-modal-body">
          <div v-if="mirageStore.updateInfo.changelogLoading" class="changelog-state">
            <RefreshCw :size="20" class="spin-anim" />
            <span>{{ t('ota.changelogLoading') }}</span>
          </div>

          <div v-else-if="mirageStore.updateInfo.changelogError" class="changelog-state error-state">
            <AlertTriangle :size="20" />
            <span>{{ mirageStore.updateInfo.changelogError }}</span>
            <button class="btn-liquid-ghost tactile-press" @click="fetchChangelogContent(true)">
              <RefreshCw :size="13" />
              <span>{{ t('ota.changelogRetry') }}</span>
            </button>
          </div>

          <div v-else-if="!renderedHtml" class="changelog-state">
            <span>{{ t('ota.changelogEmpty') }}</span>
          </div>

          <div v-else class="changelog-markdown" v-html="renderedHtml"></div>
        </div>

        <div class="ota-modal-foot">
          <button class="btn-liquid-ghost tactile-press" @click="handleOpenExternal">
            <ExternalLink :size="14" />
            <span>{{ t('ota.openExternal') }}</span>
          </button>

          <div class="foot-right">
            <button class="btn-liquid-ghost tactile-press" @click="emit('close')">
              {{ t('ota.laterBtn') }}
            </button>
            <button class="btn-liquid tactile-press" @click="handleStartUpdate">
              <Download :size="15" />
              <span>{{ t('ota.updateNowBtn') }}</span>
            </button>
          </div>
        </div>
      </div>
    </div>
  </Transition>
</template>

<style scoped>
.ota-modal-overlay {
  position: fixed;
  inset: 0;
  background: rgba(3, 5, 12, 0.68);
  backdrop-filter: blur(12px);
  display: flex;
  align-items: center;
  justify-content: center;
  padding: 16px;
  z-index: 180;
}

.ota-modal-sheet {
  width: 100%;
  max-width: 560px;
  max-height: 82vh;
  display: flex;
  flex-direction: column;
  padding: 18px;
  border-radius: 28px;
}

.ota-modal-head {
  display: flex;
  justify-content: space-between;
  align-items: center;
  gap: 10px;
  padding-bottom: 13px;
  border-bottom: 1px solid var(--glass-border);
}

.head-left {
  display: flex;
  align-items: center;
  gap: 11px;
}

.update-orb-icon {
  width: 40px;
  height: 40px;
  border-radius: 14px;
  background: linear-gradient(135deg, rgba(139, 92, 246, 0.28), rgba(6, 182, 212, 0.28));
  border: 1px solid rgba(139, 92, 246, 0.45);
  color: var(--accent-secondary);
  display: flex;
  align-items: center;
  justify-content: center;
  flex-shrink: 0;
}

.ota-modal-head h3 {
  font-size: 16px;
  font-weight: 800;
}

.ver-transition {
  display: flex;
  align-items: center;
  gap: 6px;
  margin-top: 3px;
  font-size: 11.5px;
  font-weight: 700;
}

.ver-old {
  color: var(--text-secondary);
}

.ver-arrow {
  color: var(--accent-secondary);
}

.ver-new {
  padding: 1px 7px;
  border-radius: 7px;
  background: rgba(16, 185, 129, 0.18);
  color: #10b981;
  border: 1px solid rgba(16, 185, 129, 0.35);
}

.ver-code {
  color: var(--text-muted);
  font-weight: 600;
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
}

.ota-modal-body {
  flex: 1;
  overflow-y: auto;
  padding: 14px 4px;
  min-height: 150px;
}

.changelog-state {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 10px;
  padding: 32px 12px;
  font-size: 12.5px;
  color: var(--text-secondary);
  text-align: center;
}

.error-state {
  color: #f59e0b;
}

.spin-anim {
  animation: spin 1s linear infinite;
}

@keyframes spin {
  from { transform: rotate(0deg); }
  to { transform: rotate(360deg); }
}

.changelog-markdown {
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  border-radius: 16px;
  padding: 14px 16px;
  font-size: 12.5px;
  line-height: 1.65;
  color: var(--text-primary);
  word-break: break-word;
}

.changelog-markdown :deep(h1),
.changelog-markdown :deep(h2),
.changelog-markdown :deep(h3),
.changelog-markdown :deep(h4) {
  font-weight: 800;
  line-height: 1.35;
  margin: 12px 0 6px;
}

.changelog-markdown :deep(h1:first-child),
.changelog-markdown :deep(h2:first-child),
.changelog-markdown :deep(h3:first-child) {
  margin-top: 0;
}

.changelog-markdown :deep(h1) {
  font-size: 15.5px;
  color: var(--text-primary);
}

.changelog-markdown :deep(h2) {
  font-size: 14px;
  color: var(--accent-secondary);
  padding-bottom: 4px;
  border-bottom: 1px dashed var(--glass-border);
}

.changelog-markdown :deep(h3) {
  font-size: 13px;
  color: var(--accent-primary);
}

.changelog-markdown :deep(p) {
  margin: 6px 0;
  color: var(--text-secondary);
}

.changelog-markdown :deep(ul),
.changelog-markdown :deep(ol) {
  margin: 6px 0;
  padding-left: 18px;
  display: flex;
  flex-direction: column;
  gap: 5px;
}

.changelog-markdown :deep(li) {
  color: var(--text-primary);
}

.changelog-markdown :deep(strong) {
  font-weight: 700;
  color: var(--text-primary);
}

.changelog-markdown :deep(code) {
  font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
  font-size: 11.5px;
  padding: 1px 5px;
  border-radius: 5px;
  background: rgba(var(--accent-primary-rgb), 0.14);
  color: var(--accent-secondary);
}

.changelog-markdown :deep(pre) {
  margin: 8px 0;
  padding: 10px 12px;
  border-radius: 10px;
  background: rgba(0, 0, 0, 0.28);
  border: 1px solid var(--glass-border);
  overflow-x: auto;
}

.changelog-markdown :deep(pre code) {
  padding: 0;
  background: transparent;
  color: var(--text-primary);
}

.changelog-markdown :deep(blockquote) {
  margin: 8px 0;
  padding: 6px 10px;
  border-left: 3px solid var(--accent-primary);
  background: rgba(var(--accent-primary-rgb), 0.08);
  border-radius: 0 8px 8px 0;
  color: var(--text-secondary);
}

.changelog-markdown :deep(hr) {
  border: none;
  border-top: 1px dashed var(--glass-border);
  margin: 10px 0;
}

.changelog-markdown :deep(a) {
  color: var(--accent-secondary);
  text-decoration: underline;
}

.changelog-markdown :deep(details) {
  margin: 8px 0 12px;
  padding: 8px 12px;
  border-radius: 12px;
  background: rgba(var(--accent-primary-rgb), 0.07);
  border: 1px solid var(--glass-border);
}

.changelog-markdown :deep(summary) {
  cursor: pointer;
  font-weight: 700;
  color: var(--accent-primary);
  user-select: none;
}

.changelog-markdown :deep(details[open] summary) {
  margin-bottom: 8px;
  padding-bottom: 6px;
  border-bottom: 1px dashed var(--glass-border);
}

.ota-modal-foot {
  display: flex;
  justify-content: space-between;
  align-items: center;
  gap: 8px;
  padding-top: 13px;
  border-top: 1px solid var(--glass-border);
  flex-wrap: wrap;
}

.foot-right {
  display: flex;
  align-items: center;
  gap: 8px;
}
</style>
