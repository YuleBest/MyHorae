# OPPO / OnePlus / Realme 充电温控体系详解

本文档系统拆解 ColorOS / OxygenOS（基于 `Horae` + `oplus_chg_v2`）有线快充温控的**四层串联架构**、关键进程/配置文件/内核节点与投票器仲裁逻辑，并标注 **MyHorae** 在每一层的介入点与不可逾越的硬件安全底线。

---

## 1. 全链路架构总览（木桶效应）

OPPO 系设备的最终充电电流由用户态、充电 HAL、内核驱动、SoC 平台温控与硬件共同决定，核心原则是**串联取最小值（木桶效应）**：

$$\text{实际充电电流} = \min(\text{Horae/HAL 曲线},\; \text{内核 cgcl/puc 策略},\; \text{votable 各投票源},\; \text{平台 thermal\_core},\; \text{硬件/恒压上限})$$

```mermaid
flowchart TD
    NTC["硬件 NTC 传感器<br/>front / back / frame / battery / ap_ntc"] --> HORAE
    NTC --> TZ["Linux Thermal Zones<br/>thermal_zone_get_temp"]

    subgraph L1["第一层：系统级温控守护进程 (Horae)"]
        HORAE["/system_ext/bin/horae<br/>读取 /data/oplus_lib/horae.conf"]
        HORAE --> SHELL["壳温拟合模型<br/>shell_temp_fitting_model"]
        SHELL --> LVL["温控档位 Lv.0~Lv.N<br/>thermal_status_model"]
        LVL --> HAL_SEV["Android Thermal HAL 严重度<br/>NONE ~ SHUTDOWN"]
    end

    subgraph L2["第二层：用户态充电 HAL (charger service)"]
        CHG_SVC["vendor.oplus.hardware.charger-*-service"]
        TBL_H["charging_hyper_mode_config.txt (极速表)"]
        TBL_D["charging_thermal_config_default.txt (普通表)"]
        TBL_H --> CHG_SVC
        TBL_D --> CHG_SVC
    end

    SHELL --> CHG_SVC
    LVL --> CHG_SVC
    CHG_SVC -->|"写入 USER_VOTER"| CD_VOT["/proc/oplus-votable/COOL_DOWN"]

    subgraph L3["第三层：内核 oplus_chg_v2 策略与投票仲裁"]
        STRAT["策略表引擎<br/>cgcl / puc / puc2<br/>strategy_get_data()"]
        VOT["oplus-votable 仲裁<br/>VOOC_CURR / PPS_CURR / UFCS_CURR / WIRED_FCC<br/>VOOC_DISABLE / VOOC_NOT_ALLOW"]
        VP["voocphy 最终限流<br/>min(max_curr, ap_curr, temp_curr, full_limit)"]
        STRAT --> VP
        CD_VOT --> VOT
        VOT --> VP
    end

    subgraph L4["第四层：平台温控与硬件底线"]
        MTK["天玑独有 /vendor/bin/thermal_core<br/>[charger-cooler] 盯 ap_ntc"]
        HW["硬件与物理底线<br/>FV_MAX / 老化策略 / 80%+ 恒压段 / 适配器握手功率"]
    end

    TZ --> MTK
    MTK --> VOT
    VP --> PMIC["电荷泵 / 充电 IC / 电芯"]
    HW --> PMIC
```

> **核心结论**：只要上述任意一层给出更低的电流上限，整机充电功率就会卡在那一层的短板上。

---

## 2. 第一层：机身壳温拟合与系统温控 (`Horae`)

### 2.1 进程与配置文件
- **守护进程**：`/system_ext/bin/horae`（通过 `persist.sys.horae.enable` 控制启停，`dumpsys horae config` 触发重载与状态输出）。
- **原厂配置来源（AES-128-CBC 加密）**：
  1. `/system_ext/etc/horae/horae.conf`：通用基础策略模板；
  2. `/odm/etc/horae/horae_target.conf`：按本机 Project ID 存放的专属 `shell_temp_fitting_model`（壳温拟合系数）。
- **运行时覆盖层**：`/data/oplus_lib/horae.conf`（Horae 启动或重载时优先读取该路径；MyHorae 写入后设为 `0444` + `chattr +i` 防止系统云控回写覆盖）。

### 2.2 三大核心模型
1. **壳温拟合模型（`shell_temp_fitting_model`）**
   - 手机机身表面通常没有贴片温度计，Horae 读取多路硬件 NTC（主板、电池、摄像头/中框附近等）按线性加权公式计算虚拟壳温：
     $$T_{\text{shell}} = \sum_i w_i \cdot T_{\text{ntc}, i} + b$$
   - 分别输出 `front`（正面）、`back`（后盖）、`frame`（中框）等部位的拟合壳温，**充电温控与性能温控绝大多数时候看的是这个拟合壳温，而不是电池温度**。
   - 这也是为什么“电池显示只有 38~39°C，充电却开始大幅降流”的常见原因——此时后盖/中框拟合壳温往往已达 42~44°C。
2. **温控档位表（`thermal_status_model`）**
   - 定义一组按温度递增的档位（如 `Lv.-1 ~ Lv.19`，不同机型档数不同）。
   - 每个档位包含：
     - **升温阈值（`UP`）**：壳温升过该值进入本档；
     - **降温回落阈值（`DN`）**：壳温降到该值以下才退回上一档（`UP - DN` 构成防抖滞回）；
     - **广播上报开关（`thermal_status_report`）**：是否向系统与充电服务广播档位变化。
3. **Android Thermal HAL 严重度映射（`thermal_hal_status_trip`）**
   - 将 Horae 内部档位映射到 Android 标准的 7 级严重度：`NONE (0)`、`LIGHT (1)`、`MODERATE (2)`、`SEVERE (3)`、`CRITICAL (4)`、`EMERGENCY (5)`、`SHUTDOWN (6)`。
   - **安全红线**：`EMERGENCY` 与 `SHUTDOWN` 属于系统过热强制关机保护，MyHorae 的 HAL 偏移滑条强制锁定这两级不可被拉高覆盖。

### 2.3 MyHorae 介入方式
- 通过原生静态二进制 `tools/horae_crypt`（FIPS-197 AES-128-CBC）解密合并原厂配置，在 WebUI「温控阈值」「壳温拟合」页修改后重加密写入 `/data/oplus_lib/horae.conf` 并调用 `dumpsys horae config` 热生效。

---

## 3. 第二层：用户态充电 HAL 与双温控曲线表

### 3.1 进程与双表机制
- **守护进程**：`vendor.oplus.hardware.charger-*-service`（如 `charger-V12-service`）。
- **原厂曲线路径**：`/odm/firmware/fastchg/`（或子目录 `/odm/firmware/fastchg/<project>/`），核心包含两张文本配置表：
  - **`charging_hyper_mode_config.txt`**（极速充电温控表）：息屏/极速快充模式下使用的宽松曲线；
  - **`charging_thermal_config_default.txt`**（普通充电温控表）：普通模式、亮屏或高温降级时使用的保守曲线。
- **表内结构**：按充电协议分段（`SVOOC`、`PPS`、`UFCS`、`VOOC`、`PD`、`QC`、`DCP`、`CDP`、`SDP`、`WLS`、`AIRVOOC`），每段内定义“温度区间 → 目标电流/档位 + 滞回温度”折线。

### 3.2 高温降级陷阱
- 当出现以下任一条件时，充电 HAL 会自动从「极速表」切换/降级到「普通表」：
  - 未开启或退出极速充电模式；
  - 亮屏使用；
  - 拟合壳温超过极速表门槛。
- HAL 查表得出的限流结果会写入内核 **`/proc/oplus-votable/COOL_DOWN`** 的 **`USER_VOTER`**。
- **调参要点**：如果只拉高了「极速表」而没改「普通表」，机身稍热触发降级后 `cool_down` 档位会瞬间跳高、功率腰斩，因此建议两张表协同微调。

### 3.3 MyHorae v3.4+ 的演进：内核曲线直控取代用户态注入
- v3.3 及以前版本曾通过 `tools/chg_inject` + `libchg_hook.so` 劫持 `charger` 进程重定向 `/odm/firmware/fastchg/` 到 `/data/oplus_lib/`；
- **v3.4 起已安全退场旧版 `charger` 进程注入**：曲线文件统一持久化于 `/data/adb/horae_policy/curves/`（以极速表 `charging_hyper_mode_config.txt` 为主，旧机型回退普通表），升级时自动迁移旧曲线、清理 `ownership.list` 登记的旧副本并重启曾被注入的 charger 进程，改由第三层 `svooc_tune.ko` 直接在内核按曲线控流（`chg_inject` 仅保留用于天玑 `thermal_core` 的 `[charger-cooler]` 屏蔽）。

---

## 4. 第三层：内核 `oplus_chg_v2` 策略引擎与 `oplus-votable`

即使第一、二层已经放宽，内核驱动 `oplus_chg_v2.ko` 内部仍有两套独立的限流关卡：**策略表引擎** 与 **Votable 投票器**。

### 4.1 内核策略表（`cgcl` / `puc` / `puc2`）
- **CGCL（Charge Gear Current Limit）**：SVOOC / VOOC 核心策略表，通过 `cgcl_strategy_register` 注册，充电轮询时调用 `cgcl_strategy_get_data()` 根据壳温/状态返回允许的档位（如 PKB110 合法范围为 `4 ~ 22`，数值越大允许电流越高）。
- **PUC / PUC2**：PPS / UFCS 等通用协议策略表，对应 `puc2_strategy_get_data()` / `puc_strategy_get_data()`。
- **VOOCPHY 五路取小**（可在 `dmesg` 搜索 `oplus_voocphy_set_fastchg_current` 看到实时值）：
  - `max_curr`：DTBO 电池充电曲线与适配器/线材允许的最大电流；
  - `ap_curr`：来自壳温/AP 策略表（`cgcl` 等）的电流档位；
  - `temp_curr`：真实电芯温度分区（`TEMP_REGION`）的电流上限；
  - `batt_spec_curr`：电芯硬件规格最大电流上限；
  - `full_limit`：高电量恒压段（如 80%+）的满电保护限流。
  - 最终下发给电荷泵的电流取最小值；电荷泵实测输入电流可在 `dmesg` 搜索 `oplus_voocphy_ibus_check_event_handle`（`*_cp_ibus` 求和）查看。

### 4.2 `oplus-votable` 投票仲裁器（`/proc/oplus-votable/`）
内核各子模块通过向统一投票器“投票”来施加限制，查看任意 `/proc/oplus-votable/<NAME>/status` 即可看到当前所有生效投票者（`en=1`）和最终仲裁结果（`effective=`）：

| 投票器名称 | 仲裁类型 | 作用 | 常见触发限流的 Voter |
|---|---|---|---|
| **`VOOC_CURR`** | Min（取最小） | SVOOC / VOOC 快充电流上限 | `DEF_VOTER`、`USER_VOTER`、`LED_ON_VOTER`（亮屏）、`BCC_VOTER` / `SLOW_CHG_VOTER`（智能/夜间慢充）、`TEMP_REGION_VOTER` |
| **`PPS_CURR`** | Min（取最小） | PPS 快充电流上限 | 同上 |
| **`UFCS_CURR`** | Min（取最小） | UFCS 融合快充电流上限 | 同上 |
| **`WIRED_FCC` / `FCC`** | Min（取最小） | 有线电池端充电电流上限 | `DEF_VOTER`、`USER_VOTER`、`TEMP_REGION_VOTER`、`BATT_CURR_VOTER` |
| **`COOL_DOWN`** | Max / 档位映射 | 温控限流档位（越大越慢，0=不限） | `USER_VOTER`（由第二层充电 HAL 写入） |
| **`VOOC_DISABLE`** | OR（任一为 1 即禁用） | 充电中强制退快充 | `WARM_FULL_VOTER`、`SHELL_TEMP_VOTER`、`BATT_TEMP_VOTER` |
| **`VOOC_NOT_ALLOW`** | OR（任一为 1 即禁止） | 禁止握手进入 SVOOC | `WARM_SOC_VOTER`、`WARM_VOL_VOTER`、`WARM_FULL_VOTER` |

### 4.3 `svooc_tune.ko` 在第三层的精准介入与边界
- **`voocphy` 分协议曲线直控（主力）**：通过动态指令扫描挂钩 `oplus_voocphy_set_fastchg_current`，按 `/data/adb/horae_policy/curves/` 解析出的 `cfg_curve`（与原厂区间及滞回语义完全一致）直接设定 `max_curr`/`ap_curr`，并在 `vbat < 4.30V`（10 秒新鲜度校验）时条件放宽误锁的 `full_limit`；Fail-Closed 严守 `min(temp_curr, batt_spec_curr)`。无 `voocphy` 协议继续通过 `cgcl_strategy_get_data` / `puc2_strategy_get_data` 兜底衔接。
- **软限流投票拦截**：挂钩 `vote()`，按开关绕过 `LED_ON_VOTER` / `COOL_DOWN(USER_VOTER)`（`bypass_led_on`）与 `BCC_VOTER` / `SLOW_CHG_VOTER`（`bypass_smart_chg`）；在安全范围内拦截 `VOOC_DISABLE`（`WARM_FULL_VOTER` / `SHELL_TEMP_VOTER`）与 `VOOC_NOT_ALLOW`（`WARM_*_VOTER`）防止微热退快充。
- **安全边界严格区分**：
  - **三条策略退出红线**：`max_safe_temp`（壳温上限）、`batt_max_temp`（电芯温度上限）、`stop_soc`（高电量退回）——触发任一条即退出接管，完全交回原厂。
  - **主板温区伪造上限（`ap_max_temp`）**：作用于 `tz_ret()` 对 `ap_ntc` 的读数放行——超过该值后停止伪造、向系统如实上报真实主板温度。

---

## 5. 第四层：SoC 平台差异与不可逾越的硬件底线

### 5.1 联发科（天玑） vs 高通（骁龙）差异

| 维度 | 联发科天玑平台（如 MT6991 / MT6993） | 高通骁龙平台（如 SM8550 / SM8650 / SM8850） |
|---|---|---|
| **Horae + Charger HAL + `oplus_chg_v2`** | 完整存在，架构一致 | 完整存在，架构一致 |
| **平台额外充电温控** | 有 `/vendor/bin/thermal_core` + `/vendor/etc/thermal/thermal.conf` 中的 `[charger-cooler]`（`ap_ntc` 约 43°C 时直接压流） | 无 `thermal_core` / `charger-cooler` |
| **游戏温控节点** | 有 `/sys/kernel/fpsgo/fbt/`（`thrm_temp_th` / `limit_temp` / `powerRL_enable`） | 无 FPSGO |
| **MyHorae 额外处理** | 用 `chg_inject` 劫持 `thermal_core` 重定向至 `/data/vendor/thermal/custom/` 并关闭 `[charger-cooler]`，调用 `thermal_intf apply` 热切换生效 | 自动隐藏天玑专属卡片 |

### 5.2 绝对不触碰的硬件与物理安全底线
无论上层和内核如何放宽软限流，以下底线始终由原厂与硬件芯片兜底，**MyHorae 绝不修改**：
1. **电池截止电压（`FV_MAX`）**：防止电芯过充鼓包/起火；
2. **电池老化与循环保护策略**：遵循原厂电池健康度衰减曲线；
3. **高电量恒压段（CV）物理衰减**：电量进入 80%~100% 时电芯内阻与端电压决定电流必然回落；
4. **适配器/线材握手功率上限**：见 `/sys/class/oplus_chg/common/{cpa_power,adapter_power,ui_power}`；
5. **硬件级过温/过流/过压保护**：充电 IC、电荷泵与电芯保护板自身的硬件熔断机制。

---

## 6. 实战限流瓶颈定位速查表

遇到“充电慢 / 突然掉功率”时，先在 WebUI「系统设置 → 终端输出与加密自检」点「**一键诊断并导出 `.log`**」（或运行 `chg_ctl.sh diag`），按以下顺序定位短板所在层：

| 观察到的现象 / 关键指标 | 瓶颈所在层 | 典型原因与排查方向 |
|---|---|---|
| `nego_pwr`（`cpa_power`）本身就很低（如 18W / 33W） | 第四层（硬件/协议） | 线材、接口灰尘或充电头未握手成功 SVOOC/PPS/UFCS |
| `battery/capacity` ≥ `stop_soc`（如 ≥ 80%） | 第三/四层（恒压段） | 已触发 `stop_soc` 退出接管，进入高电量恒压段，属正常保护 |
| `cool_down` 档位偏高（如 ≥ 4）且 `COOL_DOWN` 生效者为 `USER_VOTER` | 第二层（充电 HAL） | 上层温控下发了限流档位；开启 `bypass_led_on`（忽略亮屏与上层限流）并由 `svooc_tune` 曲线直控接管 |
| `VOOC_CURR` / `PPS_CURR` 最低项为 `LED_ON_VOTER` | 第三层（votable） | 亮屏限流生效；在「SVOOC 极速曲线直控」开启「忽略亮屏与上层限流」并部署 |
| `VOOC_CURR` / `PPS_CURR` 最低项为 `BCC_VOTER` / `SLOW_CHG_VOTER` | 第三层（votable） | 智能/夜间慢充生效；开启「绕过智能充电限流」并部署 |
| `VOOC_DISABLE` 或 `VOOC_NOT_ALLOW` 生效（掉出 SVOOC） | 第三层（votable） | 壳温/电芯触发退快充；检查 `svooc_tune` 是否加载且 `max_safe_temp` / `batt_max_temp` 未超限 |
| `voocphy` 中 `max_curr`/`ap_curr` 很低且 `svooc_tune` 显示 `calls=0` | 第三层（KO 挂钩） | `svooc_tune.ko` 未加载、`vp_ok=0` 或硬件规格上限扫描失败；看诊断日志 `svooc_hook_reg` 与 `svooc_intercept` |
| 天玑机型 `mtk_cooler_state > 0` 且 `ap_ntc` ≥ 43°C | 第四层（天玑平台） | `thermal_core` 的 `[charger-cooler]` 正在压流；开启「禁用 MTK 充电温控」 |
| `battery/temp` ≥ `batt_max_temp`（如 ≥ 48°C） | 安全底线 | 电芯温度触及红线，系统强制保护，请改善散热而非继续拉高红线 |
