#!/usr/bin/env bash
# UPDATE `source_dir` before running the shell.
#
# Complie and Package the Images:
# 	cd /path/to/e85096-dvs-bringup
# 	bash ./tools/linux510/build-images.sh <build_name>
# 
# Updating only Kernel:
# 	cd /path/to/e85096-dvs-bringup
# 	bash ./tools/
set -euo pipefail

usage() {
    printf '%s\n' 'Usage: bash tools/linux510/build-images.sh BUILD_NAME [--boot-only]'
    printf '%s\n' 'Build the vendor 5.10 kernel, boot.img, and matching Debian 12 images.'
    printf '%s\n' 'With --boot-only, build boot.img and a module archive for an existing Debian installation.'
    printf '%s\n' 'Find the outputs under out/BUILD_NAME.'
}

if [[ ${1:-} == --help || ${1:-} == -h ]]; then
    usage
    exit 0
fi

build_name=${1:-}
mode=${2:-}
if [[ $# -lt 1 || $# -gt 2 || ! $build_name =~ ^[[:alnum:]][[:alnum:]._-]*$ ||
      ( -n $mode && $mode != --boot-only ) ]]; then
    usage >&2
    exit 2
fi

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
source_dir="$HOME/projects/e850-kernel-5.10"
clang_bin="$repo/out/clang-r450784e/bin"
base_config="$repo/out/kernel-build/.config"
output="$repo/out/$build_name"
build="$output/build"

if [[ ! -f $source_dir/Makefile || ! -x $clang_bin/clang || ! -f $base_config ]]; then
    printf '%s\n' 'The build requires the kernel source, Android Clang, and the original kernel configuration.' >&2
    printf 'Expected paths\n  %s\n  %s\n  %s\n' "$source_dir" "$clang_bin/clang" "$base_config" >&2
    exit 1
fi

mkdir -p "$build"
if [[ ! -f $build/.config ]]; then
    cp "$base_config" "$build/.config"
fi

export PATH="$clang_bin:$PATH"
kernel_make=(
    -C "$source_dir" O="$build"
    ARCH=arm64 LLVM=1 LLVM_IAS=1 CROSS_COMPILE=aarch64-linux-gnu-
    TARGET_SOC=s5e3830 KCFLAGS=-D__ANDROID_COMMON_KERNEL__ PYTHON=python3
    "LOCALVERSION=-$build_name"
)

make "${kernel_make[@]}" olddefconfig
make "${kernel_make[@]}" -j10 Image modules dtbs

usb_module="$build/ext-e850-vbus"
mkdir -p "$usb_module"
cp "$repo/modules/e850-vbus/Kbuild" "$repo/modules/e850-vbus/e850-vbus.c" "$usb_module/"
make "${kernel_make[@]}" M="$usb_module" modules

release=$(cat "$build/include/config/kernel.release")
printf '%s\n' "$release" > "$output/kernel.release"

# Stage a complete module directory for installing the update in an existing Debian system.
stage=$(mktemp -d "$output/.modules.XXXXXX")
trap 'rm -rf -- "$stage"' EXIT
make "${kernel_make[@]}" INSTALL_MOD_PATH="$stage" INSTALL_MOD_STRIP=1 modules_install
mkdir -p "$stage/lib/modules/$release/extra"
llvm-strip --strip-debug -o "$stage/lib/modules/$release/extra/e850-vbus.ko" "$usb_module/e850-vbus.ko"
tar -czf "$output/modules.tar.gz" -C "$stage/lib/modules" \
    --exclude="$release/build" --exclude="$release/source" "$release"

sudo docker run --rm --platform linux/arm64 \
    -v "$build:/o:ro" -v "$repo/tools/linux510:/t:ro" -v "$output:/out" \
    ubuntu:22.04 sh /t/build-bootimg.sh root=PARTLABEL=userdata

if [[ $mode != --boot-only ]]; then
    sudo docker run --rm --privileged --platform linux/arm64 \
        -v "$build:/o:ro" -v "$repo/tools/linux510:/t:ro" -v "$output:/out" \
        ubuntu:22.04 sh /t/build-rootfs.sh
    python3 "$repo/tools/linux510/resparse.py" "$output/rootfs.simg" "$output/rootfs-split.simg"
fi

printf 'Built kernel %s\nOutputs are in %s\n' "$release" "$output"
