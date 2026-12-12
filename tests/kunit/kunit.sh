#!/usr/bin/env bash
# KUnit and the kernel's debug checks for drivers/, on a test kernel in QEMU:
#
#   tests/kunit/kunit.sh [dir]   # dir defaults to work/test-kernel
#
# Builds mainline $test_kernel in dir for QEMU's virt machine: arm64's
# virtconfig plus kernel.config (KUnit, KASAN, UBSAN, lockdep, DMA API checks,
# the lockup and hung-task detectors). Never released. Then the package's sources with their
# KUnit tests, out of tree against it, which fails on a symbol the kernel lacks. Boots it with
# an initramfs of the test modules, their dependencies, and init.c as /init,
# which loads them (KUnit runs a module's suites as it loads) and prints the results. Fails
# unless every module loads, each reports a suite, no test fails, and the kernel logs no BUG,
# Oops, panic, or KASAN, UBSAN, lockdep or DMA-API report. Logs and results go to
# $OUT_DIR/kunit/.
set -euo pipefail

# shellcheck source=tools/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../../tools/lib.sh"
# Mainline, on the line Armbian's current builds.
# renovate: datasource=git-tags depName=linux packageName=https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git
test_kernel=v6.18.67
cross=
[[ $(uname -m) == aarch64 ]] || cross=aarch64-linux-gnu-
dir=${1:-$here/work/test-kernel}
ver=${test_kernel#v}
src=$dir/linux-$ver
build=$dir/build
fragment=$here/tests/kunit/kernel.config
results=$out/kunit
timeout=${KUNIT_TIMEOUT:-900}

for tool in qemu-system-aarch64 cpio depmod; do
	command -v "$tool" > /dev/null && continue
	echo "installing qemu-system-arm, cpio, kmod"
	apt-get update -qq
	DEBIAN_FRONTEND=noninteractive apt-get install -qq -y --no-install-recommends qemu-system-arm cpio kmod > /dev/null
	break
done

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
release=$("${mk[@]}" -s kernelrelease)

# Our copy of a header headers packages lack.
diff "$src/drivers/devfreq/governor.h" "$here/drivers/rknpu/src/include/compat/linux/governor.h" ||
	die "drivers/rknpu/src/include/compat/linux/governor.h differs from linux-$ver's; copy it"

# The package's sources, plus the tests it leaves out.
make -s -C "$here" src OUT="$dir"
for pkg in "${packages[@]}"; do
	for f in "$here/drivers/$pkg"/*_kunit.c; do
		[[ ! -f $f ]] || cp "$f" "$dir/src/$pkg/"
	done
	"${mk[@]}" -s M="$dir/src/$pkg" OPI5_KUNIT=1 modules
done

root=$dir/root
rm -rf "$root" "$dir/modules"
"${mk[@]}" -s INSTALL_MOD_PATH="$dir/modules" modules_install
moddir=$dir/modules/lib/modules/$release
mkdir -p "$moddir/extra"
cp "$dir"/src/*/*.ko "$moddir/extra/"
depmod -b "$dir/modules" "$release"

# The test modules, ours named *_kunit.
# Each comes after its dependencies, which modules.dep lists last first.
mapfile -t tests < <(grep -E '^extra/[^:]*_kunit\.ko:' "$moddir/modules.dep" | cut -d: -f1 | sort)
[[ ${#tests[@]} -gt 0 ]] || die "no KUnit test modules built"
declare -A seen=()
order=()
for t in "${tests[@]}"; do
	read -r -a deps <<< "$(grep -m1 "^$t:" "$moddir/modules.dep" | cut -d: -f2)"
	for ((i = ${#deps[@]} - 1; i >= -1; i--)); do
		m=$t
		[[ $i -lt 0 ]] || m=${deps[i]}
		[[ -z ${seen[$m]:-} ]] || continue
		seen[$m]=1
		order+=("$m")
	done
done

mkdir -p "$root/dev" "$root/debugfs" "$root/lib/modules"
for m in "${order[@]}"; do
	mkdir -p "$root/lib/modules/${m%/*}"
	cp "$moddir/$m" "$root/lib/modules/$m"
	echo "/lib/modules/$m"
done > "$root/modules"
"${cross}gcc" -O2 -Wall -Wextra -Werror -static -o "$root/init" "$here/tests/kunit/init.c"
(cd "$root" && find . | cpio -o -H newc --quiet --owner 0:0) | gzip -1 > "$dir/initramfs.gz"
echo "$release: ${#tests[@]} test modules (${#order[@]} modules with their dependencies)"

# loglevel=5: warnings and worse on the console, not KUnit's own KTAP lines (info).
rm -rf "$results"
mkdir -p "$results"
status=0
timeout "$timeout" qemu-system-aarch64 \
	-machine virt,gic-version=3 -cpu max,pauth-impdef=on -smp 2 -m 2G \
	-nographic -no-reboot -nic none -serial mon:stdio \
	-kernel "$build/arch/arm64/boot/Image" -initrd "$dir/initramfs.gz" \
	-append "console=ttyAMA0 loglevel=5 panic=-1" < /dev/null |
	tr -d '\r' > "$results/console.log" || status=$?
case $status in
0) ;;
124) echo "::error::QEMU timed out after ${timeout}s (KUNIT_TIMEOUT)" ;;
*) echo "::error::QEMU exited with $status" ;;
esac

# Each suite's results file, from its marker to the next.
awk -v dir="$results" '
	/^kunit-init: suite / { f = dir "/" $3 ".ktap"; next }
	/^kunit-init: / { f = ""; next }
	f { print > f }
' "$results/console.log"

fail() { echo "::error::$*"; status=1; }
grep -q '^kunit-init: done$' "$results/console.log" || fail "/init didn't finish (see $results/console.log)"
while IFS= read -r line; do fail "${line#kunit-init: error: }"; done < <(grep '^kunit-init: error: ' "$results/console.log" || true)
while IFS= read -r line; do fail "kernel: $line"; done < <(
	grep -E 'BUG:|Oops|Kernel panic|Unable to handle kernel|KASAN|kernel BUG at|UBSAN:|DMA-API:|possible (circular|recursive) locking|inconsistent lock state|suspicious RCU usage' \
		"$results/console.log" || true)

suites=("$results"/*.ktap)
[[ -f ${suites[0]} ]] || suites=()
[[ ${#suites[@]} -ge ${#tests[@]} ]] || fail "${#suites[@]} suites reported for ${#tests[@]} test modules"
printf '| Suite | Passed | Skipped | Failed |\n| --- | --- | --- | --- |\n'
for f in "${suites[@]}"; do
	suite=${f##*/}
	suite=${suite%.ktap}
	# Test lines are indented; the suite's own line isn't. Parameterized cases nest deeper.
	passed=$(grep -E '^    ok [0-9]+ ' "$f" | grep -cv '# SKIP' || true)
	skipped=$(grep -cE '^    ok [0-9]+ .*# SKIP' "$f" || true)
	failed=$(grep -cE '^    not ok [0-9]+ ' "$f" || true)
	echo "| $suite | $passed | $skipped | $failed |"
	grep -qE '^(ok|not ok) [0-9]+ ' "$f" || fail "$suite: no result line"
	if grep -qE '^ *not ok ' "$f"; then
		fail "$suite: $(grep -E '^ *not ok ' "$f" | sed 's/^ *//' | paste -sd';')"
	fi
done
give_back "$results"
[[ $status -eq 0 ]] && echo "all ${#suites[@]} KUnit suites pass ($release)"
exit "$status"
