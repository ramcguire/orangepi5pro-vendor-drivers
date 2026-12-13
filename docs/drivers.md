# Driver internals

Where each driver comes from, and what differs from the vendor's.

**MPP** (`rk_vcodec.ko`), from Rockchip's `kernel` `develop-6.1` imported at `b4ef083dc0c3`: the request ABI (`rk-mpp.h`), the MPP service, RKVDEC2 with both cores and their CCU, RKVENC2 with both cores. Other chips' code is gone, and devfreq with it, so the codecs run at fixed clocks. Changed here: runtime PM instead of the PMU idle hint; a CCU timeout of 120 ms, up from 106.7 ms, which 4K decodes hit; a core's probe defers until its CCU and core 0 are bound, as modules probe in any order; procfs read-only; the hardening below. Keep its procfs: MPP only queries command support if `/proc/mpp_service/supports-cmd` exists.

**Multi-RGA** (`rga3.ko`), from the same tree. Changed here: other chips' code and the in-kernel API removed, no unexported page-walk fallback, a fixed IOMMU fault handler and DMA segment size, `strscpy_pad` for 7.x, the hardening below. librga submits with `RGA_BLIT_ASYNC` and out-fences.

**RKNPU** (`rknpu.ko`): [w568w/rknpu-module](https://github.com/w568w/rknpu-module) at `a8792fe6b633`, with [mack42/OrangePi5Pro](https://github.com/mack42/OrangePi5Pro)'s mainline port at `6798f7e8af4e` (memory ioctls, devfreq, multi-core, `/dev/rknpu`). It binds mainline's three `rockchip,rk3588-rknn-core` nodes as they are: core 0 is the NPU once cores 1 and 2 have bound, as its runtime PM suppliers, and their IOMMUs share core 0's domain. The NPU clock is looked up by name and starts at 800 MHz, and is parked at 200 MHz before power-off, as the PVT-PLL loses its setup and the next power-on hangs. Rate changes wait while the NPU is off. An IOMMU fault fails the job at once, and a fault or a timeout resets the core. debugfs is read-only, a client's imported buffers are freed when it closes, and the hardening below.

**KUnit.** `mpp_kunit` covers the ABI, the command filter, request bounds, a full task's buffers and the CCU timeout; `rga_kunit` the request filter and one base address per buffer. `mise run kunit` builds them out of tree, with the drivers, against a mainline test kernel (`tests/kunit/kernel.config`: KASAN, UBSAN, lockdep, DMA API checks, the lockup and hung-task detectors) and runs them in QEMU. That kernel is never released.

**Device tree.** `dkms/overlays/rk3588s-orangepi-5-pro-mpp.dts` adds the codec and RGA3 cores, their CCUs and IOMMUs, points `&rga` at the vendor RGA2 driver, disables the V4L2 decoders, and numbers the codec cores with aliases. Keep the node order, which numbers the cores. From 7.2 the RGA3 cores are mainline's nodes, which the overlay merges into. The NPU needs no overlay. `dkms-check` applies the overlay to Armbian's DTBs and checks each node's status and compatible, and which overlay nodes land on Armbian's, against `tests/merged-dt.txt`.

## Hardening

From reading the vendor code. Without these changes, any process with the devices (`video` and `render` with the udev rule, or a container) could corrupt kernel memory. All pass the abuse tests (`tests/abuse/`; each file's header says how to run it). If other userspace hits a check, the kernel log names it.

- **MPP:** bounds checks were done in `int` (a 2 GB offset passed), register-table and RCB indices went unchecked, rkvenc2 arrays overran, and any fd was accepted as a session. Register indices from `MPP_CMD_INIT_TRANS_TABLE` and the decoder format from a user register were used unchecked, so the driver wrote IOVAs up to 256 KiB past a task. A task's 81st buffer was written past its 80-entry array.
- **RKVENC2:** a register range wrapping 32 bits read registers into a 92-byte buffer until the MMIO mapping ended.
- **RGA:** physical addresses were mapped as given, a kernel pointer was taken from userspace, and request ids and buffer handles were global, so one client could cancel or free another's.
- **NPU:** userspace addresses were used as kernel pointers and task indices went unchecked; buffers are now the caller's own and reference-counted. Buffer handles were kernel addresses; they're now numbers counted per session. Any client could renice itself to -20 without `CAP_SYS_NICE`, and reset the NPU, change its bandwidth or clear its counters under the others' jobs; those are now ignored without `CAP_SYS_ADMIN`, though a job with a zero timeout still makes the driver reset the NPU. A job submitted without PC mode was freed while still queued, then run; a job was freed while still on its core after an IRQ with an unexpected status; non-blocking jobs raced their own timeout and completion and ran on cores powered off after the ioctl. Jobs without PC mode and non-blocking jobs are refused; librknnrt 2.3.2 submits neither.

**Not fixed:**
- Userspace programs the codec registers, so a client can make the hardware DMA anywhere in the shared IOMMU domain. This is a hardware design limit.
