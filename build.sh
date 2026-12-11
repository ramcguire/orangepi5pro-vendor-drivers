#!/usr/bin/env bash
# shellcheck disable=SC2034 # ARMBIAN_*: read by tools/lib.sh.
# Build Armbian's U-Boot package with our patches into $OUT_DIR (default out/).
#
#   ./build.sh [compile.sh parameters]
#
# Needs Linux with Docker (Armbian starts its own container); `mise run build` runs it in
# Armbian's builder image on any OS.
set -euo pipefail

ARMBIAN_URL=https://github.com/armbian/build
# renovate: datasource=github-tags depName=armbian/build
ARMBIAN_TAG=v26.11.0-trunk.140
ARMBIAN_COMMIT=fccff8066590a64dcbad9d8938abf8280b15d941

# shellcheck source=tools/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/tools/lib.sh"
deb=linux-u-boot-$armbian_board-$branch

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
rm -f "$built/$deb"_*.deb

(cd "$armbian" && ./compile.sh opi5 uboot "$@")

rm -f "$out"/linux-u-boot-*.deb
found=("$built/$deb"_*.deb)
[[ ${#found[@]} -eq 1 && -f ${found[0]} ]] || die "expected one $deb package in $built, found ${#found[@]}"
cp "${found[0]}" "$out/"
echo "${found[0]##*/} in $out"
