// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

export const commonMessages = {
  'zh-CN': {
    ota: {
      installSuccessBanner: 'v{ver} 刷入完成，重启设备生效',
    },
    device: {
      cloneFailed: '克隆本机硬件信息失败',
    },
    templateAudit: {
      missingNameOrModel: '模板显示名称与手机型号 (MODEL) 不能为空',
      qcomArmGpuMismatch: '高通骁龙平台却配置了 ARM Mali / Immortalis GPU，建议对齐为 Adreno',
      mtkAdrenoGpuMismatch: '联发科天玑平台却配置了高通 Adreno GPU，建议对齐为 Immortalis / Mali',
      cpuCoresMismatch: 'CPU_CORES ({cores}) 与分簇核心总数 ({clusterCores}) 不一致',
      fingerprintMissingBuildId: 'FINGERPRINT 中未包含当前 BUILD_ID ({buildId})，可能导致指纹校验穿帮',
      fingerprintReleaseMismatch: 'FINGERPRINT 中的 Android 版本与 RELEASE ({release}) 不一致',
      ramOutOfRange: '物理内存 ({ram}GB) 超出常规范围，建议设为 8 / 12 / 16 / 24',
    },
  },
  'zh-TW': {
    ota: {
      installSuccessBanner: 'v{ver} 刷入完成，重啟裝置生效',
    },
    device: {
      cloneFailed: '複製本機硬體資訊失敗',
    },
    templateAudit: {
      missingNameOrModel: '模板顯示名稱與手機型號 (MODEL) 不能為空',
      qcomArmGpuMismatch: '高通驍龍平台卻設定了 ARM Mali / Immortalis GPU，建議對齊為 Adreno',
      mtkAdrenoGpuMismatch: '聯發科天璣平台卻設定了高通 Adreno GPU，建議對齊為 Immortalis / Mali',
      cpuCoresMismatch: 'CPU_CORES ({cores}) 與分簇核心總數 ({clusterCores}) 不一致',
      fingerprintMissingBuildId: 'FINGERPRINT 中未包含目前 BUILD_ID ({buildId})，可能導致指紋校驗穿幫',
      fingerprintReleaseMismatch: 'FINGERPRINT 中的 Android 版本與 RELEASE ({release}) 不一致',
      ramOutOfRange: '實體記憶體 ({ram}GB) 超出常規範圍，建議設為 8 / 12 / 16 / 24',
    },
  },
  'en-US': {
    ota: {
      installSuccessBanner: 'v{ver} flashed successfully. Reboot to apply.',
    },
    device: {
      cloneFailed: 'Failed to clone host device hardware info',
    },
    templateAudit: {
      missingNameOrModel: 'Template display name and device model (MODEL) cannot be empty',
      qcomArmGpuMismatch: 'Qualcomm Snapdragon platform paired with ARM Mali / Immortalis GPU; align to Adreno',
      mtkAdrenoGpuMismatch: 'MediaTek Dimensity platform paired with Qualcomm Adreno GPU; align to Immortalis / Mali',
      cpuCoresMismatch: 'CPU_CORES ({cores}) does not match total cluster core count ({clusterCores})',
      fingerprintMissingBuildId: 'FINGERPRINT does not contain current BUILD_ID ({buildId}), which may fail consistency checks',
      fingerprintReleaseMismatch: 'Android release in FINGERPRINT does not match RELEASE ({release})',
      ramOutOfRange: 'Physical RAM ({ram}GB) is outside typical range; recommended 8 / 12 / 16 / 24',
    },
  },
} as const;
