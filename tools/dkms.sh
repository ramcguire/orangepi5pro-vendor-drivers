#!/usr/bin/env bash
# The drivers-only DKMS package:
#
#   tools/dkms.sh src [out] [--against tree]      # out defaults to out/src
#   tools/dkms.sh version
#   tools/dkms.sh check [package[=version] ...]   # default: linux-headers-current-rockchip64
#
# src: the drivers' sources from our patches alone, applied to an empty tree (the Makefile
# runs it on the board, so git and bash only). --against fails unless a patched tree gives
# the same files and dkms/rknpu/governor.h is still the tree's.
# Each module carries $VERSION (default: version) as opi5_version. RGA_DEBUG_FS=1 keeps
# RGA's debugfs.
#
# version: v6.18.63-1 gives 6.18.63.1, then +<n>.g<commit>[.dirty]; untagged 0+g<commit>,
# without git 0. $GIT_DESCRIBE stands in for git describe.
#
# check: on a throwaway arm64 system, install Armbian's headers from $ARMBIAN_APT (default
# apt.armbian.com) and the package, build it for each kernel, apply the overlays to the
# matching linux-dtb's DTB, then remove it.
set -euo pipefail
# shellcheck source=tools/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"
name=orangepi5pro-vendor-drivers

usage() {
	sed -n '2,6p' "$0" >&2
	exit 2
}

# <package> <tree path> [path in the package]; a directory's contents go to the top.
files=(
	"rk-vcodec drivers/media/platform/rockchip/mpp"
	"rk-vcodec include/uapi/linux/rk-mpp.h include/uapi/linux/rk-mpp.h"
	"rga3 drivers/media/platform/rockchip/rga/rga3"
	"rknpu drivers/rknpu"
)

# sources <tree> <dst>: the packages from a patched tree, plus ours from dkms/.
sources() {
	local tree=$1 dst=$2 entry pkg path to dir
	rm -rf "$dst"
	for entry in "${files[@]}"; do
		read -r pkg path to <<< "$entry"
		if [[ -n $to ]]; then
			mkdir -p "$(dirname "$dst/$pkg/$to")"
			cp "$tree/$path" "$dst/$pkg/$to"
		else
			mkdir -p "$dst/$pkg"
			cp -R "$tree/$path/." "$dst/$pkg"
		fi
	done
	# Our copies of the kernel's governor headers: headers packages don't ship drivers/.
	install -m 644 "$here/dkms/rknpu/governor.h" "$here/dkms/rknpu/devfreq-governor.h" "$dst/rknpu/src/include/compat/linux/"
	for dir in "$dst"/*/; do
		rm -f "$dir/Kconfig" "$dir"/*_kunit.c
		pkg=$(basename "$dir")
		[[ -f $here/dkms/$pkg/Kbuild ]] || continue
		# Ours includes the driver's, as Makefile.
		[[ -f $dir/Makefile ]] || mv "$dir/Kbuild" "$dir/Makefile"
		install -m 644 "$here/dkms/$pkg/Kbuild" "$here/dkms/opi5_version.c" "$dir"
		echo "#define OPI5_VERSION \"$pkg_version\"" > "$dir/opi5_version.h"
		if [[ $pkg == rga3 && ${RGA_DEBUG_FS:-} == 1 ]]; then
			echo "CONFIG_ROCKCHIP_RGA_DEBUG_FS := y" > "$dir/debugfs.mk"
		fi
	done
}

src() {
	local dst=$out/src against='' entry pkg path to p
	local -a includes=()
	while [[ $# -gt 0 ]]; do
		case $1 in
		--against) against=${2:?tree}; shift 2 ;;
		*) dst=$1; shift ;;
		esac
	done
	[[ -d $patchdir ]] || die "no $patchdir for kernel $kernel"
	# Stamped into each module by opi5_version.c.
	pkg_version=${VERSION:-$(version)}

	for entry in "${files[@]}"; do
		read -r pkg path to <<< "$entry"
		# A file, or a directory's files (* crosses /).
		if [[ -n $to ]]; then includes+=("--include=$path"); else includes+=("--include=$path/*"); fi
	done
	# Outside any repository, so paths are the tree's.
	mkdir "$tmp/tree"
	for p in "$patchdir"/zz-opi5-*.patch; do
		git -C "$tmp/tree" apply --whitespace=nowarn "${includes[@]}" "$p" || die "${p##*/} doesn't apply"
	done
	sources "$tmp/tree" "$dst"

	if [[ -n $against ]]; then
		sources "$against" "$tmp/against"
		diff -r "$tmp/against" "$dst" || die "the patches alone differ from $against"
		# Our copy, which sources() puts on both sides, against the kernel's.
		diff "$against/drivers/devfreq/governor.h" "$here/dkms/rknpu/governor.h" ||
			die "dkms/rknpu/governor.h differs from $against's; copy it"
		echo "dkms: the patches alone match $against"
	fi
	give_back "$dst"
	echo "$(cd "$dst" && echo *) in $dst"
}

version() {
	local describe re version commit
	local -a extra=()
	describe=${GIT_DESCRIBE:-$(git -C "$here" -c safe.directory="$here" describe --tags --match 'v*' --dirty 2> /dev/null || true)}
	re='^v([0-9.]+)-([0-9]+)(-([0-9]+)-g([0-9a-f]+))?(-dirty)?$'
	if [[ $describe =~ $re ]]; then
		version=${BASH_REMATCH[1]}.${BASH_REMATCH[2]}
		[[ -z ${BASH_REMATCH[3]} ]] || extra+=("${BASH_REMATCH[4]}" "g${BASH_REMATCH[5]}")
		[[ -z ${BASH_REMATCH[6]} ]] || extra+=(dirty)
		if [[ ${#extra[@]} -gt 0 ]]; then
			version+=+$(IFS=.; echo "${extra[*]}")
		fi
	elif commit=$(git -C "$here" -c safe.directory="$here" rev-parse --short=12 HEAD 2> /dev/null); then
		version=0+g$commit
	else
		version=0
	fi
	echo "$version"
}

# merged_nodes <dtb>: each node of tools/merged-dt.txt that differs, and fails on one.
merged_nodes() {
	local dtb=$1 path want got st bad=0
	while read -r path want; do
		[[ -n $path && $path != \#* && $path != lands ]] || continue
		if got=$(fdtget -t s "$dtb" "$path" compatible 2> /dev/null); then
			st=$(fdtget -t s "$dtb" "$path" status 2> /dev/null) || st=okay
			got="$st $got"
		else
			got="no node"
		fi
		[[ $got == "$want" ]] || { bad=1; echo "  $path: $got, not $want"; }
	done < "$here/tools/merged-dt.txt"
	return "$bad"
}

# builtins <kernel>: each module dkms/modprobe.conf blacklists that the kernel builds in,
# where a blacklist does nothing, or that no Makefile in its headers builds; fails on one.
builtins() {
	local src=/usr/src/linux-headers-$1 m re sym bad=0
	while read -r m; do
		re="^obj-\\\$\((CONFIG_[A-Z0-9_]+)\)[[:space:]]*[:+]?=[[:space:]]*${m//_/[-_]}\.o"
		sym=$(grep -rhE --include=Makefile "$re" "$src/drivers" | sed -E "s/$re.*/\1/" | head -1)
		if [[ -z $sym ]]; then
			bad=1
			echo "  $m: no Makefile builds it"
		elif grep -qx "$sym=y" "$src/.config"; then
			bad=1
			echo "  $m: built in ($sym=y), so the blacklist does nothing"
		fi
	done < <(sed -n 's/^blacklist //p' "$here/dkms/modprobe.conf")
	return "$bad"
}

# landings <dtb> <dtbo>...: each overlay node at a path the DTB already has, which
# fdtoverlay merges into that node, unless tools/merged-dt.txt lists it; fails on one.
landings() {
	local dtb=$1 o f t l c path bad=0
	local -a allowed
	shift
	mapfile -t allowed < <(sed -n 's/^lands //p' "$here/tools/merged-dt.txt")
	for o; do
		for f in $(fdtget -l "$o" /); do
			[[ $f == fragment@* ]] || continue
			# A label's target is in __fixups__.
			if ! t=$(fdtget -t s "$o" "/$f" target-path 2> /dev/null); then
				t=
				for l in $(fdtget -p "$o" /__fixups__); do
					if [[ " $(fdtget -t s "$o" /__fixups__ "$l") " == *" /$f:target:0 "* ]]; then
						t=$(fdtget -t s "$dtb" /__symbols__ "$l")
						break
					fi
				done
			fi
			for c in $(fdtget -l "$o" "/$f/__overlay__"); do
				path=${t%/}/$c
				if fdtget -p "$dtb" "$path" > /dev/null 2>&1 && [[ " ${allowed[*]} " != *" $path "* ]]; then
					bad=1
					echo "  $path: ${o##*/} lands on the DTB's node"
				fi
			done
		done
	done
	return "$bad"
}

check() {
	local repo=${ARMBIAN_APT:-https://apt.armbian.com} suite=${ARMBIAN_SUITE:-trixie}
	local check=$out/dkms-check status=0 spec pkg ver kernel deb dtb logs make_log ours v overlays ok
	local -a specs=("$@") pkgs=() kernels=() dtbs=()
	[[ ${#specs[@]} -gt 0 ]] || specs=("linux-headers-$branch-$family")
	[[ $(uname -m) == aarch64 ]] || die "needs arm64 (mise run dkms-check)"

	export DEBIAN_FRONTEND=noninteractive
	apt-get update -qq
	# The headers' postinst needs the compiler and pahole; dtc for the overlays, git for make deb.
	apt-get install -y -qq --no-install-recommends ca-certificates curl dkms gcc make bc \
		bison flex libssl-dev libelf-dev python3 kmod dwarves device-tree-compiler git > /dev/null
	mkdir -p /etc/apt/keyrings "$check"
	# Beta is signed with the same key.
	curl -fsSL --retry 5 --retry-all-errors -o /etc/apt/keyrings/armbian.asc https://apt.armbian.com/armbian.key
	cat > /etc/apt/sources.list.d/armbian.sources << EOF
Types: deb
URIs: $repo
Suites: $suite
Components: main
Signed-By: /etc/apt/keyrings/armbian.asc
EOF
	apt-get update -qq
	for spec in "${specs[@]}"; do pkgs+=("${spec%%=*}"); done
	apt-get install -y -qq --no-install-recommends "${specs[@]}" > "$check/headers.log" 2>&1 ||
		{ cat "$check/headers.log" >&2; exit 1; }
	for pkg in "${pkgs[@]}"; do
		ver=$(dpkg-query -W -f '${Version}' "$pkg")
		kernel=$(dpkg-query -L "$pkg" | sed -n 's|^/usr/src/linux-headers-\([^/]*\)$|\1|p' | head -1)
		echo "$pkg $ver: $kernel"
		kernels+=("$kernel")
		# The DTB package of the same version, as root: apt's sandbox user can't write in $tmp.
		mkdir "$tmp/$pkg"
		(cd "$tmp/$pkg" && apt-get download -qq -o APT::Sandbox::User=root "linux-dtb-${pkg#linux-headers-}=$ver")
		dtbs+=("$tmp/$pkg"/*.deb)
	done

	# A stand-in armbianEnv.txt as v6.18.65-3 leaves it, with another overlay, which the
	# package must keep, and the retired NPU overlay, which it must strip.
	mkdir -p /boot
	printf 'verbosity=1\nuser_overlays=other %s-mpp %s-npu\n' "$board_dt" "$board_dt" > /boot/armbianEnv.txt
	v=$(version)
	make -s -C "$here" deb OUT="$out" VERSION="$v" > /dev/null
	ours=$out/${name}_${v}_all.deb
	apt-get install -y -qq "$ours" > "$check/install.log" 2>&1 || { cat "$check/install.log" >&2; exit 1; }
	echo "${ours##*/}: installed"
	grep -q "reboot to apply" "$check/install.log" || { status=1; echo "install: no reboot notice"; }
	# Nothing changed: no notice, and the modules reload.
	apt-get install -y -qq --reinstall "$ours" > "$check/reinstall.log" 2>&1 ||
		{ cat "$check/reinstall.log" >&2; exit 1; }
	! grep -q "reboot to apply" "$check/reinstall.log" || { status=1; echo "reinstall: a reboot notice"; }

	for kernel in "${kernels[@]}"; do
		logs=$check/$kernel
		rm -rf "$logs"
		mkdir -p "$logs"
		echo "== $kernel"
		if builtins "$kernel" > "$logs/builtins.log"; then
			echo "blacklisted modules: not built in"
		else
			status=1
			echo "blacklisted modules: FAILED"
			cat "$logs/builtins.log"
		fi
		for pkg in "${packages[@]}"; do
			make_log=/var/lib/dkms/$pkg/$v/build/make.log
			# --force: the postinst may have built it for the newest kernel already.
			if dkms build --force -m "$pkg" -v "$v" -k "$kernel" --kernelsourcedir "/usr/src/linux-headers-$kernel" \
				> "$logs/$pkg.log" 2>&1; then
				cp "/var/lib/dkms/$pkg/$v/$kernel/$(uname -m)/module/"*.ko* "$logs/"
				if [[ $(modinfo -F opi5_version "$logs/${pkg//-/_}".ko*) == "$v" ]]; then
					echo "$pkg $v: ok"
				else
					status=1
					echo "$pkg $v: FAILED (no opi5_version $v in the module)"
				fi
			else
				status=1
				echo "$pkg $v: FAILED ($logs/$pkg.log)"
			fi
			[[ ! -f $make_log ]] || cat "$make_log" >> "$logs/$pkg.log"
			grep -hE 'warning:|WARNING:|error:' "$make_log" 2> /dev/null |
				grep -v 'the compiler differs' | sed "s|^|  $pkg: |" || true
		done
	done

	# Fails on a label or path the overlays need that Armbian's DTB lacks, a node whose
	# status or compatible tools/merged-dt.txt doesn't expect, or an unlisted overlay node
	# at a path Armbian's DTB has.
	for deb in "${dtbs[@]}"; do
		rm -rf "$tmp/dtb"
		dpkg-deb -x "$deb" "$tmp/dtb"
		dtb=$(find "$tmp/dtb" -name "$board_dt.dtb" | head -1)
		if [[ -z $dtb ]]; then
			status=1
			echo "${deb##*/}: no $board_dt.dtb"
		elif fdtoverlay -i "$dtb" -o "$tmp/merged.dtb" /boot/overlay-user/*.dtbo 2> "$check/overlays.log"; then
			ok=1
			merged_nodes "$tmp/merged.dtb" > "$check/merged-dt.log" || ok=0
			landings "$dtb" /boot/overlay-user/*.dtbo >> "$check/merged-dt.log" || ok=0
			if [[ $ok == 1 ]]; then
				echo "${deb##*/}: overlays ok, nodes as expected"
			else
				status=1
				echo "${deb##*/}: overlays apply; nodes FAILED"
				cat "$check/merged-dt.log"
			fi
		else
			status=1
			echo "${deb##*/}: overlays FAILED"
			sed 's/^/  /' "$check/overlays.log"
		fi
	done

	overlays=$(sed -n 's/^user_overlays=//p' /boot/armbianEnv.txt)
	[[ $overlays == "other ${board_dt}-mpp" ]] || { status=1; echo "user_overlays after install: $overlays"; }

	# Its prerm: DKMS forgets ours, user_overlays keeps only the other.
	apt-get remove -y -qq "$name" > "$check/remove.log" 2>&1 || { cat "$check/remove.log" >&2; status=1; }
	overlays=$(sed -n 's/^user_overlays=//p' /boot/armbianEnv.txt)
	[[ $overlays == other ]] || { status=1; echo "user_overlays after removal: $overlays"; }
	if dkms status | grep -qE "^($(IFS='|'; echo "${packages[*]}"))/"; then
		status=1
		echo "$name: still in DKMS after removal"
	fi

	give_back "$check" "$out"/dtbo "$out/${name}_"*.deb
	exit "$status"
}

cmd=${1:-}
shift || true
case $cmd in
src) src "$@" ;;
version) version ;;
check) check "$@" ;;
*) usage ;;
esac
