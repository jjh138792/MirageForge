// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

import { translate } from '../i18n';
import type { DeviceTemplate } from '../store/types';

export interface AuditIssue {
  level: 'warn' | 'error';
  category: 'system' | 'cpu' | 'gpu' | 'memory';
  message: string;
}

export function auditTemplateConsistency(tpl: DeviceTemplate): AuditIssue[] {
  const issues: AuditIssue[] = [];

  if (!tpl.name.trim() || !tpl.MODEL.trim()) {
    issues.push({
      level: 'error',
      category: 'system',
      message: translate('templateAudit.missingNameOrModel'),
    });
  }

  // 1. 平台与 GPU 阵营一致性检测
  const socToken = `${tpl.BOARD} ${tpl.SOC_MODEL} ${tpl.SOC_MANUFACTURER} ${tpl.CPU_HARDWARE}`.toLowerCase();
  const gpuToken = `${tpl.GL_VENDOR} ${tpl.GL_RENDERER} ${tpl.VK_DEVICE_NAME} ${tpl.VK_VENDOR_ID}`.toLowerCase();

  const isQcomSoc =
    socToken.includes('qcom') ||
    socToken.includes('qualcomm') ||
    socToken.includes('sm8') ||
    socToken.includes('sm7') ||
    socToken.includes('sun') ||
    socToken.includes('pineapple') ||
    socToken.includes('kalama');
  const isMtkSoc =
    socToken.includes('mediatek') ||
    socToken.includes('mt6') ||
    socToken.includes('dimensity');

  const isAdrenoGpu = gpuToken.includes('adreno') || gpuToken.includes('0x5143');
  const isArmGpu =
    gpuToken.includes('mali') || gpuToken.includes('immortalis') || gpuToken.includes('0x13b5');

  if (isQcomSoc && isArmGpu) {
    issues.push({
      level: 'warn',
      category: 'gpu',
      message: translate('templateAudit.qcomArmGpuMismatch'),
    });
  } else if (isMtkSoc && isAdrenoGpu) {
    issues.push({
      level: 'warn',
      category: 'gpu',
      message: translate('templateAudit.mtkAdrenoGpuMismatch'),
    });
  }

  // 2. CPU 核数与分簇范围一致性检测
  if (tpl.CPU_CLUSTERS && tpl.CPU_CLUSTERS.includes(':')) {
    let maxCoreIdx = -1;
    let totalCores = 0;
    for (const seg of tpl.CPU_CLUSTERS.split(';')) {
      const tr = seg.trim();
      if (!tr) continue;
      const [range] = tr.split(':');
      const [sStr, eStr] = (range || '').split('-');
      const s = parseInt(sStr, 10);
      const e = parseInt(eStr ?? sStr, 10);
      if (!isNaN(s) && !isNaN(e) && e >= s) {
        totalCores += e - s + 1;
        if (e > maxCoreIdx) maxCoreIdx = e;
      }
    }
    if (tpl.CPU_CORES > 0 && totalCores > 0 && totalCores !== tpl.CPU_CORES) {
      issues.push({
        level: 'warn',
        category: 'cpu',
        message: translate('templateAudit.cpuCoresMismatch', {
          cores: tpl.CPU_CORES,
          clusterCores: totalCores,
        }),
      });
    }
  }

  // 3. FINGERPRINT 与 BUILD_ID / RELEASE 一致性检测
  if (tpl.FINGERPRINT && tpl.FINGERPRINT.includes('/')) {
    if (tpl.BUILD_ID && !tpl.FINGERPRINT.includes(tpl.BUILD_ID)) {
      issues.push({
        level: 'warn',
        category: 'system',
        message: translate('templateAudit.fingerprintMissingBuildId', {
          buildId: tpl.BUILD_ID,
        }),
      });
    }
    if (tpl.RELEASE && !tpl.FINGERPRINT.includes(`:${tpl.RELEASE}/`)) {
      issues.push({
        level: 'warn',
        category: 'system',
        message: translate('templateAudit.fingerprintReleaseMismatch', {
          release: tpl.RELEASE,
        }),
      });
    }
  }

  // 4. 内存规格合理性检测
  if (tpl.RAM_GB < 2 || tpl.RAM_GB > 64) {
    issues.push({
      level: 'warn',
      category: 'memory',
      message: translate('templateAudit.ramOutOfRange', {
        ram: tpl.RAM_GB,
      }),
    });
  }

  return issues;
}
