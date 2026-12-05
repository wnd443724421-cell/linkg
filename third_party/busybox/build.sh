#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 1 ]]; then
    printf 'Usage: %s OUTPUT_DIRECTORY\n' "$0" >&2
    exit 2
fi

component_dir=$(cd -- "$(dirname -- "$0")" && pwd)
output_dir=$(realpath -m -- "$1")
version=1.37.0
archive="busybox-$version.tar.bz2"
sdk_dir="${LICHEE_TOP_DIR:-/home/dawn/t113_tina5.0_v1.2}"
toolchain="${T113_TOOLCHAIN_DIR:-$sdk_dir/prebuilt/rootfsbuilt/arm/toolchain-sunxi-glibc-gcc-830/toolchain}"
cross_compile="$toolchain/bin/arm-openwrt-linux-"
linkage="${LINKG_UDHCPD_LINKAGE:-dynamic}"
config_fragment="$component_dir/config/udhcpd.config"

case "$linkage" in
    static)  static_config='CONFIG_STATIC=y' ;;
    dynamic) static_config='# CONFIG_STATIC is not set' ;;
    *) printf 'Invalid LINKG_UDHCPD_LINKAGE: %s\n' "$linkage" >&2; exit 2 ;;
esac

test -x "${cross_compile}gcc"
(cd "$component_dir/upstream" && sha256sum --check "$archive.sha256")

build_dir=$(mktemp -d "${TMPDIR:-/tmp}/linkg-udhcpd-build.XXXXXX")
trap 'rm -rf -- "$build_dir"' EXIT
tar -xjf "$component_dir/upstream/$archive" -C "$build_dir" --strip-components=1

export LC_ALL=C
shopt -s nullglob
for patch_file in "$component_dir"/patches/*.patch; do
    patch --batch --forward --fuzz=0 -d "$build_dir" -p1 < "$patch_file"
done

export STAGING_DIR="$toolchain"
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1727386260}"
make_args=(-C "$build_dir" ARCH=arm "CROSS_COMPILE=$cross_compile")
make "${make_args[@]}" allnoconfig

# Overlay the project options on BusyBox's generated minimal configuration.
cat "$config_fragment" > "$build_dir/linkg.config"
printf '%s\n' "$static_config" >> "$build_dir/linkg.config"
awk '
    FNR == NR {
        if (match($0, /CONFIG_[A-Z0-9_]+/)) assigned[substr($0, RSTART, RLENGTH)] = 1
        next
    }
    match($0, /CONFIG_[A-Z0-9_]+/) && substr($0, RSTART, RLENGTH) in assigned { next }
    { print }
' "$build_dir/linkg.config" "$build_dir/.config" > "$build_dir/merged.config"
cat "$build_dir/linkg.config" >> "$build_dir/merged.config"
mv -- "$build_dir/merged.config" "$build_dir/.config"

make "${make_args[@]}" oldconfig < /dev/null
grep -Fxq 'CONFIG_UDHCPD=y' "$build_dir/.config"
grep -Fxq "$static_config" "$build_dir/.config"
make "${make_args[@]}" EXTRA_CFLAGS="-march=armv7-a -mfloat-abi=hard -mfpu=neon-vfpv4" -j"${LINKG_BUILD_JOBS:-4}" busybox

grep -Fxq '#define NUM_APPLETS 1' "$build_dir/include/NUM_APPLETS.h"
grep -Fxq '#define SINGLE_APPLET_STR "udhcpd"' "$build_dir/include/applet_tables.h"

mkdir -p -- "$output_dir"
install -m 0755 -- "$build_dir/busybox" "$output_dir/udhcpd"
printf 'Built %s (%s)\n' "$output_dir/udhcpd" "$linkage"
