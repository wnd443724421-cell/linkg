#!/usr/bin/env bash
# LinkG T113 维护模块。只调用外部模块构建，不编译 CGI 或固件。
set -euo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
sdk=${SDK:-"$HOME/t113_tina5.0_v1.2"}
kdir=${KDIR:-"$sdk/out/kernel/build"}
cross=${CROSS_COMPILE:-"$sdk/out/toolchain/gcc-linaro-5.3.1-2016.05-x86_64_arm-linux-gnueabi/bin/arm-linux-gnueabi-"}
out="$here/../output/flashctl"

for f in Makefile Module.symvers include/generated/autoconf.h include/config/kernel.release; do
    if [[ ! -s "$kdir/$f" ]]; then
        echo "缺少内核构建文件 $kdir/$f，请将 KDIR 指向匹配的已构建内核目录" >&2
        exit 1
    fi
done
if ! command -v "${cross}gcc" >/dev/null; then
    echo "找不到 ${cross}gcc，请检查 CROSS_COMPILE" >&2
    exit 1
fi

work=$(mktemp -d /tmp/linkg-wp-build.XXXXXXXX)
trap 'rm -rf -- "$work"' EXIT
cp "$here/linkg_wp.c" "$work/"
printf '%s\n' 'obj-m := linkg_wp.o' > "$work/Kbuild"
make -C "$kdir" ARCH=arm CROSS_COMPILE="$cross" M="$work" modules

mkdir -p "$out"
install -m 0644 "$work/linkg_wp.ko" "$out/linkg_wp.ko"
printf '内核版本 %s\n' "$(cat "$kdir/include/config/kernel.release")"
sha256sum "$out/linkg_wp.ko"
