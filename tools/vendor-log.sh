#!/usr/bin/env bash
# List Rockchip's commits to our MPP and RGA files since $reviewed, oldest first (mise run
# vendor-log). Pick the ones this chip needs by hand, each as its own commit with Rockchip's
# author and "(cherry picked from commit <hash> of rockchip-linux/kernel)", then move
# $reviewed. Check Armbian's linux-rockchip for a revert first.
#
# The RK3588 has VDPU381 decoders, VEPU580 encoders, two RGA3 cores (raster, AFBC 16x16, tile
# 8x8; slave mode only) and one RGA2E, not an RGA2-Pro (raster only; master mode only).
set -euo pipefail

# On develop-6.1. The drivers were imported at b4ef083dc0c3608e744deabb43dc6b781aadbe6e.
reviewed=77168c8d5ab82399f65a80e9f807b50ba37cf483

# shellcheck source=tools/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

url=https://github.com/rockchip-linux/kernel
branch=develop-6.1
# Each package's directory there; its include/uapi/ keeps its path.
declare -A dirs=([rk-vcodec]=drivers/video/rockchip/mpp [rga3]=drivers/video/rockchip/rga3)

kernel=$tmp/kernel
git init -q --bare "$kernel"
git -C "$kernel" remote add origin "$url"
git -C "$kernel" fetch -q --filter=blob:none --depth=1 origin "$reviewed"
# From 90 days before it, as the commit dates are out of order.
since=$(($(git -C "$kernel" log -1 --format=%at "$reviewed") - 90 * 86400))
git -C "$kernel" fetch -q --filter=blob:none --shallow-since="$since" origin "$branch"
git -C "$kernel" merge-base --is-ancestor "$reviewed" FETCH_HEAD || die "$reviewed isn't in $branch"

paths=()
for pkg in "${!dirs[@]}"; do
	while read -r f; do
		case $f in
		include/uapi/*) paths+=("$f") ;;
		*) paths+=("${dirs[$pkg]}/$f") ;;
		esac
	done < <(cd "$here/drivers/$pkg" && find . -name '*.[ch]' -printf '%P\n')
done
git -C "$kernel" log --reverse --no-merges --abbrev=12 --format="%h %as %s%n  $url/commit/%H" \
	"$reviewed..FETCH_HEAD" -- "${paths[@]}" > "$tmp/log"
echo "$(grep -c '^  ' "$tmp/log" || true) commits to our files from ${reviewed:0:12} to $branch at $(git -C "$kernel" rev-parse FETCH_HEAD):"
cat "$tmp/log"
