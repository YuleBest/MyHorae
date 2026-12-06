## v3.1

- **修复 Android 16 `6.12` 内核加载触发 kCFI 重启的问题**：构建全部 `6.12*`（4K/16K 及 3 代 KMI）`.ko` 时显式开启 `CONFIG_CFI_ICALL_NORMALIZE_INTEGERS=y`，与官方 Rust 启用的 6.12 GKI kCFI ABI 完全对齐
- **覆盖全部 3 代 `android16-6.12` GKI KMI**（`2025-09` / `2025-12~2026-09` / `2026-12+`）× 4K/16K 页大小，自动轮询匹配加载
- **修复高通 `6.12` 符号冲突**：`svooc_tune` 优先挂载 `oplus_chg_v2:vote`，避免误挂调度器 `sched_walt:vote`
- **优化充电「调参提示」**：补充双温控表高温降级策略、壳温/电池温度区别及 `cool_down` / 投票源快速排查指引
- **构建产物优化**：单层可直刷 KernelSU / Magisk / APatch 模块 zip，支持在线更新（`updateJson`）
