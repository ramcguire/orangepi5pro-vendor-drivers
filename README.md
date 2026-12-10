# orangepi5pro-vendor-drivers

Armbian's `current` kernel (6.18) for the **Orange Pi 5 Pro** (RK3588S), with Rockchip's vendor drivers:

- **MPP** (`/dev/mpp_service`): both RKVDEC2 decoder and RKVENC2 encoder cores;
- **multi-RGA** (`/dev/rga`): both RGA3 cores and RGA2;
- **RKNPU 0.9.8** (`/dev/rknpu`): all three NPU cores, for Rockchip's `librknnrt`.

The drivers are in [`drivers/`](drivers/), and install alone on Armbian's own kernel with DKMS. [`userpatches/`](userpatches/) builds them into Armbian's kernel instead: the Kbuild hooks, device tree, one extension, one build config.

It also fixes Armbian's U-Boot on this board, which leaves the PCIe slot powered with its link up when Linux starts, so the YT6801 Ethernet fails on about half of the boots. See [U-Boot](#u-boot).

## Use

**Drivers only, on Armbian's kernel.** On an Armbian `current` (or `edge`) install, keeping Armbian's kernel and its updates:

```sh
apt install git dkms device-tree-compiler linux-headers-current-rockchip64
git clone --depth 1 https://github.com/ramcguire/orangepi5pro-vendor-drivers && cd orangepi5pro-vendor-drivers
sudo make install
reboot
```

Or `apt install` a release's `orangepi5pro-vendor-drivers_*.deb`. DKMS rebuilds the three modules with each kernel update. They leave out RGA's debugfs, which can reset a core mid-job; `sudo make install RGA_DEBUG_FS=1` keeps it. The package adds overlays (`user_overlays` in `armbianEnv.txt`) that replace mainline's decoder and NPU nodes, a `modprobe.d` blacklist for their drivers (`rockchip_vdec`, `rocket`), and the udev rule. `sudo make uninstall` or `apt remove` undoes it. An upgrade reloads the modules no program has open, so needs no reboot unless the overlays changed. Each module carries its build as `opi5_version` (`modinfo`, `/sys/module/<module>/parameters/`). A failed rebuild doesn't stop a kernel update, which would then boot without the drivers: the update warns, and CI's scheduled check opens an issue first, so hold the kernel then. At boot, a unit checks that the modules are loaded and are the installed build, and that `/dev/dma_heap/system` is `render`'s, and says why not in the journal and at login (`/usr/lib/orangepi5pro-vendor-drivers/check boot` by hand). DKMS's builds are synced: Armbian mounts `/` with `commit=120`, and a power cut soon after one left the modules empty.

**Kernel packages.** Each [release](../../releases) has the `linux-image`, `linux-dtb` and `linux-headers` packages, with the drivers built in. On an Armbian `current` install:

```sh
sha256sum --check --ignore-missing SHA256SUMS
apt install ./linux-image-*.deb ./linux-dtb-*.deb ./linux-headers-*.deb
apt-mark hold linux-image-current-rockchip64 linux-dtb-current-rockchip64 linux-headers-current-rockchip64
reboot
```

They carry the names of Armbian's packages, so hold them, or Armbian's repository replaces them. Don't combine them with the drivers-only package.

**U-Boot.** Each release also has `linux-u-boot-orangepi5pro-current`, Armbian's U-Boot with the fix, independent of the kernel. Installing it doesn't change what boots: save the boot area of the card or eMMC Armbian boots from, then write it:

```sh
apt install ./linux-u-boot-orangepi5pro-current_*.deb
apt-mark hold linux-u-boot-orangepi5pro-current
dev=/dev/$(lsblk -ndo pkname "$(findmnt -no SOURCE /)")
dd if="$dev" of=/root/bootarea.img bs=512 count=32768
. /usr/lib/u-boot/platform_install.sh && write_uboot_platform "$DIR" "$dev"
reboot
```

To undo it: `dd if=/root/bootarea.img of="$dev" bs=32k skip=1 seek=1 count=511 conv=notrunc`. For U-Boot in SPI flash, use `armbian-install`.

**Userspace.** FFmpeg built with rkmpp and librga for the codecs and RGA. NPU clients need `/dev/rknpu`, `/dev/dma_heap/system` and `librknnrt` 2.3.2 (2.3.0 times out every job). The udev rule `60-rockchip-vendor.rules` opens MPP and RGA to `video`, and the NPU and the `system` DMA heaps to `render` (not CMA, which any user could exhaust); with the kernel packages, copy the release's copy to `/etc/udev/rules.d/`.

## Build

**With Armbian.** Copy a release's `opi5-userpatches-*.tar.gz` (or `tools/kernel.sh userpatches <dir>`'s output, which adds `drivers/` as a patch) into [armbian/build](https://github.com/armbian/build) at the tag `build.sh` pins, then run `./compile.sh opi5 kernel` (and `./compile.sh opi5 uboot`). To add the drivers to another build, copy `kernel/archive/rockchip64-6.18/` and `extensions/opi5.sh` and set `ENABLE_EXTENSIONS=opi5`.

**Here.** With Docker and [mise](https://mise.jdx.dev), on any OS, `mise run build` runs `build.sh` in Armbian's builder image: packages and logs go to `out/`, caches to the `opi5-armbian` volume, and arguments after `--` to `compile.sh`. Other tasks (`mise tasks`):

- `modules`: the three drivers, their KUnit tests and the DTB, into `out/drivers/`, with the config of the package in `out/` if there is one.
- `check`: applies every patch with Armbian's patcher, `drivers/` as one, failing on any that doesn't apply or of ours that needs fuzz, checks that the patched tree has `drivers/`'s files, and compiles the drivers.
- `kunit`: boots the built package in QEMU and runs every KUnit suite.
- `build -- OPI5_DEBUG=yes`: a test kernel with KASAN, UBSAN, lockdep and DMA API checks, for `kunit` and the abuse tests. Not for release. `RGA_DEBUG_FS=1` keeps RGA's debugfs, which the package leaves out too.
- `overlays`: `dt/` as overlays for Armbian's DTB, into `overlays/` (committed) and `out/overlays/`. Fails unless they reproduce our DTB, node order included.
- `deb`: the drivers-only package (`make deb`). `dkms-check`: installs it against Armbian's headers packages (`package[=version]`, default the newest `current`), checks the build, that the modules it blacklists aren't built in, the overlays, and the merged tree's nodes and the overlay nodes landing on Armbian's (`tools/merged-dt.txt`), and removes it.
- `shell`: a shell in the builder image, with the kernel tree `modules` builds in `/work/kernel`.
- `tests` (the abuse tests, static arm64), `bump-report`, `lint`, `renovate-check`, `clean`.

**CI.** `check.yml` runs `check` on every push and every third day, skipping Armbian's patching while nothing it depends on changed, and runs `dkms-check` against Armbian's newest `current` and `edge` on apt and `current` on beta.armbian.com, where kernels land first (`edge`, and beta outside the schedule, only warn). A scheduled failure opens an issue, closed by the next pass. On `main`, `release.yml` releases when `drivers/`, `userpatches/`, `build.sh`, the drivers-only package or the builder image changed: `build.yml` builds and runs `kunit`, then tags `v<kernel>-<n>` and publishes notes from the commits (`cliff.toml`). A tag pushed by hand releases too. Commits and pull request titles follow [Conventional Commits](https://www.conventionalcommits.org), checked by hk locally and `pr-title.yml`; pull requests are squash-merged. `hk install` sets up the local hooks, whose pre-commit also drops executable bits that patches give to non-scripts.

**Bumps** follow Armbian's tags; we never patch ahead of Armbian. On Tuesdays, Renovate opens one pull request moving the Armbian tag, the 6.18.y kernel and the builder image together, and one for everything else, which doesn't release. On bump pull requests, `check.yml` adds `tools/bump-report.sh`'s report: Armbian patches that failed or overlap ours, new vendor commits to the files we import, and config drift (explain it, then `mise run bump-report -- --update`).

## Patches

Each was a patch until the drivers moved to `drivers/`, where each is now a commit; `userpatches/` keeps only `2020`, with the Kbuild hooks. The thousands digit is the purpose.

| Patch | What it does |
| --- | --- |
| **1xxx: MPP/RGA import** | New files only, from Rockchip's `kernel` `develop-6.1` at `b4ef083dc0c3` |
| `1010` | `rk-mpp.h`, the vendor request ABI |
| `1020` | The MPP service (`rk_vcodec`), runtime PM instead of the PMU idle hint |
| `1030` | RKVDEC2: both cores and their CCU; devfreq compiled out |
| `1040` | RKVENC2: both cores; OPP, IPA and devfreq compiled out |
| `1050` | Multi-RGA (`rga3`) |
| **2xxx: 6.18 under Armbian** | |
| `2010` | RGA: drops an unexported page-walk fallback, fixes the IOMMU fault handler and DMA segment size |
| `2020` | The Kconfig/Makefile hooks, the only lines in files mainline or Armbian own |
| `2030` | RGA: build on 7.x (`strncpy` is gone) |
| **3xxx: fixes from the board** | |
| `3010` | RKVDEC2 CCU timeout at 4K: 106.7 → 120 ms |
| `3020` | MPP: defer a core's probe until its CCU and core 0 are bound; as modules they probed in any order |
| **4xxx: hardening (ours)** | See [Hardening](#hardening) |
| `4010` | MPP: bound user requests |
| `4020` | RGA: own requests and buffers |
| `4030` | MPP: procfs read-only |
| `4040` | MPP: bound register translation |
| `4050` | RKVENC2: refuse wrapping register ranges |
| `4060` | MPP: bound a task's buffers at the array size |
| **5xxx: NPU** (`rknpu.ko`) | |
| `5010` | [w568w/rknpu-module](https://github.com/w568w/rknpu-module) at `a8792fe6b633`, unchanged |
| `5020` | [mack42/OrangePi5Pro](https://github.com/mack42/OrangePi5Pro)'s mainline port at `6798f7e8af4e`: memory ioctls, devfreq, multi-core, `/dev/rknpu` |
| `5030` | Power off once the IOMMU has actually suspended; the NPU was never clock-gated |
| `5040` | Free a client's imported buffers when it closes |
| `5050` | Harden user input (ours) |
| `5060` | Power off after probe from the delayed work; at probe the IOMMU can't suspend |
| `5070` | Defer rate changes while the NPU is off |
| `5080` | Release the NPU domains and clocks once the IOMMU has suspended |
| `5090` | Park the NPU clock at 200 MHz (GPLL) before power-off; the PVT-PLL loses its setup and the next power-on hangs. 5060-5080 need it |
| `5100` | debugfs read-only: writes bypassed power and rate management |
| `5110` | Harden shared state (ours) |
| `5120` | Refuse jobs without PC mode (ours) |
| `5130` | Take an aborted job off its cores (ours) |
| `5140` | Refuse non-blocking jobs (ours) |
| `5150` | The NPU clock by name, not position, for mainline's nodes (ours) |
| `5160` | The CNA and core `S_POINTER`s through their own windows, for mainline's nodes (ours) |
| `5170` | Binds mainline's three NPU core nodes beside the vendor node, starting their clock at 800 MHz; an IOMMU fault fails the job at once (ours) |
| `5180` | Resets a core after a fault or a timeout, on mainline's nodes, and re-enables its IOMMU (ours) |
| **6xxx: KUnit tests (ours)** | Modules only; loading one runs it and taints the kernel |
| `6010` | `mpp_kunit`: the ABI (1010), command filter, request bounds (4010), a full task (4060), CCU timeout (3010). With `CONFIG_KUNIT`, the functions under test are exported in `EXPORTED_FOR_KUNIT_TESTING` |
| `6020` | `rga_kunit`: the request filter, one base address per buffer (2010), as header inlines, since `rga3.ko` won't load without RGA cores |

**Device tree.** `dt/rk3588s-orangepi-5-pro.dts` is Armbian's file plus two `#include`s; `check` fails if it drifts from Armbian's.
- `-mpp.dtsi`: the codec and RGA3 cores, their CCUs and IOMMUs. It points `&rga` at the vendor RGA2 driver, disables the V4L2 decoders, and numbers the codec cores with aliases. Keep the node order: the RGA3 scheduler bits follow probe order.
- `-npu.dtsi`: mack42's vendor NPU node in place of mainline's rocket nodes, with one IOMMU domain for all three cores.

**Kernel config.** `extensions/opi5.sh` builds the drivers and tests as modules, turns off the V4L2 decoder and rocket (they bind the same hardware), and turns on the lockup and hung-task detectors, warn-only. The build fails if an option is missing from the final `.config`.

## U-Boot

Armbian's U-Boot 2025.10 for this board has `CONFIG_PCI_INIT_R`, so it trains the PCIe link to the YT6801 on every boot and leaves it up, with PERST# released and the slot powered, for Linux. On about half of the boots the YT6801 then doesn't train under Linux and Ethernet is missing. Switching the slot off before Linux fixes it; holding it in reset alone doesn't. The patches, in `userpatches/u-boot/v2025.10/board_orangepi5pro/`:

| Patch | What it does |
| --- | --- |
| `0010` | `pcie_dw_rockchip`: a remove hook, run just before the OS (`DM_FLAG_OS_PREPARE`), that asserts PERST#, stops the link and switches the slot supply off. For upstream U-Boot |
| `0020` | The board's U-Boot DT: `vcc3v3_phy1` is no longer `regulator-always-on` or `regulator-boot-on`. The PCIe driver switches it on itself; Linux's DT is unchanged |

With them, Ethernet came up on 14 of 14 boots, against 15 of 32 without. Armbian applies them only while its `BOOTPATCHDIR` for the board is `v2025.10`: `check` fails if a bump moves it, and the build fails if they weren't applied.

## Hardening

`4010`, `4020`, `4040`-`4060`, `5050` and `5110`-`5140` are ours, from reading the vendor code. Without them, any process with the devices (`video` and `render` with the udev rule, or a container) could corrupt kernel memory. All pass the abuse tests (`tests/`; each file's header says how to run it). If other userspace hits a check, the kernel log names it.

- **`4010`, MPP:** bounds checks done in `int` (a 2 GB offset passed), unchecked register-table and RCB indices, rkvenc2 array overruns, any fd accepted as a session.
- **`4020`, RGA:** physical addresses mapped as given, a kernel pointer taken from userspace, and global request ids and buffer handles, so one client could cancel or free another's.
- **`4040`, MPP:** register indices from `MPP_CMD_INIT_TRANS_TABLE` and the decoder format from a user register used unchecked, so the driver wrote IOVAs up to 256 KiB past a task.
- **`4050`, RKVENC2:** a register range wrapping 32 bits read registers into a 92-byte buffer until the MMIO mapping ended.
- **`4060`, MPP:** the 81st buffer of a task written past its 80-entry array, into the task.
- **`5050`, NPU:** userspace addresses used as kernel pointers, unchecked task indices. Buffers are now the caller's own and reference-counted.
- **`5110`, NPU:** kernel addresses handed out as buffer handles, a renice to -20 without `CAP_SYS_NICE`, and resets, bandwidth changes and counter clears from any client under the others' jobs. The last are now ignored without `CAP_SYS_ADMIN`, though a job with a zero timeout still makes the driver reset the NPU.
- **`5120`, NPU:** a job submitted without PC mode, freed while still queued, then run by the driver.
- **`5130`, NPU:** a job freed while still on its core, after an IRQ with an unexpected status, then completed by the driver.
- **`5140`, NPU:** non-blocking jobs, which raced their own timeout and completion and ran on cores powered off after the ioctl. librknnrt 2.3.2 only submits blocking jobs.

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

GPL-2.0, as Armbian ([LICENSE](LICENSE)). The kernel files keep their own SPDX headers: MPP and the device tree `(GPL-2.0+ OR MIT)`, `rk-mpp.h` with the Linux-syscall-note, RGA and RKNPU `GPL-2.0`, the NPU dtsi `GPL-2.0-only`.
