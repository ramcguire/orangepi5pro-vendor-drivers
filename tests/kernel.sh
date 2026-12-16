# shellcheck shell=bash disable=SC2154 # tools/lib.sh sets tmp and here.
# Sourced by kunit/ and hw/, after tools/lib.sh: builds mainline $test_kernel for QEMU's virt
# machine (arm64's virtconfig plus kunit/kernel.config) in $1, default work/test-kernel. Sets
# dir, src, build, cross and mk, the make command for it; defines kernel_errors.

# The line Armbian's current branch builds.
# renovate: datasource=git-tags depName=linux packageName=https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git
test_kernel=v6.18.67
cross=
[[ $(uname -m) == aarch64 ]] || cross=aarch64-linux-gnu-
dir=${1:-$here/work/test-kernel}
ver=${test_kernel#v}
src=$dir/linux-$ver
build=$dir/build
fragment=$here/tests/kunit/kernel.config

if [[ ! -f $src/Makefile ]]; then
	mkdir -p "$dir"
	rm -rf "$dir"/linux-*
	echo "downloading linux-$ver"
	curl -fsSL --retry 5 --retry-all-errors "https://cdn.kernel.org/pub/linux/kernel/v${ver%%.*}.x/linux-$ver.tar.xz" |
		tar -xJ -C "$dir"
fi
# Its own, which CI caches.
export CCACHE_DIR=$dir/ccache
mkdir -p "$CCACHE_DIR"
[[ -f $CCACHE_DIR/ccache.conf ]] || echo "max_size = 2G" > "$CCACHE_DIR/ccache.conf"
mk=(make -C "$src" O="$build" ARCH=arm64 "CROSS_COMPILE=ccache $cross" -j"$(nproc)")

# Only a changed kernel or fragment reconfigures, so an unchanged one rebuilds nothing.
{ echo "# linux-$ver"; cat "$fragment"; } > "$tmp/config.input"
if ! cmp -s "$tmp/config.input" "$build/.config.input"; then
	rm -rf "$build"
	mkdir -p "$build"
	"${mk[@]}" -s virtconfig
	# The last assignment wins.
	cat "$fragment" >> "$build/.config"
	"${mk[@]}" -s olddefconfig 2>&1 | { grep -v 'override: reassigning' || true; } >&2
	cp "$tmp/config.input" "$build/.config.input"
fi
missing=()
while IFS= read -r line; do
	case $line in
	CONFIG_*=*) grep -qx "$line" "$build/.config" || missing+=("$line") ;;
	"# CONFIG_"*" is not set")
		sym=${line#\# }
		sym=${sym%% *}
		! grep -q "^$sym=" "$build/.config" || missing+=("$sym=n")
		;;
	esac
done < "$fragment"
[[ ${#missing[@]} -eq 0 ]] || die "not in the test kernel's .config (unmet dependency?): ${missing[*]}"

echo "building linux-$ver"
"${mk[@]}" -s Image modules

# kernel_errors <console log> [exempt ERE]: each line of a kernel error report, for kunit/
# and hw/. A DMA-API report's WARNING line is left out: its DMA-API: line is reported itself.
kernel_errors() {
	grep -E 'BUG:|Oops|Kernel panic|Unable to handle kernel|KASAN|kernel BUG at|UBSAN:|DMA-API:|WARNING:|refcount_t:|possible (circular|recursive) locking|inconsistent lock state|suspicious RCU usage' "$1" |
		grep -vE "WARNING: .* at kernel/dma/debug\.c${2:+|$2}" || true
}
