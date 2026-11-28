#!/usr/bin/env bash
# The patched kernel tree, through Armbian's patcher:
#
#   tools/kernel.sh patch [dir] [compile.sh parameters]
#   tools/kernel.sh queue import|export|check [dir]
#   tools/kernel.sh modules [src] [build]
#
# patch: apply every patch with compile.sh kernel-patches-to-git. Fails on a patch that
# doesn't apply, one of ours that needs fuzz, a dt/ .dts that drifted from Armbian's, or
# U-Boot patches outside Armbian's patch dir. The result is kept as refs/opi5/patched and
# reused while Armbian's patch hashes are unchanged (delete cache/opi5-patch.key to rerun).
# dir gets a checkout of it, as an O= build fails in Armbian's own worktree.
#
# queue: our patches as commits on tag opi5-base in dir (default work/kernel). import won't
# replace a queue holding anything not in userpatches/. export maps commits to files by
# position: to add a patch, add zz-opi5-<n>-<name>.patch and re-import.
#
# modules: only our modules, their KUnit tests and the board DTB, into $OUT_DIR/drivers/.
# src (default work/kernel, imported if missing) is the tree; build (default work/build) is
# the O= dir. With a kernel package in $OUT_DIR its config is used, so the modules load on
# it (no MODVERSIONS: only the release must match); otherwise Armbian's, a compile check.
set -euo pipefail
# shellcheck source=tools/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

usage() {
	sed -n '2,6p' "$0" >&2
	exit 2
}

# kernel-patches-to-git doesn't fail when a patch doesn't apply, so read its summary.
check_summary() {
	local stamp=$1 summary f counts total applied status row name problems
	# Not written when CI=true (unless GHA_EXPORT_MD_SUMMARY=yes); the tasks don't pass CI.
	summary=
	for f in "$armbian"/output/logs/summary-kernel-patches-to-git-*.md; do
		if [[ -f $f && $f -nt $stamp ]]; then summary=$f; fi
	done
	[[ -n $summary ]] || { echo "kernel.sh: no summary from Armbian in $armbian/output/logs" >&2; return 1; }

	# "kernel patching: 282 total patches; 282 applied; ..."
	counts=$(grep -o '[0-9]* total patches; [0-9]* applied' "$summary" || true)
	read -r total _ _ applied _ <<< "$counts"
	status=0
	if [[ -z $total || $total != "$applied" ]]; then
		echo "::error::Armbian applied ${applied:-?} of ${total:-?} patches (see the failed patches table above)"
		status=1
	fi
	# Ours are marked `[user]`, problems `[name]`. Armbian only warns on fuzz and not_mbox;
	# for ours, any problem fails.
	# shellcheck disable=SC2016 # The backticks are the summary's Markdown.
	while IFS= read -r row; do
		name=$(grep -o '`zz-[^`]*`' <<< "$row" | tr -d '`' || true)
		problems=$(grep -oE '`\[[a-z_]+\]`' <<< "$row" | tr -d '`[]' | grep -vx user | paste -sd' ' || true)
		[[ -n $problems ]] || continue
		echo "::error::${name:-a user patch}: $problems (refresh it with mise run queue-import and queue-export)"
		status=1
	done < <(grep '\[user\]' "$summary" || true)

	[[ $status -eq 0 ]] || return "$status"
	echo "all $total patches apply ($armbian_tag, kernel v$kernel)"
}

# A dt/ file replaces Armbian's whole, so ours must stay Armbian's file up to our marker.
check_dt() {
	local ours theirs marker status=0
	for ours in "$patchdir"/dt/*.dts; do
		marker=$(grep -n "^ \* opi5: Armbian's file up to here" "$ours" | cut -d: -f1 || true)
		[[ -n $marker ]] || continue
		theirs=$armbian/patch/kernel/archive/${ours#"$here"/userpatches/kernel/archive/}
		# The marker's comment starts 2 lines up, after a blank line.
		if ! diff -u --label "armbian/${theirs#"$armbian"/}" --label "ours (to the opi5 marker)" \
			"$theirs" <(head -n "$((marker - 3))" "$ours"); then
			echo "::error::${ours#"$here"/} differs from Armbian's above the opi5 marker: take Armbian's and keep our includes"
			status=1
		fi
	done
	return "$status"
}

# Armbian applies our U-Boot patches only from its BOOTPATCHDIR, which a bump can move (the
# extension fails the build too).
check_uboot() {
	local ours board theirs status=0
	for ours in "$here"/userpatches/u-boot/*/board_*; do
		[[ -d $ours ]] || continue
		board=${ours##*/board_}
		theirs=$(sed -n 's/^\s*declare -g BOOTPATCHDIR="\(.*\)"$/\1/p' "$armbian/config/boards/$board.csc")
		if [[ ${ours#"$here"/userpatches/u-boot/} != "$theirs/board_$board" ]]; then
			echo "::error::${ours#"$here"/} isn't Armbian's U-Boot patch dir for $board (u-boot/${theirs:-?}/board_$board)"
			status=1
		fi
	done
	return "$status"
}

patch_cmd() {
	local tree='' keyfile=$armbian/cache/opi5-patch.key ref=refs/opi5/patched
	local gitbranch=kernel-$family-$kernel_minor key bare tip status
	if [[ $# -gt 0 && $1 != *=* ]]; then
		tree=$1
		shift
	fi
	[[ -d $patchdir ]] || die "no $patchdir for kernel $kernel"

	armbian_checkout
	check_dt
	check_uboot
	armbian_userpatches

	# The cache key: Armbian's hashes of the kernel revision, driver patches and patch files.
	(cd "$armbian" && ./compile.sh opi5 artifact-config-dump-json WHAT=kernel "$@") > "$tmp/dump" 2> "$tmp/dump.log" ||
		{ cat "$tmp/dump.log" >&2; exit 1; }
	key=$(grep -oE '(git revision|drivers hash|patches hash) \\"[^\\]*\\"' "$tmp/dump" | tr -d '\\"' | paste -sd' ')
	[[ $key == "git revision "*" drivers hash "*" patches hash "* ]] ||
		die "no patch hashes in Armbian's artifact version: $(head -c 500 "$tmp/dump")"
	# A fresh cache has no tip, so it runs.
	bare=$(kernel_git 2> /dev/null || true)
	tip=
	if [[ -n $bare ]]; then tip=$(git -C "$bare" rev-parse -q --verify "$ref" 2> /dev/null || true); fi
	if [[ -n $tip && -f $keyfile && $(head -n1 "$keyfile") == "$tip $key" ]]; then
		tail -n +2 "$keyfile"
		echo "(cached: same $key as the last passing run; delete $keyfile to rerun it)"
	else
		rm -f "$keyfile"
		touch "$tmp/stamp"
		(cd "$armbian" && ./compile.sh opi5 kernel-patches-to-git "$@")
		bare=$(kernel_git)
		# For tools/bump-report.sh, which reads a failed run too.
		git -C "$bare" update-ref refs/opi5/attempt "refs/heads/$gitbranch"
		status=0
		check_summary "$tmp/stamp" > "$tmp/messages" || status=$?
		cat "$tmp/messages"
		[[ $status -eq 0 ]] || exit "$status"
		{
			git -C "$bare" update-ref "$ref" "refs/heads/$gitbranch"
			echo "$(git -C "$bare" rev-parse "$ref") $key"
			cat "$tmp/messages"
		} > "$keyfile"
	fi

	if [[ -n $tree ]]; then
		[[ -d $tree/.git ]] || git init -q "$tree"
		fetch_local "$tree" "$bare" "$ref" 1
		git -C "$tree" -c advice.detachedHead=false checkout -q --force --detach FETCH_HEAD
		git -C "$tree" clean -q -fdx
		echo "$gitbranch (as $ref) in $tree"
	fi
}

# The queue's commits as patch files, in $2.
format_patches() {
	git -C "$1" format-patch -q -N --zero-commit --no-signature --abbrev=12 -o "$2" opi5-base..
}

# Whether the queue in $1 is all in userpatches/: nothing uncommitted but the dt/ files, and
# each commit byte-identical to its patch.
in_userpatches() {
	local tree=$1 dir f status=0
	local -a old new skip=()
	git -C "$tree" rev-parse -q --verify opi5-base > /dev/null || return 1
	for f in "$patchdir"/dt/*; do
		skip+=(":!arch/arm64/boot/dts/rockchip/${f##*/}")
	done
	[[ -z $(git -C "$tree" status --porcelain -- . "${skip[@]}") ]] || return 1
	dir=$(mktemp -d -p "$tmp")
	format_patches "$tree" "$dir"
	old=("$patchdir"/zz-opi5-*.patch)
	new=("$dir"/*.patch)
	if [[ ${#new[@]} -ne ${#old[@]} ]]; then
		status=1
	else
		for f in "${!new[@]}"; do
			cmp -s "${new[f]}" "${old[f]}" || { status=1; break; }
		done
	fi
	return "$status"
}

queue_import() {
	local tree=$1 bare ref=refs/opi5/patched log ours f
	local -a dt
	if [[ -e $tree ]] && ! in_userpatches "$tree"; then
		die "$tree has changes or commits not in userpatches/: export them, or delete it"
	fi

	patch_cmd
	rm -rf "$tree"
	bare=$(kernel_git)

	# Newest first: Armbian's DT commits, ours, then Armbian's patches. ours is our oldest's depth.
	log=$(git -C "$bare" log --max-count=2000 --format='%H %s' "$ref")
	ours=$(awk '$2 ~ /^zz-opi5-/ { n = NR } END { print n + 0 }' <<< "$log")
	[[ $ours -gt 0 ]] || die "no zz-opi5 commits in $ref"
	mapfile -t dt < <(awk '$2 ~ /^zz-opi5-/ { exit } / Armbian (Bare Device Tree|automatic DT Makefile)/ { print $1 }' <<< "$log" | tac)

	git init -q "$tree"
	fetch_local "$tree" "$bare" "$ref" $((ours + 1))
	git -C "$tree" config user.name opi5
	git -C "$tree" config user.email noreply@example.invalid
	git -C "$tree" checkout -q -b opi5 "FETCH_HEAD~$ours"
	git -C "$tree" cherry-pick --allow-empty "${dt[@]}" > /dev/null
	git -C "$tree" tag opi5-base
	# From the files, as Armbian rewrites the commit messages.
	for f in "$patchdir"/zz-opi5-*.patch; do
		git -C "$tree" am -q -3 "$f"
	done
	echo "$tree: $(git -C "$tree" rev-list --count opi5-base..) patches on opi5-base"
}

queue_export() {
	local tree=$1 dir i
	local -a old new
	old=("$patchdir"/zz-opi5-*.patch)
	dir=$(mktemp -d -p "$tmp")
	format_patches "$tree" "$dir"
	new=("$dir"/*.patch)
	[[ ${#new[@]} -eq ${#old[@]} ]] || die "${#new[@]} commits but ${#old[@]} patch files (see tools/kernel.sh)"
	rm "${old[@]}"
	for i in "${!new[@]}"; do
		# zz-opi5-<n>- from the old name, the rest from format-patch's.
		mv "${new[i]}" "$patchdir/$(cut -d- -f1-3 <<< "${old[i]##*/}")-$(cut -d- -f2- <<< "${new[i]##*/}")"
	done
	give_back "$patchdir"/zz-opi5-*.patch
}

queue_cmd() {
	local tree=${2:-$here/work/kernel}
	case ${1:-} in
	import) queue_import "$tree" ;;
	export) queue_export "$tree" ;;
	check) in_userpatches "$tree" || die "$tree differs from userpatches/" ;;
	*) usage ;;
	esac
}

modules_cmd() {
	local src=${1:-$here/work/kernel} build=${2:-$here/work/build}
	local dtb=rockchip/$board_dt.dtb release='' built f s
	local -a modules images configs mk args
	modules=(
		drivers/media/platform/rockchip/mpp/rk_vcodec.ko
		drivers/media/platform/rockchip/rga/rga3/rga3.ko
		drivers/rknpu/rknpu.ko
		drivers/media/platform/rockchip/mpp/mpp_kunit.ko
		drivers/media/platform/rockchip/rga/rga3/rga_kunit.ko
	)

	armbian_checkout
	# Not after || or &&, where set -e wouldn't apply inside it.
	if [[ ! -d $src/.git ]]; then queue_import "$src"; fi
	# dt/ holds whole files, not patches. A new .dts also needs its Makefile line: re-import.
	for f in "$patchdir"/dt/*; do
		cmp -s "$f" "$src/arch/arm64/boot/dts/rockchip/${f##*/}" || cp "$f" "$src/arch/arm64/boot/dts/rockchip/"
	done

	# ARCH and LOCALVERSION as Armbian's kernel-make.sh.
	export CCACHE_DIR=${CCACHE_DIR:-$armbian/cache/ccache}
	mk=(make -C "$src" O="$build" ARCH=arm64 "LOCALVERSION=-$branch-$family"
		"CROSS_COMPILE=ccache $cross" -j"$(nproc)")

	# Only a changed input replaces .config, so an unchanged one rebuilds nothing.
	mkdir -p "$build"
	images=("$out/linux-image-$branch-$family"_*.deb)
	if [[ -f ${images[0]} ]]; then
		[[ ${#images[@]} -eq 1 ]] || die "more than one kernel package in $out"
		# Read the whole stream: a reader that stops early fails dpkg-deb under pipefail.
		rm -rf "$build/package"
		mkdir -p "$build/package"
		dpkg-deb --fsys-tarfile "${images[0]}" | tar -x -C "$build/package" --wildcards './boot/config-*'
		configs=("$build"/package/boot/config-*)
		[[ ${#configs[@]} -eq 1 && -f ${configs[0]} ]] || die "no single /boot/config-* in ${images[0]##*/}"
		release=${configs[0]##*/config-}
		cp "${configs[0]}" "$build/.config.input"
		echo "config: ${images[0]##*/} ($release)"
	else
		cp "$armbian/config/kernel/linux-$family-$branch.config" "$build/.config.input"
		echo "config: Armbian's linux-$family-$branch.config (no kernel package in $out: compile check only)"
	fi

	# shellcheck disable=SC1091 # Checked on its own.
	source "$here/userpatches/extensions/opi5.sh"
	# LOCALVERSION_AUTO: as Armbian. DEBUG_INFO_BTF_MODULES needs vmlinux, which isn't built.
	opts_y=() opts_m=() opts_n=(LOCALVERSION_AUTO DEBUG_INFO_BTF_MODULES)
	declare -gA opts_val=()
	custom_kernel_config__opi5
	args=()
	for s in "${opts_y[@]}"; do args+=(-e "$s"); done
	for s in "${opts_m[@]}"; do args+=(-m "$s"); done
	for s in "${opts_n[@]}"; do args+=(-d "$s"); done
	for s in "${!opts_val[@]}"; do args+=(--set-val "$s" "${opts_val[$s]}"); done
	"$src/scripts/config" --file "$build/.config.input" "${args[@]}"
	# A changed tree can add Kconfig symbols, so it reruns olddefconfig too.
	printf '# source %s %s\n' "$(git -C "$src" rev-parse HEAD)" \
		"$(git -C "$src" diff HEAD -- '*Kconfig*' | sha1sum | cut -d' ' -f1)" >> "$build/.config.input"
	if ! cmp -s "$build/.config.input" "$build/.config.last"; then
		cp "$build/.config.input" "$build/.config"
		"${mk[@]}" -s olddefconfig
		cp "$build/.config.input" "$build/.config.last"
	fi

	# The extension's check, with stand-ins for the Armbian functions it calls.
	exit_with_error() { die "$*"; }
	display_alert() { echo "$1: $2"; }
	# shellcheck disable=SC2034 # Read by the extension's check.
	kernel_work_dir=$build
	pre_package_kernel_image__opi5_check_config

	built=$("${mk[@]}" -s kernelrelease)
	[[ -z $release || $built == "$release" ]] || die "building $built, but the package is $release"

	"${mk[@]}" -s modules_prepare
	# The DTB in its own make: mixed with .ko goals, the modules' link misses objects. It
	# builds without dtc warnings, so any warning fails.
	"${mk[@]}" -s "$dtb" 2> "$build/dtc.log" || { cat "$build/dtc.log" >&2; exit 1; }
	if [[ -s $build/dtc.log ]]; then
		cat "$build/dtc.log" >&2
		die "dtc warnings in $dtb"
	fi
	# Without vmlinux.o, modpost reports every kernel symbol as undefined: warn, and drop those.
	"${mk[@]}" -s KBUILD_MODPOST_WARN=1 "${modules[@]}" 2> "$build/modpost.log" || {
		cat "$build/modpost.log" >&2
		exit 1
	}
	grep -v 'undefined!$\|unresolved symbol warnings\|vmlinux.o is missing\|Modules may not have\|unresolved symbol errors\|KBUILD_MODPOST_WARN=1\|at your own risk' \
		"$build/modpost.log" >&2 || true

	mkdir -p "$out/drivers"
	for f in "${modules[@]}" "arch/arm64/boot/dts/$dtb"; do
		cp "$build/$f" "$out/drivers/"
	done
	give_back "$out/drivers"
	echo "$built: $(cd "$out/drivers" && echo *) in $out/drivers"
}

cmd=${1:-}
shift || true
case $cmd in
patch) patch_cmd "$@" ;;
queue) queue_cmd "$@" ;;
modules) modules_cmd "$@" ;;
*) usage ;;
esac
