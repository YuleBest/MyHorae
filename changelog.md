## v3.7.1

- **跨机型化重构：功率决策层不再依赖任何本机实测绝对量（PKB110 之外的机型同样可用）**：
  - **满电参考电压 fail-open**：`get_vfull_mv()` 三源（`FV_MAX` 投票 / `VOLTAGE_MAX_DESIGN` / 参数兜底）全部不可信时返回 `0` 并整块跳过电压刹车，不再用硬编码 `4480mV` 猜值；猜错截止电压的后果不是少一层保护，而是参考值污染导致电流被压到地板形成死锁。仅当显式设置 `vfull_fallback_mv` 时才使用固定值
  - **四级刹车余量比例化**：门槛由绝对 `-100/-130/-160/-250mV` 改为相对满电电压的 `2.2% / 2.9% / 3.6% / 5.6%`（`vbrake_p1..p4`，单位 0.1%，`p1=0` 整体禁用），换算后夹紧 `[20,1000]mV` 并强制单调，避免非单调配置使低档位被遮蔽
  - **底流护栏比例化**：`vbrake_floor_pct`（默认 30% of `hw_cap`）取代固定 `2000mA`；`vbrake_floor_ma > 0` 时仍按绝对值覆盖，维持向后兼容
  - **功率天花板去硬编码**：新增 `hw_cap_ceiling_100()`（参数覆盖 > 策略表探测 `max_level` > 25A 兜底），替换 5 处写死的 12A/15A，含 `canary` 体检与 `cur_max`/`full_lim` 合法性判断，避免高功率机型被直接截断甚至被体检熔断
  - **OEM 断崖自校准**：单拍 `hw_cap` 骤降 >45% 且端电压处于满电下方 `400mV` 以内时记录带载 `vbat` 为 `cliff`，第一档据此提前收窄到断崖下方，换机后自动重新学习
- **满电参考电压可靠性修复（真机实测定位）**：
  - **拒绝 `voltage_now` 别名污染**：部分平台 `voltage_max_design` 为空，原 `||` 回退会把 `voltage_max`（实为当前电压别名）当成满电截止电压，导致 `vfull` 紧贴 `vbat` 跳动、刹车每拍误触发。现要求 design 样本须高于当前端电压 `30mV` 且带 `120s` 新鲜度，被拒样本不刷新时间戳
  - **`FV_MAX` 区间收紧至 `4100~4500mV`**：实测投票源在 CV 段会投出 `4630mV`（带线损/电荷泵补偿的上层目标，非电池端 CV），旧上限 `4700` 会将其当作合法值，使刹车门槛整体上移 `195mV` 而退化为只在最松档空转
  - **取消 `FV_MAX` 基于投票时间戳的过期判定**：投票仅在数值变化时写入，数值稳定后时间戳不再刷新，旧逻辑会在 `120s` 后把有效的 `4435` 判为过期、`vfull` 归 `0`，刹车静默失效；脏值防护改由「区间校验 + 写入侧单调取大」承担（向下污染由取大抑制，向上污染由区间上限拒绝）
- **电压刹车新增三道跨机型门控**：
  - **SOC 门控 `vbrake_soc_min=55`**：CC 段大电流下带载端电压因 IR 压降虚高（实测 `soc=20%` 时 `vbat` 已达 `4330mV`，距满电仅 `105mV`），此时用端电压比 CV 目标在物理上不成立，必然误判；刹车只在 CV 转点之后介入
  - **IR 补偿（可选开关，默认关闭）**：`ir_comp=1` 时以 `v_cell = vbat - ibat × ir_mohm/1000` 还原电芯电压再比较，`ir_mohm` 默认 `10mΩ`（范围 `1~80`）。高内阻老电芯机型开启后不再因 IR 压降提前触发；多数平台原厂 CV 曲线已含补偿，故默认不启用
  - **OEM 让位 `vbrake_oem_yield`（默认开启）**：原厂 `hw_cap` 从本会话峰值回落 `20%` 即判定其已接管 CV，模块转为只维持当前目标、既不砍流也不加流，避免与原厂 CV 曲线叠加形成重复削减（实测未修复时 `22W` 被压至 `6~11W`）。峰值每会话清零，判据不依赖任何机型常量
  - 修复断崖自校准被 `clamp(cm, b1, b4)` 抬回原档而从未生效的问题，改为 `clamp(cm, 20, b4)`；`ir_comp` 开启时跳过该项，避免与 IR 补偿叠加重复收窄
- **诊断增强**：`hw_raw` 新增 `fv` / `dv`（两路原始源分开显示）、`socmin` / `fvage`（投票年龄）、`cliff` / `ncliff`（断崖学习）、`vcell` / `ir` / `peak` / `yld`（IR 补偿与让位），可直接判定参考值被哪一路污染

## v3.7

- **FAS 闭环内核重构升级（防自污染原子旁路 + 三通道 8 点前后半窗差分 + 双回路 Min-Select + 升流驻留防抖）**：
  - **双层权限边界与全局原子旁路 (`g_safe_bypass`)**：在 `tz_ret()` / `shell_temp_ret()` 入口先记录真实未篡改温度与时间戳，再按 `g_safe_bypass` 决定是否放行原厂体验限流；命中任一红线、传感器异常/超 10s 未刷新、拔线/旁路充电时，全 Hook 原子透传 100% 交还原厂，解除需连续 3 周期稳定防抖
  - **三通道独立 8 点前后半窗均值差分斜率**：为后壳温、电芯、主板分别维护 8 点环形缓冲，群延迟仅 ~4s，彻底消灭 0.1°C 量化跳变与通道换手微分尖峰
  - **热梯度双条件外热识别（`EXT_HEAT_SOC` / `EXT_HEAT_ENV`）+ 三门控 `fas_ieq_ma`（含 18s 热惯性冻结与 2:1/1:1 双单电芯电流口径对齐）**
  - **双回路 Min-Select 非对称步进 + 升流驻留防抖 (`min_dwell=8s`) + `limit_reason` 限流主因透出**：低温冷启动快速拉满，过渡/稳态段精细防抖并把当前限流元凶（壳温/电芯/AP护栏/外热/CV/旁路）实时展示到 WebUI；`VOOCPHY_CV_GUARD_MV` 收紧至 `4320mV` 严守恒压安全

## v3.6.1

- **修复 FAS 闭环刚插电误触发外热锁死与掉档问题（真机实测调优）**：
  - 滑动窗口斜率要求累计 `>= 8s` 再计算，消除刚插电 2 秒内 0.1°C 量化步进被放大为虚假 `+4~6°C/分` 尖峰的问题
  - 修复 `fas_ext_heat`（外热/游戏让权标志）在低温段（距离目标 > 1.5°C）误触发且在正常充电 `+0.6°C/分` 下无法解除锁死的问题
  - 低温冷启动段（距离目标 >= 2.0°C）放宽爬坡步幅至 `+500mA/2s` 快速拉满，接近目标温度后再切精细平滑调流；`psy_poll_fn` 增加 2 拍防抖避免 SVOOC 握手切换瞬间误清闭环状态

## v3.6

- **全新 IPA/FAS 闭环平滑控温模式（默认启用，支持左右滑块一键切换「FAS 闭环 / 温控曲线」）**：
  - 借鉴 Linux 内核 `power_allocator` 非对称 PID 与 Pixel Thermal HAL 多传感器融合思路，在 `svooc_tune.ko` 内实现纯整数零浮点闭环控温；支持自定义「目标稳态温度」（默认 `42.5°C`，35.0~47.0°C）与「温柔 / 均衡 / 激进」三档阻尼策略
  - **多通道自适应融合**：有拟合壳温机型自动按「后壳温 + 电芯 + 主板」三通道取最小热裕量；无拟合壳温机型自动按「电芯 + 主板」双通道控温；同时接入 SVOOC/VOOC (`voocphy_pre`) 与 PPS/UFCS (`puc_ret`)
  - **12s 滑窗温升斜率前瞻 & 外部热扰动（发热/功率比 $k_{\text{obs}}$）自适应**：边玩大型游戏边充时自动识别 SoC 外部高热源，下个窗口期加速让出热预算并冻结升档；退出游戏后快速恢复满血快充；内置执行器饱和 Anti-Windup 防积分空转
  - **全链路外部软限流隔离 + 严格保留旁路充电与红线**：闭环模式下自动放行 `COOL_DOWN/USER_VOTER`、`LED_ON_VOTER`、`BCC_VOTER`、`SLOW_CHG_VOTER` 并恢复 `cgcl_ret()` 协同抬高（只升不降）；修正 `psy_poll_fn()` 旁路充电识别（`NOT_CHARGING` / `FULL` 不再误判为充电中），严格保留旁路充电、80% 高电量退回（`stop_soc`）、壳温/电芯/主板红线与 `cool_hyst` 冷却回差；`VOOCPHY_CV_GUARD_MV` 调整为 `4380mV`
- **修复 5.15 内核与 Android 14 Toybox 兼容性问题**：
  - 修复部分 5.15 机型（如一加 Ace 3 `PJE110`）直接用 `grep`/`awk`/`head` 打开 `/proc/oplus-votable/*/status` 触发内核卡死重启的问题（全库统一改为 `cat ... |` 管道读取）
  - 修复 Android 14 Toybox `printf '%s\n'` 写 sysfs 拆包两次 `write()` 导致 `probe_hold_s` 等整数参数返回 `-EINVAL` 的问题（改为 shell 内建 `echo` 单次原子写入），并修复 WebUI 部署失败时错误吞并异常显示“参数不完整”的提示

## v3.5

- **安装期纯用户态驱动预检 (`ko_probe`) 与清单门禁**：
  - 新增 11KB 零依赖 ELF64 静态只读分析工具 `tools/ko_probe`，刷入模块时直接只读解析本机磁盘上的 `oplus_chg_v2.ko`（零 `insmod`、零内核崩溃风险），并行运行「`printk` 日志格式串语义反推 + 31 寄存器数据流 `min()` 汇聚演算」交叉互证，实时打印完整偏移匹配清单并生成带驱动 `sha256` 的 `ko_manifest.conf`
  - 清单全部通过才放行 `svooc_tune.ko`，未通过自动锁定不加载（Horae 正常可用）；日后系统 OTA 更新驱动时自动检测哈希变化并重新演算
- **安装脚本防重启同步落盘日志**：`customize.sh` 关键步骤全程通过 `ilog() + sync` 同步落盘至 `/data/adb/horae_policy/install.log` 与 `/sdcard/Download/horae_install_last.log`，即便遭遇意外重启也能完整保留安装与匹配日志便于排障
- **内核双引擎演算与运行时 Canary 熔断**：`svooc_tune.c` 同步升级双引擎偏移扫描（免疫 Clang 指令重排与字段增减），并在 `voocphy_pre()` 新增首次运行态全字段只读 Canary 体检，任一字段异常即永久熔断退出、绝不误写内存

## v3.4.3

- **新增「过温冷却回差 (`cool_hyst`)」**：壳温或电芯温度触及截止红线后立即锁存并 100% 交回原厂充电降温（全钩子退让，杜绝红线附近反复横跳），待降温达到设定回差（默认 `1.5°C`，可调 `0.0 ~ 10.0°C`，`0` 为关闭）后自动恢复曲线提速；WebUI 顶部截止区同步新增横条与可编辑数值框
- **调整默认安全截止参数**：拟合壳温截止默认 `47.0°C`、电芯温度截止默认 `47.0°C`、过温冷却回差默认 `1.5°C`、主板温度截止默认 `68.0°C`

## v3.4.2

- **适配 6.1 内核 `voocphy=1` 曲线直控（如一加 Ace 5 `PKG110`）**：`scan_voocphy_set_fastchg_current()` 新增支持 6.1 驱动三路取小（2 次 `csel`，无 `full_limit` 字段，保留 `temp_curr` + `batt_spec_curr` Fail-Closed 硬校验），并在 `voocphy_pre()` 为 `off_full` 增加安全守卫，使 6.1 机型同样启用 `voocphy` 极速曲线直控
- **WebUI 提示强化与诊断补齐**：
  - 折线图上方新增醒目提示条与列头标注，清晰说明电荷泵输入电流 (`ibus`) 与入电池电流的 `2:1`（`×2`）/ `1:1`（`×1`）换算关系；实时限流诊断在 `vp_ok=1` 时显示「内核曲线直控」
  - 清理充电说明弹窗与报错中的残留旧版“探进/HAL 重定向”文案；`diag_collect.sh` 补齐 `voocphy` 内核符号表、`/proc/shell-temp` 与 `/data/adb/horae_policy/curves/` 曲线目录审计

## v3.4.1

- **实时壳温显示对齐 Horae**：`status.sh` 新增读取 `/proc/shell-temp`（`shell_temp`），未充电或非快充状态下直接显示与温控阈值页同源的实时壳温，不再停留在上次拔线残留的 `sv_temp` 缓存值；拔线后自动隐藏卡片副标题中的旧档位电流
- **内核安全加固（Fail-Closed & 采样新鲜度）**：
  - `scan_voocphy_set_fastchg_current()` 强制要求同时扫描到 `off_temp` 与 `off_spec`，运行时校验 `temp_curr` / `spec_curr` 读数有效且在合理范围，任何异常直接跳过接管、绝不突破硬件规格上限
  - `vbat` 采样新增有效位与 10 秒新鲜度校验，过期或异常时回退 `4500mV` 禁止放宽 `full_limit`；`cfg_curve` / `cfg_puc_curve` 缓冲区扩容至 384 字节并在脚本侧增加 360 字节长度保护
- **旧版注入机制安全升级退场 & 文档同步**：升级安装与开机自启自动迁移 `/data/oplus_lib/` 旧曲线至 `/data/adb/horae_policy/curves/`、按 `ownership.list` 清理旧副本并重启曾被旧版 `chg_hook` 注入的 charger 进程；同步更新 `README.md`、`module.prop`、`AGENTS.md` 与架构文档

## v3.4

- **SVOOC 内核控温全面升级为「极速充电分协议曲线直控」**：
  - `svooc_tune.c` 新增 `oplus_voocphy_set_fastchg_current` 动态指令扫描挂钩（零硬编码偏移，跨 5.15 / 6.1 / 6.6 / 6.12 通用），取消旧探进等待逻辑，直接按极速充电曲线（旧机型自动回退普通表）与每档自带滞回精准控流
  - 新增「条件放宽满电限流 (`full_limit`)」：仅在低电压非恒压段（`vbat < 4.30V`）且未超电量/温度红线时解除低电量误锁 6W；进入恒压段或超温立即 100% 放行原厂保护，并始终严守 `min(temp_curr, batt_spec_curr)` 硬件规格硬上限
- **曲线持久化与全局备份统一迁移至 `/data/adb/horae_policy/curves/`**：
  - 隐藏旧版 `chg_inject` 曲线注入卡片，不再向 `/data/oplus_lib/` 写入充电曲线，模块升级不丢配置；`service.sh` 与 `horae.sh` 全局备份/还原同步适配
- **WebUI 交互与协议识别优化**：
  - 拟合壳温截止 / 电芯温度截止 / 主板温度截止 / 高电量截止统一升级为「横条 + 右侧可自由编辑数值」并置顶展示，搭配大视口分协议 SVG 折线图、折线曲率横条与低温满速延伸线
  - 修复 PPS / UFCS / PD 快充被误显示为 `SVOOC` 的问题，折线图支持自动智能匹配当前充电协议并在下拉项标出 `· 当前`；KO 徽章直接显示实际加载的内核变体版本（如 `KO 已加载 (6.6)`）

## v3.3.1

- **修复 6.12 机型 `cgcl=0` 问题（如 PLK110 一加 15）**：`svooc_tune.c` 的 `scan_strategy_get_data()` 升级为支持多跳寄存器传递追踪（`mov xD, xM`），完整识别 6.12 Clang 生成的 `mov x20, x0` → `mov x8, x20` 两跳指令形态，准确提取 `rows_off` / `cur_lvl_off` / `last_temp_off`，使 `cgcl_strategy_get_data` 挂钩在 6.12 内核上正常生效（`cgcl=1`）

## v3.3

- **背景默认同步系统桌面壁纸**：WebUI 首次打开自动同步手机桌面壁纸（支持标准静态壁纸与 ColorOS 动效/玻璃壁纸快照 `wallpaper_screenshot.png`），自动提取莫奈主色，通过 stamp 缓存零 Base64 直出，并在设置页提供「同步桌面 / 选图 / 清除」切换
- **12 套跨内核 `.ko` 矩阵升级（6.12 优先 OnePlusOSS 源码）**：`6.12` / `6.12-16k` 切换为 OnePlusOSS `sm8850`（OnePlus 15），新增 `6.12-mtk` / `6.12-16k-mtk`（OnePlusOSS `mt6993` Ace 6 Ultra），保留 AOSP `kmi1`/`kmi3` 作为未覆盖 KMI 代际的自动兜底
- **`.ko` 加载防卡米熔断器 & 平台优先**：`svooc_insmod_auto()` 新增 `ko_trying` + `sync` → `ko_bad.list` 崩溃拉黑熔断机制（彻底杜绝跨内核 `insmod` 触发循环重启）、`ko_good` 已知可用缓存与天玑 `-mtk` 优先加载
- **严格工程加固（Kernel / Rust / Shell）**：
  - `svooc_tune.c` 新增 `g_unloading` 原子标志并在全部 probe 注销后二次 `cancel_delayed_work_sync` 消除 `rmmod` 竞态；`status` 第一列改为 `(kp_ok || puc_kp_ok)` 修复纯 PUC 机型状态误报
  - `chg_inject` 引入 RAII `PtraceGuard` 保证任意异常分支均执行 `PTRACE_DETACH`，移除 `.unwrap()`
  - `status.sh` 彻底消除 `eval`；`svooc.sh` 补齐参数范围校验；`service.sh` 禁用/移除分支统一遵循 `ownership.list`
- **沉浸式状态栏、一键诊断与测试门禁**：
  - WebUI 引入 `/internal/insets.css` + `viewport-fit=cover` 适配 KernelSU/SukiSU 边到边沉浸式状态栏
  - 新增 `diag_collect.sh`（支持 WebUI 一键导出 `.log`，含 `svooc_tune.ko` 1.5s 实时函数拦截增量验证）与 `tests/run_tests.sh` 8 项离线回归测试
  - GitHub Actions 工作流支持 `build_only` / `build_and_release` / `release_only` 三种手动模式，新增 `README.md`、`AGENTS.md` 与 `docs/KO_ADAPTATION.md`
