#!/usr/bin/env bash
# The package against Armbian's kernels, on a throwaway arm64 system (mise run dkms-check):
#
#   tests/dkms-check.sh [headers-package[=version] ...]   # default: linux-headers-current-rockchip64
#
# Installs Armbian's headers from $ARMBIAN_APT (default apt.armbian.com) and the packages,
# builds them for each kernel, applies the overlays to the matching linux-dtb's DTB, then
# removes them.
set -euo pipefail
# shellcheck source=tools/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../tools/lib.sh"
name=orangepi5pro-vendor-drivers
gpu=$(sed -n 's/^GPU := //p' "$here/Makefile")
board_dt=rk3588s-orangepi-5-pro

# merged_nodes <dtb>: each node of tests/merged-dt.txt that differs, and each `order` line
# whose nodes the DTB has in another order; fails on one.
merged_nodes() {
	local dtb=$1 path want got st c bad=0
	local -a children
	mapfile -t children < <(fdtget -l "$dtb" / | sed 's|^|/|')
	while read -r path want; do
		case $path in
		"" | \#* | lands) continue ;;
		order)
			got=$(for c in "${children[@]}"; do [[ " $want " != *" $c "* ]] || echo "$c"; done | paste -sd' ')
			[[ $got == "$want" ]] || { bad=1; echo "  order: ${got:-none}, not $want"; }
			continue
			;;
		esac
		if got=$(fdtget -t s "$dtb" "$path" compatible 2> /dev/null); then
			st=$(fdtget -t s "$dtb" "$path" status 2> /dev/null) || st=okay
			got="$st $got"
		else
			got="no node"
		fi
		[[ $got == "$want" ]] || { bad=1; echo "  $path: $got, not $want"; }
	done < "$here/tests/merged-dt.txt"
	return "$bad"
}

# builtins <kernel>: each module the packages' modprobe.conf blacklist that the kernel builds
# in, where a blacklist does nothing, or that no Makefile in its headers builds; fails on one.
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
	done < <(sed -n 's/^blacklist //p' "$here/dkms/modprobe.conf" "$here/dkms/gpu/modprobe.conf")
	return "$bad"
}

# landings <dtb> <dtbo>...: each overlay node at a path the DTB already has, which
# fdtoverlay merges into that node, unless tests/merged-dt.txt lists it; fails on one.
landings() {
	local dtb=$1 o f t l c path bad=0
	local -a allowed
	shift
	mapfile -t allowed < <(sed -n 's/^lands //p' "$here/tests/merged-dt.txt")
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

repo=${ARMBIAN_APT:-https://apt.armbian.com}
check=$out/dkms-check status=0
declare -a specs=("$@") pkgs=() kernels=() dtbs=()
[[ ${#specs[@]} -gt 0 ]] || specs=(linux-headers-current-rockchip64)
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
Suites: trixie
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

# A stand-in armbianEnv.txt with another overlay, which the package must keep.
mkdir -p /boot
printf 'verbosity=1\nuser_overlays=other\n' > /boot/armbianEnv.txt
v=$("$here/tools/version.sh")
make -s -C "$here" deb deb-gpu OUT="$out" VERSION="$v" > /dev/null
ours=$out/${name}_${v}_all.deb
apt-get install -y -qq "$ours" > "$check/install.log" 2>&1 || { cat "$check/install.log" >&2; exit 1; }
echo "${ours##*/}: installed"
grep -q "reboot to apply" "$check/install.log" || { status=1; echo "install: no reboot notice"; }
# Nothing changed: no notice, and the modules reload.
apt-get install -y -qq --reinstall "$ours" > "$check/reinstall.log" 2>&1 ||
	{ cat "$check/reinstall.log" >&2; exit 1; }
! grep -q "reboot to apply" "$check/reinstall.log" || { status=1; echo "reinstall: a reboot notice"; }
gpu_deb=$out/${name}-gpu_${v}_all.deb
apt-get install -y -qq "$gpu_deb" > "$check/install-gpu.log" 2>&1 || { cat "$check/install-gpu.log" >&2; exit 1; }
echo "${gpu_deb##*/}: installed"
grep -q "reboot to give the GPU to kbase" "$check/install-gpu.log" || { status=1; echo "install-gpu: no reboot notice"; }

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
	# MPP's AV1 decoder uses mainline's driver for its IOMMU.
	if grep -qE '^CONFIG_VSI_IOMMU=[ym]$' "/usr/src/linux-headers-$kernel/.config"; then
		echo "the AV1 decoder's IOMMU: built"
	else
		status=1
		echo "the AV1 decoder's IOMMU: FAILED (no CONFIG_VSI_IOMMU)"
	fi
	for pkg in "${packages[@]}" "$gpu"; do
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
# status or compatible tests/merged-dt.txt doesn't expect, or an unlisted overlay node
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

# Their prerms: DKMS forgets ours, user_overlays keeps only the other. Removing the main
# package removes the GPU package, which depends on it.
apt-get remove -y -qq "$name" > "$check/remove.log" 2>&1 || { cat "$check/remove.log" >&2; status=1; }
[[ $(dpkg-query -W -f '${Status}' "$name-gpu" 2> /dev/null) != *" installed" ]] ||
	{ status=1; echo "$name-gpu: still installed after removing $name"; }
overlays=$(sed -n 's/^user_overlays=//p' /boot/armbianEnv.txt)
[[ $overlays == other ]] || { status=1; echo "user_overlays after removal: $overlays"; }
if grep -qE "^($(IFS='|'; echo "${packages[*]}|$gpu"))/" <<< "$(dkms status)"; then
	status=1
	echo "$name: still in DKMS after removal"
fi

give_back "$check" "$out"/dtbo "$out"/src-gpu "$out/${name}"{,-gpu}_*.deb
exit "$status"
