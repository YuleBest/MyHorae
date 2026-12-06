# Horae温控策略自定义 更新日志

## v3.0
- 跨内核通用 `svooc_tune.ko`（支持 5.15 / 6.1 / 6.6 / 6.12 全 3 代 KMI 及 4K/16K 页大小自动匹配）
- 修复高通 6.12 内核 `sched_walt:vote` 符号冲突，优先挂载 `oplus_chg_v2:vote`
- 轻量液态玻璃 WebUI，支持自定义壁纸、莫奈取色、延迟部署充电开关、系统设置新增 CPULimit 开关
- 接入 KernelSU / Magisk / APatch 在线更新（`updateJson`）
