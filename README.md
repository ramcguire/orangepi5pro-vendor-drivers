# orangepi5pro-vendor-drivers

Rockchip's vendor drivers for the **Orange Pi 5 Pro** (RK3588S), as DKMS modules for Armbian's own `current` (6.18) or `edge` (7.3) kernel:

- **MPP** (`/dev/mpp_service`): both RKVDEC2 decoder and RKVENC2 encoder cores;
- **multi-RGA** (`/dev/rga`): both RGA3 cores and RGA2;
- **RKNPU 0.9.8** (`/dev/rknpu`): all three NPU cores, for Rockchip's `librknnrt`.

The drivers are in [`drivers/`](drivers/), one directory per module. Each release also has Armbian's U-Boot with a fix for this board, which leaves the PCIe slot powered with its link up when Linux starts, so the YT6801 Ethernet fails on about half of the boots. See [U-Boot](#u-boot).

## Use

**Drivers.** On an Armbian `current` (or `edge`) install, keeping Armbian's kernel and its updates, `apt install` a [release](../../releases)'s `orangepi5pro-vendor-drivers_*.deb` and reboot. Or from a checkout:

```sh
apt install git dkms device-tree-compiler linux-headers-current-rockchip64
git clone --depth 1 https://github.com/ramcguire/orangepi5pro-vendor-drivers && cd orangepi5pro-vendor-drivers
sudo make install
reboot
```

The package builds the three modules with DKMS, again with each kernel update. It leaves out RGA's debugfs, which can reset a core mid-job; `sudo make install RGA_DEBUG_FS=1` keeps it. It adds an overlay (`user_overlays` in `armbianEnv.txt`) for the codec and RGA3 nodes, a `modprobe.d` blacklist for mainline's decoder and NPU drivers (`rockchip_vdec`, `rocket`), and the udev rule. `sudo make uninstall` or `apt remove` undoes it. An upgrade reloads the modules no program has open, so needs no reboot unless the overlay changed. Each module carries its build as `opi5_version` (`modinfo`, `/sys/module/<module>/parameters/`).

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

## Layout

- `drivers/`: `rk-vcodec` (MPP), `rga3` and `rknpu`, each a kernel module's sources. [`drivers/origins.txt`](drivers/origins.txt) pins the vendor commit each was imported from; each change since is a commit.
- `dkms/`: the package around them. Each module's `Kbuild` defines its config values, as make variables and `-D` flags, and is the only place they're set.
- `dt/`: the codec and RGA3 nodes, as a `.dtsi` on Armbian's DTS. `overlays/` is the overlay made from it (`mise run overlays`), committed.
- `udev/`, `Makefile`: the udev rule, and the package build (`make deb`, `make install`).
- `tests/`: abuse tests for the board.
- `userpatches/`, `build.sh`: Armbian's U-Boot with our patches.

## Drivers

**MPP** (`rk_vcodec.ko`), from Rockchip's `kernel` `develop-6.1` at `b4ef083dc0c3`: the request ABI (`rk-mpp.h`), the MPP service, RKVDEC2 with both cores and their CCU, RKVENC2 with both cores. Devfreq, OPP and IPA are compiled out, so the codecs run at fixed clocks. Changed here: runtime PM instead of the PMU idle hint; a CCU timeout of 120 ms, up from 106.7 ms, which 4K decodes hit; a core's probe defers until its CCU and core 0 are bound, as modules probe in any order; procfs read-only; the hardening below. `ROCKCHIP_MPP_PROC_FS` stays on: MPP only queries command support if `/proc/mpp_service/supports-cmd` exists.

**Multi-RGA** (`rga3.ko`), from the same tree. Changed here: no unexported page-walk fallback, a fixed IOMMU fault handler and DMA segment size, `strscpy_pad` for 7.x, the hardening below. `ROCKCHIP_RGA_ASYNC` stays on: librga submits with `RGA_BLIT_ASYNC` and out-fences.

**RKNPU** (`rknpu.ko`): [w568w/rknpu-module](https://github.com/w568w/rknpu-module) at `a8792fe6b633`, with [mack42/OrangePi5Pro](https://github.com/mack42/OrangePi5Pro)'s mainline port at `6798f7e8af4e` (memory ioctls, devfreq, multi-core, `/dev/rknpu`). It binds mainline's three `rockchip,rk3588-rknn-core` nodes as they are: core 0 is the NPU once cores 1 and 2 have bound, as its runtime PM suppliers, and their IOMMUs share core 0's domain. The NPU clock is looked up by name and starts at 800 MHz, and is parked at 200 MHz before power-off, as the PVT-PLL loses its setup and the next power-on hangs. Rate changes wait while the NPU is off. An IOMMU fault fails the job at once, and a fault or a timeout resets the core. debugfs is read-only, a client's imported buffers are freed when it closes, and the hardening below.

**KUnit.** `mpp_kunit` covers the ABI, the command filter, request bounds, a full task's buffers and the CCU timeout; `rga_kunit` the request filter and one base address per buffer. `mise run kunit` builds them out of tree, with the drivers, against a mainline test kernel (`tools/test-kernel.config`: KASAN, UBSAN, lockdep, DMA API checks, the lockup and hung-task detectors) and runs them in QEMU. That kernel is never released.

**Device tree.** `dt/rk3588s-orangepi-5-pro-mpp.dtsi` adds the codec and RGA3 cores, their CCUs and IOMMUs, points `&rga` at the vendor RGA2 driver, disables the V4L2 decoders, and numbers the codec cores with aliases. Keep the node order: the RGA3 scheduler bits follow probe order. From 7.2 the RGA3 cores are mainline's nodes, which the overlay merges into. The NPU needs no overlay. `dkms-check` applies the overlay to Armbian's DTBs and checks each node's status and compatible, and which overlay nodes land on Armbian's, against `tools/merged-dt.txt`.

## Build

With Docker and [mise](https://mise.jdx.dev), on any OS (`mise tasks`):

- `deb`: the package (`make deb`) into `out/`.
- `dkms-check`: installs it against Armbian's headers packages (`package[=version]`, default the newest `current`), checks the build, that the modules it blacklists aren't built in, the overlay on the matching DTB, and its removal.
- `kunit`: the test kernel, the drivers against it, and their KUnit suites in QEMU; results in `out/kunit/`.
- `overlays`: `dt/` as overlays, into `overlays/` and `out/overlays/`.
- `build`: Armbian's U-Boot with our patches, in Armbian's builder image, into `out/`. Arguments after `--` go to `compile.sh`.
- `tests` (the abuse tests, static arm64), `vendor-report`, `lint`, `renovate-check`, `shell`, `clean`.

**CI.** `check.yml` runs on every push and every third day: lint; `kunit`, and that `overlays/` matches `dt/`; the U-Boot build; and `dkms-check` against Armbian's newest `current` and `edge` on apt and `current` on beta.armbian.com, where kernels land first. `current` on apt must pass; `edge`, and beta outside the schedule, only warn. A scheduled failure opens an issue, closed by the next pass, and the schedule also reports new vendor commits to the files `drivers/` imports (`tools/vendor-report.sh`). On `main`, `release.yml` releases when the package or U-Boot changed: `build.yml` builds both, then tags `vX.Y.Z` (semver from the commits: `feat` bumps the minor, a breaking change the major, anything else the patch) and publishes notes from the commits (`cliff.toml`). A tag pushed by hand releases too. Commits and pull request titles follow [Conventional Commits](https://www.conventionalcommits.org), checked by hk locally and `pr-title.yml`. `hk install` sets up the local hooks, whose pre-commit also drops executable bits that patches give to non-scripts.

**Updates.** On Tuesdays, Renovate opens one pull request moving Armbian's tag and the builder image together, which releases, and one for everything else (tooling, and the test kernel on 6.18.y), which doesn't.

## U-Boot

Armbian's U-Boot 2025.10 for this board has `CONFIG_PCI_INIT_R`, so it trains the PCIe link to the YT6801 on every boot and leaves it up, with PERST# released and the slot powered, for Linux. On about half of the boots the YT6801 then doesn't train under Linux and Ethernet is missing. Switching the slot off before Linux fixes it; holding it in reset alone doesn't. The patches, in `userpatches/u-boot/v2025.10/board_orangepi5pro/`:

| Patch | What it does |
| --- | --- |
| `0010` | `pcie_dw_rockchip`: a remove hook, run just before the OS (`DM_FLAG_OS_PREPARE`), that asserts PERST#, stops the link and switches the slot supply off. For upstream U-Boot |
| `0020` | The board's U-Boot DT: `vcc3v3_phy1` is no longer `regulator-always-on` or `regulator-boot-on`. The PCIe driver switches it on itself; Linux's DT is unchanged |

With them, Ethernet came up on 14 of 14 boots, against 15 of 32 without. Armbian applies them only while its `BOOTPATCHDIR` for the board is `v2025.10`: the build fails if they weren't applied.

## Hardening

From reading the vendor code. Without these changes, any process with the devices (`video` and `render` with the udev rule, or a container) could corrupt kernel memory. All pass the abuse tests (`tests/`; each file's header says how to run it). If other userspace hits a check, the kernel log names it.

- **MPP:** bounds checks were done in `int` (a 2 GB offset passed), register-table and RCB indices went unchecked, rkvenc2 arrays overran, and any fd was accepted as a session. Register indices from `MPP_CMD_INIT_TRANS_TABLE` and the decoder format from a user register were used unchecked, so the driver wrote IOVAs up to 256 KiB past a task. A task's 81st buffer was written past its 80-entry array.
- **RKVENC2:** a register range wrapping 32 bits read registers into a 92-byte buffer until the MMIO mapping ended.
- **RGA:** physical addresses were mapped as given, a kernel pointer was taken from userspace, and request ids and buffer handles were global, so one client could cancel or free another's.
- **NPU:** userspace addresses were used as kernel pointers and task indices went unchecked; buffers are now the caller's own and reference-counted. Buffer handles were kernel addresses; they're now numbers counted per session. Any client could renice itself to -20 without `CAP_SYS_NICE`, and reset the NPU, change its bandwidth or clear its counters under the others' jobs; those are now ignored without `CAP_SYS_ADMIN`, though a job with a zero timeout still makes the driver reset the NPU. A job submitted without PC mode was freed while still queued, then run; a job was freed while still on its core after an IRQ with an unexpected status; non-blocking jobs raced their own timeout and completion and ran on cores powered off after the ioctl. Jobs without PC mode and non-blocking jobs are refused; librknnrt 2.3.2 submits neither.

**Not fixed:**
- Userspace programs the codec registers, so a client can make the hardware DMA anywhere in the shared IOMMU domain. This is a hardware design limit.

## Known limits

- Fixed-clock codecs: the decoder runs at 786/594 MHz.
- No 10-bit hardware encode. HDR goes to 8-bit through RGA, still tagged BT.2020/PQ.
- RGA2 is untested: no workload has reached it.
- Keep suspend off: on stock Armbian 6.18 the board hangs on resume, with or without these drivers, and the power button doesn't wake it. The drivers' system-sleep paths are untested.
- An NPU client that keeps timing out can freeze the board with librknnrt 2.3.0. Use 2.3.2.
- Don't write `on` to `/sys/devices/platform/fdab9000.iommu/power/control` while the NPU is off: the IOMMU would touch unpowered NPU cores.

## License

GPL-2.0, as Armbian ([LICENSE](LICENSE)). The kernel files keep their own SPDX headers: MPP `(GPL-2.0+ OR MIT)`, `rk-mpp.h` with the Linux-syscall-note, RGA and RKNPU `GPL-2.0`.
