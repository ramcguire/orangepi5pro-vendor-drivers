#!/usr/bin/env bash
# The abuse tests (tests/abuse/) and rga2-planes (tests/board/) in QEMU, without the board
# (mise run hw):
#
#   tests/hw/hw-test.sh [dir]   # the test kernel's, default work/test-kernel
#
# Adds fake RK3588 nodes (stub.dtsi) and the package's overlay to QEMU's virt machine, and
# boots it with hw-init.c as /init, which seeds the registers the drivers read at probe, loads
# them and runs the tests, without the cases that need a job to run (board-test has those).
# Fails if a driver doesn't probe, a test fails, or the kernel logs a BUG, Oops, KASAN, UBSAN
# or lockdep report. Logs go to out/hw/.
set -euo pipefail

# shellcheck source=tools/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../../tools/lib.sh"
results=$out/hw
timeout=600

for tool in qemu-system-aarch64 cpio dtc fdtoverlay; do
	command -v "$tool" > /dev/null && continue
	echo "installing qemu-system-arm, cpio, device-tree-compiler"
	apt-get update -qq
	DEBIAN_FRONTEND=noninteractive apt-get install -qq -y --no-install-recommends \
		qemu-system-arm cpio device-tree-compiler > /dev/null
	break
done

# shellcheck source=tests/kernel.sh
source "$here/tests/kernel.sh"

# The modules, out of tree against it, which fails on a symbol the kernel lacks.
make -s -C "$here" src OUT="$dir"
for pkg in "${packages[@]}"; do
	"${mk[@]}" -s M="$dir/src/$pkg" modules
done

root=$dir/hw-root
rm -rf "$root"
mkdir -p "$root/t" "$root/dev"
for pkg in "${packages[@]}"; do
	cp "$dir/src/$pkg/${pkg//-/_}.ko" "$root/"
	echo "/${pkg//-/_}.ko"
done > "$root/modules"
for t in rga mpp rknpu; do
	"${cross}gcc" -O2 -Wall -Wextra -Werror -static -o "$root/t/$t-abuse" "$here/tests/abuse/$t-abuse.c"
done
"${cross}gcc" -O2 -Wall -Wextra -Werror -static -pthread -o "$root/t/rga2-planes" "$here/tests/board/rga2-planes.c"
"${cross}gcc" -O2 -Wall -Wextra -Werror -static -o "$root/t/rga-unload" "$here/tests/hw/rga-unload.c"
"${cross}gcc" -O2 -Wall -Wextra -Werror -static -o "$root/init" "$here/tests/hw/hw-init.c"
(cd "$root" && find . | cpio -o -H newc --quiet --owner 0:0) | gzip -1 > "$dir/hw-initramfs.gz"

# 5G of RAM so the SoC's register window, which virt leaves unbacked, is real memory the init
# can seed and the drivers read back (virt's RAM starts at 0x40000000), and so that some is above
# 4 GB, which RGA2 can't use. dumpdtb and the boot share this, so the /memory node matches.
# shellcheck disable=SC2054 # the commas are inside single arguments
qemu=(qemu-system-aarch64 -machine virt,gic-version=3 -cpu max,pauth-impdef=on -smp 4 -m 5G
	-nographic -no-reboot -nic none)

# QEMU hands out virt's own device tree; we append the faked RK3588 nodes and merge the shipped
# overlay the way the board's boot would, adjusted for virt: its GIC takes three interrupt cells,
# and it has no power domains or SMC firmware to reset the codecs through.
"${qemu[@]}" -machine "dumpdtb=$tmp/virt.dtb" > /dev/null 2>&1
dtc -q -I dtb -O dts "$tmp/virt.dtb" > "$tmp/base.dts"
cat "$here/tests/hw/stub.dtsi" >> "$tmp/base.dts"
pre=(cpp -nostdinc -undef -P -x assembler-with-cpp -I "$src/include")
"${pre[@]}" "$tmp/base.dts" | dtc -q -@ -I dts -O dtb -o "$tmp/base.dtb" -
sed -e 's/\(IRQ_TYPE_LEVEL_HIGH\) 0>/\1>/' -e '/power-domains/d' -e '/vpu-reset-smc/d' \
	-e 's/#iommu-cells = <0>;/& rockchip,disable-mmu-reset;/' "$here"/dkms/overlays/*.dts > "$tmp/ov.dts"
"${pre[@]}" "$tmp/ov.dts" | dtc -q -@ -I dts -O dtb -o "$tmp/ov.dtbo" -
fdtoverlay -i "$tmp/base.dtb" -o "$tmp/test.dtb" "$tmp/ov.dtbo"

rm -rf "$results"
mkdir -p "$results"
status=0
timeout "$timeout" "${qemu[@]}" -serial mon:stdio \
	-kernel "$build/arch/arm64/boot/Image" -initrd "$dir/hw-initramfs.gz" -dtb "$tmp/test.dtb" \
	-append "console=ttyAMA0 loglevel=7 panic=-1" < /dev/null |
	tr -d '\r' > "$results/console.log" || status=$?
case $status in
0) ;;
124) echo "::error::QEMU timed out after ${timeout}s" ;;
*) echo "::error::QEMU exited with $status" ;;
esac

fail() { echo "::error::$*"; status=1; }
# The exempt sync is of RGA2's page tables, which the driver flushes without mapping them.
grep -q '^hw-test: done ' "$results/console.log" || fail "/init didn't finish (see $results/console.log)"
while IFS= read -r line; do fail "kernel: $line"; done < <(kernel_errors "$results/console.log" \
	'DMA-API: (preallocated|debugging enabled|rga2 .* tries to sync DMA memory it has not allocated)')

echo "| Module | Node | Probe |"
echo "| --- | --- | --- |"
for pair in "mpp_service:mpp-srv" "rga:rga" "rknpu:RKNPU"; do
	node=/dev/${pair%%:*}
	present=$(grep -q "^hw-test: node $node present" "$results/console.log" && echo yes || echo NO)
	probed=$(grep -qE "${pair#*:}.*(probe success|probe successfully|binding successfully|Initialized)" "$results/console.log" && echo yes || echo NO)
	echo "| ${pair#*:} | $present | $probed |"
	[[ $present == yes ]] || fail "${pair%%:*}: no /dev node"
done
grep -q "^hw-test: node /dev/dma_heap/system present" "$results/console.log" || fail "no system dma-heap"
grep -q "fdc70000.video-codec: probing finish" "$results/console.log" || fail "mpp_av1dec didn't probe"

for t in rga2-planes rga-abuse mpp-abuse rknpu-abuse rga-unload; do
	line=$(grep "^hw-test: run /t/$t " "$results/console.log" || true)
	echo "${line:-hw-test: run /t/$t (no result)}"
	[[ $line == *"exit 0 signal 0"* ]] || fail "$t: ${line:-did not run}"
done

give_back "$results"
[[ $status -eq 0 ]] && echo "all drivers probe and the abuse tests pass board-free ($test_kernel)"
exit "$status"
