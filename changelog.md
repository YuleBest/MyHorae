## v3.2

- **修复 `svooc_tune` 6.6+ 策略钩子错位**：`cgcl_strategy_get_data` / `puc2_strategy_get_data` 改为优先按真实符号名直连 + 兜底双参数 `x1` 校验，彻底避免误挂 `.init` 导致 `ap_curr` 停留在原厂 2.0A 的问题，实测 `sv_ready=1` 100% 命中接管
- **补全安全壳温内防退快充与上层限流拦截**：在用户设定的 `max_safe_temp` / `batt_max_temp` / `stop_soc` 保护范围内，拦截 `VOOC_DISABLE`（`WARM_FULL_VOTER` / `SHELL_TEMP_VOTER`）、`VOOC_NOT_ALLOW`（`WARM_*_VOTER`）与 `COOL_DOWN`（`USER_VOTER`，随「忽略亮屏与上层限流」联动）；`cgcl` 直接遵循用户设定的壳温上限（不再被原厂 45°C 截断）
- **全面重构 WebUI 布局与液态玻璃体验**：
  - 充电状态重构为三层极简仪表盘（Hero 功率 + 电量/电压 + 双温与一句话限流诊断 + 协商功率/协议 + 明确区分「电池电流」与「充电器电流」+ 独立 `KO 已加载/未加载` 徽标）
  - 温控阈值新增防呆横向 **HAL 严重度映射偏移滑条**（锁定 `EMERGENCY` / `SHUTDOWN` 过热关机红线），修复温度步进器“胶囊套胶囊”与开关关闭错位
  - 系统设置页重排（莫奈色条两层化、恢复「禁用 CPU 限频 (cpulimit)」开关、开发者源码/终端卡片默认折叠抽屉）
- **前端性能与后台任务体验升级**：首屏非阻塞空闲预加载充电/系统/备份数据实现秒开；部署中途可自由切换标签页，后台任务持续执行并在完成后自动收起顶部悬浮进度条与恢复当前页 FAB 状态
- **完整跨内核支持**：覆盖 `5.15` / `6.1` / `6.6` / `6.12`（全部 3 代 Android 16 GKI KMI）× 4K/16K，开启 6.12 `CONFIG_CFI_ICALL_NORMALIZE_INTEGERS=y` 对齐官方 Rust kCFI ABI
- **内核安全加固与工程模块化重构**：
  - `svooc_tune` 改用内核标准 `DEFINE_RAW_SPINLOCK`（`irqsave/irqrestore`），补齐 `rd_u32_checked` / `rd_u64_checked` 内存读取校验、运行时温度交叉校验与 `fail-closed` 签名门禁
  - `svooc_tune.conf` 改用纯数据白名单解析（杜绝 shell `source` 注入）；安装/卸载引入 `ownership.list` 资源所有权记录，防止误删原有文件；`status` 限定有界 `dmesg` 扫描
  - WebUI 拆分为 `index.html` + `assets/styles.css` + `assets/app.js` 并新增系统设置「一键诊断并导出 `.log`」按钮（`diag_collect.sh` 只读自检与全量日志打包）；`chg_ctl.sh` 瘦身为 68 行纯分发器，功能按职责拆分为 `features/{charge_curve,svooc,mtk_other,status}.sh`
  - 新增 `tests/run_tests.sh` 离线自动化回归测试套件（接入 CI 静态语法/防注入/资源所有权/产物完整性门禁）与 `AGENTS.md` 开发规范
