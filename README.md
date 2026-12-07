# MyHorae · Horae 温控策略自定义

面向 **OPPO / OnePlus / Realme** 机型的 **KernelSU / SukiSU / Magisk / APatch** 温控策略与有线快充调控 WebUI 模块。  
支持 Horae 温控阈值与壳温拟合精调、零挂载 `ptrace + GOT` 充电曲线自定义、天玑 `thermal_core` 充电温控劫持，以及跨内核（`5.15` / `6.1` / `6.6` / `6.12` × 4K/16K）`svooc_tune.ko` 壳温探进式快充提速与四重安全红线兜底。

> **交流 QQ 群**：`1098137020` · **作者**：汲水拾遗

---

## 核心功能

### 1. Horae 温控策略与壳温拟合
- **无损自动合并原厂模型**：自动合并 `/system_ext/etc/horae/horae.conf` 与本机 `/odm/etc/horae/horae_target.conf` 的 `shell_temp_fitting_model`，保留原厂壳温拟合系数。
- **可视化档位与 HAL 严重度偏移**：动态识别档位数量，支持增删档位、单独调滞回差、广播上报开关及防呆横向 **HAL 严重度映射偏移滑条**（强制锁定 `EMERGENCY` / `SHUTDOWN` 过热关机红线）。
- **1 秒实时壳温拟合监控**：无阻塞刷新各硬件 NTC 传感器读数，支持精调 `front` / `back` / `frame` / `battery` 偏置与权重。

### 2. SVOOC / PPS / UFCS 内核探进式提速 (`svooc_tune.ko`)
- **壳温阶梯探进状态机**：按用户自定义的 `壳温(0.1°C):档位` 阶梯（默认 `405:22,415:18,425:15,435:12`），降温稳态等待后逐级试探升档，温升过快立即平滑回落。
- **10 套跨内核 GKI 全覆盖**：预编译打包 `5.15`、`6.1`、`6.6`、`6.6-16k`、`6.12`（全部 3 代 Android 16 GKI KMI）× 4K/16K，按 `uname -r` 与页大小自动匹配加载。
- **精准符号挂钩与安全加固**：优先直连 `cgcl_strategy_get_data` / `puc2_strategy_get_data` + `x1` 双参数门禁与运行时温度交叉校验；使用内核标准 `raw_spinlock_t`（`irqsave`）。
- **投票器软限流绕过 & 防退快充**：按需绕过亮屏限流（`LED_ON_VOTER`）、智能/夜间慢充（`BCC_VOTER` / `SLOW_CHG_VOTER`），在安全范围内拦截 `VOOC_DISABLE` / `VOOC_NOT_ALLOW` 防止微热掉快充。
- **多重安全保护边界**：触及壳温上限（`max_safe_temp`）、电芯上限（`batt_max_temp`）或高电量阈值（`stop_soc`）立即退出 CGCL/PUC 接管并交回原厂保护；主板 AP 温度达到 `ap_max_temp` 时立即停止主板温区读数放行并如实上报真实温度；绝不触碰电池截止电压 (`FV_MAX`) 与老化策略。

### 3. 零挂载充电曲线自定义 & 天玑充电温控
- 通过 `chg_inject`（ptrace + memfd）+ `libchg_hook.so`（GOT Hook）将充电 HAL 读取 `/odm/firmware/fastchg/` 重定向至 `/data/oplus_lib/`，支持极速/普通双表可视化折线拖拽编辑。
- 天玑平台支持一键劫持 `thermal_core` 关闭 `[charger-cooler]` 限流。
- 实时充电仪表盘展示 Hero 功率、电池电流 vs 充电器电流、协商功率/协议、双温限流诊断与独立 KO 加载状态徽标。

### 4. 现代化 WebUI 与安全运维
- Material Design 3 + 莫奈动态取色 / 液态玻璃质感，支持自定义壁纸与 `/internal/insets.css` 沉浸式状态栏。
- **一键诊断与排障日志**：在「系统设置 → 终端输出与加密自检」点击「**一键诊断并导出 `.log`**」（或运行 `chg_ctl.sh diag`），自动检测权限、语法、加解密引擎与 `svooc_tune.ko` 实时函数拦截增量，导出单个 `.log` 文件到 `/sdcard/Download/`。
- **全局备份与安全卸载**：自动保留最近 10 份全局备份；安装与启动时通过 `/data/adb/horae_policy/ownership.list` 记录模块新建的充电曲线副本（`charging_*.txt`），卸载或禁用时保护安装前已存在的用户曲线，并清理模块专属运行时覆盖层（`horae.conf`、MTK custom 目录与工作目录）还原原厂配置。

---

## 安装与更新

1. 前往 [Releases](../../releases) 下载最新的 `Horae_Policy_v*.zip`。
2. 在 **KernelSU / SukiSU / Magisk / APatch** 管理器中刷入模块并重启手机。
3. 在管理器中打开本模块的 **WebUI** 即可使用（后续支持通过模块内置 `updateJson` 一键在线更新）。

### 遇到问题如何快速排障？
在 WebUI「系统设置 → 终端输出与加密自检」点击 **「一键诊断并导出 `.log`」**，或在 root 终端执行：
```sh
sh /data/adb/modules/horae_policy/webroot/chg_ctl.sh diag
```
将生成的 `/storage/emulated/0/Download/horae_diag_*.log` 附上反馈即可快速定位。

---

## 仓库结构

```text
MyHorae/
├── AGENTS.md                        # 工程红线与 AI 协作规范
├── docs/KO_ADAPTATION.md            # svooc_tune.ko 跨内核矩阵、Hook 原理与新内核适配指南
├── docs/OPPO_CHARGING_THERMAL_ARCH.md # OPPO 四层充电温控架构与瓶颈排障详解
├── 源码说明.md                       # 源码结构与本地打包说明
├── tests/run_tests.sh               # 离线自动化回归测试套件（接入 CI）
├── svooc_tune_src/                  # SVOOC 温控微调内核模块 (C / GKI ARM64)
├── chg_rust/                        # Rust 原生注入器 (chg_inject) 与 GOT Hook (chg_hook)
├── .github/workflows/build.yml      # 10 目标跨内核编译、测试门禁与 Release 发布
└── horae_policy/                    # 模块打包根目录
    ├── module.prop / customize.sh / service.sh / uninstall.sh
    ├── tools/                       # 预编译二进制与 tools/ko/<tag>/svooc_tune.ko
    └── webroot/
        ├── index.html               # WebUI 页面结构
        ├── assets/{styles.css,app.js}
        ├── horae.sh / diag_collect.sh / chg_ctl.sh
        └── features/{charge_curve,svooc,mtk_other,status}.sh
```

---

## 构建、测试与 CI 模式

- **离线回归测试**（无 root / 无真机依赖）：
  ```sh
  sh tests/run_tests.sh
  ```
- **GitHub Actions 手动触发 (`Run workflow`)** 支持三种 `mode`：
  - `build_only`：纯编译全矩阵 `.ko` 并跑静态/单元测试，不发 Release。
  - `build_and_release`：完整编译并发布 GitHub Release + 同步 `update.json`。
  - `release_only`：跳过 `.ko` 编译，自动从已有 Release（可通过 `ko_source_tag` 指定）复用 `.ko`，约 30 秒快速发布前端/脚本更新。

---

## 风险提示

修改温控策略与快充电流会提高设备发热，请结合自身散热条件循序渐进调参，切勿盲目拉高安全红线或遮挡散热。使用本模块产生的任何硬件损耗与风险由使用者自行承担。
