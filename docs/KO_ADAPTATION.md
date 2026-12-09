# `svooc_tune.ko` 跨内核与 Hook 适配指南

本文档面向后续接手本仓库的开发者与 AI 助手，系统说明 `svooc_tune_src/svooc_tune.c` 的工作机制、跨内核 GKI 矩阵编译原理、运行时加载逻辑及新增内核/机型适配的标准流程。

---

## 1. 模块目标与 5 类内核 Hook

`svooc_tune.ko` 通过 Linux `kprobe` / `kretprobe` 挂钩 OPPO/一加/真我 `oplus_chg_v2` 驱动，在不修改电池截止电压 (`FV_MAX`)、老化策略与硬件安全芯片的前提下，实现 **`voocphy` 极速充电分协议曲线直控 + 四重安全红线兜底**：

| Hook 对象 | Probe 类型 | 目标符号 / 机制 | 核心作用 |
|---|---|---|---|
| **VOOCPHY 电流直控** | `kprobe` (`voocphy_kp`) | `oplus_voocphy_set_fastchg_current` + 动态指令扫描（零硬编码偏移） | 主力控流点：按 `cfg_curve` 极速曲线与每档自带滞回直接设定 `max_curr`/`ap_curr`，低电压非恒压段条件放宽 `full_limit`；Fail-Closed 强制校验 `off_temp` 与 `off_spec`，严守 `min(temp_curr, batt_spec_curr)` |
| **CGCL 策略表** | `kretprobe` (`cgcl_krp`) | 优先精确符号 `oplus_chg_v2:cgcl_strategy_get_data`；支持多跳 `mov xD, xM` 寄存器追踪 | 兼容无 `voocphy` 或旧策略机型，作为阶梯控流补充 |
| **PUC 策略表** | `kretprobe` (`puc_krp`) | 优先精确符号 `puc2_strategy_get_data` / `puc_strategy_get_data`；兜底扫描 | 兼容 PPS / UFCS 策略表（按协议独立走 `cfg_puc_curve` / `cfg_ufcs_curve` 或 FAS 闭环控流） |
| **Votable 投票器** | `kprobe` (`vote_kp`) | `vote` | 拦截 `LED_ON_VOTER` / `BCC_VOTER` / `SLOW_CHG_VOTER` / `COOL_DOWN (USER_VOTER)`；在安全范围内拦截 `VOOC_DISABLE` (`WARM_FULL_VOTER` / `SHELL_TEMP_VOTER`) 与 `VOOC_NOT_ALLOW` (`WARM_*_VOTER`) |
| **壳温 & 热区采样** | `kretprobe` (`shell_krp`, `tz_krp`) | `oplus_chglib_get_shell_temp` / `thermal_zone_get_temp` | 实时缓存壳温（无拟合壳温机型与原厂一致回退电池温度）与 AP 主板温，配合 10 秒新鲜度校验的 `vbat` 采样做安全门禁 |

### 安全保护边界
- **三重策略退回红线（触发任一条即退出 `voocphy` / CGCL / PUC 接管、交回原厂）**：
  - `max_safe_temp`（拟合壳温上限，默认 `470` = 47.0°C，可调 `350..500`）
  - `batt_max_temp`（真实电芯温度上限，默认 `480` = 48.0°C）
  - `stop_soc`（高电量退回阈值，默认 `80`%，带 3% 滞回）
- **主板温区伪造上限（`ap_max_temp`，默认 `620` = 62.0°C）**：
  - 作用于 `tz_ret()` 的主板热区（`ap_ntc`）读数放行边界：低于该值且在充电中时上报 `35000`（35°C）；**达到或超过该值时停止本次温区伪造、如实向系统上报真实主板温度**。
- **硬件规格与恒压段红线（不可绕过）**：
  - `voocphy_pre` 必须同时识别并校验 `temp_curr`（`1..150`）、`batt_spec_curr`（`0..150`）与 `cur_max`，任一失败直接跳过接管（Fail-Closed）；
  - `bypass_full_limit` 仅在 `vbat` 有效、采样距今 `< 10s` 且 `vbat < 4320mV` 时生效，进入恒压段或采样过期立即 100% 交回原厂。

---

## 2. 跨内核编译矩阵与 ABI 要点

CI（`.github/workflows/build.yml`）目前覆盖 **12 套** ARM64 GKI 目标（5.15 / 6.1 / 6.6 / 6.12 优先使用 OnePlusOSS 官方内核源码，6.12 未覆盖的 KMI 代际以 AOSP 兜底），产物全部打包至 `horae_policy/tools/ko/<tag>/svooc_tune.ko`：

| Tag 目录 | 内核版本 | 源码来源 | 页大小 | 关键构建选项与说明 |
|---|---|---|---|---|
| `5.15` | Android 13 GKI 5.15 | OnePlusOSS (`sm8550`) | 4K | 不加 `CONFIG_DEBUG_INFO_BTF_MODULES` |
| `6.1` | Android 14 GKI 6.1 | OnePlusOSS (`sm8650`) | 4K | `-DCONFIG_DEBUG_INFO_BTF_MODULES=1` |
| `6.6` / `6.6-16k` | Android 15 GKI 6.6 | OnePlusOSS (`mt6991`) | 4K / 16K | 16K 开启 `ARM64_16K_PAGES` |
| `6.12` / `6.12-16k` | Android 16 GKI 6.12 | OnePlusOSS (`sm8850` OnePlus 15) | 4K / 16K | 开启 `CONFIG_CFI_ICALL_NORMALIZE_INTEGERS=y` |
| `6.12-mtk` / `6.12-16k-mtk` | Android 16 GKI 6.12 | OnePlusOSS (`mt6993` Ace 6 Ultra) | 4K / 16K | 开启 `CONFIG_CFI_ICALL_NORMALIZE_INTEGERS=y` |
| `6.12-kmi1` / `6.12-kmi3` / `6.12-16k-kmi1` / `6.12-16k-kmi3` | Android 16 GKI 6.12 (兜底 KMI) | AOSP (`2025-09` / `2026-09`) | 4K / 16K | OnePlusOSS 未覆盖 KMI 时自动回退 |

### 关键构建原理
1. **KMI 符号 CRC (`vmlinux.symvers`)**：CI 自动从 `ci.android.com` 拉取对应分支最新 `vmlinux.symvers` 放入 `$KOUT/Module.symvers`，确保 `insmod` 时 `module_layout` 与各导出符号 CRC 与官方 GKI 内核匹配。
2. **OnePlusOSS 断链 Kconfig 清理**：部分厂商开源内核仓库引用了闭源 out-of-tree `Kconfig`，CI 通过 Python 预处理注释缺失的 `source` 行后再执行 `gki_defconfig` + `modules_prepare`。
3. **编译警告策略**：C 编译阶段在 6.6/6.12 Clang 下遵循零警告约束（`-Wunused-function` / `-Wtautological-bitwise-compare` 等在 `-Werror` 下直接失败）；`modpost` 阶段因部分 GKI 分支缺少完整 `vmlinux.symvers`，当前显式保留 `KBUILD_MODPOST_WARN=1` 允许未解析符号警告继续打包。

---

## 3. 运行时 `.ko` 自动匹配机制

加载逻辑位于 `horae_policy/webroot/features/svooc.sh` 的 `svooc_insmod_auto()` 与 `chg_ctl.sh` 头部：
1. 读取 `_KVER=$(uname -r | sed -n 's/^\([0-9]*\.[0-9]*\).*/\1/p')`（如 `6.6`、`6.12`）和 `_PSZ=$(getconf PAGESIZE)`（`4096` 或 `16384`）。
2. 组合首选标签 `_KTAG`（16K 页为 `${_KVER}-16k`，4K 页为 `${_KVER}`），优先尝试 `tools/ko/$_KTAG/svooc_tune.ko`。
3. 若首选 `insmod` 因 KMI 代际差异失败，则按页大小自动遍历同大版本的所有 KMI 变体目录（如 `6.12-kmi1`、`6.12-kmi3` 或 `6.12-16k-kmi*`），逐个尝试直到加载成功。

---

## 4. Hook 目标定位与安全防错机制

1. **精确符号优先 + Fail-Closed 签名门禁**：
   - 历史上仅靠扫描 `desc+0x30/0x38` 曾在 6.6+ 误挂 `cgcl_strategy_init`（单参数初始化函数），导致 `ap_curr` 停留在原厂 2.0A。
   - 现已改为优先通过 `register_kprobe` 探测真实导出/内部符号（`oplus_chg_v2:cgcl_strategy_get_data`、`puc2_strategy_get_data`、`puc_strategy_get_data`）；所有候选函数均需通过 ARM64 指令检查确认使用了第二参数 `x1`（`uses_x1 == true`），无法确认时 **fail-closed 拒绝挂钩**。
2. **标准自旋锁与受检内存读**：
   - 统一使用 `DEFINE_RAW_SPINLOCK(tune_lock_obj)` + `raw_spin_lock_irqsave/restore`，禁止手写 `atomic_cmpxchg` 忙等锁。
   - 所有结构体字段读取必须通过 `rd_u32_checked()` / `rd_u64_checked()` 检查返回值，失败立即回退原厂。
3. **运行时温度交叉校验**：
   - `strategy_ret_common()` 将结构体读出的温度与缓存壳温/电芯温交叉比对；若偏差 > 15°C 且另一候选偏移吻合，自动交换 `last_temp_off` 与 `cur_lvl_off`；两者均不符时退回原厂。

---

## 5. 新增内核版本或 KMI 的标准步骤

当新机型升级到新的 GKI 分支（如 `6.12` 新 KMI 或 `6.18`）导致 `insmod` 报 `Exec format error` / `Invalid argument` / symbol CRC mismatch 时：

1. 在真机获取 `uname -r`（确认内核大版本与 KMI 日期，如 `android16-6.12-2026-xx`）及 `getconf PAGESIZE`（`4096` 或 `16384`）。
2. 在 `.github/workflows/build.yml` 的 `build-ko.strategy.matrix.include` 中新增一条矩阵项：
   - `ver`：遵循 `<major.minor>[-16k][-kmiN]` 命名（与 `svooc_insmod_auto()` 通配符自动兼容，无需改 Shell 代码）。
   - `repo` / `branch` / `ci_branch` / `target` / `page_size`：填写对应 AOSP/厂商内核分支与 `ci.android.com` 的 `vmlinux.symvers` 目标。
3. 提交触发 CI `build_only` 模式验证 10+ 矩阵全部编过且通过 `readelf -h` AArch64 校验。
4. 在目标真机安装测试，运行：
   ```sh
   sh /data/adb/modules/horae_policy/webroot/chg_ctl.sh diag
   ```
   验收标准：
   - `svooc_hook_reg`: `PASS`（`kp_ok=1`）
   - 插上 SVOOC 快充时 `svooc_intercept`: `PASS`（`ready=1` 且 `calls` / `overrides` 实时递增）
   - `dmesg | grep svooc_tune` 无 panic / oops / 误匹配报错，且 `rmmod svooc_tune` 可干净卸载。

---

## 6. `/sys/module/svooc_tune/parameters/status` 字段协议

读取该节点返回 **10 个空格分隔整数**：

```text
kp_ok  bounds_ready  min_lvl  max_lvl  safe_temp_max  cur_idx  last_temp  last_out  calls  overrides
```

- `kp_ok`：`1` 表示至少一个核心快充策略 probe 注册成功。
- `bounds_ready`：`1` 表示已从原厂策略表成功识别档位边界 `[min_lvl..max_lvl]`。
- `cur_idx`：当前命中的 `cfg_steps` 台阶索引（`-1` 表示处于待命或触发安全红线已交回原厂）。
- `calls` / `overrides`：累计命中策略回调次数与实际改写输出次数。
