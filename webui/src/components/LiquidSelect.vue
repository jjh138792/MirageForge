<!--
SPDX-License-Identifier: GPL-3.0-only
Copyright (c) 2025-2026 jjh138792
MirageForge: https://github.com/jjh138792/MirageForge
-->

<script setup lang="ts">
import { ref, computed, nextTick, onMounted, onUnmounted } from 'vue';
import { ChevronDown, Check } from 'lucide-vue-next';
import { triggerHaptic } from '../bridge/ksu-io';

export interface LiquidSelectOption {
  value: string;
  label: string;
  sublabel?: string;
  muted?: boolean;
}

const props = withDefaults(
  defineProps<{
    modelValue: string;
    options: LiquidSelectOption[];
    placeholder?: string;
    disabled?: boolean;
  }>(),
  {
    placeholder: '',
    disabled: false,
  }
);

const emit = defineEmits<{
  (e: 'update:modelValue', value: string): void;
  (e: 'change', value: string): void;
}>();

const triggerRef = ref<HTMLButtonElement | null>(null);
const listRef = ref<HTMLDivElement | null>(null);
const isOpen = ref(false);
const dropUp = ref(false);
const panelStyle = ref<Record<string, string>>({});

const selectedOption = computed(
  () => props.options.find((opt) => opt.value === props.modelValue) || null
);

function updatePanelPosition() {
  const el = triggerRef.value;
  if (!el) return;

  const rect = el.getBoundingClientRect();
  const vh = window.innerHeight || document.documentElement.clientHeight;
  const vw = window.innerWidth || document.documentElement.clientWidth;
  const gap = 8;
  const edgePad = 14;
  const spaceBelow = vh - rect.bottom - edgePad;
  const spaceAbove = rect.top - edgePad;

  const openUpward = spaceBelow < 180 && spaceAbove > spaceBelow;
  dropUp.value = openUpward;

  const usableSpace = openUpward ? spaceAbove - gap : spaceBelow - gap;
  const maxHeight = Math.max(132, Math.min(300, Math.floor(usableSpace)));
  const width = Math.min(rect.width, vw - edgePad * 2);
  const left = Math.max(edgePad, Math.min(rect.left, vw - width - edgePad));

  if (openUpward) {
    panelStyle.value = {
      left: `${left}px`,
      width: `${width}px`,
      bottom: `${Math.round(vh - rect.top + gap)}px`,
      maxHeight: `${maxHeight}px`,
      transformOrigin: 'bottom center',
    };
  } else {
    panelStyle.value = {
      left: `${left}px`,
      width: `${width}px`,
      top: `${Math.round(rect.bottom + gap)}px`,
      maxHeight: `${maxHeight}px`,
      transformOrigin: 'top center',
    };
  }
}

async function openMenu() {
  if (props.disabled) return;
  updatePanelPosition();
  isOpen.value = true;
  triggerHaptic('light');

  await nextTick();
  const activeEl = listRef.value?.querySelector<HTMLElement>('[data-selected="true"]');
  if (activeEl) {
    activeEl.scrollIntoView({ block: 'nearest' });
  }
}

function closeMenu() {
  isOpen.value = false;
}

function toggleMenu() {
  if (isOpen.value) {
    closeMenu();
  } else {
    openMenu();
  }
}

function selectOption(opt: LiquidSelectOption) {
  triggerHaptic('medium');
  closeMenu();
  if (opt.value !== props.modelValue) {
    emit('update:modelValue', opt.value);
    emit('change', opt.value);
  }
}

function onKeydown(e: KeyboardEvent) {
  if (e.key === 'Escape' && isOpen.value) {
    closeMenu();
  }
}

function onViewportResize() {
  if (isOpen.value) {
    updatePanelPosition();
  }
}

onMounted(() => {
  window.addEventListener('keydown', onKeydown);
  window.addEventListener('resize', onViewportResize);
});

onUnmounted(() => {
  window.removeEventListener('keydown', onKeydown);
  window.removeEventListener('resize', onViewportResize);
});
</script>

<template>
  <button
    ref="triggerRef"
    type="button"
    class="liquid-select-trigger tactile-press"
    :class="{ open: isOpen, muted: Boolean(selectedOption?.muted) }"
    :disabled="disabled"
    :aria-expanded="isOpen"
    aria-haspopup="listbox"
    @click="toggleMenu"
  >
    <span class="trigger-label">
      {{ selectedOption ? selectedOption.label : placeholder }}
    </span>
    <span class="trigger-arrow-box">
      <ChevronDown :size="16" class="trigger-chevron" />
    </span>
  </button>

  <Teleport to="body">
    <Transition name="liquid-backdrop-fade">
      <div
        v-if="isOpen"
        class="liquid-select-backdrop"
        @click="closeMenu"
      ></div>
    </Transition>

    <Transition :name="dropUp ? 'liquid-pop-up' : 'liquid-pop-down'">
      <div
        v-if="isOpen"
        class="liquid-select-panel liquid-glass liquid-glass-elevated"
        :style="panelStyle"
        role="listbox"
      >
        <div ref="listRef" class="liquid-select-scroll">
          <button
            v-for="opt in options"
            :key="opt.value"
            type="button"
            role="option"
            class="liquid-select-option tactile-press"
            :class="{
              selected: opt.value === modelValue,
              muted: Boolean(opt.muted),
            }"
            :data-selected="opt.value === modelValue ? 'true' : 'false'"
            :aria-selected="opt.value === modelValue"
            @click="selectOption(opt)"
          >
            <div class="opt-copy">
              <span class="opt-label">{{ opt.label }}</span>
              <span v-if="opt.sublabel" class="opt-sublabel">{{ opt.sublabel }}</span>
            </div>
            <span class="opt-check" :class="{ on: opt.value === modelValue }">
              <Check v-if="opt.value === modelValue" :size="13" />
            </span>
          </button>
        </div>
      </div>
    </Transition>
  </Teleport>
</template>

<style scoped>
.liquid-select-trigger {
  width: 100%;
  min-width: 0;
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 10px;
  padding: 10px 10px 10px 13px;
  border-radius: 14px;
  background: var(--subcard-bg);
  border: 1px solid var(--glass-border);
  color: var(--text-primary);
  font-size: 13px;
  font-weight: 700;
  text-align: left;
  transition:
    border-color 0.2s ease,
    box-shadow 0.24s ease,
    background-color 0.2s ease;
}

.liquid-select-trigger.open {
  border-color: var(--accent-primary);
  box-shadow: 0 0 0 3px rgba(var(--accent-primary-rgb), 0.18);
}

.liquid-select-trigger.muted .trigger-label {
  color: var(--text-secondary);
}

.liquid-select-trigger:disabled {
  opacity: 0.5;
  pointer-events: none;
}

.trigger-label {
  flex: 1;
  min-width: 0;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.trigger-arrow-box {
  width: 24px;
  height: 24px;
  border-radius: 8px;
  background: rgba(var(--accent-primary-rgb), 0.14);
  border: 1px solid rgba(var(--accent-primary-rgb), 0.26);
  color: var(--accent-primary);
  display: flex;
  align-items: center;
  justify-content: center;
  flex-shrink: 0;
  transition:
    background-color 0.2s ease,
    border-color 0.2s ease,
    color 0.2s ease;
}

.liquid-select-trigger.open .trigger-arrow-box {
  background: linear-gradient(135deg, var(--accent-primary), var(--accent-secondary));
  border-color: transparent;
  color: #fff;
}

.trigger-chevron {
  transition: transform 0.36s cubic-bezier(0.34, 1.56, 0.64, 1);
}

.liquid-select-trigger.open .trigger-chevron {
  transform: rotate(180deg);
}

.liquid-select-backdrop {
  position: fixed;
  inset: 0;
  z-index: 260;
  background: transparent;
  touch-action: none;
}

/* 浮层底色完全交由全局 .liquid-glass.liquid-glass-elevated 跟随浅色/深色主题与液态玻璃折射 */
.liquid-select-panel {
  position: fixed;
  z-index: 261;
  border-radius: 18px;
  border-color: rgba(var(--accent-primary-rgb), 0.34);
  box-shadow:
    0 18px 40px -12px rgba(var(--accent-primary-rgb), 0.24),
    0 10px 26px -8px rgba(0, 0, 0, 0.22);
  display: flex;
  flex-direction: column;
  overflow: hidden;
}

.liquid-select-scroll {
  position: relative;
  z-index: 1;
  flex: 1 1 auto;
  min-height: 0;
  overflow-y: auto;
  overflow-x: hidden;
  -webkit-overflow-scrolling: touch;
  overscroll-behavior: contain;
  touch-action: pan-y;
  display: flex;
  flex-direction: column;
  gap: 4px;
  padding: 6px;
}

.liquid-select-option {
  flex: 0 0 auto;
  width: 100%;
  min-width: 0;
  min-height: 44px;
  padding: 9px 11px;
  border-radius: 12px;
  border: 1px solid transparent;
  background: transparent;
  color: var(--text-primary);
  display: flex;
  align-items: center;
  gap: 10px;
  text-align: left;
  transition:
    background-color 0.16s ease,
    border-color 0.16s ease;
}

.liquid-select-option.selected {
  background: linear-gradient(
    135deg,
    rgba(var(--accent-primary-rgb), 0.2),
    rgba(var(--accent-secondary-rgb), 0.14)
  );
  border-color: rgba(var(--accent-primary-rgb), 0.44);
}

.liquid-select-option.selected .opt-label {
  color: var(--accent-primary);
}

.liquid-select-option.muted .opt-label {
  color: var(--text-secondary);
}

.opt-copy {
  flex: 1;
  min-width: 0;
  display: flex;
  flex-direction: column;
  gap: 2px;
}

.opt-label {
  display: block;
  font-size: 13px;
  font-weight: 700;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.opt-sublabel {
  display: block;
  font-size: 10.5px;
  font-weight: 600;
  color: var(--text-muted);
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.opt-check {
  width: 20px;
  height: 20px;
  border-radius: 50%;
  border: 1.5px solid transparent;
  display: flex;
  align-items: center;
  justify-content: center;
  flex-shrink: 0;
}

.opt-check.on {
  background: linear-gradient(135deg, var(--accent-primary), var(--accent-secondary));
  color: #fff;
}

.liquid-backdrop-fade-enter-active,
.liquid-backdrop-fade-leave-active {
  transition: opacity 0.2s ease;
}

.liquid-backdrop-fade-enter-from,
.liquid-backdrop-fade-leave-to {
  opacity: 0;
}

.liquid-pop-down-enter-active,
.liquid-pop-up-enter-active {
  transition:
    opacity 0.2s cubic-bezier(0.2, 0, 0, 1),
    transform 0.38s cubic-bezier(0.34, 1.56, 0.64, 1);
}

.liquid-pop-down-leave-active,
.liquid-pop-up-leave-active {
  transition:
    opacity 0.14s ease,
    transform 0.18s cubic-bezier(0.4, 0, 1, 1);
}

.liquid-pop-down-enter-from {
  opacity: 0;
  transform: translateY(-10px) scale(0.92);
}

.liquid-pop-down-leave-to {
  opacity: 0;
  transform: translateY(-6px) scale(0.96);
}

.liquid-pop-up-enter-from {
  opacity: 0;
  transform: translateY(10px) scale(0.92);
}

.liquid-pop-up-leave-to {
  opacity: 0;
  transform: translateY(6px) scale(0.96);
}
</style>
