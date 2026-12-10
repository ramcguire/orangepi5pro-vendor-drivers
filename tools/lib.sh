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
kernel=$(sed -n 's/^declare -g KERNELBRANCH=tag:v//p' "$conf")
kernel_minor=
if [[ $kernel =~ ^[0-9]+\.[0-9]+ ]]; then kernel_minor=${BASH_REMATCH[0]}; fi
family=rockchip64
patchdir=$here/userpatches/kernel/archive/$family-$kernel_minor
board_dt=rk3588s-orangepi-5-pro
# The DKMS packages; each one's module is its name with _.
packages=(rk-vcodec rga3 rknpu)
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
		# cache/ may be there already: CI restores ccache into it.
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

# Where each package in drivers/ goes in a kernel tree; its include/uapi/ goes to the tree's.
declare -A tree_dirs=(
	[rk-vcodec]=drivers/media/platform/rockchip/mpp
	[rga3]=drivers/media/platform/rockchip/rga/rga3
	[rknpu]=drivers/rknpu
)
# The patch that adds drivers/ to the kernel, in the userpatches/ Armbian gets.
drivers_patch=zz-opi5-1000-add-the-vendor-drivers.patch

# drivers_to_tree <tree>: drivers/ into a kernel tree, replacing what's there.
drivers_to_tree() {
	local tree=$1 pkg dir
	for pkg in "${packages[@]}"; do
		dir=$tree/${tree_dirs[$pkg]}
		rm -rf "$dir"
		mkdir -p "$dir"
		cp -R "$here/drivers/$pkg/." "$dir/"
		[[ -d $dir/include/uapi ]] || continue
		mkdir -p "$tree/include/uapi"
		cp -R "$dir/include/uapi/." "$tree/include/uapi/"
		rm -r "$dir/include/uapi"
		rmdir --ignore-fail-on-non-empty "$dir/include"
	done
}

# userpatches_to <dir>: userpatches/ as Armbian takes it, with drivers/ as one patch first.
userpatches_to() {
	local dst=$1 t=$tmp/drivers-tree
	local -a id=(-c user.name=opi5 -c user.email=noreply@example.invalid)
	rm -rf "$dst" "$t"
	cp -R "$here/userpatches" "$dst"
	git init -q "$t"
	drivers_to_tree "$t"
	# Not executable, as drivers/ reads on a Windows bind mount.
	find "$t" -path "$t/.git" -prune -o -type f -exec chmod 644 {} +
	git -C "$t" add -A
	# A fixed date, so the patch, and Armbian's hash of it, change only with drivers/.
	GIT_AUTHOR_DATE='2026-08-08T00:00:00Z' GIT_COMMITTER_DATE='2026-08-08T00:00:00Z' \
		git -C "$t" "${id[@]}" commit -q -m "Add the vendor drivers" \
		-m "Generated from drivers/ by tools/lib.sh."
	git -C "$t" format-patch -q --root --stdout --zero-commit --no-signature --abbrev=12 HEAD \
		> "$dst/kernel/archive/${patchdir##*/}/$drivers_patch"
}

armbian_userpatches() {
	userpatches_to "$armbian/userpatches"
}

# The git dir of Armbian's kernel worktree: cache/git-bare/kernel, or shallow-kernel-<x.y>
# with KERNEL_GIT=shallow (CI). Without a worktree (CI caches only the repositories), the one
# with refs/opi5/patched.
kernel_git() {
	# Armbian's LINUXSOURCEDIR: <major.minor>__<family>__<arch>.
	local worktree=$armbian/cache/sources/linux-kernel-worktree/${kernel_minor}__${family}__arm64 repo
	if [[ -e $worktree/.git ]]; then
		git -C "$worktree" rev-parse --path-format=absolute --git-common-dir
		return
	fi
	for repo in "$armbian/cache/git-bare/kernel" "$armbian/cache/git-bare/shallow-kernel-$kernel_minor"; do
		if [[ -d $repo/.git ]] && git -C "$repo" rev-parse -q --verify refs/opi5/patched > /dev/null; then
			echo "$repo/.git"
			return
		fi
	done
	echo "no Armbian kernel worktree at $worktree, nor a patched kernel git in $armbian/cache/git-bare" >&2
	return 1
}

# fetch_local <tree> <git dir> <ref> <depth>. The other end of a local fetch drops the
# GIT_CONFIG_* safe.directory setting, so it gets its own.
fetch_local() {
	git -C "$1" fetch -q --depth="$4" --upload-pack="git -c safe.directory=* upload-pack" "file://$2" "$3"
}
