<details>
<summary>English Changelog</summary>

## MirageForge 1.5.0

It has been a busy cycle, and 1.5.0 is finally here! For this release, we focused on making MirageForge steadier under the hood, cleaner to configure, and much easier to troubleshoot when an app acts up. Whether you are fine-tuning a single game or managing a whole list of profiles, everything should feel noticeably more predictable and transparent.

### New Features
* ⚙️ **Independent File & CPU Engine Controls**: File spoofing and CPU spoofing are now cleanly decoupled. You can choose your **File Engine** independently (MountNS by default, Classic PLT, or Off for property-only spoofing—with zero silent fallback if MountNS fails) and pick your **CPU Mode** (safer "cpuinfo-only" by default, or "Full Topology" when needed) across single-app settings, batch actions, and auto-spoof rules.
* 📦 **SQLite Database Storage**: Templates, app routes, and runtime status are now stored in a unified SQLite database (`mirage.db`) instead of scattered files. Existing 1.4.0 configurations migrate automatically on startup, making reads and writes far more reliable.
* 🔍 **Upgraded Logging & Crash Diagnostics**: Added a per-session Blackbox recorder with automatic crash attribution. If a spoofed app crashes or gets killed, MirageForge can tell whether it was caused by MirageForge itself, the app, or anti-cheat—paired with live `liblog` viewing, an optional `dmesg` mirror toggle, and one-tap diagnostic bundle export right inside the WebUI.
* 📱 **Device Form Factor & Per-Cluster Core Architecture**: Templates now support device characteristics (`CHARACTERISTICS`, e.g., tablet form factor). CPU cluster definitions and the built-in template hub have also been upgraded to support per-cluster core architecture IDs (Part/Implementer) for more realistic heterogeneous SoC spoofing.
* 👻 **Configured-but-Uninstalled App Tracking**: Temporarily uninstalling a configured app no longer wipes out its setup. The WebUI now clearly badges it as "Uninstalled", keeps its profile safely saved for when you reinstall it, and lets you restore it to native at any time.

### Fixes
* 🖥️ **Refresh Rate & HDR Spoof Stability**: Moved display spoofing to the system DisplayManager Binder source so refresh rate and HDR overrides no longer drop after screen rotation, foldable state changes, or dynamic LTPO switching.
* 🛡️ **Custom Property Safety Guards**: Added strict key validation for custom properties to block malformed control tokens, unintended DPI overrides, and SDK/version keys when SDK spoofing is turned off.
* 🧹 **Cleaner Boot & Uninstall Handling**: Updated the uninstall script to properly stop the daemon process and wipe all temporary staging directories, and expanded boot cleanup to clear leftover staging paths.
* 🔬 **More Accurate Kernel Self-Check**: Fixed private dirty-page accounting in property memory checks, added support for the new multi-tier mount staging paths, and localized audit report messages across languages.
* 🎯 **Tighter System Feature Boundaries**: Scoped `hasSystemFeature` interception strictly to explicit HDR spoofing so unrelated system features are never touched when other switches are enabled.

### Improvements
* 🫥 **Stronger Stealth & Zero-Disk Mounting**: Pure COW property spoofing now prioritizes anonymous-page redirection to minimize dirty-page footprints, while MountNS adopts a 3-tier staging strategy that prefers zero-disk anonymous mounts for better stealth and compatibility.
* ✨ **Refreshed UI Controls & Modular Localization**: Introduced a new liquid-glass dropdown selector (`LiquidSelect`) across app editing, batch operations, and settings, and refactored localization into modular bundles with fuller Simplified Chinese, Traditional Chinese, and English coverage.
* 🔒 **Safer Minimal Defaults**: Newly configured apps now default to "System Properties & Build (Pure COW)" only, leaving higher-risk domains (GPU, CPU, Memory) off until you explicitly turn them on.
* ⚡ **Leaner Architecture & Faster Sync**: Reorganized the native C++ codebase into clean modules, removed legacy hardware-guessing logic to strictly honor "leave blank = stay native", and streamlined daemon-to-WebUI synchronization.

</details>

## MirageForge 1.5.0

oi, 沙西不利！(好久不见)MirageForge 1.5.0 终于和大家见面了 ✨ 
这一次更新我们把大量精力花在了「更稳、更省心、更好查问题」上——无论是底层存储、引擎拆分还是崩溃排障，都做了一次扎实的升级。希望新版本能让你平时折腾配置少踩点坑，用起来更顺手。

### 新功能
* ⚙️ **独立的文件与 CPU 引擎控制**：把文件节点伪装和 CPU 伪装从原先的绑定关系中彻底拆开。现在你可以单独选择**文件引擎**（默认 MountNS、传统 PLT 或关闭仅改属性，且 MountNS 失败时绝不悄悄回退），也能按需切换 **CPU 伪装档位**（默认更稳的「仅 cpuinfo」，需要深度伪装时再开「完整拓扑」），全局默认、批量操作与自动托管均已同步支持。
* 📦 **本地存储升级为 SQLite 数据库**：用统一的 `mirage.db` 数据库接管了原先零散的模板、应用路由与运行状态文件；升级后会自动无缝迁移 1.4.0 的旧配置，日常读写更稳，告别多处写盘容易错乱的问题。
* 🔍 **升级日志与崩溃诊断系统**：全新加入按会话记录的黑匣子流水与崩溃自动归因，遇到应用闪退或异常退出时，能自动判断是模块本身引起、应用自身报错还是疑似反作弊查杀；同时在 WebUI 内整合了实时系统日志直读、可选的内核日志（dmesg）镜像开关与一键导出排障包，查问题直观多了。
* 📱 **支持设备形态与异构核心架构伪装**：硬件模板新增设备形态字段（`CHARACTERISTICS`，可按需伪装平板等形态）；CPU 集群配置与云端模板库也同步升级，支持为大小核分别指定精确的架构标识（Part/Implementer），多核信息更贴近真机。
* 👻 **保留「已配置未安装」应用**：如果某个配好伪装的应用被临时卸载，配置不会再跟着凭空消失。应用列表会清晰标出「已配置未安装」状态并妥善留存，重装后自动恢复生效，也可以随时一键恢复原生。

### 修复
* 🖥️ **修复刷新率与 HDR 伪装偶发失效**：改为从系统显示服务源头持续接管，解决了横竖屏切换、折叠屏展开或动态刷新率波动后，伪装参数偶尔掉回原生的问题。
* 🛡️ **修复自定义属性池的潜在越界风险**：新增严格的键名校验，拦截异常控制字符、误改屏幕 DPI 以及未开启 SDK 伪装时的系统版本属性，防止手滑填错引发异常。
* 🧹 **修复卸载与开机时的残留清理**：完善卸载脚本，现在能准确停止新版守护进程并彻底清理各级临时挂载目录；开机初始化也会同步清扫历史遗留的暂存路径。
* 🔬 **修复内核自检台的统计偏差**：修正属性区私有脏页的统计口径，将新版多级暂存路径纳入隔离核验范围，同时补齐了体检结论的多语言显示。
* 🎯 **收紧系统特性拦截边界**：将系统特性伪装严格限定在主动开启 HDR 伪装时生效，避免开启其他开关时附带改动无关的系统特性。

### 改进
* 🫥 **强化底层隐匿与零落盘能力**：纯 COW 属性引擎优先走Device Faker同款的匿名页重定向（在此感谢Seyud大佬想出来的方案）以大幅降低内存脏页痕迹；MountNS 文件隔离升级为三级渐进方案，优先采用零落盘匿名挂载，隐蔽性与机型兼容性进一步提升。
* ✨ **界面交互与多语言体验焕新**：全新的液态玻璃下拉选择器覆盖了应用编辑、批量操作与设置页，点选更跟手；多语言体系完成模块化整理，简体中文、繁体中文与英文翻译更加完整自然。
* 🔒 **更克制的新建默认策略**：新建应用伪装时，默认仅开启「系统属性与 Build（纯 COW）」，GPU、CPU、内存等高风险项默认保持关闭，真正做到按需开启、开箱更稳妥。
* ⚡ **底层架构梳理与同步提速**：重构了 Native 端模块化结构，彻底清理了早期遗留的硬件参数自动猜测代码，严格守住「未填即原生」原则，同时优化了守护进程与 WebUI 之间的状态同步效率。
