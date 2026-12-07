#!/bin/bash
# Horae温控策略自定义 源码构建/打包脚本
# 用法: bash build.sh [version]   (默认读取 horae_policy/module.prop)
# 目录约定(与源码包一致):
#   horae_policy/   KernelSU 模块目录 (打包为模块 zip)
#   chg_rust/       Rust workspace: chg_hook(libchg_hook.so) + chg_inject
set -e
cd "$(dirname "$0")"
VER="${1:-$(sed -n 's/^version=//p' horae_policy/module.prop | tr -d '\r')}"
BUILD_NATIVE="${BUILD_NATIVE:-0}"   # BUILD_NATIVE=1 时重新编译原生组件

if [ "$BUILD_NATIVE" = "1" ]; then
  # 1) Rust: 注入器 + GOT Hook 动态库 (目标 aarch64-linux-android)
  (cd chg_rust && cargo build --release)
  cp chg_rust/target/release/chg_inject   horae_policy/tools/chg_inject
  cp chg_rust/target/release/libchg_hook.so horae_policy/tools/libchg_hook.so
  # 2) C: AES-128-CBC 配置加解密工具 & ELF 驱动预检工具
  ${CC:-aarch64-linux-musl-gcc} -O2 -static -o horae_policy/tools/horae_crypt horae_policy/tools/horae_crypt.c
  ${CC:-aarch64-linux-musl-gcc} -O2 -static -o horae_policy/tools/ko_probe horae_policy/tools/ko_probe.c
fi

if [ -n "${KT:-}" ]; then
  echo "Building svooc_tune.ko with KT=$KT ..."
  make -C "$KT" M="$(pwd)/svooc_tune_src" ARCH=arm64 LLVM=1 \
      ${KBUILD_EXTRA_SYMBOLS:+KBUILD_EXTRA_SYMBOLS="$KBUILD_EXTRA_SYMBOLS"} modules
  cp -f svooc_tune_src/svooc_tune.ko horae_policy/tools/svooc_tune.ko
  chmod 0644 horae_policy/tools/svooc_tune.ko
fi

# 3) 打包模块 zip (zip 内容位于根目录, 不含 C 源码)
OUT="Horae温控策略自定义_${VER}.zip"
python3 - "$OUT" <<'EOF'
import os, sys, zipfile
out = sys.argv[1]
skip = {'tools/horae_crypt.c', 'tools/ko_probe.c'}
with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED) as z:
    for root, _, fs in os.walk('horae_policy'):
        for f in fs:
            p = os.path.join(root, f)
            rel = os.path.relpath(p, 'horae_policy')
            if rel not in skip:
                z.write(p, rel)
print('built', out)
EOF
