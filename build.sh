#!/usr/bin/env bash
# shellcheck disable=SC2034 # ARMBIAN_*: read by tools/lib.sh.
# Build the opi5 kernel and U-Boot packages with Armbian into $OUT_DIR (default out/).
#
#   ./build.sh [compile.sh parameters]
#
# Needs Linux with Docker (Armbian starts its own container); `mise run build` runs it in
# Armbian's builder image on any OS.
set -euo pipefail

ARMBIAN_URL=https://github.com/armbian/build
# renovate: datasource=github-tags depName=armbian/build
ARMBIAN_TAG=v26.11.0-trunk.151
ARMBIAN_COMMIT=8a693725d829a2132717c78c57ee3d90c1141cc9

# shellcheck source=tools/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/tools/lib.sh"
debs=(
	"linux-image-$branch-$family"
	"linux-dtb-$branch-$family"
	"linux-headers-$branch-$family"
	"linux-u-boot-$armbian_board-$branch"
)

# Logs to out/, where they outlive the container: ours, and Armbian's logs and summaries.
mkdir -p "$out"
rm -f "$out/build.log" "$out/build-armbian.log" "$out/build-summary.md"
exec > >(tee "$out/build.log") 2>&1
tee_pid=$!
touch "$tmp/stamp"
finish() {
	local f
	for f in "$armbian"/output/logs/*; do
		[[ -f $f && $f -nt $tmp/stamp ]] || continue
		case $f in
		*/log-*.log) cat "$f" >> "$out/build-armbian.log" ;;
		*/summary-*.md) cat "$f" >> "$out/build-summary.md" ;;
		esac
	done
	rm -rf "$tmp"
	give_back "$out"
	exec >&- 2>&-
	wait "$tee_pid" || true
}
trap finish EXIT

armbian_checkout
armbian_userpatches

built=$armbian/output/debs
for deb in "${debs[@]}"; do
	rm -f "$built/$deb"_*.deb
done

(cd "$armbian" && ./compile.sh opi5 kernel "$@")
(cd "$armbian" && ./compile.sh opi5 uboot "$@")

rm -f "$out"/linux-*.deb "$out/SHA256SUMS"
for deb in "${debs[@]}"; do
	found=("$built/$deb"_*.deb)
	[[ ${#found[@]} -eq 1 && -f ${found[0]} ]] || die "expected one $deb package in $built, found ${#found[@]}"
	cp "${found[0]}" "$out/"
done
(cd "$out" && sha256sum linux-*.deb > SHA256SUMS)
cat "$out/SHA256SUMS"
