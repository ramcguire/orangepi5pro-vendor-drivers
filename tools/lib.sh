# shellcheck shell=bash disable=SC2034 # The variables are for the scripts that source it.
# Sourced by build.sh and tools/: the repository's paths and pins, and shared helpers.
#
# ARMBIAN_DIR and OUT_DIR override the Armbian checkout (work/armbian) and out/.

here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
conf=$here/userpatches/config-opi5.conf
armbian=${ARMBIAN_DIR:-$here/work/armbian}
out=${OUT_DIR:-$here/out}

armbian_url=$(sed -n 's/^ARMBIAN_URL=//p' "$here/build.sh")
armbian_tag=$(sed -n 's/^ARMBIAN_TAG=//p' "$here/build.sh")
armbian_commit=$(sed -n 's/^ARMBIAN_COMMIT=//p' "$here/build.sh")
armbian_board=$(sed -n 's/^declare -g BOARD=//p' "$conf")
branch=$(sed -n 's/^declare -g BRANCH=//p' "$conf")
family=rockchip64
board_dt=rk3588s-orangepi-5-pro
# The DKMS packages; each one's module is its name with _.
packages=(rk-vcodec rga3 rknpu)
# The test kernel (tools/kunit.sh): mainline, on the line Armbian's current builds.
# renovate: datasource=git-tags depName=linux packageName=https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git
test_kernel=v6.18.67
cross=
[[ $(uname -m) == aarch64 ]] || cross=aarch64-linux-gnu-

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

die() {
	echo "${0##*/}: $*" >&2
	exit 1
}

# As root (in a container), give files back to the repository's owner.
give_back() {
	[[ $EUID -ne 0 ]] || chown -R --reference="$here" "$@"
}

# Check out armbian/build at build.sh's commit in $armbian, keeping local changes.
armbian_checkout() {
	local entry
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
	git -C "$armbian" remote get-url origin > /dev/null 2>&1 || git -C "$armbian" remote add origin "$armbian_url"
	git -C "$armbian" cat-file -e "$armbian_commit^{commit}" 2> /dev/null ||
		git -C "$armbian" fetch -q --depth=1 origin "$armbian_commit"
	git -C "$armbian" checkout -q --detach "$armbian_commit"
	echo "armbian/build $armbian_tag ($armbian_commit) in $armbian"
}

# userpatches/ into Armbian's checkout.
armbian_userpatches() {
	rm -rf "$armbian/userpatches"
	cp -R "$here/userpatches" "$armbian/userpatches"
}

# test_kernel_src <dir>: the test kernel's source in dir, downloaded if missing; prints its path.
test_kernel_src() {
	local dir=$1 ver=${test_kernel#v}
	if [[ ! -f $dir/linux-$ver/Makefile ]]; then
		mkdir -p "$dir"
		rm -rf "$dir"/linux-*
		echo "downloading linux-$ver" >&2
		curl -fsSL --retry 5 --retry-all-errors "https://cdn.kernel.org/pub/linux/kernel/v${ver%%.*}.x/linux-$ver.tar.xz" |
			tar -xJ -C "$dir"
	fi
	echo "$dir/linux-$ver"
}
