## MirageForge 1.4.0

### 新功能
- 新增统一守护中枢（UDS 私有 IPC）与 6 阶段飞行记录仪，支持按会话追踪配置装载、属性引擎、VFS 挂载、GOT/PLT、Java/Binder 与零驻留裁决
- 新增 Per-Process 进程级隔离引擎（智能隔离 / 仅主进程 / 全进程 / 自定义规则），默认自动跳过 `isolatedProcess` 与 WebView 沙盒进程
- 新增 GPU 双模式（安全兼容 / 全量标识），WebUI 支持双击或长按「伪装 GPU」行快速切换
- 新增独立 OpenCL 伪装配置段（8 项可选参数），完全独立于 GLES/Vulkan，留空或为 0 时零挂钩原路放行
- 新增内置「内核红队自检台」（CLI `audit` 命令 + WebUI 体检弹窗），实时核验进程矩阵、`maps` 零驻留、`smaps` 属性脏页、`mountinfo` 隔离挂载与宿主机 0 污染
- 新增 WebUI 应用批量管理（批量绑模板 / 改策略 / 重启 / 恢复原生）与全量配置备份/一键还原（支持合并导入与覆盖还原）
- 抽离通用 `BinderTxRouter`，在原有内存拦截基础上新增按需触发的 `IPackageManager.hasSystemFeature` 路由

### 修复
- 重构 ELF GOT/PLT 挂钩边界为基于内核 `/proc/self/maps` 区间与目标包名的默认全拒绝（Default-Deny）纯白名单，彻底杜绝误触系统库与厂商 GPU 驱动
- 修复异构核宿主机（如 4+2+2）跨拓扑伪装（如 4+3+1）时共享 `policy` 符号链接导致的单核串频问题，改为 MountNS 目录级解耦
- 移除 `AMediaDrm_getPropertyString` 越界挂钩，修复开启 GPU 伪装时误改 Widevine CDM 信息的问题
- 收紧 Vulkan 安全兼容模式边界，仅覆写设备名并保留宿主机真实 `apiVersion`、`vendorID`、`deviceID` 与驱动信息
- 重构 Native 崩溃信号处理器为 100% 异步信号安全实现，消除动态链接器持锁崩溃时的死锁风险

### 改进
- 全面收紧「未填即 0 改动」原则：清除编译器、模板与底层引擎中的默认假值脑补与强塞安全属性；自定义属性池（`CUSTOM_PROPS`）内容 100% 原样保留
- WebUI 全部写入路径统一收口至 Rust CLI 单真理源原子落盘并热通知守护中枢，消除双编译器漂移与并发写盘竞态
- 路由表 `routes.db` 升级至 v4 19 列格式（自动向下兼容旧版本）
