# Horae温控策略自定义 (v3.3)

- **模块 ID**: `horae_policy`
- **模块名称**: `Horae温控策略自定义`
- **版本**: `v3.3` (`versionCode=33`)
- **作者**: `汲水拾遗`
- **交流 QQ 群**: `1098137020`

## 功能简介

针对 OPPO / OnePlus / Realme 机型内置的 `/system_ext/bin/horae` 温控守护进程与 `oplus_chg_v2` 快充体系打造的 Material Design 3 + 莫奈动态取色 / 液态玻璃 KernelSU / SukiSU / Magisk / APatch WebUI 调控模块。

### 核心特性

1. **原厂 ODM 壳温拟合模型无损自动合并**
   - 自动将 `/system_ext/etc/horae/horae.conf` 基础模板与 `/odm/etc/horae/horae_target.conf` 中的本机 Project 专属 `shell_temp_fitting_model` 深度合并，避免覆盖 `/data/oplus_lib/horae.conf` 后丢失壳温拟合系数。
2. **动态档位增删与 HAL 严重度偏移滑条**
   - 动态识别不同机型的温控档位数量，支持首部/尾部增删档位、行内上下插入与删除、独立调节降温回落阈值差（`UP - DN`）。
   - 提供防呆横向 **HAL 严重度映射偏移滑条**（强制锁定 `EMERGENCY` / `SHUTDOWN` 过热关机红线），并集成行内广播上报开关。
3. **全局温控温度偏移滑条 & 1s 壳温拟合监控**
   - 支持防呆非线性温度偏移；「壳温拟合」页提供 1 秒无阻塞硬件 NTC 刷新，支持精调 `front`、`back`、`frame`、`battery` 等部位常数偏置与权重。
4. **SVOOC 内核探进提速（`svooc_tune.ko`，兼顾 PPS / UFCS，10 套跨内核通用）**
   - **精确符号直连 + 严格门禁**：优先精确挂钩 `cgcl_strategy_get_data` / `puc2_strategy_get_data`，兜底扫描强制校验 `x1` 双参数签名与运行时温度交叉校验，内核锁采用标准 `raw_spinlock_t`（`irqsave`）。
   - **10 套跨内核 4K / 16K 全覆盖**：内置 `5.15`、`6.1`、`6.6`、`6.6-16k`、`6.12`（全部 3 代 Android 16 GKI KMI）× 4K/16K，按 `uname -r` 与 `getconf PAGESIZE` 自动匹配加载。
   - **可控探进与安全保护边界**：按拟合壳温阶梯、升档稳态等待、降温滞回与温升斜率动态试探升档；触发高电量退回（`stop_soc`）、壳温红线（`max_safe_temp`）或电芯红线（`batt_max_temp`）时自动退出 CGCL/PUC 接管并交回原厂；主板温度达到 `ap_max_temp` 时停止温区读数放行并如实上报真实主板温度；绝不触碰 `FV_MAX` 截止电压与老化策略。
   - **独立投票器开关与防退快充**：支持绕过亮屏限流（`LED_ON_VOTER`）、智能/夜间慢充（`BCC_VOTER` / `SLOW_CHG_VOTER`），并在安全范围内拦截 `VOOC_DISABLE` / `VOOC_NOT_ALLOW` 防止微热退快充。
5. **零挂载充电曲线自定义 & MTK 充电温控劫持**
   - 通过 `tools/chg_inject`（ptrace + memfd）将 `tools/libchg_hook.so`（GOT Hook）注入 `vendor.oplus.hardware.charger-*-service`，重定向 `/odm/firmware/fastchg/` 至 `/data/oplus_lib/`，支持可视化曲线编辑与自定义/原厂切换。
   - 联发科平台支持一键劫持 `thermal_core`，无挂载关闭 `[charger-cooler]` 限流。
   - 实时充电状态重构为三层极简仪表盘（Hero 功率、电池电流 vs 充电器电流、协商功率/协议、双温限流诊断与独立 KO 状态徽标）。
6. **模块化安全架构、一键诊断与资源所有权卸载**
   - WebUI 三层分离（`index.html` + `assets/styles.css` + `assets/app.js`），支持 `/internal/insets.css` 沉浸式状态栏与后台任务不中断部署。
   - 内置「**一键诊断并导出 `.log`**」（`webroot/diag_collect.sh`），自动校验权限、语法、加解密引擎与 `svooc_tune.ko` 实时函数拦截增量，并导出单文件排障日志。
   - 安装与启动时记录 `/data/adb/horae_policy/ownership.list` 保护已存在的 `charging_*.txt` 曲线文件，卸载或禁用时按所有权清理曲线副本并移除模块专属运行时覆盖层（`horae.conf`、MTK custom 目录与工作目录）。

### 控制脚本

- `webroot/horae.sh`：温控配置读写、部署、回滚、`backup_global` / `backups` / `restore` / `del_backup`。
- `webroot/chg_ctl.sh`：统一 CLI 分发入口（加载 `webroot/features/{charge_curve,svooc,mtk_other,status}.sh`），支持 `status`、`read`、`save`、`restore`、`enable`/`disable`/`reload`、`mtk_*`、`votable_*`、`other_*`、`svooc_tune_*`、`diag`。
- `webroot/diag_collect.sh`：真机只读自动诊断与单文件 `.log` 提取。

### 源码与构建

- `svooc_tune_src/`：内核模块 C 源码，通过 `.github/workflows/build.yml` 矩阵构建 10 套跨内核 `.ko`（详见 `docs/KO_ADAPTATION.md`）。
- `chg_rust/`：`chg_inject` 与 `chg_hook` 的 Rust 源码（目标 `aarch64-linux-android`）。
- `tests/run_tests.sh`：离线自动化回归测试套件（已接入 CI 门禁）。
- `build.sh`：本地一键打包脚本（`BUILD_NATIVE=1` 重编 Rust/C 原生组件）。