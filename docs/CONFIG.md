# 配置说明 (v1.5.0)

**[English](en_CONFIG.md)** | **[返回主页](../README.md)**

MirageForge 使用 **SQLite 数据库**（`mirage.db`）作为唯一配置真相源，并在变更时自动编译生成供 Zygisk 读取的扁平配置文件。配置修改后**热加载生效**，重启目标应用即可，无需重启设备。

## 1. 数据目录与文件

所有数据位于 `/data/adb/mirage_forge/`（目录 `0700`，文件 `0600`）：

| 路径 | 说明 |
| :--- | :--- |
| `mirage.db` | 主配置数据库（SQLite WAL 模式，保存模板、应用路由、自动托管策略与运行态） |
| `apps/<pkg>.conf` | 自动编译生成的单应用配置（只读产物，请勿手动编辑，修改会被覆盖） |
| `daemon_settings.json` | 守护进程设置（如 `dmesgMirror` 开关） |
| `sessions/<sid>.alert.log` | 单次冷启动的高价值告警、降级记录与进程退出尸检报告 |
| `sessions/<sid>.trace.log` | 单次冷启动的完整执行流水与 Before→After 物理 Diff |
| `flight_log.jsonl` | 6 阶段启动摘要日志 |
| `probe_events.log` | 去重折叠后的属性探针记录 |
| `crash_events.log` | 进程外尸检捕获的异常退出与崩溃归因记录 |

> 从 v1.4.0 升级时，模块首次启动会自动将旧的 `templates/*.tpl`、`routes.db`、`auto_spoof.json` 迁移进 `mirage.db`，旧文件会重命名为 `*.v14.bak` 备份。

---

## 2. 如何编辑配置

推荐通过 **WebUI** 或 **`mirageforge_cli`** 修改配置（两者共用同一写路径，自动完成入库、编译与通知守护进程热重载）。**不要直接手改 `apps/<pkg>.conf`**。

### 2.1 创建或修改设备模板

将模板 JSON 通过标准输入写入（支持任意字段留空，留空或 `0` 表示保持宿主机原值）：

```bash
su -c 'mirageforge_cli template set-stdin' << 'EOF'
{
  "id": "xiaomi_15_pro",
  "name": "Xiaomi 15 Pro",
  "MODEL": "2410DPN6CC",
  "BRAND": "Xiaomi",
  "MANUFACTURER": "Xiaomi",
  "DEVICE": "haotian",
  "PRODUCT": "haotian",
  "BOARD": "sun",
  "HARDWARE": "qcom",
  "CHARACTERISTICS": "default",
  "SOC_MANUFACTURER": "Qualcomm",
  "SOC_MODEL": "SM8750-AB",
  "BUILD_ID": "AP3A.240905.015.A2",
  "INCREMENTAL": "OS2.0.102.0.VOBCNXM",
  "SECURITY_PATCH": "2025-02-01",
  "FINGERPRINT": "Xiaomi/haotian/haotian:15/AP3A.240905.015.A2/OS2.0.102.0.VOBCNXM:user/release-keys",
  "CUSTOM_PROPS": "ro.product.marketname=Xiaomi 15 Pro\nro.miui.ui.version.name=V816"
}
EOF
```

也可以直接从本机或任意 `build.prop` 生成模板：

```bash
# 克隆当前真机为模板并保存
su -c "mirageforge_cli clone-device --id my_host --save"

# 解析 build.prop 生成模板并保存
su -c "mirageforge_cli parse-prop /sdcard/build.prop --id my_rom --save"

# 导入 / 导出 mf:// 分享码
su -c "mirageforge_cli template export-share xiaomi_15_pro"
su -c "mirageforge_cli template import-share 'mf://...' --save"
```

### 2.2 为应用绑定模板与开关

```bash
# 示例 1：仅伪装系统属性与 Build（默认纯 COW，初始化后自动卸载模块）
su -c "mirageforge_cli route set com.example.app xiaomi_15_pro \
  --build 1 --prop-mode cow --restart"

# 示例 2：使用 MountNS 伪装属性与 CPU/内存节点
su -c "mirageforge_cli route set flar2.devcheck xiaomi_15_pro \
  --build 1 --prop-mode mount_ns \
  --cpu 1 --cpu-mode minimal --mem 1 --vfs-mode mount_ns \
  --gl 1 --gpu-mode safe --fps 120 --restart"

# 示例 3：单应用局部覆写（不修改原模板，仅对本应用覆盖 RAM/核数）
su -c "mirageforge_cli route set com.example.app xiaomi_15_pro \
  --build 1 --mem 1 --vfs-mode mount_ns --ram-override 24 --restart"

# 移除伪装（恢复原生 0 改动）
su -c "mirageforge_cli route remove com.example.app --restart"
```

### 2.3 批量备份与编辑（JSON）

如果需要批量修改大量模板和路由，可以导出为 JSON 编辑后再导入：

```bash
# 导出全量配置
su -c "mirageforge_cli backup export /sdcard/Download/mirage_backup.json"

# 合并导入（保留未冲突项）或覆盖还原（replace）
su -c "mirageforge_cli backup import /sdcard/Download/mirage_backup.json --mode merge"
```

---

## 3. 应用路由选项与引擎说明

未在路由表中配置的应用不会执行任何伪装，模块会在启动时直接卸载。

### 3.1 属性引擎 (`--prop-mode`)

控制 `ro.*` 等 Bionic 系统属性的修改方式（所有模式均同步执行 Java `android.os.Build` 反射）：

| 模式 | 说明 | 是否常驻 |
| :--- | :--- | :--- |
| `cow`（默认） | 以写时复制的方式修改进程内的属性映射区（AArch64 优先匿名克隆重定向，失败时降级原地 COW），不挂属性 Hook | 否（可卸载） |
| `mount_ns` | 在应用私有挂载命名空间内只读绑定修改后的属性区文件，保持 `r--s` 映射与 0 私有脏页 | 否（可卸载） |
| `hook` | 通过 Bionic PLT Hook 拦截属性读取，兼容性较广，但模块需常驻进程 | 是 |

> **Fail-Closed 策略**：禁止跨引擎静默回退。`mount_ns` 失败时直接报错，不会回退到 `cow`；`cow` 失败时直接报错，不会回退到 `hook`。

### 3.2 文件引擎 (`--vfs-mode`)

仅在开启 `--cpu 1` 或 `--mem 1` 时生效；单开 GPU 不会触发文件引擎：

| 模式 | 说明 | 是否常驻 |
| :--- | :--- | :--- |
| `mount_ns`（默认） | 在应用私有挂载命名空间内只读绑定 `/proc`、`/sys` 节点（优先 `fsopen`/`move_mount` 匿名零落盘），不挂文件 I/O Hook | 仅开 `cpu(minimal)` 时可卸载 |
| `plt` | 通过文件 I/O PLT Hook 重定向读取 | 是 |
| `off` | 关闭文件节点伪装，仅保留对应域的系统属性与 `Build` 修改 | 否（可卸载） |

### 3.3 硬件域与高阶开关

| 参数 | 取值 | 说明 |
| :--- | :--- | :--- |
| `--build` | `0` / `1` | 系统属性、Java `Build` 反射与 `CUSTOM_PROPS` |
| `--cpu` / `--cpu-mode` | `minimal` / `auto` | `minimal` 仅改 `/proc/cpuinfo` 与 SoC 属性；`auto` 同步覆盖 `/sys/devices/system/cpu` 并启用 `sysconf`/`uname` 常驻钩子 |
| `--mem` | `0` / `1` | DDR 属性、`/proc/meminfo`、内核版本与 `sysinfo`/`uname`/`ActivityManager.getMemoryInfo`（开启文件引擎时需常驻） |
| `--gl` / `--gpu-mode` | `safe` / `full` | 启用 GLES / Vulkan / OpenCL 应用边界钩子（需常驻）。`safe` 仅改设备名与驱动描述；`full` 额外覆写 PCI ID 与驱动版本 |
| `--hdr` / `--fps` | `0`/`1` / `90`–`240` | 通过 Binder 钩子修改 `DisplayInfo` 的 HDR 与刷新率（需常驻） |
| `--sdk` | `0` / `1` | 允许修改 `SDK_INT` 与 `RELEASE`（默认关闭，仅输出实填项，不自动补写 `CODENAME`/`DEVICE_INITIAL_SDK_INT`） |
| `--probe` | `0` / `1` | 开启属性探针（Java 零 GOT JNI + App 私有 `.so` 最小探测），排查未映射属性后建议关闭 |
| `--process-scope` | `smart` / `main_only` / `all` / `custom` | 进程作用范围：`smart` 自动跳过 `isolatedProcess` 与 WebView 沙盒；`custom` 配合 `--process-rules "+:game,-:push"` 使用 |

---

## 4. 模板字段说明

所有结构化字段均为可选，留空或 `0` 时不输出、不做任何修改。

### 4.1 设备身份与系统属性

| 字段 | 作用 |
| :--- | :--- |
| `MODEL` / `BRAND` / `MANUFACTURER` / `DEVICE` / `PRODUCT` | 同步写入 `Build.*` 与 `ro.product.*`（分区变体如 `ro.product.vendor.*` 自动标为只修不插，宿主不存在时不注入） |
| `BOARD` / `HARDWARE` / `BOOTLOADER` | 写入 `Build.*` 与 `ro.product.board`、`ro.board.platform`、`ro.hardware`、`ro.bootloader` |
| `CHARACTERISTICS` | 写入 `ro.build.characteristics`（如 `default`、`tablet`、`tablet,nosdcard`） |
| `BUILD_ID` / `DISPLAY_ID` / `INCREMENTAL` / `SECURITY_PATCH` | 写入 `Build.*`、`Build.VERSION.*` 与对应 `ro.build.*` 属性 |
| `BUILD_HOST` / `BUILD_USER` / `BUILD_TIME` | 写入构建主机、用户与毫秒时间戳（自动同步 `ro.build.date.utc`） |
| `FINGERPRINT` | 写入指纹并自动解析末段 `TYPE`/`TAGS`（如 `user`/`release-keys`） |
| `SUPPORTED_ABIS` | 逗号分隔 ABI 列表，自动推导 64/32 位 ABI 与 `ro.product.cpu.abi*` |
| `RELEASE` / `SDK_INT` | 仅在开启 `--sdk 1` 时生效 |

### 4.2 CPU、内存、内核与图形字段

| 分类 | 字段 |
| :--- | :--- |
| CPU | `SOC_MANUFACTURER`、`SOC_MODEL`、`CPU_HARDWARE`、`CPU_CORES`、`CPU_MAX_FREQ`、`CPU_CLUSTERS`（格式 `起始-结束:最小kHz:最大kHz[:part[:impl]]`，分号分隔）、`SOC_ID`、`SOC_MACHINE` |
| 内存与内核 | `RAM_GB`（`/proc/meminfo` 的 `Buffers`/`Swap` 读取宿主机真值）、`DDR_TYPE`、`DDR_VENDOR`、`KERNEL_RELEASE`、`KERNEL_VERSION` |
| OpenGL ES | `GL_VENDOR`、`GL_RENDERER`、`GL_VERSION` |
| Vulkan | `VK_DEVICE_NAME`、`VK_VENDOR_ID`、`VK_DEVICE_ID`、`VK_API_VERSION`、`VK_DRIVER_VERSION`、`VK_DRIVER_NAME`、`VK_DRIVER_INFO` |
| OpenCL | `OCL_DEVICE_NAME`、`OCL_VENDOR`、`OCL_PLATFORM_NAME`、`OCL_VERSION`、`OCL_DRIVER_VERSION`、`OCL_VENDOR_ID`、`OCL_COMPUTE_UNITS`、`OCL_MAX_CLOCK_MHZ` |

> GLES、Vulkan、OpenCL 三者完全独立，互不借值；某一后端全留空时不会注册对应钩子。

### 4.3 自定义属性 (`CUSTOM_PROPS`)

每行一条 `key=value`，支持 `=0`，宿主不存在的键允许在属性区尾插。为防止配置越界，以下键会被自动过滤：
- 包含冒号 `:` 或空白/控制字符的键（拦截 `META:`、`GLES:`、`VFS:`、`PROP_PATCH:` 等内部指令前缀）
- `lcd_density` 及 `.dpi` 结尾的键
- 未开启 `--sdk 1` 时的 SDK / Release 相关键

---

## 5. 常用排障与诊断命令

```bash
# 查看整体状态与守护进程运行情况（含 liblog 直读与 dmesg 镜像状态）
su -c "mirageforge_cli status"
su -c "mirageforge_cli daemon status --json"

# 开启 / 关闭高信号 dmesg (/dev/kmsg) 镜像（默认关闭）
su -c "mirageforge_cli daemon dmesg on"
su -c "mirageforge_cli daemon dmesg off"

# 查看冷启动会话与黑匣子详细日志
su -c "mirageforge_cli probe sessions --limit 10"
su -c "mirageforge_cli probe blackbox-list --limit 10"
su -c "mirageforge_cli probe session-log <sid> --kind alert"
su -c "mirageforge_cli probe session-log <sid> --kind trace --tail 400"

# 查看守护进程直读的 liblog 环形缓冲
su -c "mirageforge_cli daemon liblog --limit 100"

# 对运行中的应用执行内核态 maps / smaps / mountinfo 核验
su -c "mirageforge_cli audit flar2.devcheck"

# 一键导出排障诊断包（含路由、黑匣子日志、尸检与 liblog）
su -c "mirageforge_cli probe bundle /sdcard/Download/mirage_diag.txt"
```