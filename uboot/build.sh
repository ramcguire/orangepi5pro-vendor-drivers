#!/usr/bin/env bash
# Build Armbian's U-Boot package with our patches into $OUT_DIR (default out/).
#
#   uboot/build.sh [compile.sh parameters]
#
# Needs Linux with Docker (Armbian starts its own container); `mise run uboot` runs it in
# Armbian's builder image on any OS. $ARMBIAN_DIR overrides the checkout (work/armbian).
set -euo pipefail

ARMBIAN_URL=https://github.com/armbian/build
# renovate: datasource=github-tags depName=armbian/build
ARMBIAN_TAG=v26.11.0-trunk.140
ARMBIAN_COMMIT=fccff8066590a64dcbad9d8938abf8280b15d941

# shellcheck source=tools/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../tools/lib.sh"
armbian=${ARMBIAN_DIR:-$here/work/armbian}
deb=linux-u-boot-orangepi5pro-current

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

# armbian/build at the pinned commit, keeping local changes.
if [[ ! -d $armbian/.git ]]; then
	# Armbian's cache/ may be there already.
	for entry in "$armbian"/* "$armbian"/.[!.]*; do
		[[ ! -e $entry || ${entry##*/} == cache ]] ||
			die "$armbian is not empty and not a git checkout; remove it (mise run clean)"
	done
	mkdir -p "$armbian"
	git -C "$armbian" init -q
fi
# Armbian records origin's URL in its build info.
git -C "$armbian" remote get-url origin > /dev/null 2>&1 || git -C "$armbian" remote add origin "$ARMBIAN_URL"
git -C "$armbian" cat-file -e "$ARMBIAN_COMMIT^{commit}" 2> /dev/null ||
	git -C "$armbian" fetch -q --depth=1 origin "$ARMBIAN_COMMIT"
git -C "$armbian" checkout -q --detach "$ARMBIAN_COMMIT"
echo "armbian/build $ARMBIAN_TAG ($ARMBIAN_COMMIT) in $armbian"
rm -rf "$armbian/userpatches"
cp -R "$here/uboot/userpatches" "$armbian/userpatches"

built=$armbian/output/debs
rm -f "$built/$deb"_*.deb

(cd "$armbian" && ./compile.sh opi5 uboot "$@")

rm -f "$out"/linux-u-boot-*.deb
found=("$built/$deb"_*.deb)
[[ ${#found[@]} -eq 1 && -f ${found[0]} ]] || die "expected one $deb package in $built, found ${#found[@]}"
cp "${found[0]}" "$out/"
echo "${found[0]##*/} in $out"
