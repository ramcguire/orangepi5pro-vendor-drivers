# orangepi5pro-vendor-drivers

Rockchip's vendor drivers for the **Orange Pi 5 Pro** (RK3588S), as DKMS modules for Armbian's own `current` (6.18) or `edge` (7.3) kernel:

- **MPP** (`/dev/mpp_service`): both RKVDEC2 decoder and RKVENC2 encoder cores;
- **multi-RGA** (`/dev/rga`): both RGA3 cores and RGA2;
- **RKNPU 0.9.8** (`/dev/rknpu`): all three NPU cores, for Rockchip's `librknnrt`.

The drivers are in [`drivers/`](drivers/), one directory per module. Each release also has Armbian's U-Boot with a fix for this board, which leaves the PCIe slot powered with its link up when Linux starts, so the YT6801 Ethernet fails on about half of the boots. See [U-Boot](#u-boot).

## Use

**Drivers.** On an Armbian `current` (or `edge`) install, keeping Armbian's kernel and its updates, install the latest [release](../../releases) and reboot:

```sh
curl -fLO https://github.com/ramcguire/orangepi5pro-vendor-drivers/releases/latest/download/orangepi5pro-vendor-drivers.deb
sudo apt install ./orangepi5pro-vendor-drivers.deb
sudo reboot
```

With a 6.18.* version of this package installed, `apt remove` that first.

Or from a checkout:

```sh
apt install git dkms device-tree-compiler linux-headers-current-rockchip64
git clone --depth 1 https://github.com/ramcguire/orangepi5pro-vendor-drivers && cd orangepi5pro-vendor-drivers
sudo make install
reboot
```

The package builds the three modules with DKMS, again with each kernel update. It adds an overlay (`user_overlays` in `armbianEnv.txt`) for the codec and RGA3 nodes, a `modprobe.d` blacklist for mainline's decoder and NPU drivers (`rockchip_vdec`, `rocket`), and the udev rule. `sudo make uninstall` or `apt remove` undoes it. An upgrade reloads the modules no program has open, so needs no reboot unless the overlay changed. Each module carries its build as `opi5_version` (`modinfo`, `/sys/module/<module>/parameters/`).

A failed rebuild doesn't stop a kernel update, which would then boot without the drivers: the update warns, and CI's scheduled check opens an issue first, so hold the kernel then. At boot, a unit checks that the modules are loaded and are the installed build, and that `/dev/dma_heap/system` is `render`'s, and says why not in the journal and at login (`/usr/lib/orangepi5pro-vendor-drivers/check boot` by hand). DKMS's builds are synced: Armbian mounts `/` with `commit=120`, and a power cut soon after one left the modules empty.

**U-Boot.** Each release has `linux-u-boot-orangepi5pro-current`, Armbian's U-Boot with the fix. Installing it doesn't change what boots: save the boot area of the card or eMMC Armbian boots from, then write it:

```sh
apt install ./linux-u-boot-orangepi5pro-current_*.deb
apt-mark hold linux-u-boot-orangepi5pro-current
dev=/dev/$(lsblk -ndo pkname "$(findmnt -no SOURCE /)")
dd if="$dev" of=/root/bootarea.img bs=512 count=32768
. /usr/lib/u-boot/platform_install.sh && write_uboot_platform "$DIR" "$dev"
reboot
```

To undo it: `dd if=/root/bootarea.img of="$dev" bs=32k skip=1 seek=1 count=511 conv=notrunc`. For U-Boot in SPI flash, use `armbian-install`.

**Userspace.** FFmpeg built with rkmpp and librga for the codecs and RGA. NPU clients need `/dev/rknpu`, `/dev/dma_heap/system` and `librknnrt` 2.3.2 (2.3.0 times out every job). The udev rule `60-rockchip-vendor.rules` opens MPP and RGA to `video`, and the NPU and the `system` DMA heaps to `render` (not CMA, which any user could exhaust).

## U-Boot

Armbian's U-Boot 2025.10 for this board has `CONFIG_PCI_INIT_R`, so it trains the PCIe link to the YT6801 on every boot and leaves it up, with PERST# released and the slot powered, for Linux. On about half of the boots the YT6801 then doesn't train under Linux and Ethernet is missing. Switching the slot off before Linux fixes it; holding it in reset alone doesn't. The patches, in `uboot/userpatches/u-boot/v2025.10/board_orangepi5pro/`:

| Patch | What it does |
| --- | --- |
| `0010` | `pcie_dw_rockchip`: a remove hook, run just before the OS (`DM_FLAG_OS_PREPARE`), that asserts PERST#, stops the link and switches the slot supply off. For upstream U-Boot |
| `0020` | The board's U-Boot DT: `vcc3v3_phy1` is no longer `regulator-always-on` or `regulator-boot-on`. The PCIe driver switches it on itself; Linux's DT is unchanged |

With them, Ethernet came up on 14 of 14 boots, against 15 of 32 without. Armbian applies them only while its `BOOTPATCHDIR` for the board is `v2025.10`: the build fails if they weren't applied.

## Known limits

- Userspace programs the codec registers, so any client with the devices can make the hardware DMA anywhere in the shared IOMMU domain. NPU clients also share one domain.
- Fixed-clock codecs: the decoder runs at 786/594 MHz.
- No 10-bit hardware encode. HDR goes to 8-bit through RGA, still tagged BT.2020/PQ.
- RGA2 is untested: no workload has reached it.
- Keep suspend off: on stock Armbian 6.18 the board hangs on resume, with or without these drivers, and the power button doesn't wake it. The drivers' system-sleep paths are untested.
- An NPU client that keeps timing out can freeze the board with librknnrt 2.3.0. Use 2.3.2.
- Don't write `on` to `/sys/devices/platform/fdab9000.iommu/power/control` while the NPU is off: the IOMMU would touch unpowered NPU cores.

## More

- [docs/drivers.md](docs/drivers.md): where each driver comes from, what was changed, and the hardening.
- [docs/development.md](docs/development.md): the layout, building, CI and releasing.

## License

GPL-2.0, as Armbian ([LICENSE](LICENSE)). The kernel files keep their own SPDX headers: MPP `(GPL-2.0+ OR MIT)`, `rk-mpp.h` with the Linux-syscall-note, RGA and RKNPU `GPL-2.0`.
