# OPlus FastChg Ptrace Hook (`chg_ptrace_hook`)

针对 OPPO / OnePlus / Realme 设备的**零系统目录挂载**充电曲线与 MTK 温控重定向方案。通过纯 Rust 实现的 `ptrace` 单进程注入与 ELF64 GOT 表劫持，将 `vendor.oplus.hardware.charger-*-service` 对 `/odm/firmware/fastchg/*` 的读取重定向到 `/data/oplus_lib/<文件名>`，同时支持天玑 `thermal_core` 重定向 `/vendor/etc/thermal/` 至 `/data/vendor/thermal/custom/`。

## 目录结构

- `Cargo.toml`：Rust Workspace 配置
- `chg_inject/`：ARM64 `ptrace` + `memfd_create` + `android_dlopen_ext` 单进程注入器源码
- `chg_hook/`：`libchg_hook.so` ELF64 GOT Hook 动态库源码（拦截 `open`、`__open_2`、`openat`、`fopen`、`access`、`stat`、`std::basic_filebuf::open`）
- `../horae_policy/`：KernelSU / SukiSU / Magisk / APatch 模块目录（详见仓库根目录 [README.md](../README.md) 与 [源码说明.md](../源码说明.md)）

## 编译与打包

推荐使用仓库根目录的统一构建脚本：

```bash
BUILD_NATIVE=1 bash ../build.sh
```

或手动编译并复制产物到模块目录：

```bash
cargo build --release --target aarch64-linux-android
cp target/aarch64-linux-android/release/chg_inject ../horae_policy/tools/chg_inject
cp target/aarch64-linux-android/release/libchg_hook.so ../horae_policy/tools/libchg_hook.so
```
