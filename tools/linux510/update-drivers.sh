#!/usr/bin/env bash
set -euo pipefail

usage() {
    printf '%s\n' 'Usage: bash tools/linux510/update-drivers.sh BUILD_NAME [USER@HOST]'
    printf '%s\n' 'Install matching modules while Debian is running. The default SSH destination is e850@192.168.7.1.'
}

die() {
    printf '%s\n' "$*" >&2
    exit 1
}

case ${1:-} in
    -h|--help) usage; exit 0 ;;
esac
if [[ $# -lt 1 || $# -gt 2 || ! $1 =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]]; then
    usage >&2
    exit 2
fi

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
build_name=$1
board=${2:-e850@192.168.7.1}
output="$repo/out/$build_name"
archive="$output/modules.tar.gz"
release_file="$output/kernel.release"

[[ -d $output ]] ||
    die "Build directory does not exist: $output. Run bash tools/linux510/build-images.sh $build_name first."
[[ -f $release_file && -r $release_file && -s $release_file ]] ||
    die "Missing or unreadable kernel version file: $release_file."
[[ -f $archive && -r $archive && -s $archive ]] ||
    die "Missing or unreadable driver archive: $archive. Run bash tools/linux510/build-images.sh $build_name."

release=$(cat "$release_file")
[[ $release =~ ^[A-Za-z0-9][A-Za-z0-9._+-]*$ ]] || die "Invalid kernel version in $release_file."
tar -tzf "$archive" "$release/modules.order" >/dev/null ||
    die "The driver archive needs a modules.order file for $release. Rebuild $build_name."
checksum=$(sha256sum < "$archive")
checksum=${checksum%% *}

ssh_options=(-o ConnectTimeout=8)
printf 'Installing modules for %s on %s\n' "$release" "$board"
remote_archive=$(ssh "${ssh_options[@]}" -- "$board" 'mktemp /tmp/e850-modules.XXXXXX') ||
    die "Could not prepare the upload on $board. Check that Debian is running and SSH works."
[[ $remote_archive =~ ^/tmp/e850-modules\.[A-Za-z0-9]+$ ]] ||
    die "The board returned an unexpected temporary path."

cleanup_upload() {
    ssh "${ssh_options[@]}" -- "$board" "rm -f -- '$remote_archive'" >/dev/null 2>&1 || true
}
trap cleanup_upload EXIT

scp "${ssh_options[@]}" -- "$archive" "$board:$remote_archive"

# Index the modules in a temporary tree before publishing them to Debian.
remote_install=$(cat <<'INSTALL'
set -eu
archive=$1
release=$2
checksum=$3
target="/lib/modules/$release"
receipt="$target/.e850-archive-sha256"

if [ -e "$target" ] || [ -L "$target" ]; then
    if [ -r "$receipt" ] && [ "$(cat "$receipt")" = "$checksum" ]; then
        printf "Modules for %s are already installed.\n" "$release"
        exit 0
    fi
    printf "A module directory already exists for %s. Use a new build name for a different build.\n" "$release" >&2
    exit 1
fi

printf "%s  %s\n" "$checksum" "$archive" | sha256sum -c - >/dev/null
stage=$(mktemp -d /lib/modules/.e850-stage.XXXXXX)
trap "rm -rf -- \"$stage\"" EXIT
mkdir -p "$stage/lib/modules"
tar --no-same-owner -xzf "$archive" -C "$stage/lib/modules"
depmod -b "$stage" -a "$release"
printf "%s\n" "$checksum" > "$stage/lib/modules/$release/.e850-archive-sha256"
mv -T -- "$stage/lib/modules/$release" "$target"
printf "Installed modules in %s\n" "$target"
INSTALL
)
ssh -t "${ssh_options[@]}" -- "$board" \
    "sudo sh -c '$remote_install' sh '$remote_archive' '$release' '$checksum'"
