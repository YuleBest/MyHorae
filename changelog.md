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
