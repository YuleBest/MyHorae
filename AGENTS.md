# MyHorae 开发与 AI 协作规范 (AGENTS.md)

本文件为后续参与本项目的开发者与 AI 助手提供强制性工程规范、安全红线与既有设计约定。修改代码前请先阅读对应章节。

---

## 1. 仓库结构与职责边界

```text
MyHorae/
├── AGENTS.md                        # 本规范文档
├── build.sh                         # 本地构建脚本
├── update.json / changelog.md       # KernelSU 在线更新元数据（由发布流程同步）
├── .github/workflows/build.yml      # 跨内核矩阵编译、静态检查与 Release 打包
├── svooc_tune_src/                  # SVOOC 温控微调内核模块 (C / GKI ARM64)
├── chg_rust/                        # Rust 侧原生工具源码
├── docs/
│   ├── KO_ADAPTATION.md             # svooc_tune.ko 跨内核矩阵、Hook 原理与新内核适配指南
│   └── OPPO_CHARGING_THERMAL_ARCH.md # OPPO 四层充电温控架构、节点与瓶颈定位详解
├── tests/
│   └── run_tests.sh                 # 离线自动化回归测试套件（接入 CI）
└── horae_policy/                    # 最终打包的 KernelSU / Magisk / APatch 模块目录
    ├── module.prop
    ├── customize.sh                 # 安装脚本（权限初始化 + ownership.list 记录）
    ├── service.sh                   # 开机自启脚本
    ├── uninstall.sh                 # 卸载脚本（按 ownership.list 安全清理）
    ├── tools/                       # 预编译二进制与按内核 tag 分类的 ko/<tag>/svooc_tune.ko
    └── webroot/
        ├── index.html               # 纯 HTML 结构（禁止内联大段 CSS / JS）
        ├── assets/
        │   ├── styles.css           # WebUI 独立样式表
        │   └── app.js               # WebUI 独立交互逻辑
        ├── horae.sh                 # Horae 策略加密/读写控制脚本
        ├── diag_collect.sh          # 真机只读自动诊断与单文件 .log 打包工具
        ├── chg_ctl.sh               # 轻量统一 CLI 分发入口（保持 100% 向后兼容）
        └── features/                # 按功能拆分的 Shell 子模块（由 chg_ctl.sh 加载）
            ├── charge_curve.sh      # 充电曲线读写/还原与 charger 注入/重载
            ├── svooc.sh             # svooc_tune 加载、白名单配置解析、apply/reload
            ├── mtk_other.sh         # MTK thermal_core、OPLUS votable、FPSGO、cpulimit
            └── status.sh            # 只读实时状态聚合（充电/温控/votable/svooc）
```

### 渐进式重构原则
- 新增或重构功能时，优先按职责放进 `horae_policy/webroot/features/<name>.sh`，由 `chg_ctl.sh` 统一加载与分发。
- **严禁破坏既有 CLI 子命令名与参数位置**（`chg_ctl.sh <subcmd> ...`），前端与外部脚本均依赖向后兼容接口。
- 禁止向 `horae_policy/` 目录提交 `.c` 源码文件（CI 会拦截泄漏的源码）。

---

## 2. Shell 脚本安全与生命周期红线

1. **目标解释器为 Android `/system/bin/sh` (mksh)**
   - 仅使用 POSIX sh 兼容语法；**不得假设系统预装 `bash`、`jq`、`python3`**。
   - 每次改动脚本后，必须通过 `sh -n` 语法检查。
2. **配置与执行逻辑严格解耦（禁止 `source` / `eval` 配置文件）**
   - 任何用户可写配置文件（如 `/data/adb/horae_policy/svooc_tune.conf`）必须是纯数据格式，**严禁使用 `. "$CONF"`、`source` 或 `eval` 载入**。
   - 必须使用逐行白名单键值与正则校验解析（参考 `webroot/features/svooc.sh` 中的 `load_svooc_conf()`）。
   - CI 静态检查会自动扫描并拒绝 `SVOOC_CONF` 的 `source`/`.` 调用。
3. **资源所有权与安全卸载**
   - `customize.sh` 与 `service.sh` 新建的充电曲线副本（`/data/oplus_lib/charging_*.txt`）必须登记到 `/data/adb/horae_policy/ownership.list`；`uninstall.sh` 与 `service.sh`（禁用/移除分支）**严格按 `ownership.list` 清理 `charging_*.txt`**，保护安装前已存在的用户或原厂曲线文件。
   - 模块专属运行时覆盖层与工作目录（`/data/oplus_lib/horae.conf`、`/data/vendor/thermal/custom`、`/data/adb/horae_policy`）在卸载/禁用时一并清理以还原原厂状态。
4. **状态查询性能与有界读取**
   - `chg_ctl.sh status` 等高频轮询路径禁止无界扫描 `dmesg`（必须限定如 `tail -n 300`）或重复重启服务。
   - 只读状态查询与写操作分离，不在状态查询中产生副作用。

---

## 3. 内核模块 (`svooc_tune_src/svooc_tune.c`) 规范

1. **并发与锁安全**
   - 必须使用标准内核自旋锁 `DEFINE_RAW_SPINLOCK(...)` + `raw_spin_lock_irqsave()` / `raw_spin_unlock_irqrestore()`。
   - **禁止手写 `atomic_cmpxchg` 忙等自旋锁**（未关抢占/中断会导致高负载或同核竞争卡死 CPU）。
   - 锁内禁止做耗时扫描或无节制日志打印。
2. **内存安全与错误处理**
   - 跨结构体探测或指针解引用必须使用带返回状态检查的 `rd_u32_checked()` / `rd_u64_checked()` / `rd_mem()`。
   - **禁止把内存读取失败静默当作 `0` 继续参与业务逻辑或写入**；读取失败时必须立即回退原厂逻辑。
3. **Hook 目标识别与 Fail-Closed 门禁**
   - 优先使用精确符号查找（如 `oplus_chg_v2:cgcl_strategy_get_data`、`puc2_strategy_get_data`、`puc_strategy_get_data`）。
   - 启用指令启发式扫描时必须经过严格签名校验（例如 2 参数 `x1` 使用门禁 `uses_x1 == true`），无法确认目标 ABI 时必须 **fail-closed（拒绝注册/退出）**，绝不盲目挂钩。
   - 保留 `strategy_ret_common()` 中的运行时壳温/电池温度交叉校验，防止结构字段偏移错位。
4. **跨内核矩阵编译警告策略**
   - CI 覆盖 5.15 / 6.1 / 6.6 / 6.12（含 4K 与 16K 页、CFI）内核矩阵：
     - **C 编译阶段**受 Clang `-Werror` 类检查约束：禁止遗留未使用的 `static` 函数/变量（`-Wunused-function`）、禁止恒真/恒假位运算比较（`-Wtautological-bitwise-compare`）。
     - **`modpost` 阶段**因部分 GKI 分支缺少完整 `vmlinux.symvers`，`build.yml` 显式保留 `KBUILD_MODPOST_WARN=1`。
5. **产品策略红线**
   - `max_safe_temp`、`batt_max_temp`、`stop_soc`（CGCL/PUC 策略退回红线）、`ap_max_temp`（`tz_ret` 主板温区伪造上限）与 `VOOC_DISABLE` / `VOOC_NOT_ALLOW` 拦截策略属于有意功能，重构或性能优化时**不得静默改变安全上限或回退策略**。

---

## 4. WebUI 前端约定 (`horae_policy/webroot/`)

1. **三层分离**
   - 结构放 `index.html`，样式放 `assets/styles.css`，逻辑放 `assets/app.js`。
   - 保持现有 DOM ID 与事件绑定兼容，不随意改名破坏状态刷新或配置保存。
2. **刻意设计的非线性防呆滑块（严禁“规范化”为线性）**
   - **温控阈值偏移滑块**（`min=-20..20`）：左半段映射 `-10..0°C`，右半段映射 `0..+20°C`。
   - **壳温拟合偏移滑块**（`min=-20..20`）：左半段映射 `-20..0°C`，右半段映射 `0..+10°C`（防止误拉过高导致过热关机）。
   - **HAL 严重等级映射偏移滑块**（`min=-6..6`）：左半段映射 `-3..0` 级，右半段映射 `0..+6` 级，且强制锁定 `EMERGENCY`（idx 5）与 `SHUTDOWN`（idx 6）不可被偏移覆盖。
3. **交互、沉浸式状态栏与视觉一致性**
   - 沉浸式边到边状态栏必须保留 `<link rel="stylesheet" href="/internal/insets.css">`（KernelSU / SukiSU 原生协议）+ `viewport-fit=cover` + `--window-inset-top/bottom` 安全区避让，不可仅依赖 `window.ksu.enableInsets`。
   - 开关统一使用 `.md-switch`（50×30px 轨道，未选中时滑块 `transform: translateX(0)` 保持垂直居中）。
   - 耗时部署操作走后台任务管理（`_bgTasks` / `syncFabState`），切页不中断；次级面板采用非阻塞空闲预加载。

---

## 5. CI、提交与发布规范

1. **提交前本地必检清单**
   ```sh
   sh tests/run_tests.sh
   ```
   - 如新增了 `webroot/features/*.sh` 或 `webroot/assets/*` 关键文件，同步更新 `horae_policy/customize.sh` 权限设置、`tests/run_tests.sh` 与 `.github/workflows/build.yml` 的 `Static checks & package validation` 步骤。
2. **发布边界与工作流模式**
   - 普通 `push` 到 `main` 仅执行构建与静态校验，不自动发布 Release。
   - 推送 `v*` 标签自动执行完整编译并发布 Release、同步 `update.json` / `changelog.md`。
   - 手动触发 `workflow_dispatch` 支持 `mode` 参数：`build_only`（纯编译）、`build_and_release`（编译并发布）、`release_only`（不编译 `.ko`，通过 `ko_source_tag` 复用已有 Release 的 `.ko` 快速发布前端/脚本改动）。
   - 本地测试 OTA 更新而临时调低设备上的 `module.prop` 版本号时，**严禁将临时版本号提交到仓库**。

---

## 6. 真机调试、`.ko` 适配与热部署注意

- 跨内核 `.ko` 矩阵（10 套 4K/16K GKI）、KMI 适配步骤与 Hook 原理详见 [docs/KO_ADAPTATION.md](docs/KO_ADAPTATION.md)。
- 通过 ADB 手动热推送文件到 `/data/adb/modules/horae_policy/` 时，推送可能会重置文件权限为 `0644`。推送后**必须显式恢复可执行权限**：
  ```sh
  chmod 0755 /data/adb/modules/horae_policy/tools/horae_crypt \
             /data/adb/modules/horae_policy/tools/chg_inject \
             /data/adb/modules/horae_policy/service.sh \
             /data/adb/modules/horae_policy/uninstall.sh \
             /data/adb/modules/horae_policy/webroot/*.sh \
             /data/adb/modules/horae_policy/webroot/features/*.sh
  ```
- 内核模块改动必须在目标真机运行 `sh /data/adb/modules/horae_policy/webroot/chg_ctl.sh diag` 完成实测（验收 `svooc_hook_reg` PASS、`svooc_intercept` 快充实时递增、`dmesg` 无异常及 `rmmod` 正常卸载）。
