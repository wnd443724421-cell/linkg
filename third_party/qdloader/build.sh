#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 1 ]]; then
    printf 'Usage: %s OUTPUT_DIRECTORY\n' "$0" >&2
    exit 2
fi

component_dir=$(cd -- "$(dirname -- "$0")" && pwd)
repo_dir=$(cd -- "$component_dir/../.." && pwd)
output_dir=$(realpath -m -- "$1")
sdk_dir="${LICHEE_TOP_DIR:-/home/dawn/t113_tina5.0_v1.2}"
toolchain="${T113_TOOLCHAIN_DIR:-$sdk_dir/prebuilt/rootfsbuilt/arm/toolchain-sunxi-glibc-gcc-830/toolchain}"

export STAGING_DIR="$toolchain"
export T113_TOOLCHAIN_DIR="$toolchain"
export LC_ALL=C

cmake -S "$component_dir" -B "$output_dir" \
    -DCMAKE_TOOLCHAIN_FILE="$repo_dir/toolchains/arm.cmake" \
    -DCMAKE_BUILD_TYPE=MinSizeRel
cmake --build "$output_dir" --parallel

bytes=$(wc -c < "$output_dir/qdloader")
if (( bytes >= 1000000 )); then
    printf 'qdloader is %d bytes, expected less than 1000000\n' "$bytes" >&2
    exit 1
fi
printf 'Built %s/qdloader (%d bytes)\n' "$output_dir" "$bytes"
