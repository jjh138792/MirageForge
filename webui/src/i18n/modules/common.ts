// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

export const commonMessages = {
  'zh-CN': {
    ota: {
      installSuccessBanner: 'v{ver} 安装完成，重启设备后生效',
    },
    device: {
      cloneFailed: '提取本机硬件信息失败',
    },
    templateAudit: {
      missingNameOrModel: '模板名称和设备型号 (MODEL) 不能为空',
      qcomArmGpuMismatch: '高通平台搭配了 Mali / Immortalis GPU，建议改为 Adreno',
      mtkAdrenoGpuMismatch: '联发科平台搭配了 Adreno GPU，建议改为 Immortalis / Mali',
      cpuCoresMismatch: 'CPU_CORES ({cores}) 与分簇核心总数 ({clusterCores}) 不一致',
      fingerprintMissingBuildId: 'FINGERPRINT 中未包含当前 BUILD_ID ({buildId})，可能影响指纹一致性',
      fingerprintReleaseMismatch: 'FINGERPRINT 中的 Android 版本与 RELEASE ({release}) 不一致',
      ramOutOfRange: '内存 ({ram}GB) 超出常见规格，建议设为 8 / 12 / 16 / 24',
    },
  },
  'zh-TW': {
    ota: {
      installSuccessBanner: 'v{ver} 安裝完成，重啟裝置後生效',
    },
    device: {
      cloneFailed: '提取本機硬體資訊失敗',
    },
    templateAudit: {
      missingNameOrModel: '模板名稱和裝置型號 (MODEL) 不能為空',
      qcomArmGpuMismatch: '高通平台搭配了 Mali / Immortalis GPU，建議改為 Adreno',
      mtkAdrenoGpuMismatch: '聯發科平台搭配了 Adreno GPU，建議改為 Immortalis / Mali',
      cpuCoresMismatch: 'CPU_CORES ({cores}) 與分簇核心總數 ({clusterCores}) 不一致',
      fingerprintMissingBuildId: 'FINGERPRINT 中未包含目前 BUILD_ID ({buildId})，可能影響指紋一致性',
      fingerprintReleaseMismatch: 'FINGERPRINT 中的 Android 版本與 RELEASE ({release}) 不一致',
      ramOutOfRange: '記憶體 ({ram}GB) 超出常見規格，建議設為 8 / 12 / 16 / 24',
    },
  },
  'en-US': {
    ota: {
      installSuccessBanner: 'v{ver} installed. Reboot to apply.',
    },
    device: {
      cloneFailed: 'Failed to read host device hardware info',
    },
    templateAudit: {
      missingNameOrModel: 'Template name and device model (MODEL) cannot be empty',
      qcomArmGpuMismatch: 'Qualcomm platform paired with Mali / Immortalis GPU; consider using Adreno',
      mtkAdrenoGpuMismatch: 'MediaTek platform paired with Adreno GPU; consider using Immortalis / Mali',
      cpuCoresMismatch: 'CPU_CORES ({cores}) does not match cluster core count ({clusterCores})',
      fingerprintMissingBuildId: 'FINGERPRINT does not include BUILD_ID ({buildId}), which may affect consistency',
      fingerprintReleaseMismatch: 'Android version in FINGERPRINT does not match RELEASE ({release})',
      ramOutOfRange: 'RAM ({ram}GB) is outside common sizes (8 / 12 / 16 / 24)',
    },
  },
} as const;
