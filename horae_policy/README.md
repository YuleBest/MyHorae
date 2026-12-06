# Horae温控策略自定义 (v3.0)

- **模块 ID**: `horae_policy`
- **模块名称**: `Horae温控策略自定义`
- **版本**: `v3.0` (`versionCode=30`)
- **作者**: `汲水拾遗`
- **交流 QQ 群**: `1098137020`

## 功能简介

针对 OPPO / OnePlus / Realme 机型内置的 `/system_ext/bin/horae` 温控守护进程与 `oplus_chg_v2` 快充体系打造的 Material Design 3 + 莫奈动态取色 KernelSU / Magisk / APatch WebUI 调控模块。

### 核心特性

1. **原厂 ODM 壳温拟合模型无损自动合并**
   - 自动将 `/system_ext/etc/horae/horae.conf` 基础模板与 `/odm/etc/horae/horae_target.conf` 中的本机 Project 专属 `shell_temp_fitting_model` 深度合并，避免覆盖 `/data/oplus_lib/horae.conf` 后丢失壳温拟合系数。
2. **动态档位增删与行内「⋮ 更多」弹窗**
   - 动态识别不同机型的温控档位数量，支持首部/尾部增删档位、行内上下插入与删除、独立调节降温回落阈值差（`UP - DN`）。
3. **Android HAL 严重度限制映射与广播上报一体化**
   - 每行档位集成 `上报 / 不报`（`thermal_status_report`）开关，并可绑定至 7 级 Android Thermal HAL 状态（`NONE` ~ `SHUTDOWN`）。
4. **全局温控温度偏移滑条 & 1s 壳温拟合监控**
   - 支持 `-10°C ~ +15°C` 全局温度偏移；「壳温拟合」页提供 1 秒无阻塞硬件 NTC 刷新，支持精调 `front`、`back`、`frame`、`battery` 等部位常数偏置与权重。
5. **SVOOC 内核探进提速（`svooc_tune.ko`，兼顾 PPS / UFCS，v3.0 多内核通用）**
   - **零硬编码偏移 & 动态边界**：基于 `cgcl_strategy_register` / `puc2_strategy_register` / `puc_strategy_register` 动态解析原厂策略表，自动锁定本机原厂档位/电流边界与最高安全温度红线。
   - **多内核 4K / 16K 全覆盖**：内置 `5.15`、`6.1`、`6.6`、`6.6-16k`、`6.12`、`6.12-16k` 六套内核模块，按 `uname -r` 与 `getconf PAGESIZE` 自动匹配加载。
   - **可控探进与多重兜底**：按拟合壳温阶梯、升档稳态等待、降温滞回与温升斜率动态试探升档；触发高电量退回（带 3% 滞回）、壳温红线、电芯红线或电池轮询异常时自动退回原厂；仅在充电中按上限放行主板温区，绝不触碰 `FV_MAX` 截止电压、老化策略、旁路供电与停充投票器。
   - **独立投票器开关**：支持按需忽略亮屏限流（`LED_ON_VOTER`）与智能/夜间慢充（`BCC_VOTER` / `SLOW_CHG_VOTER`），并允许微热状态下正常握手 SVOOC（`WARM_SOC_VOTER` / `WARM_VOL_VOTER`）。
6. **零挂载充电曲线自定义 & MTK 充电温控劫持**
   - 通过 `tools/chg_inject`（ptrace + memfd）将 `tools/libchg_hook.so`（GOT Hook）注入 `vendor.oplus.hardware.charger-*-service`，重定向 `/odm/firmware/fastchg/` 至 `/data/oplus_lib/`，支持可视化曲线编辑与自定义/原厂切换。
   - 联发科平台支持一键劫持 `thermal_core`（重定向 `/vendor/etc/thermal/` 至 `/data/vendor/thermal/custom/`），无挂载关闭 `[charger-cooler]` 43℃ 主板限流。
   - 实时充电状态卡展示电池温度、实时功率/电流、充电协议与「限流投票」（DTBO 曲线 / 上层温控 / 温区限流 / 满电限流及 `/proc/oplus-votable` 各投票项，自动标红最低生效项）。
7. **分区独立部署、全局备份与卸载自动还原**
   - 每次打开 WebUI 自动检测配置差异并支持一键同步；支持备份/恢复 `horae.conf` 与全部充电曲线（保留最近 10 份）。
   - 禁用或卸载模块时，通过 `service.sh` 与 `uninstall.sh` 自动卸载 `svooc_tune`、清理覆盖层并恢复原厂温控与充电服务。

### 控制脚本

- `webroot/horae.sh`：温控配置读写、部署、回滚、`backup_global` / `backups` / `restore` / `del_backup`。
- `webroot/chg_ctl.sh`：`status`、`read <name> [current|factory]`、`save`、`restore`、`enable` / `disable` / `reload`、`mtk_disable` / `mtk_enable`、`svooc_tune_apply` / `svooc_tune_reload`。

### 源码与构建

- `svooc_tune_src/`：内核模块 C 源码，通过 `.github/workflows/build.yml` 矩阵构建多内核 `.ko`。
- `chg_rust/`：`chg_inject` 与 `chg_hook` 的 Rust 源码（目标 `aarch64-linux-android`）。
- `build.sh`：一键打包脚本（`BUILD_NATIVE=1` 重编 Rust/C 原生组件）。