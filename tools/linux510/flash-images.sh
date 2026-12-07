#!/usr/bin/env bash
set -euo pipefail

usage() {
    printf '%s\n' 'Usage: bash tools/linux510/flash-images.sh BUILD_NAME [--full]'
    printf '%s\n' 'With the board in LK fastboot, flash boot.img and reboot.'
    printf '%s\n' 'Use --full to also replace Debian and its data in userdata.'
    printf '%s\n' 'Enter fastboot from the board root shell with /usr/local/sbin/to-fastboot.'
}

die() {
    printf '%s\n' "$*" >&2
    exit 1
}

case ${1:-} in
    -h|--help) usage; exit 0 ;;
esac
if [[ $# -lt 1 || $# -gt 2 || ! $1 =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ||
      ( $# -eq 2 && $2 != --full ) ]]; then
    usage >&2
    exit 2
fi

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
build_name=$1
mode=${2:-}
output="$repo/out/$build_name"
boot_image="$output/boot.img"
rootfs_image="$output/rootfs-split.simg"
release_file="$output/kernel.release"
fbmini="$repo/out/fbmini"

[[ -d $output ]] ||
    die "Build directory does not exist: $output. Run bash tools/linux510/build-images.sh $build_name first."
[[ -f $release_file && -r $release_file && -s $release_file ]] ||
    die "Missing or unreadable kernel version file: $release_file."
[[ -x $fbmini ]] || die "The fastboot helper is missing or not executable: $fbmini."

images=("$boot_image")
if [[ $mode == --full ]]; then
    images+=("$rootfs_image")
fi
for image in "${images[@]}"; do
    [[ -f $image && -r $image && -s $image ]] || die "Missing or unreadable image: $image."
done
[[ ! $boot_image -ot $release_file ]] || die "boot.img predates kernel.release. Rebuild $build_name."
if [[ $mode == --full && $rootfs_image -ot $boot_image ]]; then
    die "rootfs-split.simg predates boot.img. Run build-images.sh $build_name without --boot-only."
fi

boot_size=$(wc -c < "$boot_image")
(( boot_size <= 104857600 )) || die "boot.img is too large for the E850-96's 100 MiB boot partition."

fastboot_output=$(sudo fastboot devices)
mapfile -t devices < <(awk '$2 == "fastboot" || ($2 == "Android" && $3 == "Fastboot") {print $1}' <<< "$fastboot_output")
(( ${#devices[@]} == 1 )) ||
    die "Found ${#devices[@]} fastboot devices. Connect just the E850-96 in LK fastboot and try again."

reply=$(sudo "$fbmini" getvar max-download-size)
limit=$(awk '/^< OKAY/ {sub(/^< OKAY[[:space:]]*/, ""); sub(/[[:space:]]*$/, ""); print; exit}' <<< "$reply")
if [[ $limit =~ ^0[xX][0-9a-fA-F]{1,8}$ ]]; then
    download_limit=$((limit))
elif [[ $limit =~ ^[0-9]{1,10}$ ]]; then
    download_limit=$((10#$limit))
else
    die "Could not read LK's download limit. Fastboot replied: $reply"
fi
for image in "${images[@]}"; do
    image_size=$(wc -c < "$image")
    (( image_size <= download_limit )) || die "$image exceeds LK's $download_limit byte download limit."
done

printf 'Fastboot device %s\nKernel %s\n' "${devices[0]}" "$(cat "$release_file")"
if [[ $mode == --full ]]; then
    printf '%s\n' 'This replaces the Debian filesystem and erases its data in userdata.'
    read -r -p 'Type erase to continue: ' confirmation || exit 1
    [[ $confirmation == erase ]] || die 'Flashing cancelled.'
    sudo "$fbmini" flash userdata "$rootfs_image"
fi
sudo "$fbmini" flash boot "$boot_image"
sudo "$fbmini" reboot
