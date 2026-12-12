# shellcheck shell=bash
# Armbian sources this file; BOARD, BRANCH, BOOTBRANCH and BOOTPATCHDIR are its own.
# shellcheck disable=SC2154

# U-Boot: our patches power the PCIe slot off before Linux, without which the YT6801
# Ethernet fails to train on about half of the boots. Armbian applies them only from its
# BOOTPATCHDIR, so fail if a bump moved U-Boot on without them. Runs in the patched source.
function pre_config_uboot_target__opi5_check_patches() {
	[[ "${BOARD}" == orangepi5pro && "${BRANCH}" != vendor* ]] || return 0
	grep -q '^static int rockchip_pcie_remove(' drivers/pci/pcie_dw_rockchip.c &&
		[[ -f arch/arm/dts/rk3588s-orangepi-5-pro-u-boot.dtsi ]] ||
		exit_with_error "opi5: U-Boot ${BOOTBRANCH} lacks our patches" \
			"move uboot/userpatches/u-boot/ to Armbian's BOOTPATCHDIR (${BOOTPATCHDIR})"
	display_alert "opi5" "U-Boot PCIe power-off patches applied" "info"
}
